#ifndef DYN_SSA_INTERNAL_H
#define DYN_SSA_INTERNAL_H

#include "backend_internal.h"
#include "wasm_ssa.h"

/* SSA code generation for optimized native builds (included by
   driver.c).

   The tree emitter in driver.c evaluates every expression through one
   accumulator and the hardware stack. This path instead converts a function
   into SSA form, optimizes it, allocates registers and then emits machine
   code. The shape follows Go's compiler (cmd/compile/internal/ssa): values in
   basic blocks, phis built while walking the tree (Braun et al., "Simple and
   Efficient Construction of Static Single Assignment Form"), generic
   rewrites, a bounds-check prover, and linear-scan register allocation.

   ssa_function builds the whole function before it writes any byte. When the
   function uses something this path does not handle yet, it returns
   SSA_UNSUPPORTED and the caller uses the tree emitter instead, so coverage
   can grow one construct at a time. Results must match the tree emitter
   exactly: the same runtime checks in the same order, with the same
   messages. */


/* Register ids: 0-31 general registers, 32-63 floating/vector registers.
   SSA_FP_BASE is the target-neutral boundary between GP and FP register spaces. */
enum { SSA_FP_BASE = 32 };
enum { X_RAX = 0, X_RCX = 1, X_RDX = 2, X_RBX = 3, X_RSP = 4, X_RBP = 5, X_RSI = 6, X_RDI = 7,
       X_R8 = 8, X_R9 = 9, X_R10 = 10, X_R11 = 11, X_R12 = 12, X_R13 = 13, X_R14 = 14, X_R15 = 15,
       X_XMM0 = SSA_FP_BASE,
       /* Result parts on the x87 stack, st(0) and st(1): System V x86-64
          returns the third and fourth float leaves of an array or payload
          enum there. They pass through Ssa.x87_offset, never a register. */
       X_X87 = 48 };
typedef enum {
  SO_CONST,      /* aux: value bits */
  SO_PARAM,      /* aux: incoming location index; see ssa_param */
  SO_PHI,        /* list: one operand per predecessor */
  SO_COPY,       /* a */
  SO_ADD, SO_SUB, SO_MUL, SO_AND, SO_OR, SO_XOR, /* wrapping 64-bit */
  SO_SHL, SO_SHR, SO_SAR,                        /* count below 64 */
  SO_DIV, SO_REM,                                /* aux2: signed; checks done */
  SO_NEG, SO_NOT, SO_BSWAP, SO_BITOP,
  SO_EXT,        /* a extended from aux bits; aux2: signed */
  SO_CMP,        /* 0 or 1: a cond b */
  SO_FCMP,       /* 0 or 1: float a op b; aux: DYN_OP_EQ.. offset */
  SO_FADD, SO_FSUB, SO_FMUL, SO_FDIV,
  SO_FNEG, SO_MATH,
  SO_ITOF,       /* aux: unsigned 64-bit source */
  SO_FTOI,       /* aux: unsigned 64-bit result */
  SO_FCVT,       /* f32 <-> f64 */
  SO_BITS,       /* raw bit move between register files */
  SO_ADDO, SO_SUBO, SO_MULO, /* 64-bit with overflow check; aux2: signed */
  SO_CHECK,      /* panics unless a cond b; aux: check kind */
  SO_CHECK_SHL,  /* left shift a by b (b < 64) loses no bits; aux2: signed */
  SO_LOAD,       /* [a + b*scale + aux]; aux2: memory type */
  SO_STORE,      /* [a + b*scale + aux] <- c */
  SO_FRAME,      /* address FP + aux */
  SO_SYMBOL,     /* address of symbol aux; aux2: SYM_* kind */
  SO_LEA,        /* a + b*scale + aux */
  SO_CALL,       /* list: arguments; aux: callee symbol or -1; c: target */
  SO_RESULT,     /* part aux of call a's result */
  SO_COPYMEM,    /* copy aux bytes from b to a, as memmove */
  SO_ZEROMEM,    /* zero aux bytes at a */
  SO_FILLMEM,    /* x86 only: fill aux bytes at global address a with byte aux2 */
  SO_BYTE_COUNT, /* x86 only: count predicate matches in a[0..b], starting at c */
  SO_AXPY,       /* x86 only: dst[i] +/- v * src[i]; a: frame {dst, src, count, v}; aux: bytes, aux2: operator */
  SO_SVECTOR,    /* dst[i] = lhs[i] op rhs[i] over slices; a: frame {dst, lhs, rhs, count}; aux: bytes | (flt<<4), aux2: op */
  SO_SUM,        /* x86 only: wrapping sum of a[0..b] from c; aux: bytes, aux2: bit 0 squares, bit 1 signed */
  SO_COPYN,      /* x86 only: copy c bytes from b to a, as a forward byte loop would */
  SO_PANIC,      /* dyn_panic(a, b) */
  SO_VECTOR,     /* SIMD loop over frame arrays a = b op c; aux: elements, aux2: op | bytes << 8 */
  SO_SIMD,       /* First-class SIMD op: dst a = b op c (or unary b); aux: DynType, aux2: DynOperator or SSA_SIMD_* */
  SO_SIMD_CMP,   /* First-class SIMD ==/!=: a cmp b -> 0/1; aux: DynType, aux2: DynOperator */
  SO_VLOAD_VEC,  /* Register SIMD load: 16B (SC_V128) or 32B (SC_V256) from [a + b*scale + aux] */
  SO_VSTORE_VEC, /* Register SIMD store: store c (SC_V128/SC_V256) to [a + b*scale + aux] */
  SO_VOP,        /* Register SIMD op: a op b (or unary a) -> SC_V128/SC_V256; aux: DynType, aux2: DynOperator */
  SO_MULOK32,   /* paired targets: checked product fits, without a guard */
  SO_MULH,       /* high 64 bits of a * b; aux2: signed */
  SO_TRAP,       /* unreachable: no case arm matched */
  /* Two f32 lanes in the low 64 bits of a float register (class SC_F64). */
  SO_VPAIR,      /* lanewise a op b; aux: the SSE opcode (add, sub, mul) */
  SO_VPACK,      /* f32 a in lane 0, f32 b in lane 1 */
  SO_VLANE,      /* f32 lane aux of a */
  SO_VHADD,      /* f32 lane 0 + lane 1 of a, in that order */
  SO_VLOOP,      /* x86-64 SysV: four-lane f32 loop; a: frame {i, end, bases, sums, inputs}; list: program */
  SO_SELECT,     /* b if a is nonzero, else c: integers only, x86-64 and AArch64 */
  /* #volatile_load / #volatile_store on the 64-bit targets: one access of
     aux2's memory type at address a (store: of c). A memory effect that no
     pass removes, merges, fuses, hoists or moves across another effect. */
  SO_VLOAD, SO_VSTORE,
  /* #asm: list the input values, in registers the builder chose (Ssa.asm
     aux); every output is an SO_ASM_OUT right after it (a the SO_ASM, aux
     the output's register), all written by SO_ASM's emission. Ordered like a
     call; a memory barrier unless no instruction touches memory. */
  SO_ASM, SO_ASM_OUT,
  /* Hardware thread-identity pointer (1-instruction read on 64-bit OS targets,
     pure within a function so GVN/CSE hoists it once). */
  SO_THREAD_PTR,
  /* Atomic 32-bit fetch-add at [a + aux] by signed immediate aux2; returns old u32. */
  SO_ATOMIC_ADD32,
  SO_COUNT
} SsaOp;

typedef enum {
  SSA_OP_ARG_ABC  = 0, /* operands in a, b, c (>= 0) */
  SSA_OP_ARG_NONE = 1, /* no SSA value operands */
  SSA_OP_ARG_LIST = 2, /* operands in s->lists[list .. list + count) */
  SSA_OP_ARG_CALL = 3, /* operands at s->lists[list + 3*i] for i < count */
} SsaOpArgKind;

enum {
  SSA_OP_PURE        = 1u << 0, /* pure value (SO_SYMBOL also requires aux2 != SYM_TLS) */
  SSA_OP_EFFECT      = 1u << 1, /* default v->effect bit on creation */
  SSA_OP_WRITES_MEM  = 1u << 2, /* may write memory when v->effect is set */
  SSA_OP_MAY_CLOBBER = 1u << 3, /* may clobber fixed/caller-saved registers */
  SSA_OP_COMMUTATIVE = 1u << 4, /* commutative integer binary op */
  SSA_OP_CLONEABLE   = 1u << 5, /* safe to clone during threading/unswitching */
  SSA_OP_CSE_EFFECT  = 1u << 6, /* effectful op still eligible for dominating CSE */
};

typedef struct {
  const char *name;
  uint8_t arg_kind;
  uint8_t flags;
} SsaOpInfo;

extern const SsaOpInfo ssa_op_info[SO_COUNT];

static inline bool ssa_op_has_no_args(uint8_t op) { return ssa_op_info[op].arg_kind == SSA_OP_ARG_NONE; }
static inline bool ssa_op_has_list_args(uint8_t op) { return ssa_op_info[op].arg_kind >= SSA_OP_ARG_LIST; }
static inline bool ssa_op_default_effect(uint8_t op) { return (ssa_op_info[op].flags & SSA_OP_EFFECT) != 0; }
static inline bool ssa_op_may_clobber(uint8_t op) { return (ssa_op_info[op].flags & SSA_OP_MAY_CLOBBER) != 0; }
static inline bool ssa_op_is_commutative(uint8_t op) { return (ssa_op_info[op].flags & SSA_OP_COMMUTATIVE) != 0; }
static inline bool ssa_op_is_cloneable(uint8_t op) { return (ssa_op_info[op].flags & SSA_OP_CLONEABLE) != 0; }
static inline bool ssa_op_cse_effect(uint8_t op) { return (ssa_op_info[op].flags & SSA_OP_CSE_EFFECT) != 0; }
enum { SC_NONE, SC_INT, SC_F64, SC_F32, SC_V128, SC_V256 };
static inline bool ssa_vec_class(uint8_t cls) { return cls == SC_V128 || cls == SC_V256; }
static inline bool ssa_float_class(uint8_t cls) { return cls == SC_F64 || cls == SC_F32 || cls == SC_V128 || cls == SC_V256; }
static inline uint32_t ssa_class_slots(uint8_t cls) { return cls == SC_V256 ? 4u : cls == SC_V128 ? 2u : 1u; }
enum { SYM_GLOBAL, SYM_FUNCTION, SYM_LOCAL, SYM_TLS };
/* Symbol of a deferred string literal; its offset holds the IR string index. */
#define SSA_PENDING_LITERAL UINT32_MAX
/* Memory types: bits | signed << 8 | float << 9. */
#define SSA_MEM(bits, sign, fl) ((bits) | (sign) << 8 | (fl) << 9)
/* Sound type-based alias classes for typed SO_LOAD / SO_STORE values.
   TBAA_ANY (0) aliases everything (u8/i8, rawptr, unions, casts, copies). */
enum {
  TBAA_ANY = 0,
  TBAA_BOOL = 1,
  TBAA_I16 = 2,
  TBAA_I32 = 3,
  TBAA_I64 = 4,
  TBAA_F32 = 5,
  TBAA_F64 = 6,
  TBAA_PTR = 7,
  TBAA_SLICE_PTR = 8,
  TBAA_SLICE_LEN = 9,
  TBAA_REGION_PIN = 10,
};
/* x86-64: functions with loops start on SSA_LOOP_ENTRY_ALIGN bytes, loop
   headers on SSA_LOOP_HEADER_ALIGN from there (see ssa_aligned_entry). */
#ifndef SSA_LOOP_ENTRY_ALIGN
#define SSA_LOOP_ENTRY_ALIGN 64
#endif
#ifndef SSA_LOOP_HEADER_ALIGN
#define SSA_LOOP_HEADER_ALIGN 16
#endif
#ifndef SSA_LOOP_INNER_ALIGN
#define SSA_LOOP_INNER_ALIGN 32
#endif

typedef struct {
  int64_t aux, aux2;
  uint32_t list, count;
} SsaExtra;

typedef struct {
  /* Fits two per 64-byte cache line: hot fields used across build/opt/regalloc/emit. */
  uint8_t op, cls, cond, scale;
  /* Packed metadata & flags (28 bits of 32):
     tbaa: TBAA_* class for SO_LOAD/SO_STORE;
     x87: System V x86-64 x87 float results (bits 0-1 count, bit 2+j marks f32);
     al_count: System V x86-64 indirect C variadic vector count + 1;
     element_align: log2 of element alignment when element_address is set;
     has_extra: 1 when aux/aux2/list/count live in s->extra[(uint32_t)v->aux32];
     w32/rotate: 32-bit zero-extending / rotate lowering flags set by narrow32/rotate64. */
  unsigned tbaa : 4, x87 : 4, al_count : 5, element_align : 4,
           effect : 1, dead : 1, fused : 1, retain_constant : 1,
           w32 : 1, rotate : 1, element_address : 1, defined_global : 1, index_load : 1,
           readonly_call : 1, has_extra : 1;
  int32_t a, b, c;
  uint32_t block;
  int32_t aux32;   /* inline signed 32-bit aux, or index into s->extra[] when has_extra */
  int32_t aux2_32; /* inline signed 32-bit aux2 (0 when has_extra) */
} SsaValue;
_Static_assert(sizeof(SsaValue) == 32, "SsaValue must be 32 bytes (two per 64-byte cache line)");
/* ILP32 calls retain original signature identity and {type, first, count}
   groups in a lazy side table on Ssa instead of inflating SsaValue. */
typedef struct { uint32_t expr, groups, group_count; } SsaCallAbi;
typedef struct {
  int32_t prev, next; /* intrusive doubly-linked list per block, parallel to s->values[] */
} SsaValLink;

typedef struct {
  uint32_t *items; uint32_t count, capacity;
} SsaList;
enum { SB_PLAIN, SB_IF, SB_RETURN, SB_EXIT,
       SB_SWITCH /* jump table on control: lists[table] = minimum, entries, default, targets... */ };
typedef struct {
  int32_t first_val, last_val;
  uint32_t val_count;
  SsaList preds;
  uint32_t succ[2];
  uint8_t kind;
  bool sealed, reachable;
  bool cold;           /* every path from here ends in a failure exit */
  bool profile_cold;   /* --profile-use: never ran in training */
  int32_t control;     /* SB_IF: condition; SB_RETURN: value or -1 */
  int32_t control2;    /* SB_RETURN: second word of a descriptor result */
  int32_t control3, control4; /* SB_RETURN: third and fourth result parts (AArch64 HFAs) */
  uint32_t table;      /* SB_SWITCH: index into the value lists */
  uint32_t order, idom, depth, loop_depth;
  uint32_t dom_in, dom_out;
  uint32_t unroll_scope;
  size_t at;           /* emitted text offset */
} SsaBlock;
typedef struct { uint64_t key; int32_t value; } SsaDef;
typedef struct { uint32_t block, variable, phi; } SsaPending;
typedef struct { uint32_t id, exit, next; unsigned depth, defer_base; } SsaLoop;
typedef struct { uint32_t offset, size, align; uint8_t sret_temp; } SsaRegion; /* one ssa_reserve, offset below FP */
typedef struct { DynExprId expression; uint32_t variable; } SsaCapture;
typedef struct {
  uint32_t block, anchor, local;
  uint8_t part, is_phi;
  int32_t value;
} SsaDebugBind;

typedef struct SsaFactEntry {
  uint32_t dom_enter, dom_leave, block, depth;
} SsaFactEntry;

typedef struct {
  BackendContext *ctx;
  const DynIrProgram *ir;
  const DynIrFunction *f;
  SsaValue *values; uint32_t value_count, value_capacity;
  SsaValLink *val_links; /* parallel to values[], same capacity */
  SsaExtra *extra; uint32_t extra_count, extra_capacity;
  SsaBlock *blocks; uint32_t block_count, block_capacity;
  uint32_t *lists; uint32_t list_count, list_capacity;
  SsaDef *defs; uint32_t def_capacity, def_count;
  SsaPending *pending; uint32_t pending_count, pending_capacity;
  uint32_t current;
  /* failed falls back to the tree emitter; out_of_memory fails the object. */
  bool unsupported, failed, out_of_memory;
  /* Locals: SSA variables (two per local: data and length words) or frame
     memory at local_offset. */
  bool *memory_local, *address_exposed;
  uint8_t *local_region_kind; /* 0 unknown, 1 heap unlimited, 2 heap bounded, 3 fixed buffer */
  uint32_t *local_offset;
  int32_t *alias;      /* case pointer bindings and aliased parameters: the pointer standing for a local, or -1 */
  /* The aggregate argument being passed is a local no expression takes the
     address of, so it cannot change before the call: ssa_pass copies it
     to the outgoing area straight from the local, with no snapshot. */
  bool stable_argument;
  uint32_t variable_count, hidden_variables;
  uint32_t frame;      /* bytes of frame memory below FP, before spills */
  SsaRegion *regions; uint32_t region_count, region_capacity; /* by falling offset */
  SsaLoop loops[MAX_DEPTH]; unsigned loop_count, loop_depth;

  uint32_t return_slot; /* sret pointer, saved on entry */
  int32_t return_param; /* entry SO_PARAM holding sret pointer, or -1 */
  uint32_t outgoing;   /* bytes reserved at SP for stack arguments */
  unsigned vectorized, reason;
  const DynIrStmt *scalar_loop; /* versioned loop now lowering its scalar path */
  bool calls;
  /* ssa_divisions: quotients of dividends below 2^32 (ssa_fits32_walk). */
  int32_t narrow_quotients[16];
  unsigned narrow_quotient_count;
  uint32_t check_origin;
  /* #asm blocks of this function (SO_ASM aux), and the output value of each
     operand of the last one (DYN_EXPR_ASM_RESULT). */
  struct SsaAsm {
    DynExprId expression;
    AsmHoleInfo infos[32];
    AsmHoleValue values[32];
    uint32_t symbols[32];       /* function symbol of a FUNCTION operand */
    uint8_t input_reg[32];      /* register of list item i */
    uint64_t clobbers;          /* registers it writes or claims */
    bool memory;                /* some instruction reads or writes memory */
    /* For choosing registers again once the function is simplified
       (ssa_asm_assign): the hole whose register each hole shares (itself,
       or -1 for a fixed register or no register), its input list item, the
       registers no operand may take and those the text itself writes. */
    int8_t leader[32], input[32];
    uint64_t taken, written;
    bool call;
    /* Lines of the template to encode, or 0 for all: an asm-only callee
       expanded in place (ssa_asm_call) leaves out its final `ret`. */
    uint16_t lines;
  } *asm_blocks;
  uint32_t asm_count, asm_capacity;
  int32_t asm_results[32];
  uint32_t pos;         /* 1 + source byte of current statement (debug/DWARF/trace only) */
  uint32_t *value_pos; uint32_t value_pos_cap;
  uint32_t *val_check_origin; uint32_t val_check_origin_cap;
  uint32_t *val_uses; uint32_t val_uses_cap;
  int8_t *val_reg; int32_t *val_slot; uint32_t val_alloc_cap;
  uint32_t *deref_bytes; uint32_t deref_cap;
  struct { int32_t base, length; uint32_t stride; } slice_bounds[32];
  uint32_t slice_bound_count;
  SsaCallAbi *call_abi; uint32_t call_abi_cap;
  /* Debug information: where each local is visible, as 1 + source bytes
     [scope_low, scope_high]; 0 when it is visible in the whole function. */
  uint32_t *scope_low, *scope_high, *scope_unroll;
  uint32_t unroll_scope, next_unroll_scope;
  /* Non-debug-mode DWARF: side-table of SSA value-to-local bindings recorded
     during ssa_build; never read by optimization or register allocation. */
  SsaDebugBind *debug_binds;
  uint32_t debug_bind_count, debug_bind_capacity, build_value_count;
  /* Pending defers, innermost last; while they run, `unwinding` is set and
     simple deferred calls read the arguments captured at the defer. */
  uint32_t defers[MAX_DEFERS]; unsigned defer_count;
  bool unwinding;
  SsaCapture *captures; uint32_t capture_count, capture_capacity;
  /* Debug mode: frame offsets for synthetic ssa_write/ssa_read temporaries
     so debug builds produce zero SO_PHI values and skip Braun SSA tables. */
  uint32_t *debug_var_slots; uint32_t debug_var_cap;
  uint32_t x87_offset; /* two eight-byte slots for x87 results, or 0 */
  bool has_canary;     /* Unix stack canary reserved at [FP - 8] */
  bool use_rsp;        /* x86-64 SysV release: RSP-relative frame, RBP allocatable */
  uint32_t canary_offset;
  /* Self tail calls jump back here instead of calling: the block after the
     parameters, plus one, or 0. tail_last: a void function's final call
     statement, plus one, which is in tail position too. */
  uint32_t tail_entry, tail_last;
  /* During ssa_prove: for each value, the blocks whose entry fact (see
     ssa_fact) compares it, as fact_blocks[fact_start[v]..fact_start[v + 1]). */
  uint32_t *fact_start; SsaFactEntry *fact_blocks; uint32_t fact_value_count;
  uint32_t *dom_enter, *dom_leave; /* dominator tree DFS interval per block */
  /* During ssa_prove: ranges already computed, valid while range_stamp
     holds. Direct-mapped; a collision just recomputes. */
  struct SsaRangeMemo *range_memo; uint32_t range_stamp;
  /* Prepared on a worker: string literals wait for ssa_finish_literals.
     literal_uses lists their IR string indexes in encounter order. */
  bool defer_literals;
  bool has_copies; /* true if any value has op == SO_COPY since last ssa_resolve_all */
  bool has_zeromem; /* true if any SO_ZEROMEM value was emitted */
  uint32_t copy_min, copy_max; /* inclusive ID bounds of SO_COPY values when has_copies is true */
  bool cfg_dirty;  /* true if blocks or branch edges changed since last ssa_order */
  bool dom_valid;  /* true if SsaBlock.dom_in/dom_out match the current dominator tree */
  bool has_loops;  /* true if the last ssa_order found any back-edge */
  bool has_ptr_cast; /* conservative guard: disables TBAA if function has ptr cast/bitcast/union/rawptr */
  uint32_t alloc_sym; /* cached symbol of dyn_region_alloc (0=unchecked, UINT32_MAX=none) */
  uint32_t try_alloc_sym; /* cached symbol of dyn_region_try_alloc (0=unchecked, UINT32_MAX=none) */
  uint8_t stats_live; /* 0=unchecked, bit0=checked, bit1=stats, bit2=used, bit3=allocs */
  uint32_t *order_buf; uint32_t order_cap;
  uint32_t *literal_uses; uint32_t literal_use_count, literal_use_capacity;
  /* See ssa_keep and ssa_temp. */
  struct SsaChunk *keep, *temp;
  struct SsaPool *pool;
} Ssa;
static inline void ssa_out_of_memory(Ssa *s) { s->failed = s->out_of_memory = true; }

/* Call argument locations; see ssa_argument. */
enum { SSA_TARGET = 32, SSA_RESULT_POINTER = 33, SSA_STACK = 64, SSA_ILP32_PART = 128 };
/* Records where building stopped, for --opt-remarks. */
#define SSA_GIVE_UP(s) ((s)->unsupported = true, (s)->reason = (s)->reason ? (s)->reason : __LINE__)
/* ---- Memory ----
   A function's arrays come from two chunk arenas. s->keep holds what lives
   until ssa_free; s->temp holds pass scratch, which ssa_prepare rewinds
   (ssa_mark, ssa_rewind) between passes. Released chunks go to the pool of
   the thread that prepared the function, so most functions cost no heap
   calls once it is warm. A pool has one owner: each pipeline worker has its
   own and prepares a fixed share of the functions, so the heap calls of a
   build do not depend on thread timing (tests count and fail them). */
typedef struct SsaChunk {
  struct SsaChunk *next;
  size_t used, size;
  max_align_t bytes[];
} SsaChunk;
typedef struct SsaPool {
  SsaChunk *chunks;
  size_t bytes;
  /* Reusable main arrays: grown with realloc (no leaked copies in s->keep)
     and kept warm on the worker up to SSA_POOL_ARRAY_LIMIT bytes each. */
  SsaValue *values; uint32_t value_cap;
  SsaValLink *val_links;
  SsaExtra *extra; uint32_t extra_cap;
  SsaBlock *blocks; uint32_t block_cap;
  uint32_t *lists; uint32_t list_cap;
  /* ssa_prove's range memo, made on first use. It was thread-local, which
     made every thread the compiler starts, SSA or not, zero 128 KiB. */
  struct SsaRangeMemo *range_memo;
  uint32_t range_stamp;
} SsaPool;
#define SSA_POOL_ARRAY_LIMIT ((size_t)2048 << 10)
typedef struct { SsaChunk *chunk; size_t used; } SsaMark;
enum { SSA_CHUNK_BYTES = 64 * 1024 };
/* Reusable worker scratch pool, drained when parallel SSA work finishes. */
#define SSA_POOL_LIMIT ((size_t)1024 << 10)


typedef struct { int32_t *items; uint32_t count, capacity; } SsaArguments;

typedef struct { uint32_t offset, size; int aux; bool floating; DynType leaf; } SsaPart;
typedef struct {
  uint32_t start, fixed, groups;
  bool indirect, packed, variadic, sret;
  DynType packed_type;
} SsaCallPlan;

#define SSA_MAX_OPERANDS 1600

typedef struct { int32_t base, index; int64_t scale, displacement; } SsaPlace;

enum { SSA_RANGE_MEMO = 8192 };
typedef struct SsaRangeMemo {
  int32_t id;
  uint32_t block, depth, stamp;
  uint64_t lo, hi;
} SsaRangeMemo;

enum { VP_LOAD = 1, VP_LOAD_S8, VP_LOAD_U8, VP_LOAD_S16, VP_LOAD_U16, VP_LOAD_S32, VP_LOAD_U32, VP_STORE, VP_STORE2, VP_STORE3, VP_BCAST, VP_CONST, VP_ADD, VP_SUB, VP_MUL, VP_DIV, VP_SUM, VP_LANES, VP_INDEX, VP_AND, VP_OR, VP_XOR, VP_MUL32, VP_SREM_C, VP_CMP, VP_SELECT, VP_SHL, VP_SHR, VP_SAR, VP_FNEG, VP_SQRT, VP_ADDO, VP_SUBO, VP_MULO };
enum { VP_HEADER = 19, VP_WORDS = 6, VP_MAX_OPS = 64, VP_MAX_BASES = 4, VP_MAX_INPUTS = 8, VP_MAX_SUMS = 4,
       VP_TEMP = 14 /* xmm14 and xmm15 are the emitter's temporaries */ };
typedef struct { uint32_t op, dst, x, y, base, off; } VpOp;

#define A64_CALLER_SAVED (UINT64_C(0x7ffff) | UINT64_C(0xff) << X_XMM0 | UINT64_C(0xffff0000) << X_XMM0)
#define A64_CALLEE_SAVED (UINT64_C(0x1ff80000))

#define WIN64_CALLER_SAVED ((UINT64_C(1) << X_RAX) | (UINT64_C(1) << X_RCX) | (UINT64_C(1) << X_RDX) | (UINT64_C(1) << X_R8) | \
                            (UINT64_C(1) << X_R9) | (UINT64_C(1) << X_R10) | (UINT64_C(1) << X_R11) | UINT64_C(0x3f) << X_XMM0)
#define WIN64_CALLEE_SAVED ((UINT64_C(1) << X_RSI) | (UINT64_C(1) << X_RDI) | (UINT64_C(1) << X_RBX) | \
                            (UINT64_C(1) << X_R12) | (UINT64_C(1) << X_R13) | (UINT64_C(1) << X_R14) | \
                            (UINT64_C(1) << X_R15) | (UINT64_C(0x3ff) << (X_XMM0 + 6)))

#define RV_CALLER_SAVED (UINT64_C(0xf003fce2) | (UINT64_C(0xf003fcff) << X_XMM0))
#define RV_CALLEE_SAVED (UINT64_C(0x0ffc0200))

#define SSA_CALLER_SAVED ((UINT64_C(1) << X_RAX) | (UINT64_C(1) << X_RCX) | (UINT64_C(1) << X_RDX) | (UINT64_C(1) << X_RSI) | \
                          (UINT64_C(1) << X_RDI) | (UINT64_C(1) << X_R8) | (UINT64_C(1) << X_R9) | (UINT64_C(1) << X_R10) | \
                          (UINT64_C(1) << X_R11) | UINT64_C(0xffff) << X_XMM0)

typedef struct { uint32_t position; uint64_t mask; uint32_t block, value; uint64_t cost; bool saveable; } SsaClobber;

typedef struct { uint32_t call, value; int32_t slot; } SsaSave;

typedef struct { uint32_t block, pos; } SsaDeadUse;
typedef struct { uint32_t start, end; int32_t hint; } SsaLive;
typedef struct {
  Ssa *s;
  const uint32_t *order; uint32_t n;
  uint32_t *block_start, *block_end;
  SsaLive *live;
  SsaClobber *clobbers; uint32_t clobber_count;
  uint64_t used_callee;   /* callee-saved registers to preserve */
  uint32_t spill_slots;
  SsaSave *saves; uint32_t save_count; /* sorted by call */
  /* Spilled values cached in a register through one loop; see ssa_cache_loops. */
  struct SsaCache *caches; uint32_t cache_count;
  /* Spilled values held in a free register between uses in one block; see
     ssa_local_splits. Sorted by block order, then first use. */
  struct SsaSplit *splits; uint32_t split_count;
  uint8_t *cache_member; /* cache_count rows of block_count; see SsaCache */
  /* Lazy per-value use index and generation stamps for ssa_dead_over. */
  uint32_t *dead_use_off;
  SsaDeadUse *dead_uses;
  uint32_t *dead_max_pos;
  uint8_t *dead_has_other_blk;
  uint32_t *dead_used, *dead_seen, *dead_work;
  uint32_t dead_stamp;
  uint32_t dead_cached_w;
  bool dead_has_other;
  bool dead_indexed;
  /* Per-value memo of ssa_dead_over(a, id, clobbers[i].position, pos) across
     candidate register checks in ssa_clobber_hits / ssa_clobbered. */
  uint32_t dead_call_id;
  uint8_t *dead_call_cache; /* 0 = unknown, 1 = dead, 2 = live; length clobber_count */
} SsaAlloc;

typedef struct SsaCache { uint32_t value, preheader, evicted; int reg; int32_t evicted_slot; bool carried; } SsaCache;

typedef struct SsaSplit { uint32_t value, block, first, last; int reg; bool defined, stored; } SsaSplit;

typedef struct { int base, index; unsigned scale; int32_t disp; } SsaMemory;

enum { L_REG, L_SLOT, L_OUT, L_CONST, L_FRAME, L_SYM };
typedef struct { uint8_t dst_kind, src_kind, cls; int64_t dst, src; } SsaMove;
typedef struct {
  SsaAlloc *alloc;
  Ssa *s;
  BackendContext *ctx;
  uint32_t frame_bytes, spill_base, save_base, xmm_save_base;
  uint32_t check_origin, check_pos;
  /* Debug index checks: where the index and the limit are, for the
     failure path to report them. */
  bool check_values;
  SsaMove check_index, check_limit;
  struct { size_t at, target; unsigned kind, origin; uint32_t pos; bool values; SsaMove index, limit; } *stub_uses;
  uint32_t stub_use_count, stub_use_capacity;
  size_t *canary_fails;
  uint32_t canary_fail_count, canary_fail_capacity;
  /* Debug information for this emission, applied once the final emission
     succeeds: line rows by statement position, epilogue starts, and where
     the frame is set up. last_pos tracks the statement the code being
     emitted belongs to. */
  struct { size_t pc; const char *path; unsigned line, column; uint32_t pos; uint32_t unroll_scope; bool prologue_end; } *rows; uint32_t row_count, row_capacity;
  size_t *epilogues; uint32_t epilogue_count, epilogue_capacity;
  size_t prologue_pc;
  const uint32_t *rpo; /* RPO block order for DWARF location dataflow */
  size_t call_save_end, call_insn_pc;
  struct { uint32_t local; BackendDwarfLoc loc; } *dwarf_locs;
  uint32_t dwarf_loc_count, dwarf_loc_capacity;
  uint32_t last_pos, cur_unroll_scope; unsigned last_line;
  struct { size_t at; uint32_t block; bool short_branch; } *jumps; uint32_t jump_count, jump_capacity;
  /* From a first emission: block and jump offsets from the function start,
     so the final emission can pick short branches. */
  size_t start, *measured_blocks, *measured_jumps; uint32_t measured_jump_count;
  /* x86-64: the line each loop header starts on (0, 16 or 32 bytes); see
     ssa_loop_alignment. */
  uint8_t *header_align;
  unsigned rv_a, rv_b; /* RISC-V: operands of the comparison the next branch tests */
  struct { size_t at, anchor, rodata; uint32_t block, piece; } *tables; uint32_t table_count, table_capacity;
  size_t anchor;
  size_t call_end; /* text offset just after the last call instruction */
  int32_t flags_cmp; /* fused SO_CMP whose flags are currently live, or -1 */
  Cond flags_cond;
  bool omit_fp; /* pure zero-frame leaf without calls/checks/stack params */
  bool use_rsp; /* x86-64 SysV release: RSP-relative frame, RBP allocatable */
  bool has_avx2; /* x86-64: function executes 256-bit VEX ops; emit vzeroupper at calls/epilogue */
  bool frame_escapes; /* any SO_FRAME address escapes to calls/memory/return */
  /* Hot/cold function splitting (x86-64 Linux ELF release builds). */
  uint32_t first_cold, cur_block;
  size_t cold_start, canary_fail_pc;
  uint8_t *cold_block;
} SsaEmit;

static inline bool ssa_cold_split_enabled(const BackendContext *ctx) {
  return !ctx->debug_mode && !ctx->dwarf && !ctx->trace_table &&
         !ctx->win64 && !ctx->darwin && !ctx->a64 && !ctx->rv64 && !ctx->rv32 && !ctx->t32 &&
         !ctx->runtime_support;
}

#define SSA_XS1 (ctx->win64 ? X_XMM0 + 5u : X_XMM0 + 15u)
#define SSA_XS2 (ctx->win64 ? X_XMM0 + 4u : X_XMM0 + 14u)
#define SSA_XS3 (ctx->win64 ? X_XMM0 + 3u : X_XMM0 + 13u)

#define OP1(a) ((uint32_t)(a) | 1u << 24)
#define OP2(a, b) ((uint32_t)(a) | (uint32_t)(b) << 8 | 2u << 24)
#define OP3(a, b, c) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | 3u << 24)

enum { JCC_O = 0x80, JCC_B = 0x82, JCC_NE = 0x85 };
enum { A_S1 = 16, A_S2 = 17, A_S3 = 15, A_S4 = 14, A_ZR = 31, A_F1 = 31, A_F2 = 30, A_F3 = 29 };
enum { R_S1 = 30, R_S2 = 31, R_S3 = 29, R_S4 = 7, R_T = 28, R_F1 = 31, R_F2 = 30, R_F3 = 29 };

typedef struct SsaPrepared {
  Ssa s;
  SsaAlloc alloc;
  uint32_t *order, n;
  bool ready;          /* allocated (or paired-target lowered) and emittable */
  bool used;           /* consumed by ssa_function */
  double build_ms, optimize_ms, allocate_ms;
  struct SsaEmitted *emitted; /* emitted by a worker into its shard */
} SsaPrepared;

typedef struct SsaEmitted {
  int result;
  bool retry;          /* no memory for the copy once the SSA was released: prepare again */
  bool aligned_entry;
  unsigned char *text; size_t text_length;
  size_t hot_length; /* 0 or text_length when unsplit; < text_length when cold tail splits out */
  struct SsaColdPatch *cold_patches; uint32_t cold_patch_count;
  Elf64_Rela *relocations; size_t relocation_count;
  SsaShard pieces;
  uint32_t *anchors; unsigned anchor_count;
  uint32_t (*unwind_frames)[5]; unsigned unwind_frame_count;
  uint32_t (*arm_epilogues)[2]; unsigned arm_epilogue_count;
  struct TraceRow *trace_rows; size_t trace_row_count; /* debug builds: pcs from the function's start */
  /* With DWARF, what ssa_shard_dwarf recorded, and per local its frame
     offset and scope (zero: the whole function), from the function's start. */
  bool dwarf;
  uint32_t prologue_pc;
  struct SsaShardRow *dwarf_rows; uint32_t dwarf_row_count;
  uint32_t *epilogues; uint32_t epilogue_count;
  uint32_t local_count, *local_offsets;
  size_t *scope_begin, *scope_end;
  double build_ms, optimize_ms, allocate_ms, emit_ms;
} SsaEmitted;

typedef bool (*SsaDriverLoopFn)(void *arg);


/* Target-specific ABI, register-file, and clobber descriptor.
   Generic SSA passes and the register allocator query SsaTarget via
   ssa_target_desc(s) instead of branching on ctx->a64/rv64/win64 or naming
   x86-64 hardware registers directly. */
typedef struct SsaTarget {
  const char *name;
  const unsigned char *gp_order;
  const unsigned char *fp_order;   /* offsets from SSA_FP_BASE */
  uint8_t gp_count;
  uint8_t fp_count;
  int8_t div_hint;                 /* fixed output register for SO_DIV, or -1 */
  int8_t rem_hint;                 /* fixed output register for SO_REM/SO_MULH, or -1 */
  bool is_x64;
  bool is_32bit;
  bool remat_symbols;              /* RIP-relative symbol rematerialization (x86-64) */
  bool fp_contiguous;              /* fp_order == {0..fp_count-1} fast path */
  uint64_t allocatable_mask;       /* precomputed bitmask of allocatable GP + FP regs */
  uint64_t caller_saved;
  uint64_t callee_saved;
  uint64_t fast_gp_caller_mask;    /* optional debug-alloc ctzll fast path, or 0 */
  uint64_t fast_gp_callee_mask;
  uint64_t v256_call_clobber_mask; /* extra volatile FP regs for SC_V256 across calls */
  uint64_t (*op_clobbers)(Ssa *s, const SsaValue *v);
  int (*location_reg)(int location);
  int (*result_reg)(int64_t aux);
} SsaTarget;

extern DYN_THREAD_LOCAL int32_t *ssa_slots[SSA_MAX_OPERANDS];
extern const unsigned char win64_home[4];

typedef struct FnCache FnCache;
void fn_cache_free(FnCache *fc);
bool fn_cache_record_emitted(FnCache *fc, size_t place, const SsaEmitted *m);
void fn_cache_flush(FnCache *fc);
FnCache *fn_cache_open(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, const size_t *functions, size_t count, SsaEmitted **emitted, atomic_bool *ready);

/* ssa_build.c */
uint8_t ssa_compute_region_queries_live(const DynIrProgram *ir);
uint64_t asm_named_registers(const BackendContext *ctx, const AsmBlock *block, uint64_t *written);
void asm_operands(BackendContext *ctx, const DynIrProgram *ir, const DynIrExpr *e, AsmHoleInfo *infos, uint32_t *symbols, AsmHoleValue *values);
size_t asm_pool(const BackendContext *ctx, uint8_t *pool);
void ssa_align_locals(Ssa *s);
uint32_t ssa_block(Ssa *s);
void ssa_branch(Ssa *s, int32_t condition, uint32_t yes, uint32_t no);
void ssa_build(Ssa *s);
void ssa_precompute_const_enum_tags(BackendContext *ctx, const DynIrProgram *ir);
static inline void ssa_note_copy(Ssa *s, uint32_t id) {
  if (!s->has_copies) {
    s->has_copies = true;
    s->copy_min = id;
    s->copy_max = id;
  } else {
    if (id < s->copy_min) s->copy_min = id;
    if (id > s->copy_max) s->copy_max = id;
  }
}
const SsaCallAbi *ssa_call_abi(const Ssa *s, uint32_t id);
bool ssa_call_memory(Ssa *s, DynType type, bool base);
bool ssa_call_parts(Ssa *s, DynType type, bool mode, unsigned *gp, unsigned *fp, AbiPart *parts, unsigned *count, unsigned capacity, bool *indirect);
bool ssa_call_plan(Ssa *s, const DynIrExpr *e, SsaCallPlan *p);
bool ssa_call_result_parts(Ssa *s, DynType type, bool base, SsaPart *parts, unsigned *count);
DynType ssa_call_type(Ssa *s, const DynIrExpr *e, const SsaCallPlan *p, unsigned i);
void ssa_check(Ssa *s, int32_t a, int32_t b, Cond holds, unsigned kind);
uint8_t ssa_class(DynType type);
int32_t ssa_compare(Ssa *s, int32_t a, int32_t b, Cond cond);
int32_t ssa_const(Ssa *s, uint64_t bits, uint8_t cls);
void ssa_copy_aggregate(Ssa *s, int32_t destination, int32_t source, uint32_t size, uint32_t alignment);
uint32_t ssa_deref_bytes(const Ssa *s, int32_t id);
void ssa_edge(Ssa *s, uint32_t from, uint32_t to);
int32_t ssa_emit(Ssa *s, SsaOp op, uint8_t cls, int32_t a, int32_t b, int32_t c, int64_t aux, int64_t aux2);
int32_t ssa_expr(Ssa *s, DynExprId id, int32_t *second, unsigned depth);
int32_t ssa_frame(Ssa *s, uint32_t offset);
void ssa_free(Ssa *s);
int32_t ssa_global_symbol(Ssa *s, uint64_t g);
void *ssa_grow(Ssa *s, void *items, uint32_t *capacity, uint32_t need, size_t size);
void *ssa_grow_temp(Ssa *s, void *items, uint32_t *capacity, uint32_t need, size_t size);
void ssa_initialize(Ssa *s, int32_t destination, DynType type, DynExprId id, unsigned depth);
void ssa_jump(Ssa *s, uint32_t to);
void *ssa_keep(Ssa *s, size_t bytes);
void *ssa_keep_zero(Ssa *s, size_t bytes);
uint32_t ssa_list(Ssa *s, const int32_t *items, uint32_t count);
int32_t ssa_load(Ssa *s, int32_t base, int32_t index, unsigned scale, int64_t offset, int64_t type);
int32_t ssa_local_address(Ssa *s, uint32_t local);
bool ssa_local_index(Ssa *s, uint64_t id, uint32_t *local);
SsaMark ssa_mark(const Ssa *s);
int64_t ssa_memory_type(const DynIrProgram *ir, DynType type);
int32_t ssa_new_phi(Ssa *s, uint32_t block, uint8_t cls);
int32_t ssa_normalize(Ssa *s, int32_t v, DynType type);
bool ssa_packed_type(const DynIrProgram *ir, const DynIrFunction *f);
void ssa_pool_drain(SsaPool *pool);
void ssa_push(Ssa *s, SsaList *list, uint32_t item);
int32_t ssa_read(Ssa *s, uint32_t variable, uint32_t block, uint8_t cls);
uint32_t ssa_reserve(Ssa *s, uint32_t size, uint32_t alignment);
int32_t ssa_resolve(Ssa *s, int32_t v);
void ssa_return_value(Ssa *s, int32_t value, int32_t second);
void ssa_rewind(Ssa *s, SsaMark mark);
void ssa_seal(Ssa *s, uint32_t block);
void ssa_set_local(Ssa *s, uint32_t local, int32_t value, int32_t second);
void ssa_set_value_pos(Ssa *s, uint32_t id, uint32_t pos);
uint32_t ssa_check_origin(const Ssa *s, uint32_t id);
void ssa_set_check_origin(Ssa *s, uint32_t id, uint32_t origin);
void ssa_ensure_uses(Ssa *s, uint32_t need);
bool ssa_init_alloc_arrays(Ssa *s);
static inline int ssa_reg(const Ssa *s, uint32_t id) {
  return (s->val_reg && id < s->val_alloc_cap) ? (int)s->val_reg[id] : -1;
}
static inline int32_t ssa_slot(const Ssa *s, uint32_t id) {
  return (s->val_slot && id < s->val_alloc_cap) ? s->val_slot[id] : -1;
}
static inline int ssa_vreg(const Ssa *s, const SsaValue *v) {
  return ssa_reg(s, (uint32_t)(v - s->values));
}
static inline int32_t ssa_vslot(const Ssa *s, const SsaValue *v) {
  return ssa_slot(s, (uint32_t)(v - s->values));
}
static inline void ssa_set_reg(Ssa *s, uint32_t id, int reg) { s->val_reg[id] = (int8_t)reg; }
static inline void ssa_set_slot(Ssa *s, uint32_t id, int32_t slot) { s->val_slot[id] = slot; }
SsaExtra *ssa_ensure_extra(Ssa *s, SsaValue *v);
void ssa_clone_extra(Ssa *s, uint32_t dst_id);
static inline int64_t ssa_aux(const Ssa *s, const SsaValue *v) {
  return v->has_extra ? s->extra[(uint32_t)v->aux32].aux : (int64_t)v->aux32;
}
static inline int64_t ssa_aux2(const Ssa *s, const SsaValue *v) {
  return v->has_extra ? s->extra[(uint32_t)v->aux32].aux2 : (int64_t)v->aux2_32;
}
static inline uint32_t ssa_val_list(const Ssa *s, const SsaValue *v) {
  return v->has_extra ? s->extra[(uint32_t)v->aux32].list : 0u;
}
static inline uint32_t ssa_val_count(const Ssa *s, const SsaValue *v) {
  return v->has_extra ? s->extra[(uint32_t)v->aux32].count : 0u;
}
static inline void ssa_set_aux(Ssa *s, SsaValue *v, int64_t val) {
  if (v->has_extra) { s->extra[(uint32_t)v->aux32].aux = val; return; }
  if (val >= INT32_MIN && val <= INT32_MAX) { v->aux32 = (int32_t)val; return; }
  SsaExtra *ex = ssa_ensure_extra(s, v);
  if (ex) ex->aux = val;
}
static inline void ssa_set_aux2(Ssa *s, SsaValue *v, int64_t val) {
  if (v->has_extra) { s->extra[(uint32_t)v->aux32].aux2 = val; return; }
  if (val >= INT32_MIN && val <= INT32_MAX) { v->aux2_32 = (int32_t)val; return; }
  SsaExtra *ex = ssa_ensure_extra(s, v);
  if (ex) ex->aux2 = val;
}
static inline void ssa_set_val_list(Ssa *s, SsaValue *v, uint32_t list) {
  if (!v->has_extra && !list) return;
  SsaExtra *ex = ssa_ensure_extra(s, v);
  if (ex) ex->list = list;
}
static inline void ssa_set_val_count(Ssa *s, SsaValue *v, uint32_t count) {
  if (!v->has_extra && !count) return;
  SsaExtra *ex = ssa_ensure_extra(s, v);
  if (ex) ex->count = count;
}
static inline void ssa_set_list(Ssa *s, SsaValue *v, uint32_t list, uint32_t count) {
  if (!v->has_extra && !list && !count) return;
  SsaExtra *ex = ssa_ensure_extra(s, v);
  if (ex) { ex->list = list; ex->count = count; }
}
/* Intrusive doubly-linked value list operations on SsaBlock (O(1) insert/remove/splice). */
static inline void ssa_block_init_values(SsaBlock *b) {
  b->first_val = b->last_val = -1;
  b->val_count = 0;
}
static inline void ssa_block_clear(Ssa *s, uint32_t b) {
  SsaBlock *blk = &s->blocks[b];
  blk->first_val = blk->last_val = -1;
  blk->val_count = 0;
}
static inline void ssa_block_append(Ssa *s, uint32_t b, uint32_t id) {
  SsaBlock *blk = &s->blocks[b];
  int32_t last = blk->last_val;
  s->val_links[id].prev = last;
  s->val_links[id].next = -1;
  if (last >= 0) s->val_links[last].next = (int32_t)id;
  else blk->first_val = (int32_t)id;
  blk->last_val = (int32_t)id;
  ++blk->val_count;
  s->values[id].block = b;
}
static inline void ssa_block_prepend(Ssa *s, uint32_t b, uint32_t id) {
  SsaBlock *blk = &s->blocks[b];
  int32_t first = blk->first_val;
  s->val_links[id].prev = -1;
  s->val_links[id].next = first;
  if (first >= 0) s->val_links[first].prev = (int32_t)id;
  else blk->last_val = (int32_t)id;
  blk->first_val = (int32_t)id;
  ++blk->val_count;
  s->values[id].block = b;
}
static inline void ssa_block_insert_before(Ssa *s, uint32_t b, int32_t before, uint32_t id) {
  if (before < 0) { ssa_block_append(s, b, id); return; }
  SsaBlock *blk = &s->blocks[b];
  int32_t prev = s->val_links[before].prev;
  s->val_links[id].prev = prev;
  s->val_links[id].next = before;
  s->val_links[before].prev = (int32_t)id;
  if (prev >= 0) s->val_links[prev].next = (int32_t)id;
  else blk->first_val = (int32_t)id;
  ++blk->val_count;
  s->values[id].block = b;
}
static inline void ssa_block_insert_after(Ssa *s, uint32_t b, int32_t after, uint32_t id) {
  if (after < 0) { ssa_block_prepend(s, b, id); return; }
  SsaBlock *blk = &s->blocks[b];
  int32_t next = s->val_links[after].next;
  s->val_links[id].prev = after;
  s->val_links[id].next = next;
  s->val_links[after].next = (int32_t)id;
  if (next >= 0) s->val_links[next].prev = (int32_t)id;
  else blk->last_val = (int32_t)id;
  ++blk->val_count;
  s->values[id].block = b;
}
static inline void ssa_block_unlink(Ssa *s, uint32_t b, uint32_t id) {
  SsaBlock *blk = &s->blocks[b];
  int32_t prev = s->val_links[id].prev;
  int32_t next = s->val_links[id].next;
  if (prev >= 0) s->val_links[prev].next = next;
  else blk->first_val = next;
  if (next >= 0) s->val_links[next].prev = prev;
  else blk->last_val = prev;
  s->val_links[id].prev = -1;
  s->val_links[id].next = -1;
  --blk->val_count;
}
static inline void ssa_block_splice_append(Ssa *s, uint32_t dst, uint32_t src) {
  SsaBlock *sb = &s->blocks[src];
  if (sb->first_val < 0) return;
  for (int32_t id = sb->first_val; id >= 0; id = s->val_links[id].next) s->values[id].block = dst;
  SsaBlock *db = &s->blocks[dst];
  if (db->last_val >= 0) {
    s->val_links[db->last_val].next = sb->first_val;
    s->val_links[sb->first_val].prev = db->last_val;
  } else {
    db->first_val = sb->first_val;
  }
  db->last_val = sb->last_val;
  db->val_count += sb->val_count;
  sb->first_val = sb->last_val = -1;
  sb->val_count = 0;
}
#define SSA_FOR_VAL(s, blk, id) \
  for (int32_t id = (blk)->first_val; id >= 0; id = (s)->val_links[id].next)
#define SSA_FOR_VAL_SAFE(s, blk, id, nxt) \
  for (int32_t id = (blk)->first_val, nxt = id >= 0 ? (s)->val_links[id].next : -1; \
       id >= 0; id = nxt, nxt = id >= 0 ? (s)->val_links[id].next : -1)
static inline uint32_t ssa_uses(const Ssa *s, uint32_t id) {
  return id < s->val_uses_cap ? s->val_uses[id] : 0u;
}
static inline void ssa_set_uses(Ssa *s, uint32_t id, uint32_t n) {
  if (id >= s->val_uses_cap) ssa_ensure_uses(s, id + 1);
  if (!s->failed) s->val_uses[id] = n;
}
static inline void ssa_add_uses(Ssa *s, uint32_t id, uint32_t delta) {
  if (id >= s->val_uses_cap) ssa_ensure_uses(s, id + 1);
  if (!s->failed) s->val_uses[id] += delta;
}
int32_t ssa_store(Ssa *s, int32_t base, int32_t index, unsigned scale, int64_t offset, int64_t type, int32_t value);
void ssa_store_bytes(Ssa *s, int32_t address, uint32_t offset, uint32_t size, int32_t value);
void ssa_store_value(Ssa *s, int32_t address, DynType type, int32_t value, int32_t second);
bool ssa_struct_parts(Ssa *s, DynType type, SsaPart *parts, unsigned *count);
int32_t ssa_symbol(Ssa *s, unsigned symbol, int kind, int64_t offset);
void *ssa_temp(Ssa *s, size_t bytes);
void *ssa_temp_zero(Ssa *s, size_t bytes);
int32_t ssa_temporary(Ssa *s, DynType type);
int32_t ssa_value(Ssa *s, uint32_t block, SsaOp op, uint8_t cls, int32_t a, int32_t b, int32_t c, int64_t aux, int64_t aux2);
uint32_t ssa_value_pos(const Ssa *s, uint32_t id);
uint32_t *ssa_words(Ssa *s, uint32_t count);
void ssa_write(Ssa *s, uint32_t variable, int32_t value);

/* ssa_opt.c */
bool ssa_bitmask_chain(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_can_bypass_block(Ssa *s, uint32_t b, uint32_t to);
bool ssa_clone_asm(Ssa *s, int32_t copy);
void ssa_collapse_single_phis(Ssa *s, uint32_t block_id);
bool ssa_cse(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_dominates(Ssa *s, uint32_t a, uint32_t b);
void ssa_dominator_numbers(Ssa *s, const uint32_t *order, uint32_t n, uint32_t *enter, uint32_t *leave, uint32_t *child, uint32_t *sibling, uint32_t *stack);
void ssa_dominators(Ssa *s, const uint32_t *order, uint32_t n);
void ssa_drop_pred(Ssa *s, uint32_t b, uint32_t from);
void ssa_drop_pred_edge(Ssa *s, uint32_t block_id, uint32_t pred_index);
bool ssa_float_loads(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_fold(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_is_const(Ssa *s, int32_t id, uint64_t *value);
static inline bool ssa_u64_pow2_mul(Ssa *s, const SsaValue *v, int32_t *var_out, unsigned *shift_out) {
  if (v->op != SO_MULO || ssa_aux2(s, v) || v->w32 || v->a < 0 || v->b < 0) return false;
  uint64_t c = 0;
  int32_t other = -1;
  if (ssa_is_const(s, v->b, &c) && c >= 2 && (c & (c - 1)) == 0) other = v->a;
  else if (ssa_is_const(s, v->a, &c) && c >= 2 && (c & (c - 1)) == 0) other = v->b;
  if (other < 0) return false;
  if (var_out) *var_out = other;
  if (shift_out) *shift_out = (unsigned)__builtin_ctzll(c);
  return true;
}
uint32_t ssa_operands(Ssa *s, uint32_t id, int32_t **slots, uint32_t capacity);
uint32_t *ssa_order(Ssa *s, uint32_t *count);
SsaPlace ssa_place(Ssa *s, const SsaValue *v);
bool ssa_places_disjoint(Ssa *s, SsaPlace a, uint64_t a_bytes, uint8_t a_tbaa, SsaPlace b, uint64_t b_bytes, uint8_t b_tbaa);
int32_t ssa_ptr_root(Ssa *s, int32_t id);
int32_t ssa_ptr_root_off(Ssa *s, int32_t id, int64_t *offset, bool *exact);
bool ssa_pure(const Ssa *s, const SsaValue *v);
void ssa_replace(Ssa *s, uint32_t id, int32_t with);
bool ssa_verify(Ssa *s, const uint32_t *order, uint32_t n, const char *stage);
void ssa_resolve_all(Ssa *s);
int32_t ssa_resolve_fast(const SsaValue *values, int32_t v);
bool ssa_reuse_loads(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_same_place(const Ssa *s, SsaPlace x, SsaPlace y);
bool ssa_sccp(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_selects(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_split_bool_branches(Ssa *s, const uint32_t *initial_order, uint32_t initial_n);
void ssa_split_edges(Ssa *s);
bool ssa_strength(Ssa *s, const uint32_t *order, uint32_t n);
uint32_t ssa_successor(const Ssa *s, const SsaBlock *b, uint32_t i);
uint32_t ssa_successors(const Ssa *s, const SsaBlock *b);
bool ssa_thread_conditions(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_thread_switch(Ssa *s, uint32_t b);
bool ssa_unswitch(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_value_writes(const SsaValue *v);
bool x86_lea_target(const Ssa *s);
uint32_t ssa_region_alloc_sym(Ssa *s);
bool ssa_is_fresh_region_alloc(Ssa *s, int32_t id);

/* ssa_mem.c */
bool ssa_coalesce_checks(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_dead_zeromem(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_dse(Ssa *s, const uint32_t *order, uint32_t n);
uint64_t ssa_divide_wide(uint64_t high, uint64_t d, uint64_t *remainder);
void ssa_divisions(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_established(Ssa *s, uint32_t block, uint32_t before, int32_t a, int32_t b, Cond cond);
bool ssa_forward(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_frame_offset(Ssa *s, int32_t id, int64_t *offset);
unsigned ssa_low_zero_bits(uint64_t x, unsigned cap);
static inline Cond ssa_negate(Cond c) { return (Cond)(c ^ 1); }
static inline Cond ssa_swap(Cond c) {
  switch (c) {
  case CC_B: return CC_A; case CC_A: return CC_B; case CC_BE: return CC_AE; case CC_AE: return CC_BE;
  case CC_L: return CC_G; case CC_G: return CC_L; case CC_LE: return CC_GE; case CC_GE: return CC_LE;
  default: return c;
  }
}
bool ssa_prove(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_coalesce_bounds_checks(Ssa *s, const uint32_t *order, uint32_t n);
void ssa_range(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth);
void ssa_range_ctx_begin(Ssa *s, const uint32_t *order, uint32_t n);
void ssa_range_ctx_end(Ssa *s);
int32_t ssa_region(Ssa *s, int64_t offset);
bool ssa_select_min_of(Ssa *s, int32_t id, int32_t *out_a, int32_t *out_b);
bool ssa_small_copies(Ssa *s, const uint32_t *order, uint32_t n);

/* ssa_loop.c */
bool ssa_accumulate(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_addressing(Ssa *s, const uint32_t *order, uint32_t n);
void ssa_compact_frame(Ssa *s, const uint32_t *order, uint32_t n);
void ssa_dce(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_dom_pair(const Ssa *s, uint32_t a, uint32_t b);
void ssa_fold_combined_addresses(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_hoist(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_immutable_symbol(Ssa *s, int32_t id);
bool ssa_jam(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_pairs(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_remat_sym(const Ssa *s, const SsaValue *v);
static inline bool ssa_remat_frame_lea(const Ssa *s, const SsaValue *v, int32_t *out_off) {
  if (s->ctx->rv32 || s->ctx->t32 || v->op != SO_LEA || v->retain_constant || v->a < 0 || v->b >= 0) return false;
  const SsaValue *base = &s->values[v->a];
  if (base->op != SO_FRAME) return false;
  int64_t total = ssa_aux(s, base) + ssa_aux(s, v);
  if (total < INT32_MIN / 2 || total > INT32_MAX / 2) return false;
  if (out_off) *out_off = (int32_t)total;
  return true;
}
bool ssa_self_inline(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_vloops(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_version_alias_loops(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_unroll_scalar(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_zero_loops(Ssa *s, const uint32_t *order, uint32_t n);

/* ssa_regalloc.c */
const SsaTarget *ssa_target_for_ctx(const BackendContext *ctx, bool use_rsp);
static inline const SsaTarget *ssa_target_desc(const Ssa *s) {
  return ssa_target_for_ctx(s->ctx, s->use_rsp);
}
static inline bool ssa_target_allocatable(const SsaTarget *t, unsigned reg) {
  return reg < 64 && ((t->allocatable_mask >> reg) & 1u) != 0;
}
bool ssa_allocate(SsaAlloc *a);
void ssa_cache_loops(SsaAlloc *a);
uint64_t ssa_caller_saved(const BackendContext *ctx);
bool ssa_can_use_rsp(const Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_debug_allocate(SsaAlloc *a);
void ssa_hints(SsaAlloc *a);
bool ssa_intervals(SsaAlloc *a);
void ssa_local_splits(SsaAlloc *a);
bool ssa_located(const Ssa *s, const SsaValue *v);
int ssa_location_register(const BackendContext *ctx, int location);
void ssa_loop_depths(Ssa *s, const uint32_t *order, uint32_t n);
void ssa_mark_cold(Ssa *s, const uint32_t *order, uint32_t n);
int ssa_result_register(const BackendContext *ctx, int64_t aux);

/* ssa_emit_x86.c */
size_t asm_lines(const DynIrString *text, const char **lines, size_t *lengths, size_t capacity);
bool asm_place(BackendContext *ctx, const DynIrProgram *ir, DynExprId expression, const AsmHoleInfo *infos, const AsmHoleValue *values, const uint32_t *symbols, size_t limit);
uint8_t asm_target_arch(const BackendContext *ctx);
void ssa_asm_emit(SsaEmit *e, SsaValue *v);
void ssa_call_emit(SsaEmit *e, SsaBlock *block, int32_t *cur);
void ssa_check_values(SsaEmit *e, const SsaValue *v);
bool ssa_is_rotatable_header(const Ssa *s, const SsaBlock *h);
uint32_t *ssa_cold_layout(Ssa *s, const SsaAlloc *a, const uint32_t *order, uint32_t n);
bool ssa_combine_byte_cmps(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_combine_loads(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_combine_stores(Ssa *s, const uint32_t *order, uint32_t n);
void ssa_debug_position(SsaEmit *e, uint32_t pos);
void ssa_destination(SsaEmit *e, SsaMove *m, int32_t id);
bool ssa_drop_extensions(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_emit_function(SsaEmit *e, const uint32_t *order, uint32_t n);
void ssa_fuse(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_contract_fma(Ssa *s, const uint32_t *order, uint32_t n);
unsigned ssa_get(SsaEmit *e, int32_t id, unsigned scratch);
void ssa_late_lea(Ssa *s, const uint32_t *order, uint32_t n);
void ssa_narrow32(Ssa *s, const uint32_t *order, uint32_t n);
void ssa_parallel(SsaEmit *e, SsaMove *moves, uint32_t count);
void ssa_put(SsaEmit *e, const SsaValue *v, unsigned reg);
void ssa_rotate64(Ssa *s, const uint32_t *order, uint32_t n);
void ssa_sink_cold(Ssa *s, const uint32_t *order, uint32_t n);
SsaMove ssa_source(SsaEmit *e, int32_t id);
unsigned ssa_target(SsaEmit *e, const SsaValue *v);
void x86_mem_op(BackendContext *ctx, int prefix, bool w, uint32_t opcode, unsigned reg, SsaMemory m, bool byte_reg);
void x86_move_immediate(BackendContext *ctx, unsigned reg, uint64_t n);
void x86_reg_op(BackendContext *ctx, int prefix, bool w, uint32_t opcode, unsigned reg, unsigned rm, bool byte_reg);

/* ssa_driver.c */
void *ssa_copy_out(char *block, size_t *at, const void *from, size_t count, size_t size);
bool ssa_finalize_cold_text(BackendContext *ctx);
int ssa_function(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, const DynIrFunction *f);
bool ssa_global_initializer(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir);
bool ssa_pass_on(const char *name);
void ssa_pipeline_done(BackendContext *ctx, size_t index);
bool ssa_pipeline_run(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, SsaDriverLoopFn drive, void *arg);
void ssa_pipeline_stop(BackendContext *ctx);
void ssa_pipeline_wait(BackendContext *ctx, size_t index);

/* ssa_wide.c */
int32_t ssa_float_to_i128(Ssa *s, DynType from, DynType to, int32_t v, int32_t *hi_out);
int32_t ssa_i128_binary(Ssa *s, DynType operand_type, DynOperator op, bool wrap, int32_t a_lo, int32_t a_hi, int32_t b_lo, int32_t b_hi, int32_t *hi_out);
void ssa_i128_neg_pair(Ssa *s, int32_t lo, int32_t hi, int32_t *out_lo, int32_t *out_hi);
int32_t ssa_i128_to_float(Ssa *s, DynType from, DynType to, int32_t lo, int32_t hi);

/* ssa_simd.c */
void ssa_simd_assign_op(Ssa *s, int32_t target_addr, DynType vtype, DynOperator op, int32_t rhs_addr);
int32_t ssa_simd_binary(Ssa *s, DynType vtype, DynOperator op, int32_t lhs_addr, int32_t rhs_addr);
int32_t ssa_simd_splat(Ssa *s, DynType vtype, int32_t elem_val);
int32_t ssa_simd_unary(Ssa *s, DynType vtype, DynOperator op, int32_t src_addr);

/* ssa_simd_promote.c */
bool ssa_promote_simd(Ssa *s, const uint32_t *order, uint32_t n);

/* ssa_sroa.c */
enum { SSA_REGION_ESCAPED = 1, SSA_REGION_READ = 2, SSA_REGION_SIMD = 4 };
bool ssa_classify_regions(Ssa *s, const uint32_t *order, uint32_t n, uint8_t *state);
int32_t ssa_region_access(Ssa *s, int32_t address, int64_t disp, uint64_t size, uint32_t *at, bool *inside);
uint64_t ssa_access_size(const Ssa *s, const SsaValue *v);
bool ssa_sroa(Ssa *s, const uint32_t *order, uint32_t n);
bool ssa_address_facts(Ssa *s, int32_t id, unsigned *align, bool guard, unsigned depth);
int32_t ssa_insert(Ssa *s, uint32_t b, int32_t before, SsaOp op, int32_t a, int32_t c, int64_t aux, int64_t aux2);
uint64_t ssa_extend(uint64_t x, unsigned bits, bool sign);
bool ssa_condition_holds(Cond cond, uint64_t a, uint64_t b);
bool ssa_imm32(Ssa *s, int32_t id, int32_t *out);

/* ssa_simd_emit.c */
void ssa_simd_cmp_x64(SsaEmit *e, SsaValue *v);
void ssa_simd_emit_x64(SsaEmit *e, SsaValue *v);
void ssa_vop_emit_x64(SsaEmit *e, SsaValue *v);
void x86_vex_mem(BackendContext *ctx, unsigned map, bool w, unsigned pp, bool l256,
                 unsigned reg, unsigned vvvv, uint8_t opcode, SsaMemory m);
void x86_vex_reg(BackendContext *ctx, unsigned map, bool w, unsigned pp, bool l256,
                 unsigned reg, unsigned vvvv, uint8_t opcode, unsigned rm);

/* ssa_a64.c */
void a64s_add_immediate(BackendContext *ctx, unsigned rd, unsigned rn, int64_t n);
Cond a64s_compare(SsaEmit *e, int32_t a, int32_t b, Cond cond, bool w32);
void a64s_emit_value(SsaEmit *e, SsaBlock *block, int32_t *cur);
unsigned a64s_get(SsaEmit *e, int32_t id, unsigned scratch);
void a64s_immediate(BackendContext *ctx, unsigned reg, uint64_t n);
void a64s_memory(BackendContext *ctx, unsigned bits, bool sign, bool floating, bool store, unsigned rt, SsaMemory m);
void a64s_mov(BackendContext *ctx, unsigned to, unsigned from);
void a64s_slot_access(BackendContext *ctx, bool store, unsigned reg, SsaMemory m);
void a64s_store_outgoing(SsaEmit *e, int32_t value, uint32_t offset, unsigned width);
void a64s_transfer(SsaEmit *e, uint8_t dst_kind, int64_t dst, uint8_t src_kind, int64_t src, uint8_t cls);

/* ssa_rv64.c */
void rvs_add_immediate(BackendContext *ctx, unsigned rd, unsigned rn, int64_t n);
size_t rvs_branch(SsaEmit *e, int condition, bool short_branch);
Cond rvs_compare(SsaEmit *e, int32_t a, int32_t b, Cond cond);
void rvs_emit_value(SsaEmit *e, SsaBlock *block, int32_t *cur);
unsigned rvs_get(SsaEmit *e, int32_t id, unsigned scratch);
void rvs_patch_near(BackendContext *ctx, size_t at, size_t target);
void rvs_slot_access(BackendContext *ctx, bool store, unsigned reg, SsaMemory m);
void rvs_transfer(SsaEmit *e, uint8_t dst_kind, int64_t dst, uint8_t src_kind, int64_t src, uint8_t cls);

/* ssa_32.c */
bool ssa32_boundary(Ssa *s, bool live);
int ssa32_function(SsaEmit *emit, const uint32_t *order, uint32_t n);
void ssa32_parameters(Ssa *s);
bool ssa32_signature(Ssa *s);

/* Wasm SSA helpers (ssa_build.c / ssa_driver.c) */
bool ssa_wasm_agg(const DynIrProgram *ir, DynType t);
DynType ssa_wasm_flat(const DynIrProgram *ir, DynType t);
bool ssa_wasm_sret(const DynIrProgram *ir, DynType t);
bool ssa_prepare_wasm(Ssa *s, const DynSource *source, uint32_t **order_out, uint32_t *n_out);

#endif
