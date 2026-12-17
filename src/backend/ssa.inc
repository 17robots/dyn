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

enum { SSA_UNSUPPORTED, SSA_EMITTED, SSA_FAILED };

/* Register ids: 0-31 general registers, 32-63 floating registers. */
enum { X_RAX = 0, X_RCX = 1, X_RDX = 2, X_RBX = 3, X_RSP = 4, X_RBP = 5, X_RSI = 6, X_RDI = 7,
       X_R8 = 8, X_R9 = 9, X_R10 = 10, X_R11 = 11, X_R12 = 12, X_R13 = 13, X_R14 = 14, X_R15 = 15, X_XMM0 = 32,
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
  SO_NEG, SO_NOT,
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
  SO_SIMD,       /* First-class SIMD op: dst a = b op c (or unary b); aux: DynType, aux2: DynOperator */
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
  SO_COUNT
} SsaOp;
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
  uint8_t op, cls, cond, scale;
  bool effect, dead, fused, retain_constant;
  /* x86-64 and AArch64, set by ssa_narrow32 just before allocation: w32
     emits the operation on 32-bit registers, so its result is zero-extended
     from 32 bits; rotate (op SO_SHR) emits ROR by the constant b, on 32 bits
     with w32 and on 64 bits without (ssa_rotate64). */
  bool w32, rotate;
  int32_t a, b, c;
  int64_t aux, aux2;
  uint32_t block, list, count, uses, check_origin;
  bool element_address; /* &xs[i]: bounds-checked, so neither nil nor misaligned */
  uint8_t element_align; /* log2 of that element's alignment */
  uint8_t tbaa;          /* TBAA_* class for SO_LOAD / SO_STORE */
  /* SO_CALL on x86-64: float results on the x87 stack, popped right after
     the call. Bits 0-1 count them; bit 2 + j marks part j as f32. */
  uint8_t x87;
  /* SO_CALL through a pointer to a C variadic function on System V x86-64:
     the vector register count plus one, for AL. */
  uint8_t al_count;
  /* ILP32 calls retain original signature identity and {type, first, count}
     groups separately from the optimizer's flattened operand triples. */
  uint32_t abi_expr, abi_groups, abi_group_count;
  int32_t reg, slot, hint; /* hint: a value whose register this one prefers */
  uint32_t start, end; /* live interval */
  /* 1 + the source byte of the statement that built this value, or 0.
     Debug builds turn changes of it into line rows for the debugger and
     for stack traces. */
  uint32_t pos;
} SsaValue;
typedef struct {
  uint32_t *items; uint32_t count, capacity;
} SsaList;
enum { SB_PLAIN, SB_IF, SB_RETURN, SB_EXIT,
       SB_SWITCH /* jump table on control: lists[table] = minimum, entries, default, targets... */ };
typedef struct {
  SsaList values, preds;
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
  size_t at;           /* emitted text offset */
} SsaBlock;
typedef struct { uint64_t key; int32_t value; } SsaDef;
typedef struct { uint32_t block, variable, phi; } SsaPending;
typedef struct { uint32_t id, exit, next; unsigned depth, defer_base; } SsaLoop;
typedef struct { uint32_t offset, size; } SsaRegion; /* one ssa_reserve, offset below FP */
typedef struct { DynExprId expression; uint32_t variable; } SsaCapture;

typedef struct {
  BackendContext *ctx;
  const DynIrProgram *ir;
  const DynIrFunction *f;
  SsaValue *values; uint32_t value_count, value_capacity;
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
  uint32_t pos;         /* see SsaValue.pos */
  /* Debug information: where each local is visible, as 1 + source bytes
     [scope_low, scope_high]; 0 when it is visible in the whole function. */
  uint32_t *scope_low, *scope_high;
  /* Pending defers, innermost last; while they run, `unwinding` is set and
     simple deferred calls read the arguments captured at the defer. */
  uint32_t defers[MAX_DEFERS]; unsigned defer_count;
  bool unwinding;
  SsaCapture *captures; uint32_t capture_count, capture_capacity;
  uint32_t x87_offset; /* two eight-byte slots for x87 results, or 0 */
  /* Self tail calls jump back here instead of calling: the block after the
     parameters, plus one, or 0. tail_last: a void function's final call
     statement, plus one, which is in tail position too. */
  uint32_t tail_entry, tail_last;
  /* During ssa_prove: for each value, the blocks whose entry fact (see
     ssa_fact) compares it, as fact_blocks[fact_start[v]..fact_start[v + 1]). */
  uint32_t *fact_start, *fact_blocks; uint32_t fact_value_count;
  uint32_t *dom_enter, *dom_leave; /* dominator tree DFS interval per block */
  /* During ssa_prove: ranges already computed, valid while range_stamp
     holds. Direct-mapped; a collision just recomputes. */
  struct SsaRangeMemo *range_memo; uint32_t range_stamp;
  /* Prepared on a worker: string literals wait for ssa_finish_literals.
     literal_uses lists their IR string indexes in encounter order. */
  bool defer_literals;
  bool has_copies; /* true if any value has op == SO_COPY since last ssa_resolve_all */
  bool has_ptr_cast; /* conservative guard: disables TBAA if function has ptr cast/bitcast/union/rawptr */
  uint32_t alloc_sym; /* cached symbol of dyn_region_alloc (0=unchecked, UINT32_MAX=none) */
  uint32_t *literal_uses; uint32_t literal_use_count, literal_use_capacity;
  /* See ssa_keep and ssa_temp. */
  struct SsaChunk *keep, *temp;
  struct SsaPool *pool;
} Ssa;
static void ssa_out_of_memory(Ssa *s) { s->failed = s->out_of_memory = true; }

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
  /* ssa_prove's range memo, made on first use. It was thread-local, which
     made every thread the compiler starts, SSA or not, zero 128 KiB. */
  struct SsaRangeMemo *range_memo;
  uint32_t range_stamp;
} SsaPool;
typedef struct { SsaChunk *chunk; size_t used; } SsaMark;
enum { SSA_CHUNK_BYTES = 64 * 1024 };
/* Four chunks: most functions fit, so a warm pool still makes no heap
   calls. A pool keeps what its largest function used, up to this limit,
   and every worker has one: with 4 MiB, twelve workers held 7 MiB more at
   the end of a release build of the DNA editor, for no time saved. */
#define SSA_POOL_LIMIT ((size_t)256 << 10)
static SsaChunk *ssa_chunk(Ssa *s, size_t need) {
  SsaPool *pool = s->pool;
  for (SsaChunk **at = pool ? &pool->chunks : NULL; at && *at; at = &(*at)->next) {
    if ((*at)->size < need) continue;
    SsaChunk *chunk = *at;
    *at = chunk->next;
    pool->bytes -= chunk->size;
    chunk->used = 0;
    return chunk;
  }
  size_t size = need < SSA_CHUNK_BYTES ? SSA_CHUNK_BYTES : need;
  SsaChunk *chunk = size > SIZE_MAX - sizeof(SsaChunk) ? NULL : malloc(sizeof(SsaChunk) + size);
  if (!chunk) { ssa_out_of_memory(s); return NULL; }
  chunk->used = 0;
  chunk->size = size;
  return chunk;
}
/* Gives a list of chunks back to the pool, or to the heap past its limit. */
static void ssa_chunks_release(SsaPool *pool, SsaChunk *chunks) {
  while (chunks) {
    SsaChunk *next = chunks->next;
    if (pool && pool->bytes + chunks->size <= SSA_POOL_LIMIT) {
      chunks->next = pool->chunks;
      pool->chunks = chunks;
      pool->bytes += chunks->size;
    } else free(chunks);
    chunks = next;
  }
}
static void ssa_pool_drain(SsaPool *pool) {
  ssa_chunks_release(NULL, pool->chunks);
  pool->chunks = NULL;
  pool->bytes = 0;
  free(pool->range_memo);
  pool->range_memo = NULL;
  pool->range_stamp = 0;
}
static void *ssa_alloc_in(Ssa *s, SsaChunk **arena, size_t bytes, size_t align) {
  SsaChunk *chunk = *arena;
  size_t at = chunk ? (chunk->used + align - 1) & ~(align - 1) : 0;
  if (!chunk || at > chunk->size || chunk->size - at < bytes) {
    chunk = ssa_chunk(s, bytes);
    if (!chunk) return NULL;
    chunk->next = *arena;
    *arena = chunk;
    at = 0;
  }
  chunk->used = at + bytes;
  return (unsigned char *)chunk->bytes + at;
}
/* Arrays that live as long as the function. */
static void *ssa_keep(Ssa *s, size_t bytes) { return ssa_alloc_in(s, &s->keep, bytes, 16); }
static void *ssa_keep_zero(Ssa *s, size_t bytes) {
  void *items = ssa_keep(s, bytes);
  if (items) memset(items, 0, bytes);
  return items;
}
/* Scratch of the current pass. */
static void *ssa_temp(Ssa *s, size_t bytes) { return ssa_alloc_in(s, &s->temp, bytes, 16); }
static void *ssa_temp_zero(Ssa *s, size_t bytes) {
  void *items = ssa_temp(s, bytes);
  if (items) memset(items, 0, bytes);
  return items;
}
static SsaMark ssa_mark(const Ssa *s) { return (SsaMark){s->temp, s->temp ? s->temp->used : 0}; }
static void ssa_rewind(Ssa *s, SsaMark mark) {
  SsaChunk *extra = NULL;
  while (s->temp && s->temp != mark.chunk) {
    SsaChunk *chunk = s->temp;
    s->temp = chunk->next;
    chunk->next = extra;
    extra = chunk;
  }
  if (s->temp) s->temp->used = mark.used;
  ssa_chunks_release(s->pool, extra);
}
/* Moves items to room for at least `need` elements, extending in place when
   they end their chunk. Old storage stays in the arena until it is freed. */
static void *ssa_grow_in(Ssa *s, SsaChunk **arena, void *items, uint32_t *capacity, uint32_t need, size_t size) {
  if (need <= *capacity) return items;
  uint32_t next = *capacity ? *capacity : 64;
  while (next < need) {
    if (next > UINT32_MAX / 2) { s->failed = true; return items; }
    next *= 2;
  }
  size_t old_bytes = (size_t)*capacity * size, bytes = (size_t)next * size;
  SsaChunk *chunk = *arena;
  if (items && chunk && (unsigned char *)items + old_bytes == (unsigned char *)chunk->bytes + chunk->used &&
      chunk->size - chunk->used >= bytes - old_bytes) {
    chunk->used += bytes - old_bytes;
    *capacity = next;
    return items;
  }
  void *grown = ssa_alloc_in(s, arena, bytes, 16);
  if (!grown) return items;
  if (old_bytes) memcpy(grown, items, old_bytes);
  *capacity = next;
  return grown;
}
static void *ssa_grow(Ssa *s, void *items, uint32_t *capacity, uint32_t need, size_t size) {
  return ssa_grow_in(s, &s->keep, items, capacity, need, size);
}
static void *ssa_grow_temp(Ssa *s, void *items, uint32_t *capacity, uint32_t need, size_t size) {
  return ssa_grow_in(s, &s->temp, items, capacity, need, size);
}
/* Room for count 32-bit words for block value and predecessor lists and
   call argument lists: a function has thousands of short lists. */
static uint32_t *ssa_words(Ssa *s, uint32_t count) {
  return ssa_alloc_in(s, &s->keep, (size_t)count * sizeof(uint32_t), sizeof(uint32_t));
}
/* Grows an arena list; the old storage stays in the arena until ssa_free. */
static void *ssa_grow_words(Ssa *s, void *items, uint32_t *capacity, uint32_t count, uint32_t need) {
  if (need <= *capacity) return items;
  uint32_t next = *capacity ? *capacity : 8;
  while (next < need) {
    if (next > UINT32_MAX / 4) { s->failed = true; return items; }
    next *= 2;
  }
  uint32_t *grown = ssa_words(s, next);
  if (!grown) return items;
  if (count) memcpy(grown, items, (size_t)count * sizeof(uint32_t));
  *capacity = next;
  return grown;
}
static void ssa_push(Ssa *s, SsaList *list, uint32_t item) {
  list->items = ssa_grow_words(s, list->items, &list->capacity, list->count, list->count + 1);
  if (!s->failed) list->items[list->count++] = item;
}
static uint32_t ssa_block(Ssa *s) {
  s->blocks = ssa_grow(s, s->blocks, &s->block_capacity, s->block_count + 1, sizeof(SsaBlock));
  if (s->failed) return 0;
  SsaBlock *b = &s->blocks[s->block_count];
  memset(b, 0, sizeof(*b));
  b->control = b->control2 = b->control3 = b->control4 = -1;
  b->succ[0] = b->succ[1] = UINT32_MAX;
  b->loop_depth = s->loop_depth;
  return s->block_count++;
}
static int32_t ssa_value(Ssa *s, uint32_t block, SsaOp op, uint8_t cls, int32_t a, int32_t b, int32_t c, int64_t aux, int64_t aux2) {
  s->values = ssa_grow(s, s->values, &s->value_capacity, s->value_count + 1, sizeof(SsaValue));
  if (s->failed) return 0;
  SsaValue *v = &s->values[s->value_count];
  memset(v, 0, sizeof(*v));
  v->op = (uint8_t)op; v->cls = cls; v->a = a; v->b = b; v->c = c; v->aux = aux; v->aux2 = aux2;
  if (op == SO_COPY) s->has_copies = true;
  v->check_origin = s->check_origin;
  v->pos = s->pos;
  v->block = block; v->reg = v->slot = -1; v->hint = -1; v->scale = 1;
  v->effect = op == SO_CHECK || op == SO_CHECK_SHL || op == SO_ADDO || op == SO_SUBO || op == SO_MULO ||
              op == SO_LOAD || op == SO_STORE || op == SO_CALL || op == SO_COPYMEM || op == SO_ZEROMEM || op == SO_FILLMEM || op == SO_BYTE_COUNT || op == SO_SUM || op == SO_AXPY || op == SO_SVECTOR || op == SO_COPYN || op == SO_VLOOP ||
              op == SO_PANIC || op == SO_DIV || op == SO_REM || op == SO_RESULT || op == SO_PARAM || op == SO_VECTOR || op == SO_SIMD || op == SO_SIMD_CMP || op == SO_VLOAD_VEC || op == SO_VSTORE_VEC || op == SO_TRAP ||
              op == SO_VLOAD || op == SO_VSTORE || op == SO_ASM || op == SO_ASM_OUT;
  return (int32_t)s->value_count++;
}
/* Appends a value to the current block. */
static int32_t ssa_emit(Ssa *s, SsaOp op, uint8_t cls, int32_t a, int32_t b, int32_t c, int64_t aux, int64_t aux2) {
  int32_t v = ssa_value(s, s->current, op, cls, a, b, c, aux, aux2);
  if (!s->failed) ssa_push(s, &s->blocks[s->current].values, (uint32_t)v);
  return v;
}
static int32_t ssa_const(Ssa *s, uint64_t bits, uint8_t cls) {
  return ssa_emit(s, SO_CONST, cls, -1, -1, -1, (int64_t)bits, 0);
}
/* The copy records the type's alignment, which gives its widest field. */
static void ssa_copy_aggregate(Ssa *s, int32_t destination, int32_t source, uint32_t size, uint32_t alignment) {
  int32_t copy = ssa_emit(s, SO_COPYMEM, SC_NONE, destination, source, -1, size, 0);
  if (!s->failed) s->values[copy].scale = alignment > 255 ? 255 : (uint8_t)alignment;
}
static uint32_t ssa_list(Ssa *s, const int32_t *items, uint32_t count) {
  s->lists = ssa_grow(s, s->lists, &s->list_capacity, s->list_count + count, sizeof(uint32_t));
  if (s->failed) return 0;
  uint32_t at = s->list_count;
  for (uint32_t i = 0; i < count; ++i) s->lists[at + i] = (uint32_t)items[i];
  s->list_count += count;
  return at;
}
static void ssa_edge(Ssa *s, uint32_t from, uint32_t to) {
  SsaBlock *b = &s->blocks[from];
  if (b->succ[0] == UINT32_MAX) b->succ[0] = to; else b->succ[1] = to;
  ssa_push(s, &s->blocks[to].preds, from);
}
/* Ends the current block with a jump. */
static void ssa_jump(Ssa *s, uint32_t to) {
  if (s->current == UINT32_MAX) return;
  s->blocks[s->current].kind = SB_PLAIN;
  ssa_edge(s, s->current, to);
  s->current = UINT32_MAX;
}
static void ssa_branch(Ssa *s, int32_t condition, uint32_t yes, uint32_t no) {
  if (s->current == UINT32_MAX) return;
  SsaBlock *b = &s->blocks[s->current];
  b->kind = SB_IF; b->control = condition;
  ssa_edge(s, s->current, yes);
  ssa_edge(s, s->current, no);
  s->current = UINT32_MAX;
}

/* Variable definitions: key = variable << 32 | block. */
static uint64_t ssa_hash(uint64_t key) { key ^= key >> 31; key *= UINT64_C(0x9e3779b97f4a7c15); return key ^ key >> 29; }
static void ssa_define(Ssa *s, uint32_t variable, uint32_t block, int32_t value) {
  if (2 * (s->def_count + 1) > s->def_capacity) {
    uint32_t capacity = s->def_capacity ? 2 * s->def_capacity : 1024;
    SsaDef *grown = ssa_temp(s, (size_t)capacity * sizeof(*grown));
    if (!grown) { ssa_out_of_memory(s); return; }
    for (uint32_t i = 0; i < capacity; ++i) grown[i].key = UINT64_MAX;
    for (uint32_t i = 0; i < s->def_capacity; ++i) {
      if (s->defs[i].key == UINT64_MAX) continue;
      uint32_t j = (uint32_t)ssa_hash(s->defs[i].key) & (capacity - 1);
      while (grown[j].key != UINT64_MAX) j = (j + 1) & (capacity - 1);
      grown[j] = s->defs[i];
    }
    s->defs = grown; s->def_capacity = capacity;
  }
  uint64_t key = (uint64_t)variable << 32 | block;
  uint32_t j = (uint32_t)ssa_hash(key) & (s->def_capacity - 1);
  while (s->defs[j].key != UINT64_MAX && s->defs[j].key != key) j = (j + 1) & (s->def_capacity - 1);
  if (s->defs[j].key == UINT64_MAX) { s->defs[j].key = key; ++s->def_count; }
  s->defs[j].value = value;
}
static bool ssa_defined(Ssa *s, uint32_t variable, uint32_t block, int32_t *value) {
  if (!s->def_capacity) return false;
  uint64_t key = (uint64_t)variable << 32 | block;
  uint32_t j = (uint32_t)ssa_hash(key) & (s->def_capacity - 1);
  while (s->defs[j].key != UINT64_MAX) {
    if (s->defs[j].key == key) { *value = s->defs[j].value; return true; }
    j = (j + 1) & (s->def_capacity - 1);
  }
  return false;
}
/* Follows copies left by removed phis. */
static int32_t ssa_resolve(Ssa *s, int32_t v) {
  while (v >= 0 && s->values[v].op == SO_COPY) v = s->values[v].a;
  return v;
}
static int32_t ssa_read(Ssa *s, uint32_t variable, uint32_t block, uint8_t cls);
static int32_t ssa_new_phi(Ssa *s, uint32_t block, uint8_t cls) {
  int32_t phi = ssa_value(s, block, SO_PHI, cls, -1, -1, -1, 0, 0);
  if (s->failed) return 0;
  /* Phis lead their block. */
  SsaList *list = &s->blocks[block].values;
  ssa_push(s, list, 0);
  if (s->failed) return 0;
  memmove(list->items + 1, list->items, (list->count - 1) * sizeof(uint32_t));
  list->items[0] = (uint32_t)phi;
  return phi;
}
static int32_t ssa_phi_operands(Ssa *s, uint32_t variable, int32_t phi) {
  SsaBlock *b = &s->blocks[s->values[phi].block];
  uint32_t count = b->preds.count;
  int32_t stack[64] = {0}, *items = count <= 64 ? stack : ssa_temp(s, count * sizeof(int32_t));
  if (!items) { ssa_out_of_memory(s); return phi; }
  for (uint32_t i = 0; i < count; ++i)
    items[i] = ssa_read(s, variable, s->blocks[s->values[phi].block].preds.items[i], s->values[phi].cls);
  s->values[phi].list = ssa_list(s, items, count);
  s->values[phi].count = count;
  /* A phi whose operands are all one value (or itself) is that value. */
  int32_t same = -1;
  for (uint32_t i = 0; i < count; ++i) {
    int32_t op = ssa_resolve(s, (int32_t)s->lists[s->values[phi].list + i]);
    if (op == phi || op == same) continue;
    if (same >= 0) return phi;
    same = op;
  }
  if (same < 0) { SSA_GIVE_UP(s); return phi; } /* read before any definition */
  s->values[phi].op = SO_COPY; s->values[phi].a = same; s->values[phi].count = 0;
  s->has_copies = true;
  return same;
}
static int32_t ssa_read(Ssa *s, uint32_t variable, uint32_t block, uint8_t cls) {
  int32_t value;
  if (s->failed) return 0;
  if (ssa_defined(s, variable, block, &value)) return ssa_resolve(s, value);
  SsaBlock *b = &s->blocks[block];
  if (!b->sealed) {
    value = ssa_new_phi(s, block, cls);
    s->pending = ssa_grow_temp(s, s->pending, &s->pending_capacity, s->pending_count + 1, sizeof(SsaPending));
    if (s->failed) return 0;
    s->pending[s->pending_count++] = (SsaPending){block, variable, (uint32_t)value};
  } else if (b->preds.count == 1) {
    value = ssa_read(s, variable, b->preds.items[0], cls);
  } else if (!b->preds.count) {
    SSA_GIVE_UP(s); return 0;
  } else {
    value = ssa_new_phi(s, block, cls);
    ssa_define(s, variable, block, value);
    value = ssa_phi_operands(s, variable, value);
  }
  ssa_define(s, variable, block, value);
  return value;
}
static void ssa_seal(Ssa *s, uint32_t block) {
  SsaBlock *b = &s->blocks[block];
  if (b->sealed) return;
  b->sealed = true;
  for (uint32_t i = 0; i < s->pending_count; ++i) {
    if (s->pending[i].block != block) continue;
    SsaPending p = s->pending[i];
    s->pending[i--] = s->pending[--s->pending_count];
    ssa_phi_operands(s, p.variable, (int32_t)p.phi);
  }
}
static void ssa_write(Ssa *s, uint32_t variable, int32_t value) {
  if (s->current != UINT32_MAX) ssa_define(s, variable, s->current, value);
}
static void ssa_free(Ssa *s) {
  ssa_chunks_release(s->pool, s->keep);
  ssa_chunks_release(s->pool, s->temp);
  s->keep = s->temp = NULL;
}

/* ---- Building ---- */

static uint8_t ssa_class(DynType type) {
  return type == DYN_TYPE_F64 ? SC_F64 : type == DYN_TYPE_F32 ? SC_F32 : SC_INT;
}
static int64_t ssa_memory_type(const DynIrProgram *ir, DynType type) {
  type = storage_type(ir, type);
  unsigned bits = memory_bits(type);
  return SSA_MEM(bits == 1 ? 8 : bits, signed_scalar(type), float_type(type));
}
/* Integer values stay normalized: sign- or zero-extended from their width. */
static int32_t ssa_normalize(Ssa *s, int32_t v, DynType type) {
  if (payload_enum(s->ir, type) || float_type(type)) return v;
  type = storage_type(s->ir, type);
  unsigned bits = dyn_type_is_pointer(type) || dyn_type_is_function(type) || type == DYN_TYPE_RAWPTR || type == DYN_TYPE_CSTR
                    ? backend_pointer_bits : integer_bits(type);
  if (bits >= 64) return v;
  return ssa_emit(s, SO_EXT, SC_INT, v, -1, -1, bits, signed_scalar(type));
}
static int32_t ssa_compare(Ssa *s, int32_t a, int32_t b, Cond cond);
static void ssa_run_defers(Ssa *s, unsigned base);
static int32_t ssa_checked(Ssa *s, SsaOp op, int32_t a, int32_t b, bool sign);
static void ssa_check(Ssa *s, int32_t a, int32_t b, Cond holds, unsigned kind) {
  int32_t v = ssa_emit(s, SO_CHECK, SC_NONE, a, b, -1, kind, 0);
  if (!s->failed) s->values[v].cond = (uint8_t)holds;
}
static int32_t ssa_compare(Ssa *s, int32_t a, int32_t b, Cond cond) {
  int32_t v = ssa_emit(s, SO_CMP, SC_INT, a, b, -1, 0, 0);
  if (!s->failed) s->values[v].cond = (uint8_t)cond;
  return v;
}
static int32_t ssa_load(Ssa *s, int32_t base, int32_t index, unsigned scale, int64_t offset, int64_t type) {
  uint8_t cls = type >> 9 & 1 ? ((type & 0xff) == 32 ? SC_F32 : SC_F64) : SC_INT;
  int32_t v = ssa_emit(s, SO_LOAD, cls, base, index, -1, offset, type);
  if (!s->failed) s->values[v].scale = (uint8_t)scale;
  return v;
}
static int32_t ssa_store(Ssa *s, int32_t base, int32_t index, unsigned scale, int64_t offset, int64_t type, int32_t value) {
  int32_t v = ssa_emit(s, SO_STORE, SC_NONE, base, index, value, offset, type);
  if (!s->failed) s->values[v].scale = (uint8_t)scale;
  return v;
}
static int32_t ssa_add_offset(Ssa *s, int32_t base, int64_t offset) {
  if (!offset) return base;
  return ssa_emit(s, SO_LEA, SC_INT, base, -1, -1, offset, 0);
}
/* Fresh frame memory below FP. */
static uint32_t ssa_reserve(Ssa *s, uint32_t size, uint32_t alignment) {
  if (alignment < 8) alignment = 8;
  if (size > MAX_AGGREGATE || s->frame > MAX_AGGREGATE) { SSA_GIVE_UP(s); return 0; }
  uint64_t frame = ((uint64_t)s->frame + size + alignment - 1) / alignment * alignment;
  if (frame > MAX_AGGREGATE) { SSA_GIVE_UP(s); return 0; }
  s->frame = (uint32_t)frame;
  s->regions = ssa_grow(s, s->regions, &s->region_capacity, s->region_count + 1, sizeof(SsaRegion));
  if (!s->failed) s->regions[s->region_count++] = (SsaRegion){0u - s->frame, size};
  return 0u - s->frame;
}
static int32_t ssa_frame(Ssa *s, uint32_t offset) {
  return ssa_emit(s, SO_FRAME, SC_INT, -1, -1, -1, (int32_t)offset, 0);
}
static int32_t ssa_symbol(Ssa *s, unsigned symbol, int kind, int64_t offset) {
  return ssa_emit(s, SO_SYMBOL, SC_INT, -1, -1, (int32_t)offset, symbol, kind);
}
/* --profile-generate: counter (1-based; 0 counts nothing) += 1. */
static void ssa_profile_count(Ssa *s, uint32_t counter) {
  if (!counter || s->current == UINT32_MAX || s->failed) return;
  int32_t address = ssa_symbol(s, s->ctx->profile_symbol, SYM_LOCAL, 8 * (int64_t)(counter - 1));
  int32_t value = ssa_load(s, address, -1, 1, 0, SSA_MEM(64, 0, 0));
  ssa_store(s, address, -1, 1, 0, SSA_MEM(64, 0, 0), ssa_emit(s, SO_ADD, SC_INT, value, ssa_const(s, 1, SC_INT), -1, 0, 0));
}
static uint32_t ssa_profile_point(const Ssa *s, const DynIrStmt *st) {
  return s->ctx->profile_point ? s->ctx->profile_point[st - s->ir->statements] : 0;
}
static bool ssa_local_index(Ssa *s, uint64_t id, uint32_t *local) {
  if (id < s->f->local_start || id - s->f->local_start >= s->f->local_count) { SSA_GIVE_UP(s); return false; }
  *local = (uint32_t)(id - s->f->local_start);
  return true;
}
/* Pointer checks of checked_address: non-nil, then aligned for the pointee. */
static unsigned ssa_low_zero_bits(uint64_t x, unsigned cap);
static void ssa_checked_address(Ssa *s, int32_t pointer, DynType pointee) {
  uint32_t size, alignment;
  if (pointer >= 0 && s->values[pointer].element_address) return;
  if (!layout(s->ir, pointee, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
  ssa_check(s, pointer, ssa_const(s, 0, SC_INT), CC_NE, GUARD_NONNULL);
  if (alignment > 1) {
    int32_t low = ssa_emit(s, SO_AND, SC_INT, pointer, ssa_const(s, alignment - 1, SC_INT), -1, 0, 0);
    ssa_check(s, low, ssa_const(s, 0, SC_INT), CC_E, GUARD_ALIGNED);
  }
}
static int32_t ssa_expr(Ssa *s, DynExprId id, int32_t *second, unsigned depth);
static int32_t ssa_address(Ssa *s, DynExprId id, unsigned depth);
static void ssa_initialize(Ssa *s, int32_t destination, DynType type, DynExprId value, unsigned depth);
/* An index masked to its width, as index_expression does. */
static int32_t ssa_index(Ssa *s, DynExprId id, unsigned depth) {
  int32_t v = ssa_expr(s, id, NULL, depth);
  unsigned bits = integer_bits(s->ir->expressions[id].type);
  if (bits < 64) v = ssa_emit(s, SO_EXT, SC_INT, v, -1, -1, bits, 0);
  return v;
}
/* base + index * size, with x86 scaling when size allows it. */
static int32_t ssa_element(Ssa *s, int32_t base, int32_t index, uint32_t size) {
  if (size == 1 || size == 2 || size == 4 || size == 8) {
    int32_t v = ssa_emit(s, SO_LEA, SC_INT, base, index, -1, 0, 0);
    if (!s->failed) s->values[v].scale = (uint8_t)size;
    return v;
  }
  int32_t scaled = ssa_emit(s, SO_MUL, SC_INT, index, ssa_const(s, size, SC_INT), -1, 0, 0);
  return ssa_emit(s, SO_LEA, SC_INT, base, scaled, -1, 0, 0);
}
/* Address of a local kept in memory or reached through a pointer binding. */
static bool ssa_in_memory(Ssa *s, uint32_t local) { return s->alias[local] >= 0 || s->memory_local[local]; }
static int32_t ssa_local_address(Ssa *s, uint32_t local) {
  return s->alias[local] >= 0 ? s->alias[local] : ssa_frame(s, s->local_offset[local]);
}
static int32_t ssa_address_value(Ssa *, DynExprId, unsigned);
static int32_t ssa_address(Ssa *s, DynExprId id, unsigned depth) {
  uint32_t saved_origin = s->check_origin;
  if (id < s->ir->expression_count && s->ir->expressions[id].check_origin) s->check_origin = s->ir->expressions[id].check_origin;
  int32_t result = ssa_address_value(s, id, depth);
  s->check_origin = saved_origin;
  return result;
}
static int32_t ssa_field_base(Ssa *s, const DynIrExpr *e, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  DynType type = ir->expressions[e->left].type;
  if (dyn_type_is_pointer(type)) {
    if (type - DYN_TYPE_POINTER_BASE >= ir->pointer_count) { SSA_GIVE_UP(s); return 0; }
    int32_t base = ssa_expr(s, e->left, NULL, depth);
    type = ir->pointers[type - DYN_TYPE_POINTER_BASE].pointee;
    ssa_checked_address(s, base, type);
    return base;
  }
  return ssa_address(s, e->left, depth);
}
static int32_t ssa_load_bitfield(Ssa *s, int32_t base, uint32_t bit_offset, uint8_t bit_width, DynType type) {
  bool narrow = s->ctx->rv32 || s->ctx->t32;
  uint32_t byte_start = bit_offset / 8;
  unsigned bit_in_byte = bit_offset % 8;
  unsigned span = (bit_in_byte + bit_width + 7) / 8;
  if (narrow && (bit_width > 32 || span > 4)) { SSA_GIVE_UP(s); return 0; }
  int32_t acc = -1;
  unsigned off = 0, low_span = span > 8 ? 8 : span;
  while (off < low_span) {
    unsigned rem = low_span - off;
    unsigned chunk = (!narrow && rem >= 8) ? 8 : rem >= 4 ? 4 : rem >= 2 ? 2 : 1;
    int32_t part = ssa_load(s, base, -1, 1, (int64_t)(byte_start + off), SSA_MEM(chunk * 8, 0, 0));
    if (off) part = ssa_emit(s, SO_SHL, SC_INT, part, ssa_const(s, off * 8, SC_INT), -1, 0, 0);
    acc = acc < 0 ? part : ssa_emit(s, SO_OR, SC_INT, acc, part, -1, 0, 0);
    off += chunk;
  }
  if (bit_in_byte)
    acc = ssa_emit(s, SO_SHR, SC_INT, acc, ssa_const(s, bit_in_byte, SC_INT), -1, 0, 0);
  if (span == 9) {
    int32_t hi = ssa_load(s, base, -1, 1, (int64_t)(byte_start + 8), SSA_MEM(8, 0, 0));
    hi = ssa_emit(s, SO_SHL, SC_INT, hi, ssa_const(s, 64 - bit_in_byte, SC_INT), -1, 0, 0);
    acc = ssa_emit(s, SO_OR, SC_INT, acc, hi, -1, 0, 0);
  }
  unsigned word_bits = narrow ? 32 : 64;
  if (bit_width < word_bits) {
    if (signed_scalar(type)) {
      unsigned shift = word_bits - bit_width;
      acc = ssa_emit(s, SO_SHL, SC_INT, acc, ssa_const(s, shift, SC_INT), -1, 0, 0);
      acc = ssa_emit(s, SO_SAR, SC_INT, acc, ssa_const(s, shift, SC_INT), -1, 0, 0);
    } else {
      uint64_t mask = (UINT64_C(1) << bit_width) - 1;
      acc = ssa_emit(s, SO_AND, SC_INT, acc, ssa_const(s, mask, SC_INT), -1, 0, 0);
    }
  }
  return ssa_normalize(s, acc, type);
}
static void ssa_store_bitfield(Ssa *s, int32_t base, uint32_t bit_offset, uint8_t bit_width, int32_t val) {
  bool narrow = s->ctx->rv32 || s->ctx->t32;
  uint32_t byte_start = bit_offset / 8;
  unsigned bit_in_byte = bit_offset % 8;
  unsigned span = (bit_in_byte + bit_width + 7) / 8;
  if (narrow && (bit_width > 32 || span > 4)) { SSA_GIVE_UP(s); return; }
  if (bit_width < 64) {
    uint64_t mask = (UINT64_C(1) << bit_width) - 1;
    val = ssa_emit(s, SO_AND, SC_INT, val, ssa_const(s, mask, SC_INT), -1, 0, 0);
  }
  unsigned off = 0;
  while (off < span) {
    unsigned rem = span - off;
    unsigned chunk = (!narrow && rem >= 8) ? 8 : rem >= 4 ? 4 : rem >= 2 ? 2 : 1;
    unsigned c_start = off * 8, c_end = c_start + chunk * 8;
    unsigned f_start = bit_in_byte, f_end = bit_in_byte + bit_width;
    unsigned lo = c_start > f_start ? c_start : f_start;
    unsigned hi = c_end < f_end ? c_end : f_end;
    unsigned bits = hi - lo;
    uint64_t cmask = bits == 64 ? ~UINT64_C(0) : (((UINT64_C(1) << bits) - 1) << (lo - c_start));
    int32_t piece = val;
    if (lo > f_start)
      piece = ssa_emit(s, SO_SHR, SC_INT, piece, ssa_const(s, lo - f_start, SC_INT), -1, 0, 0);
    if (lo > c_start)
      piece = ssa_emit(s, SO_SHL, SC_INT, piece, ssa_const(s, lo - c_start, SC_INT), -1, 0, 0);
    if (bits < chunk * 8) {
      piece = ssa_emit(s, SO_AND, SC_INT, piece, ssa_const(s, cmask, SC_INT), -1, 0, 0);
      int32_t old = ssa_load(s, base, -1, 1, (int64_t)(byte_start + off), SSA_MEM(chunk * 8, 0, 0));
      uint64_t full = chunk == 8 ? ~UINT64_C(0) : ((UINT64_C(1) << (chunk * 8)) - 1);
      old = ssa_emit(s, SO_AND, SC_INT, old, ssa_const(s, full & ~cmask, SC_INT), -1, 0, 0);
      piece = ssa_emit(s, SO_OR, SC_INT, old, piece, -1, 0, 0);
    }
    ssa_store(s, base, -1, 1, (int64_t)(byte_start + off), SSA_MEM(chunk * 8, 0, 0), piece);
    off += chunk;
  }
}
static int32_t ssa_address_value(Ssa *s, DynExprId id, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (s->unsupported || s->failed || id >= ir->expression_count || depth > MAX_DEPTH) { SSA_GIVE_UP(s); return 0; }
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t local;
    if (!ssa_local_index(s, e->integer, &local)) return 0;
    if (!ssa_in_memory(s, local)) { SSA_GIVE_UP(s); return 0; }
    return ssa_local_address(s, local);
  }
  if (e->kind == DYN_EXPR_GLOBAL) {
    if (e->integer >= ir->global_count || !s->ctx->global_symbols[e->integer]) { SSA_GIVE_UP(s); return 0; }
    return ssa_symbol(s, s->ctx->global_symbols[e->integer], s->ctx->global_tls[e->integer] ? SYM_TLS : SYM_GLOBAL, 0);
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF) {
    if (dyn_type_is_function(e->type)) { SSA_GIVE_UP(s); return 0; }
    int32_t pointer = ssa_expr(s, e->left, NULL, depth + 1);
    if (!e->boolean) ssa_checked_address(s, pointer, e->type);
    return pointer;
  }
  if (e->kind == DYN_EXPR_FIELD) {
    if (e->left >= ir->expression_count) { SSA_GIVE_UP(s); return 0; }
    DynType type = ir->expressions[e->left].type;
    int32_t base;
    if (dyn_type_is_pointer(type)) {
      if (type - DYN_TYPE_POINTER_BASE >= ir->pointer_count) { SSA_GIVE_UP(s); return 0; }
      base = ssa_expr(s, e->left, NULL, depth + 1);
      type = ir->pointers[type - DYN_TYPE_POINTER_BASE].pointee;
      ssa_checked_address(s, base, type);
    } else base = ssa_address(s, e->left, depth + 1);
    uint32_t offset;
    if (!field_offset(ir, type, (uint32_t)e->integer, &offset)) { SSA_GIVE_UP(s); return 0; }
    return ssa_add_offset(s, base, offset);
  }
  if (e->kind == DYN_EXPR_INDEX) {
    if (e->left >= ir->expression_count || e->right >= ir->expression_count) { SSA_GIVE_UP(s); return 0; }
    DynType type = ir->expressions[e->left].type;
    bool simd = dyn_type_is_simd(type);
    bool array = dyn_type_is_array(type) || simd;
    uint32_t size, alignment;
    if ((!array && !descriptor(type)) || (!simd && array && type - DYN_TYPE_ARRAY_BASE >= ir->array_count) ||
        type == DYN_TYPE_ANY || !layout(ir, e->type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return 0; }
    int32_t index = ssa_index(s, e->right, depth + 1), base, length;
    if (array) {
      base = ssa_address(s, e->left, depth + 1);
      length = ssa_const(s, simd ? dyn_simd_lanes(type) : ir->arrays[type - DYN_TYPE_ARRAY_BASE].length, SC_INT);
    } else base = ssa_expr(s, e->left, &length, depth + 1);
    /* A proven index (IR range proofs, text case dispatch) needs no check. */
    if (!e->boolean) ssa_check(s, index, length, CC_B, GUARD_INDEX);
    return ssa_element(s, base, index, size);
  }
  /* Aggregate rvalues (calls, literals) already evaluate to an address. */
  if (aggregate(ir, e->type)) return ssa_expr(s, id, NULL, depth + 1);
  SSA_GIVE_UP(s);
  return 0;
}
/* Frame memory aligned past the ABI stack alignment (16 on 64-bit, 8 on 32-bit)
   over-allocates by (alignment - 1) and aligns the runtime pointer so function
   prologues and unwind tables stay fixed. */
static uint32_t ssa_stack_align(const Ssa *s) {
  return (s->ctx->rv32 || s->ctx->t32) ? 8u : 16u;
}
static int32_t ssa_aligned_frame(Ssa *s, uint32_t size, uint32_t alignment) {
  uint32_t sz = size ? size : 1;
  uint32_t stack_align = ssa_stack_align(s);
  if (alignment <= stack_align)
    return ssa_frame(s, ssa_reserve(s, sz, alignment));
  if (sz > MAX_AGGREGATE || alignment - 1 > MAX_AGGREGATE - sz) { SSA_GIVE_UP(s); return 0; }
  uint32_t raw = ssa_reserve(s, sz + alignment - 1, stack_align);
  int32_t p = ssa_frame(s, raw);
  int32_t q = ssa_emit(s, SO_ADD, SC_INT, p, ssa_const(s, alignment - 1, SC_INT), -1, 0, 0);
  return ssa_emit(s, SO_AND, SC_INT, q, ssa_const(s, ~(uint64_t)(alignment - 1), SC_INT), -1, 0, 0);
}
/* A temporary holding an aggregate value; returns its address. */
static int32_t ssa_temporary(Ssa *s, DynType type) {
  uint32_t size, alignment;
  if (!layout(s->ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return 0; }
  return ssa_aligned_frame(s, size, alignment);
}
static int32_t ssa_binary(Ssa *s, const DynIrExpr *e, int32_t left, int32_t right);
/* Dyn packs are an ordinary const slice parameter, outside param_count. */
static bool ssa_packed_type(const DynIrProgram *ir, const DynIrFunction *f) {
  return !f->foreign && !f->generic && !f->is_main &&
         dyn_type_is_slice(f->variadic_type) &&
         f->variadic_type - DYN_TYPE_SLICE_BASE < ir->slice_count &&
         ir->slices[f->variadic_type - DYN_TYPE_SLICE_BASE].is_const &&
         abi_supported(ir, f->variadic_type);
}
static int32_t ssa_call(Ssa *s, const DynIrExpr *e, int32_t *second, unsigned depth, int32_t destination);
/* any retains its 64-bit tag and pointer at byte 8 on every target.
   String/slice fields instead follow the target pointer width. */
static unsigned ssa_descriptor_bits(DynType type, unsigned field) {
  if (int128_type(type)) return 64;
  return type == DYN_TYPE_ANY && !field ? 64 : backend_pointer_bits;
}
static unsigned ssa_descriptor_offset(DynType type, unsigned field) {
  if (int128_type(type)) return field ? 8 : 0;
  return field ? (type == DYN_TYPE_ANY ? 8 : backend_pointer_bits / 8) : 0;
}
static uint8_t ssa_tbaa_for_type(const DynIrProgram *ir, DynType type) {
  type = storage_type(ir, type);
  if (type == DYN_TYPE_BOOL) return TBAA_BOOL;
  if (type == DYN_TYPE_I16 || type == DYN_TYPE_U16) return TBAA_I16;
  if (type == DYN_TYPE_I32 || type == DYN_TYPE_U32) return TBAA_I32;
  if (type == DYN_TYPE_I64 || type == DYN_TYPE_U64 || type == DYN_TYPE_ISIZE || type == DYN_TYPE_USIZE) return TBAA_I64;
  if (type == DYN_TYPE_F32) return TBAA_F32;
  if (type == DYN_TYPE_F64) return TBAA_F64;
  if (dyn_type_is_pointer(type) || dyn_type_is_function(type)) return TBAA_PTR;
  return TBAA_ANY;
}
static bool ssa_type_disables_tbaa(const DynIrProgram *ir, DynType type) {
  if (type == DYN_TYPE_RAWPTR || type == DYN_TYPE_ANY) return true;
  if (dyn_type_is_struct(type) && type - DYN_TYPE_STRUCT_BASE < ir->struct_count &&
      ir->structs[type - DYN_TYPE_STRUCT_BASE].is_union)
    return true;
  if (dyn_type_is_pointer(type) && type - DYN_TYPE_POINTER_BASE < ir->pointer_count) {
    DynType p = ir->pointers[type - DYN_TYPE_POINTER_BASE].pointee;
    if (p == DYN_TYPE_RAWPTR || p == DYN_TYPE_ANY ||
        (dyn_type_is_struct(p) && p - DYN_TYPE_STRUCT_BASE < ir->struct_count &&
         ir->structs[p - DYN_TYPE_STRUCT_BASE].is_union))
      return true;
  }
  return false;
}
static int32_t ssa_descriptor_load(Ssa *s, int32_t address, DynType type, unsigned field) {
  int32_t v = ssa_load(s, address, -1, 1, ssa_descriptor_offset(type, field),
                       SSA_MEM(ssa_descriptor_bits(type, field), 0, 0));
  if (!s->failed && (type == DYN_TYPE_STRING || dyn_type_is_slice(type)))
    s->values[v].tbaa = field ? TBAA_SLICE_LEN : TBAA_SLICE_PTR;
  return v;
}
static void ssa_descriptor_store(Ssa *s, int32_t address, DynType type, unsigned field, int32_t value) {
  int32_t v = ssa_store(s, address, -1, 1, ssa_descriptor_offset(type, field),
                        SSA_MEM(ssa_descriptor_bits(type, field), 0, 0), value);
  if (!s->failed && (type == DYN_TYPE_STRING || dyn_type_is_slice(type)))
    s->values[v].tbaa = field ? TBAA_SLICE_LEN : TBAA_SLICE_PTR;
}
/* Value of a scalar local, global, field or element in memory. */
static int32_t ssa_load_value(Ssa *s, int32_t address, DynType type, int32_t *second) {
  if (pair_value(type)) {
    int32_t data = ssa_descriptor_load(s, address, type, 0);
    int32_t length = ssa_descriptor_load(s, address, type, 1);
    if (second) *second = length;
    return data;
  }
  if (aggregate(s->ir, type)) return address;
  if (!scalar(s->ir, type)) { SSA_GIVE_UP(s); return 0; }
  int32_t v = ssa_load(s, address, -1, 1, 0, ssa_memory_type(s->ir, type));
  if (!s->failed) s->values[v].tbaa = ssa_tbaa_for_type(s->ir, type);
  if (storage_type(s->ir, type) == DYN_TYPE_BOOL) v = ssa_normalize(s, v, DYN_TYPE_BOOL);
  return v;
}
static void ssa_store_value(Ssa *s, int32_t address, DynType type, int32_t value, int32_t second) {
  if (pair_value(type)) {
    ssa_descriptor_store(s, address, type, 0, value);
    ssa_descriptor_store(s, address, type, 1, second);
    return;
  }
  if (aggregate(s->ir, type)) {
    uint32_t size, alignment;
    if (!layout(s->ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    ssa_copy_aggregate(s, address, value, size, alignment);
    return;
  }
  int32_t st = ssa_store(s, address, -1, 1, 0, ssa_memory_type(s->ir, type), value);
  if (!s->failed) s->values[st].tbaa = ssa_tbaa_for_type(s->ir, type);
}
/* In-range values convert directly; the cold paths give the clamped result. */
static int32_t ssa_saturating_float_to_int(Ssa *s, int32_t value, DynType to) {
  uint8_t cls = s->values[value].cls;
  bool f32 = cls == SC_F32;
  uint32_t high = ssa_block(s), convert = ssa_block(s), outside = ssa_block(s);
  uint32_t above = ssa_block(s), join = ssa_block(s);
  if (s->failed) return 0;
  uint32_t variable = s->variable_count + s->hidden_variables++;
  int32_t low_bound = ssa_const(s, float_cast_low(f32, to), cls);
  int32_t fits = ssa_emit(s, SO_FCMP, SC_INT, value, low_bound, -1, DYN_OP_GE - DYN_OP_EQ, 0);
  ssa_branch(s, fits, high, outside);
  ssa_seal(s, high);
  s->current = high;
  int32_t high_bound = ssa_const(s, float_cast_high(f32, to), cls);
  fits = ssa_emit(s, SO_FCMP, SC_INT, value, high_bound, -1, DYN_OP_LT - DYN_OP_EQ, 0);
  ssa_branch(s, fits, convert, outside);
  ssa_seal(s, convert);
  ssa_seal(s, outside);
  s->current = convert;
  ssa_write(s, variable, ssa_emit(s, SO_FTOI, SC_INT, value, -1, -1, !signed_scalar(to) && integer_bits(to) == 64, 0));
  ssa_jump(s, join);
  s->current = outside;
  int32_t zero = ssa_const(s, 0, cls);
  int32_t negative = ssa_emit(s, SO_FCMP, SC_INT, value, zero, -1, DYN_OP_LT - DYN_OP_EQ, 0);
  ssa_write(s, variable, ssa_const(s, integer_minimum(to), SC_INT));
  ssa_branch(s, negative, join, above);
  ssa_seal(s, above);
  s->current = above;
  /* NaN is the only value unequal to itself; it converts to zero. */
  int32_t number = ssa_emit(s, SO_FCMP, SC_INT, value, value, -1, 0, 0);
  int32_t largest = ssa_const(s, integer_maximum(to), SC_INT);
  int32_t mask = ssa_emit(s, SO_NEG, SC_INT, number, -1, -1, 0, 0);
  ssa_write(s, variable, ssa_emit(s, SO_AND, SC_INT, largest, mask, -1, 0, 0));
  ssa_jump(s, join);
  ssa_seal(s, join);
  s->current = join;
  return ssa_read(s, variable, join, SC_INT);
}
#include "ssa_wide.inc"
#include "ssa_simd.inc"
static int32_t ssa_cast(Ssa *s, const DynIrExpr *e, int32_t *second, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (e->left >= ir->expression_count) { SSA_GIVE_UP(s); return 0; }
  DynType from = storage_type(ir, ir->expressions[e->left].type);
  if (int128_type(e->type) || int128_type(from)) {
    if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return 0; }
    if (int128_type(from) && int128_type(e->type))
      return ssa_expr(s, e->left, second, depth + 1);
    if (int128_type(from)) {
      int32_t hi = -1;
      int32_t lo = ssa_expr(s, e->left, &hi, depth + 1);
      if (float_type(e->type) || is_f16(e->type))
        return ssa_i128_to_float(s, from, e->type, lo, hi);
      if (integer_type(e->type) || dyn_type_is_pointer(e->type) || dyn_type_is_function(e->type) || e->type == DYN_TYPE_RAWPTR || e->type == DYN_TYPE_CSTR ||
          (dyn_type_is_enum(e->type) && !payload_enum(ir, e->type)))
        return ssa_normalize(s, lo, e->type);
      SSA_GIVE_UP(s); return 0;
    }
    int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
    if (float_type(from) || is_f16(from))
      return ssa_float_to_i128(s, from, e->type, v, second);
    if (integer_type(from) || dyn_type_is_pointer(from) || dyn_type_is_function(from) || from == DYN_TYPE_RAWPTR || from == DYN_TYPE_CSTR) {
      int32_t hi = (integer_type(from) && signed_scalar(from))
                       ? ssa_emit(s, SO_SAR, SC_INT, v, ssa_const(s, 63, SC_INT), -1, 0, 0)
                       : ssa_const(s, 0, SC_INT);
      if (second) *second = hi;
      return v;
    }
    SSA_GIVE_UP(s); return 0;
  }
  if (is_f16(e->type) || is_f16(from)) {
    int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
    if (is_f16(from) && is_f16(e->type)) return v;
    if (is_f16(from)) {
      int32_t f32 = ssa_f16_to_f32(s, v);
      if (e->type == DYN_TYPE_F32) return f32;
      if (e->type == DYN_TYPE_F64) return ssa_emit(s, SO_FCVT, SC_F64, f32, -1, -1, 0, 0);
      if (integer_type(e->type)) return ssa_normalize(s, ssa_saturating_float_to_int(s, f32, e->type), e->type);
      SSA_GIVE_UP(s); return 0;
    }
    if (from == DYN_TYPE_F32) return ssa_f32_to_f16(s, v);
    if (from == DYN_TYPE_F64) return ssa_f64_to_f16(s, v);
    if (integer_type(from)) {
      int32_t f32 = ssa_emit(s, SO_ITOF, SC_F32, v, -1, -1, !signed_scalar(from) && integer_bits(from) == 64, 0);
      return ssa_f32_to_f16(s, f32);
    }
    SSA_GIVE_UP(s); return 0;
  }
  if (dyn_type_is_enum(e->type)) {
    if (payload_enum(ir, e->type) || !integer_type(from)) { SSA_GIVE_UP(s); return 0; }
    int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
    return ssa_normalize(s, v, e->type);
  }
  bool from_pointer = dyn_type_is_pointer(from) || dyn_type_is_function(from) || from == DYN_TYPE_RAWPTR || from == DYN_TYPE_CSTR;
  bool to_pointer = dyn_type_is_pointer(e->type) || dyn_type_is_function(e->type) || e->type == DYN_TYPE_RAWPTR || e->type == DYN_TYPE_CSTR;
  bool pointer_conversion = (from_pointer || to_pointer) &&
    (from_pointer || integer_type(from)) && (to_pointer || integer_type(e->type));
  bool integer_float = integer_type(from) && float_type(e->type), float_integer = float_type(from) && integer_type(e->type);
  if (!((integer_type(e->type) && integer_type(from)) || (float_type(e->type) && float_type(from)) ||
        pointer_conversion || integer_float || float_integer)) { SSA_GIVE_UP(s); return 0; }
  int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
  if (integer_float)
    return ssa_emit(s, SO_ITOF, ssa_class(e->type), v, -1, -1, !signed_scalar(from) && integer_bits(from) == 64, 0);
  if (float_integer) {
    return ssa_normalize(s, ssa_saturating_float_to_int(s, v, e->type), e->type);
  }
  if (to_pointer && integer_type(from) && integer_bits(from) < backend_pointer_bits)
    v = ssa_emit(s, SO_EXT, SC_INT, v, -1, -1, integer_bits(from), 0);
  if (float_type(e->type)) return e->type != from ? ssa_emit(s, SO_FCVT, ssa_class(e->type), v, -1, -1, 0, 0) : v;
  return ssa_normalize(s, v, e->type);
}
static int32_t ssa_unary(Ssa *s, const DynIrExpr *e, int32_t *second, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (e->op == DYN_OP_ADDRESS) {
    if (e->left < ir->expression_count && ir->expressions[e->left].kind == DYN_EXPR_FUNCTION)
      return ssa_expr(s, e->left, NULL, depth + 1);
    /* &T{...} may be written through: the literal gets its own frame slot,
       never the shared read-only copy of a constant literal. */
    if (e->left < ir->expression_count && ir->expressions[e->left].kind == DYN_EXPR_STRUCT) {
      int32_t literal = ssa_temporary(s, ir->expressions[e->left].type);
      ssa_initialize(s, literal, ir->expressions[e->left].type, e->left, depth + 1);
      return literal;
    }
    int32_t address = ssa_address(s, e->left, depth + 1);
    uint32_t size, alignment;
    if (!s->failed && address >= 0 && e->left < ir->expression_count && ir->expressions[e->left].kind == DYN_EXPR_INDEX &&
        layout(ir, ir->expressions[e->left].type, &size, &alignment, 0)) {
      s->values[address].element_address = true;
      s->values[address].element_align = (uint8_t)ssa_low_zero_bits(alignment, 6);
    }
    return address;
  }
  if (e->op == DYN_OP_DEREF) {
    if (dyn_type_is_function(e->type)) { SSA_GIVE_UP(s); return 0; }
    int32_t pointer = ssa_expr(s, e->left, NULL, depth + 1);
    if (!e->boolean) ssa_checked_address(s, pointer, e->type);
    return ssa_load_value(s, pointer, e->type, second);
  }
  if (dyn_type_is_simd(e->type)) {
    int32_t src = ssa_expr(s, e->left, NULL, depth + 1);
    return ssa_simd_unary(s, e->type, (DynOperator)e->op, src);
  }
  if (is_f16(e->type)) {
    if (e->op != DYN_OP_NEG) { SSA_GIVE_UP(s); return 0; }
    int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
    return ssa_emit(s, SO_XOR, SC_INT, v, ssa_const(s, 0x8000u, SC_INT), -1, 0, 0);
  }
  if (int128_type(e->type)) {
    if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return 0; }
    if (e->op == DYN_OP_NEG && e->boolean) {
      if (e->left >= ir->expression_count) { SSA_GIVE_UP(s); return 0; }
      const DynIrExpr *opnd = &ir->expressions[e->left];
      DynU128 val = {0, 0};
      if (opnd->kind == DYN_EXPR_INT) val = (DynU128){opnd->integer, 0};
      else if (opnd->kind == DYN_EXPR_INT128 && opnd->integer < ir->int128_count) val = ir->int128s[opnd->integer];
      else { SSA_GIVE_UP(s); return 0; }
      DynU128 neg = dyn_u128_neg(val);
      if (second) *second = ssa_const(s, neg.hi, SC_INT);
      return ssa_const(s, neg.lo, SC_INT);
    }
    int32_t hi = -1;
    int32_t lo = ssa_expr(s, e->left, &hi, depth + 1);
    if (e->op == DYN_OP_BIT_NOT) {
      if (second) *second = ssa_emit(s, SO_NOT, SC_INT, hi, -1, -1, 0, 0);
      return ssa_emit(s, SO_NOT, SC_INT, lo, -1, -1, 0, 0);
    }
    if (e->op == DYN_OP_NEG) {
      int32_t z = ssa_const(s, 0, SC_INT);
      if (!e->wrap) {
        if (e->type == DYN_TYPE_U128) {
          ssa_check(s, ssa_emit(s, SO_OR, SC_INT, lo, hi, -1, 0, 0), z, CC_E, GUARD_OVERFLOW);
        } else {
          int32_t is_min = ssa_emit(s, SO_AND, SC_INT,
                                    ssa_compare(s, lo, z, CC_E),
                                    ssa_compare(s, hi, ssa_const(s, UINT64_C(1) << 63, SC_INT), CC_E), -1, 0, 0);
          ssa_check(s, is_min, z, CC_E, GUARD_OVERFLOW);
        }
      }
      int32_t rlo, rhi;
      ssa_i128_neg_pair(s, lo, hi, &rlo, &rhi);
      if (second) *second = rhi;
      return rlo;
    }
    SSA_GIVE_UP(s); return 0;
  }
  if (float_type(e->type)) {
    if (e->op != DYN_OP_NEG) { SSA_GIVE_UP(s); return 0; }
    return ssa_emit(s, SO_FNEG, ssa_class(e->type), ssa_expr(s, e->left, NULL, depth + 1), -1, -1, 0, 0);
  }
  if (e->op == DYN_OP_NEG && e->boolean) {
    if (e->left >= ir->expression_count || ir->expressions[e->left].kind != DYN_EXPR_INT) { SSA_GIVE_UP(s); return 0; }
    return ssa_const(s, UINT64_C(0) - ir->expressions[e->left].integer, SC_INT);
  }
  if (e->op != DYN_OP_BIT_NOT && e->op != DYN_OP_NOT && e->op != DYN_OP_NEG) { SSA_GIVE_UP(s); return 0; }
  int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
  if (e->op == DYN_OP_NOT) return ssa_emit(s, SO_XOR, SC_INT, v, ssa_const(s, 1, SC_INT), -1, 0, 0);
  if (e->op == DYN_OP_BIT_NOT) return ssa_normalize(s, ssa_emit(s, SO_NOT, SC_INT, v, -1, -1, 0, 0), e->type);
  bool sign = signed_scalar(e->type);
  unsigned bits = integer_bits(storage_type(ir, e->type));
  if (e->wrap) return ssa_normalize(s, ssa_emit(s, SO_NEG, SC_INT, v, -1, -1, 0, 0), e->type);
  if (!sign) {
    /* Negation borrows exactly when the operand is nonzero. */
    ssa_check(s, v, ssa_const(s, 0, SC_INT), CC_E, GUARD_OVERFLOW);
    return ssa_const(s, 0, SC_INT);
  }
  if (bits == 64) return ssa_checked(s, SO_SUBO, ssa_const(s, 0, SC_INT), v, true);
  int32_t t = ssa_emit(s, SO_NEG, SC_INT, v, -1, -1, 0, 0), n = ssa_normalize(s, t, e->type);
  ssa_check(s, n, t, CC_E, GUARD_OVERFLOW);
  return n;
}
static uint8_t asm_target_arch(const BackendContext *ctx);
static uint64_t ssa_caller_saved(const BackendContext *ctx);
static int ssa_location_register(const BackendContext *ctx, int location);
static size_t asm_lines(const DynIrString *text, const char **lines, size_t *lengths, size_t capacity);
/* #asm in a function the SSA path lowers: classify each operand as the
   front end did (a function, a constant or a value), parse the block, give
   each register operand a register (its fixed one, else the next free one
   of the caller-saved pool) and emit SO_ASM and its outputs. */
static bool asm_constant(const DynIrProgram *ir, const DynIrExpr *e, int64_t *value, unsigned depth) {
  if (depth > 8) return false;
  if ((e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_CHAR || e->kind == DYN_EXPR_BOOL) &&
      (integer_type(e->type) || e->type == DYN_TYPE_BOOL)) {
    *value = e->kind == DYN_EXPR_BOOL ? e->boolean : (int64_t)e->integer;
    return true;
  }
  if (e->kind == DYN_EXPR_GLOBAL && e->integer < ir->global_count) {
    const DynIrGlobal *g = &ir->globals[e->integer];
    return g->is_const && !g->foreign && g->initializer < ir->expression_count &&
           asm_constant(ir, &ir->expressions[g->initializer], value, depth + 1);
  }
  if ((e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST) && integer_type(e->type) && e->left < ir->expression_count)
    return asm_constant(ir, &ir->expressions[e->left], value, depth + 1);
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NEG && e->left < ir->expression_count &&
      asm_constant(ir, &ir->expressions[e->left], value, depth + 1)) {
    *value = (int64_t)(0 - (uint64_t)*value);
    return true;
  }
  uint64_t bits;
  if (e->kind == DYN_EXPR_BINARY && integer_type(e->type) && fold_integer(ir, e, &bits, 0)) {
    *value = (int64_t)bits;
    return true;
  }
  return false;
}
static unsigned asm_value_width(DynType t) {
  if (t == DYN_TYPE_BOOL) return 8;
  if (integer_type(t)) return integer_bits(t);
  if (dyn_type_is_pointer(t) || t == DYN_TYPE_RAWPTR || t == DYN_TYPE_CSTR || dyn_type_is_function(t)) return backend_pointer_bits;
  return 0;
}
static void asm_operands(BackendContext *ctx, const DynIrProgram *ir, const DynIrExpr *e, AsmHoleInfo *infos,
                         uint32_t *symbols, AsmHoleValue *values) {
  for (uint32_t i = 0; i < e->item_count; ++i) {
    const DynIrExpr *x = &ir->expressions[ir->items[e->item_start + i].expression];
    memset(&infos[i], 0, sizeof(infos[i]));
    memset(&values[i], 0, sizeof(values[i]));
    symbols[i] = 0;
    int64_t value;
    if (x->kind == DYN_EXPR_FUNCTION && x->integer < ir->function_count) {
      infos[i].kind = ASM_HOLE_FUNCTION;
      values[i].as = ASM_OPERAND_SYMBOL;
      values[i].symbol = ir->functions[x->integer].symbol;
      symbols[i] = ctx->function_symbols[x->integer];
    } else if (asm_constant(ir, x, &value, 0)) {
      infos[i].kind = ASM_HOLE_CONSTANT;
      infos[i].value = value;
      infos[i].width = (uint8_t)asm_value_width(x->type);
      values[i].imm = value;
    } else {
      infos[i].kind = ASM_HOLE_VALUE;
      infos[i].width = (uint8_t)asm_value_width(x->type);
      infos[i].assignable = true;
    }
  }
}
/* Two #asm operands that name the same place (a variable, a global, or the
   same field or dereference of one) share one register, as a variable
   listed twice does. */
static bool asm_same_place(const DynIrProgram *ir, const DynIrExpr *x, const DynIrExpr *y, unsigned depth) {
  if (depth > 8 || x->kind != y->kind || x->integer != y->integer) return false;
  if (x->kind == DYN_EXPR_NAME || x->kind == DYN_EXPR_GLOBAL) return true;
  bool through = x->kind == DYN_EXPR_FIELD || (x->kind == DYN_EXPR_UNARY && x->op == DYN_OP_DEREF && y->op == DYN_OP_DEREF);
  if (!through || x->left >= ir->expression_count || y->left >= ir->expression_count) return false;
  return asm_same_place(ir, &ir->expressions[x->left], &ir->expressions[y->left], depth + 1);
}
static bool asm_same_operand(const DynIrProgram *ir, const DynIrExpr *e, uint32_t i, uint32_t j) {
  return asm_same_place(ir, &ir->expressions[ir->items[e->item_start + i].expression],
                        &ir->expressions[ir->items[e->item_start + j].expression], 0);
}
/* The register hole i must take: its instruction's fixed one, or for a
   place another hole names in a fixed register (x86 `in al, dx`), that
   register, so every {} of the place is the same register; -1 for free. */
static int asm_hole_register(const DynIrProgram *ir, const DynIrExpr *e, const AsmBlock *block,
                             const AsmHoleInfo *infos, uint32_t i) {
  if (block->holes[i].fixed >= 0 || infos[i].kind != ASM_HOLE_VALUE) return block->holes[i].fixed;
  for (uint32_t j = 0; j < e->item_count; ++j)
    if (block->holes[j].as == ASM_OPERAND_REG && block->holes[j].fixed >= 0 && infos[j].kind == ASM_HOLE_VALUE &&
        asm_same_operand(ir, e, i, j))
      return block->holes[j].fixed;
  return -1;
}
/* Whether hole i brings its place's value into the block: the first
   register hole of the place (holes of one place share a register; one
   that names a different fixed register is a place of its own) when that
   value is used (asm_old_value_needed). */
static bool asm_input_hole(const DynIrProgram *ir, const DynIrExpr *e, const AsmBlock *block, const AsmHoleInfo *infos,
                           uint32_t i) {
  if (block->holes[i].as != ASM_OPERAND_REG) return false;
  uint32_t holes = UINT32_C(1) << i;
  int fixed = asm_hole_register(ir, e, block, infos, i);
  if (infos[i].kind == ASM_HOLE_VALUE)
    for (uint32_t j = 0; j < e->item_count; ++j) {
      if (j == i || block->holes[j].as != ASM_OPERAND_REG || infos[j].kind != ASM_HOLE_VALUE ||
          !asm_same_operand(ir, e, i, j) || asm_hole_register(ir, e, block, infos, j) != fixed)
        continue;
      if (j < i) return false;
      holes |= UINT32_C(1) << j;
    }
  return asm_old_value_needed(block, holes);
}
/* Registers an #asm operand may take, in order: the allocatable
   caller-saved ones, then the callee-saved ones the allocator also uses,
   which the prologue saves only when a block takes one (ssa_allocate's
   used_callee; Windows x64 has four, kept in the caller's home area).
   Windows on Arm saves none, so it has only the first. */
static size_t asm_pool(const BackendContext *ctx, uint8_t *pool) {
  static const uint8_t x86[] = {X_RAX, X_RCX, X_RDX, X_RSI, X_RDI, X_R8, X_R9, X_RBX, X_R12, X_R13, X_R14, X_R15};
  static const uint8_t win64[] = {X_RAX, X_RCX, X_RDX, X_R8, X_R9, X_RSI, X_RDI, X_RBX, X_R12};
  static const uint8_t a64[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28};
  static const uint8_t rv[] = {10, 11, 12, 13, 14, 15, 16, 17, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
  const uint8_t *from = ctx->a64 ? a64 : ctx->rv64 ? rv : ctx->win64 ? win64 : x86;
  size_t n = ctx->a64 ? (ctx->winarm64 ? 14 : sizeof(a64)) : ctx->rv64 ? sizeof(rv) : ctx->win64 ? sizeof(win64) : sizeof(x86);
  memcpy(pool, from, n);
  return n;
}
/* Registers the block names in its text or uses implicitly: an operand
   never gets one. written receives those it writes, including what the
   target's kernel writes in a system call beyond Linux's registers. */
static uint64_t asm_named_registers(const BackendContext *ctx, const AsmBlock *block, uint64_t *written) {
  uint64_t named = 0;
  uint64_t kernel = asm_kernel_writes(block, ctx->asm_kernel);
  *written = block->writes | kernel;
  for (size_t i = 0; i < block->count; ++i) {
    const AsmInstruction *in = &block->instructions[i];
    if (!in->entry) continue;
    for (size_t k = 0; k < in->count; ++k) {
      const AsmOperand *op = &in->operands[k];
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_GPR && op->reg >= 0 && op->reg < 32) {
        named |= UINT64_C(1) << op->reg;
        char access = in->entry->access[k];
        if (access == 'w' || access == 'x') *written |= UINT64_C(1) << op->reg;
      }
      if (op->kind == ASM_OPERAND_MEM) {
        if (op->reg >= 0 && op->reg < 32) named |= UINT64_C(1) << op->reg;
        if (op->index >= 0 && op->index < 32) named |= UINT64_C(1) << op->index;
      }
    }
  }
  return named | block->reads | block->writes | kernel;
}
static int32_t ssa_asm(Ssa *s, const DynIrExpr *e, unsigned depth) {
  BackendContext *ctx = s->ctx;
  const DynIrProgram *ir = s->ir;
  if (e->item_count > 32 || (uint64_t)e->item_start + e->item_count > ir->item_count) { SSA_GIVE_UP(s); return 0; }
  s->asm_blocks = ssa_grow(s, s->asm_blocks, &s->asm_capacity, s->asm_count + 1, sizeof(*s->asm_blocks));
  if (s->failed) return 0;
  uint32_t index = s->asm_count++;
  struct SsaAsm *info = &s->asm_blocks[index];
  memset(info, 0, sizeof(*info));
  info->expression = (DynExprId)(e - ir->expressions);
  asm_operands(ctx, ir, e, info->infos, info->symbols, info->values);
  const char *lines[256];
  size_t lengths[256];
  size_t line_count = asm_lines(&ir->strings[e->integer], lines, lengths, 256);
  AsmBlock block;
  if (!asm_parse(asm_target_arch(ctx), lines, lengths, line_count, info->infos, e->item_count, &block)) {
    asm_block_free(&block);
    SSA_GIVE_UP(s);
    return 0;
  }
  uint64_t written = 0;
  uint64_t taken = asm_named_registers(s->ctx, &block, &written);
  /* Never the stack, frame or link registers (or gp/tp on RISC-V). */
  taken |= ctx->rv64 ? (UINT64_C(1) << 0 | UINT64_C(1) << 1 | UINT64_C(1) << 2 | UINT64_C(1) << 3 | UINT64_C(1) << 4 |
                        UINT64_C(1) << 8)
           : ctx->a64 ? (UINT64_C(1) << 29 | UINT64_C(1) << 30 | UINT64_C(1) << 31)
                      : (UINT64_C(1) << X_RSP | UINT64_C(1) << X_RBP);
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (block.holes[i].fixed >= 0) taken |= UINT64_C(1) << block.holes[i].fixed;
  uint64_t taken0 = taken;
  uint8_t pool[32];
  size_t pool_count = asm_pool(ctx, pool), next = 0;
  int16_t reg[32];
  /* Read operands are evaluated first, so a parameter can keep the register
     it arrives in. */
  int32_t read_value[32];
  for (uint32_t i = 0; i < e->item_count; ++i) {
    read_value[i] = -1;
    if (!asm_input_hole(ir, e, &block, info->infos, i)) continue;
    read_value[i] = info->infos[i].kind == ASM_HOLE_CONSTANT
        ? ssa_const(s, (uint64_t)info->values[i].imm, SC_INT)
        : ssa_expr(s, ir->items[e->item_start + i].expression, NULL, depth + 1);
    if (s->failed || s->unsupported) { asm_block_free(&block); return 0; }
  }
  /* Fixed registers first, and the holes of a place one of them names. */
  uint64_t fixed_registers = 0;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    reg[i] = block.holes[i].as == ASM_OPERAND_REG ? (int16_t)asm_hole_register(ir, e, &block, info->infos, i) : -1;
    if (reg[i] >= 0) fixed_registers |= UINT64_C(1) << reg[i];
  }
  for (uint32_t i = 0; i < e->item_count; ++i) {
    if (block.holes[i].as != ASM_OPERAND_REG || reg[i] >= 0 || read_value[i] < 0) continue;
    const SsaValue *p = &s->values[read_value[i]];
    if (p->op != SO_PARAM) continue;
    int arrives = ssa_location_register(ctx, (int)p->aux);
    for (size_t k = 0; k < pool_count && reg[i] < 0; ++k)
      if (pool[k] == arrives && !(taken >> arrives & 1)) {
        reg[i] = (int16_t)arrives;
        taken |= UINT64_C(1) << arrives;
      }
  }
  /* Read operands take pool registers before write-only ones. */
  for (unsigned pass = 0; pass < 2; ++pass)
  for (uint32_t i = 0; i < e->item_count; ++i) {
    if (reg[i] >= 0 || block.holes[i].as != ASM_OPERAND_REG) continue;
    if (pass == 0 && !(block.holes[i].access & ASM_ACCESS_READ)) continue;
    /* The same variable listed twice shares one register. */
    for (uint32_t j = 0; j < e->item_count && reg[i] < 0; ++j)
      if (reg[j] >= 0 && block.holes[j].fixed < 0 && info->infos[i].kind == ASM_HOLE_VALUE &&
          info->infos[j].kind == ASM_HOLE_VALUE && asm_same_operand(ir, e, i, j))
        reg[i] = reg[j];
    while (reg[i] < 0 && next < pool_count) {
      if (!(taken >> pool[next] & 1)) {
        reg[i] = pool[next];
        taken |= UINT64_C(1) << pool[next];
      }
      ++next;
    }
    if (reg[i] < 0) {
      asm_block_free(&block);
      backend_report(ctx, "#asm has more register operands than free registers\n");
      ctx->text.failed = true;
      SSA_GIVE_UP(s);
      return 0;
    }
  }
  int32_t inputs[32];
  uint32_t input_count = 0;
  uint64_t claimed = written;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    info->leader[i] = info->input[i] = -1;
    info->values[i].reg = reg[i];
    if (reg[i] < 0) {
      if (info->infos[i].kind == ASM_HOLE_CONSTANT) info->values[i].as = ASM_OPERAND_IMM;
      continue;
    }
    info->values[i].as = ASM_OPERAND_REG;
    claimed |= UINT64_C(1) << reg[i];
    if (!(fixed_registers >> reg[i] & 1))
      for (uint32_t j = 0; j <= i && info->leader[i] < 0; ++j)
        if (reg[j] == reg[i]) info->leader[i] = (int8_t)j;
    if (read_value[i] < 0) continue;
    bool shared = false;
    for (uint32_t j = 0; j < input_count; ++j)
      if (info->input_reg[j] == reg[i]) { shared = true; info->input[i] = (int8_t)j; }
    if (shared) continue;
    info->input[i] = (int8_t)input_count;
    info->input_reg[input_count] = (uint8_t)reg[i];
    inputs[input_count++] = read_value[i];
  }
  info->taken = taken0;
  info->written = written;
  info->call = block.has_call;
  if (block.has_call) {
    claimed |= ssa_caller_saved(ctx);
    s->calls = true;
  }
  info->clobbers = claimed;
  info->memory = block.memory != ASM_MEMORY_NONE || block.has_call;
  int32_t v = ssa_emit(s, SO_ASM, SC_NONE, -1, -1, -1, index, 0);
  if (s->failed) { asm_block_free(&block); return 0; }
  s->values[v].list = ssa_list(s, inputs, input_count);
  s->values[v].count = input_count;
  for (uint32_t i = 0; i < 32; ++i) s->asm_results[i] = -1;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    if (reg[i] < 0 || !(block.holes[i].access & ASM_ACCESS_WRITE)) continue;
    int32_t out = -1;
    for (uint32_t j = 0; j < i; ++j) if (reg[j] == reg[i] && s->asm_results[j] >= 0) out = s->asm_results[j];
    if (out < 0) out = ssa_emit(s, SO_ASM_OUT, SC_INT, v, -1, -1, reg[i], 0);
    s->asm_results[i] = out;
  }
  /* A narrow output takes the form the rest of the code keeps its type in;
     x86-64 and AArch64 writes of 32-bit registers already zero-extend. */
  for (uint32_t i = 0; i < e->item_count; ++i) {
    if (s->asm_results[i] < 0) continue;
    DynType type = ir->expressions[ir->items[e->item_start + i].expression].type;
    unsigned bits = type == DYN_TYPE_BOOL ? 8 : integer_type(type) ? integer_bits(type) : 64;
    bool sign = integer_type(type) && signed_scalar(type);
    if (bits >= 64 || (bits == 32 && !sign && !ctx->rv64)) continue;
    int32_t raw = s->asm_results[i];
    int32_t narrow = ssa_emit(s, SO_EXT, SC_INT, raw, -1, -1, bits, sign);
    for (uint32_t j = i; j < e->item_count; ++j)
      if (s->asm_results[j] == raw) s->asm_results[j] = narrow;
  }
  asm_block_free(&block);
  return v;
}
/* A call of a function whose body is only #asm ending in `ret`, such as
   std/os/linux/sys's raw0..raw5 system call stubs, runs the block in place:
   the arguments go into the registers the parameters arrive in, the result
   comes from the ABI result register and the block clobbers what its
   instructions write, not every caller-saved register. The text may name
   those registers, since they hold what they would at the call. It must not
   touch the stack pointer (raw6 reads its seventh argument from the stack),
   end control flow before its `ret` or take operands. A call of one also
   stops memory forwarding, as #asm that touches memory does. */
static int asm_parameter_register(const BackendContext *ctx, uint32_t index);
static uint32_t ssa_asm_callee(const Ssa *s, const DynIrFunction *f, const DynIrExpr *call) {
  const DynIrProgram *ir = s->ir;
  BackendContext *ctx = s->ctx;
  if (!f->asm_only || !f->asm_ends || f->variadic || f->body_count != 1 || ctx->debug_mode || ctx->rv32 || ctx->t32 ||
      call->item_count != f->param_count || (uint64_t)f->param_start + f->param_count > ir->param_count ||
      f->body_start >= ir->child_count || ir->children[f->body_start] >= ir->statement_count)
    return UINT32_MAX;
  if (f->return_type != DYN_TYPE_VOID && !asm_value_width(f->return_type)) return UINT32_MAX;
  for (uint32_t i = 0; i < f->param_count; ++i)
    if (asm_parameter_register(ctx, i) < 0 || !asm_value_width(ir->params[f->param_start + i].type)) return UINT32_MAX;
  const DynIrStmt *st = &ir->statements[ir->children[f->body_start]];
  if (st->kind != DYN_STMT_EXPR || st->expression >= ir->expression_count) return UINT32_MAX;
  const DynIrExpr *e = &ir->expressions[st->expression];
  if (e->kind != DYN_EXPR_ASM || e->item_count || e->integer >= ir->string_count) return UINT32_MAX;
  const char *lines[256];
  size_t lengths[256];
  size_t n = asm_lines(&ir->strings[e->integer], lines, lengths, 256);
  while (n && strspn(lines[n - 1], " \t") == lengths[n - 1]) --n;
  if (n < 2 || n >= 256) return UINT32_MAX;
  size_t at = strspn(lines[n - 1], " \t"), end = lengths[n - 1];
  while (end > at && (lines[n - 1][end - 1] == ' ' || lines[n - 1][end - 1] == '\t')) --end;
  if (end - at != 3 || memcmp(lines[n - 1] + at, "ret", 3)) return UINT32_MAX;
  AsmBlock block;
  bool ok = asm_parse(asm_target_arch(ctx), lines, lengths, n - 1, NULL, 0, &block);
  uint64_t written = 0;
  uint64_t named = ok ? asm_named_registers(s->ctx, &block, &written) : 0;
  int sp = asm_stack_pointer((AsmArch)asm_target_arch(ctx));
  ok = ok && !block.ends_flow && !block.writes_sp && !block.jumps_out && !block.has_call && sp >= 0 && !(named >> sp & 1);
  /* A result is what the text leaves in the result register. */
  int result = ctx->a64 ? 0 : ctx->rv64 ? 10 : X_RAX;
  ok = ok && (f->return_type == DYN_TYPE_VOID || (written >> result & 1));
  asm_block_free(&block);
  return ok ? (uint32_t)n - 1 : UINT32_MAX;
}
static int32_t ssa_asm_call(Ssa *s, const DynIrExpr *call, const DynIrFunction *f, uint32_t lines, unsigned depth) {
  BackendContext *ctx = s->ctx;
  const DynIrProgram *ir = s->ir;
  const DynIrExpr *e = &ir->expressions[ir->statements[ir->children[f->body_start]].expression];
  int32_t inputs[32];
  for (uint32_t i = 0; i < call->item_count; ++i) {
    inputs[i] = ssa_expr(s, ir->items[call->item_start + i].expression, NULL, depth + 1);
    if (s->failed || s->unsupported) return 0;
  }
  const char *text[256];
  size_t lengths[256];
  size_t n = asm_lines(&ir->strings[e->integer], text, lengths, 256);
  AsmBlock block;
  if (!asm_parse(asm_target_arch(ctx), text, lengths, n < lines ? n : lines, NULL, 0, &block)) {
    asm_block_free(&block);
    SSA_GIVE_UP(s);
    return 0;
  }
  uint64_t written = 0;
  (void)asm_named_registers(s->ctx, &block, &written);
  bool memory = true;
  asm_block_free(&block);
  s->asm_blocks = ssa_grow(s, s->asm_blocks, &s->asm_capacity, s->asm_count + 1, sizeof(*s->asm_blocks));
  if (s->failed) return 0;
  uint32_t index = s->asm_count++;
  struct SsaAsm *info = &s->asm_blocks[index];
  memset(info, 0, sizeof(*info));
  info->expression = (DynExprId)(e - ir->expressions);
  info->lines = (uint16_t)lines;
  /* The inputs' registers count as written: moving the arguments in
     replaces whatever they held. */
  for (uint32_t i = 0; i < call->item_count; ++i) {
    info->input_reg[i] = (uint8_t)asm_parameter_register(ctx, i);
    written |= UINT64_C(1) << info->input_reg[i];
  }
  info->written = written;
  info->clobbers = written;
  info->memory = memory;
  int32_t v = ssa_emit(s, SO_ASM, SC_NONE, -1, -1, -1, index, 0);
  if (s->failed) return 0;
  s->values[v].list = ssa_list(s, inputs, call->item_count);
  s->values[v].count = call->item_count;
  if (f->return_type == DYN_TYPE_VOID) return 0;
  int result = ctx->a64 ? 0 : ctx->rv64 ? 10 : X_RAX;
  int32_t out = ssa_emit(s, SO_ASM_OUT, SC_INT, v, -1, -1, result, 0);
  unsigned bits = asm_value_width(f->return_type);
  bool sign = integer_type(f->return_type) && signed_scalar(f->return_type);
  if (bits < 64 && !(bits == 32 && !sign && !ctx->rv64)) out = ssa_emit(s, SO_EXT, SC_INT, out, -1, -1, bits, sign);
  return out;
}
/* A descriptor slice of an array, pointer or descriptor. */
static int32_t ssa_slice(Ssa *s, const DynIrExpr *e, int32_t *second, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (e->left >= ir->expression_count) { SSA_GIVE_UP(s); return 0; }
  DynType base = ir->expressions[e->left].type;
  bool raw = dyn_type_is_pointer(base);
  int32_t data, length = -1;
  if (dyn_type_is_array(base)) {
    if (base - DYN_TYPE_ARRAY_BASE >= ir->array_count) { SSA_GIVE_UP(s); return 0; }
    data = ssa_address(s, e->left, depth + 1);
    length = ssa_const(s, ir->arrays[base - DYN_TYPE_ARRAY_BASE].length, SC_INT);
  } else if (raw) {
    if (base - DYN_TYPE_POINTER_BASE >= ir->pointer_count) { SSA_GIVE_UP(s); return 0; }
    data = ssa_expr(s, e->left, NULL, depth + 1);
    ssa_checked_address(s, data, ir->pointers[base - DYN_TYPE_POINTER_BASE].pointee);
  } else if (descriptor(base) && base != DYN_TYPE_ANY) data = ssa_expr(s, e->left, &length, depth + 1);
  else { SSA_GIVE_UP(s); return 0; }
  int32_t start = e->right == DYN_NO_EXPR ? ssa_const(s, 0, SC_INT) : ssa_index(s, e->right, depth + 1);
  int32_t end;
  if (e->integer == DYN_NO_EXPR && !raw) end = length;
  else if (e->integer == DYN_NO_EXPR) { SSA_GIVE_UP(s); return 0; }
  else end = ssa_index(s, (DynExprId)e->integer, depth + 1);
  ssa_check(s, start, end, CC_BE, GUARD_SLICE_ORDER);
  if (!raw) ssa_check(s, end, length, CC_BE, GUARD_SLICE_BOUNDS);
  DynType element = e->type == DYN_TYPE_STRING ? DYN_TYPE_U8 : ir->slices[e->type - DYN_TYPE_SLICE_BASE].element;
  uint32_t size, alignment;
  if (!layout(ir, element, &size, &alignment, 0)) { SSA_GIVE_UP(s); return 0; }
  if (second) *second = ssa_emit(s, SO_SUB, SC_INT, end, start, -1, 0, 0);
  return ssa_element(s, data, start, size);
}
static int32_t ssa_constant_scalar(Ssa *s, const DynIrExpr *e, bool *found) {
  uint64_t bits;
  *found = scalar(s->ir, e->type) && constant_bits(s->ctx, s->ir, e, &bits, 0);
  return *found ? ssa_const(s, bits, ssa_class(e->type)) : 0;
}
static int32_t ssa_range_test(Ssa *s, const DynIrExpr *e, unsigned depth);
static bool ssa_pure_condition(const DynIrProgram *ir, DynExprId id, unsigned *budget);
static int32_t ssa_expr_value(Ssa *, DynExprId, int32_t *, unsigned);
static int32_t ssa_expr(Ssa *s, DynExprId id, int32_t *second, unsigned depth) {
  uint32_t saved_origin = s->check_origin;
  if (id < s->ir->expression_count && s->ir->expressions[id].check_origin) s->check_origin = s->ir->expressions[id].check_origin;
  int32_t result = ssa_expr_value(s, id, second, depth);
  s->check_origin = saved_origin;
  return result;
}
static int32_t ssa_expr_value(Ssa *s, DynExprId id, int32_t *second, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (s->unsupported || s->failed || depth > MAX_DEPTH || id >= ir->expression_count || s->current == UINT32_MAX) {
    SSA_GIVE_UP(s); return 0;
  }
  const DynIrExpr *e = &ir->expressions[id];
  if (s->unwinding)
    for (uint32_t i = s->capture_count; i-- > 0;)
      if (s->captures[i].expression == id) {
        if (pair_value(e->type) && second) *second = ssa_read(s, s->captures[i].variable + 1, s->current, SC_INT);
        return ssa_read(s, s->captures[i].variable, s->current, ssa_class(e->type));
      }
  bool found;
  int32_t constant = ssa_constant_scalar(s, e, &found);
  if (found) return constant;
  switch (e->kind) {
  case DYN_EXPR_INT:
    if (int128_type(e->type)) {
      if (second) *second = ssa_const(s, 0, SC_INT);
      return ssa_const(s, e->integer, SC_INT);
    }
    SSA_GIVE_UP(s); return 0;
  case DYN_EXPR_INT128:
    if (int128_type(e->type) && e->integer < ir->int128_count) {
      if (second) *second = ssa_const(s, ir->int128s[e->integer].hi, SC_INT);
      return ssa_const(s, ir->int128s[e->integer].lo, SC_INT);
    }
    SSA_GIVE_UP(s); return 0;
  case DYN_EXPR_CHAR: case DYN_EXPR_BOOL: case DYN_EXPR_FLOAT:
    SSA_GIVE_UP(s); return 0; /* constant_bits handles every valid literal */
  case DYN_EXPR_NIL:
    if (pair_value(e->type)) { if (second) *second = ssa_const(s, 0, SC_INT); return ssa_const(s, 0, SC_INT); }
    if (dyn_type_is_pointer(e->type) || e->type == DYN_TYPE_RAWPTR || e->type == DYN_TYPE_CSTR || dyn_type_is_function(e->type)) return ssa_const(s, 0, SC_INT);
    break;
  case DYN_EXPR_STRING: {
    bool is_cstr = e->type == DYN_TYPE_CSTR;
    if (e->integer >= ir->string_count || (!descriptor(e->type) && !is_cstr)) break;
    const DynIrString *string = &ir->strings[e->integer];
    if (s->defer_literals && string->length) {
      /* Equal contents share one placeholder, as they share one offset. */
      s->literal_uses = ssa_grow(s, s->literal_uses, &s->literal_use_capacity, s->literal_use_count + 1, sizeof(uint32_t));
      if (s->failed) return 0;
      uint32_t canonical = s->ctx->literal_canonical[e->integer];
      s->literal_uses[s->literal_use_count++] = canonical;
      if (!is_cstr && second) *second = ssa_const(s, string->length, SC_INT);
      return ssa_symbol(s, SSA_PENDING_LITERAL, SYM_LOCAL, (int64_t)canonical);
    }
    /* Empty strings take offset 0 without interning; workers must not read
       the shared section state. */
    if (s->defer_literals) {
      if (!is_cstr && second) *second = ssa_const(s, 0, SC_INT);
      return ssa_symbol(s, 1, SYM_LOCAL, 0);
    }
    size_t at = literal(s->ctx, (const char *)string->data, string->length);
    if (s->ctx->rodata.failed) { ssa_out_of_memory(s); return 0; }
    if (!is_cstr && second) *second = ssa_const(s, string->length, SC_INT);
    return ssa_symbol(s, 1, SYM_LOCAL, (int64_t)at);
  }
  case DYN_EXPR_NAME: {
    uint32_t local;
    if (!ssa_local_index(s, e->integer, &local)) return 0;
    DynType type = ir->locals[e->integer].type;
    if (ssa_in_memory(s, local)) return ssa_load_value(s, ssa_local_address(s, local), type, second);
    if (pair_value(type) && second) *second = ssa_read(s, 2 * local + 1, s->current, SC_INT);
    return ssa_read(s, 2 * local, s->current, ssa_class(type));
  }
  case DYN_EXPR_GLOBAL: {
    if (e->integer >= ir->global_count || !s->ctx->global_symbols[e->integer]) break;
    int32_t address = ssa_symbol(s, s->ctx->global_symbols[e->integer], s->ctx->global_tls[e->integer] ? SYM_TLS : SYM_GLOBAL, 0);
    return ssa_load_value(s, address, e->type, second);
  }
  case DYN_EXPR_FUNCTION:
    if (e->integer >= ir->function_count || !s->ctx->function_symbols[e->integer]) break;
    return ssa_symbol(s, s->ctx->function_symbols[e->integer], SYM_FUNCTION, 0);
  case DYN_EXPR_FIELD: {
    const DynIrField *bf = ir_bitfield(ir, e);
    if (bf) {
      int32_t base = ssa_field_base(s, e, depth + 1);
      return ssa_load_bitfield(s, base, bf->bit_offset, bf->bit_width, e->type);
    }
    if (aggregate(ir, e->type)) return ssa_address(s, id, depth + 1);
    return ssa_load_value(s, ssa_address(s, id, depth + 1), e->type, second);
  }
  case DYN_EXPR_INDEX:
    if (aggregate(ir, e->type)) return ssa_address(s, id, depth + 1);
    return ssa_load_value(s, ssa_address(s, id, depth + 1), e->type, second);
  case DYN_EXPR_LEN: {
    if (e->left >= ir->expression_count) break;
    DynType type = ir->expressions[e->left].type;
    if (descriptor(type) && type != DYN_TYPE_ANY) {
      int32_t length = 0;
      ssa_expr(s, e->left, &length, depth + 1);
      return length;
    }
    if (dyn_type_is_simd(type)) return ssa_const(s, dyn_simd_lanes(type), SC_INT);
    if (!dyn_type_is_array(type) || type - DYN_TYPE_ARRAY_BASE >= ir->array_count) break;
    return ssa_const(s, ir->arrays[type - DYN_TYPE_ARRAY_BASE].length, SC_INT);
  }
  case DYN_EXPR_SLICE:
    return ssa_slice(s, e, second, depth);
  case DYN_EXPR_CONVERT:
    if (descriptor(e->type) && e->type != DYN_TYPE_ANY) {
      if (e->left >= ir->expression_count || !descriptor(ir->expressions[e->left].type)) break;
      return ssa_expr(s, e->left, second, depth + 1);
    }
    if (e->type == DYN_TYPE_ANY) {
      /* any is {type id, pointer to a boxed copy}. */
      if (e->left >= ir->expression_count) break;
      DynType source = ir->expressions[e->left].type;
      int32_t box = ssa_temporary(s, source);
      ssa_initialize(s, box, source, e->left, depth + 1);
      if (second) *second = box;
      return ssa_const(s, source, SC_INT);
    }
    /* fall through */
  case DYN_EXPR_CAST:
    if (descriptor(e->type) && e->type != DYN_TYPE_ANY && e->left < ir->expression_count &&
        descriptor(ir->expressions[e->left].type))
      return ssa_expr(s, e->left, second, depth + 1);
    if (dyn_type_is_simd(e->type)) {
      if (e->left >= ir->expression_count) break;
      if (ir->expressions[e->left].type == e->type) return ssa_expr(s, e->left, NULL, depth + 1);
      int32_t elem_val = ssa_expr(s, e->left, NULL, depth + 1);
      return ssa_simd_splat(s, e->type, elem_val);
    }
    if (!scalar(ir, e->type) && !int128_type(e->type)) break;
    return ssa_cast(s, e, second, depth);
  case DYN_EXPR_BITCAST: {
    if (e->left >= ir->expression_count) break;
    DynType from = ir->expressions[e->left].type;
    if (dyn_type_is_simd(e->type) || dyn_type_is_simd(from)) {
      uint32_t fsz, fal, tsz, tal;
      if (!layout(ir, from, &fsz, &fal, 0) || !layout(ir, e->type, &tsz, &tal, 0) || fsz != tsz) break;
      if (aggregate(ir, from) && aggregate(ir, e->type)) {
        int32_t src = ssa_expr(s, e->left, NULL, depth + 1);
        int32_t dst = ssa_temporary(s, e->type);
        ssa_copy_aggregate(s, dst, src, tsz, fal < tal ? fal : tal);
        return dst;
      }
      if (int128_type(from) && dyn_type_is_simd(e->type)) {
        int32_t hi = -1, lo = ssa_expr(s, e->left, &hi, depth + 1);
        int32_t dst = ssa_temporary(s, e->type);
        ssa_store_value(s, dst, from, lo, hi);
        return dst;
      }
      if (dyn_type_is_simd(from) && int128_type(e->type)) {
        int32_t src = ssa_expr(s, e->left, NULL, depth + 1);
        return ssa_load_value(s, src, e->type, second);
      }
      break;
    }
    if (int128_type(e->type) && int128_type(from))
      return ssa_expr(s, e->left, second, depth + 1);
    if (!scalar(ir, from) || !(integer_type(e->type) || float_type(e->type) || is_f16(e->type)) ||
        !(integer_type(from) || float_type(from) || is_f16(from)) || memory_bits(e->type) != memory_bits(from)) break;
    int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
    if (float_type(e->type) != float_type(from)) v = ssa_emit(s, SO_BITS, ssa_class(e->type), v, -1, -1, 0, 0);
    return ssa_normalize(s, v, e->type);
  }
  case DYN_EXPR_UNARY:
    return ssa_unary(s, e, second, depth);
  case DYN_EXPR_BINARY: {
    if (e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR) {
      int32_t range = ssa_range_test(s, e, depth);
      if (range >= 0) return range;
      /* A right side that cannot trap, call or read memory runs anyway:
         the result is the two bools and-ed or or-ed, with no branch. */
      unsigned budget = 32;
      if (!s->ctx->debug_mode && ssa_pure_condition(ir, e->right, &budget)) {
        int32_t left = ssa_expr(s, e->left, NULL, depth + 1);
        int32_t right = ssa_expr(s, e->right, NULL, depth + 1);
        return ssa_emit(s, e->op == DYN_OP_LOGICAL_AND ? SO_AND : SO_OR, SC_INT, left, right, -1, 0, 0);
      }
      /* left && right is left ? right : 0; left || right is left ? 1 : right. */
      int32_t left = ssa_expr(s, e->left, NULL, depth + 1);
      uint32_t right_block = ssa_block(s), join = ssa_block(s), from = s->current;
      if (s->failed) return 0;
      uint32_t variable = s->variable_count + s->hidden_variables++;
      ssa_write(s, variable, left);
      if (e->op == DYN_OP_LOGICAL_AND) ssa_branch(s, left, right_block, join);
      else ssa_branch(s, left, join, right_block);
      ssa_seal(s, right_block);
      s->current = right_block;
      int32_t right = ssa_expr(s, e->right, NULL, depth + 1);
      ssa_write(s, variable, right);
      ssa_jump(s, join);
      ssa_seal(s, join);
      s->current = join;
      (void)from;
      return ssa_read(s, variable, join, SC_INT);
    }
    if (e->left < ir->expression_count && dyn_type_is_simd(ir->expressions[e->left].type)) {
      int32_t lhs = ssa_expr(s, e->left, NULL, depth + 1);
      int32_t rhs = ssa_expr(s, e->right, NULL, depth + 1);
      return ssa_simd_binary(s, ir->expressions[e->left].type, (DynOperator)e->op, lhs, rhs);
    }
    if (e->left < ir->expression_count && int128_type(ir->expressions[e->left].type)) {
      if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return 0; }
      int32_t a_hi = -1, b_hi = -1;
      int32_t a_lo = ssa_expr(s, e->left, &a_hi, depth + 1);
      int32_t b_lo = (e->op == DYN_OP_SHL || e->op == DYN_OP_SHR)
                         ? ssa_expr(s, e->right, NULL, depth + 1)
                         : ssa_expr(s, e->right, &b_hi, depth + 1);
      return ssa_i128_binary(s, ir->expressions[e->left].type, (DynOperator)e->op, e->wrap,
                             a_lo, a_hi, b_lo, b_hi, second);
    }
    int32_t left = ssa_expr(s, e->left, NULL, depth + 1);
    int32_t right = ssa_expr(s, e->right, NULL, depth + 1);
    return ssa_binary(s, e, left, right);
  }
  case DYN_EXPR_CALL: case DYN_EXPR_INDIRECT_CALL:
    return ssa_call(s, e, second, depth, -1);
  case DYN_EXPR_ASM:
    return ssa_asm(s, e, depth);
  case DYN_EXPR_ASM_RESULT:
    if (e->integer >= 32 || s->asm_results[e->integer] < 0) { SSA_GIVE_UP(s); return 0; }
    return s->asm_results[e->integer];
  case DYN_EXPR_STRUCT: case DYN_EXPR_ARRAY: {
    if (s->ctx->literal_offsets[id])
      return ssa_symbol(s, s->ctx->literals_symbol, SYM_LOCAL, s->ctx->literal_offsets[id] - 1);
    int32_t address = ssa_temporary(s, e->type);
    ssa_initialize(s, address, e->type, id, depth + 1);
    return address;
  }
  case DYN_EXPR_ENUM: {
    if (!dyn_type_is_enum(e->type) || e->type - DYN_TYPE_ENUM_BASE >= ir->enum_count || e->integer >= ir->variant_count) break;
    const DynIrEnum *en = &ir->enums[e->type - DYN_TYPE_ENUM_BASE];
    const DynIrVariant *variant = &ir->variants[e->integer];
    if (!en->has_payload) {
      uint64_t tag = variant->tag;
      unsigned bits = integer_bits(en->tag_type);
      if (bits < 64) {
        tag &= (UINT64_C(1) << bits) - 1;
        if (signed_scalar(en->tag_type) && (tag >> (bits - 1) & 1)) tag |= UINT64_MAX << bits;
      }
      return ssa_const(s, tag, SC_INT);
    }
    int32_t address = ssa_temporary(s, e->type);
    uint32_t size, alignment;
    if (!layout(ir, e->type, &size, &alignment, 0)) break;
    ssa_emit(s, SO_ZEROMEM, SC_NONE, address, -1, -1, size, 0);
    ssa_store(s, address, -1, 1, 0, ssa_memory_type(ir, en->tag_type), ssa_const(s, variant->tag, SC_INT));
    if (variant->payload_type != DYN_TYPE_VOID) {
      if (e->item_count != 1 || e->item_start >= ir->item_count) break;
      uint32_t tag_size = (memory_bits(en->tag_type) + 7) / 8, a = (uint32_t)en->payload_alignment;
      int32_t payload = ssa_add_offset(s, address, (tag_size + a - 1) & ~(a - 1));
      ssa_initialize(s, payload, variant->payload_type, ir->items[e->item_start].expression, depth + 1);
    }
    return address;
  }
  default:
    break;
  }
  SSA_GIVE_UP(s);
  return 0;
}
/* 64-bit add, subtract or multiply that panics on overflow. */
static int32_t ssa_checked(Ssa *s, SsaOp op, int32_t a, int32_t b, bool sign) {
  /* RISC-V has no overflow flags; its checks are always explicit. */
  if (!s->ctx->rv64) return ssa_emit(s, op, SC_INT, a, b, -1, 0, sign);
  SsaOp plain = op == SO_ADDO ? SO_ADD : op == SO_SUBO ? SO_SUB : SO_MUL;
  int32_t r = ssa_emit(s, plain, SC_INT, a, b, -1, 0, 0), zero = ssa_const(s, 0, SC_INT);
  if (op == SO_MULO) {
    if (s->ctx->rv32 || s->ctx->t32) {
      int32_t fits = ssa_emit(s, SO_MULOK32, SC_INT, a, b, -1, 0, sign);
      ssa_check(s, fits, zero, CC_NE, GUARD_OVERFLOW);
      return r;
    }
    int32_t high = ssa_emit(s, SO_MULH, SC_INT, a, b, -1, 0, sign);
    int32_t expected = sign ? ssa_emit(s, SO_SAR, SC_INT, r, ssa_const(s, 63, SC_INT), -1, 0, 0) : zero;
    ssa_check(s, high, expected, CC_E, GUARD_OVERFLOW);
  } else if (!sign) ssa_check(s, op == SO_ADDO ? r : a, op == SO_ADDO ? a : b, CC_AE, GUARD_OVERFLOW);
  else {
    /* Signed overflow: the result's sign differs from what the operands allow. */
    int32_t x = op == SO_ADDO ? ssa_emit(s, SO_XOR, SC_INT, a, r, -1, 0, 0) : ssa_emit(s, SO_XOR, SC_INT, a, b, -1, 0, 0);
    int32_t y = op == SO_ADDO ? ssa_emit(s, SO_XOR, SC_INT, b, r, -1, 0, 0) : ssa_emit(s, SO_XOR, SC_INT, a, r, -1, 0, 0);
    ssa_check(s, ssa_emit(s, SO_AND, SC_INT, x, y, -1, 0, 0), zero, CC_GE, GUARD_OVERFLOW);
  }
  return r;
}
static bool ssa_is_const(Ssa *s, int32_t id, uint64_t *value);
static int32_t ssa_binary(Ssa *s, const DynIrExpr *e, int32_t left, int32_t right) {
  const DynIrProgram *ir = s->ir;
  DynType operand = ir->expressions[e->left].type;
  bool comparison = e->op >= DYN_OP_EQ && e->op <= DYN_OP_GE;
  if (is_f16(operand)) {
    int32_t lf = ssa_f16_to_f32(s, left), rf = ssa_f16_to_f32(s, right);
    if (comparison) return ssa_emit(s, SO_FCMP, SC_INT, lf, rf, -1, e->op - DYN_OP_EQ, 0);
    SsaOp op = e->op == DYN_OP_ADD ? SO_FADD : e->op == DYN_OP_SUB ? SO_FSUB : e->op == DYN_OP_MUL ? SO_FMUL :
               e->op == DYN_OP_DIV ? SO_FDIV : SO_COUNT;
    if (op == SO_COUNT) { SSA_GIVE_UP(s); return 0; }
    return ssa_f32_to_f16(s, ssa_emit(s, op, SC_F32, lf, rf, -1, 0, 0));
  }
  if (float_type(operand)) {
    uint8_t cls = ssa_class(operand);
    if (comparison) {
      int32_t v = ssa_emit(s, SO_FCMP, SC_INT, left, right, -1, e->op - DYN_OP_EQ, 0);
      return v;
    }
    if (e->op == DYN_OP_REM) {
      int32_t items[6] = {left, 8, 0, right, 9, 0};
      int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, operand == DYN_TYPE_F32 ? 8 : 7, 1);
      if (s->failed) return 0;
      s->values[call].list = ssa_list(s, items, 6); s->values[call].count = 2;
      s->calls = true;
      return ssa_emit(s, SO_RESULT, cls, call, -1, -1, X_XMM0, 0);
    }
    SsaOp op = e->op == DYN_OP_ADD ? SO_FADD : e->op == DYN_OP_SUB ? SO_FSUB : e->op == DYN_OP_MUL ? SO_FMUL :
               e->op == DYN_OP_DIV ? SO_FDIV : SO_COUNT;
    if (op == SO_COUNT) { SSA_GIVE_UP(s); return 0; }
    return ssa_emit(s, op, cls, left, right, -1, 0, 0);
  }
  if (comparison) {
    static const Cond signed_conditions[] = {CC_E, CC_NE, CC_L, CC_LE, CC_G, CC_GE};
    static const Cond unsigned_conditions[] = {CC_E, CC_NE, CC_B, CC_BE, CC_A, CC_AE};
    unsigned index = (unsigned)(e->op - DYN_OP_EQ);
    Cond condition = signed_scalar(storage_type(ir, operand)) ? signed_conditions[index] : unsigned_conditions[index];
    return ssa_compare(s, left, right, condition);
  }
  if (!integer_type(operand)) { SSA_GIVE_UP(s); return 0; }
  DynType type = e->type;
  bool sign = signed_scalar(type);
  unsigned bits = integer_bits(storage_type(ir, type));
  int32_t result;
  switch (e->op) {
  case DYN_OP_ADD: case DYN_OP_SUB: case DYN_OP_MUL: {
    SsaOp plain = e->op == DYN_OP_ADD ? SO_ADD : e->op == DYN_OP_SUB ? SO_SUB : SO_MUL;
    SsaOp checked = e->op == DYN_OP_ADD ? SO_ADDO : e->op == DYN_OP_SUB ? SO_SUBO : SO_MULO;
    if (e->wrap) return ssa_normalize(s, ssa_emit(s, plain, SC_INT, left, right, -1, 0, 0), type);
    if (bits == 64) return ssa_checked(s, checked, left, right, sign);
    /* Normalized narrow operands cannot overflow 64 bits; the narrowed result
       must equal the full one. */
    int32_t full = ssa_emit(s, plain, SC_INT, left, right, -1, 0, 0);
    result = ssa_normalize(s, full, type);
    ssa_check(s, result, full, CC_E, GUARD_OVERFLOW);
    return result;
  }
  case DYN_OP_DIV: case DYN_OP_REM: {
    ssa_check(s, right, ssa_const(s, 0, SC_INT), CC_NE, GUARD_DIVIDE);
    if (sign) {
      int32_t minimum = ssa_compare(s, left, ssa_const(s, UINT64_C(0) - (UINT64_C(1) << (bits - 1)), SC_INT), CC_E);
      int32_t negative_one = ssa_compare(s, right, ssa_const(s, UINT64_MAX, SC_INT), CC_E);
      int32_t both = ssa_emit(s, SO_AND, SC_INT, minimum, negative_one, -1, 0, 0);
      ssa_check(s, both, ssa_const(s, 0, SC_INT), CC_E, GUARD_DIVISION_OVERFLOW);
    }
    return ssa_emit(s, e->op == DYN_OP_DIV ? SO_DIV : SO_REM, SC_INT, left, right, -1, 0, sign);
  }
  case DYN_OP_SHL: case DYN_OP_SHR: {
    uint64_t raw_amt;
    if (ssa_is_const(s, right, &raw_amt)) {
      right = ssa_const(s, raw_amt & (bits - 1), SC_INT);
    } else {
      right = ssa_emit(s, SO_AND, SC_INT, right, ssa_const(s, bits - 1, SC_INT), -1, 0, 0); /* counts are masked */
    }
    SsaOp back = sign ? SO_SAR : SO_SHR;
    if (e->op == DYN_OP_SHR) return ssa_emit(s, back, SC_INT, left, right, -1, 0, 0);
    /* An unsigned left shift by a constant k overflows exactly when the
       operand is at least 2^(bits - k): one compare instead of shifting back. */
    uint64_t amount;
    if (!sign && !e->wrap && ssa_is_const(s, right, &amount) && amount > 0 && amount < bits) {
      ssa_check(s, left, ssa_const(s, UINT64_C(1) << (bits - amount), SC_INT), CC_B, GUARD_OVERFLOW);
      return ssa_emit(s, SO_SHL, SC_INT, left, right, -1, 0, 0);
    }
    int32_t shifted = ssa_emit(s, SO_SHL, SC_INT, left, right, -1, 0, 0);
    if (e->wrap) return ssa_normalize(s, shifted, type);
    int32_t restored = ssa_emit(s, back, SC_INT, shifted, right, -1, 0, 0);
    ssa_check(s, restored, left, CC_E, GUARD_OVERFLOW);
    if (bits == 64) return shifted;
    result = ssa_normalize(s, shifted, type);
    ssa_check(s, result, shifted, CC_E, GUARD_OVERFLOW);
    return result;
  }
  case DYN_OP_BIT_AND: return ssa_emit(s, SO_AND, SC_INT, left, right, -1, 0, 0);
  case DYN_OP_BIT_OR: return ssa_emit(s, SO_OR, SC_INT, left, right, -1, 0, 0);
  case DYN_OP_BIT_XOR: return ssa_emit(s, SO_XOR, SC_INT, left, right, -1, 0, 0);
  default:
    SSA_GIVE_UP(s);
    return 0;
  }
}
/* Exactly `size` bytes at address + offset, zero-extended, never reading past them. */
static int32_t ssa_load_bytes(Ssa *s, int32_t address, uint32_t offset, uint32_t size) {
  int32_t result = -1;
  uint32_t done = 0;
  while (done < size) {
    uint32_t width = size - done >= 8 ? 8 : size - done >= 4 ? 4 : size - done >= 2 ? 2 : 1;
    int32_t piece = ssa_load(s, address, -1, 1, offset + done, SSA_MEM(width * 8, 0, 0));
    if (done) piece = ssa_emit(s, SO_SHL, SC_INT, piece, ssa_const(s, done * 8, SC_INT), -1, 0, 0);
    result = result < 0 ? piece : ssa_emit(s, SO_OR, SC_INT, result, piece, -1, 0, 0);
    done += width;
  }
  return result < 0 ? ssa_const(s, 0, SC_INT) : result;
}
static void ssa_store_bytes(Ssa *s, int32_t address, uint32_t offset, uint32_t size, int32_t value) {
  uint32_t done = 0;
  while (done < size) {
    uint32_t width = size - done >= 8 ? 8 : size - done >= 4 ? 4 : size - done >= 2 ? 2 : 1;
    int32_t piece = done ? ssa_emit(s, SO_SHR, SC_INT, value, ssa_const(s, done * 8, SC_INT), -1, 0, 0) : value;
    ssa_store(s, address, -1, 1, offset + done, SSA_MEM(width * 8, 0, 0), piece);
    done += width;
  }
}
/* Call arguments are triples in the value's list: value, location, bytes.
   Locations: 0-5 GP argument registers, 8-15 XMM registers, 32 the indirect
   target (RAX), 64 + offset an outgoing stack slot. bytes > 0 copies that many
   bytes from the address in value to the stack slot. ILP32 instead uses
   {value, SSA_ILP32_PART + AbiPart.cls, AbiPart.leaf}; only the indirect target
   retains the common {value, SSA_TARGET, 0} encoding. */
typedef struct { int32_t *items; uint32_t count, capacity; } SsaArguments;
static void ssa_argument(Ssa *s, SsaArguments *list, int32_t value, int32_t location, int32_t bytes) {
  list->items = ssa_grow_words(s, list->items, &list->capacity, list->count, list->count + 3);
  if (s->failed) return;
  list->items[list->count++] = value; list->items[list->count++] = location; list->items[list->count++] = bytes;
}
/* LP64D keeps 32-bit values sign-extended in registers, unsigned ones too. */
static int32_t ssa_rv_word(Ssa *s, int32_t value, DynType leaf) {
  if (!s->ctx->rv64 || storage_type(s->ir, leaf) != DYN_TYPE_U32) return value;
  return ssa_emit(s, SO_EXT, SC_INT, value, -1, -1, 32, 1);
}
static void ssa_pass(Ssa *s, SsaArguments *list, DynType type, int32_t value, int32_t second,
                     AbiPart *parts, unsigned count, uint32_t *stack) {
  const DynIrProgram *ir = s->ir;
  if (s->ctx->rv32 || s->ctx->t32) {
    /* Keep ABI pair/split classes distinct from SSA_TARGET and SSA_STACK.
       The slot emitter assigns outgoing offsets with stack_slot. */
    if ((!scalar(ir, type) && !pair_value(type) && !aggregate(ir, type)) ||
        list->count / 3 + count > 512 || (pair_value(type) && second < 0)) { SSA_GIVE_UP(s); return; }
    for (unsigned i = 0; i < count; ++i) {
      int32_t part = aggregate(ir, type)
        ? (float_type(parts[i].leaf)
           ? ssa_load(s, value, -1, 1, parts[i].offset, SSA_MEM(parts[i].size * 8, 0, 1))
           : ssa_load_bytes(s, value, parts[i].offset, parts[i].size))
        : i ? second : value;
      ssa_argument(s, list, ssa_normalize(s, part, parts[i].leaf),
                   SSA_ILP32_PART + parts[i].cls, parts[i].leaf);
    }
    return;
  }
  if (s->ctx->a64) {
    /* AAPCS64 stack parts take their own slots: eight bytes on Linux, natural
       size on Apple. bytes = -width marks a stack store of that width. */
    for (unsigned i = 0; i < count; ++i) {
      bool floating = float_type(storage_type(ir, parts[i].leaf)) || parts[i].cls >= 8;
      int32_t part;
      if (aggregate(ir, type))
        part = floating ? ssa_load(s, value, -1, 1, parts[i].offset, SSA_MEM(parts[i].size == 4 ? 32 : 64, 0, 1))
                        : ssa_load_bytes(s, value, parts[i].offset, parts[i].size);
      else {
        part = i ? second : value;
        /* Windows on Arm variadic calls pass floats in integer registers. */
        if (float_type(type) && parts[i].cls >= 0 && parts[i].cls < 8) part = ssa_emit(s, SO_BITS, SC_INT, part, -1, -1, 0, 0);
      }
      if (parts[i].cls >= 0) { ssa_argument(s, list, part, parts[i].cls, 0); continue; }
      uint32_t at = stack_slot(s->ctx, &parts[i], stack);
      ssa_argument(s, list, part, SSA_STACK + (int32_t)at, -(int32_t)stack_width(s->ctx, &parts[i]));
    }
    return;
  }
  if (aggregate(ir, type)) {
    uint32_t size, alignment;
    if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    if (count && parts[0].cls < 0 && !raw_aggregate(ir, type)) {
      /* Memory class: a snapshot now, copied to the outgoing area at the call.
         Arrays and payload enums instead pass each leaf, in a register or
         its own eight-byte slot, as the tree emitter does. A stable local
         needs no snapshot. */
      /* System V: up to 64 bytes, as eight-byte words in consecutive slots,
         the same bytes the copy would put there. Reading them now is the
         snapshot, and forwarding can build each word in registers from a
         literal's stores instead of reloading them wider (ssa_compose_load). */
      if (size <= 64 && alignment <= 8 && !s->ctx->win64 && !s->ctx->rv64 && !s->ctx->darwin) {
        for (uint32_t offset = 0; offset < size; offset += 8) {
          int32_t word = ssa_load_bytes(s, value, offset, size - offset < 8 ? size - offset : 8);
          ssa_argument(s, list, word, SSA_STACK + (int32_t)*stack, 0);
          *stack += 8;
        }
        return;
      }
      int32_t copy = value;
      if (!s->stable_argument) {
        copy = ssa_temporary(s, type);
        ssa_copy_aggregate(s, copy, value, size, alignment);
      }
      ssa_argument(s, list, copy, SSA_STACK + (int32_t)*stack, (int32_t)size);
      *stack += (size + 7) / 8 * 8;
      return;
    }
    for (unsigned i = 0; i < count; ++i) {
      int32_t part;
      if (parts[i].cls >= 8)
        part = ssa_load(s, value, -1, 1, parts[i].offset, SSA_MEM(parts[i].size == 4 ? 32 : 64, 0, 1));
      else part = ssa_rv_word(s, ssa_load_bytes(s, value, parts[i].offset, parts[i].size), parts[i].leaf);
      if (parts[i].cls >= 0) ssa_argument(s, list, part, parts[i].cls, 0);
      else {
        /* LP64 permits a two-word aggregate to straddle a7 and the stack.
           Its spilled word consumes a slot before subsequent arguments. */
        ssa_argument(s, list, part, SSA_STACK + (int32_t)*stack, 0);
        *stack += 8;
      }
    }
    return;
  }
  for (unsigned i = 0; i < count; ++i) {
    int32_t part = i ? second : value;
    /* RISC-V passes floats in integer registers once the float ones run out. */
    if (float_type(type) && parts[i].cls >= 0 && parts[i].cls < 8) part = ssa_emit(s, SO_BITS, SC_INT, part, -1, -1, 0, 0);
    part = ssa_rv_word(s, part, parts[i].leaf);
    if (parts[i].cls >= 0) ssa_argument(s, list, part, parts[i].cls, 0);
    else { ssa_argument(s, list, part, SSA_STACK + (int32_t)*stack, 0); *stack += 8; }
  }
}
/* Target register result plan, after abi_memory has ruled out sret.
   Preserve exact offsets, tail sizes and leaves; aux names the integer or
   floating result bank (0/1 core, X_XMM0 + n floating). */
typedef struct { uint32_t offset, size; int aux; bool floating; DynType leaf; } SsaPart;
static bool ssa_struct_parts(Ssa *s, DynType type, SsaPart *parts, unsigned *count) {
  const DynIrProgram *ir = s->ir;
  uint32_t size, alignment;
  if (!layout(ir, type, &size, &alignment, 0) || abi_memory(s->ctx, ir, type)) return false;
  if (s->ctx->win64) {
    /* Microsoft x64 returns 1, 2, 4 and 8-byte structs in RAX. */
    *count = 1;
    parts[0] = (SsaPart){0, size, 0, false, DYN_TYPE_U64};
    return true;
  }
  if (s->ctx->rv64 || s->ctx->rv32) {
    /* RISC-V flattens up to two leaves into integer and float registers. */
    AbiPart abi[4]; unsigned gp = 0, fp = 0; bool indirect;
    if (!abi_assign(s->ctx, ir, type, &gp, &fp, abi, count, 4, &indirect) || indirect || *count > 2) return false;
    unsigned integers = 0, floats = 0;
    for (unsigned i = 0; i < *count; ++i) {
      bool fl = abi[i].cls >= 8;
      parts[i] = (SsaPart){abi[i].offset, abi[i].size, fl ? X_XMM0 + (int)floats++ : (int)integers++, fl, abi[i].leaf};
    }
    return true;
  }
  if (s->ctx->a64 || s->ctx->t32) {
    DynType element; unsigned members;
    if (!s->ctx->soft_float && !(s->ctx->t32 && backend_rv_variadic) && a64_struct_hfa(ir, type, &element, &members)) {
      unsigned bytes = memory_bits(element) / 8;
      for (unsigned i = 0; i < members; ++i) parts[i] = (SsaPart){i * bytes, bytes, X_XMM0 + (int)i, true, element};
      *count = members;
      return true;
    }
    unsigned word = s->ctx->t32 ? 4 : 8;
    *count = (size + word - 1) / word;
    for (unsigned i = 0; i < *count; ++i) parts[i] = (SsaPart){i * word, size - i * word > word ? word : size - i * word, (int)i, false, word == 4 ? DYN_TYPE_U32 : DYN_TYPE_U64};
    return true;
  }
  if (raw_aggregate(ir, type)) {
    if (s->ctx->rv32 || s->ctx->t32) return false;
    /* System V x86-64: integer leaves in RAX, RDX, RCX and float leaves in
       XMM0, XMM1, then st(0) and st(1). A return carries four parts. */
    ArrayPart leaves[512]; unsigned n = 0, integers = 0, floats = 0;
    if (!array_parts(ir, type, 0, leaves, &n, 0) || n > 4) return false;
    for (unsigned i = 0; i < n; ++i) {
      bool fl = float_type(leaves[i].type);
      if (fl ? floats == 4 : integers == 3) return false;
      int aux = !fl ? (int)integers++ : floats < 2 ? X_XMM0 + (int)floats++ : X_X87 + (int)(floats++ - 2);
      parts[i] = (SsaPart){leaves[i].offset, (memory_bits(leaves[i].type) + 7) / 8, aux, fl, leaves[i].type};
    }
    *count = n;
    return true;
  }
  unsigned cls[2], integers = 0, floats = 0;
  if (!abi_value(ir, type, count, cls)) return false;
  for (unsigned i = 0; i < *count; ++i) {
    bool fl = cls[i] == 2;
    parts[i] = (SsaPart){i * 8, size - i * 8 > 8 ? 8 : size - i * 8, fl ? X_XMM0 + (int)floats++ : (int)integers++, fl, DYN_TYPE_U64};
  }
  return true;
}
/* Shared call identity and scoped ABI classification. No mode survives into
   recursive expression construction (including callbacks and packed values). */
typedef struct {
  uint32_t start, fixed, groups;
  bool indirect, packed, variadic, sret;
  DynType packed_type;
} SsaCallPlan;
static DynType ssa_call_type(Ssa *s, const DynIrExpr *e, const SsaCallPlan *p, unsigned i) {
  if (i < p->fixed) return p->indirect ? s->ir->fn_type_params[p->start+i] : s->ir->params[p->start+i].type;
  return p->packed ? p->packed_type : s->ir->expressions[s->ir->items[e->item_start+i].expression].type;
}
static bool ssa_call_memory(Ssa *s, DynType type, bool base) {
  bool saved = backend_rv_variadic;
  backend_rv_variadic = base;
  bool memory = abi_memory(s->ctx, s->ir, type);
  backend_rv_variadic = saved;
  return memory;
}
static bool ssa_call_parts(Ssa *s, DynType type, bool mode, unsigned *gp, unsigned *fp,
                           AbiPart *parts, unsigned *count, unsigned capacity, bool *indirect) {
  bool saved = backend_rv_variadic;
  backend_rv_variadic = mode;
  bool ok = abi_assign(s->ctx, s->ir, type, gp, fp, parts, count, capacity, indirect);
  backend_rv_variadic = saved;
  return ok;
}
static bool ssa_call_result_parts(Ssa *s, DynType type, bool base, SsaPart *parts, unsigned *count) {
  bool saved = backend_rv_variadic;
  backend_rv_variadic = base;
  bool ok = ssa_struct_parts(s, type, parts, count);
  backend_rv_variadic = saved;
  return ok;
}
static bool ssa_call_plan(Ssa *s, const DynIrExpr *e, SsaCallPlan *p) {
  const DynIrProgram *ir = s->ir;
  *p = (SsaCallPlan){0};
  p->indirect = e->kind == DYN_EXPR_INDIRECT_CALL;
  if ((!p->indirect && e->kind != DYN_EXPR_CALL) || e->item_count > 512 ||
      (uint64_t)e->item_start+e->item_count > ir->item_count || !abi_supported(ir,e->type)) return false;
  DynType result;
  if (p->indirect) {
    if (e->integer >= ir->fn_type_count || e->left >= ir->expression_count) return false;
    const DynIrFnType *f = &ir->fn_types[e->integer];
    p->start=f->param_start; p->fixed=f->param_count; p->variadic=f->variadic; result=f->return_type;
    if ((uint64_t)p->start+p->fixed > ir->fn_type_param_count) return false;
  } else {
    if (e->integer >= ir->function_count) return false;
    const DynIrFunction *f = &ir->functions[e->integer];
    if (f->generic || f->is_main || !s->ctx->function_symbols[e->integer]) return false;
    p->start=f->param_start; p->fixed=f->param_count; result=f->return_type;
    p->packed=f->variadic && !f->foreign; p->variadic=f->variadic && f->foreign;
    p->packed_type=f->variadic_type;
    if ((uint64_t)p->start+p->fixed > ir->param_count || (p->packed && !ssa_packed_type(ir,f))) return false;
  }
  if (result != e->type || p->fixed > e->item_count ||
      (!p->packed && !p->variadic && p->fixed != e->item_count)) return false;
  p->groups=p->packed ? p->fixed+1 : e->item_count;
  if (p->groups > 512) return false;
  for (unsigned i=0;i<e->item_count;++i)
    if (ir->items[e->item_start+i].expression >= ir->expression_count) return false;
  p->sret=ssa_call_memory(s,result,s->ctx->t32 && p->variadic);
  if (dyn_type_is_struct(result) && !p->sret) {
    SsaPart results[4]; unsigned count;
    if (!ssa_call_result_parts(s,result,s->ctx->t32 && p->variadic,results,&count)) return false;
  }
  /* Source, group and flattened limits are independent; the indirect target
     is an additional operand, so a full plan may have 513 call operands. */
  unsigned gp=p->sret ? 1 : 0, fp=0, total=gp;
  AbiPart parts[512];
  for (unsigned i=0;i<p->groups;++i) {
    DynType t=ssa_call_type(s,e,p,i);
    if (!abi_supported(ir,t)) return false;
    if (p->variadic && i>=p->fixed && t!=DYN_TYPE_I32 && t!=DYN_TYPE_U32 &&
        t!=DYN_TYPE_I64 && t!=DYN_TYPE_U64 && t!=DYN_TYPE_ISIZE && t!=DYN_TYPE_USIZE &&
        t!=DYN_TYPE_F64 && !dyn_type_is_pointer(t)) return false;
    unsigned n; bool indirect;
    if (!ssa_call_parts(s,t,p->variadic && (s->ctx->t32 || i>=p->fixed),&gp,&fp,parts,&n,512-total,&indirect) || n>512-total) return false;
    total+=n;
  }
  return true;
}
/* Interprocedural return-length summary: if every return path of a slice-
   returning callee produces a slice of length equal to an unmodified usize
   parameter `p` (via #slice(ptr, param_p) or an empty zero local under
   `param_p == 0`), return `p` so direct callers can reuse the length argument
   directly instead of losing its identity across the call boundary. */
typedef struct {
  const DynIrProgram *ir;
  const DynIrFunction *f;
  uint32_t param_mask;    /* candidate param bitmask (usize params) */
  uint32_t ok_mask;       /* intersection of params matching all returns */
  uint32_t mutated_mask;  /* params assigned or address-taken */
  uint32_t zero_locals[16];
  uint32_t zero_count;
  uint32_t budget;
  bool seen_return;
  bool failed;
} SsaSliceLenScan;
static int32_t ssa_scan_param_index(const SsaSliceLenScan *sc, uint64_t local_id) {
  for (uint32_t i = 0; i < sc->f->param_count && i < 16; ++i)
    if (sc->ir->params[sc->f->param_start + i].local_id == local_id) return (int32_t)i;
  return -1;
}
static void ssa_scan_invalidate_local(SsaSliceLenScan *sc, uint64_t local_id) {
  int32_t pi = ssa_scan_param_index(sc, local_id);
  if (pi >= 0) sc->mutated_mask |= 1u << (unsigned)pi;
  for (uint32_t i = 0; i < sc->zero_count; ++i)
    if (sc->zero_locals[i] == local_id) { sc->zero_locals[i] = UINT32_MAX; }
}
static void ssa_scan_expr_mut(SsaSliceLenScan *sc, DynExprId id, unsigned depth) {
  if (sc->failed || depth > 16 || id >= sc->ir->expression_count || !sc->budget) { if (!sc->budget) sc->failed = true; return; }
  --sc->budget;
  const DynIrExpr *e = &sc->ir->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left < sc->ir->expression_count &&
      sc->ir->expressions[e->left].kind == DYN_EXPR_NAME)
    ssa_scan_invalidate_local(sc, sc->ir->expressions[e->left].integer);
  if (e->left < sc->ir->expression_count) ssa_scan_expr_mut(sc, e->left, depth + 1);
  if (e->right < sc->ir->expression_count) ssa_scan_expr_mut(sc, e->right, depth + 1);
  if (e->kind == DYN_EXPR_SLICE && e->integer < sc->ir->expression_count)
    ssa_scan_expr_mut(sc, (DynExprId)e->integer, depth + 1);
  if (e->item_count && (uint64_t)e->item_start + e->item_count <= sc->ir->item_count)
    for (uint32_t i = 0; i < e->item_count; ++i)
      ssa_scan_expr_mut(sc, sc->ir->items[e->item_start + i].expression, depth + 1);
}
static uint32_t ssa_scan_zero_cond(const SsaSliceLenScan *sc, DynExprId id) {
  if (id >= sc->ir->expression_count) return 0;
  const DynIrExpr *e = &sc->ir->expressions[id];
  if (e->kind != DYN_EXPR_BINARY || e->op != DYN_OP_EQ ||
      e->left >= sc->ir->expression_count || e->right >= sc->ir->expression_count) return 0;
  const DynIrExpr *l = &sc->ir->expressions[e->left], *r = &sc->ir->expressions[e->right];
  int32_t pi = -1;
  if (l->kind == DYN_EXPR_NAME && r->kind == DYN_EXPR_INT && r->integer == 0) pi = ssa_scan_param_index(sc, l->integer);
  else if (r->kind == DYN_EXPR_NAME && l->kind == DYN_EXPR_INT && l->integer == 0) pi = ssa_scan_param_index(sc, r->integer);
  return pi >= 0 ? (1u << (unsigned)pi) : 0;
}
static void ssa_scan_stmts(SsaSliceLenScan *sc, uint32_t start, uint32_t count, uint32_t zero_mask, unsigned depth) {
  if (sc->failed || depth > 16 || (uint64_t)start + count > sc->ir->child_count) { sc->failed = true; return; }
  for (uint32_t i = 0; i < count && !sc->failed; ++i) {
    if (!sc->budget) { sc->failed = true; return; }
    --sc->budget;
    uint32_t sid = sc->ir->children[start + i];
    if (sid >= sc->ir->statement_count) { sc->failed = true; return; }
    const DynIrStmt *st = &sc->ir->statements[sid];
    if (st->expression < sc->ir->expression_count) ssa_scan_expr_mut(sc, st->expression, 0);
    if (st->target < sc->ir->expression_count) ssa_scan_expr_mut(sc, st->target, 0);
    if (st->kind == DYN_STMT_LOCAL) {
      if (st->expression == DYN_NO_EXPR && sc->zero_count < 16 &&
          st->local_id >= sc->f->local_start && st->local_id - sc->f->local_start < sc->f->local_count &&
          dyn_type_is_slice(sc->ir->locals[st->local_id].type))
        sc->zero_locals[sc->zero_count++] = st->local_id;
    } else if (st->kind == DYN_STMT_ASSIGN) {
      if (st->target == DYN_NO_EXPR) ssa_scan_invalidate_local(sc, st->local_id);
      else if (st->target < sc->ir->expression_count && sc->ir->expressions[st->target].kind == DYN_EXPR_NAME)
        ssa_scan_invalidate_local(sc, sc->ir->expressions[st->target].integer);
    } else if (st->kind == DYN_STMT_RETURN) {
      sc->seen_return = true;
      DynExprId eid = st->expression;
      while (eid < sc->ir->expression_count && sc->ir->expressions[eid].kind == DYN_EXPR_CONVERT &&
             dyn_type_is_slice(sc->ir->expressions[eid].type))
        eid = sc->ir->expressions[eid].left;
      if (eid >= sc->ir->expression_count) { sc->ok_mask = 0; sc->failed = true; return; }
      const DynIrExpr *re = &sc->ir->expressions[eid];
      uint32_t ret_mask = 0;
      if (re->kind == DYN_EXPR_SLICE && re->right == DYN_NO_EXPR &&
          (DynExprId)re->integer < sc->ir->expression_count) {
        const DynIrExpr *le = &sc->ir->expressions[(DynExprId)re->integer];
        if (le->kind == DYN_EXPR_NAME) {
          int32_t pi = ssa_scan_param_index(sc, le->integer);
          if (pi >= 0) ret_mask = 1u << (unsigned)pi;
        }
      } else if (re->kind == DYN_EXPR_NAME) {
        for (uint32_t z = 0; z < sc->zero_count; ++z)
          if (sc->zero_locals[z] == re->integer) { ret_mask = zero_mask; break; }
      }
      sc->ok_mask &= ret_mask;
      if (!sc->ok_mask) { sc->failed = true; return; }
    } else if (st->kind == DYN_STMT_IF) {
      uint32_t then_zero = zero_mask | ssa_scan_zero_cond(sc, st->expression);
      ssa_scan_stmts(sc, st->body_start, st->body_count, then_zero, depth + 1);
      ssa_scan_stmts(sc, st->else_start, st->else_count, zero_mask, depth + 1);
    } else {
      if (st->kind == DYN_STMT_FOR) {
        ssa_scan_invalidate_local(sc, st->local_id);
        if (st->for_index) ssa_scan_invalidate_local(sc, st->local_id + 1);
      }
      ssa_scan_stmts(sc, st->body_start, st->body_count, zero_mask, depth + 1);
      ssa_scan_stmts(sc, st->else_start, st->else_count, zero_mask, depth + 1);
      if ((uint64_t)st->case_arm_start + st->case_arm_count <= sc->ir->case_arm_count)
        for (uint32_t j = 0; j < st->case_arm_count; ++j)
          ssa_scan_stmts(sc, sc->ir->case_arms[st->case_arm_start + j].body_start,
                         sc->ir->case_arms[st->case_arm_start + j].body_count, zero_mask, depth + 1);
    }
  }
}
static int32_t ssa_callee_slice_len_param(const DynIrProgram *ir, const DynIrFunction *f) {
  if (!f || f->foreign || f->generic || f->variadic || !dyn_type_is_slice(f->return_type) ||
      !f->param_count || f->param_count > 16 || !f->body_count ||
      (uint64_t)f->param_start + f->param_count > ir->param_count) return -1;
  uint32_t mask = 0;
  for (uint32_t i = 0; i < f->param_count; ++i)
    if (storage_type(ir, ir->params[f->param_start + i].type) == DYN_TYPE_USIZE) mask |= 1u << i;
  if (!mask) return -1;
  SsaSliceLenScan sc = {.ir = ir, .f = f, .param_mask = mask, .ok_mask = mask, .budget = 256};
  ssa_scan_stmts(&sc, f->body_start, f->body_count, 0, 0);
  uint32_t final = sc.failed || !sc.seen_return ? 0 : (sc.ok_mask & ~sc.mutated_mask);
  for (uint32_t i = 0; i < f->param_count; ++i)
    if (final & (1u << i)) return (int32_t)i;
  return -1;
}
static int32_t ssa_call(Ssa *s, const DynIrExpr *e, int32_t *second, unsigned depth, int32_t destination) {
  const DynIrProgram *ir = s->ir;
  BackendContext *ctx = s->ctx;
  bool indirect = e->kind == DYN_EXPR_INDIRECT_CALL;
  if (e->item_count > 512 || (uint64_t)e->item_start + e->item_count > ir->item_count) { SSA_GIVE_UP(s); return 0; }
  DynType result = e->type;
  if (!abi_supported(ir, result)) { SSA_GIVE_UP(s); return 0; }
  SsaCallPlan plan = {0};
  bool ilp32 = ctx->rv32 || ctx->t32;
  if (ilp32 && !ssa_call_plan(s,e,&plan)) { SSA_GIVE_UP(s); return 0; }
  bool sret = ilp32 ? plan.sret : abi_memory(ctx, ir, result);
  const DynIrFunction *callee = NULL;
  unsigned fixed;
  bool packed = false;
  DynType pack_type = DYN_TYPE_VOID;
  int32_t target = -1;
  if (indirect) {
    if (e->integer >= ir->fn_type_count) { SSA_GIVE_UP(s); return 0; }
    const DynIrFnType *signature = &ir->fn_types[e->integer];
    if (!ilp32 && (signature->variadic ? signature->param_count > e->item_count : signature->param_count != e->item_count)) {
      SSA_GIVE_UP(s); return 0;
    }
    fixed = signature->param_count;
  } else {
    if (e->integer >= ir->function_count) { SSA_GIVE_UP(s); return 0; }
    callee = &ir->functions[e->integer];
    if (callee->generic || callee->is_main || !ctx->function_symbols[e->integer] ||
        (!callee->variadic && callee->param_count != e->item_count) || callee->param_count > e->item_count) { SSA_GIVE_UP(s); return 0; }
    fixed = callee->param_count;
    packed = callee->variadic && !callee->foreign;
    if (packed) {
      if (!ssa_packed_type(ir, callee)) { SSA_GIVE_UP(s); return 0; }
      pack_type = ir->slices[callee->variadic_type - DYN_TYPE_SLICE_BASE].element;
    }
  }
  if (callee && isa_math_supported(ctx, callee->math_intrinsic, result)) {
    DynMathIntrinsic kind = callee->math_intrinsic;
    unsigned count = kind == DYN_MATH_INTRINSIC_FMA ? 3 : kind == DYN_MATH_INTRINSIC_COPYSIGN ? 2 : 1;
    if (callee->variadic || callee->return_type != result || callee->param_count != count || e->item_count != count ||
        (uint64_t)callee->param_start + count > ir->param_count) { SSA_GIVE_UP(s); return 0; }
    for (unsigned i = 0; i < count; ++i) {
      uint32_t argument = ir->items[e->item_start + i].expression;
      if (argument >= ir->expression_count || ir->expressions[argument].type != result ||
          ir->params[callee->param_start + i].type != result) { SSA_GIVE_UP(s); return 0; }
    }
    int32_t operands[3] = {-1, -1, -1};
    for (unsigned i = 0; i < count; ++i)
      operands[i] = ssa_expr(s, ir->items[e->item_start + i].expression, NULL, depth + 1);
    if (kind == DYN_MATH_INTRINSIC_COPYSIGN) {
      int32_t magnitude = ssa_emit(s, SO_BITS, SC_INT, operands[0], -1, -1, 0, 0);
      int32_t sign = ssa_emit(s, SO_BITS, SC_INT, operands[1], -1, -1, 0, 0);
      uint64_t mask = UINT64_C(1) << (result == DYN_TYPE_F32 ? 31 : 63);
      magnitude = ssa_emit(s, SO_AND, SC_INT, magnitude, ssa_const(s, ~mask, SC_INT), -1, 0, 0);
      sign = ssa_emit(s, SO_AND, SC_INT, sign, ssa_const(s, mask, SC_INT), -1, 0, 0);
      int32_t bits = ssa_emit(s, SO_OR, SC_INT, magnitude, sign, -1, 0, 0);
      return ssa_emit(s, SO_BITS, ssa_class(result), bits, -1, -1, 0, 0);
    }
    return ssa_emit(s, SO_MATH, ssa_class(result), operands[0], operands[1], operands[2], kind, 0);
  }
  if (callee && callee->asm_kept) {
    uint32_t lines = ssa_asm_callee(s, callee, e);
    if (lines != UINT32_MAX) return ssa_asm_call(s, e, callee, lines, depth);
  }
  /* Inline dyn_region_pin / dyn_region_unpin directly in SSA on 64-bit targets:
     active_count is u32 at offset 14*8 = 112 in RegionHeader (verified by
     #assert in runtime/support/region.dyn). Keeps caller-saved regs & TBAA
     intact and preserves the exact cold underflow panic path. */
  if (callee && !ctx->debug_mode && !ilp32 && callee->foreign && callee->param_count == 1 &&
      e->item_count == 1 && result == DYN_TYPE_VOID &&
      (!strcmp(callee->name, "dyn_region_pin") || !strcmp(callee->name, "dyn_region_unpin"))) {
    bool is_pin = callee->name[11] == 'p';
    int32_t hdr = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
    if (s->failed || s->unsupported) return 0;
    uint32_t nonzero = ssa_block(s), done = ssa_block(s);
    if (s->failed) return 0;
    int32_t is_nz = ssa_emit(s, SO_CMP, SC_INT, hdr, ssa_const(s, 0, SC_INT), -1, 0, 0);
    if (!s->failed) s->values[is_nz].cond = CC_NE;
    ssa_branch(s, is_nz, nonzero, done);
    ssa_seal(s, nonzero);
    s->current = nonzero;
    const int64_t active_off = 14 * 8;
    int32_t cur = ssa_load(s, hdr, -1, 1, active_off, SSA_MEM(32, 0, 0));
    if (!s->failed) s->values[cur].tbaa = TBAA_REGION_PIN;
    if (is_pin) {
      int32_t inc = ssa_emit(s, SO_ADD, SC_INT, cur, ssa_const(s, 1, SC_INT), -1, 0, 0);
      int32_t st = ssa_store(s, hdr, -1, 1, active_off, SSA_MEM(32, 0, 0), inc);
      if (!s->failed) s->values[st].tbaa = TBAA_REGION_PIN;
      ssa_jump(s, done);
    } else {
      uint32_t ok_b = ssa_block(s), underflow_b = ssa_block(s);
      if (s->failed) return 0;
      s->blocks[underflow_b].cold = true;
      int32_t nz = ssa_emit(s, SO_CMP, SC_INT, cur, ssa_const(s, 0, SC_INT), -1, 0, 0);
      if (!s->failed) s->values[nz].cond = CC_NE;
      ssa_branch(s, nz, ok_b, underflow_b);
      ssa_seal(s, underflow_b);
      s->current = underflow_b;
      int32_t cargs[3] = {hdr, 0, 0};
      int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, ctx->function_symbols[e->integer], 0);
      if (!s->failed) {
        s->values[call].list = ssa_list(s, cargs, 3);
        s->values[call].count = 1;
      }
      s->calls = true;
      ssa_jump(s, done);
      ssa_seal(s, ok_b);
      s->current = ok_b;
      int32_t dec = ssa_emit(s, SO_SUB, SC_INT, cur, ssa_const(s, 1, SC_INT), -1, 0, 0);
      int32_t st = ssa_store(s, hdr, -1, 1, active_off, SSA_MEM(32, 0, 0), dec);
      if (!s->failed) s->values[st].tbaa = TBAA_REGION_PIN;
      ssa_jump(s, done);
    }
    ssa_seal(s, done);
    s->current = done;
    return 0;
  }
  /* #volatile_load(T, address) / #volatile_store(address, value): the
     prelude body's nil and alignment checks, then one access in place. The
     32-bit targets call the body. */
  DynMathIntrinsic volatile_kind = callee ? callee->math_intrinsic : DYN_MATH_INTRINSIC_NONE;
  if (callee && !ilp32 && (volatile_kind == DYN_MATH_INTRINSIC_VOLATILE_LOAD ||
                           volatile_kind == DYN_MATH_INTRINSIC_VOLATILE_STORE)) {
    bool store = volatile_kind == DYN_MATH_INTRINSIC_VOLATILE_STORE;
    uint32_t count = store ? 2 : 1, size, alignment;
    if (callee->param_count != count || e->item_count != count ||
        (uint64_t)callee->param_start + count > ir->param_count) { SSA_GIVE_UP(s); return 0; }
    DynType type = store ? ir->params[callee->param_start + 1].type : callee->return_type;
    if (!layout(ir, type, &size, &alignment, 0) || (size != 1 && size != 2 && size != 4 && size != 8)) {
      SSA_GIVE_UP(s); return 0;
    }
    int32_t address = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
    int32_t value = store ? ssa_expr(s, ir->items[e->item_start + 1].expression, NULL, depth + 1) : -1;
    ssa_check(s, address, ssa_const(s, 0, SC_INT), CC_NE, GUARD_NONNULL);
    if (size > 1) {
      int32_t low = ssa_emit(s, SO_AND, SC_INT, address, ssa_const(s, size - 1, SC_INT), -1, 0, 0);
      ssa_check(s, low, ssa_const(s, 0, SC_INT), CC_E, GUARD_ALIGNED);
    }
    int64_t memory = SSA_MEM(size * 8, signed_scalar(type) ? 1 : 0, 0);
    if (store) {
      ssa_emit(s, SO_VSTORE, SC_NONE, address, -1, value, 0, memory);
      return 0;
    }
    return ssa_emit(s, SO_VLOAD, SC_INT, address, -1, -1, 0, memory);
  }
  uint32_t pack_element = 0, pack_alignment = 0, pack_bytes = 0;
  if (packed) {
    if (!layout(ir, pack_type, &pack_element, &pack_alignment, 0)) { SSA_GIVE_UP(s); return 0; }
    uint64_t bytes = (uint64_t)pack_element * (e->item_count - fixed);
    if (bytes > MAX_AGGREGATE) { SSA_GIVE_UP(s); return 0; }
    pack_bytes = (uint32_t)bytes;
  }
  if (indirect) {
    target = ssa_expr(s, e->left, NULL, depth + 1);
    ssa_check(s, target, ssa_const(s, 0, SC_INT), CC_NE, GUARD_FUNCTION);
  }
  SsaArguments list = {0};
  int32_t groups[1536]; uint32_t group_count = 0;
  unsigned gp = sret && !ctx->a64 ? 1 : 0, fp = 0;
  uint32_t stack = ctx->win64 ? 32 : 0; /* Microsoft x64: the 32-byte home area precedes stack arguments */
  int32_t result_address = -1;
  if (sret) {
    result_address = destination >= 0 ? destination : ssa_temporary(s, result);
    ssa_argument(s, &list, result_address, (ctx->rv32 || ctx->t32) ? SSA_ILP32_PART : ctx->a64 ? SSA_RESULT_POINTER : 0, (ctx->rv32 || ctx->t32) ? DYN_TYPE_RAWPTR : 0);
  }
  AbiPart parts[512];
  /* A C variadic callee on a 64-bit target: the extra arguments follow the
     fixed ones with the platform's variadic rules, as the tree emitter
     passes them. Only scalars and pointers, as for ILP32. */
  bool c_variadic = !ilp32 && ((callee && callee->variadic && callee->foreign) ||
                               (indirect && ir->fn_types[e->integer].variadic));
  uint32_t argument_groups = ilp32 ? plan.groups : c_variadic ? e->item_count : fixed + (packed ? 1u : 0u);
  int32_t ret_len_param = (!indirect && callee && !s->ctx->debug_mode && !sret && descriptor(result) &&
                           dyn_type_is_slice(result) && !ilp32)
                              ? ssa_callee_slice_len_param(ir, callee) : -1;
  int32_t ret_len_arg = -1;
  for (uint32_t i = 0; i < argument_groups && !s->unsupported && !s->failed; ++i) {
    if ((ctx->rv32 || ctx->t32) && group_count >= 512) { SSA_GIVE_UP(s); break; }
    DynType type = ilp32 ? ssa_call_type(s,e,&plan,i) : i < fixed ? (indirect ? ir->fn_type_params[ir->fn_types[e->integer].param_start + i]
                                         : ir->params[callee->param_start + i].type)
                             : c_variadic ? ir->expressions[ir->items[e->item_start + i].expression].type
                             : callee->variadic_type;
    if (c_variadic && i >= fixed && type != DYN_TYPE_I32 && type != DYN_TYPE_U32 && type != DYN_TYPE_I64 &&
        type != DYN_TYPE_U64 && type != DYN_TYPE_ISIZE && type != DYN_TYPE_USIZE && type != DYN_TYPE_F64 &&
        type != DYN_TYPE_RAWPTR && type != DYN_TYPE_CSTR && !dyn_type_is_pointer(type)) { SSA_GIVE_UP(s); break; }
    unsigned count; bool by_pointer;
    /* RISC-V passes variadic floats in integer registers; Windows on Arm
       passes every float argument of a variadic call that way. */
    backend_winarm_variadic = c_variadic && ctx->winarm64;
    bool parts_ok = ssa_call_parts(s, type, (ilp32 && plan.variadic && (ctx->t32 || i>=fixed)) || (c_variadic && ctx->rv64 && i >= fixed),
                                   &gp, &fp, parts, &count, 512, &by_pointer);
    backend_winarm_variadic = false;
    if (!parts_ok) { SSA_GIVE_UP(s); break; }
    /* Apple AArch64 passes every variadic argument on the stack. */
    if (c_variadic && ctx->darwin && ctx->a64 && i >= fixed)
      for (unsigned k = 0; k < count; ++k) { parts[k].cls = -1; parts[k].leaf = DYN_TYPE_U64; }
    /* AArch64 stack arguments differ by platform; they stay with the tree emitter. */
    int32_t value, length = -1;
    if (i < fixed || !packed) {
      DynExprId argument = ir->items[e->item_start + i].expression;
      value = ssa_expr(s, argument, &length, depth + 1);
      if ((int32_t)i == ret_len_param) ret_len_arg = value;
    } else {
      /* The packed variadic slice: elements in a frame array; with `any`,
         each value boxed beside it. */
      unsigned extra = e->item_count - fixed;
      uint32_t element = pack_element;
      int32_t array = extra ? ssa_aligned_frame(s, pack_bytes, pack_alignment) : ssa_const(s, 0, SC_INT);
      for (unsigned k = 0; k < extra && !s->unsupported; ++k) {
        DynExprId argument = ir->items[e->item_start + fixed + k].expression;
        DynType argument_type = ir->expressions[argument].type;
        if (pack_type == DYN_TYPE_ANY) {
          uint32_t size, alignment;
          if (!layout(ir, argument_type, &size, &alignment, 0)) { SSA_GIVE_UP(s); break; }
          int32_t box = ssa_aligned_frame(s, size, alignment);
          ssa_initialize(s, box, argument_type, argument, depth + 1);
          int32_t slot = ssa_add_offset(s, array, (int64_t)k * element);
          ssa_descriptor_store(s, slot, DYN_TYPE_ANY, 0, ssa_const(s, argument_type, SC_INT));
          ssa_descriptor_store(s, slot, DYN_TYPE_ANY, 1, box);
        } else ssa_initialize(s, ssa_add_offset(s, array, (int64_t)k * element), pack_type, argument, depth + 1);
      }
      value = array; length = ssa_const(s, extra, SC_INT);
    }
    if (ctx->rv32 || ctx->t32) {
      groups[3 * group_count] = type;
      groups[3 * group_count + 1] = list.count / 3;
      groups[3 * group_count++ + 2] = count;
    }
    if (by_pointer) {
      /* Indirect composites point at a caller-owned snapshot taken now. */
      uint32_t size, alignment;
      if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); break; }
      int32_t copy = ssa_temporary(s, type);
      ssa_copy_aggregate(s, copy, value, size, alignment);
      if (ctx->rv32 || ctx->t32) {
        if (list.count / 3 >= 512) { SSA_GIVE_UP(s); break; }
        ssa_argument(s, &list, copy, SSA_ILP32_PART + parts[0].cls, DYN_TYPE_RAWPTR);
      } else if (parts[0].cls >= 0) ssa_argument(s, &list, copy, parts[0].cls, 0);
      else ssa_argument(s, &list, copy, SSA_STACK + (int32_t)stack_slot(ctx, &parts[0], &stack), -8);
      continue;
    }
    if (i < fixed || !packed) {
      const DynIrExpr *named = &ir->expressions[ir->items[e->item_start + i].expression];
      uint32_t local;
      /* A call's result lands in a fresh temporary that nothing else
         names, so later arguments cannot change it either. */
      s->stable_argument = (named->kind == DYN_EXPR_NAME && named->integer >= s->f->local_start &&
                            named->integer - s->f->local_start < s->f->local_count &&
                            ssa_local_index(s, named->integer, &local) && !s->address_exposed[local]) ||
                           named->kind == DYN_EXPR_CALL || named->kind == DYN_EXPR_INDIRECT_CALL;
    }
    ssa_pass(s, &list, type, value, length, parts, count, &stack);
    s->stable_argument = false;
    /* Microsoft x64 variadic callees read a float from its integer
       register too. */
    if (c_variadic && ctx->win64 && float_type(type) && count == 1 && parts[0].cls >= 8)
      ssa_argument(s, &list, ssa_emit(s, SO_BITS, SC_INT, value, -1, -1, 0, 0), parts[0].cls - 8, 0);
  }
  if (s->unsupported || s->failed) return 0;
  if (indirect) ssa_argument(s, &list, target, SSA_TARGET, 0);
  /* System V x86-64: AL bounds the vector registers a variadic callee reads.
     An indirect call's target arrives in RAX too: the emitter moves it to
     R11 and sets AL from al_count. */
  else if (c_variadic && !ctx->a64 && !ctx->rv64 && !ctx->win64) ssa_argument(s, &list, ssa_const(s, fp, SC_INT), SSA_TARGET, 0);
  int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, indirect ? 0 : ctx->function_symbols[e->integer], indirect ? 2 : 0);
  if (!s->failed && indirect && c_variadic && !ctx->a64 && !ctx->rv64 && !ctx->win64) s->values[call].al_count = (uint8_t)(fp + 1);
  if (!s->failed) {
    s->values[call].list = ssa_list(s, list.items, list.count);
    s->values[call].count = list.count / 3;
    if (ctx->rv32 || ctx->t32) {
      s->values[call].abi_expr = (uint32_t)(e - ir->expressions) + 1;
      uint32_t at = ssa_list(s, groups, 3 * group_count);
      s->values[call].abi_groups = at;
      s->values[call].abi_group_count = group_count;
    }
  }
  if (stack > s->outgoing) s->outgoing = stack;
  s->calls = true;
  if (result == DYN_TYPE_VOID) return 0;
  if (sret) return result_address;
  if (pair_value(result)) {
    int32_t data = ssa_emit(s, SO_RESULT, SC_INT, call, -1, -1, 0, (ctx->rv32 || ctx->t32) ? result : 0);
    int32_t length = (ret_len_param >= 0 && ret_len_arg >= 0)
                         ? ret_len_arg
                         : ssa_emit(s, SO_RESULT, SC_INT, call, -1, -1, 1, (ctx->rv32 || ctx->t32) ? result : 0);
    if ((ctx->rv32 || ctx->t32) && descriptor(result)) {
      if (result != DYN_TYPE_ANY) data = ssa_normalize(s, data, DYN_TYPE_USIZE);
      length = ssa_normalize(s, length, DYN_TYPE_USIZE);
    }
    if (second) *second = length;
    return data;
  }
  if (aggregate(ir, result)) {
    SsaPart parts[4]; unsigned count;
    if (!ssa_call_result_parts(s, result, ctx->t32 && plan.variadic, parts, &count)) { SSA_GIVE_UP(s); return 0; }
    int32_t values[4];
    for (unsigned i = 0; i < count; ++i)
      values[i] = ssa_emit(s, SO_RESULT, parts[i].floating ? (parts[i].size == 4 ? SC_F32 : SC_F64) : SC_INT, call, -1, -1, parts[i].aux, (ctx->rv32 || ctx->t32) ? result : 0);
    /* The emitter pops x87 results right after the call, used or not. */
    for (unsigned i = 0; i < count && !s->failed; ++i) {
      if (parts[i].aux < X_X87) continue;
      if (!s->x87_offset) s->x87_offset = ssa_reserve(s, 16, 16);
      unsigned j = (unsigned)(parts[i].aux - X_X87);
      SsaValue *c = &s->values[call];
      if ((c->x87 & 3u) < j + 1) c->x87 = (uint8_t)((c->x87 & ~3u) | (j + 1));
      if (parts[i].size == 4) c->x87 |= (uint8_t)(4u << j);
    }
    int32_t address = destination >= 0 ? destination : ssa_temporary(s, result);
    for (unsigned i = 0; i < count; ++i) {
      if (parts[i].floating) ssa_store(s, address, -1, 1, parts[i].offset, SSA_MEM(parts[i].size == 4 ? 32 : 64, 0, 1), values[i]);
      else ssa_store_bytes(s, address, parts[i].offset, parts[i].size, values[i]);
    }
    return address;
  }
  int32_t v = ssa_emit(s, SO_RESULT, ssa_class(result), call, -1, -1, float_type(result) ? X_XMM0 : 0, (ctx->rv32 || ctx->t32) ? result : 0);
  return ssa_normalize(s, v, result);
}
static bool ssa_expr_is_all_zero(const DynIrProgram *ir, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= ir->expression_count) return true;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_INT) return e->integer == 0;
  if (e->kind == DYN_EXPR_BOOL) return !e->boolean;
  if (e->kind == DYN_EXPR_NIL) return true;
  if (e->kind == DYN_EXPR_FLOAT) {
    uint64_t bits;
    memcpy(&bits, &e->floating, sizeof(bits));
    return bits == 0;
  }
  return false;
}
static void ssa_initialize(Ssa *s, int32_t destination, DynType type, DynExprId id, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (s->unsupported || s->failed || depth > MAX_DEPTH) { SSA_GIVE_UP(s); return; }
  const DynIrExpr *value = id == DYN_NO_EXPR ? NULL : &ir->expressions[id];
  if (value_type(ir, type)) {
    int32_t v, second = -1;
    if (value) v = ssa_expr(s, id, &second, depth + 1);
    else { v = ssa_const(s, 0, ssa_class(type)); second = ssa_const(s, 0, SC_INT); }
    ssa_store_value(s, destination, type, v, second);
    return;
  }
  uint32_t size, alignment;
  if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
  /* Small literals are built field by field so ssa_forward sees the values. */
  if (value && s->ctx->literal_offsets[id] && size > 64) {
    int32_t source = ssa_symbol(s, s->ctx->literals_symbol, SYM_LOCAL, s->ctx->literal_offsets[id] - 1);
    ssa_emit(s, SO_COPYMEM, SC_NONE, destination, source, -1, size, 1);
    return;
  }
  if (!value || value->kind == DYN_EXPR_ARRAY || value->kind == DYN_EXPR_STRUCT) {
    ssa_emit(s, SO_ZEROMEM, SC_NONE, destination, -1, -1, size, 0);
    if (value && value->kind == DYN_EXPR_ARRAY) {
      bool simd = dyn_type_is_simd(type);
      if ((!simd && !dyn_type_is_array(type)) || (uint64_t)value->item_start + value->item_count > ir->item_count) { SSA_GIVE_UP(s); return; }
      DynType elem_type = simd ? dyn_simd_elem(type) : ir->arrays[type - DYN_TYPE_ARRAY_BASE].element;
      uint64_t arr_len = simd ? dyn_simd_lanes(type) : ir->arrays[type - DYN_TYPE_ARRAY_BASE].length;
      uint32_t element, a;
      if (value->item_count > arr_len || !layout(ir, elem_type, &element, &a, 0)) { SSA_GIVE_UP(s); return; }
      for (uint32_t i = 0; i < value->item_count; ++i) {
        DynExprId elem_id = ir->items[value->item_start + i].expression;
        if (ssa_expr_is_all_zero(ir, elem_id)) continue;
        ssa_initialize(s, ssa_add_offset(s, destination, (int64_t)i * element), elem_type,
                       elem_id, depth + 1);
      }
    } else if (value) {
      if (!dyn_type_is_struct(type) || (uint64_t)value->item_start + value->item_count > ir->item_count) { SSA_GIVE_UP(s); return; }
      const DynIrStruct *record = &ir->structs[type - DYN_TYPE_STRUCT_BASE];
      for (uint32_t i = 0; i < value->item_count; ++i) {
        uint32_t field = ir->items[value->item_start + i].field_index, offset;
        if (!field_offset(ir, type, field, &offset)) { SSA_GIVE_UP(s); return; }
        const DynIrField *definition = &ir->fields[record->field_start + field];
        DynExprId expr = ir->items[value->item_start + i].expression;
        if (definition->bit_width) {
          int32_t v = ssa_expr(s, expr, NULL, depth + 1);
          ssa_store_bitfield(s, destination, definition->bit_offset, definition->bit_width, v);
        } else {
          ssa_initialize(s, ssa_add_offset(s, destination, offset), definition->type, expr, depth + 1);
        }
      }
    }
    return;
  }
  int32_t source = ssa_expr(s, id, NULL, depth + 1);
  ssa_copy_aggregate(s, destination, source, size, alignment);
}

/* ---- Statements ---- */

static void ssa_statements(Ssa *s, uint32_t start, uint32_t count, unsigned depth);
static void ssa_statement_value(Ssa *, const DynIrStmt *, unsigned);
static void ssa_return(Ssa *s, int32_t value, int32_t second) {
  if (s->current == UINT32_MAX) return;
  SsaBlock *b = &s->blocks[s->current];
  b->kind = SB_RETURN; b->control = value; b->control2 = second;
  s->current = UINT32_MAX;
}
/* Snapshot scalar initializers before touching the caller's result: inputs
   (including pointers read by later initializers) may overlap that result.
   Keep the default-then-explicit order used by ssa_initialize, even for an
   overridden default. Everything else retains the ordinary temporary path. */
static bool ssa_return_literal(Ssa *s, DynExprId id) {
  const DynIrProgram *ir = s->ir;
  DynType type = s->f->return_type;
  if (s->return_slot == UINT32_MAX || s->f->is_main || s->defer_count || s->unwinding ||
      s->ctx->rv32 || s->ctx->t32 || id >= ir->expression_count || !dyn_type_is_struct(type) ||
      type - DYN_TYPE_STRUCT_BASE >= ir->struct_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_STRUCT || e->type != type ||
      (uint64_t)e->item_start + e->item_count > ir->item_count) return false;
  const DynIrStruct *record = &ir->structs[type - DYN_TYPE_STRUCT_BASE];
  /* Bound staging space; larger literals simply use the existing path. */
  if ((uint64_t)record->field_count + e->item_count > 64) return false;
  DynExprId expressions[64];
  DynType types[64];
  uint32_t offsets[64], count = 0, size, alignment;
  int32_t values[64];
  if (!layout(ir, type, &size, &alignment, 0) || size > 64) return false;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    uint32_t field = ir->items[e->item_start + i].field_index;
    if (field >= record->field_count) return false;
    const DynIrField *definition = &ir->fields[record->field_start + field];
    if (definition->bit_width || !scalar(ir, definition->type)) return false;
    DynExprId expr = ir->items[e->item_start + i].expression;
    if (expr >= ir->expression_count || !field_offset(ir, type, field, &offsets[count])) return false;
    expressions[count] = expr;
    types[count++] = definition->type;
  }
  uint32_t saved_origin = s->check_origin;
  if (e->check_origin) s->check_origin = e->check_origin;
  for (uint32_t i = 0; i < count; ++i) values[i] = ssa_expr(s, expressions[i], NULL, 3);
  s->check_origin = saved_origin;
  int32_t pointer = ssa_load(s, ssa_frame(s, s->return_slot), -1, 1, 0, SSA_MEM(64, 0, 0));
  /* Include unspecified fields and padding, just like the temporary. */
  ssa_emit(s, SO_ZEROMEM, SC_NONE, pointer, -1, -1, size, 0);
  for (uint32_t i = 0; i < count; ++i)
    ssa_store_value(s, ssa_add_offset(s, pointer, offsets[i]), types[i], values[i], -1);
  ssa_return(s, pointer, -1);
  return true;
}
/* `p.* = T{...}`, `a[i] = T{...}` or `x.f = T{...}` for a struct literal of
   scalar and slice fields: every field value first, in the literal's order,
   then the destination zeroed (padding and unnamed fields, as the temporary
   had them) and each field stored. Nothing is stored before every field is
   evaluated, so this is the temporary and its copy without the copy, whose
   wide reloads of narrow stores stall (block_init's arena header copy was
   half the unmodified lang-compare parser's time). */
static bool ssa_literal_in_place(Ssa *s, int32_t destination, DynType type, DynExprId id) {
  const DynIrProgram *ir = s->ir;
  if (s->ctx->rv32 || s->ctx->t32 || id >= ir->expression_count || !dyn_type_is_struct(type) ||
      type - DYN_TYPE_STRUCT_BASE >= ir->struct_count || s->ctx->literal_offsets[id]) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_STRUCT || e->type != type || e->item_count > 64 ||
      (uint64_t)e->item_start + e->item_count > ir->item_count) return false;
  const DynIrStruct *record = &ir->structs[type - DYN_TYPE_STRUCT_BASE];
  DynExprId expressions[64];
  DynType types[64];
  uint32_t offsets[64], count = 0, size, alignment;
  int32_t values[64], seconds[64];
  /* Up to 64 bytes (SSA_TRACKED), forwarding already turns the copy into the
     temporary's stores (ssa_copy_known). */
  if (!layout(ir, type, &size, &alignment, 0) || size <= 64 || size > 512) return false;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    uint32_t field = ir->items[e->item_start + i].field_index;
    if (field >= record->field_count) return false;
    const DynIrField *definition = &ir->fields[record->field_start + field];
    if (definition->bit_width || !value_type(ir, definition->type) || definition->type == DYN_TYPE_ANY) return false;
    DynExprId expr = ir->items[e->item_start + i].expression;
    if (expr >= ir->expression_count || !field_offset(ir, type, field, &offsets[count])) return false;
    expressions[count] = expr;
    types[count++] = definition->type;
  }
  uint32_t saved_origin = s->check_origin;
  if (e->check_origin) s->check_origin = e->check_origin;
  for (uint32_t i = 0; i < count; ++i) {
    seconds[i] = -1;
    values[i] = ssa_expr(s, expressions[i], pair_value(types[i]) ? &seconds[i] : NULL, 3);
  }
  s->check_origin = saved_origin;
  if (s->failed || s->current == UINT32_MAX) return true;
  ssa_emit(s, SO_ZEROMEM, SC_NONE, destination, -1, -1, size, 0);
  for (uint32_t i = 0; i < count; ++i)
    ssa_store_value(s, ssa_add_offset(s, destination, offsets[i]), types[i], values[i], seconds[i]);
  return true;
}
/* Ends the block with a return of the function's result: registers per the
   System V classification, or a copy through the caller's result pointer. */
static void ssa_return_value(Ssa *s, int32_t value, int32_t second) {
  const DynIrProgram *ir = s->ir;
  DynType type = s->f->return_type;
  if (s->current == UINT32_MAX) return;
  /* An instrumented main writes the profile as it returns. */
  if (s->f->is_main && s->ctx->profile_generate) {
    ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, RUNTIME_PROFILE_WRITE, 1);
    s->calls = true;
  }
  /* fn main() exits 0; fn main() i32 exits with its result. */
  if (s->f->is_main && (type != DYN_TYPE_I32 || value < 0)) { ssa_return(s, ssa_const(s, 0, SC_INT), -1); return; }
  if (type == DYN_TYPE_VOID || value_type(ir, type)) {
    if (scalar(ir, type) && value >= 0) value = ssa_rv_word(s, value, type);
    if ((s->ctx->rv32 || s->ctx->t32) && descriptor(type)) {
      if (type != DYN_TYPE_ANY) value = ssa_normalize(s, value, DYN_TYPE_USIZE);
      second = ssa_normalize(s, second, DYN_TYPE_USIZE);
    }
    ssa_return(s, value, second);
    return;
  }
  uint32_t size, alignment;
  if (!aggregate(ir, type) || !layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
  if (s->return_slot != UINT32_MAX) {
    int32_t pointer = ssa_load(s, ssa_frame(s, s->return_slot), -1, 1, 0, SSA_MEM((s->ctx->rv32 || s->ctx->t32) ? 32 : 64, 0, 0));
    ssa_copy_aggregate(s, pointer, value, size, alignment);
    ssa_return(s, pointer, -1);
    return;
  }
  SsaPart layout_parts[4]; unsigned count;
  if (!ssa_struct_parts(s, type, layout_parts, &count)) { SSA_GIVE_UP(s); return; }
  int32_t parts[4] = {-1, -1, -1, -1};
  for (unsigned i = 0; i < count; ++i)
    parts[i] = layout_parts[i].floating
               ? ssa_load(s, value, -1, 1, layout_parts[i].offset, SSA_MEM(layout_parts[i].size == 4 ? 32 : 64, 0, 1))
               : ssa_rv_word(s, ssa_load_bytes(s, value, layout_parts[i].offset, layout_parts[i].size), layout_parts[i].leaf);
  uint32_t block = s->current;
  ssa_return(s, parts[0], parts[1]);
  s->blocks[block].control3 = parts[2]; s->blocks[block].control4 = parts[3];
}
/* One side of a range test on local `x`: `x >= c`, `x > c`, `c <= x` or
   `c < x` gives its low end (lower), `x <= c`, `x < c`, `c >= x` or `c > x`
   its high end. The constant is the IR literal's value. */
static bool ssa_range_side(const DynIrProgram *ir, DynExprId id, bool lower, uint64_t *local, DynExprId *constant,
                           int *adjust) {
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_BINARY || e->op < DYN_OP_LT || e->op > DYN_OP_GE) return false;
  if (e->left >= ir->expression_count || e->right >= ir->expression_count) return false;
  const DynIrExpr *l = &ir->expressions[e->left], *r = &ir->expressions[e->right];
  bool literal_r = r->kind == DYN_EXPR_INT || r->kind == DYN_EXPR_CHAR, literal_l = l->kind == DYN_EXPR_INT || l->kind == DYN_EXPR_CHAR;
  DynOperator op = e->op;
  const DynIrExpr *name;
  if (l->kind == DYN_EXPR_NAME && literal_r) { name = l; *constant = e->right; }
  else if (r->kind == DYN_EXPR_NAME && literal_l) {
    name = r; *constant = e->left;
    /* c <= x is x >= c, and so on. */
    op = op == DYN_OP_LT ? DYN_OP_GT : op == DYN_OP_LE ? DYN_OP_GE : op == DYN_OP_GT ? DYN_OP_LT : DYN_OP_LE;
  } else return false;
  if (lower ? (op != DYN_OP_GE && op != DYN_OP_GT) : (op != DYN_OP_LE && op != DYN_OP_LT)) return false;
  *local = name->integer;
  *adjust = op == DYN_OP_GT ? 1 : op == DYN_OP_LT ? -1 : 0;
  return integer_type(storage_type(ir, name->type)) && storage_type(ir, name->type) != DYN_TYPE_BOOL;
}
/* `lo <= x && x <= hi` on one local with constant ends (in any of the
   spellings ssa_range_side takes) is the single unsigned test
   x - lo <=u hi - lo: for signed and unsigned x alike, as long as lo <= hi
   in x's type. Returns the comparison, or -1 when e is not one. */
static int32_t ssa_range_test(Ssa *s, const DynIrExpr *e, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (e->kind != DYN_EXPR_BINARY || e->op != DYN_OP_LOGICAL_AND || s->ctx->debug_mode) return -1;
  uint64_t low_local, high_local;
  DynExprId low_id, high_id;
  int low_adjust, high_adjust;
  if (!ssa_range_side(ir, e->left, true, &low_local, &low_id, &low_adjust) ||
      !ssa_range_side(ir, e->right, false, &high_local, &high_id, &high_adjust) || low_local != high_local)
    return -1;
  DynType type = storage_type(ir, ir->expressions[e->left].left < ir->expression_count &&
                                      ir->expressions[ir->expressions[e->left].left].kind == DYN_EXPR_NAME
                                  ? ir->expressions[ir->expressions[e->left].left].type
                                  : ir->expressions[ir->expressions[e->left].right].type);
  bool sign = signed_scalar(type);
  int32_t x = ssa_expr(s, ir->expressions[e->left].left < ir->expression_count &&
                              ir->expressions[ir->expressions[e->left].left].kind == DYN_EXPR_NAME
                          ? ir->expressions[e->left].left : ir->expressions[e->left].right, NULL, depth + 1);
  int32_t lo_value = ssa_expr(s, low_id, NULL, depth + 1), hi_value = ssa_expr(s, high_id, NULL, depth + 1);
  uint64_t lo, hi;
  if (s->failed || !ssa_is_const(s, lo_value, &lo) || !ssa_is_const(s, hi_value, &hi)) return -1;
  /* x > c with c the type's maximum, or x < c with c its minimum: no x. */
  uint64_t max = sign ? (uint64_t)INT64_MAX : UINT64_MAX, min = sign ? (uint64_t)INT64_MIN : 0;
  if ((low_adjust > 0 && lo == max) || (high_adjust < 0 && hi == min)) return -1;
  lo += (uint64_t)(int64_t)low_adjust;
  hi += (uint64_t)(int64_t)high_adjust;
  if (sign ? (int64_t)lo > (int64_t)hi : lo > hi) return -1;
  int32_t offset = ssa_emit(s, SO_SUB, SC_INT, x, ssa_const(s, lo, SC_INT), -1, 0, 0);
  return ssa_compare(s, offset, ssa_const(s, hi - lo, SC_INT), CC_BE);
}
/* Whether evaluating id can neither trap nor touch memory nor call: locals,
   literals, comparisons, wrapping arithmetic, ! and the short circuits of
   these. Such a right side of && or || can run unconditionally. */
static bool ssa_pure_condition(const DynIrProgram *ir, DynExprId id, unsigned *budget) {
  if (id >= ir->expression_count || !*budget) return false;
  --*budget;
  const DynIrExpr *e = &ir->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_NAME: return e->integer < ir->local_count && !float_type(e->type);
  case DYN_EXPR_INT: case DYN_EXPR_CHAR: case DYN_EXPR_BOOL: return true;
  case DYN_EXPR_UNARY: return e->op == DYN_OP_NOT && ssa_pure_condition(ir, e->left, budget);
  case DYN_EXPR_BINARY: {
    bool comparison = e->op >= DYN_OP_EQ && e->op <= DYN_OP_GE;
    bool logical = e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR;
    bool arithmetic = (e->op == DYN_OP_ADD || e->op == DYN_OP_SUB || e->op == DYN_OP_BIT_AND || e->op == DYN_OP_BIT_OR ||
                       e->op == DYN_OP_BIT_XOR) && (e->wrap || !dyn_op_wraps(e->op));
    if (!comparison && !logical && !arithmetic) return false;
    if (e->left >= ir->expression_count || float_type(ir->expressions[e->left].type)) return false;
    return ssa_pure_condition(ir, e->left, budget) && ssa_pure_condition(ir, e->right, budget);
  }
  default: return false;
  }
}
/* Evaluates a condition into a branch. */
static void ssa_condition(Ssa *s, DynExprId id, uint32_t yes, uint32_t no, unsigned depth) {
  const DynIrExpr *e = &s->ir->expressions[id];
  int32_t range = ssa_range_test(s, e, depth);
  if (range >= 0) { ssa_branch(s, range, yes, no); return; }
  if (e->kind == DYN_EXPR_BINARY && (e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR)) {
    uint32_t middle = ssa_block(s);
    if (s->failed) return;
    if (e->op == DYN_OP_LOGICAL_AND) ssa_condition(s, e->left, middle, no, depth + 1);
    else ssa_condition(s, e->left, yes, middle, depth + 1);
    ssa_seal(s, middle);
    s->current = middle;
    ssa_condition(s, e->right, yes, no, depth + 1);
    return;
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NOT) { ssa_condition(s, e->left, no, yes, depth + 1); return; }
  int32_t v = ssa_expr(s, id, NULL, depth + 1);
  ssa_branch(s, v, yes, no);
}
static SsaLoop *ssa_target_loop(Ssa *s, uint32_t id) {
  for (unsigned i = s->loop_count; i > 0; --i) if (s->loops[i - 1].id == id) return &s->loops[i - 1];
  SSA_GIVE_UP(s);
  return NULL;
}
/* Assigns a scalar or descriptor value to a local, in a register or memory. */
static void ssa_set_local(Ssa *s, uint32_t local, int32_t value, int32_t second) {
  DynType type = s->ir->locals[s->f->local_start + local].type;
  if (ssa_in_memory(s, local)) { ssa_store_value(s, ssa_local_address(s, local), type, value, second); return; }
  ssa_write(s, 2 * local, value);
  if (pair_value(type)) ssa_write(s, 2 * local + 1, second);
}
/* A declaration can reuse its result storage only while it is private. Also
   reject references in its initializer, including a previous loop iteration. */
static bool ssa_mentions_local(Ssa *s, DynExprId id, uint64_t local, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (id == DYN_NO_EXPR) return false;
  if (id >= ir->expression_count || depth > MAX_DEPTH) return true;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_NAME && e->integer == local) return true;
  if (ssa_mentions_local(s, e->left, local, depth + 1) ||
      ssa_mentions_local(s, e->right, local, depth + 1)) return true;
  if (e->kind == DYN_EXPR_SLICE && ssa_mentions_local(s, (DynExprId)e->integer, local, depth + 1)) return true;
  if (e->kind == DYN_EXPR_OFFSET) return false;
  if ((uint64_t)e->item_start + e->item_count > ir->item_count) return true;
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (ssa_mentions_local(s, ir->items[e->item_start + i].expression, local, depth + 1)) return true;
  return false;
}
/* A struct or array literal whose items are all constants, at any depth. */
static bool ssa_constant_literal(const DynIrProgram *ir, DynExprId id, unsigned depth) {
  if (id >= ir->expression_count || depth > 16) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_STRUCT && e->kind != DYN_EXPR_ARRAY) return false;
  if ((uint64_t)e->item_start + e->item_count > ir->item_count) return false;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    DynExprId item = ir->items[e->item_start + i].expression;
    if (item >= ir->expression_count) return false;
    const DynIrExpr *x = &ir->expressions[item];
    while (x->kind == DYN_EXPR_CONVERT && x->left < ir->expression_count) x = &ir->expressions[x->left];
    bool constant = x->kind == DYN_EXPR_INT || x->kind == DYN_EXPR_FLOAT || x->kind == DYN_EXPR_BOOL ||
                    x->kind == DYN_EXPR_CHAR || x->kind == DYN_EXPR_NIL || x->kind == DYN_EXPR_STRING;
    if (!constant && !ssa_constant_literal(ir, (DynExprId)(x - ir->expressions), depth + 1)) return false;
  }
  return true;
}
static void ssa_assign(Ssa *s, const DynIrStmt *st) {
  const DynIrProgram *ir = s->ir;
  if (st->kind == DYN_STMT_ASSIGN && st->local_id == UINT32_MAX && st->target == DYN_NO_EXPR) {
    ssa_expr(s, st->expression, NULL, 0);
    return;
  }
  /* Locals declared or assigned whole. */
  if (st->kind == DYN_STMT_LOCAL || (st->kind == DYN_STMT_ASSIGN && st->target == DYN_NO_EXPR) ||
      (st->target < ir->expression_count && ir->expressions[st->target].kind == DYN_EXPR_NAME)) {
    uint64_t id = st->target != DYN_NO_EXPR && st->kind == DYN_STMT_ASSIGN ? ir->expressions[st->target].integer : st->local_id;
    uint32_t local;
    if (!ssa_local_index(s, id, &local)) return;
    DynType type = ir->locals[id].type;
    if (!value_type(ir, type)) {
      if (!ssa_in_memory(s, local)) { SSA_GIVE_UP(s); return; }
      int32_t address = ssa_local_address(s, local);
      if (st->assignment_op != DYN_OP_NONE) {
        if (!dyn_type_is_simd(type)) { SSA_GIVE_UP(s); return; }
        int32_t rhs = ssa_expr(s, st->expression, NULL, 0);
        ssa_simd_assign_op(s, address, type, (DynOperator)st->assignment_op, rhs);
        return;
      }
      if (st->kind == DYN_STMT_ASSIGN) {
        uint32_t size, alignment;
        if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
        int32_t source = ssa_expr(s, st->expression, NULL, 0);
        ssa_copy_aggregate(s, address, source, size, alignment);
      } else {
        const DynIrExpr *value = st->expression < ir->expression_count ? &ir->expressions[st->expression] : NULL;
        if (!s->unwinding && value && value->kind == DYN_EXPR_CALL && value->type == type &&
            dyn_type_is_struct(type) && s->alias[local] < 0 && !s->address_exposed[local] &&
            !ssa_mentions_local(s, st->expression, id, 0)) {
          uint32_t saved_origin = s->check_origin;
          if (value->check_origin) s->check_origin = value->check_origin;
          ssa_call(s, value, NULL, 1, address);
          s->check_origin = saved_origin;
        } else ssa_initialize(s, address, type, st->expression, 0);
      }
      return;
    }
    int32_t value, second = -1;
    if (st->assignment_op != DYN_OP_NONE) {
      if (st->target == DYN_NO_EXPR || descriptor(type)) { SSA_GIVE_UP(s); return; }
      if (int128_type(type)) {
        if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return; }
        int32_t l_hi = -1, r_hi = -1;
        int32_t l_lo = ssa_expr(s, st->target, &l_hi, 0);
        int32_t r_lo = (st->assignment_op == DYN_OP_SHL || st->assignment_op == DYN_OP_SHR)
                           ? ssa_expr(s, st->expression, NULL, 0)
                           : ssa_expr(s, st->expression, &r_hi, 0);
        value = ssa_i128_binary(s, type, (DynOperator)st->assignment_op, dyn_op_wraps(st->assignment_op),
                                l_lo, l_hi, r_lo, r_hi, &second);
      } else {
        DynIrExpr operation = {.kind = DYN_EXPR_BINARY, .type = type, .op = st->assignment_op, .wrap = dyn_op_wraps(st->assignment_op),
                               .left = st->target, .right = st->expression};
        int32_t left = ssa_expr(s, st->target, NULL, 0);
        int32_t right = ssa_expr(s, st->expression, NULL, 0);
        value = ssa_binary(s, &operation, left, right);
      }
    } else if (st->expression == DYN_NO_EXPR && st->kind == DYN_STMT_LOCAL) {
      value = ssa_const(s, 0, ssa_class(type)); second = ssa_const(s, 0, SC_INT);
    } else value = ssa_expr(s, st->expression, &second, 0);
    ssa_set_local(s, local, value, second);
    return;
  }
  if (st->target >= ir->expression_count) { SSA_GIVE_UP(s); return; }
  const DynIrExpr *target = &ir->expressions[st->target];
  DynType type = target->type;
  if (!value_type(ir, type)) {
    if (st->assignment_op != DYN_OP_NONE) {
      if (!dyn_type_is_simd(type)) { SSA_GIVE_UP(s); return; }
      int32_t address = ssa_address(s, st->target, 0);
      int32_t rhs = ssa_expr(s, st->expression, NULL, 0);
      ssa_simd_assign_op(s, address, type, (DynOperator)st->assignment_op, rhs);
      return;
    }
    uint32_t size, alignment;
    if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    int32_t address = ssa_address(s, st->target, 0);
    /* A literal of constants, such as #init's T{}, is built in place: it
       reads no memory the stores could change, so no temporary is needed. */
    if (ssa_constant_literal(ir, st->expression, 0)) {
      ssa_initialize(s, address, type, st->expression, 0);
      return;
    }
    if (ssa_literal_in_place(s, address, type, st->expression)) return;
    int32_t source = ssa_expr(s, st->expression, NULL, 0);
    ssa_copy_aggregate(s, address, source, size, alignment);
    return;
  }
  if (target->kind == DYN_EXPR_GLOBAL && (target->integer >= ir->global_count || ir->globals[target->integer].is_const)) {
    SSA_GIVE_UP(s); return;
  }
  /* Memory targets: the address first, then (compound) its old value, then
     the right side. Globals evaluate the right side before their address. */
  if (target->kind == DYN_EXPR_GLOBAL) {
    int32_t value, second = -1;
    if (st->assignment_op != DYN_OP_NONE) {
      if (descriptor(type)) { SSA_GIVE_UP(s); return; }
      if (int128_type(type)) {
        if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return; }
        int32_t l_hi = -1, r_hi = -1;
        int32_t l_lo = ssa_expr(s, st->target, &l_hi, 0);
        int32_t r_lo = (st->assignment_op == DYN_OP_SHL || st->assignment_op == DYN_OP_SHR)
                           ? ssa_expr(s, st->expression, NULL, 0)
                           : ssa_expr(s, st->expression, &r_hi, 0);
        value = ssa_i128_binary(s, type, (DynOperator)st->assignment_op, dyn_op_wraps(st->assignment_op),
                                l_lo, l_hi, r_lo, r_hi, &second);
      } else {
        DynIrExpr operation = {.kind = DYN_EXPR_BINARY, .type = type, .op = st->assignment_op, .wrap = dyn_op_wraps(st->assignment_op),
                               .left = st->target, .right = st->expression};
        int32_t left = ssa_expr(s, st->target, NULL, 0);
        int32_t right = ssa_expr(s, st->expression, NULL, 0);
        value = ssa_binary(s, &operation, left, right);
      }
    } else value = ssa_expr(s, st->expression, &second, 0);
    int32_t address = ssa_symbol(s, s->ctx->global_symbols[target->integer], s->ctx->global_tls[target->integer] ? SYM_TLS : SYM_GLOBAL, 0);
    ssa_store_value(s, address, type, value, second);
    return;
  }
  if (target->kind != DYN_EXPR_INDEX && target->kind != DYN_EXPR_FIELD &&
      !(target->kind == DYN_EXPR_UNARY && target->op == DYN_OP_DEREF)) { SSA_GIVE_UP(s); return; }
  const DynIrField *bf = ir_bitfield(ir, target);
  if (bf) {
    int32_t base = ssa_field_base(s, target, 0), value;
    if (st->assignment_op != DYN_OP_NONE) {
      int32_t old = ssa_load_bitfield(s, base, bf->bit_offset, bf->bit_width, type);
      int32_t right = ssa_expr(s, st->expression, NULL, 0);
      DynIrExpr operation = {.kind = DYN_EXPR_BINARY, .type = type, .op = st->assignment_op, .wrap = dyn_op_wraps(st->assignment_op),
                             .left = st->target, .right = st->expression};
      value = ssa_binary(s, &operation, old, right);
    } else value = ssa_expr(s, st->expression, NULL, 0);
    ssa_store_bitfield(s, base, bf->bit_offset, bf->bit_width, value);
    return;
  }
  if (!scalar(ir, type) && !int128_type(type) && st->assignment_op != DYN_OP_NONE) { SSA_GIVE_UP(s); return; }
  int32_t address = ssa_address(s, st->target, 0), value, second = -1;
  if (st->assignment_op != DYN_OP_NONE) {
    if (int128_type(type)) {
      if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return; }
      int32_t o_hi = -1, r_hi = -1;
      int32_t o_lo = ssa_load_value(s, address, type, &o_hi);
      int32_t r_lo = (st->assignment_op == DYN_OP_SHL || st->assignment_op == DYN_OP_SHR)
                         ? ssa_expr(s, st->expression, NULL, 0)
                         : ssa_expr(s, st->expression, &r_hi, 0);
      value = ssa_i128_binary(s, type, (DynOperator)st->assignment_op, dyn_op_wraps(st->assignment_op),
                              o_lo, o_hi, r_lo, r_hi, &second);
    } else {
      int32_t old = ssa_load_value(s, address, type, NULL);
      int32_t right = ssa_expr(s, st->expression, NULL, 0);
      DynIrExpr operation = {.kind = DYN_EXPR_BINARY, .type = type, .op = st->assignment_op, .wrap = dyn_op_wraps(st->assignment_op),
                             .left = st->target, .right = st->expression};
      value = ssa_binary(s, &operation, old, right);
    }
  } else value = ssa_expr(s, st->expression, &second, 0);
  ssa_store_value(s, address, type, value, second);
}
/* Whether statements may write memory a by-value loop snapshot would
   protect: any call, or an assignment to anything but a register local. */
static bool ssa_expression_calls(const DynIrProgram *ir, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= ir->expression_count || depth > MAX_DEPTH) return id != DYN_NO_EXPR;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_CALL || e->kind == DYN_EXPR_INDIRECT_CALL) return true;
  if (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_BOOL || e->kind == DYN_EXPR_CHAR || e->kind == DYN_EXPR_FLOAT ||
      e->kind == DYN_EXPR_NAME || e->kind == DYN_EXPR_GLOBAL || e->kind == DYN_EXPR_STRING || e->kind == DYN_EXPR_NIL ||
      e->kind == DYN_EXPR_FUNCTION) return false;
  if (ssa_expression_calls(ir, e->left, depth + 1) || ssa_expression_calls(ir, e->right, depth + 1)) return true;
  if (e->kind == DYN_EXPR_SLICE && ssa_expression_calls(ir, (DynExprId)e->integer, depth + 1)) return true;
  if ((uint64_t)e->item_start + e->item_count > ir->item_count) return true;
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (ssa_expression_calls(ir, ir->items[e->item_start + i].expression, depth + 1)) return true;
  return false;
}
static bool ssa_writes_memory(Ssa *s, uint32_t start, uint32_t count, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (depth > MAX_DEPTH || (uint64_t)start + count > ir->child_count) return true;
  for (uint32_t i = 0; i < count; ++i) {
    const DynIrStmt *st = &ir->statements[ir->children[start + i]];
    if (ssa_expression_calls(ir, st->expression, 0) || ssa_expression_calls(ir, st->target, 0)) return true;
    if (st->kind == DYN_STMT_ASSIGN || st->kind == DYN_STMT_LOCAL) {
      uint64_t id = st->local_id;
      if (st->kind == DYN_STMT_ASSIGN && st->target != DYN_NO_EXPR) {
        const DynIrExpr *target = &ir->expressions[st->target];
        if (target->kind != DYN_EXPR_NAME) return true;
        id = target->integer;
      }
      uint32_t local;
      if (id != UINT32_MAX && (!ssa_local_index(s, id, &local) || ssa_in_memory(s, local))) {
        if (st->kind == DYN_STMT_ASSIGN) return true;
      }
    }
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_CASE) return true;
    if (ssa_writes_memory(s, st->body_start, st->body_count, depth + 1) ||
        ssa_writes_memory(s, st->else_start, st->else_count, depth + 1)) return true;
  }
  return false;
}
/* The O3 elementwise loop of vector.inc: `for i in 0..N { d[i] = l[i] op r[i] }`
   over local arrays of 32- or 64-bit integers, with a wrapping or bitwise
   operation. Whole 16-byte lanes run as SIMD; the tail stays scalar. */
static bool ssa_vector_array(Ssa *s, DynExprId id, uint32_t index, uint32_t *local, DynType *type, uint64_t *length) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_INDEX || e->left >= ir->expression_count || e->right >= ir->expression_count) return false;
  const DynIrExpr *base = &ir->expressions[e->left], *at = &ir->expressions[e->right];
  if (base->kind != DYN_EXPR_NAME || !dyn_type_is_array(base->type) || at->kind != DYN_EXPR_NAME || at->integer != index ||
      base->integer < s->f->local_start || base->integer - s->f->local_start >= s->f->local_count ||
      base->type - DYN_TYPE_ARRAY_BASE >= ir->array_count) return false;
  const DynIrArray *a = &ir->arrays[base->type - DYN_TYPE_ARRAY_BASE];
  if (a->element != DYN_TYPE_U32 && a->element != DYN_TYPE_I32 && a->element != DYN_TYPE_U64 && a->element != DYN_TYPE_I64) return false;
  *local = (uint32_t)(base->integer - s->f->local_start); *type = a->element; *length = a->length;
  return s->memory_local[*local] && s->alias[*local] < 0;
}
/* Dynamic zero-fill of 1 or 2 slices over 0..stop when stop is proven equal to
   each slice's length (same SSA value), lowering scalar zero loops to hardware
   REP STOSB without changing panic or aliasing semantics. */
static bool ssa_slice_zero_fill(Ssa *s, const DynIrStmt *st) {
  const DynIrProgram *ir = s->ir;
  if (s->ctx->debug_mode || !s->ctx->byte_fill || s->ctx->a64 || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      !st->for_range || st->for_reverse || st->for_inclusive || st->for_pointer ||
      (st->body_count != 1 && st->body_count != 2) ||
      (uint64_t)st->body_start + st->body_count > ir->child_count ||
      st->target >= ir->expression_count || st->expression >= ir->expression_count) return false;
  const DynIrExpr *start = &ir->expressions[st->target], *stop_e = &ir->expressions[st->expression];
  if (start->kind != DYN_EXPR_INT || start->integer) return false;
  /* Stop expression must be a side-effect-free local or slice .len read. */
  if (stop_e->kind == DYN_EXPR_NAME) {
    uint32_t sl;
    if (!ssa_local_index(s, stop_e->integer, &sl) || ssa_in_memory(s, sl)) return false;
  } else if (stop_e->kind == DYN_EXPR_LEN && stop_e->left < ir->expression_count &&
             ir->expressions[stop_e->left].kind == DYN_EXPR_NAME) {
    uint32_t sl;
    if (!ssa_local_index(s, ir->expressions[stop_e->left].integer, &sl) || ssa_in_memory(s, sl)) return false;
  } else return false;
  DynExprId base_exprs[2];
  unsigned elem_shifts[2];
  for (uint32_t j = 0; j < st->body_count; ++j) {
    uint32_t sid = ir->children[st->body_start + j];
    if (sid >= ir->statement_count) return false;
    const DynIrStmt *assign = &ir->statements[sid];
    if (assign->kind != DYN_STMT_ASSIGN || assign->assignment_op != DYN_OP_NONE ||
        assign->target >= ir->expression_count || assign->expression >= ir->expression_count) return false;
    const DynIrExpr *target = &ir->expressions[assign->target], *value = &ir->expressions[assign->expression];
    if (target->kind != DYN_EXPR_INDEX || target->left >= ir->expression_count || target->right >= ir->expression_count) return false;
    if (value->kind == DYN_EXPR_INT) { if (value->integer != 0) return false; }
    else if (value->kind == DYN_EXPR_FLOAT) {
      uint64_t bits; memcpy(&bits, &value->floating, sizeof(bits));
      if (bits != 0) return false;
    } else return false;
    const DynIrExpr *base = &ir->expressions[target->left], *index = &ir->expressions[target->right];
    if (base->kind != DYN_EXPR_NAME || index->kind != DYN_EXPR_NAME || index->integer != st->local_id ||
        !dyn_type_is_slice(base->type) || base->type - DYN_TYPE_SLICE_BASE >= ir->slice_count) return false;
    uint32_t bl;
    if (!ssa_local_index(s, base->integer, &bl) || ssa_in_memory(s, bl)) return false;
    DynType elem = ir->slices[base->type - DYN_TYPE_SLICE_BASE].element;
    if (!scalar(ir, elem)) return false;
    uint32_t sz = 0, al = 0;
    if (!layout(ir, elem, &sz, &al, 0)) return false;
    unsigned sh = sz == 1 ? 0 : sz == 2 ? 1 : sz == 4 ? 2 : sz == 8 ? 3 : 99;
    if (sh > 3) return false;
    base_exprs[j] = target->left;
    elem_shifts[j] = sh;
  }
  /* Reading non-memory locals emits no instructions, so declining is free. */
  int32_t stop_val = ssa_resolve(s, ssa_expr(s, st->expression, NULL, 0));
  int32_t ptrs[2], lens[2];
  for (uint32_t j = 0; j < st->body_count; ++j) {
    lens[j] = -1;
    ptrs[j] = ssa_expr(s, base_exprs[j], &lens[j], 0);
    if (s->failed || s->unsupported || lens[j] < 0 || ssa_resolve(s, lens[j]) != stop_val) return false;
  }
  for (uint32_t j = 0; j < st->body_count; ++j) {
    int32_t bytes = elem_shifts[j] ? ssa_emit(s, SO_SHL, SC_INT, stop_val, ssa_const(s, elem_shifts[j], SC_INT), -1, 0, 0) : stop_val;
    ssa_emit(s, SO_FILLMEM, SC_NONE, ptrs[j], bytes, -1, 0, 0);
  }
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: bulk zero fill %u slice(s)\n", s->f->name, st->body_count);
  return true;
}
/* A constant forward fill of a defined global byte array has no intermediate
   observable effects or failing accesses. Keep frame arrays out: their region
   forwarding needs a separate memory-state model for bulk fills. */
static bool ssa_byte_fill(Ssa *s, const DynIrStmt *st) {
  const DynIrProgram *ir = s->ir;
  if (!s->ctx->byte_fill || s->ctx->a64 || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      !st->for_range || st->for_reverse || st->for_inclusive || st->for_pointer ||
      st->body_count != 1 || st->body_start >= ir->child_count ||
      st->target >= ir->expression_count || st->expression >= ir->expression_count) return false;
  const DynIrExpr *start = &ir->expressions[st->target], *stop = &ir->expressions[st->expression];
  if (start->kind != DYN_EXPR_INT || start->integer) return false;
  uint32_t sid = ir->children[st->body_start];
  if (sid >= ir->statement_count) return false;
  const DynIrStmt *assign = &ir->statements[sid];
  if (assign->kind != DYN_STMT_ASSIGN || assign->assignment_op != DYN_OP_NONE ||
      assign->target >= ir->expression_count || assign->expression >= ir->expression_count) return false;
  const DynIrExpr *target = &ir->expressions[assign->target], *value = &ir->expressions[assign->expression];
  if (value->kind != DYN_EXPR_INT || value->integer > UINT8_MAX || target->kind != DYN_EXPR_INDEX ||
      target->left >= ir->expression_count || target->right >= ir->expression_count) return false;
  const DynIrExpr *base = &ir->expressions[target->left], *index = &ir->expressions[target->right];
  if (base->kind != DYN_EXPR_GLOBAL || base->integer >= ir->global_count ||
      index->kind != DYN_EXPR_NAME || index->integer != st->local_id ||
      !dyn_type_is_array(base->type) || base->type - DYN_TYPE_ARRAY_BASE >= ir->array_count) return false;
  const DynIrGlobal *global = &ir->globals[base->integer];
  const DynIrArray *array = &ir->arrays[base->type - DYN_TYPE_ARRAY_BASE];
  if (global->is_const || global->foreign || global->type != base->type || array->element != DYN_TYPE_U8) return false;
  uint64_t count;
  if (stop->kind == DYN_EXPR_INT) count = stop->integer;
  else if (stop->kind == DYN_EXPR_LEN && stop->left < ir->expression_count &&
           ir->expressions[stop->left].kind == DYN_EXPR_GLOBAL &&
           ir->expressions[stop->left].integer == base->integer) count = array->length;
  else return false;
  if (count < 64 || count > UINT32_MAX || count > array->length) return false;
  int32_t address = ssa_symbol(s, s->ctx->global_symbols[base->integer], s->ctx->global_tls[base->integer] ? SYM_TLS : SYM_GLOBAL, 0);
  ssa_emit(s, SO_FILLMEM, SC_NONE, address, -1, -1, (int64_t)count, (int64_t)value->integer);
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: bulk byte fill %llu elements with %llu\n", s->f->name,
            (unsigned long long)count, (unsigned long long)value->integer);
  return true;
}
/* A byte-count loop has no stores, calls, escaping bindings or pending
   cleanup. Its only observable change is an unsigned 64-bit accumulator.
   The emitter keeps checked increments scalar near overflow. */
static bool ssa_byte_count_private(Ssa *s, uint64_t id) {
  if (id < s->f->local_start || id - s->f->local_start >= s->f->local_count) return false;
  uint32_t local = (uint32_t)(id - s->f->local_start);
  return !s->memory_local[local] && !s->address_exposed[local] && s->alias[local] < 0;
}
static bool ssa_byte_count_unchanged(Ssa *s, uint64_t local, uint32_t start, uint32_t count,
                                     DynExprId *initializer, uint32_t *budget, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (depth > MAX_DEPTH || (uint64_t)start + count > ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (!*budget) return false;
    --*budget;
    const DynIrStmt *st = &ir->statements[ir->children[start + i]];
    if (initializer && st->kind == DYN_STMT_LOCAL && st->local_id == local) {
      if (*initializer != DYN_NO_EXPR) return false;
      *initializer = st->expression;
    }
    if (st->kind == DYN_STMT_ASSIGN &&
        ((st->target == DYN_NO_EXPR && st->local_id == local) ||
         (st->target < ir->expression_count && ir->expressions[st->target].kind == DYN_EXPR_NAME &&
          ir->expressions[st->target].integer == local))) return false;
    if (st->kind == DYN_STMT_FOR && (st->local_id == local || (st->for_index && st->local_id + 1 == local))) return false;
    if (!ssa_byte_count_unchanged(s, local, st->body_start, st->body_count, initializer, budget, depth + 1) ||
        !ssa_byte_count_unchanged(s, local, st->else_start, st->else_count, initializer, budget, depth + 1)) return false;
    if ((uint64_t)st->case_arm_start + st->case_arm_count > ir->case_arm_count) return false;
    for (uint32_t j = 0; j < st->case_arm_count; ++j) {
      if (!*budget) return false;
      --*budget; /* Empty case arms still consume traversal work. */
      const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + j];
      if (!ssa_byte_count_unchanged(s, local, arm->body_start, arm->body_count, initializer, budget, depth + 1)) return false;
    }
  }
  return true;
}
static bool ssa_byte_count_index(Ssa *s, DynExprId id, uint64_t index, uint64_t *source) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_INDEX || e->type != DYN_TYPE_U8 ||
      e->left >= ir->expression_count || e->right >= ir->expression_count) return false;
  const DynIrExpr *base = &ir->expressions[e->left], *at = &ir->expressions[e->right];
  if (base->kind != DYN_EXPR_NAME || at->kind != DYN_EXPR_NAME || at->integer != index ||
      !ssa_byte_count_private(s, base->integer) || !dyn_type_is_slice(base->type) ||
      base->type - DYN_TYPE_SLICE_BASE >= ir->slice_count ||
      ir->slices[base->type - DYN_TYPE_SLICE_BASE].element != DYN_TYPE_U8) return false;
  if (*source != UINT64_MAX && *source != base->integer) return false;
  *source = base->integer;
  return true;
}
static bool ssa_byte_count_predicate(Ssa *s, DynExprId id, uint64_t index, uint64_t byte_local,
                                     uint64_t *source, uint64_t *terms, unsigned *count, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count || depth > 4) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_BINARY) return false;
  if (e->op == DYN_OP_LOGICAL_OR)
    return ssa_byte_count_predicate(s, e->left, index, byte_local, source, terms, count, depth + 1) &&
           ssa_byte_count_predicate(s, e->right, index, byte_local, source, terms, count, depth + 1);
  if (*count == 3 || (e->op != DYN_OP_EQ && e->op != DYN_OP_NE && e->op != DYN_OP_LT && e->op != DYN_OP_GE) ||
      e->left >= ir->expression_count || e->right >= ir->expression_count) return false;
  const DynIrExpr *left = &ir->expressions[e->left], *right = &ir->expressions[e->right];
  if ((right->kind != DYN_EXPR_INT && right->kind != DYN_EXPR_CHAR) ||
      right->integer > UINT8_MAX || left->type != DYN_TYPE_U8) return false;
  if (!(left->kind == DYN_EXPR_NAME && byte_local != UINT64_MAX && left->integer == byte_local) &&
      !ssa_byte_count_index(s, e->left, index, source)) return false;
  *terms |= (right->integer | (uint64_t)(e->op == DYN_OP_LT || e->op == DYN_OP_GE) << 8 |
             (uint64_t)(e->op == DYN_OP_NE || e->op == DYN_OP_GE) << 9) << (10 * (*count)++);
  return true;
}
static bool ssa_byte_count(Ssa *s, const DynIrStmt *st) {
  if (s->ctx->no_float) return false; /* SIMD lowering */
  const DynIrProgram *ir = s->ir;
  if (!s->ctx->vectorize || s->ctx->a64 || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      s->defer_count || !st->for_range || st->for_reverse || st->for_inclusive || st->for_pointer ||
      (st->body_count != 1 && st->body_count != 2) ||
      (uint64_t)st->body_start + st->body_count > ir->child_count ||
      st->target >= ir->expression_count || st->expression >= ir->expression_count ||
      !ssa_byte_count_private(s, st->local_id)) return false;
  const DynIrExpr *start = &ir->expressions[st->target], *stop = &ir->expressions[st->expression];
  if (start->kind != DYN_EXPR_INT || start->integer || start->type != DYN_TYPE_USIZE || stop->type != DYN_TYPE_USIZE) return false;
  uint64_t source = UINT64_MAX, byte_local = UINT64_MAX;
  unsigned position = 0;
  if (st->body_count == 2) {
    const DynIrStmt *binding = &ir->statements[ir->children[st->body_start]];
    if (binding->kind != DYN_STMT_LOCAL || !ssa_byte_count_private(s, binding->local_id) ||
        !ssa_byte_count_index(s, binding->expression, st->local_id, &source)) return false;
    byte_local = binding->local_id; position = 1;
  }
  const DynIrStmt *condition = &ir->statements[ir->children[st->body_start + position]];
  if (condition->kind != DYN_STMT_IF || condition->else_count || condition->body_count != 1 ||
      condition->body_start >= ir->child_count) return false;
  uint64_t terms = 0; unsigned count = 0;
  if (!ssa_byte_count_predicate(s, condition->expression, st->local_id, byte_local, &source, &terms, &count, 0) ||
      source == UINT64_MAX) return false;
  const DynIrStmt *increment = &ir->statements[ir->children[condition->body_start]];
  if (increment->kind != DYN_STMT_ASSIGN || increment->expression >= ir->expression_count) return false;
  uint64_t accumulator = increment->local_id;
  if (increment->target != DYN_NO_EXPR) {
    if (increment->target >= ir->expression_count || ir->expressions[increment->target].kind != DYN_EXPR_NAME) return false;
    accumulator = ir->expressions[increment->target].integer;
  }
  if (!ssa_byte_count_private(s, accumulator)) return false;
  DynType type = ir->locals[accumulator].type;
  if (type != DYN_TYPE_U64 && type != DYN_TYPE_USIZE) return false;
  const DynIrExpr *one = &ir->expressions[increment->expression];
  if (increment->assignment_op == DYN_OP_NONE) {
    if (one->kind != DYN_EXPR_BINARY || one->op != DYN_OP_ADD ||
        one->left >= ir->expression_count || one->right >= ir->expression_count ||
        ir->expressions[one->left].kind != DYN_EXPR_NAME || ir->expressions[one->left].integer != accumulator) return false;
    one = &ir->expressions[one->right];
  } else if (increment->assignment_op != DYN_OP_ADD) return false;
  if (one->kind != DYN_EXPR_INT || one->integer != 1) return false;
  uint32_t source_local = (uint32_t)(source - s->f->local_start);
  int32_t length = ssa_read(s, 2 * source_local + 1, s->current, SC_INT), end;
  if (stop->kind == DYN_EXPR_LEN && stop->left < ir->expression_count &&
      ir->expressions[stop->left].kind == DYN_EXPR_NAME && ir->expressions[stop->left].integer == source) end = length;
  else if (stop->kind == DYN_EXPR_NAME && ssa_byte_count_private(s, stop->integer))
    end = ssa_read(s, 2 * (uint32_t)(stop->integer - s->f->local_start), s->current, SC_INT);
  else return false;
  if (ssa_resolve(s, end) != ssa_resolve(s, length)) {
    /* Independent provisional phis in an outer loop are not evidence of
       equality. Instead prove the source-level relation: this private slice
       was declared as p[0..n], and neither it nor n is ever assigned. */
    DynExprId initializer = DYN_NO_EXPR;
    uint32_t budget = 4096; /* Shared by both complete-function proofs. */
    if (stop->kind != DYN_EXPR_NAME ||
        !ssa_byte_count_unchanged(s, source, s->f->body_start, s->f->body_count, &initializer, &budget, 0) ||
        !ssa_byte_count_unchanged(s, stop->integer, s->f->body_start, s->f->body_count, NULL, &budget, 0) ||
        initializer >= ir->expression_count) return false;
    const DynIrExpr *slice = &ir->expressions[initializer];
    if (slice->kind != DYN_EXPR_SLICE || slice->integer >= ir->expression_count ||
        ir->expressions[slice->integer].kind != DYN_EXPR_NAME ||
        ir->expressions[slice->integer].integer != stop->integer ||
        (slice->right != DYN_NO_EXPR && (slice->right >= ir->expression_count ||
         ir->expressions[slice->right].kind != DYN_EXPR_INT || ir->expressions[slice->right].integer))) return false;
  }
  uint32_t local = (uint32_t)(accumulator - s->f->local_start);
  int32_t pointer = ssa_read(s, 2 * source_local, s->current, SC_INT);
  int32_t initial = ssa_read(s, 2 * local, s->current, SC_INT);
  uint32_t saved_origin = s->check_origin;
  if (increment->check_origin) s->check_origin = increment->check_origin;
  if (ir->expressions[increment->expression].check_origin) s->check_origin = ir->expressions[increment->expression].check_origin;
  int32_t result = ssa_emit(s, SO_BYTE_COUNT, SC_INT, pointer, length, initial, (int64_t)terms, count);
  s->check_origin = saved_origin;
  ssa_set_local(s, local, result, -1);
  ++s->vectorized;
  if (s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: vectorized byte predicate count (%u terms)\n", s->f->name, count);
  return true;
}
/* An index expression free of the loop variable and of memory. */
static bool ssa_axpy_pure(Ssa *s, DynExprId id, uint64_t index, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count || depth > 8) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->type != DYN_TYPE_USIZE) return false;
  if (e->kind == DYN_EXPR_INT) return true;
  if (e->kind == DYN_EXPR_NAME) return e->integer != index && ssa_byte_count_private(s, e->integer);
  if (e->kind == DYN_EXPR_LEN)
    return e->left < ir->expression_count && ir->expressions[e->left].kind == DYN_EXPR_NAME &&
           dyn_type_is_slice(ir->expressions[e->left].type) && ssa_byte_count_private(s, ir->expressions[e->left].integer);
  return e->kind == DYN_EXPR_BINARY && (e->op == DYN_OP_ADD || e->op == DYN_OP_SUB || e->op == DYN_OP_MUL) &&
         ssa_axpy_pure(s, e->left, index, depth + 1) && ssa_axpy_pure(s, e->right, index, depth + 1);
}
/* slice[offset + index] or slice[index]; offset is DYN_NO_EXPR for none. */
static bool ssa_axpy_element(Ssa *s, DynExprId id, uint64_t index, uint32_t *slice, DynExprId *offset, DynType *element) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_INDEX || e->left >= ir->expression_count || e->right >= ir->expression_count) return false;
  const DynIrExpr *base = &ir->expressions[e->left], *at = &ir->expressions[e->right];
  if (base->kind != DYN_EXPR_NAME || !dyn_type_is_slice(base->type) || !ssa_byte_count_private(s, base->integer)) return false;
  *slice = (uint32_t)(base->integer - s->f->local_start);
  *element = ir->slices[base->type - DYN_TYPE_SLICE_BASE].element;
  *offset = DYN_NO_EXPR;
  if (at->kind == DYN_EXPR_NAME) return at->integer == index;
  if (at->kind != DYN_EXPR_BINARY || at->op != DYN_OP_ADD || at->left >= ir->expression_count || at->right >= ir->expression_count) return false;
  const DynIrExpr *left = &ir->expressions[at->left], *right = &ir->expressions[at->right];
  if (right->kind == DYN_EXPR_NAME && right->integer == index) *offset = at->left;
  else if (left->kind == DYN_EXPR_NAME && left->integer == index) *offset = at->right;
  else return false;
  return ssa_axpy_pure(s, *offset, index, 0);
}
/* Branch to the scalar path when a <= b fails, unsigned. */
static void ssa_axpy_guard(Ssa *s, int32_t a, int32_t b, uint32_t scalar_path) {
  uint32_t next = ssa_block(s);
  ssa_branch(s, ssa_compare(s, a, b, CC_A), scalar_path, next);
  ssa_seal(s, next);
  s->current = next;
}
/* `for j in 0..n { c[p + j] += v * b[q + j] }`. Elements stay independent, so
   float results match the scalar loop bit for bit. An out-of-range index must
   still panic after the earlier writes, so the vector path runs only when the
   whole range is in bounds; every other case takes the ordinary loop. */
static bool ssa_axpy(Ssa *s, const DynIrStmt *st, unsigned depth) {
  if (s->ctx->no_float) return false; /* SIMD lowering */
  const DynIrProgram *ir = s->ir;
  if (s->scalar_loop == st || !s->ctx->vectorize || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      !st->for_range || st->for_reverse || st->for_inclusive || st->for_pointer || st->body_count != 1 ||
      st->body_start >= ir->child_count || st->target >= ir->expression_count ||
      st->expression >= ir->expression_count || !ssa_byte_count_private(s, st->local_id)) return false;
  const DynIrExpr *start = &ir->expressions[st->target];
  if (start->kind != DYN_EXPR_INT || start->integer || !ssa_axpy_pure(s, st->expression, st->local_id, 0)) return false;
  const DynIrStmt *assign = &ir->statements[ir->children[st->body_start]];
  if (assign->kind != DYN_STMT_ASSIGN || assign->target == DYN_NO_EXPR || assign->expression >= ir->expression_count ||
      (assign->assignment_op != DYN_OP_ADD && assign->assignment_op != DYN_OP_SUB)) return false;
  const DynIrExpr *product = &ir->expressions[assign->expression];
  if (product->kind != DYN_EXPR_BINARY || product->op != DYN_OP_MUL || product->left >= ir->expression_count ||
      product->right >= ir->expression_count) return false;
  DynExprId factor = product->left, source = product->right;
  if (ir->expressions[factor].kind != DYN_EXPR_NAME) { factor = product->right; source = product->left; }
  const DynIrExpr *scale = &ir->expressions[factor];
  if (scale->kind != DYN_EXPR_NAME || scale->integer == st->local_id || !ssa_byte_count_private(s, scale->integer)) return false;
  uint32_t destination, from;
  DynExprId destination_offset, source_offset;
  DynType type, other;
  if (!ssa_axpy_element(s, assign->target, st->local_id, &destination, &destination_offset, &type) ||
      !ssa_axpy_element(s, source, st->local_id, &from, &source_offset, &other) ||
      type != other || (type != DYN_TYPE_F64 && type != DYN_TYPE_F32) || scale->type != type) return false;
  unsigned bytes = type == DYN_TYPE_F64 ? 8 : 4;
  uint32_t scalar_path = ssa_block(s), join = ssa_block(s), factor_local = (uint32_t)(scale->integer - s->f->local_start);
  int32_t count = ssa_expr(s, st->expression, NULL, 0), zero = ssa_const(s, 0, SC_INT);
  int32_t p = destination_offset == DYN_NO_EXPR ? zero : ssa_expr(s, destination_offset, NULL, 0);
  int32_t q = source_offset == DYN_NO_EXPR ? zero : ssa_expr(s, source_offset, NULL, 0);
  int32_t destination_length = ssa_read(s, 2 * destination + 1, s->current, SC_INT);
  int32_t source_length = ssa_read(s, 2 * from + 1, s->current, SC_INT);
  ssa_axpy_guard(s, count, destination_length, scalar_path);
  ssa_axpy_guard(s, count, source_length, scalar_path);
  ssa_axpy_guard(s, p, ssa_emit(s, SO_SUB, SC_INT, destination_length, count, -1, 0, 0), scalar_path);
  ssa_axpy_guard(s, q, ssa_emit(s, SO_SUB, SC_INT, source_length, count, -1, 0, 0), scalar_path);
  int64_t word = SSA_MEM(64, 0, 0);
  int32_t frame = ssa_frame(s, ssa_reserve(s, 32, 8));
  int32_t size = ssa_const(s, bytes, SC_INT);
  ssa_store(s, frame, -1, 1, 0, word, ssa_emit(s, SO_ADD, SC_INT, ssa_read(s, 2 * destination, s->current, SC_INT),
                                               ssa_emit(s, SO_MUL, SC_INT, p, size, -1, 0, 0), -1, 0, 0));
  ssa_store(s, frame, -1, 1, 8, word, ssa_emit(s, SO_ADD, SC_INT, ssa_read(s, 2 * from, s->current, SC_INT),
                                               ssa_emit(s, SO_MUL, SC_INT, q, size, -1, 0, 0), -1, 0, 0));
  ssa_store(s, frame, -1, 1, 16, word, count);
  ssa_store(s, frame, -1, 1, 24, SSA_MEM(bytes * 8, 0, 1), ssa_read(s, 2 * factor_local, s->current, ssa_class(type)));
  ssa_emit(s, SO_AXPY, SC_NONE, frame, -1, -1, bytes, assign->assignment_op);
  ssa_jump(s, join);
  ssa_seal(s, scalar_path);
  s->current = scalar_path;
  const DynIrStmt *outer = s->scalar_loop;
  s->scalar_loop = st;
  ssa_statement_value(s, st, depth);
  s->scalar_loop = outer;
  if (s->failed) return true;
  if (s->current != UINT32_MAX) ssa_jump(s, join);
  ssa_seal(s, join);
  s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
  ++s->vectorized;
  if (s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: vectorized float element loop\n", s->f->name);
  return true;
}
/* `for x in xs { t += x }` and `t += x * x` over a slice of 32- or 64-bit
   integers. Squares stay 32-bit: SSE2 has no 64-bit lane multiply. */
static bool ssa_sum(Ssa *s, const DynIrStmt *st, unsigned depth) {
  if (s->ctx->no_float) return false; /* SIMD lowering */
  const DynIrProgram *ir = s->ir;
  if (s->scalar_loop == st || !s->ctx->vectorize || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      st->for_reverse || st->for_pointer || st->for_inclusive || st->for_index || st->body_count != 1 ||
      st->body_start >= ir->child_count || st->target >= ir->expression_count ||
      !ssa_byte_count_private(s, st->local_id)) return false;
  /* `for x in xs` reads every element; `for i in 0..n` reads xs[i] and takes
     the ordinary loop when n passes the end, which must panic. */
  bool indexed = st->for_range;
  uint32_t slice = UINT32_MAX;
  DynType element = DYN_TYPE_VOID;
  if (indexed) {
    const DynIrExpr *start = &ir->expressions[st->target];
    if (start->kind != DYN_EXPR_INT || start->integer || !ssa_axpy_pure(s, st->expression, st->local_id, 0)) return false;
  } else {
    if (!dyn_type_is_slice(ir->expressions[st->target].type)) return false;
    element = ir->slices[ir->expressions[st->target].type - DYN_TYPE_SLICE_BASE].element;
  }
  const DynIrStmt *add = &ir->statements[ir->children[st->body_start]];
  if (add->kind != DYN_STMT_ASSIGN || add->expression >= ir->expression_count) return false;
  uint64_t accumulator = add->local_id;
  if (add->target != DYN_NO_EXPR) {
    if (add->target >= ir->expression_count || ir->expressions[add->target].kind != DYN_EXPR_NAME) return false;
    accumulator = ir->expressions[add->target].integer;
  }
  if (accumulator == st->local_id || !ssa_byte_count_private(s, accumulator)) return false;
  DynExprId term_id = add->expression;
  const DynIrExpr *term = &ir->expressions[term_id];
  if (add->assignment_op == DYN_OP_NONE) {
    if (term->kind != DYN_EXPR_BINARY || term->op != DYN_OP_ADD || term->left >= ir->expression_count || term->right >= ir->expression_count ||
        ir->expressions[term->left].kind != DYN_EXPR_NAME || ir->expressions[term->left].integer != accumulator) return false;
    term_id = term->right;
    term = &ir->expressions[term_id];
  } else if (add->assignment_op != DYN_OP_ADD) return false;
  bool square = term->kind == DYN_EXPR_BINARY;
  DynExprId first = term_id, second = term_id;
  if (square) {
    if (term->op != DYN_OP_MUL || term->left >= ir->expression_count || term->right >= ir->expression_count) return false;
    first = term->left;
    second = term->right;
  }
  if (indexed) {
    uint32_t other;
    DynExprId offset, other_offset;
    DynType other_element;
    if (!ssa_axpy_element(s, first, st->local_id, &slice, &offset, &element) ||
        !ssa_axpy_element(s, second, st->local_id, &other, &other_offset, &other_element) ||
        slice != other || offset != DYN_NO_EXPR || other_offset != DYN_NO_EXPR) return false;
  } else {
    const DynIrExpr *left = &ir->expressions[first], *right = &ir->expressions[second];
    if (left->kind != DYN_EXPR_NAME || right->kind != DYN_EXPR_NAME || left->integer != st->local_id ||
        right->integer != st->local_id) return false;
  }
  if ((element != DYN_TYPE_I32 && element != DYN_TYPE_U32 && element != DYN_TYPE_I64 && element != DYN_TYPE_U64) ||
      ir->locals[accumulator].type != element) return false;
  unsigned bytes = element == DYN_TYPE_I32 || element == DYN_TYPE_U32 ? 4 : 8;
  if (square && bytes == 8) return false;
  bool sign = element == DYN_TYPE_I32 || element == DYN_TYPE_I64;
  uint32_t local = (uint32_t)(accumulator - s->f->local_start);
  int64_t flags = (square ? 1 : 0) | (sign ? 2 : 0);
  if (!indexed) {
    int32_t length = -1, data = ssa_expr(s, st->target, &length, 0);
    if (s->failed || length < 0) return false;
    int32_t initial = ssa_read(s, 2 * local, s->current, SC_INT);
    ssa_set_local(s, local, ssa_emit(s, SO_SUM, SC_INT, data, length, initial, bytes, flags), -1);
  } else {
    uint32_t scalar_path = ssa_block(s), join = ssa_block(s);
    int32_t count = ssa_expr(s, st->expression, NULL, 0);
    ssa_axpy_guard(s, count, ssa_read(s, 2 * slice + 1, s->current, SC_INT), scalar_path);
    int32_t initial = ssa_read(s, 2 * local, s->current, SC_INT);
    ssa_set_local(s, local, ssa_emit(s, SO_SUM, SC_INT, ssa_read(s, 2 * slice, s->current, SC_INT), count, initial, bytes, flags), -1);
    ssa_jump(s, join);
    ssa_seal(s, scalar_path);
    s->current = scalar_path;
    const DynIrStmt *outer = s->scalar_loop;
    s->scalar_loop = st;
    ssa_statement_value(s, st, depth);
    s->scalar_loop = outer;
    if (s->failed) return true;
    if (s->current != UINT32_MAX) ssa_jump(s, join);
    ssa_seal(s, join);
    s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
  }
  ++s->vectorized;
  if (s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: vectorized slice sum\n", s->f->name);
  return true;
}
/* `for i in 0..n { d[i] = s[i] }` over scalar elements, as mem.copy has it:
   one SO_COPYN when n fits both slices; otherwise the ordinary loop, whose
   checks then fail at the same index. */
/* ---- Short counted loops ----

   `for j in 0..n` where n is one of a few small constants, such as the
   continuation count of a UTF-8 decoder (0 to 3, chosen by branches), runs
   as up to SSA_SHORT_TRIPS guarded copies of its body: test `k < n`, run the
   body with j = k, and go on to k + 1. A loop that may run SSA_SHORT_TRIPS
   times has no backedge, counter or exit test after its last copy. The body
   must be small and leave only by falling off its end. */
enum { SSA_SHORT_TRIPS = 4, SSA_SHORT_STATEMENTS = 8 };
/* The largest value v can hold: a constant, or a phi of such values. */
static bool ssa_largest_constant(Ssa *s, int32_t v, uint64_t *largest, unsigned depth) {
  v = ssa_resolve(s, v);
  if (v < 0 || depth > 4) return false;
  const SsaValue *x = &s->values[v];
  if (x->op == SO_CONST && x->cls == SC_INT) { *largest = (uint64_t)x->aux; return true; }
  if (x->op != SO_PHI || !x->count) return false;
  uint64_t best = 0;
  for (uint32_t i = 0; i < x->count; ++i) {
    int32_t op = ssa_resolve(s, (int32_t)s->lists[x->list + i]);
    uint64_t m;
    if (op == v) continue;
    if (!ssa_largest_constant(s, op, &m, depth + 1)) return false;
    if (m > best) best = m;
  }
  *largest = best;
  return true;
}
/* Whether statements only compute and branch: no transfer or defer,
   counting them into *budget. When allow_loops is true (small constant
   unroll), inner loops are permitted provided no break/continue targets
   outer_loop. */
static bool ssa_short_body(const DynIrProgram *ir, uint32_t start, uint32_t count, unsigned *budget, unsigned depth,
                           bool allow_loops, uint32_t outer_loop) {
  if (depth > 8 || (uint64_t)start + count > ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count || !*budget) return false;
    --*budget;
    const DynIrStmt *st = &ir->statements[id];
    if (st->kind == DYN_STMT_LOCAL || st->kind == DYN_STMT_ASSIGN || st->kind == DYN_STMT_EXPR) continue;
    if (st->kind == DYN_STMT_IF) {
      if (!ssa_short_body(ir, st->body_start, st->body_count, budget, depth + 1, allow_loops, outer_loop) ||
          !ssa_short_body(ir, st->else_start, st->else_count, budget, depth + 1, allow_loops, outer_loop))
        return false;
      continue;
    }
    if (allow_loops && st->kind == DYN_STMT_FOR) {
      if (!ssa_short_body(ir, st->body_start, st->body_count, budget, depth + 1, allow_loops, outer_loop))
        return false;
      continue;
    }
    if (allow_loops && (st->kind == DYN_STMT_BREAK || st->kind == DYN_STMT_CONTINUE) &&
        st->target_loop_id != outer_loop)
      continue;
    return false;
  }
  return true;
}
static bool ssa_pass_on(const char *name);
static bool ssa_short_loop(Ssa *s, const DynIrStmt *st, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (s->ctx->debug_mode || !ssa_pass_on("short_loops") || !st->for_range || st->for_reverse || st->for_inclusive || st->for_pointer ||
      st->target >= ir->expression_count || st->expression >= ir->expression_count) return false;
  const DynIrExpr *start = &ir->expressions[st->target], *end = &ir->expressions[st->expression];
  if (start->kind != DYN_EXPR_INT || start->integer || signed_scalar(storage_type(ir, start->type)))
    return false;
  bool const_end = end->kind == DYN_EXPR_INT;
  if (!const_end && end->kind != DYN_EXPR_NAME) return false;
  if (const_end && (end->integer == 0 || end->integer > 4 || (depth > 0 && st->body_count <= 1))) return false;
  unsigned budget = const_end ? 48 : SSA_SHORT_STATEMENTS;
  if (!ssa_short_body(ir, st->body_start, st->body_count, &budget, 0, const_end, st->loop_id))
    return false;
  uint32_t binding = UINT32_MAX;
  if (st->local_id != UINT32_MAX && !ssa_local_index(s, st->local_id, &binding)) return false;
  if (const_end) {
    uint64_t trips = end->integer;
    for (uint64_t k = 0; k < trips && s->current != UINT32_MAX; ++k) {
      int32_t value = ssa_const(s, (int64_t)k, SC_INT);
      if (binding != UINT32_MAX) ssa_set_local(s, binding, value, -1);
      ssa_statements(s, st->body_start, st->body_count, depth + 1);
    }
    if (s->ctx->optimization_remarks)
      fprintf(stderr, "remark: %s: unrolled a %llu-trip constant loop\n", s->f->name, (unsigned long long)trips);
    return true;
  }
  /* Reading a local emits nothing, so declining here costs nothing. */
  int32_t stop = ssa_expr(s, st->expression, NULL, 0);
  uint64_t largest;
  if (s->failed || !ssa_largest_constant(s, stop, &largest, 0) || largest > SSA_SHORT_TRIPS) return false;
  uint32_t exit = ssa_block(s);
  if (s->failed) return true;
  for (uint64_t k = 0; k < largest && s->current != UINT32_MAX; ++k) {
    uint32_t body = ssa_block(s);
    if (s->failed) return true;
    int32_t value = ssa_const(s, k, SC_INT);
    ssa_branch(s, ssa_compare(s, value, stop, CC_AE), exit, body);
    ssa_seal(s, body);
    s->current = body;
    if (binding != UINT32_MAX) ssa_set_local(s, binding, value, -1);
    ssa_statements(s, st->body_start, st->body_count, depth + 1);
  }
  ssa_jump(s, exit);
  ssa_seal(s, exit);
  s->current = s->blocks[exit].preds.count ? exit : UINT32_MAX;
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: ran a loop of at most %llu trips as straight-line code\n", s->f->name, (unsigned long long)largest);
  return true;
}
static bool ssa_copy_loop(Ssa *s, const DynIrStmt *st, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  BackendContext *ctx = s->ctx;
  if (s->scalar_loop == st || !ctx->byte_fill || ctx->a64 || ctx->rv64 || ctx->rv32 || ctx->t32 ||
      !st->for_range || st->for_reverse || st->for_inclusive || st->for_pointer || st->body_count != 1 ||
      st->body_start >= ir->child_count || st->target >= ir->expression_count ||
      st->expression >= ir->expression_count || !ssa_byte_count_private(s, st->local_id)) return false;
  const DynIrExpr *start = &ir->expressions[st->target];
  if (start->kind != DYN_EXPR_INT || start->integer || !ssa_axpy_pure(s, st->expression, st->local_id, 0)) return false;
  const DynIrStmt *assign = &ir->statements[ir->children[st->body_start]];
  if (assign->kind != DYN_STMT_ASSIGN || assign->assignment_op != DYN_OP_NONE || assign->target == DYN_NO_EXPR ||
      assign->expression >= ir->expression_count) return false;
  uint32_t destination, source;
  DynExprId destination_offset, source_offset;
  DynType element, source_element;
  if (!ssa_axpy_element(s, assign->target, st->local_id, &destination, &destination_offset, &element) ||
      !ssa_axpy_element(s, assign->expression, st->local_id, &source, &source_offset, &source_element) ||
      destination_offset != DYN_NO_EXPR || source_offset != DYN_NO_EXPR || destination == source ||
      element != source_element || !scalar(ir, element) || ir->expressions[assign->expression].type != element)
    return false;
  uint32_t size, alignment;
  if (!layout(ir, element, &size, &alignment, 0) || !size || size > 8) return false;
  uint32_t scalar_path = ssa_block(s), join = ssa_block(s);
  if (s->failed) return true;
  int32_t count = ssa_expr(s, st->expression, NULL, 0);
  ssa_axpy_guard(s, count, ssa_read(s, 2 * destination + 1, s->current, SC_INT), scalar_path);
  ssa_axpy_guard(s, count, ssa_read(s, 2 * source + 1, s->current, SC_INT), scalar_path);
  int32_t bytes = size == 1 ? count : ssa_emit(s, SO_MUL, SC_INT, count, ssa_const(s, size, SC_INT), -1, 0, 0);
  ssa_emit(s, SO_COPYN, SC_NONE, ssa_read(s, 2 * destination, s->current, SC_INT),
           ssa_read(s, 2 * source, s->current, SC_INT), bytes, 0, 0);
  ssa_jump(s, join);
  ssa_seal(s, scalar_path);
  s->current = scalar_path;
  const DynIrStmt *outer = s->scalar_loop;
  s->scalar_loop = st;
  ssa_statement_value(s, st, depth);
  s->scalar_loop = outer;
  if (s->failed) return true;
  if (s->current != UINT32_MAX) ssa_jump(s, join);
  ssa_seal(s, join);
  s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
  if (ctx->optimization_remarks) fprintf(stderr, "remark: %s: element copy loop became one copy\n", s->f->name);
  return true;
}
static bool ssa_vector(Ssa *s, const DynIrStmt *st) {
  if (s->ctx->no_float) return false; /* SIMD lowering */
  const DynIrProgram *ir = s->ir;
  if (!s->ctx->vectorize || !st->for_range || st->for_reverse || st->for_inclusive || st->for_pointer ||
      st->body_count != 1 || st->body_start >= ir->child_count || st->target >= ir->expression_count ||
      st->expression >= ir->expression_count) return false;
  const DynIrExpr *start = &ir->expressions[st->target], *stop = &ir->expressions[st->expression];
  if (start->kind != DYN_EXPR_INT || start->integer != 0 || stop->kind != DYN_EXPR_INT || stop->integer > UINT32_MAX) return false;
  uint32_t sid = ir->children[st->body_start];
  if (sid >= ir->statement_count) return false;
  const DynIrStmt *assign = &ir->statements[sid];
  if (assign->kind != DYN_STMT_ASSIGN || assign->assignment_op != DYN_OP_NONE || assign->expression >= ir->expression_count) return false;
  const DynIrExpr *op = &ir->expressions[assign->expression];
  if (op->kind != DYN_EXPR_BINARY ||
      !((op->wrap && (op->op == DYN_OP_ADD || op->op == DYN_OP_SUB)) ||
        op->op == DYN_OP_BIT_AND || op->op == DYN_OP_BIT_OR || op->op == DYN_OP_BIT_XOR)) return false;
  uint32_t dest, left, right; DynType type, lt, rt; uint64_t dn, ln, rn;
  if (!ssa_vector_array(s, assign->target, st->local_id, &dest, &type, &dn) ||
      !ssa_vector_array(s, op->left, st->local_id, &left, &lt, &ln) ||
      !ssa_vector_array(s, op->right, st->local_id, &right, &rt, &rn) ||
      type != lt || type != rt || op->type != type) return false;
  unsigned bytes = type == DYN_TYPE_U64 || type == DYN_TYPE_I64 ? 8 : 4, lanes = 16 / bytes;
  uint64_t n = stop->integer;
  if (n < lanes || n > dn || n > ln || n > rn ||
      s->alias[dest] >= 0 || s->alias[left] >= 0 || s->alias[right] >= 0) return false;
  ssa_emit(s, SO_VECTOR, SC_NONE, ssa_frame(s, s->local_offset[dest]), ssa_frame(s, s->local_offset[left]),
           ssa_frame(s, s->local_offset[right]), (int64_t)(n / lanes * lanes), op->op | bytes << 8);
  for (uint64_t i = n / lanes * lanes; i < n; ++i) {
    int64_t memory = ssa_memory_type(ir, type);
    int32_t a = ssa_load(s, ssa_frame(s, s->local_offset[left]), -1, 1, (int64_t)i * bytes, memory);
    int32_t b = ssa_load(s, ssa_frame(s, s->local_offset[right]), -1, 1, (int64_t)i * bytes, memory);
    ssa_store(s, ssa_frame(s, s->local_offset[dest]), -1, 1, (int64_t)i * bytes, memory, ssa_binary(s, op, a, b));
  }
  ++s->vectorized;
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: vectorized %llu integer elements (%u lanes, scalar tail %llu)\n",
            s->f->name, (unsigned long long)n, lanes, (unsigned long long)(n % lanes));
  return true;
}
/* Elementwise binary slice loop: `for i in 0..n { dst[i] = lhs[i] op rhs[i] }`
   for u32/i32/u64/i64 (#wrapping +/-, &, |, ^) and f32/f64 (+, -, *).
   Guards bounds and falls back to the ordinary loop on out-of-bounds. */
static bool ssa_vector_slice(Ssa *s, const DynIrStmt *st, unsigned depth) {
  if (s->ctx->no_float) return false;
  const DynIrProgram *ir = s->ir;
  if (s->scalar_loop == st || !s->ctx->vectorize || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      !st->for_range || st->for_reverse || st->for_inclusive || st->for_pointer || st->body_count != 1 ||
      st->body_start >= ir->child_count || st->target >= ir->expression_count ||
      st->expression >= ir->expression_count || !ssa_byte_count_private(s, st->local_id)) return false;
  const DynIrExpr *start = &ir->expressions[st->target];
  if (start->kind != DYN_EXPR_INT || start->integer || !ssa_axpy_pure(s, st->expression, st->local_id, 0)) return false;
  const DynIrStmt *assign = &ir->statements[ir->children[st->body_start]];
  if (assign->kind != DYN_STMT_ASSIGN || assign->assignment_op != DYN_OP_NONE ||
      assign->target == DYN_NO_EXPR || assign->expression >= ir->expression_count) return false;
  const DynIrExpr *op = &ir->expressions[assign->expression];
  if (op->kind != DYN_EXPR_BINARY || op->left >= ir->expression_count || op->right >= ir->expression_count) return false;
  uint32_t dst_sl, lhs_sl, rhs_sl;
  DynExprId dst_off, lhs_off, rhs_off;
  DynType type, lt, rt;
  if (!ssa_axpy_element(s, assign->target, st->local_id, &dst_sl, &dst_off, &type) ||
      !ssa_axpy_element(s, op->left, st->local_id, &lhs_sl, &lhs_off, &lt) ||
      !ssa_axpy_element(s, op->right, st->local_id, &rhs_sl, &rhs_off, &rt) ||
      type != lt || type != rt || op->type != type) return false;
  bool is_flt = (type == DYN_TYPE_F32 || type == DYN_TYPE_F64);
  bool is_int = (type == DYN_TYPE_U32 || type == DYN_TYPE_I32 || type == DYN_TYPE_U64 || type == DYN_TYPE_I64);
  if (is_flt) {
    if (op->op != DYN_OP_ADD && op->op != DYN_OP_SUB && op->op != DYN_OP_MUL) return false;
  } else if (is_int) {
    if (!((op->wrap && (op->op == DYN_OP_ADD || op->op == DYN_OP_SUB)) ||
          op->op == DYN_OP_BIT_AND || op->op == DYN_OP_BIT_OR || op->op == DYN_OP_BIT_XOR)) return false;
  } else {
    return false;
  }
  unsigned bytes = (type == DYN_TYPE_U64 || type == DYN_TYPE_I64 || type == DYN_TYPE_F64) ? 8 : 4;
  uint32_t scalar_path = ssa_block(s), join = ssa_block(s);
  int32_t count = ssa_expr(s, st->expression, NULL, 0), zero = ssa_const(s, 0, SC_INT);
  int32_t pd = dst_off == DYN_NO_EXPR ? zero : ssa_expr(s, dst_off, NULL, 0);
  int32_t pl = lhs_off == DYN_NO_EXPR ? zero : ssa_expr(s, lhs_off, NULL, 0);
  int32_t pr = rhs_off == DYN_NO_EXPR ? zero : ssa_expr(s, rhs_off, NULL, 0);
  int32_t dlen = ssa_read(s, 2 * dst_sl + 1, s->current, SC_INT);
  int32_t llen = ssa_read(s, 2 * lhs_sl + 1, s->current, SC_INT);
  int32_t rlen = ssa_read(s, 2 * rhs_sl + 1, s->current, SC_INT);
  ssa_axpy_guard(s, count, dlen, scalar_path);
  ssa_axpy_guard(s, count, llen, scalar_path);
  ssa_axpy_guard(s, count, rlen, scalar_path);
  if (dst_off != DYN_NO_EXPR) ssa_axpy_guard(s, pd, ssa_emit(s, SO_SUB, SC_INT, dlen, count, -1, 0, 0), scalar_path);
  if (lhs_off != DYN_NO_EXPR) ssa_axpy_guard(s, pl, ssa_emit(s, SO_SUB, SC_INT, llen, count, -1, 0, 0), scalar_path);
  if (rhs_off != DYN_NO_EXPR) ssa_axpy_guard(s, pr, ssa_emit(s, SO_SUB, SC_INT, rlen, count, -1, 0, 0), scalar_path);
  int64_t word = SSA_MEM(64, 0, 0);
  int32_t frame = ssa_frame(s, ssa_reserve(s, 32, 8));
  int32_t size = ssa_const(s, bytes, SC_INT);
  int32_t dptr = ssa_read(s, 2 * dst_sl, s->current, SC_INT);
  int32_t lptr = ssa_read(s, 2 * lhs_sl, s->current, SC_INT);
  int32_t rptr = ssa_read(s, 2 * rhs_sl, s->current, SC_INT);
  if (dst_off != DYN_NO_EXPR) dptr = ssa_emit(s, SO_ADD, SC_INT, dptr, ssa_emit(s, SO_MUL, SC_INT, pd, size, -1, 0, 0), -1, 0, 0);
  if (lhs_off != DYN_NO_EXPR) lptr = ssa_emit(s, SO_ADD, SC_INT, lptr, ssa_emit(s, SO_MUL, SC_INT, pl, size, -1, 0, 0), -1, 0, 0);
  if (rhs_off != DYN_NO_EXPR) rptr = ssa_emit(s, SO_ADD, SC_INT, rptr, ssa_emit(s, SO_MUL, SC_INT, pr, size, -1, 0, 0), -1, 0, 0);
  ssa_store(s, frame, -1, 1, 0, word, dptr);
  ssa_store(s, frame, -1, 1, 8, word, lptr);
  ssa_store(s, frame, -1, 1, 16, word, rptr);
  ssa_store(s, frame, -1, 1, 24, word, count);
  ssa_emit(s, SO_SVECTOR, SC_NONE, frame, -1, -1, bytes | (is_flt ? 16 : 0), op->op);
  ssa_jump(s, join);
  ssa_seal(s, scalar_path);
  s->current = scalar_path;
  const DynIrStmt *outer = s->scalar_loop;
  s->scalar_loop = st;
  ssa_statement_value(s, st, depth);
  s->scalar_loop = outer;
  if (s->failed) return true;
  if (s->current != UINT32_MAX) ssa_jump(s, join);
  ssa_seal(s, join);
  s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
  ++s->vectorized;
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: vectorized slice element loop (%u lanes)\n", s->f->name, 16 / bytes);
  return true;
}
/* The value a case pattern matches, as the subject compares it. */
static bool ssa_pattern_range(Ssa *s, const DynIrPattern *p, DynType type, bool any, uint64_t *first, uint64_t *last) {
  const DynIrProgram *ir = s->ir;
  *first = p->first; *last = p->last;
  if (p->is_enum) {
    if (!dyn_type_is_enum(type) || p->variant >= ir->variant_count) return false;
    *first = *last = ir->variants[p->variant].tag;
    unsigned bits = integer_bits(storage_type(ir, type));
    if (signed_scalar(storage_type(ir, type)) && bits < 64 && (*first >> (bits - 1) & 1)) *first = *last = *first | (UINT64_MAX << bits);
  } else if (p->is_type) { if (!any) return false; *first = *last = p->type; }
  return true;
}
/* An arm's binding and statements, then the jump past the case. */
static void ssa_case_body(Ssa *s, const DynIrCaseArm *arm, int32_t pointer, uint32_t done, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (s->ctx->profile_arm) ssa_profile_count(s, s->ctx->profile_arm[arm - ir->case_arms]);
  if (arm->profile_cold && s->current != UINT32_MAX) s->blocks[s->current].profile_cold = true;
  if (arm->local_id != UINT32_MAX) {
    uint32_t binding;
    if (!arm->pattern_count || !ssa_local_index(s, arm->local_id, &binding)) { SSA_GIVE_UP(s); return; }
    const DynIrPattern *pattern = &ir->patterns[arm->pattern_start];
    if (!pattern->is_type && !pattern->is_enum) { SSA_GIVE_UP(s); return; }
    DynType bound = ir->locals[arm->local_id].type;
    if (arm->pointer_binding) ssa_set_local(s, binding, pointer, -1);
    else if (value_type(ir, bound)) {
      int32_t second = -1, value = ssa_load_value(s, pointer, bound, &second);
      ssa_set_local(s, binding, value, second);
    } else {
      if (!ssa_in_memory(s, binding)) { SSA_GIVE_UP(s); return; }
      ssa_store_value(s, ssa_local_address(s, binding), bound, pointer, -1);
    }
  }
  ssa_statements(s, arm->body_start, arm->body_count, depth + 1);
  ssa_jump(s, done);
}
/* Dense single-value cases dispatch through a jump table: at least four
   values spanning at most four slots per value. Earlier arms win, as in the
   compare chain. Returns false when the case does not qualify. */
/* Valid enum values always match an exhaustive case; reaching the fallback
   means storage was written through an unchecked path such as foreign code. */
static void ssa_case_invalid_tag(Ssa *s, DynType type) {
  if (!dyn_type_is_enum(type)) return;
  int32_t zero = ssa_const(s, 0, SC_INT);
  ssa_check(s, zero, zero, CC_NE, GUARD_ENUM_TAG);
}
static bool ssa_case_table(Ssa *s, const DynIrStmt *st, DynType type, bool any, int32_t subject, int32_t pointer,
                           uint32_t done, unsigned depth) {
  /* ILP32 uses the ordered pair-comparison chain, including dense cases. */
  if (s->ctx->rv32 || s->ctx->t32) return false;
  if (any && s->ctx->case_arm_live) return false;
  const DynIrProgram *ir = s->ir;
  uint32_t values = 0, wildcard = UINT32_MAX;
  int64_t minimum = INT64_MAX, maximum = INT64_MIN;
  for (uint32_t i = 0; i < st->case_arm_count && wildcard == UINT32_MAX; ++i) {
    const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
    if (arm->wildcard) { if (arm->pattern_count) return false; wildcard = i; break; }
    for (uint32_t j = 0; j < arm->pattern_count; ++j) {
      uint64_t first, last;
      if (!ssa_pattern_range(s, &ir->patterns[arm->pattern_start + j], type, any, &first, &last) || first != last) return false;
      if ((int64_t)first < minimum) minimum = (int64_t)first;
      if ((int64_t)first > maximum) maximum = (int64_t)first;
      ++values;
    }
  }
  if (values < 4 || (uint64_t)maximum - (uint64_t)minimum >= 4096 || (uint64_t)maximum - (uint64_t)minimum + 1 > 4 * (uint64_t)values) return false;
  uint32_t entries = (uint32_t)((uint64_t)maximum - (uint64_t)minimum + 1);
  uint32_t *bodies = ssa_temp(s, (st->case_arm_count + 1) * sizeof(uint32_t)), *targets = ssa_temp(s, entries * sizeof(uint32_t));
  if (!bodies || !targets) return true;
  for (uint32_t i = 0; i < st->case_arm_count; ++i) bodies[i] = ssa_block(s);
  uint32_t fallback = wildcard != UINT32_MAX ? bodies[wildcard] : ssa_block(s);
  for (uint32_t k = 0; k < entries; ++k) targets[k] = fallback;
  uint32_t last_arm = wildcard != UINT32_MAX ? wildcard : st->case_arm_count;
  for (uint32_t i = last_arm; i-- > 0;) {
    const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
    for (uint32_t j = arm->pattern_count; j-- > 0;) {
      uint64_t first, last;
      ssa_pattern_range(s, &ir->patterns[arm->pattern_start + j], type, any, &first, &last);
      targets[first - (uint64_t)minimum] = bodies[i];
    }
  }
  int32_t *items = ssa_temp(s, (3 + entries) * sizeof(int32_t));
  if (!items) return true;
  items[0] = (int32_t)(uint32_t)(uint64_t)minimum; items[1] = (int32_t)entries; items[2] = (int32_t)fallback;
  for (uint32_t k = 0; k < entries; ++k) items[3 + k] = (int32_t)targets[k];
  uint32_t from = s->current;
  SsaBlock *b = &s->blocks[from];
  b->kind = SB_SWITCH; b->control = subject;
  b->table = ssa_list(s, items, 3 + entries) ;
  /* lists[table]: low half of the minimum, then [table+1] entries; keep the
     full 64-bit minimum in aux of a constant control offset. */
  b->control2 = ssa_value(s, from, SO_CONST, SC_INT, -1, -1, -1, minimum, 0);
  /* One predecessor edge per distinct target. */
  for (uint32_t i = 0; i <= st->case_arm_count; ++i) {
    uint32_t target = i < st->case_arm_count ? bodies[i] : fallback;
    if (i == st->case_arm_count && wildcard != UINT32_MAX) break;
    bool used = target == fallback;
    for (uint32_t k = 0; k < entries && !used; ++k) used = targets[k] == target;
    if (used) ssa_push(s, &s->blocks[target].preds, from);
  }
  s->current = UINT32_MAX;
  for (uint32_t i = 0; i < st->case_arm_count && !s->unsupported; ++i) {
    ssa_seal(s, bodies[i]);
    if (!s->blocks[bodies[i]].preds.count) continue;
    s->current = bodies[i];
    ssa_case_body(s, &ir->case_arms[st->case_arm_start + i], pointer, done, depth);
  }
  if (wildcard == UINT32_MAX) {
    ssa_seal(s, fallback);
    s->current = fallback;
    ssa_case_invalid_tag(s, type);
    ssa_emit(s, SO_TRAP, SC_NONE, -1, -1, -1, 0, 0);
    s->blocks[fallback].kind = SB_EXIT;
  }
  s->current = UINT32_MAX;
  ssa_seal(s, done);
  s->current = s->blocks[done].preds.count ? done : UINT32_MAX;
  return true;
}
/* Whether every return path of direct callee `fn_id` produces an enum of the
   exact same variant tag (e.g. a parser error helper that always executes
   `fail .Syntax`, or a wrapper calling `try failure_at(...)`). */
static bool ssa_enum_variant_tag(const DynIrProgram *ir, DynType type, uint64_t variant_id, uint64_t *out_tag) {
  if (!dyn_type_is_enum(type) || type - DYN_TYPE_ENUM_BASE >= ir->enum_count || variant_id >= ir->variant_count)
    return false;
  const DynIrEnum *en = &ir->enums[type - DYN_TYPE_ENUM_BASE];
  uint64_t tag = ir->variants[variant_id].tag;
  unsigned bits = integer_bits(en->tag_type);
  if (bits < 64) {
    tag &= (UINT64_C(1) << bits) - 1;
    if (signed_scalar(en->tag_type) && (tag >> (bits - 1) & 1)) tag |= UINT64_MAX << bits;
  }
  *out_tag = tag;
  return true;
}
static bool ssa_fn_const_enum_tag_d(const DynIrProgram *ir, uint32_t fn_id, uint64_t *out_tag, unsigned fn_depth);
static bool ssa_stmts_const_enum_tag(const DynIrProgram *ir, uint32_t start, uint32_t count, DynType type,
                                     uint64_t *tag, bool *has_tag, bool *all_return, unsigned depth,
                                     unsigned fn_depth, unsigned *budget) {
  *all_return = false;
  if (depth > 24 || (uint64_t)start + count > ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (!*budget) return false;
    --*budget;
    uint32_t sid = ir->children[start + i];
    if (sid >= ir->statement_count) return false;
    const DynIrStmt *s = &ir->statements[sid];
    if (s->kind == DYN_STMT_RETURN) {
      if (s->expression >= ir->expression_count) return false;
      const DynIrExpr *e = &ir->expressions[s->expression];
      uint64_t vtag = 0;
      if (e->kind != DYN_EXPR_ENUM || e->type != type || !ssa_enum_variant_tag(ir, type, e->integer, &vtag))
        return false;
      if (!*has_tag) { *tag = vtag; *has_tag = true; }
      else if (*tag != vtag) return false;
      *all_return = true;
      return true;
    }
    if (s->kind == DYN_STMT_IF) {
      bool bret = false, eret = false;
      if (!ssa_stmts_const_enum_tag(ir, s->body_start, s->body_count, type, tag, has_tag, &bret, depth + 1, fn_depth, budget))
        return false;
      if (s->else_count &&
          !ssa_stmts_const_enum_tag(ir, s->else_start, s->else_count, type, tag, has_tag, &eret, depth + 1, fn_depth, budget))
        return false;
      if (bret && s->else_count && eret) { *all_return = true; return true; }
    } else if (s->kind == DYN_STMT_CASE) {
      if ((uint64_t)s->case_arm_start + s->case_arm_count > ir->case_arm_count) return false;
      uint64_t known_arm_tag = 0;
      bool has_known_arm = false;
      DynType subj_type = DYN_TYPE_VOID;
      if (fn_depth < 4 && s->expression < ir->expression_count &&
          ir->expressions[s->expression].kind == DYN_EXPR_CALL &&
          dyn_type_is_enum(ir->expressions[s->expression].type) &&
          ir->expressions[s->expression].integer < ir->function_count) {
        subj_type = ir->expressions[s->expression].type;
        has_known_arm = ssa_fn_const_enum_tag_d(ir, (uint32_t)ir->expressions[s->expression].integer, &known_arm_tag, fn_depth + 1);
      }
      bool every_ret = s->case_arm_count > 0, has_wild = false, matched_known = false;
      for (uint32_t a = 0; a < s->case_arm_count; ++a) {
        const DynIrCaseArm *arm = &ir->case_arms[s->case_arm_start + a];
        if (has_known_arm) {
          bool matches = arm->wildcard;
          for (uint32_t p = 0; p < arm->pattern_count && !matches; ++p) {
            const DynIrPattern *pat = &ir->patterns[arm->pattern_start + p];
            uint64_t ptag = 0;
            if (pat->is_enum && ssa_enum_variant_tag(ir, subj_type, pat->variant, &ptag) && ptag == known_arm_tag)
              matches = true;
          }
          if (!matches) continue;
          matched_known = true;
          bool aret = false;
          if (!ssa_stmts_const_enum_tag(ir, arm->body_start, arm->body_count, type, tag, has_tag, &aret, depth + 1, fn_depth, budget))
            return false;
          if (aret) { *all_return = true; return true; }
          every_ret = false;
          break;
        }
        if (arm->wildcard) has_wild = true;
        bool aret = false;
        if (!ssa_stmts_const_enum_tag(ir, arm->body_start, arm->body_count, type, tag, has_tag, &aret, depth + 1, fn_depth, budget))
          return false;
        if (!aret) every_ret = false;
      }
      if (has_known_arm && !matched_known) return false;
      if (!has_known_arm && every_ret && has_wild) { *all_return = true; return true; }
    } else if (s->kind == DYN_STMT_FOR) {
      bool lret = false;
      if (!ssa_stmts_const_enum_tag(ir, s->body_start, s->body_count, type, tag, has_tag, &lret, depth + 1, fn_depth, budget))
        return false;
    } else if (s->kind != DYN_STMT_LOCAL && s->kind != DYN_STMT_ASSIGN && s->kind != DYN_STMT_EXPR &&
               s->kind != DYN_STMT_BREAK && s->kind != DYN_STMT_CONTINUE && s->kind != DYN_STMT_ASSERT &&
               s->kind != DYN_STMT_DEFER && s->kind != DYN_STMT_ERRDEFER && s->kind != DYN_STMT_PANIC) {
      return false;
    }
  }
  return true;
}
static bool ssa_fn_const_enum_tag_d(const DynIrProgram *ir, uint32_t fn_id, uint64_t *out_tag, unsigned fn_depth) {
  if (fn_id >= ir->function_count || fn_depth > 4) return false;
  const DynIrFunction *f = &ir->functions[fn_id];
  if (f->foreign || f->generic || f->variadic || !f->body_count || !dyn_type_is_enum(f->return_type)) return false;
  uint64_t tag = 0;
  bool has_tag = false, all_return = false;
  unsigned budget = 64;
  if (!ssa_stmts_const_enum_tag(ir, f->body_start, f->body_count, f->return_type, &tag, &has_tag, &all_return, 0, fn_depth, &budget))
    return false;
  if (!has_tag || !all_return) return false;
  *out_tag = tag;
  return true;
}
/* case: arms test their patterns in order; each pattern is a value or an
   inclusive range, compared signed or unsigned like the subject. Payload
   enums match on a snapshot of the value unless an arm binds a pointer. */
static void ssa_case(Ssa *s, const DynIrStmt *st, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (st->expression >= ir->expression_count) { SSA_GIVE_UP(s); return; }
  DynType type = ir->expressions[st->expression].type;
  bool payload = payload_enum(ir, type), any = type == DYN_TYPE_ANY, reference = false;
  if (!payload && !any && !scalar(ir, type)) { SSA_GIVE_UP(s); return; }
  if ((uint64_t)st->case_arm_start + st->case_arm_count > ir->case_arm_count) { SSA_GIVE_UP(s); return; }
  for (uint32_t i = 0; i < st->case_arm_count; ++i) if (ir->case_arms[st->case_arm_start + i].pointer_binding) reference = true;
  if (reference && !payload) { SSA_GIVE_UP(s); return; }
  uint32_t payload_offset = 0;
  int32_t subject, data = -1;
  if (payload) {
    const DynIrEnum *en = &ir->enums[type - DYN_TYPE_ENUM_BASE];
    uint32_t tag_size = (memory_bits(en->tag_type) + 7) / 8, a = (uint32_t)en->payload_alignment;
    payload_offset = (tag_size + a - 1) & ~(a - 1);
    if (reference) data = ssa_address(s, st->expression, 0);
    else {
      uint32_t size, alignment;
      if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
      int32_t value = ssa_expr(s, st->expression, NULL, 0);
      /* A call's result already sits in a fresh temporary that nothing
         else names, as `try f()` and `f() catch` lower: read the tag and
         payload from it. Copying it again would reload the narrow result
         stores with wider loads, which defeats store forwarding. */
      DynExprKind kind = ir->expressions[st->expression].kind;
      if (kind == DYN_EXPR_CALL || kind == DYN_EXPR_INDIRECT_CALL) data = value;
      else {
        data = ssa_temporary(s, type);
        ssa_copy_aggregate(s, data, value, size, alignment);
      }
    }
    subject = ssa_normalize(s, ssa_load(s, data, -1, 1, 0, ssa_memory_type(ir, type)), storage_type(ir, type));
  } else subject = ssa_expr(s, st->expression, any ? &data : NULL, 0);
  if (!s->ctx->debug_mode && !any && dyn_type_is_enum(type) &&
      ir->expressions[st->expression].kind == DYN_EXPR_CALL) {
    uint64_t always_tag = 0;
    if (ssa_fn_const_enum_tag_d(ir, (uint32_t)ir->expressions[st->expression].integer, &always_tag, 0))
      subject = ssa_const(s, always_tag, SC_INT);
  }
  bool sign = signed_scalar(storage_type(ir, type));
  uint32_t done = ssa_block(s);
  if (s->failed) return;
  /* A constant subject (an atomic ordering after inlining, or a callee that
     always returns one enum variant like a parser error helper) runs only its
     arm: no table, no compares, and no unreachable fallthrough edge. */
  uint64_t known;
  if (!any && ssa_is_const(s, subject, &known)) {
    for (uint32_t i = 0; i < st->case_arm_count; ++i) {
      const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
      if ((uint64_t)arm->pattern_start + arm->pattern_count > ir->pattern_count) { SSA_GIVE_UP(s); return; }
      bool match = arm->wildcard;
      for (uint32_t j = 0; j < arm->pattern_count && !match; ++j) {
        uint64_t first, last;
        if (!ssa_pattern_range(s, &ir->patterns[arm->pattern_start + j], type, any, &first, &last)) { SSA_GIVE_UP(s); return; }
        match = sign ? (int64_t)first <= (int64_t)known && (int64_t)known <= (int64_t)last
                     : first <= known && known <= last;
      }
      if (!match) continue;
      uint32_t body = ssa_block(s);
      if (s->failed) return;
      ssa_jump(s, body);
      ssa_seal(s, body);
      s->current = body;
      ssa_case_body(s, arm, payload ? ssa_add_offset(s, data, payload_offset) : data, done, depth);
      ssa_seal(s, done);
      s->current = s->blocks[done].preds.count ? done : UINT32_MAX;
      return;
    }
  }
  if (ssa_case_table(s, st, type, any, subject, payload ? ssa_add_offset(s, data, payload_offset) : data, done, depth)) return;
  for (uint32_t i = 0; i < st->case_arm_count && !s->unsupported && s->current != UINT32_MAX; ++i) {
    if (any && s->ctx->case_arm_live && !s->ctx->case_arm_live[st->case_arm_start + i]) continue;
    const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
    if ((uint64_t)arm->pattern_start + arm->pattern_count > ir->pattern_count) { SSA_GIVE_UP(s); return; }
    uint32_t body = ssa_block(s), next = ssa_block(s);
    if (s->failed) return;
    bool fallible_last = !s->ctx->debug_mode && payload && dyn_type_is_enum(type) &&
                         ir->enums[type - DYN_TYPE_ENUM_BASE].fallible &&
                         st->case_arm_count == 2 && i == 1;
    if (!fallible_last) {
      for (uint32_t j = 0; j < arm->pattern_count; ++j) {
        uint64_t first, last;
        if (!ssa_pattern_range(s, &ir->patterns[arm->pattern_start + j], type, any, &first, &last)) { SSA_GIVE_UP(s); return; }
        uint32_t miss = ssa_block(s);
        if (s->failed) return;
        if (first == last) ssa_branch(s, ssa_compare(s, subject, ssa_const(s, first, SC_INT), CC_E), body, miss);
        else {
          uint32_t upper = ssa_block(s);
          if (s->failed) return;
          ssa_branch(s, ssa_compare(s, subject, ssa_const(s, first, SC_INT), sign ? CC_L : CC_B), miss, upper);
          ssa_seal(s, upper);
          s->current = upper;
          ssa_branch(s, ssa_compare(s, subject, ssa_const(s, last, SC_INT), sign ? CC_LE : CC_BE), body, miss);
        }
        ssa_seal(s, miss);
        s->current = miss;
      }
    }
    ssa_jump(s, (arm->wildcard || fallible_last) ? body : next);
    ssa_seal(s, body);
    s->current = body;
    ssa_case_body(s, arm, payload ? ssa_add_offset(s, data, payload_offset) : data, done, depth);
    ssa_seal(s, next);
    s->current = s->blocks[next].preds.count ? next : UINT32_MAX;
  }
  if (s->current != UINT32_MAX) {
    ssa_case_invalid_tag(s, type);
    ssa_emit(s, SO_TRAP, SC_NONE, -1, -1, -1, 0, 0);
    s->blocks[s->current].kind = SB_EXIT;
    s->current = UINT32_MAX;
  }
  ssa_seal(s, done);
  s->current = s->blocks[done].preds.count ? done : UINT32_MAX;
}
/* Runs pending defers innermost first, down to `base`, as cleanup code.
   The defer stack itself stays as it was. */
static void ssa_run_defers(Ssa *s, unsigned base) {
  const DynIrProgram *ir = s->ir;
  bool unwinding = s->unwinding;
  uint32_t saved_origin = s->check_origin;
  s->check_origin = 0; /* Cleanup belongs to the containing function. */
  unsigned saved = s->defer_count;
  s->unwinding = true;
  for (unsigned i = saved; i > base && s->current != UINT32_MAX && !s->unsupported; --i) {
    const DynIrStmt *st = &ir->statements[s->defers[i - 1]];
    s->defer_count = i - 1;
    ssa_statements(s, st->body_start, st->body_count, 1);
  }
  s->defer_count = saved;
  s->unwinding = unwinding;
  s->check_origin = saved_origin;
}
static void ssa_capture(Ssa *s, DynExprId id, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  DynType type = ir->expressions[id].type;
  int32_t second = -1, value = ssa_expr(s, id, &second, depth);
  if (aggregate(ir, type)) {
    uint32_t size, alignment;
    if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    int32_t copy = ssa_temporary(s, type);
    ssa_copy_aggregate(s, copy, value, size, alignment);
    value = copy;
  }
  s->captures = ssa_grow_temp(s, s->captures, &s->capture_capacity, s->capture_count + 1, sizeof(SsaCapture));
  if (s->failed) return;
  uint32_t variable = s->variable_count + s->hidden_variables;
  s->hidden_variables += 2;
  s->captures[s->capture_count++] = (SsaCapture){id, variable};
  ssa_write(s, variable, value);
  if (pair_value(type)) ssa_write(s, variable + 1, second);
}
/* A deferred single call evaluates its callee and arguments now. */
static void ssa_defer(Ssa *s, const DynIrStmt *st, uint32_t id) {
  const DynIrProgram *ir = s->ir;
  if (s->unwinding || s->defer_count == MAX_DEFERS) { SSA_GIVE_UP(s); return; }
  if (!st->defer_block && st->body_count == 1) {
    const DynIrStmt *action = &ir->statements[ir->children[st->body_start]];
    if (action->kind == DYN_STMT_EXPR && action->expression < ir->expression_count) {
      const DynIrExpr *call = &ir->expressions[action->expression];
      if (call->kind == DYN_EXPR_CALL || call->kind == DYN_EXPR_INDIRECT_CALL) {
        if (call->kind == DYN_EXPR_INDIRECT_CALL) ssa_capture(s, call->left, 0);
        if ((uint64_t)call->item_start + call->item_count > ir->item_count) { SSA_GIVE_UP(s); return; }
        for (uint32_t j = 0; j < call->item_count; ++j) ssa_capture(s, ir->items[call->item_start + j].expression, 0);
      }
    }
  }
  s->defers[s->defer_count++] = id;
}
static void ssa_loop_body(Ssa *s, const DynIrStmt *st, uint32_t latch, uint32_t exit, unsigned depth) {
  if (s->loop_count == MAX_DEPTH) { SSA_GIVE_UP(s); return; }
  s->loops[s->loop_count++] = (SsaLoop){st->loop_id, exit, latch, depth, s->defer_count};
  ssa_statements(s, st->body_start, st->body_count, depth + 1);
  --s->loop_count;
  ssa_jump(s, latch);
}
/* Whether expression id calls the function being built with arguments that
   can simply replace its parameters. */
static bool ssa_self_call(Ssa *s, DynExprId id) {
  const DynIrProgram *ir = s->ir;
  const DynIrFunction *f = s->f;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_CALL || e->integer != (uint64_t)(f - ir->functions) || f->variadic || f->is_main ||
      e->item_count != f->param_count || (uint64_t)e->item_start + e->item_count > ir->item_count) return false;
  for (uint32_t i = 0; i < f->param_count; ++i)
    if (!value_type(ir, ir->params[f->param_start + i].type)) return false;
  return true;
}
static bool ssa_find_tail(Ssa *s, uint32_t start, uint32_t count, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (depth > 64 || (uint64_t)start + count > ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) return false;
    const DynIrStmt *st = &ir->statements[id];
    if (st->kind == DYN_STMT_DEFER) return false;
    if (st->kind == DYN_STMT_RETURN && ssa_self_call(s, st->expression)) return true;
    if (ssa_find_tail(s, st->body_start, st->body_count, depth + 1) ||
        ssa_find_tail(s, st->else_start, st->else_count, depth + 1)) return true;
    if ((uint64_t)st->case_arm_start + st->case_arm_count > ir->case_arm_count) return false;
    for (uint32_t j = 0; j < st->case_arm_count; ++j) {
      const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + j];
      if (ssa_find_tail(s, arm->body_start, arm->body_count, depth + 1)) return true;
    }
  }
  return false;
}
/* A call to the function itself whose result is returned as is (or a void
   function's last statement) becomes a jump back to the start of the body
   with the arguments as the new parameters, as GCC and LLVM do at -O2. It
   needs no defers or cleanup in flight; debug builds keep every frame. */
static bool ssa_tail_call(Ssa *s, DynExprId id) {
  if (!s->tail_entry || s->current == UINT32_MAX || s->defer_count || s->unwinding || !ssa_self_call(s, id)) return false;
  const DynIrProgram *ir = s->ir;
  const DynIrExpr *e = &ir->expressions[id];
  int32_t values[64], seconds[64];
  if (e->item_count > 64) return false;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    seconds[i] = -1;
    values[i] = ssa_expr(s, ir->items[e->item_start + i].expression, &seconds[i], 1);
  }
  if (s->unsupported || s->failed) return true;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    uint32_t local;
    if (!ssa_local_index(s, ir->params[s->f->param_start + i].local_id, &local)) return true;
    ssa_set_local(s, local, values[i], seconds[i]);
  }
  ssa_jump(s, s->tail_entry - 1);
  return true;
}
static void ssa_statement(Ssa *s, const DynIrStmt *st, unsigned depth) {
  uint32_t saved_origin = s->check_origin, saved_pos = s->pos;
  if (st->check_origin) s->check_origin = st->check_origin;
  s->pos = st->span.start_byte + 1;
  ssa_statement_value(s, st, depth);
  s->check_origin = saved_origin;
  s->pos = saved_pos;
}
static void ssa_statement_value(Ssa *s, const DynIrStmt *st, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  switch (st->kind) {
  case DYN_STMT_LOCAL: case DYN_STMT_ASSIGN:
    ssa_assign(s, st);
    return;
  case DYN_STMT_EXPR:
    if (s->tail_last && st == &ir->statements[s->tail_last - 1] && ssa_tail_call(s, st->expression)) return;
    ssa_expr(s, st->expression, NULL, 0);
    return;
  case DYN_STMT_RETURN: {
    if (ssa_tail_call(s, st->expression)) return;
    if (ssa_return_literal(s, st->expression)) return;
    int32_t value = -1, second = -1;
    if (st->expression != DYN_NO_EXPR) value = ssa_expr(s, st->expression, &second, 0);
    else if (s->f->return_type != DYN_TYPE_VOID) { SSA_GIVE_UP(s); return; }
    if (s->defer_count) {
      /* Defers may change what an aggregate result refers to; return a copy. */
      if (value >= 0 && aggregate(ir, s->f->return_type) && !s->f->is_main) {
        uint32_t size, alignment;
        if (!layout(ir, s->f->return_type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
        int32_t copy = ssa_temporary(s, s->f->return_type);
        ssa_copy_aggregate(s, copy, value, size, alignment);
        value = copy;
      }
      ssa_run_defers(s, 0);
    }
    ssa_return_value(s, value, second);
    return;
  }
  case DYN_STMT_PANIC: {
    if (st->expression >= ir->expression_count || !descriptor(ir->expressions[st->expression].type)) break;
    int32_t length = -1, data = ssa_expr(s, st->expression, &length, 0);
    ssa_emit(s, SO_PANIC, SC_NONE, data, length, -1, 0, 0);
    s->calls = true;
    if (s->current != UINT32_MAX) s->blocks[s->current].kind = SB_EXIT;
    s->current = UINT32_MAX;
    return;
  }
  case DYN_STMT_IF: {
    if (st->expression < ir->expression_count && ir->expressions[st->expression].kind == DYN_EXPR_BOOL) {
      bool chosen = ir->expressions[st->expression].boolean;
      ssa_statements(s, chosen ? st->body_start : st->else_start, chosen ? st->body_count : st->else_count, depth + 1);
      return;
    }
    uint32_t yes = ssa_block(s), no = ssa_block(s), join = ssa_block(s);
    if (s->failed) return;
    ssa_condition(s, st->expression, yes, no, 0);
    ssa_seal(s, yes); ssa_seal(s, no);
    /* --profile-use: an arm that never ran in training is cold. */
    s->blocks[yes].profile_cold = st->profile_hint == DYN_PROFILE_BODY_COLD;
    s->blocks[no].profile_cold = st->profile_hint == DYN_PROFILE_ELSE_COLD;
    uint32_t point = ssa_profile_point(s, st);
    s->current = yes;
    ssa_profile_count(s, point);
    ssa_statements(s, st->body_start, st->body_count, depth + 1);
    ssa_jump(s, join);
    s->current = no;
    ssa_profile_count(s, point ? point + 1 : 0);
    ssa_statements(s, st->else_start, st->else_count, depth + 1);
    ssa_jump(s, join);
    ssa_seal(s, join);
    s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
    return;
  }
  case DYN_STMT_FOR: {
    /* An instrumented loop runs as written, so its body counts. */
    bool patterns = !s->ctx->profile_generate;
    if (patterns && ssa_byte_fill(s, st)) return;
    if (patterns && ssa_slice_zero_fill(s, st)) return;
    if (patterns && ssa_byte_count(s, st)) return;
    if (patterns && ssa_vector(s, st)) return;
    if (patterns && ssa_vector_slice(s, st, depth)) return;
    if (patterns && ssa_sum(s, st, depth)) return;
    if (patterns && ssa_axpy(s, st, depth)) return;
    if (patterns && ssa_copy_loop(s, st, depth)) return;
    if (patterns && ssa_short_loop(s, st, depth)) return;
    uint32_t point = ssa_profile_point(s, st);
    uint32_t counter = s->variable_count + s->hidden_variables++;
    ++s->loop_depth;
    uint32_t header = ssa_block(s), body = ssa_block(s), latch = ssa_block(s), exit = ssa_block(s);
    --s->loop_depth;
    if (s->failed) return;
    s->blocks[body].profile_cold = st->profile_hint == DYN_PROFILE_BODY_COLD;
    s->blocks[exit].loop_depth = s->loop_depth;
    if (st->for_range) {
      if (st->for_pointer) break;
      uint32_t binding;
      if (!ssa_local_index(s, st->local_id, &binding)) return;
      DynType type = ir->expressions[st->target].type;
      bool sign = signed_scalar(storage_type(ir, type));
      int32_t first = ssa_expr(s, st->target, NULL, 0);
      int32_t last = ssa_expr(s, st->expression, NULL, 0);
      int32_t stop = st->for_reverse ? first : last;
      /* A constant inclusive end below the maximum is an exclusive end one
         past it: no separate exit test before the step. */
      bool inclusive = st->for_inclusive;
      uint64_t end;
      if (inclusive && !st->for_reverse && ssa_is_const(s, stop, &end) && end != (sign ? (uint64_t)INT64_MAX : UINT64_MAX)) {
        stop = ssa_const(s, end + 1, SC_INT);
        inclusive = false;
      }
      ssa_write(s, counter, st->for_reverse ? last : first);
      ssa_jump(s, header);
      ++s->loop_depth;
      s->current = header;
      int32_t at = ssa_read(s, counter, header, SC_INT);
      Cond exit_when = st->for_reverse ? (inclusive ? (sign ? CC_L : CC_B) : (sign ? CC_LE : CC_BE))
                                       : (inclusive ? (sign ? CC_G : CC_A) : (sign ? CC_GE : CC_AE));
      ssa_branch(s, ssa_compare(s, at, stop, exit_when), exit, body);
      ssa_seal(s, body);
      s->current = body;
      ssa_profile_count(s, point);
      int32_t value = at;
      if (st->for_reverse && !inclusive) value = ssa_emit(s, SO_ADD, SC_INT, at, ssa_const(s, UINT64_MAX, SC_INT), -1, 0, 0);
      ssa_set_local(s, binding, value, -1);
      ssa_loop_body(s, st, latch, exit, depth);
      ssa_seal(s, latch);
      s->current = s->blocks[latch].preds.count ? latch : UINT32_MAX;
      if (s->current != UINT32_MAX) {
        int32_t now = ssa_read(s, counter, latch, SC_INT);
        if (inclusive) {
          uint32_t step = ssa_block(s);
          ssa_branch(s, ssa_compare(s, now, stop, CC_E), exit, step);
          ssa_seal(s, step);
          s->current = step;
        }
        /* aux2 marks a counter step that cannot wrap: 1 signed, 2 unsigned. */
        ssa_write(s, counter, ssa_emit(s, SO_ADD, SC_INT, now, ssa_const(s, st->for_reverse ? UINT64_MAX : 1, SC_INT), -1, 0,
                                       st->for_reverse ? 0 : sign ? 1 : 2));
        ssa_jump(s, header);
      }
    } else if (st->target != DYN_NO_EXPR) {
      DynType collection = ir->expressions[st->target].type, element;
      bool array = dyn_type_is_array(collection);
      if (array) element = ir->arrays[collection - DYN_TYPE_ARRAY_BASE].element;
      else if (dyn_type_is_slice(collection)) element = ir->slices[collection - DYN_TYPE_SLICE_BASE].element;
      else if (collection == DYN_TYPE_STRING) element = DYN_TYPE_U8;
      else break;
      uint32_t size, alignment, binding, index_binding = 0;
      if (!layout(ir, element, &size, &alignment, 0) || !ssa_local_index(s, st->local_id, &binding)) return;
      if (st->for_index && !ssa_local_index(s, st->local_id + 1, &index_binding)) return;
      int32_t data, length = -1;
      bool aliased = false;
      if (array) {
        const DynExprKind kind = ir->expressions[st->target].kind;
        bool lvalue = kind == DYN_EXPR_NAME || kind == DYN_EXPR_GLOBAL || kind == DYN_EXPR_FIELD ||
                      kind == DYN_EXPR_INDEX || (kind == DYN_EXPR_UNARY && ir->expressions[st->target].op == DYN_OP_DEREF);
        data = st->for_pointer ? ssa_address(s, st->target, 0) : ssa_expr(s, st->target, NULL, 0);
        if (!st->for_pointer && lvalue && ssa_writes_memory(s, st->body_start, st->body_count, 0)) {
          /* The loop iterates a copy taken before the body runs. */
          uint32_t bytes, a;
          if (!layout(ir, collection, &bytes, &a, 0)) { SSA_GIVE_UP(s); return; }
          int32_t copy = ssa_temporary(s, collection);
          ssa_emit(s, SO_COPYMEM, SC_NONE, copy, data, -1, bytes, 0);
          data = copy;
        }
        length = ssa_const(s, ir->arrays[collection - DYN_TYPE_ARRAY_BASE].length, SC_INT);
      } else data = ssa_expr(s, st->target, &length, 0);
      ssa_write(s, counter, st->for_reverse ? length : ssa_const(s, 0, SC_INT));
      ssa_jump(s, header);
      ++s->loop_depth;
      s->current = header;
      int32_t at = ssa_read(s, counter, header, SC_INT);
      if (st->for_reverse) ssa_branch(s, ssa_compare(s, at, ssa_const(s, 0, SC_INT), CC_E), exit, body);
      else ssa_branch(s, ssa_compare(s, at, length, CC_AE), exit, body);
      ssa_seal(s, body);
      s->current = body;
      ssa_profile_count(s, point);
      int32_t index = st->for_reverse ? ssa_emit(s, SO_ADD, SC_INT, at, ssa_const(s, UINT64_MAX, SC_INT), -1, 0, 0) : at;
      int32_t address = ssa_element(s, data, index, size);
      if (st->for_index) ssa_set_local(s, index_binding, index, -1);
      if (st->for_pointer) ssa_set_local(s, binding, address, -1);
      else if (scalar(ir, element)) ssa_set_local(s, binding, ssa_load_value(s, address, element, NULL), -1);
      else if (pair_value(element)) {
        int32_t second = -1, first = ssa_load_value(s, address, element, &second);
        ssa_set_local(s, binding, first, second);
      } else if (!s->ctx->debug_mode && !s->address_exposed[binding] && s->alias[binding] < 0 &&
                 !ssa_writes_memory(s, st->body_start, st->body_count, 0)) {
        /* The body writes no memory, so the element cannot change while it
           runs, and nothing takes the binding's address: read the element in
           place instead of copying it into the binding. */
        aliased = true;
        s->alias[binding] = address;
      } else {
        if (!s->memory_local[binding]) { SSA_GIVE_UP(s); return; }
        ssa_store_value(s, ssa_local_address(s, binding), element, address, -1);
      }
      ssa_loop_body(s, st, latch, exit, depth);
      if (aliased) s->alias[binding] = -1;
      ssa_seal(s, latch);
      s->current = s->blocks[latch].preds.count ? latch : UINT32_MAX;
      if (s->current != UINT32_MAX) {
        int32_t now = ssa_read(s, counter, latch, SC_INT);
        ssa_write(s, counter, ssa_emit(s, SO_ADD, SC_INT, now, ssa_const(s, st->for_reverse ? UINT64_MAX : 1, SC_INT), -1, 0,
                                       st->for_reverse ? 0 : 2));
        ssa_jump(s, header);
      }
    } else {
      ssa_jump(s, header);
      ++s->loop_depth;
      s->current = header;
      if (st->expression != DYN_NO_EXPR) ssa_condition(s, st->expression, body, exit, 0);
      else ssa_jump(s, body);
      ssa_seal(s, body);
      s->current = body;
      ssa_profile_count(s, point);
      ssa_loop_body(s, st, latch, exit, depth);
      ssa_seal(s, latch);
      s->current = s->blocks[latch].preds.count ? latch : UINT32_MAX;
      ssa_jump(s, header);
    }
    --s->loop_depth;
    ssa_seal(s, header);
    ssa_seal(s, exit);
    s->current = s->blocks[exit].preds.count ? exit : UINT32_MAX;
    return;
  }
  case DYN_STMT_CASE:
    ssa_case(s, st, depth);
    return;
  case DYN_STMT_BREAK: case DYN_STMT_CONTINUE: {
    SsaLoop *loop = ssa_target_loop(s, st->target_loop_id);
    if (!loop) return;
    uint32_t target = st->kind == DYN_STMT_BREAK ? loop->exit : loop->next;
    if (s->defer_count > loop->defer_base) {
      unsigned saved = s->defer_count;
      ssa_run_defers(s, loop->defer_base);
      s->defer_count = saved;
    }
    ssa_jump(s, target);
    return;
  }
  case DYN_STMT_DEFER:
    ssa_defer(s, st, (uint32_t)(st - ir->statements));
    return;
  default:
    break;
  }
  SSA_GIVE_UP(s);
}
static void ssa_statements(Ssa *s, uint32_t start, uint32_t count, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (depth > MAX_DEPTH || (uint64_t)start + count > ir->child_count) { SSA_GIVE_UP(s); return; }
  unsigned base = s->defer_count;
  if (s->scope_low && count && ir->children[start + count - 1] < ir->statement_count) {
    /* As in the tree emitter: a local is visible from the statement after
       its declaration to the end of its block; loop and case bindings
       cover the statement that introduces them. */
    uint32_t end = ir->statements[ir->children[start + count - 1]].span.end_byte;
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t id = ir->children[start + i];
      if (id >= ir->statement_count) break;
      const DynIrStmt *st = &ir->statements[id];
      uint32_t locals[64], n = 0, low = st->span.start_byte, high = st->span.end_byte;
      if (st->kind == DYN_STMT_LOCAL) { locals[n++] = st->local_id; low = st->span.end_byte; high = end; }
      if (st->kind == DYN_STMT_FOR) locals[n++] = st->local_id;
      if (st->kind == DYN_STMT_FOR && st->for_index) locals[n++] = st->local_id + 1;
      if (st->kind == DYN_STMT_CASE && (uint64_t)st->case_arm_start + st->case_arm_count <= ir->case_arm_count)
        for (uint32_t j = 0; j < st->case_arm_count && n < 64; ++j) locals[n++] = ir->case_arms[st->case_arm_start + j].local_id;
      for (uint32_t j = 0; j < n; ++j) {
        if (locals[j] < s->f->local_start || locals[j] - s->f->local_start >= s->f->local_count) continue;
        s->scope_low[locals[j] - s->f->local_start] = low + 1;
        s->scope_high[locals[j] - s->f->local_start] = high + 1;
      }
    }
  }
  for (uint32_t i = 0; i < count && !s->unsupported && !s->failed; ++i) {
    if (s->current == UINT32_MAX) break; /* unreachable code */
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) { SSA_GIVE_UP(s); return; }
    ssa_statement(s, &ir->statements[id], depth);
  }
  /* Defers of this block run when it falls through to its end. */
  if (s->current != UINT32_MAX && s->defer_count > base) ssa_run_defers(s, base);
  s->defer_count = base;
}
/* Marks locals whose address is taken; they live in frame memory. */
static void ssa_find_addresses(Ssa *s, DynExprId id, bool address, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (id == DYN_NO_EXPR) return;
  if (id >= ir->expression_count || depth > MAX_DEPTH) { SSA_GIVE_UP(s); return; }
  const DynIrExpr *e = &ir->expressions[id];
  if (ssa_type_disables_tbaa(ir, e->type) || e->kind == DYN_EXPR_BITCAST || e->kind == DYN_EXPR_ASM)
    s->has_ptr_cast = true;
  if (e->kind == DYN_EXPR_CAST &&
      (dyn_type_is_pointer(e->type) || dyn_type_is_slice(e->type) || e->type == DYN_TYPE_RAWPTR ||
       (e->left < ir->expression_count &&
        (dyn_type_is_pointer(ir->expressions[e->left].type) || dyn_type_is_slice(ir->expressions[e->left].type) ||
         ir->expressions[e->left].type == DYN_TYPE_RAWPTR))))
    s->has_ptr_cast = true;
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t local;
    if (address && ssa_local_index(s, e->integer, &local)) {
      s->memory_local[local] = true;
      s->address_exposed[local] = true;
    }
    return;
  }
  bool through = (e->kind == DYN_EXPR_FIELD && e->left < ir->expression_count && !dyn_type_is_pointer(ir->expressions[e->left].type)) ||
                 (e->kind == DYN_EXPR_INDEX && e->left < ir->expression_count &&
                  (dyn_type_is_array(ir->expressions[e->left].type) || dyn_type_is_simd(ir->expressions[e->left].type))) ||
                 (e->kind == DYN_EXPR_SLICE && e->left < ir->expression_count && dyn_type_is_array(ir->expressions[e->left].type));
  ssa_find_addresses(s, e->left, (address && through) || (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS) ||
                                 (e->kind == DYN_EXPR_SLICE && through), depth + 1);
  ssa_find_addresses(s, e->right, false, depth + 1);
  if (e->kind == DYN_EXPR_SLICE) ssa_find_addresses(s, (DynExprId)e->integer, false, depth + 1);
  if ((uint64_t)e->item_start + e->item_count > ir->item_count) { SSA_GIVE_UP(s); return; }
  if (e->kind == DYN_EXPR_OFFSET) return;
  for (uint32_t i = 0; i < e->item_count; ++i) ssa_find_addresses(s, ir->items[e->item_start + i].expression, false, depth + 1);
}
static void ssa_scan(Ssa *s, uint32_t start, uint32_t count, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (depth > MAX_DEPTH || (uint64_t)start + count > ir->child_count) { SSA_GIVE_UP(s); return; }
  for (uint32_t i = 0; i < count && !s->unsupported; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) { SSA_GIVE_UP(s); return; }
    const DynIrStmt *st = &ir->statements[id];
    bool pointer_loop = st->kind == DYN_STMT_FOR && st->for_pointer;
    ssa_find_addresses(s, st->expression, false, 0);
    ssa_find_addresses(s, st->target, pointer_loop, 0);
    ssa_scan(s, st->body_start, st->body_count, depth + 1);
    ssa_scan(s, st->else_start, st->else_count, depth + 1);
    /* Case arms too: an address taken in an arm once sent the whole
       function to the tree emitter, std's number parsing among them. */
    if ((uint64_t)st->case_arm_start + st->case_arm_count > ir->case_arm_count) { SSA_GIVE_UP(s); return; }
    for (uint32_t j = 0; j < st->case_arm_count && !s->unsupported; ++j) {
      const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + j];
      ssa_scan(s, arm->body_start, arm->body_count, depth + 1);
    }
  }
}
/* Builds the function. Parameters arrive first, as SO_PARAM values that the
   emitter moves out of the argument registers together. */
static bool ssa32_signature(Ssa *s);
static void ssa32_parameters(Ssa *s);
/* DYN_TREE_FUNCTIONS=a,b keeps the named functions on the tree emitter, so
   tests can check calls between the two emitters in both directions. */
static bool ssa_tree_only(const DynIrFunction *f) {
  static _Atomic(const char *) env_slot = dyn_env_unread;
  const char *list = dyn_env_once(&env_slot, "DYN_TREE_FUNCTIONS");
  if (!list || !*list || !f->name) return false;
  size_t n = strlen(f->name);
  for (const char *p = list;;) {
    const char *end = strchr(p, ',');
    size_t length = end ? (size_t)(end - p) : strlen(p);
    if (length == n && !memcmp(p, f->name, n)) return true;
    if (!end) return false;
    p = end + 1;
  }
}
static void ssa_align_locals(Ssa *s) {
  const DynIrProgram *ir = s->ir;
  const DynIrFunction *f = s->f;
  uint32_t stack_align = ssa_stack_align(s);
  for (uint32_t i = 0; i < f->local_count; ++i) {
    if (!s->memory_local[i]) continue;
    uint32_t size, alignment;
    if (!frame_layout(ir, ir->locals[f->local_start + i].type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    if (alignment > stack_align) {
      int32_t p = ssa_frame(s, s->local_offset[i]);
      int32_t q = ssa_emit(s, SO_ADD, SC_INT, p, ssa_const(s, alignment - 1, SC_INT), -1, 0, 0);
      s->alias[i] = ssa_emit(s, SO_AND, SC_INT, q, ssa_const(s, ~(uint64_t)(alignment - 1), SC_INT), -1, 0, 0);
    }
  }
}
static void ssa_build(Ssa *s) {
  if (ssa_tree_only(s->f)) { SSA_GIVE_UP(s); return; }
  if ((s->ctx->rv32 || s->ctx->t32) && !ssa32_signature(s)) { SSA_GIVE_UP(s); return; }
  const DynIrProgram *ir = s->ir;
  const DynIrFunction *f = s->f;
  uint32_t locals = f->local_count ? f->local_count : 1;
  s->memory_local = ssa_keep_zero(s, locals * sizeof(bool));
  s->address_exposed = ssa_keep_zero(s, locals * sizeof(bool));
  s->local_offset = ssa_keep_zero(s, locals * sizeof(uint32_t));
  s->alias = ssa_keep(s, locals * sizeof(int32_t));
  if (!s->memory_local || !s->address_exposed || !s->local_offset || !s->alias) { ssa_out_of_memory(s); return; }
  if (s->ctx->dwarf) {
    s->scope_low = ssa_keep_zero(s, locals * sizeof(uint32_t));
    s->scope_high = ssa_keep_zero(s, locals * sizeof(uint32_t));
    if (!s->scope_low || !s->scope_high) { ssa_out_of_memory(s); return; }
  }
  for (uint32_t i = 0; i < locals; ++i) s->alias[i] = -1;
  s->variable_count = 2 * f->local_count;
  s->return_slot = UINT32_MAX;
  for (uint32_t i = 0; i < f->local_count; ++i) {
    DynType type = ir->locals[f->local_start + i].type;
    if (!value_type(ir, type)) s->memory_local[i] = true;
    if (ssa_type_disables_tbaa(ir, type)) s->has_ptr_cast = true;
    if (type == DYN_TYPE_VOID) { SSA_GIVE_UP(s); return; }
  }
  ssa_scan(s, f->body_start, f->body_count, 0);
  if (s->unsupported) return;
  /* Debug builds keep every local in its frame slot, where the debugger's
     variable records find it at each statement. */
  if (s->ctx->debug_mode)
    for (uint32_t i = 0; i < f->local_count; ++i) s->memory_local[i] = true;
  uint32_t stack_align = ssa_stack_align(s);
  for (uint32_t i = 0; i < f->local_count; ++i) {
    if (!s->memory_local[i]) continue;
    uint32_t size, alignment;
    if (!frame_layout(ir, ir->locals[f->local_start + i].type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    uint32_t sz = size ? size : 1;
    if (alignment > stack_align) {
      if (sz > MAX_AGGREGATE || alignment - 1 > MAX_AGGREGATE - sz) { SSA_GIVE_UP(s); return; }
      s->local_offset[i] = ssa_reserve(s, sz + alignment - 1, stack_align);
    } else {
      s->local_offset[i] = ssa_reserve(s, sz, alignment);
    }
  }
  uint32_t entry = ssa_block(s);
  if (s->failed) return;
  s->blocks[entry].sealed = true;
  s->current = entry;
  BackendContext *ctx = s->ctx;
  if (ctx->rv32 || ctx->t32) {
    ssa32_parameters(s);
    if (s->unsupported || s->failed) return;
  } else {
  bool sret = abi_memory(ctx, ir, f->return_type);
  /* Arrays and payload enums return through memory, or on x86-64 System V
     leaf by leaf in registers; ssa_struct_parts takes the register cases
     that fit RAX/RDX and XMM0/XMM1. */
  if (raw_aggregate(ir, f->return_type) && !sret) {
    SsaPart result_parts[4]; unsigned result_count;
    if (!ssa_struct_parts(s, f->return_type, result_parts, &result_count)) { SSA_GIVE_UP(s); return; }
    for (unsigned i = 0; i < result_count; ++i)
      if (result_parts[i].aux >= X_X87 && !s->x87_offset) s->x87_offset = ssa_reserve(s, 16, 16);
  }
  unsigned gp = sret && !ctx->a64 ? 1 : 0, fp = 0;
  uint32_t stack = ctx->win64 ? 32 : 0; /* Microsoft x64: the 32-byte home area precedes stack arguments */
  /* Pass 1: every register parameter as an SO_PARAM value. */
  typedef struct { int32_t value; AbiPart part; } Incoming;
  Incoming incoming[512]; unsigned count = 0, firsts[514];
  int32_t result_pointer = sret ? ssa_emit(s, SO_PARAM, SC_INT, -1, -1, -1, ctx->a64 ? SSA_RESULT_POINTER : 0, 0) : -1;
  for (uint32_t i = 0; i < f->param_count + (unsigned)f->variadic && !s->unsupported; ++i) {
    DynType type = i < f->param_count ? ir->params[f->param_start + i].type : f->variadic_type;
    AbiPart parts[512]; unsigned n; bool by_pointer;
    if (!abi_assign(ctx, ir, type, &gp, &fp, parts, &n, 512, &by_pointer) ||
        count + n > 512 || i >= 512) { SSA_GIVE_UP(s); return; }
    if (by_pointer) parts[0].leaf = DYN_TYPE_RAWPTR; /* marks the copy-from pointer */
    firsts[i] = count;
    for (unsigned k = 0; k < n; ++k) {
      AbiPart part = parts[k];
      int32_t v = -1;
      if (part.cls >= 0) {
        uint8_t cls = part.cls >= 8 ? (part.leaf == DYN_TYPE_F32 || (aggregate(ir, type) && part.size == 4) ? SC_F32 : SC_F64) : SC_INT;
        if (part.cls >= 8 && !aggregate(ir, type)) cls = ssa_class(type);
        v = ssa_emit(s, SO_PARAM, cls, -1, -1, -1, part.cls, 0);
      } else if (ctx->a64) stack_slot(ctx, &part, &stack);
      else { part.stack = stack; stack += 8; }
      incoming[count++] = (Incoming){v, part};
    }
  }
  if (s->unsupported || s->failed) return;
  firsts[f->param_count + (unsigned)f->variadic] = count;
  if (sret) {
    s->return_slot = ssa_reserve(s, 8, 8);
    ssa_store(s, ssa_frame(s, s->return_slot), -1, 1, 0, SSA_MEM(64, 0, 0), result_pointer);
  }
  /* Emit over-aligned local base addresses after all SO_PARAM captures so
     alignment arithmetic cannot clobber incoming argument registers. */
  ssa_align_locals(s);
  if (s->unsupported || s->failed) return;
  /* Pass 2: values into variables or frame memory. */
  unsigned next = 0;
  for (uint32_t i = 0; i < f->param_count + (unsigned)f->variadic && !s->unsupported; ++i) {
    DynIrParam packed = {.type = f->variadic_type, .local_id = f->variadic_local_id};
    const DynIrParam *p = i < f->param_count ? &ir->params[f->param_start + i] : &packed;
    uint32_t local;
    if (!ssa_local_index(s, p->local_id, &local)) return;
    unsigned n = pair_value(p->type) ? 2 : 1;
    if (aggregate(ir, p->type)) {
      uint32_t size, alignment;
      if (!layout(ir, p->type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
      n = firsts[i + 1] - firsts[i];
      int32_t address = ssa_local_address(s, local);
      if (n == 1 && incoming[next].part.leaf == DYN_TYPE_RAWPTR) {
        /* Passed as a pointer to the caller's copy, which belongs to this
           call: outside debug builds the parameter lives there. */
        int32_t pointer = incoming[next].part.cls >= 0 ? incoming[next].value
                          : ssa_load(s, ssa_frame(s, 16 + incoming[next].part.stack), -1, 1, 0, SSA_MEM(64, 0, 0));
        if (!ctx->debug_mode && alignment <= stack_align) s->alias[local] = pointer;
        else ssa_emit(s, SO_COPYMEM, SC_NONE, address, pointer, -1, size, 1);
        next += 1;
        continue;
      }
      /* Memory class on the stack: the incoming area belongs to this call,
         so outside debug builds the parameter lives there. */
      bool in_place = !ctx->debug_mode && !ctx->a64 && n > 0 && alignment <= 8;
      for (unsigned k = 0; k < n && in_place; ++k) {
        const Incoming *in = &incoming[next + k];
        in_place = in->part.cls < 0 && in->part.stack == incoming[next].part.stack + in->part.offset;
      }
      if (in_place) {
        s->alias[local] = ssa_frame(s, 16 + incoming[next].part.stack);
        next += n;
        continue;
      }
      for (unsigned k = 0; k < n; ++k) {
        Incoming *in = &incoming[next + k];
        int32_t v = in->value;
        if (in->part.cls < 0) v = ssa_load(s, ssa_frame(s, 16 + in->part.stack), -1, 1, 0, SSA_MEM(64, 0, 0));
        if (in->part.cls >= 8) ssa_store(s, address, -1, 1, in->part.offset, SSA_MEM(in->part.size == 4 ? 32 : 64, 0, 1), v);
        else ssa_store_bytes(s, address, in->part.offset, in->part.size, v);
      }
      next += n;
      continue;
    }
    int32_t values[2] = {-1, -1};
    for (unsigned k = 0; k < n; ++k) {
      Incoming *in = &incoming[next + k];
      values[k] = in->part.cls >= 0 ? in->value
                  : ssa_load(s, ssa_frame(s, 16 + in->part.stack), -1, 1, 0,
                             pair_value(p->type) ? SSA_MEM(64, 0, 0) : ssa_memory_type(ir, p->type));
    }
    next += n;
    if (float_type(p->type) && incoming[next - n].part.cls >= 0 && incoming[next - n].part.cls < 8)
      values[0] = ssa_emit(s, SO_BITS, ssa_class(p->type), values[0], -1, -1, 0, 0);
    if (scalar(ir, p->type)) values[0] = ssa_normalize(s, values[0], p->type);
    ssa_set_local(s, local, values[0], values[1]);
  }
  if (next != count) { SSA_GIVE_UP(s); return; }
  }
  if (ctx->trace_table && (f->is_main || (size_t)(f - ir->functions) == ctx->entry_function)) {
    /* dyn_trace_start(&header), before global initializers can panic, in
       main or the board's export fn entry, as the tree emitter does; the
       emitter supplies the argument. */
    ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, 1, 1);
    s->calls = true;
  }
  if ((f->is_main || (size_t)(f - ir->functions) == ctx->entry_function) && ctx->initializer_symbol) {
    int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, ctx->initializer_symbol, 0);
    (void)call;
    s->calls = true;
  }
  if (ctx->profile_entry) ssa_profile_count(s, ctx->profile_entry[f - ir->functions]);
  /* Self tail calls: the body starts in a block of its own, sealed once
     every jump back into it is known. */
  if (!ctx->debug_mode && !ctx->dwarf && !ctx->rv32 && !ctx->t32 && f->body_count && !f->is_main) {
    uint32_t last = ir->children[f->body_start + f->body_count - 1];
    if (f->return_type == DYN_TYPE_VOID && last < ir->statement_count && ir->statements[last].kind == DYN_STMT_EXPR &&
        ssa_self_call(s, ir->statements[last].expression))
      s->tail_last = last + 1;
    if (s->tail_last || ssa_find_tail(s, f->body_start, f->body_count, 0)) {
      uint32_t entry = ssa_block(s);
      if (s->failed) return;
      ssa_jump(s, entry);
      s->current = entry;
      s->tail_entry = entry + 1;
    }
  }
  ssa_statements(s, f->body_start, f->body_count, 0);
  if (s->current != UINT32_MAX) {
    if (f->return_type != DYN_TYPE_VOID && !f->is_main) { SSA_GIVE_UP(s); return; }
    ssa_return_value(s, -1, -1);
  }
  if (s->tail_entry) ssa_seal(s, s->tail_entry - 1);
}

/* ---- Passes ---- */

/* Operand slots of a value, including phi and call list entries. */
static uint32_t ssa_operands(Ssa *s, uint32_t id, int32_t **slots, uint32_t capacity) {
  SsaValue *v = &s->values[id];
  uint32_t n = 0;
  if (v->op == SO_CONST || v->op == SO_PARAM || v->op == SO_FRAME || v->op == SO_SYMBOL) return 0;
  if (v->op == SO_PHI) {
    for (uint32_t i = 0; i < v->count && n < capacity; ++i) slots[n++] = (int32_t *)&s->lists[v->list + i];
    return n;
  }
  if (v->op == SO_CALL) {
    for (uint32_t i = 0; i < v->count && n < capacity; ++i) slots[n++] = (int32_t *)&s->lists[v->list + 3 * i];
    return n;
  }
  if (v->op == SO_ASM) {
    for (uint32_t i = 0; i < v->count && n < capacity; ++i) slots[n++] = (int32_t *)&s->lists[v->list + i];
    return n;
  }
  if (v->a >= 0) slots[n++] = &v->a;
  if (v->b >= 0) slots[n++] = &v->b;
  if (v->c >= 0) slots[n++] = &v->c;
  return n;
}
#define SSA_MAX_OPERANDS 1600
static _Thread_local int32_t *ssa_slots[SSA_MAX_OPERANDS];
static inline int32_t ssa_resolve_fast(const SsaValue *values, int32_t v) {
  if (v >= 0 && values[v].op == SO_COPY) {
    do { v = values[v].a; } while (v >= 0 && values[v].op == SO_COPY);
  }
  return v;
}
static void ssa_resolve_all(Ssa *s) {
  if (!s->has_copies) return;
  s->has_copies = false;
  SsaValue *values = s->values;
  uint32_t *lists = s->lists;
  for (uint32_t b = 0; b < s->block_count; ++b) {
    SsaBlock *block = &s->blocks[b];
    uint32_t kept = 0, vcount = block->values.count;
    uint32_t *items = block->values.items;
    for (uint32_t i = 0; i < vcount; ++i) {
      uint32_t id = items[i];
      SsaValue *v = &values[id];
      uint8_t op = v->op;
      if (op == SO_COPY) { v->dead = true; continue; }
      if (op == SO_PHI || op == SO_ASM) {
        uint32_t *list = lists + v->list;
        for (uint32_t k = 0; k < v->count; ++k) list[k] = (uint32_t)ssa_resolve_fast(values, (int32_t)list[k]);
      } else if (op == SO_CALL) {
        uint32_t *list = lists + v->list;
        for (uint32_t k = 0; k < v->count; ++k) list[3 * k] = (uint32_t)ssa_resolve_fast(values, (int32_t)list[3 * k]);
      } else if (op != SO_CONST && op != SO_PARAM && op != SO_FRAME && op != SO_SYMBOL) {
        v->a = ssa_resolve_fast(values, v->a);
        v->b = ssa_resolve_fast(values, v->b);
        v->c = ssa_resolve_fast(values, v->c);
      }
      items[kept++] = id;
    }
    block->values.count = kept;
    block->control = ssa_resolve_fast(values, block->control);
    block->control2 = ssa_resolve_fast(values, block->control2);
    block->control3 = ssa_resolve_fast(values, block->control3);
    block->control4 = ssa_resolve_fast(values, block->control4);
  }
}
/* Reverse postorder of reachable blocks; drops unreachable predecessors. */
static uint32_t ssa_successors(const Ssa *s, const SsaBlock *b) {
  switch (b->kind) {
  case SB_PLAIN: return 1;
  case SB_IF: return 2;
  case SB_SWITCH: return 1 + s->lists[b->table + 1];
  default: return 0;
  }
}
static uint32_t ssa_successor(const Ssa *s, const SsaBlock *b, uint32_t i) {
  if (b->kind == SB_SWITCH) return s->lists[b->table + 2 + i];
  return b->succ[i];
}
static uint32_t *ssa_order(Ssa *s, uint32_t *count) {
  uint32_t *order = ssa_keep(s, (s->block_count + 1) * sizeof(uint32_t));
  /* The DFS stack (two words per entry) and the postorder share one block. */
  uint32_t *stack = ssa_temp(s, (s->block_count + 1) * 3 * sizeof(uint32_t));
  if (!order || !stack) { ssa_out_of_memory(s); return NULL; }
  for (uint32_t i = 0; i < s->block_count; ++i) { s->blocks[i].reachable = false; s->blocks[i].order = UINT32_MAX; }
  uint32_t top = 0, n = 0;
  stack[top++] = 0; stack[top++] = 0;
  s->blocks[0].reachable = true;
  uint32_t *post = stack + 2 * (s->block_count + 1), posts = 0;
  while (top) {
    uint32_t b = stack[top - 2], next = stack[top - 1];
    SsaBlock *block = &s->blocks[b];
    if (next < ssa_successors(s, block)) {
      stack[top - 1] = next + 1;
      /* Visit a loop's exit before its body, so the body precedes the exit
         and the join after it in reverse postorder. Live intervals then end
         before the join instead of spanning it. */
      uint32_t pick = next;
      if (ssa_successors(s, block) == 2 && block->kind == SB_IF) {
        uint32_t first = ssa_successor(s, block, 0), second = ssa_successor(s, block, 1);
        if (first != UINT32_MAX && second != UINT32_MAX &&
            s->blocks[first].loop_depth > s->blocks[second].loop_depth) pick = 1 - next;
      }
      uint32_t succ = ssa_successor(s, block, pick);
      if (succ != UINT32_MAX && !s->blocks[succ].reachable) { s->blocks[succ].reachable = true; stack[top++] = succ; stack[top++] = 0; }
      continue;
    }
    post[posts++] = b;
    top -= 2;
  }
  for (uint32_t i = 0; i < posts; ++i) { order[n] = post[posts - 1 - i]; s->blocks[order[n]].order = n; ++n; }
  /* Remove unreachable predecessors together with their phi operands. */
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    uint32_t kept = 0;
    for (uint32_t p = 0; p < block->preds.count; ++p) {
      if (!s->blocks[block->preds.items[p]].reachable) continue;
      for (uint32_t k = 0; k < block->values.count; ++k) {
        SsaValue *v = &s->values[block->values.items[k]];
        if (v->op != SO_PHI) break;
        s->lists[v->list + kept] = s->lists[v->list + p];
      }
      block->preds.items[kept++] = block->preds.items[p];
    }
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->op != SO_PHI) break;
      v->count = kept;
    }
    block->preds.count = kept;
  }
  *count = n;
  return order;
}
/* Jump threading for a block that only branches on a phi of its own: a
   predecessor whose incoming value is a constant goes straight to the
   successor it selects, and any other branches on its incoming value
   itself, which is available at its end. A comparison used only there
   then fuses into the branch instead of being materialized and tested. */
static void ssa_replace(Ssa *s, uint32_t id, int32_t with);
/* Removes pred `from` of block b with its phi operands. A phi left with
   one incoming value becomes that value: an edge from a branch moves no
   phis. */
static void ssa_drop_pred(Ssa *s, uint32_t b, uint32_t from) {
  SsaBlock *block = &s->blocks[b];
  for (uint32_t j = 0; j < block->preds.count; ++j) {
    if (block->preds.items[j] != from) continue;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *phi = &s->values[block->values.items[k]];
      if (phi->op != SO_PHI) break;
      for (uint32_t p = j; p + 1 < phi->count; ++p) s->lists[phi->list + p] = s->lists[phi->list + p + 1];
      --phi->count;
    }
    for (uint32_t p = j; p + 1 < block->preds.count; ++p) block->preds.items[p] = block->preds.items[p + 1];
    --block->preds.count;
    break;
  }
  if (block->preds.count != 1) return;
  for (uint32_t k = 0; k < block->values.count; ++k) {
    uint32_t id = block->values.items[k];
    if (s->values[id].op != SO_PHI) break;
    ssa_replace(s, id, (int32_t)s->lists[s->values[id].list]);
  }
}
/* Loop unswitching, as LLVM's does without a profile: a loop that branches
   on a value computed before it runs as two copies, one per outcome, after
   a single test in the preheader. Only one small loop per function, whose
   exits are reached from the loop alone and see its values only through
   their phis, so no new phis are needed. */
static bool ssa_dominates(Ssa *s, uint32_t a, uint32_t b);
/* One use of a loop value after the loop: operand `index` of value `id`,
   or control `index` of block `id` when `control`; `at` is where it is used
   (a phi's predecessor). */
typedef struct { uint32_t id, index, at; bool control; } SsaOutsideUse;
/* LCSSA for one loop value: a phi in every exit, and one in a join whose
   predecessors each lie below an exit, then each use after the loop reads
   the phi that dominates it. False, changing nothing, when some use is
   below neither. */
static bool ssa_close_value(Ssa *s, const uint32_t *order, uint32_t n, const bool *inside, int32_t value,
                            const uint32_t *exits, uint32_t exit_count, bool apply) {
  SsaOutsideUse uses[64]; uint32_t count = 0;
  for (uint32_t q = 0; q < n; ++q) {
    uint32_t ob = order[q];
    if (inside[ob]) continue;
    SsaBlock *block = &s->blocks[ob];
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) {
      if (controls[c] != value) continue;
      if (count == 64) return false;
      uses[count++] = (SsaOutsideUse){ob, c, ob, true};
    }
    for (uint32_t m = 0; m < block->values.count; ++m) {
      uint32_t id = block->values.items[m];
      SsaValue *v = &s->values[id];
      uint32_t operands = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < operands; ++o) {
        if (*ssa_slots[o] != value) continue;
        uint32_t at = v->op == SO_PHI ? block->preds.items[o] : ob;
        if (inside[at]) continue;
        if (count == 64) return false;
        uses[count++] = (SsaOutsideUse){id, o, at, false};
      }
    }
  }
  if (!count) return true;
  /* Each use lies below one exit, or below the join. */
  uint32_t join = UINT32_MAX;
  for (uint32_t u = 0; u < count; ++u) {
    bool below = false;
    for (uint32_t e = 0; e < exit_count && !below; ++e) below = ssa_dominates(s, exits[e], uses[u].at);
    if (below) continue;
    uint32_t candidate = uses[u].at;
    for (unsigned depth = 0; depth < 64; ++depth) {
      SsaBlock *c = &s->blocks[candidate];
      bool fed = c->preds.count > 1;
      for (uint32_t p = 0; p < c->preds.count && fed; ++p) {
        bool from_exit = false;
        for (uint32_t e = 0; e < exit_count && !from_exit; ++e) from_exit = ssa_dominates(s, exits[e], c->preds.items[p]);
        fed = from_exit;
      }
      if (fed) break;
      if (c->idom == candidate || c->idom == UINT32_MAX) { candidate = UINT32_MAX; break; }
      candidate = c->idom;
    }
    if (candidate == UINT32_MAX || (join != UINT32_MAX && join != candidate)) return false;
    join = candidate;
  }
  if (exit_count > 16 || (join != UINT32_MAX && s->blocks[join].preds.count > 64)) return false;
  for (uint32_t e = 0; e < exit_count; ++e) if (s->blocks[exits[e]].preds.count > 64) return false;
  if (!apply) return true;
  /* The phis, then the rewrite. */
  int32_t exit_phis[16];
  uint8_t cls = s->values[value].cls;
  for (uint32_t e = 0; e < exit_count; ++e) {
    int32_t items[64];
    uint32_t preds = s->blocks[exits[e]].preds.count;
    if (preds > 64) return false;
    for (uint32_t p = 0; p < preds; ++p) items[p] = value;
    exit_phis[e] = ssa_new_phi(s, exits[e], cls);
    if (s->failed) return false;
    s->values[exit_phis[e]].list = ssa_list(s, items, preds);
    s->values[exit_phis[e]].count = preds;
  }
  int32_t join_phi = -1;
  if (join != UINT32_MAX) {
    int32_t items[64];
    uint32_t preds = s->blocks[join].preds.count;
    if (preds > 64) return false;
    for (uint32_t p = 0; p < preds; ++p)
      for (uint32_t e = 0; e < exit_count; ++e)
        if (ssa_dominates(s, exits[e], s->blocks[join].preds.items[p])) { items[p] = exit_phis[e]; break; }
    join_phi = ssa_new_phi(s, join, cls);
    if (s->failed) return false;
    s->values[join_phi].list = ssa_list(s, items, preds);
    s->values[join_phi].count = preds;
  }
  for (uint32_t u = 0; u < count; ++u) {
    int32_t with = -1;
    if (join != UINT32_MAX && ssa_dominates(s, join, uses[u].at)) with = join_phi;
    for (uint32_t e = 0; e < exit_count && with < 0; ++e)
      if (ssa_dominates(s, exits[e], uses[u].at)) with = exit_phis[e];
    if (with < 0) { s->failed = true; return false; }
    if (uses[u].control) {
      SsaBlock *block = &s->blocks[uses[u].id];
      int32_t *controls[4] = {&block->control, &block->control2, &block->control3, &block->control4};
      *controls[uses[u].index] = with;
    } else {
      ssa_operands(s, uses[u].id, ssa_slots, SSA_MAX_OPERANDS);
      *ssa_slots[uses[u].index] = with;
    }
  }
  return true;
}
/* A cloned #asm gets its own record: ssa_asm_assign may choose its
   registers differently from the original's. */
static bool ssa_clone_asm(Ssa *s, int32_t copy) {
  s->asm_blocks = ssa_grow(s, s->asm_blocks, &s->asm_capacity, s->asm_count + 1, sizeof(*s->asm_blocks));
  if (s->failed) return false;
  s->asm_blocks[s->asm_count] = s->asm_blocks[s->values[copy].aux];
  s->values[copy].aux = s->asm_count++;
  return true;
}
static bool ssa_unswitch(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->rv32 || s->ctx->t32) return false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) s->values[block->values.items[k]].block = order[i];
  }
  enum { UNSWITCH_VALUES = 192 };
  bool *inside = ssa_temp_zero(s, (size_t)(s->block_count + 1) * (sizeof(bool)));
  uint32_t *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  if (!inside || !work) { ssa_out_of_memory(s); return false; }
  bool done = false;
  for (uint32_t i = 0; i < n && !done && !s->failed; ++i) {
    uint32_t header = order[i];
    SsaBlock *h = &s->blocks[header];
    /* One entry from a plain preheader; the rest are back edges. */
    uint32_t preheader = UINT32_MAX, entries = 0, latches = 0;
    for (uint32_t p = 0; p < h->preds.count; ++p) {
      uint32_t pred = h->preds.items[p];
      if (s->blocks[pred].order < h->order) { preheader = pred; ++entries; }
      else ++latches;
    }
    if (entries != 1 || !latches || s->blocks[preheader].kind != SB_PLAIN) continue;
    /* The loop: blocks that reach a back edge without passing the header. */
    for (uint32_t b = 0; b < s->block_count; ++b) inside[b] = false;
    uint32_t top = 0, blocks = 0, values = 0;
    inside[header] = true;
    for (uint32_t p = 0; p < h->preds.count; ++p) {
      uint32_t pred = h->preds.items[p];
      if (pred != preheader && !inside[pred]) { inside[pred] = true; work[top++] = pred; }
    }
    bool fits = true;
    while (top && fits) {
      uint32_t x = work[--top];
      if (!ssa_dominates(s, header, x)) fits = false;
      SsaBlock *xb = &s->blocks[x];
      for (uint32_t p = 0; p < xb->preds.count; ++p) {
        uint32_t pred = xb->preds.items[p];
        if (!inside[pred]) { inside[pred] = true; work[top++] = pred; }
      }
    }
    int32_t condition = -1;
    uint32_t branch = UINT32_MAX;
    for (uint32_t j = 0; j < n && fits; ++j) {
      uint32_t b = order[j];
      if (!inside[b]) continue;
      SsaBlock *block = &s->blocks[b];
      ++blocks; values += block->values.count;
      if (block->kind == SB_SWITCH || block->kind == SB_RETURN) fits = false;
      for (uint32_t k = 0; k < block->values.count && fits; ++k) {
        SsaValue *v = &s->values[block->values.items[k]];
        if (v->op == SO_CALL && v->abi_group_count) fits = false;
        if (v->op == SO_CALL && v->cond) fits = false;
      }
      uint64_t constant;
      if (branch == UINT32_MAX && block->kind == SB_IF && block->control >= 0 && !ssa_is_const(s, block->control, &constant) &&
          !inside[s->values[block->control].block] && block->succ[0] != block->succ[1]) {
        branch = b; condition = block->control;
      }
    }
    if (!fits || branch == UINT32_MAX || values > UNSWITCH_VALUES) continue;
    /* Exits come only from the loop. */
    for (uint32_t j = 0; j < n && fits; ++j) {
      uint32_t b = order[j];
      SsaBlock *block = &s->blocks[b];
      if (!inside[b]) continue;
      for (unsigned k = 0; k < ssa_successors(s, block); ++k) {
        uint32_t succ = ssa_successor(s, block, k);
        if (succ == UINT32_MAX || inside[succ]) continue;
        SsaBlock *exit = &s->blocks[succ];
        for (uint32_t p = 0; p < exit->preds.count; ++p) if (!inside[exit->preds.items[p]]) fits = false;
      }
    }
    /* Loop values leave only through exit phis (LCSSA). */
    uint32_t exits[16], exit_count = 0;
    for (uint32_t j = 0; j < n && fits; ++j) {
      uint32_t b = order[j];
      SsaBlock *block = &s->blocks[b];
      if (inside[b] || !block->preds.count || !inside[block->preds.items[0]]) continue;
      if (exit_count == 16) fits = false;
      else exits[exit_count++] = b;
    }
    /* Check every value first: phis go in only once the loop will be cloned. */
    for (unsigned apply = 0; apply < 2 && fits && !s->failed; ++apply)
      for (uint32_t j = 0; j < n && fits && !s->failed; ++j) {
        uint32_t b = order[j];
        if (!inside[b]) continue;
        uint32_t original = s->blocks[b].values.count;
        for (uint32_t k = 0; k < original && fits && !s->failed; ++k) {
          int32_t value = (int32_t)s->blocks[b].values.items[k];
          if (s->values[value].cls != SC_NONE &&
              !ssa_close_value(s, order, n, inside, value, exits, exit_count, apply != 0)) fits = false;
        }
      }
    if (s->failed) break;
    if (!fits) continue;
    /* Clone blocks, then values, then remap operands, preds and successors. */
    uint32_t *block_map = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
    uint32_t value_base = s->value_count;
    uint32_t *value_map = ssa_temp(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
    if (!block_map || !value_map) { ssa_out_of_memory(s); break; }
    uint32_t original_blocks = s->block_count;
    for (uint32_t b = 0; b < original_blocks; ++b) block_map[b] = b;
    for (uint32_t v = 0; v < value_base; ++v) value_map[v] = v;
    for (uint32_t j = 0; j < n && !s->failed; ++j) {
      uint32_t b = order[j];
      if (!inside[b]) continue;
      uint32_t copy = ssa_block(s);
      if (s->failed) break;
      SsaBlock *source = &s->blocks[b], *target = &s->blocks[copy];
      SsaList kept_values = {0}, kept_preds = {0};
      *target = *source;
      target->values = kept_values; target->preds = kept_preds;
      block_map[b] = copy;
    }
    for (uint32_t j = 0; j < n && !s->failed; ++j) {
      uint32_t b = order[j];
      if (!inside[b]) continue;
      for (uint32_t k = 0; k < s->blocks[b].values.count && !s->failed; ++k) {
        uint32_t id = s->blocks[b].values.items[k];
        int32_t copy = ssa_value(s, block_map[b], SO_CONST, SC_INT, -1, -1, -1, 0, 0);
        if (s->failed) break;
        s->values[copy] = s->values[id];
        s->values[copy].block = block_map[b];
        SsaValue *v = &s->values[copy];
        uint32_t words = v->op == SO_PHI || v->op == SO_ASM ? v->count : v->op == SO_CALL ? 3 * v->count : 0;
        if (v->op == SO_ASM && !ssa_clone_asm(s, copy)) break;
        if (words) {
          int32_t *items = ssa_temp(s, words * sizeof(int32_t));
          if (!items) { ssa_out_of_memory(s); break; }
          for (uint32_t w = 0; w < words; ++w) items[w] = (int32_t)s->lists[s->values[copy].list + w];
          uint32_t list = ssa_list(s, items, words);
          s->values[copy].list = list;
        }
        value_map[id] = (uint32_t)copy;
        ssa_push(s, &s->blocks[block_map[b]].values, (uint32_t)copy);
      }
    }
    if (s->failed) { break; }
    for (uint32_t v = value_base; v < s->value_count; ++v) {
      uint32_t count = ssa_operands(s, v, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t q = 0; q < count; ++q)
        if (*ssa_slots[q] >= 0 && (uint32_t)*ssa_slots[q] < value_base) *ssa_slots[q] = (int32_t)value_map[*ssa_slots[q]];
    }
    for (uint32_t j = 0; j < n && !s->failed; ++j) {
      uint32_t b = order[j];
      SsaBlock *source = &s->blocks[b];
      if (inside[b]) {
        SsaBlock *copy = &s->blocks[block_map[b]];
        int32_t *controls[4] = {&copy->control, &copy->control2, &copy->control3, &copy->control4};
        for (unsigned c = 0; c < 4; ++c) if (*controls[c] >= 0) *controls[c] = (int32_t)value_map[*controls[c]];
        for (unsigned k = 0; k < 2; ++k) if (copy->succ[k] != UINT32_MAX) copy->succ[k] = block_map[copy->succ[k]];
        for (uint32_t p = 0; p < source->preds.count; ++p) {
          uint32_t pred = source->preds.items[p];
          ssa_push(s, &s->blocks[block_map[b]].preds, block_map[pred]);
        }
        continue;
      }
      /* An exit gains the copy's edges, with the copy's incoming values. */
      uint32_t preds = source->preds.count;
      bool exit = false;
      for (uint32_t p = 0; p < preds; ++p) if (inside[source->preds.items[p]]) exit = true;
      if (!exit) continue;
      for (uint32_t p = 0; p < preds && !s->failed; ++p) {
        uint32_t pred = s->blocks[b].preds.items[p];
        ssa_push(s, &s->blocks[b].preds, block_map[pred]);
      }
      for (uint32_t k = 0; k < s->blocks[b].values.count && !s->failed; ++k) {
        SsaValue *phi = &s->values[s->blocks[b].values.items[k]];
        if (phi->op != SO_PHI) break;
        int32_t *items = ssa_temp(s, 2 * preds * sizeof(int32_t));
        if (!items) { ssa_out_of_memory(s); break; }
        for (uint32_t p = 0; p < preds; ++p) {
          int32_t op = (int32_t)s->lists[phi->list + p];
          items[p] = op;
          items[preds + p] = op >= 0 && (uint32_t)op < value_base ? (int32_t)value_map[op] : op;
        }
        uint32_t list = ssa_list(s, items, 2 * preds);
        phi = &s->values[s->blocks[b].values.items[k]];
        phi->list = list; phi->count = 2 * preds;
      }
    }
    /* The preheader tests once: the original loop takes the true side. */
    uint32_t copy_header = block_map[header], copy_branch = block_map[branch];
    SsaBlock *pre = &s->blocks[preheader];
    pre->kind = SB_IF; pre->control = condition;
    pre->succ[0] = header; pre->succ[1] = copy_header;
    SsaBlock *ch = &s->blocks[copy_header];
    for (uint32_t p = 0; p < ch->preds.count; ++p) if (ch->preds.items[p] == block_map[preheader]) ch->preds.items[p] = preheader;
    uint32_t yes = s->blocks[branch].succ[0], no = s->blocks[branch].succ[1];
    s->blocks[branch].kind = SB_PLAIN; s->blocks[branch].control = -1;
    ssa_drop_pred(s, no, branch);
    uint32_t copy_yes = s->blocks[copy_branch].succ[0];
    s->blocks[copy_branch].kind = SB_PLAIN; s->blocks[copy_branch].control = -1;
    s->blocks[copy_branch].succ[0] = s->blocks[copy_branch].succ[1];
    ssa_drop_pred(s, copy_yes, copy_branch);
    (void)yes;
    done = true;
    if (s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: loop unswitched (%u blocks)\n", s->f->name, blocks);
  }
  return done;
}
/* Counter replacement, as LLVM's loop strength reduction does: when the
   counter i (step 1, from a start no greater than the bound) is otherwise
   only compared unsigned against a constant bound N, and the header tests
   it on every iteration, i < N becomes j < N * c for the reduced j = i * c.
   No value of i reaches past N, and N * c does not wrap, so the order of
   every compared pair is kept; i itself then dies. */
static void ssa_replace_counter(Ssa *s, const uint32_t *order, uint32_t n, uint32_t header, uint32_t entry_block,
                                int32_t phi, int32_t next, int32_t reduced, int32_t advanced, int32_t start,
                                uint64_t step, uint64_t factor) {
  uint64_t first, bound = 0, scaled;
  if (step != 1 || !ssa_is_const(s, start, &first)) return;
  uint32_t compares[16], count = 0;
  bool tested = false, have_bound = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) if (controls[c] == phi || controls[c] == next) return;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->dead || (int32_t)id == next || (int32_t)id == phi) continue;
      uint32_t operands = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      bool uses = false;
      for (uint32_t o = 0; o < operands; ++o) uses |= *ssa_slots[o] == phi || *ssa_slots[o] == next;
      if (!uses) continue;
      uint64_t limit;
      if (v->op != SO_CMP || (v->cond != CC_B && v->cond != CC_AE) || (v->a != phi && v->a != next) ||
          !ssa_is_const(s, v->b, &limit) || count == 16) return;
      if (have_bound && limit != bound) return;
      bound = limit; have_bound = true;
      compares[count++] = id;
      if (order[i] == header) tested = true;
    }
  }
  /* The phi's own operands are next and the start; next feeds only the phi. */
  if (!count || !tested || first > bound || __builtin_mul_overflow(bound, factor, &scaled)) return;
  int32_t limit = ssa_value(s, entry_block, SO_CONST, SC_INT, -1, -1, -1, (int64_t)scaled, 0);
  if (s->failed) return;
  ssa_push(s, &s->blocks[entry_block].values, (uint32_t)limit);
  if (s->failed) return;
  for (uint32_t i = 0; i < count; ++i) {
    SsaValue *v = &s->values[compares[i]];
    v->a = v->a == phi ? reduced : advanced;
    v->b = limit;
  }
}
/* Strength reduction: in a loop whose header carries i = phi(start, i + step),
   each i * c with a constant c that is no power of two becomes a phi of its
   own, j = phi(start * c, j + step * c). Wrapping arithmetic keeps j equal to
   i * c at every point the header dominates, so a multiply per iteration
   becomes an add. */
static bool ssa_strength(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t header = order[i];
    if (s->blocks[header].preds.count != 2) continue;
    uint32_t phis = 0;
    while (phis < s->blocks[header].values.count && s->values[s->blocks[header].values.items[phis]].op == SO_PHI) ++phis;
    for (uint32_t k = 0; k < phis && !s->failed; ++k) {
      SsaBlock *h = &s->blocks[header];
      int32_t phi = (int32_t)h->values.items[k];
      SsaValue *v = &s->values[phi];
      if (v->dead || v->cls != SC_INT || v->count != 2) continue;
      unsigned back = s->blocks[h->preds.items[0]].order >= h->order ? 0 : 1;
      uint32_t entry_block = h->preds.items[1 - back], back_block = h->preds.items[back];
      if (s->blocks[entry_block].order >= h->order || s->blocks[back_block].order < h->order) continue;
      int32_t start = ssa_resolve(s, (int32_t)s->lists[v->list + 1 - back]);
      int32_t next = ssa_resolve(s, (int32_t)s->lists[v->list + back]);
      uint64_t step, c, first;
      if (next < 0 || s->values[next].op != SO_ADD) continue;
      if (!(s->values[next].a == phi && ssa_is_const(s, s->values[next].b, &step)) &&
          !(s->values[next].b == phi && ssa_is_const(s, s->values[next].a, &step))) continue;
      uint32_t next_block = s->values[next].block;
      int32_t reduced = -1, advanced = -1;
      uint64_t factor = 0;
      for (uint32_t b = 0; b < n && !s->failed; ++b) {
        SsaBlock *block = &s->blocks[order[b]];
        for (uint32_t q = 0; q < block->values.count && !s->failed; ++q) {
          uint32_t id = block->values.items[q];
          SsaValue *m = &s->values[id];
          if (m->dead || m->op != SO_MUL || m->cls != SC_INT) continue;
          if (!(m->a == phi && ssa_is_const(s, m->b, &c)) && !(m->b == phi && ssa_is_const(s, m->a, &c))) continue;
          if (c < 3 || !(c & (c - 1)) || (reduced >= 0 && c != factor)) continue;
          if (reduced < 0) {
            /* j's start in the entry block, its step after i's. */
            int32_t initial;
            if (ssa_is_const(s, start, &first)) initial = ssa_value(s, entry_block, SO_CONST, SC_INT, -1, -1, -1, (int64_t)(first * c), 0);
            else {
              int32_t multiplier = ssa_value(s, entry_block, SO_CONST, SC_INT, -1, -1, -1, (int64_t)c, 0);
              if (!s->failed) ssa_push(s, &s->blocks[entry_block].values, (uint32_t)multiplier);
              initial = ssa_value(s, entry_block, SO_MUL, SC_INT, start, multiplier, -1, 0, 0);
            }
            if (!s->failed) ssa_push(s, &s->blocks[entry_block].values, (uint32_t)initial);
            reduced = ssa_new_phi(s, header, SC_INT);
            int32_t increment = ssa_value(s, next_block, SO_CONST, SC_INT, -1, -1, -1, (int64_t)(step * c), 0);
            if (!s->failed) ssa_push(s, &s->blocks[next_block].values, (uint32_t)increment);
            advanced = ssa_value(s, next_block, SO_ADD, SC_INT, reduced, increment, -1, 0, 0);
            if (!s->failed) ssa_push(s, &s->blocks[next_block].values, (uint32_t)advanced);
            if (s->failed) return changed;
            int32_t items[2];
            items[1 - back] = initial; items[back] = advanced;
            s->values[reduced].list = ssa_list(s, items, 2);
            s->values[reduced].count = 2;
            factor = c;
            ++phis; ++k; /* the new phi leads the header */
            block = &s->blocks[order[b]];
          }
          ssa_replace(s, id, reduced);
          changed = true;
        }
      }
      if (reduced >= 0) ssa_replace_counter(s, order, n, header, entry_block, phi, next, reduced, advanced, start, step, factor);
    }
  }
  if (changed && s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: loop multiplies strength-reduced\n", s->f->name);
  return changed;
}
static void ssa_thread_edge(Ssa *s, uint32_t from, uint32_t via, uint32_t to) {
  SsaBlock *target = &s->blocks[to];
  uint32_t index = UINT32_MAX;
  for (uint32_t p = 0; p < target->preds.count; ++p) if (target->preds.items[p] == via) { index = p; break; }
  ssa_push(s, &target->preds, from);
  if (s->failed || index == UINT32_MAX) { s->failed = true; return; }
  for (uint32_t k = 0; k < target->values.count; ++k) {
    SsaValue *phi = &s->values[target->values.items[k]];
    if (phi->op != SO_PHI) break;
    int32_t items[256];
    if (phi->count >= 256) { s->failed = true; return; }
    for (uint32_t p = 0; p < phi->count; ++p) items[p] = (int32_t)s->lists[phi->list + p];
    items[phi->count] = items[index];
    uint32_t list = ssa_list(s, items, phi->count + 1);
    if (s->failed) return;
    phi = &s->values[target->values.items[k]];
    phi->list = list; phi->count++;
  }
}
static void ssa_drop_pred_edge(Ssa *s, uint32_t block_id, uint32_t pred_index) {
  SsaBlock *block = &s->blocks[block_id];
  if (pred_index >= block->preds.count) return;
  for (uint32_t p = pred_index; p + 1 < block->preds.count; ++p)
    block->preds.items[p] = block->preds.items[p + 1];
  --block->preds.count;
  for (uint32_t k = 0; k < block->values.count; ++k) {
    SsaValue *phi = &s->values[block->values.items[k]];
    if (phi->op != SO_PHI) break;
    if (pred_index < phi->count) {
      for (uint32_t p = pred_index; p + 1 < phi->count; ++p)
        s->lists[phi->list + p] = s->lists[phi->list + p + 1];
      --phi->count;
    }
  }
}
static void ssa_collapse_single_phis(Ssa *s, uint32_t block_id) {
  SsaBlock *block = &s->blocks[block_id];
  if (block->preds.count != 1) return;
  for (uint32_t k = 0; k < block->values.count; ++k) {
    uint32_t id = block->values.items[k];
    if (s->values[id].op != SO_PHI) break;
    if (s->values[id].count == 1)
      ssa_replace(s, id, (int32_t)s->lists[s->values[id].list]);
  }
}
static bool ssa_condition_holds(Cond cond, uint64_t a, uint64_t b);
static bool ssa_cloneable_op(uint8_t op) {
  switch (op) {
  case SO_CONST: case SO_COPY: case SO_ADD: case SO_SUB: case SO_MUL:
  case SO_AND: case SO_OR: case SO_XOR: case SO_SHL: case SO_SHR: case SO_SAR:
  case SO_NEG: case SO_NOT: case SO_EXT: case SO_CMP: case SO_FCMP:
  case SO_FADD: case SO_FSUB: case SO_FMUL: case SO_FDIV: case SO_FNEG:
  case SO_LEA: case SO_LOAD: case SO_STORE: case SO_CHECK: case SO_SELECT:
  case SO_ADDO: case SO_SUBO: case SO_MULO: case SO_DIV: case SO_REM:
    return true;
  default:
    return false;
  }
}
/* Whether redirecting an edge from `from -> b` directly to `to` (with `to`'s
   own phis updated via `map`) leaves no direct use of any value defined in `b`
   reachable from `to` without first re-entering `b`. */
static bool ssa_can_bypass_block(Ssa *s, uint32_t b, uint32_t to) {
  SsaMark mark = ssa_mark(s);
  uint8_t *seen = ssa_temp_zero(s, s->block_count + 1);
  uint32_t *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  if (!seen || !work) { ssa_rewind(s, mark); return false; }
  uint32_t top = 0;
  seen[to] = 1;
  work[top++] = to;
  bool ok = true;
  while (top && ok) {
    uint32_t x = work[--top];
    if (x == b) continue;
    SsaBlock *xb = &s->blocks[x];
    int32_t controls[4] = {xb->control, xb->control2, xb->control3, xb->control4};
    for (unsigned c = 0; c < 4 && ok; ++c) {
      int32_t op = ssa_resolve(s, controls[c]);
      if (op >= 0 && !s->values[op].dead && s->values[op].block == b) ok = false;
    }
    for (uint32_t k = 0; k < xb->values.count && ok; ++k) {
      uint32_t uid = xb->values.items[k];
      SsaValue *u = &s->values[uid];
      if (u->dead) continue;
      if (u->op == SO_PHI) {
        for (uint32_t p = 0; p < u->count && p < xb->preds.count && ok; ++p) {
          if (x == to && xb->preds.items[p] == b) continue;
          int32_t op = ssa_resolve(s, (int32_t)s->lists[u->list + p]);
          if (op >= 0 && !s->values[op].dead && s->values[op].block == b) ok = false;
        }
      } else {
        uint32_t c = ssa_operands(s, uid, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t q = 0; q < c && ok; ++q) {
          int32_t op = ssa_resolve(s, *ssa_slots[q]);
          if (op >= 0 && !s->values[op].dead && s->values[op].block == b) ok = false;
        }
      }
    }
    uint32_t sc = ssa_successors(s, xb);
    for (uint32_t si = 0; si < sc && ok; ++si) {
      uint32_t next = ssa_successor(s, xb, si);
      if (next < s->block_count && next != b && !seen[next]) {
        seen[next] = 1;
        work[top++] = next;
      }
    }
  }
  ssa_rewind(s, mark);
  return ok;
}
/* A jump table on a phi of its own block, as `case kind(value)` has once
   `kind` expands to `if value == nil { .Missing } else { value.kind }`:
   each predecessor whose incoming value is a constant goes straight to the
   arm that constant selects. The other arms then have only the predecessors
   that read the field, so the nil test and the alignment check before that
   read dominate them and their own checks of `value` fold away. The block
   may hold only phis and constants, and the arm may use nothing else of it
   (ssa_can_bypass_block); its phis take the value the bypassed edge brought. */
static bool ssa_thread_switch(Ssa *s, uint32_t b) {
  SsaBlock *block = &s->blocks[b];
  if (!block->reachable || block->kind != SB_SWITCH || block->preds.count < 2) return false;
  int32_t phi_id = ssa_resolve(s, block->control);
  if (phi_id < 0 || s->values[phi_id].dead || s->values[phi_id].op != SO_PHI || s->values[phi_id].block != b ||
      s->values[phi_id].count != block->preds.count)
    return false;
  for (uint32_t k = 0; k < block->values.count; ++k) {
    SsaValue *v = &s->values[block->values.items[k]];
    if (!v->dead && v->op != SO_PHI && v->op != SO_CONST) return false;
  }
  uint64_t minimum_bits = 0;
  if (!ssa_is_const(s, ssa_resolve(s, block->control2), &minimum_bits)) return false;
  bool changed = false;
  for (uint32_t j = block->preds.count; j-- > 0 && !s->failed;) {
    block = &s->blocks[b];
    if (block->preds.count <= 1) break;
    uint32_t from = block->preds.items[j];
    if (from == b) continue;
    SsaBlock *pred = &s->blocks[from];
    unsigned edge;
    if (pred->kind == SB_PLAIN && pred->succ[0] == b) edge = 0;
    else if (pred->kind == SB_IF && pred->succ[0] != pred->succ[1] && (pred->succ[0] == b || pred->succ[1] == b))
      edge = pred->succ[0] == b ? 0 : 1;
    else continue;
    uint64_t value;
    if (!ssa_is_const(s, ssa_resolve(s, (int32_t)s->lists[s->values[phi_id].list + j]), &value)) continue;
    uint64_t slot = value - minimum_bits;
    uint32_t entries = s->lists[block->table + 1];
    uint32_t to = slot < entries ? s->lists[block->table + 3 + slot] : s->lists[block->table + 2];
    if (to == b || to == from || to >= s->block_count) continue;
    SsaBlock *tb = &s->blocks[to];
    uint32_t via = UINT32_MAX;
    bool already = false;
    for (uint32_t p = 0; p < tb->preds.count; ++p) {
      if (tb->preds.items[p] == b && via == UINT32_MAX) via = p;
      if (tb->preds.items[p] == from) already = true;
    }
    if (via == UINT32_MAX || already || !ssa_can_bypass_block(s, b, to)) continue;
    /* The arm's phis take what the edge from b carried: a phi of b gives
       its incoming value from `from`; a value of b, other than a phi, cannot
       be carried. */
    bool carried = true;
    for (uint32_t k = 0; k < tb->values.count && carried; ++k) {
      SsaValue *tp = &s->values[tb->values.items[k]];
      if (tp->op != SO_PHI) break;
      if (tp->dead) continue;
      int32_t in = ssa_resolve(s, (int32_t)s->lists[tp->list + via]);
      if (tp->count >= 255 || (in >= 0 && s->values[in].block == b && s->values[in].op != SO_PHI && !s->values[in].dead))
        carried = false;
    }
    if (!carried) continue;
    for (uint32_t k = 0; k < s->blocks[to].values.count && !s->failed; ++k) {
      SsaValue *tp = &s->values[s->blocks[to].values.items[k]];
      if (tp->op != SO_PHI) break;
      if (tp->dead) continue;
      int32_t items[256];
      for (uint32_t p = 0; p < tp->count; ++p) items[p] = (int32_t)s->lists[tp->list + p];
      int32_t in = ssa_resolve(s, items[via]);
      if (in >= 0 && s->values[in].block == b && s->values[in].op == SO_PHI && !s->values[in].dead)
        in = ssa_resolve(s, (int32_t)s->lists[s->values[in].list + j]);
      items[tp->count] = in;
      uint32_t list = ssa_list(s, items, tp->count + 1);
      if (s->failed) return changed;
      tp = &s->values[s->blocks[to].values.items[k]];
      tp->list = list; tp->count++;
    }
    ssa_push(s, &s->blocks[to].preds, from);
    if (s->failed) return changed;
    s->blocks[from].succ[edge] = to;
    ssa_drop_pred_edge(s, b, j);
    changed = true;
  }
  if (changed && s->blocks[b].preds.count == 1) ssa_collapse_single_phis(s, b);
  return changed;
}
/* Thread and specialize branches on constant-set phis (e.g. state machines and
   unrolled short loops whose count comes from a multi-way if/else chain). */
static bool ssa_thread_const_phis(Ssa *s) {
  if (s->ctx->debug_mode || !ssa_pass_on("thread_const_phis") || s->block_count > 2048) return false;
  bool any_changed = false;
  uint32_t total_cloned = 0;
  for (unsigned iter = 0; iter < 24 && !s->failed; ++iter) {
    uint32_t n = 0;
    uint32_t *order = ssa_order(s, &n);
    if (!order || s->failed) break;
    /* Keep value->block accurate for all reachable blocks. */
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      for (uint32_t k = 0; k < block->values.count; ++k)
        s->values[block->values.items[k]].block = order[i];
    }
    bool changed = false;
    /* Collapse trivial single-predecessor plain edges a -> b so cascaded
       constant-phi branches expose the next test in the same block. */
    if (iter > 0) {
      for (uint32_t i = 0; i < n && !s->failed; ++i) {
        uint32_t a = order[i];
        SsaBlock *ab = &s->blocks[a];
        if (!ab->reachable || ab->kind != SB_PLAIN) continue;
        uint32_t b = ab->succ[0];
        if (b == a || b >= s->block_count) continue;
        SsaBlock *bb = &s->blocks[b];
        if (bb->preds.count != 1 || bb->preds.items[0] != a || bb->kind == SB_SWITCH) continue;
        if (bb->kind == SB_IF && bb->succ[0] == bb->succ[1]) continue;
        ssa_collapse_single_phis(s, b);
        for (uint32_t k = 0; k < bb->values.count && !s->failed; ++k) {
          uint32_t vid = bb->values.items[k];
          if (s->values[vid].dead || s->values[vid].op == SO_PHI) continue;
          s->values[vid].block = a;
          ssa_push(s, &s->blocks[a].values, vid);
        }
        if (s->failed) break;
        ab = &s->blocks[a]; bb = &s->blocks[b];
        ab->kind = bb->kind;
        ab->succ[0] = bb->succ[0]; ab->succ[1] = bb->succ[1];
        ab->control = bb->control; ab->control2 = bb->control2;
        ab->control3 = bb->control3; ab->control4 = bb->control4;
        ab->table = bb->table;
        uint32_t sc = ssa_successors(s, ab);
        for (uint32_t si = 0; si < sc; ++si) {
          uint32_t succ = ssa_successor(s, ab, si);
          if (succ >= s->block_count) continue;
          SsaBlock *sb = &s->blocks[succ];
          for (uint32_t p = 0; p < sb->preds.count; ++p)
            if (sb->preds.items[p] == b) sb->preds.items[p] = a;
        }
        bb->values.count = 0; bb->preds.count = 0;
        bb->kind = SB_EXIT; bb->control = -1; bb->reachable = false;
        changed = true;
      }
      if (changed) {
        ssa_resolve_all(s);
        any_changed = true;
        continue;
      }
    }
    uint32_t *uses = ssa_temp_zero(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
    if (!uses) { ssa_out_of_memory(s); break; }
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
      for (unsigned c = 0; c < 4; ++c) {
        int32_t r = ssa_resolve(s, controls[c]);
        if (r >= 0) ++uses[r];
      }
      for (uint32_t k = 0; k < block->values.count; ++k) {
        uint32_t vid = block->values.items[k];
        if (s->values[vid].dead) continue;
        uint32_t c = ssa_operands(s, vid, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t j = 0; j < c; ++j) {
          int32_t r = ssa_resolve(s, *ssa_slots[j]);
          if (r >= 0) ++uses[r];
        }
      }
    }
    /* Flatten phi-only plain join blocks m -> b (from nested if/else-if chains)
       directly into b so all constant incoming arms meet at b's branch. */
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      uint32_t m = order[i];
      SsaBlock *mb = &s->blocks[m];
      if (!mb->reachable || mb->kind != SB_PLAIN || mb->preds.count < 2) continue;
      uint32_t b = mb->succ[0];
      if (b == m || b >= s->block_count) continue;
      SsaBlock *bb = &s->blocks[b];
      if (!bb->reachable || bb->preds.count < 2) continue;
      if (bb->preds.count - 1 + mb->preds.count > 255) continue;
      /* Check m holds only phis and has a single edge to b. */
      bool phis_only = true;
      for (uint32_t k = 0; k < mb->values.count; ++k) {
        SsaValue *v = &s->values[mb->values.items[k]];
        if (!v->dead && v->op != SO_PHI) { phis_only = false; break; }
      }
      if (!phis_only) continue;
      uint32_t via_idx = UINT32_MAX, via_hits = 0;
      for (uint32_t p = 0; p < bb->preds.count; ++p)
        if (bb->preds.items[p] == m) { via_idx = p; ++via_hits; }
      if (via_hits != 1) continue;
      /* Ensure no pred of m is m, b, SB_SWITCH, or already a pred of b. */
      bool preds_ok = true;
      for (uint32_t p = 0; p < mb->preds.count && preds_ok; ++p) {
        uint32_t mp = mb->preds.items[p];
        if (mp == m || mp == b || s->blocks[mp].kind == SB_SWITCH) { preds_ok = false; break; }
        for (uint32_t q = 0; q < bb->preds.count; ++q)
          if (bb->preds.items[q] == mp) { preds_ok = false; break; }
      }
      if (!preds_ok) continue;
      /* Every phi in m must only be used by b's phis at via_idx. */
      bool phi_uses_ok = true;
      for (uint32_t k = 0; k < mb->values.count && phi_uses_ok; ++k) {
        uint32_t qid = mb->values.items[k];
        SsaValue *qv = &s->values[qid];
        if (qv->dead) continue;
        if (qv->count != mb->preds.count) { phi_uses_ok = false; break; }
        uint32_t b_uses = 0;
        for (uint32_t bk = 0; bk < bb->values.count; ++bk) {
          SsaValue *bp = &s->values[bb->values.items[bk]];
          if (bp->op != SO_PHI) break;
          if (!bp->dead && via_idx < bp->count && ssa_resolve(s, (int32_t)s->lists[bp->list + via_idx]) == (int32_t)qid)
            ++b_uses;
        }
        if (b_uses != uses[qid]) phi_uses_ok = false;
      }
      if (!phi_uses_ok) continue;
      /* Redirect m's predecessors to b and splice m's phis into b's phis. */
      uint32_t m_preds = mb->preds.count;
      for (uint32_t p = 0; p < m_preds; ++p) {
        SsaBlock *pb = &s->blocks[mb->preds.items[p]];
        if (pb->kind == SB_PLAIN && pb->succ[0] == m) pb->succ[0] = b;
        else if (pb->kind == SB_IF) {
          if (pb->succ[0] == m) pb->succ[0] = b;
          if (pb->succ[1] == m) pb->succ[1] = b;
        }
      }
      bb->preds.items[via_idx] = mb->preds.items[0];
      for (uint32_t p = 1; p < m_preds && !s->failed; ++p)
        ssa_push(s, &s->blocks[b].preds, mb->preds.items[p]);
      if (s->failed) break;
      bb = &s->blocks[b]; mb = &s->blocks[m];
      for (uint32_t bk = 0; bk < bb->values.count && !s->failed; ++bk) {
        SsaValue *bp = &s->values[bb->values.items[bk]];
        if (bp->op != SO_PHI) break;
        int32_t items[256];
        uint32_t old_count = bp->count;
        for (uint32_t p = 0; p < old_count; ++p) items[p] = (int32_t)s->lists[bp->list + p];
        int32_t orig = ssa_resolve(s, items[via_idx]);
        bool from_m = orig >= 0 && !s->values[orig].dead && s->values[orig].op == SO_PHI && s->values[orig].block == m;
        items[via_idx] = from_m ? ssa_resolve(s, (int32_t)s->lists[s->values[orig].list]) : orig;
        for (uint32_t p = 1; p < m_preds; ++p)
          items[old_count + p - 1] = from_m ? ssa_resolve(s, (int32_t)s->lists[s->values[orig].list + p]) : orig;
        uint32_t list = ssa_list(s, items, old_count + m_preds - 1);
        if (s->failed) break;
        bp = &s->values[bb->values.items[bk]];
        bp->list = list; bp->count = old_count + m_preds - 1;
      }
      mb = &s->blocks[m];
      for (uint32_t k = 0; k < mb->values.count; ++k) s->values[mb->values.items[k]].dead = true;
      mb->values.count = 0; mb->preds.count = 0;
      mb->kind = SB_EXIT; mb->control = -1; mb->reachable = false;
      changed = true;
    }
    if (changed) {
      ssa_resolve_all(s);
      any_changed = true;
      continue;
    }
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      uint32_t b = order[i];
      SsaBlock *block = &s->blocks[b];
      if (!block->reachable || block->kind != SB_IF || block->control < 0) continue;
      uint32_t yes = block->succ[0], no = block->succ[1];
      if (yes == no || yes == b || no == b) continue;
      int32_t ctrl = ssa_resolve(s, block->control);
      if (ctrl < 0 || s->values[ctrl].dead) continue;
      /* Fold branches whose condition became constant after collapsing phis. */
      uint64_t cv0, cv1;
      bool folded = false, fold_res = false;
      if (ssa_is_const(s, ctrl, &cv0)) {
        folded = true; fold_res = cv0 != 0;
      } else if (s->values[ctrl].op == SO_CMP &&
                 ssa_is_const(s, ssa_resolve(s, s->values[ctrl].a), &cv0) &&
                 ssa_is_const(s, ssa_resolve(s, s->values[ctrl].b), &cv1)) {
        folded = true; fold_res = ssa_condition_holds(s->values[ctrl].cond, cv0, cv1);
      }
      if (folded) {
        uint32_t keep = fold_res ? yes : no, drop = fold_res ? no : yes;
        block->kind = SB_PLAIN; block->succ[0] = keep; block->succ[1] = UINT32_MAX; block->control = -1;
        SsaBlock *db = &s->blocks[drop];
        for (uint32_t p = db->preds.count; p-- > 0;)
          if (db->preds.items[p] == b) { ssa_drop_pred_edge(s, drop, p); break; }
        if (db->preds.count == 1) ssa_collapse_single_phis(s, drop);
        changed = true;
        continue;
      }
      if (block->preds.count < 2 || s->values[ctrl].block != b) continue;
      int32_t phi_id = -1, cmp_id = -1;
      bool phi_is_a = true;
      uint64_t cmp_const = 0;
      uint8_t cmp_cond = 0;
      if (s->values[ctrl].op == SO_PHI) {
        phi_id = ctrl;
      } else if (s->values[ctrl].op == SO_CMP && uses[ctrl] == 1) {
        SsaValue *cv = &s->values[ctrl];
        int32_t ca = ssa_resolve(s, cv->a), cb = ssa_resolve(s, cv->b);
        if (ca >= 0 && !s->values[ca].dead && s->values[ca].op == SO_PHI && s->values[ca].block == b &&
            ssa_is_const(s, cb, &cmp_const)) {
          phi_id = ca; cmp_id = ctrl; phi_is_a = true; cmp_cond = cv->cond;
        } else if (cb >= 0 && !s->values[cb].dead && s->values[cb].op == SO_PHI && s->values[cb].block == b &&
                   ssa_is_const(s, ca, &cmp_const)) {
          phi_id = cb; cmp_id = ctrl; phi_is_a = false; cmp_cond = cv->cond;
        } else continue;
      } else continue;
      if (s->values[phi_id].count != block->preds.count) continue;
      /* Check A: if every incoming constant evaluates to the same branch target,
         fold the branch directly. */
      bool all_same = true, first_res = false;
      for (uint32_t p = 0; p < block->preds.count; ++p) {
        int32_t inc = ssa_resolve(s, (int32_t)s->lists[s->values[phi_id].list + p]);
        uint64_t cval;
        if (!ssa_is_const(s, inc, &cval)) { all_same = false; break; }
        bool res = cmp_id < 0 ? (cval != 0)
                              : ssa_condition_holds(cmp_cond, phi_is_a ? cval : cmp_const, phi_is_a ? cmp_const : cval);
        if (p == 0) first_res = res;
        else if (res != first_res) { all_same = false; break; }
      }
      if (all_same) {
        uint32_t keep = first_res ? yes : no, drop = first_res ? no : yes;
        block->kind = SB_PLAIN; block->succ[0] = keep; block->succ[1] = UINT32_MAX; block->control = -1;
        SsaBlock *db = &s->blocks[drop];
        for (uint32_t p = db->preds.count; p-- > 0;)
          if (db->preds.items[p] == b) { ssa_drop_pred_edge(s, drop, p); break; }
        if (db->preds.count == 1) ssa_collapse_single_phis(s, drop);
        changed = true;
        continue;
      }
      /* Check B: thread/specialize constant incoming edges whose target does not
         directly use values defined in `b`. */
      uint32_t body_ops = 0;
      bool body_ok = true;
      for (uint32_t k = 0; k < block->values.count; ++k) {
        uint32_t vid = block->values.items[k];
        SsaValue *v = &s->values[vid];
        if (v->dead || v->op == SO_PHI || (int32_t)vid == cmp_id) continue;
        if (!ssa_cloneable_op(v->op)) { body_ok = false; break; }
        ++body_ops;
      }
      if (!body_ok || body_ops > 24) continue;
      bool can_yes = false, can_no = false, checked_yes = false, checked_no = false;
      for (uint32_t j = block->preds.count; j-- > 0 && !s->failed;) {
        block = &s->blocks[b];
        if (block->preds.count <= 1 || total_cloned + body_ops > 96) break;
        uint32_t from = block->preds.items[j];
        SsaBlock *pred = &s->blocks[from];
        if (from == b || pred->kind != SB_PLAIN || pred->succ[0] != b) continue;
        int32_t inc = ssa_resolve(s, (int32_t)s->lists[s->values[phi_id].list + j]);
        uint64_t cval;
        if (!ssa_is_const(s, inc, &cval)) continue;
        bool res = cmp_id < 0 ? (cval != 0)
                              : ssa_condition_holds(cmp_cond, phi_is_a ? cval : cmp_const, phi_is_a ? cmp_const : cval);
        uint32_t to = res ? yes : no;
        if (to == b || to == from) continue;
        bool bypass;
        if (res) { if (!checked_yes) { can_yes = ssa_can_bypass_block(s, b, yes); checked_yes = true; } bypass = can_yes; }
        else { if (!checked_no) { can_no = ssa_can_bypass_block(s, b, no); checked_no = true; } bypass = can_no; }
        if (!bypass) continue;
        /* Check `to` has room in its phis. */
        SsaBlock *tb = &s->blocks[to];
        uint32_t via_idx = UINT32_MAX;
        for (uint32_t p = 0; p < tb->preds.count; ++p)
          if (tb->preds.items[p] == b) { via_idx = p; break; }
        if (via_idx == UINT32_MAX) continue;
        bool phi_room = true;
        for (uint32_t k = 0; k < tb->values.count; ++k) {
          SsaValue *tp = &s->values[tb->values.items[k]];
          if (tp->op != SO_PHI) break;
          if (tp->count >= 255) { phi_room = false; break; }
        }
        if (!phi_room) continue;
        /* Map every value in `b`: phis -> incoming from `from`, body ops -> cloned into `from`. */
        uint32_t bcount = block->values.count;
        int32_t map_orig[64], map_new[64];
        uint32_t map_n = 0;
        if (bcount > 64) continue;
        for (uint32_t k = 0; k < bcount && !s->failed; ++k) {
          uint32_t vid = s->blocks[b].values.items[k];
          SsaValue *v = &s->values[vid];
          if (v->dead || (int32_t)vid == cmp_id) continue;
          if (v->op == SO_PHI) {
            map_orig[map_n] = (int32_t)vid;
            map_new[map_n] = ssa_resolve(s, (int32_t)s->lists[v->list + j]);
            ++map_n;
          } else {
            int32_t copy = ssa_value(s, from, SO_CONST, SC_INT, -1, -1, -1, 0, 0);
            if (s->failed) break;
            s->values[copy] = s->values[vid];
            s->values[copy].block = from;
            uint32_t oc = ssa_operands(s, (uint32_t)copy, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t q = 0; q < oc; ++q) {
              int32_t op = ssa_resolve(s, *ssa_slots[q]);
              for (uint32_t m = 0; m < map_n; ++m)
                if (map_orig[m] == op) { op = map_new[m]; break; }
              *ssa_slots[q] = op;
            }
            ssa_push(s, &s->blocks[from].values, (uint32_t)copy);
            map_orig[map_n] = (int32_t)vid;
            map_new[map_n] = copy;
            ++map_n;
            ++total_cloned;
          }
        }
        if (s->failed) break;
        s->blocks[from].succ[0] = to;
        /* Append `from` to `to->preds` and mapped incoming values to `to`'s phis. */
        ssa_push(s, &s->blocks[to].preds, from);
        if (s->failed) break;
        for (uint32_t k = 0; k < s->blocks[to].values.count && !s->failed; ++k) {
          SsaValue *tp = &s->values[s->blocks[to].values.items[k]];
          if (tp->op != SO_PHI) break;
          int32_t items[256];
          for (uint32_t p = 0; p < tp->count; ++p) items[p] = (int32_t)s->lists[tp->list + p];
          int32_t val = ssa_resolve(s, items[via_idx]);
          for (uint32_t m = 0; m < map_n; ++m)
            if (map_orig[m] == val) { val = map_new[m]; break; }
          items[tp->count] = val;
          uint32_t list = ssa_list(s, items, tp->count + 1);
          if (s->failed) break;
          tp = &s->values[s->blocks[to].values.items[k]];
          tp->list = list; tp->count++;
        }
        ssa_drop_pred_edge(s, b, j);
        changed = true;
      }
      if (s->blocks[b].preds.count == 1) {
        ssa_collapse_single_phis(s, b);
        changed = true;
      }
    }
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      if (ssa_thread_switch(s, order[i])) changed = true;
    }
    if (!changed) break;
    ssa_resolve_all(s);
    any_changed = true;
  }
  return any_changed;
}
static void ssa_dominators(Ssa *s, const uint32_t *order, uint32_t n);
static bool ssa_thread_diamond(Ssa *s, const uint32_t *order, uint32_t n) {
  /* Diamond re-threading: H: if c goto T else F; T -> J; F -> J; J (phis only):
     if c goto Y else N, where Y and N have sole pred J. Redirects T -> Y and
     F -> N, rewriting J's phis (inserting a join phi at M when a use is reached
     from both Y and N). Eliminates redundant condition re-tests like `at_end || peek == ...`. */
  if (s->ctx->debug_mode || !ssa_pass_on("thread_diamond")) return false;
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    SsaBlock *jb = &s->blocks[b];
    if (jb->kind != SB_IF || jb->control < 0 || jb->preds.count != 2) continue;
    uint32_t yes = jb->succ[0], no = jb->succ[1];
    if (yes == no || yes == b || no == b || yes >= s->block_count || no >= s->block_count) continue;
    bool yes_sole = s->blocks[yes].preds.count == 1 && s->blocks[yes].preds.items[0] == b;
    bool no_sole = s->blocks[no].preds.count == 1 && s->blocks[no].preds.items[0] == b;
    if (!yes_sole && !no_sole) continue;
    /* Find b's pred slot in yes and no. */
    uint32_t yes_slot = UINT32_MAX, no_slot = UINT32_MAX;
    for (uint32_t p = 0; p < s->blocks[yes].preds.count; ++p)
      if (s->blocks[yes].preds.items[p] == b) { yes_slot = p; break; }
    for (uint32_t p = 0; p < s->blocks[no].preds.count; ++p)
      if (s->blocks[no].preds.items[p] == b) { no_slot = p; break; }
    if (yes_slot == UINT32_MAX || no_slot == UINT32_MAX) continue;
    /* If one target has other predecessors, ensure neither t_blk nor f_blk is already one. */
    int32_t ctrl = ssa_resolve(s, jb->control);
    if (ctrl < 0 || s->values[ctrl].block == b) continue;
    bool phis_only = true;
    uint32_t phi_ids[16], phi_count = 0;
    for (uint32_t k = 0; k < jb->values.count; ++k) {
      uint32_t vid = jb->values.items[k];
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (v->op != SO_PHI || v->count != 2 || phi_count >= 16) { phis_only = false; break; }
      phi_ids[phi_count++] = vid;
    }
    if (!phis_only) continue;
    uint32_t p0 = jb->preds.items[0], p1 = jb->preds.items[1];
    if (p0 == p1 || p0 == b || p1 == b) continue;
    SsaBlock *b0 = &s->blocks[p0], *b1 = &s->blocks[p1];
    if (b0->kind != SB_PLAIN || b0->succ[0] != b || b0->preds.count != 1) continue;
    if (b1->kind != SB_PLAIN || b1->succ[0] != b || b1->preds.count != 1) continue;
    uint32_t h = b0->preds.items[0];
    if (h != b1->preds.items[0] || h == b || h >= s->block_count) continue;
    SsaBlock *hb = &s->blocks[h];
    if (hb->kind != SB_IF || hb->control < 0 || ssa_resolve(s, hb->control) != ctrl) continue;
    if (!((hb->succ[0] == p0 && hb->succ[1] == p1) || (hb->succ[0] == p1 && hb->succ[1] == p0))) continue;
    uint32_t t_slot = hb->succ[0] == p0 ? 0 : 1, f_slot = 1 - t_slot;
    uint32_t t_blk = jb->preds.items[t_slot], f_blk = jb->preds.items[f_slot];
    bool dup_pred = false;
    for (uint32_t p = 0; p < s->blocks[yes].preds.count; ++p)
      if (s->blocks[yes].preds.items[p] == t_blk) dup_pred = true;
    for (uint32_t p = 0; p < s->blocks[no].preds.count; ++p)
      if (s->blocks[no].preds.items[p] == f_blk) dup_pred = true;
    if (dup_pred) continue;
    /* Verify every phi in J can be cleanly rewritten. If a target is not sole-pred,
       only allow phis whose uses are all dominated by the sole-pred target! */
    uint32_t join_blk[16];
    bool all_ok = true;
    for (uint32_t pi = 0; pi < phi_count && all_ok; ++pi) {
      int32_t pid = (int32_t)phi_ids[pi];
      uint32_t m_cand = UINT32_MAX;
      for (uint32_t u = 0; u < n && all_ok; ++u) {
        uint32_t ub = order[u];
        if (ub == b) continue;
        SsaBlock *blk = &s->blocks[ub];
        bool used_here = (ssa_resolve(s, blk->control) == pid || ssa_resolve(s, blk->control2) == pid ||
                          ssa_resolve(s, blk->control3) == pid || ssa_resolve(s, blk->control4) == pid);
        for (uint32_t k = 0; k < blk->values.count && all_ok; ++k) {
          uint32_t vid = blk->values.items[k];
          SsaValue *v = &s->values[vid];
          if (v->dead) continue;
          if (v->op == SO_PHI) {
            for (uint32_t p = 0; p < v->count; ++p) {
              if (ssa_resolve(s, (int32_t)s->lists[v->list + p]) != pid) continue;
              uint32_t pred = blk->preds.items[p];
              bool in_y = yes_sole && ssa_dominates(s, yes, pred);
              bool in_n = no_sole && ssa_dominates(s, no, pred);
              if (!in_y && !in_n) {
                if (!yes_sole || !no_sole) { all_ok = false; break; }
                if (m_cand == UINT32_MAX) m_cand = pred;
                else if (!ssa_dominates(s, m_cand, pred)) {
                  if (ssa_dominates(s, pred, m_cand)) m_cand = pred;
                  else all_ok = false;
                }
              }
            }
          } else if (!used_here) {
            uint32_t oc = ssa_operands(s, vid, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t q = 0; q < oc; ++q)
              if (ssa_resolve(s, *ssa_slots[q]) == pid) { used_here = true; break; }
          }
        }
        if (used_here) {
          bool in_y = yes_sole && ssa_dominates(s, yes, ub);
          bool in_n = no_sole && ssa_dominates(s, no, ub);
          if (!in_y && !in_n) {
            if (!yes_sole || !no_sole) { all_ok = false; break; }
            if (m_cand == UINT32_MAX) m_cand = ub;
            else if (!ssa_dominates(s, m_cand, ub)) {
              if (ssa_dominates(s, ub, m_cand)) m_cand = ub;
              else all_ok = false;
            }
          }
        }
      }
      if (all_ok && m_cand != UINT32_MAX) {
        SsaBlock *mb = &s->blocks[m_cand];
        if (mb->preds.count < 2 || mb->preds.count > 16) all_ok = false;
        for (uint32_t p = 0; p < mb->preds.count && all_ok; ++p) {
          uint32_t mp = mb->preds.items[p];
          if (!ssa_dominates(s, yes, mp) && !ssa_dominates(s, no, mp)) all_ok = false;
        }
      }
      join_blk[pi] = m_cand;
    }
    if (!all_ok) continue;
    /* Rewrite every phi in J. */
    for (uint32_t pi = 0; pi < phi_count && !s->failed; ++pi) {
      int32_t pid = (int32_t)phi_ids[pi];
      SsaValue *pv = &s->values[pid];
      int32_t val_t = ssa_resolve(s, (int32_t)s->lists[pv->list + t_slot]);
      int32_t val_f = ssa_resolve(s, (int32_t)s->lists[pv->list + f_slot]);
      uint8_t pcls = pv->cls;
      int32_t m_phi = -1;
      uint32_t m = join_blk[pi];
      if (m != UINT32_MAX) {
        SsaBlock *mb = &s->blocks[m];
        int32_t items[16];
        for (uint32_t p = 0; p < mb->preds.count; ++p)
          items[p] = ssa_dominates(s, yes, mb->preds.items[p]) ? val_t : val_f;
        uint32_t list = ssa_list(s, items, mb->preds.count);
        if (s->failed) break;
        m_phi = ssa_value(s, m, SO_PHI, pcls, -1, -1, -1, 0, 0);
        if (s->failed) break;
        s->values[m_phi].list = list;
        s->values[m_phi].count = mb->preds.count;
        mb = &s->blocks[m];
        ssa_push(s, &mb->values, 0);
        if (s->failed) break;
        memmove(&mb->values.items[1], &mb->values.items[0], (mb->values.count - 1) * sizeof(uint32_t));
        mb->values.items[0] = (uint32_t)m_phi;
      }
      for (uint32_t u = 0; u < n; ++u) {
        uint32_t ub = order[u];
        if (ub == b) continue;
        SsaBlock *blk = &s->blocks[ub];
        int32_t repl = (yes_sole && ssa_dominates(s, yes, ub)) ? val_t
                     : (no_sole && ssa_dominates(s, no, ub)) ? val_f : m_phi;
        if (repl >= 0) {
          if (ssa_resolve(s, blk->control) == pid) blk->control = repl;
          if (ssa_resolve(s, blk->control2) == pid) blk->control2 = repl;
          if (ssa_resolve(s, blk->control3) == pid) blk->control3 = repl;
          if (ssa_resolve(s, blk->control4) == pid) blk->control4 = repl;
        }
        for (uint32_t k = 0; k < blk->values.count; ++k) {
          uint32_t vid = blk->values.items[k];
          SsaValue *v = &s->values[vid];
          if (v->dead || (int32_t)vid == m_phi) continue;
          if (v->op == SO_PHI) {
            for (uint32_t p = 0; p < v->count; ++p) {
              if (ssa_resolve(s, (int32_t)s->lists[v->list + p]) != pid) continue;
              uint32_t pred = blk->preds.items[p];
              int32_t pr = (yes_sole && ssa_dominates(s, yes, pred)) ? val_t
                         : (no_sole && ssa_dominates(s, no, pred)) ? val_f : m_phi;
              if (pr >= 0) s->lists[v->list + p] = (uint32_t)pr;
            }
          } else if (repl >= 0) {
            uint32_t oc = ssa_operands(s, vid, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t q = 0; q < oc; ++q)
              if (ssa_resolve(s, *ssa_slots[q]) == pid) *ssa_slots[q] = repl;
          }
        }
      }
      s->values[pid].dead = true;
    }
    if (s->failed) break;
    s->blocks[t_blk].succ[0] = yes;
    s->blocks[f_blk].succ[0] = no;
    s->blocks[yes].preds.items[yes_slot] = t_blk;
    s->blocks[no].preds.items[no_slot] = f_blk;
    jb = &s->blocks[b];
    jb->preds.count = 0; jb->values.count = 0; jb->kind = SB_EXIT; jb->control = -1; jb->reachable = false;
    changed = true;
    break; /* Recompute dominators before handling another diamond. */
  }
  return changed;
}
static bool ssa_thread_conditions(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t *uses = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(uint32_t)));
  if (!uses) { ssa_out_of_memory(s); return false; }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) if (controls[c] >= 0) ++uses[controls[c]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t count = ssa_operands(s, block->values.items[k], ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < count; ++j) if (*ssa_slots[j] >= 0) ++uses[*ssa_slots[j]];
    }
  }
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    if (block->kind != SB_IF || block->control < 0 || block->values.count != 1 ||
        block->values.items[0] != (uint32_t)block->control) continue;
    uint32_t yes = block->succ[0], no = block->succ[1];
    if (yes == no || yes == b || no == b) continue;
    int32_t phi_id = block->control;
    if (s->values[phi_id].op != SO_PHI || uses[phi_id] != 1) continue;
    for (uint32_t j = block->preds.count; j-- > 0 && !s->failed;) {
      block = &s->blocks[b];
      SsaValue *phi = &s->values[phi_id];
      uint32_t from = block->preds.items[j];
      SsaBlock *pred = &s->blocks[from];
      int32_t incoming = ssa_resolve(s, (int32_t)s->lists[phi->list + j]);
      /* A branch on the incoming value itself knows it on each edge, as
         `t := a; if t { t = b }; if t { ... }` has it (the inliner's
         short circuits): the edge goes straight to the side it picks. */
      if (pred->kind == SB_IF && from != b && pred->succ[0] != pred->succ[1] && pred->control >= 0 &&
          ssa_resolve(s, pred->control) == incoming && incoming >= 0) {
        unsigned edge = pred->succ[0] == b ? 0 : 1;
        uint32_t to = edge == 0 ? yes : no;
        if (pred->succ[edge] != b || pred->succ[1 - edge] == to) continue;
        pred->succ[edge] = to;
        ssa_thread_edge(s, from, b, to);
        block = &s->blocks[b];
        phi = &s->values[phi_id];
        for (uint32_t p = j; p + 1 < block->preds.count; ++p) {
          block->preds.items[p] = block->preds.items[p + 1];
          s->lists[phi->list + p] = s->lists[phi->list + p + 1];
        }
        --block->preds.count; --phi->count;
        changed = true;
        continue;
      }
      if (pred->kind != SB_PLAIN || pred->succ[0] != b || from == b) continue;
      uint64_t constant;
      bool known = ssa_is_const(s, incoming, &constant);
      /* So does an empty block on one edge of such a branch. */
      if (!known && incoming >= 0 && pred->values.count == 0 && pred->preds.count == 1) {
        const SsaBlock *test = &s->blocks[pred->preds.items[0]];
        if (test->kind == SB_IF && test->control >= 0 && test->succ[0] != test->succ[1] &&
            ssa_resolve(s, test->control) == incoming) {
          known = true;
          constant = test->succ[0] == from;
        }
      }
      if (known) {
        uint32_t to = constant ? yes : no;
        pred->succ[0] = to;
        ssa_thread_edge(s, from, b, to);
      } else if (incoming >= 0) {
        pred->kind = SB_IF;
        pred->control = incoming;
        pred->succ[0] = yes; pred->succ[1] = no;
        ssa_thread_edge(s, from, b, yes);
        ssa_thread_edge(s, from, b, no);
      } else continue;
      /* The block no longer has this predecessor. */
      block = &s->blocks[b];
      phi = &s->values[phi_id];
      for (uint32_t p = j; p + 1 < block->preds.count; ++p) {
        block->preds.items[p] = block->preds.items[p + 1];
        s->lists[phi->list + p] = s->lists[phi->list + p + 1];
      }
      --block->preds.count; --phi->count;
      changed = true;
    }
    /* A phi left with one incoming value is that value: an edge from a
       branch moves no phis. */
    block = &s->blocks[b];
    if (block->preds.count == 1 && s->values[phi_id].op == SO_PHI)
      ssa_replace(s, (uint32_t)phi_id, (int32_t)s->lists[s->values[phi_id].list]);
  }
  if (changed) ssa_resolve_all(s);
  if (!s->failed && ssa_thread_const_phis(s)) changed = true;
  for (unsigned d = 0; d < 8 && !s->failed; ++d) {
    uint32_t dn = 0;
    uint32_t *dorder = ssa_order(s, &dn);
    if (!dorder || s->failed) break;
    ssa_dominators(s, dorder, dn);
    if (!ssa_thread_diamond(s, dorder, dn)) break;
    changed = true;
  }
  if (changed && s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: branches threaded past phis\n", s->f->name);
  return changed;
}
/* Short-circuit compound boolean trees feeding SB_IF (e.g. an inlined helper
   returning `(b < 0x20 && b != 9) || b == 0x7f` evaluated as branchless
   SO_OR(SO_AND(SO_CMP, SO_CMP), SO_CMP)). Sinking the RHS sub-expression into
   the new block avoids executing cold comparisons on the hot path. */
static bool ssa_is_bool_tree(const Ssa *s, int32_t id, unsigned depth) {
  if (id < 0 || depth > 8) return false;
  const SsaValue *v = &s->values[id];
  if (v->dead) return false;
  if (v->op == SO_CMP) return true;
  if ((v->op == SO_OR || v->op == SO_AND) && v->cls == SC_INT)
    return ssa_is_bool_tree(s, v->a, depth + 1) && ssa_is_bool_tree(s, v->b, depth + 1);
  return false;
}
static bool ssa_block_is_cold_exit(const Ssa *s, uint32_t b) {
  if (b >= s->block_count) return false;
  const SsaBlock *blk = &s->blocks[b];
  if (blk->kind == SB_RETURN) return true;
  for (uint32_t k = 0; k < blk->values.count; ++k) {
    const SsaValue *v = &s->values[blk->values.items[k]];
    if (!v->dead && (v->op == SO_CALL || v->op == SO_PANIC || v->op == SO_TRAP)) return true;
  }
  return false;
}
static void ssa_mark_sink_tree(Ssa *s, uint32_t b, int32_t id, const uint32_t *uses, uint8_t *sink, unsigned depth) {
  if (id < 0 || depth > 16) return;
  SsaValue *v = &s->values[id];
  if (v->dead || v->block != b || uses[id] != 1) return;
  if (v->op != SO_CMP && v->op != SO_AND && v->op != SO_OR && v->op != SO_XOR &&
      v->op != SO_ADD && v->op != SO_SUB && v->op != SO_EXT) return;
  sink[id] = 1;
  ssa_mark_sink_tree(s, b, v->a, uses, sink, depth + 1);
  ssa_mark_sink_tree(s, b, v->b, uses, sink, depth + 1);
}
static bool ssa_split_bool_branches(Ssa *s) {
  if (s->ctx->debug_mode || !ssa_pass_on("split_bool_branches") || s->block_count > 2048) return false;
  bool any = false;
  for (unsigned round = 0; round < 8 && !s->failed; ++round) {
    uint32_t n = 0;
    uint32_t *order = ssa_order(s, &n);
    if (!order || s->failed) break;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      for (uint32_t k = 0; k < block->values.count; ++k) s->values[block->values.items[k]].block = order[i];
    }
    uint32_t *uses = ssa_temp_zero(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
    uint8_t *sink = ssa_temp_zero(s, (size_t)s->value_count + 1);
    if (!uses || !sink) { ssa_out_of_memory(s); break; }
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
      for (unsigned c = 0; c < 4; ++c) if (controls[c] >= 0) ++uses[controls[c]];
      for (uint32_t k = 0; k < block->values.count; ++k) {
        uint32_t vid = block->values.items[k];
        if (s->values[vid].dead) continue;
        uint32_t c = ssa_operands(s, vid, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t j = 0; j < c; ++j) if (*ssa_slots[j] >= 0) ++uses[*ssa_slots[j]];
      }
    }
    bool changed = false;
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      uint32_t b = order[i];
      SsaBlock *block = &s->blocks[b];
      if (block->kind != SB_IF || block->control < 0) continue;
      uint32_t yes = block->succ[0], no = block->succ[1];
      if (yes == no || yes == b || no == b || yes >= s->block_count || no >= s->block_count) continue;
      int32_t ctrl = block->control;
      SsaValue *cv = &s->values[ctrl];
      if (cv->dead || cv->block != b || uses[ctrl] != 1 || cv->cls != SC_INT) continue;
      if (cv->op != SO_OR && cv->op != SO_AND) continue;
      if (!ssa_is_bool_tree(s, cv->a, 0) || !ssa_is_bool_tree(s, cv->b, 0)) continue;
      bool nested = s->values[cv->a].op != SO_CMP || s->values[cv->b].op != SO_CMP;
      bool cold_side = ssa_block_is_cold_exit(s, yes) || ssa_block_is_cold_exit(s, no);
      if (!nested && !cold_side) continue;
      uint32_t shared_target = cv->op == SO_OR ? yes : no;
      uint32_t replaced_target = cv->op == SO_OR ? no : yes;
      SsaBlock *sb = &s->blocks[shared_target];
      uint32_t shared_slot = UINT32_MAX;
      for (uint32_t p = 0; p < sb->preds.count; ++p)
        if (sb->preds.items[p] == b) { shared_slot = p; break; }
      if (shared_slot == UINT32_MAX || sb->preds.count >= 255) continue;
      bool phi_room = true;
      for (uint32_t k = 0; k < sb->values.count; ++k) {
        SsaValue *tp = &s->values[sb->values.items[k]];
        if (tp->op != SO_PHI) break;
        if (tp->count >= 255) { phi_room = false; break; }
      }
      if (!phi_room) continue;
      bool is_or = cv->op == SO_OR;
      int32_t lhs = cv->a, rhs_val = cv->b;
      /* Mark single-use RHS values in `b` to sink into the new RHS block. */
      ssa_mark_sink_tree(s, b, rhs_val, uses, sink, 0);
      uint32_t rhs_blk = ssa_block(s);
      if (s->failed) break;
      block = &s->blocks[b];
      SsaBlock *rb = &s->blocks[rhs_blk];
      /* Move sunk RHS values out of `b` into `rhs_blk`, dropping dead `ctrl`. */
      uint32_t kept = 0;
      for (uint32_t k = 0; k < block->values.count && !s->failed; ++k) {
        uint32_t vid = block->values.items[k];
        if ((int32_t)vid == ctrl) { s->values[vid].dead = true; continue; }
        if (vid < s->value_count && sink[vid]) {
          s->values[vid].block = rhs_blk;
          ssa_push(s, &rb->values, vid);
          sink[vid] = 0;
          block = &s->blocks[b];
          rb = &s->blocks[rhs_blk];
          continue;
        }
        block->values.items[kept++] = vid;
      }
      block->values.count = kept;
      if (s->failed) break;
      ssa_push(s, &rb->preds, b);
      block = &s->blocks[b];
      rb = &s->blocks[rhs_blk];
      block->control = lhs;
      rb->kind = SB_IF;
      rb->control = rhs_val;
      rb->succ[0] = yes;
      rb->succ[1] = no;
      if (is_or) block->succ[1] = rhs_blk;
      else block->succ[0] = rhs_blk;
      /* Replace `b` with `rhs_blk` in `replaced_target->preds`. */
      SsaBlock *repb = &s->blocks[replaced_target];
      for (uint32_t p = 0; p < repb->preds.count; ++p)
        if (repb->preds.items[p] == b) { repb->preds.items[p] = rhs_blk; break; }
      /* Append `rhs_blk` to `shared_target->preds` and duplicate `b`'s phi slot. */
      ssa_push(s, &s->blocks[shared_target].preds, rhs_blk);
      if (s->failed) break;
      for (uint32_t k = 0; k < s->blocks[shared_target].values.count && !s->failed; ++k) {
        SsaValue *tp = &s->values[s->blocks[shared_target].values.items[k]];
        if (tp->op != SO_PHI) break;
        int32_t items[256];
        for (uint32_t p = 0; p < tp->count; ++p) items[p] = (int32_t)s->lists[tp->list + p];
        items[tp->count] = items[shared_slot];
        uint32_t list = ssa_list(s, items, tp->count + 1);
        if (s->failed) break;
        tp = &s->values[s->blocks[shared_target].values.items[k]];
        tp->list = list; tp->count++;
      }
      changed = true;
      any = true;
    }
    if (!changed) break;
  }
  return any;
}
/* If-conversion, as GCC and LLVM do at -O2: a branch around one or two cheap
   instructions that only feed phis becomes selects (CMOV on x86-64, CSEL on
   AArch64), so an unpredictable condition costs no misprediction. Shapes:
   a diamond H -> T, F -> J or a triangle H -> T -> J with H -> J, where the
   arms hold at most two pure, non-trapping integer values, are entered from
   H alone and J has no other predecessors. RISC-V has no conditional move
   in its base ISA and keeps the branch. */
static bool ssa_select_arm(Ssa *s, uint32_t arm, uint32_t head, uint32_t join) {
  SsaBlock *block = &s->blocks[arm];
  if (block->kind != SB_PLAIN || block->succ[0] != join || block->preds.count != 1 || block->preds.items[0] != head ||
      block->values.count > 2) return false;
  for (uint32_t k = 0; k < block->values.count; ++k) {
    SsaValue *v = &s->values[block->values.items[k]];
    if (v->dead) continue;
    if (v->cls != SC_INT && v->cls != SC_NONE) return false;
    switch (v->op) {
    case SO_CONST: case SO_ADD: case SO_SUB: case SO_AND: case SO_OR: case SO_XOR: case SO_NOT: case SO_NEG:
    case SO_EXT: case SO_CMP: case SO_COPY: break;
    case SO_SHL: case SO_SHR: case SO_SAR: { uint64_t c; if (!ssa_is_const(s, v->b, &c)) return false; break; }
    default: return false;
    }
  }
  return true;
}
static bool ssa_selects(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 || s->ctx->debug_mode) return false;
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t h = order[i];
    SsaBlock *head = &s->blocks[h];
    if (head->kind != SB_IF || head->control < 0 || s->values[head->control].cls != SC_INT) continue;
    uint32_t yes = head->succ[0], no = head->succ[1], join, arms[2] = {UINT32_MAX, UINT32_MAX};
    if (yes == no || yes == h || no == h) continue;
    /* Don't if-convert a profile-cold branch into cmov: a well-predicted
       branch beats a serial data dependency on the loop variable. */
    if (s->blocks[yes].profile_cold || s->blocks[no].profile_cold) continue;
    if (s->blocks[yes].kind == SB_PLAIN && s->blocks[no].kind == SB_PLAIN && s->blocks[yes].succ[0] == s->blocks[no].succ[0] &&
        ssa_select_arm(s, yes, h, s->blocks[yes].succ[0]) && ssa_select_arm(s, no, h, s->blocks[yes].succ[0])) {
      join = s->blocks[yes].succ[0]; arms[0] = yes; arms[1] = no;
    } else if (ssa_select_arm(s, yes, h, no)) { join = no; arms[0] = yes; }
    else if (ssa_select_arm(s, no, h, yes)) { join = yes; arms[1] = no; }
    else continue;
    SsaBlock *j = &s->blocks[join];
    if (join == h || j->preds.count != 2) continue;
    /* A one-sided equality guard against a nonzero constant (such as `if b == '\\' { i += 1 }`)
       is almost always not-taken; a predicted branch beats a serial cmov dependency. */
    bool one_sided = arms[0] == UINT32_MAX || arms[1] == UINT32_MAX ||
                     s->blocks[arms[0]].values.count == 0 || s->blocks[arms[1]].values.count == 0;
    if (one_sided) {
      SsaValue *cv = &s->values[head->control];
      uint64_t kc = 0;
      if (cv->op == SO_CMP && (cv->cond == CC_E || cv->cond == CC_NE) &&
          ((ssa_is_const(s, cv->b, &kc) && kc != 0) || (ssa_is_const(s, cv->a, &kc) && kc != 0)))
        continue;
    }
    /* Which predecessor of the join stands for the true side. */
    uint32_t true_pred = arms[0] != UINT32_MAX ? arms[0] : h, false_pred = arms[1] != UINT32_MAX ? arms[1] : h;
    int true_index = j->preds.items[0] == true_pred ? 0 : j->preds.items[1] == true_pred ? 1 : -1;
    int false_index = j->preds.items[0] == false_pred ? 0 : j->preds.items[1] == false_pred ? 1 : -1;
    if (true_index < 0 || false_index < 0 || true_index == false_index) continue;
    unsigned phis = 0; bool ok = true;
    int32_t single_phi = -1;
    for (uint32_t k = 0; k < j->values.count && ok; ++k) {
      SsaValue *phi = &s->values[j->values.items[k]];
      if (phi->op != SO_PHI) break;
      ok = phi->cls == SC_INT && phi->count == 2;
      single_phi = (int32_t)j->values.items[k];
      ++phis;
    }
    if (!ok || !phis || phis > 3) continue;
    /* Do not flatten short-circuit boolean `a || b` / `a && b` diamonds into
       setcc+movzbl+cmov chains; keeping branches lets the hot LHS short-circuit
       and fuse directly with jumps. */
    if (phis == 1 && single_phi >= 0) {
      int32_t wt = (int32_t)s->lists[s->values[single_phi].list + (uint32_t)true_index];
      int32_t wf = (int32_t)s->lists[s->values[single_phi].list + (uint32_t)false_index];
      uint64_t kc = 0;
      bool wt_true = wt == head->control || (ssa_is_const(s, wt, &kc) && kc == 1);
      bool wf_false = wf == head->control || (ssa_is_const(s, wf, &kc) && kc == 0);
      if ((wt_true && wf >= 0 &&
           (s->values[wf].op == SO_CMP || s->values[wf].op == SO_FCMP || s->values[wf].op == SO_SELECT ||
            s->values[wf].op == SO_OR || s->values[wf].op == SO_AND || s->values[wf].op == SO_PHI)) ||
          (wf_false && wt >= 0 &&
           (s->values[wt].op == SO_CMP || s->values[wt].op == SO_FCMP || s->values[wt].op == SO_SELECT ||
            s->values[wt].op == SO_OR || s->values[wt].op == SO_AND || s->values[wt].op == SO_PHI)))
        continue;
    }
    /* The arms' values move into the head, before its branch. */
    for (unsigned side = 0; side < 2; ++side) {
      if (arms[side] == UINT32_MAX) continue;
      SsaBlock *arm = &s->blocks[arms[side]];
      for (uint32_t k = 0; k < arm->values.count; ++k) {
        s->values[arm->values.items[k]].block = h;
        ssa_push(s, &s->blocks[h].values, arm->values.items[k]);
      }
      arm = &s->blocks[arms[side]];
      arm->values.count = 0; arm->preds.count = 0;
    }
    if (s->failed) return changed;
    head = &s->blocks[h]; j = &s->blocks[join];
    int32_t condition = head->control;
    for (uint32_t k = 0; k < j->values.count && !s->failed; ++k) {
      uint32_t id = j->values.items[k];
      if (s->values[id].op != SO_PHI) break;
      int32_t when_true = (int32_t)s->lists[s->values[id].list + (uint32_t)true_index];
      int32_t when_false = (int32_t)s->lists[s->values[id].list + (uint32_t)false_index];
      int32_t select = ssa_value(s, h, SO_SELECT, SC_INT, condition, when_true, when_false, 0, 0);
      if (s->failed) return changed;
      ssa_push(s, &s->blocks[h].values, (uint32_t)select);
      ssa_replace(s, id, select);
      j = &s->blocks[join];
    }
    head = &s->blocks[h]; j = &s->blocks[join];
    head->kind = SB_PLAIN; head->control = -1;
    head->succ[0] = join; head->succ[1] = UINT32_MAX;
    j->preds.items[0] = h; j->preds.count = 1;
    changed = true;
  }
  if (changed && s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: branches became selects\n", s->f->name);
  return changed;
}
/* Splits edges from a branch into a block with several predecessors, so phi
   moves have a block of their own. */
static void ssa_split_edges(Ssa *s) {
  uint32_t blocks = s->block_count;
  for (uint32_t b = 0; b < blocks; ++b) {
    if (!s->blocks[b].reachable || s->blocks[b].kind != SB_IF) continue;
    for (unsigned k = 0; k < 2; ++k) {
      uint32_t to = s->blocks[b].succ[k];
      if (s->blocks[to].preds.count < 2) continue;
      uint32_t middle = ssa_block(s);
      if (s->failed) return;
      SsaBlock *m = &s->blocks[middle];
      m->reachable = m->sealed = true;
      m->loop_depth = s->blocks[to].loop_depth < s->blocks[b].loop_depth ? s->blocks[to].loop_depth : s->blocks[b].loop_depth;
      m->succ[0] = to; m->kind = SB_PLAIN;
      ssa_push(s, &m->preds, b);
      s->blocks[b].succ[k] = middle;
      SsaBlock *t = &s->blocks[to];
      for (uint32_t p = 0; p < t->preds.count; ++p) if (t->preds.items[p] == b) { t->preds.items[p] = middle; break; }
    }
  }
}
/* Cooper, Harvey and Kennedy's iterative dominators over the RPO. */
static void ssa_dominators(Ssa *s, const uint32_t *order, uint32_t n) {
  for (uint32_t i = 0; i < n; ++i) s->blocks[order[i]].idom = UINT32_MAX;
  s->blocks[order[0]].idom = order[0];
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t i = 1; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      uint32_t idom = UINT32_MAX;
      for (uint32_t p = 0; p < block->preds.count; ++p) {
        uint32_t pred = block->preds.items[p];
        if (s->blocks[pred].idom == UINT32_MAX) continue;
        if (idom == UINT32_MAX) { idom = pred; continue; }
        uint32_t x = pred, y = idom;
        while (x != y) {
          while (s->blocks[x].order > s->blocks[y].order) x = s->blocks[x].idom;
          while (s->blocks[y].order > s->blocks[x].order) y = s->blocks[y].idom;
        }
        idom = x;
      }
      if (idom != block->idom) { block->idom = idom; changed = true; }
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    s->blocks[b].depth = i ? s->blocks[s->blocks[b].idom].depth + 1 : 0;
  }
}
static bool ssa_dominates(Ssa *s, uint32_t a, uint32_t b) {
  while (s->blocks[b].depth > s->blocks[a].depth) b = s->blocks[b].idom;
  return a == b;
}
static void ssa_replace(Ssa *s, uint32_t id, int32_t with) {
  SsaValue *v = &s->values[id];
  if (v->retain_constant && with >= 0 && v->op == s->values[with].op &&
      ((v->op == SO_CONST && v->cls == s->values[with].cls && v->aux == s->values[with].aux) ||
       (v->op == SO_SYMBOL && v->aux == s->values[with].aux && v->aux2 == s->values[with].aux2 &&
        v->c == s->values[with].c)))
    s->values[with].retain_constant = true;
  v->op = SO_COPY; v->a = with; v->b = v->c = -1; v->effect = false; v->count = 0;
  s->has_copies = true;
}
static bool ssa_is_const(Ssa *s, int32_t id, uint64_t *value) {
  if (id < 0 || s->values[id].op != SO_CONST || s->values[id].cls != SC_INT) return false;
  *value = (uint64_t)s->values[id].aux;
  return true;
}
static uint64_t ssa_extend(uint64_t x, unsigned bits, bool sign) {
  if (bits >= 64) return x;
  uint64_t mask = (UINT64_C(1) << bits) - 1;
  x &= mask;
  if (sign && (x >> (bits - 1) & 1)) x |= ~mask;
  return x;
}
static bool ssa_condition_holds(Cond cond, uint64_t a, uint64_t b) {
  switch (cond) {
  case CC_E: return a == b;
  case CC_NE: return a != b;
  case CC_B: return a < b;
  case CC_BE: return a <= b;
  case CC_A: return a > b;
  case CC_AE: return a >= b;
  case CC_L: return (int64_t)a < (int64_t)b;
  case CC_LE: return (int64_t)a <= (int64_t)b;
  case CC_G: return (int64_t)a > (int64_t)b;
  case CC_GE: return (int64_t)a >= (int64_t)b;
  default: return false;
  }
}
/* Replaces values computable now. Returns whether anything changed. */
static bool x86_lea_target(const Ssa *s) {
  return !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32;
}
static bool ssa_fold(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      uint64_t x = 0, y = 0, r = 0;
      bool ca = ssa_is_const(s, v->a, &x), cb = ssa_is_const(s, v->b, &y);
      /* Commutative operations keep a constant on the right, where the rules
         below and instruction selection look for it. */
      if (ca && !cb && v->a >= 0 && v->b >= 0 && v->cls == SC_INT &&
          (v->op == SO_ADD || v->op == SO_MUL || v->op == SO_AND || v->op == SO_OR || v->op == SO_XOR)) {
        int32_t t = v->a; v->a = v->b; v->b = t;
        uint64_t u = x; x = y; y = u;
        ca = false; cb = true;
        changed = true;
      }
      int32_t replacement = -1;
      bool constant = false;
      switch (v->op) {
      case SO_ADD: {
        if (ca && cb) { r = x + y; constant = true; break; }
        if (cb && !y) { replacement = v->a; break; }
        if (ca && !x) { replacement = v->b; break; }
        /* (base + c1) + c2 -> base + (c1 + c2), shortening serial increment
           chains and letting x86 addressing fold base + idx + disp. */
        if (cb && v->cls == SC_INT && !v->aux2 && v->a >= 0) {
          SsaValue *inner = &s->values[v->a];
          uint64_t c1;
          if (inner->op == SO_ADD && inner->cls == SC_INT && !inner->aux2 && inner->a >= 0 &&
              ssa_is_const(s, inner->b, &c1)) {
            uint64_t combined = c1 + y;
            if (!combined) { replacement = inner->a; break; }
            int32_t base_v = inner->a;
            int32_t sum_c = ssa_value(s, order[i], SO_CONST, SC_INT, -1, -1, -1, (int64_t)combined, 0);
            if (s->failed) return false;
            v = &s->values[id];
            v->a = base_v; v->b = sum_c;
            ssa_push(s, &block->values, 0);
            if (s->failed) return false;
            memmove(block->values.items + k + 1, block->values.items + k, (block->values.count - k - 1) * sizeof(uint32_t));
            block->values.items[k] = (uint32_t)sum_c;
            ++k;
            changed = true;
            break;
          }
        }
        break;
      }
      case SO_SUB: {
        if (ca && cb) { r = x - y; constant = true; break; }
        if (cb && !y) { replacement = v->a; break; }
        /* (b + c) - b is c: the length of xs[b..b + c]. */
        SsaValue *sum = v->a >= 0 ? &s->values[v->a] : NULL;
        uint64_t c;
        if (sum && (sum->op == SO_ADD || sum->op == SO_ADDO) && sum->cls == SC_INT && v->b >= 0 && sum->a == v->b && ssa_is_const(s, sum->b, &c)) {
          r = c; constant = true;
        } else if (sum && (sum->op == SO_ADD || sum->op == SO_ADDO) && sum->cls == SC_INT && v->b >= 0 && sum->b == v->b && ssa_is_const(s, sum->a, &c)) {
          r = c; constant = true;
        } else if (sum && (sum->op == SO_ADD || sum->op == SO_ADDO) && sum->cls == SC_INT && v->b >= 0 && sum->a == v->b && sum->b >= 0) {
          /* Wrapping arithmetic: (b + x) - b is x, and (x + b) - b is x. */
          replacement = sum->b;
        } else if (sum && (sum->op == SO_ADD || sum->op == SO_ADDO) && sum->cls == SC_INT && v->b >= 0 && sum->b == v->b && sum->a >= 0) {
          replacement = sum->a;
        } else if (sum && (sum->op == SO_ADD || sum->op == SO_ADDO) && sum->cls == SC_INT && v->b >= 0) {
          /* (x + c1) - (x + c2) is c1 - c2 in wrapping arithmetic: e.g.
             slice length of xs[i + 8 .. i + 16]. */
          SsaValue *sub = &s->values[v->b];
          uint64_t c1 = 0, c2 = 0;
          if ((sub->op == SO_ADD || sub->op == SO_ADDO) && sub->cls == SC_INT) {
            int32_t b1 = ssa_is_const(s, sum->b, &c1) ? sum->a : ssa_is_const(s, sum->a, &c1) ? sum->b : -1;
            int32_t b2 = ssa_is_const(s, sub->b, &c2) ? sub->a : ssa_is_const(s, sub->a, &c2) ? sub->b : -1;
            if (b1 >= 0 && b1 == b2) { r = c1 - c2; constant = true; }
          }
        }
        break;
      }
      case SO_MUL:
        if (!ca && !cb && v->cls == SC_INT && v->a >= 0 && v->b >= 0) {
          /* (p << k) * q is (p * q) << k: the shift leaves the multiply's
             dependency chain, and can fold into a following add. */
          for (unsigned side = 0; side < 2; ++side) {
            int32_t shifted = side ? v->b : v->a, other = side ? v->a : v->b;
            SsaValue *sh = &s->values[shifted];
            uint64_t bits;
            if (sh->op != SO_SHL || sh->cls != SC_INT || sh->a < 0 || !ssa_is_const(s, sh->b, &bits) || bits >= 64) continue;
            int32_t amount = sh->b, base = sh->a;
            int32_t product = ssa_value(s, order[i], SO_MUL, SC_INT, base, other, -1, 0, 0);
            if (s->failed) return false;
            v = &s->values[id];
            v->op = SO_SHL; v->a = product; v->b = amount;
            ssa_push(s, &block->values, 0);
            memmove(block->values.items + k + 1, block->values.items + k, (block->values.count - k - 1) * sizeof(uint32_t));
            block->values.items[k] = (uint32_t)product; ++k;
            changed = true;
            break;
          }
          break;
        }
        if (ca && cb) { r = x * y; constant = true; }
        else if (cb && y == 1) replacement = v->a;
        else if (cb && y && !(y & (y - 1))) {
          unsigned shift = 0; while (!(y >> shift & 1)) ++shift;
          int32_t amount = ssa_value(s, order[i], SO_CONST, SC_INT, -1, -1, -1, shift, 0);
          if (s->failed) return false;
          v = &s->values[id];
          v->op = SO_SHL; v->b = amount;
          ssa_push(s, &block->values, 0);
          memmove(block->values.items + k + 1, block->values.items + k, (block->values.count - k - 1) * sizeof(uint32_t));
          block->values.items[k] = (uint32_t)v->b; ++k;
          changed = true;
        }
        break;
      case SO_AND:
        if (ca && cb) { r = x & y; constant = true; }
        else if (cb && y == UINT64_MAX) replacement = v->a;
        else if (v->a == v->b) replacement = v->a;
        else if (cb && y == 1 && v->a >= 0 &&
                 (s->values[v->a].op == SO_CMP || s->values[v->a].op == SO_FCMP ||
                  (s->values[v->a].op == SO_EXT && !s->values[v->a].aux2 && s->values[v->a].aux == 1)))
          replacement = v->a;
        break;
      case SO_OR: if (ca && cb) { r = x | y; constant = true; } else if (cb && !y) replacement = v->a; else if (v->a == v->b) replacement = v->a; break;
      case SO_XOR: if (ca && cb) { r = x ^ y; constant = true; } else if (cb && !y) replacement = v->a; break;
      case SO_SHL: if (ca && cb && y < 64) { r = x << y; constant = true; } else if (cb && !y) replacement = v->a; break;
      case SO_SHR: if (ca && cb && y < 64) { r = x >> y; constant = true; } else if (cb && !y) replacement = v->a; break;
      case SO_SAR: if (ca && cb && y < 64) { r = (uint64_t)((int64_t)x >> y); constant = true; } else if (cb && !y) replacement = v->a; break;
      case SO_NEG: if (ca) { r = 0 - x; constant = true; } break;
      case SO_NOT: if (ca) { r = ~x; constant = true; } break;
      case SO_FNEG: {
        /* -constant is a constant with the sign bit flipped. */
        SsaValue *operand = v->a >= 0 ? &s->values[v->a] : NULL;
        if (operand && operand->op == SO_CONST && (operand->cls == SC_F64 || operand->cls == SC_F32) && operand->cls == v->cls) {
          uint64_t bits = (uint64_t)operand->aux ^ (v->cls == SC_F64 ? UINT64_C(0x8000000000000000) : UINT64_C(0x80000000));
          v->op = SO_CONST; v->aux = (int64_t)bits; v->a = v->b = v->c = -1; v->effect = false;
          changed = true;
        }
        break;
      }
      case SO_FMUL: {
        /* IEEE-754 exact for all values (including +-0, subnormals, inf, NaN):
           2.0 * x == x + x, saving a multiplier latency cycle and constant reg. */
        if ((v->cls == SC_F64 || v->cls == SC_F32) && v->a >= 0 && v->b >= 0) {
          uint64_t two = v->cls == SC_F64 ? UINT64_C(0x4000000000000000) : UINT64_C(0x40000000);
          SsaValue *va = &s->values[v->a], *vb = &s->values[v->b];
          if (vb->op == SO_CONST && vb->cls == v->cls && (uint64_t)vb->aux == two) {
            v->op = SO_FADD; v->b = v->a; changed = true;
          } else if (va->op == SO_CONST && va->cls == v->cls && (uint64_t)va->aux == two) {
            v->op = SO_FADD; v->a = v->b; changed = true;
          }
        }
        break;
      }
      case SO_EXT: {
        if (ca) { r = ssa_extend(x, (unsigned)v->aux, v->aux2 != 0); constant = true; break; }
        SsaValue *inner = &s->values[v->a];
        /* Values already normalized to a range the outer extension keeps. */
        if (inner->op == SO_EXT && ((inner->aux2 == v->aux2 && inner->aux <= v->aux) || (!inner->aux2 && v->aux2 && inner->aux < v->aux)))
          replacement = v->a;
        else if (inner->op == SO_AND && v->aux >= 1 && v->aux <= 64) {
          uint64_t mask;
          unsigned kept = (unsigned)v->aux - (v->aux2 != 0);
          /* An AND mask bounds every result bit. Signed extension is an
             identity only when the sign bit is also known clear. */
          if ((ssa_is_const(s, inner->a, &mask) || ssa_is_const(s, inner->b, &mask)) &&
              (kept == 64 || mask <= ((UINT64_C(1) << kept) - 1))) replacement = v->a;
        }
        else if ((inner->op == SO_CMP || inner->op == SO_FCMP) && v->aux >= 1) replacement = v->a;
        else if (inner->op == SO_LOAD && !(inner->aux2 >> 9 & 1) && v->aux != 1) {
          int64_t bits = inner->aux2 & 0xff, sign = inner->aux2 >> 8 & 1;
          if ((sign == v->aux2 && bits <= v->aux) || (!sign && v->aux2 && bits < v->aux)) replacement = v->a;
        }
        break;
      }
      case SO_CMP:
        if (ca && cb) { r = ssa_condition_holds(v->cond, x, y); constant = true; }
        /* Integer identity only: SO_FCMP must retain NaN behavior. */
        else if (v->a >= 0 && v->a == v->b) { r = ssa_condition_holds(v->cond, 0, 0); constant = true; }
        break;
      case SO_ADDO: case SO_SUBO: case SO_MULO:
        if (ca && cb) {
          bool overflow;
          if (v->op == SO_ADDO) {
            r = x + y;
            overflow = v->aux2 ? ((~(x ^ y) & (x ^ r)) >> 63) != 0 : r < x;
          } else if (v->op == SO_SUBO) {
            r = x - y;
            overflow = v->aux2 ? (((x ^ y) & (x ^ r)) >> 63) != 0 : x < y;
          } else {
            if (v->aux2) { int64_t product; overflow = __builtin_mul_overflow((int64_t)x, (int64_t)y, &product); r = (uint64_t)product; }
            else overflow = __builtin_mul_overflow(x, y, &r);
          }
          if (!overflow) constant = true;
        } else if (cb && !y && v->op != SO_MULO) replacement = v->a;
        else if (cb && y == 1 && v->op == SO_MULO) replacement = v->a;
        else if (v->op == SO_SUBO && !v->aux2 && v->a >= 0 && v->b >= 0) {
          /* Unsigned (b + x) - b where b + x already checked no-overflow equals x. */
          SsaValue *sum = &s->values[v->a];
          if (sum->op == SO_ADDO && !sum->aux2 && sum->cls == SC_INT) {
            if (sum->a == v->b && sum->b >= 0) replacement = sum->b;
            else if (sum->b == v->b && sum->a >= 0) replacement = sum->a;
          }
        }
        break;
      case SO_CHECK:
        if (ca && cb && ssa_condition_holds(v->cond, x, y)) { v->dead = true; changed = true; }
        else if (v->a == v->b && (v->cond == CC_E || v->cond == CC_BE || v->cond == CC_AE || v->cond == CC_LE || v->cond == CC_GE)) {
          v->dead = true; changed = true;
        }
        break;
      default: break;
      }
      if (constant) {
        v = &s->values[id];
        v->op = SO_CONST; v->aux = (int64_t)r; v->a = v->b = v->c = -1; v->effect = false; v->cls = SC_INT;
        changed = true;
      } else if (replacement >= 0) { ssa_replace(s, id, replacement); changed = true; }
    }
    /* Remove dead checks from the block. */
    uint32_t kept = 0;
    for (uint32_t k = 0; k < block->values.count; ++k)
      if (!s->values[block->values.items[k]].dead) block->values.items[kept++] = block->values.items[k];
    block->values.count = kept;
    /* Branches on constants become jumps. */
    uint64_t c;
    if (block->kind == SB_IF && ssa_is_const(s, block->control, &c)) {
      uint32_t keep = block->succ[c ? 0 : 1], drop = block->succ[c ? 1 : 0];
      block->kind = SB_PLAIN; block->succ[0] = keep; block->succ[1] = UINT32_MAX;
      if (drop != keep) {
        SsaBlock *t = &s->blocks[drop];
        for (uint32_t p = 0; p < t->preds.count; ++p) {
          if (t->preds.items[p] != order[i]) continue;
          for (uint32_t q = 0; q < t->values.count; ++q) {
            SsaValue *phi = &s->values[t->values.items[q]];
            if (phi->op != SO_PHI) break;
            memmove(&s->lists[phi->list + p], &s->lists[phi->list + p + 1], (phi->count - p - 1) * sizeof(uint32_t));
            --phi->count;
          }
          memmove(&t->preds.items[p], &t->preds.items[p + 1], (t->preds.count - p - 1) * sizeof(uint32_t));
          --t->preds.count;
          break;
        }
      } else {
        /* Both edges reached the same block: drop the duplicate predecessor. */
        SsaBlock *t = &s->blocks[keep];
        for (uint32_t p = t->preds.count; p-- > 0;) {
          if (t->preds.items[p] != order[i]) continue;
          for (uint32_t q = 0; q < t->values.count; ++q) {
            SsaValue *phi = &s->values[t->values.items[q]];
            if (phi->op != SO_PHI) break;
            memmove(&s->lists[phi->list + p], &s->lists[phi->list + p + 1], (phi->count - p - 1) * sizeof(uint32_t));
            --phi->count;
          }
          memmove(&t->preds.items[p], &t->preds.items[p + 1], (t->preds.count - p - 1) * sizeof(uint32_t));
          --t->preds.count;
          break;
        }
      }
      changed = true;
    }
  }
  /* Phis whose operands agree are that operand. */
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->op != SO_PHI) break;
      int32_t same = -1; bool unique = true;
      for (uint32_t p = 0; p < v->count; ++p) {
        int32_t op = ssa_resolve(s, (int32_t)s->lists[v->list + p]);
        if (op == (int32_t)id || op == same) continue;
        if (same >= 0) { unique = false; break; }
        same = op;
      }
      if (unique && same >= 0) { ssa_replace(s, id, same); changed = true; }
    }
  }
  return changed;
}
/* Values without side effects, or whose effect (a check) repeats harmlessly. */
static bool ssa_pure(const SsaValue *v) {
  switch (v->op) {
  case SO_CONST: case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR:
  case SO_SHL: case SO_SHR: case SO_SAR: case SO_NEG: case SO_NOT: case SO_EXT: case SO_CMP: case SO_FCMP:
  case SO_FADD: case SO_FSUB: case SO_FMUL: case SO_FDIV: case SO_FNEG: case SO_MATH: case SO_ITOF: case SO_FTOI:
  case SO_FCVT: case SO_BITS: case SO_FRAME: case SO_LEA: case SO_MULH: case SO_SELECT:
    return true;
  case SO_SYMBOL:
    return v->aux2 != SYM_TLS;
  default:
    return false;
  }
}
static uint64_t ssa_key(const SsaValue *v) {
  uint64_t h = v->op * UINT64_C(0x100000001b3) ^ v->cls;
  h = (h ^ (uint64_t)(uint32_t)v->a) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)(uint32_t)v->b) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)(uint32_t)v->c) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)v->aux) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)v->aux2 ^ (uint64_t)v->cond << 40 ^ (uint64_t)v->scale << 48) * UINT64_C(0x100000001b3);
  return h;
}
static bool ssa_same(const SsaValue *x, const SsaValue *y) {
  return x->op == y->op && x->cls == y->cls && x->a == y->a && x->b == y->b && x->c == y->c &&
         x->aux == y->aux && x->aux2 == y->aux2 && x->cond == y->cond && x->scale == y->scale;
}
/* A memory operand as base + index*scale + displacement, looking through
   constant-offset LEAs of the base so equal addresses compare equal. */
typedef struct { int32_t base, index; int64_t scale, displacement; } SsaPlace;
static SsaPlace ssa_place(Ssa *s, const SsaValue *v) {
  SsaPlace p = {ssa_resolve(s, v->a), ssa_resolve(s, v->b), v->scale, v->aux};
  for (unsigned depth = 0; p.base >= 0 && depth < 8; ++depth) {
    const SsaValue *lea = &s->values[p.base];
    if (lea->op != SO_LEA || lea->b >= 0) break;
    p.displacement += lea->aux;
    p.base = ssa_resolve(s, lea->a);
  }
  return p;
}
static bool ssa_same_place(SsaPlace x, SsaPlace y) {
  return x.base == y.base && x.index == y.index && x.scale == y.scale && x.displacement == y.displacement;
}
/* Cached symbol id for dyn_region_alloc (0=unchecked, UINT32_MAX=absent). */
static uint32_t ssa_region_alloc_sym(Ssa *s) {
  if (s->alloc_sym) return s->alloc_sym;
  s->alloc_sym = UINT32_MAX;
  for (size_t i = 0; i < s->ir->function_count; ++i) {
    const DynIrFunction *f = &s->ir->functions[i];
    const char *nm = f->link_name && f->link_name[0] ? f->link_name : f->name;
    if (nm && !strcmp(nm, "dyn_region_alloc") && s->ctx->function_symbols && s->ctx->function_symbols[i]) {
      s->alloc_sym = s->ctx->function_symbols[i];
      break;
    }
  }
  return s->alloc_sym;
}
/* Strip constant offsets/copies to find the underlying pointer provenance. */
static int32_t ssa_ptr_root(Ssa *s, int32_t id) {
  for (unsigned d = 0; id >= 0 && d < 8; ++d) {
    const SsaValue *v = &s->values[id];
    if (v->op == SO_COPY) { id = v->a; continue; }
    if (v->op == SO_LEA && v->a >= 0) { id = v->a; continue; }
    if (v->op == SO_ADD && v->a >= 0 && v->b >= 0) {
      uint64_t c;
      if (ssa_is_const(s, v->b, &c)) { id = v->a; continue; }
      if (ssa_is_const(s, v->a, &c)) { id = v->b; continue; }
    }
    break;
  }
  return id;
}
/* Whether `id` is a freshly allocated pointer from dyn_region_alloc whose
   region parameter came from outside the stack (cannot alias SO_PARAM). */
static bool ssa_is_fresh_region_alloc(Ssa *s, int32_t id) {
  if (id < 0) return false;
  const SsaValue *v = &s->values[id];
  if (v->op != SO_RESULT || v->a < 0) return false;
  const SsaValue *call = &s->values[v->a];
  uint32_t asym = ssa_region_alloc_sym(s);
  if (call->op != SO_CALL || call->aux2 != 0 || asym == UINT32_MAX || (uint32_t)call->aux != asym) return false;
  return true;
}
/* Conservative proof that two memory accesses cannot overlap. */
static bool ssa_places_disjoint(Ssa *s, SsaPlace a, uint64_t a_bytes, uint8_t a_tbaa,
                                SsaPlace b, uint64_t b_bytes, uint8_t b_tbaa) {
  if (!a_bytes || !b_bytes) return false;
  if (!s->has_ptr_cast && a_tbaa != TBAA_ANY && b_tbaa != TBAA_ANY && a_tbaa != b_tbaa)
    return true;
  if (a.base == b.base && a.index == b.index && a.scale == b.scale &&
      (a.displacement + (int64_t)a_bytes <= b.displacement ||
       b.displacement + (int64_t)b_bytes <= a.displacement))
    return true;
  int32_t ra = ssa_ptr_root(s, a.base), rb = ssa_ptr_root(s, b.base);
  if (ra < 0 || rb < 0) return false;
  const SsaValue *va = &s->values[ra], *vb = &s->values[rb];
  /* A local stack frame slot cannot alias a caller-passed SO_PARAM or a global. */
  if (va->op == SO_FRAME && (vb->op == SO_PARAM || (vb->op == SO_SYMBOL && vb->aux2 == SYM_GLOBAL))) return true;
  if (vb->op == SO_FRAME && (va->op == SO_PARAM || (va->op == SO_SYMBOL && va->aux2 == SYM_GLOBAL))) return true;
  /* Two distinct global symbols cannot overlap. */
  if (va->op == SO_SYMBOL && va->aux2 == SYM_GLOBAL && vb->op == SO_SYMBOL && vb->aux2 == SYM_GLOBAL &&
      va->aux != vb->aux)
    return true;
  /* Distinct non-overlapping frame slots (when no variable index is involved). */
  if (va->op == SO_FRAME && vb->op == SO_FRAME && a.index < 0 && b.index < 0) {
    int64_t a0 = va->aux + a.displacement, b0 = vb->aux + b.displacement;
    if (a0 + (int64_t)a_bytes <= b0 || b0 + (int64_t)b_bytes <= a0) return true;
  }
  /* A fresh dyn_region_alloc result cannot alias a pre-existing SO_PARAM pointer
     or another distinct dyn_region_alloc result. */
  bool fa = ssa_is_fresh_region_alloc(s, ra), fb = ssa_is_fresh_region_alloc(s, rb);
  if (fa && (vb->op == SO_PARAM || (fb && ra != rb))) return true;
  if (fb && va->op == SO_PARAM) return true;
  return false;
}
/* An integer load whose bits go straight to a float register loads the float
   directly when no memory effect lies between; the integer load then dies. */
static bool ssa_float_loads(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    uint32_t kept = 0;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t self = block->values.items[k];
      SsaValue *v = &s->values[self];
      block->values.items[kept++] = self;
      if (v->op != SO_BITS || (v->cls != SC_F32 && v->cls != SC_F64)) continue;
      int32_t load = ssa_resolve(s, v->a);
      /* Bits out of a float and straight back are that float. */
      if (load >= 0 && s->values[load].op == SO_BITS) {
        int32_t origin = ssa_resolve(s, s->values[load].a);
        if (origin >= 0 && s->values[origin].cls == v->cls) {
          ssa_replace(s, (int32_t)self, origin);
          v->dead = true;
          --kept;
          changed = true;
        }
        continue;
      }
      if (load < 0 || s->values[load].op != SO_LOAD || s->values[load].cls != SC_INT) continue;
      unsigned bits = v->cls == SC_F32 ? 32 : 64;
      if (s->values[load].aux2 != SSA_MEM(bits, 0, 0)) continue;
      /* kept - 1 is v; compacted slots below it are the live values. Plain
         fall-through blocks left by proven checks count as this block. */
      const SsaBlock *at = block;
      uint32_t back = kept - 1, steps = 0;
      bool searching = true;
      while (searching && steps < 64) {
        while (back-- > 0 && searching && steps++ < 64) {
          int32_t id = (int32_t)at->values.items[back];
          const SsaValue *between = &s->values[id];
          if (id == load) {
            SsaValue copy = *between;
            int cls = v->cls;
            *v = copy;
            v->cls = cls;
            v->aux2 = SSA_MEM(bits, 0, 1);
            changed = true;
            searching = false;
          } else if (between->effect && between->op != SO_LOAD && between->op != SO_CHECK && between->op != SO_CHECK_SHL)
            searching = false;
        }
        if (!searching || steps >= 64 || at->preds.count != 1) break;
        at = &s->blocks[at->preds.items[0]];
        if (at->kind != SB_PLAIN) break;
        back = at->values.count;
      }
    }
    block->values.count = kept;
  }
  return changed;
}
/* A memory effect for load reuse: anything that may write memory. Checks
   may fail, but cannot change memory on the path that continues. */
static bool ssa_value_writes(const SsaValue *v) {
  return v->op != SO_LOAD && v->effect && v->op != SO_CHECK && v->op != SO_CHECK_SHL &&
         v->op != SO_ADDO && v->op != SO_SUBO && v->op != SO_MULO && v->op != SO_DIV && v->op != SO_REM;
}
/* Whether block sees the memory its immediate dominator had at its end:
   no block on a path between them writes memory. The walk goes back from
   the predecessors and stops at the dominator; a long walk gives up.
   Reaching block again is a loop through it: then block itself is on such
   a path, so it must not write either (a loop header whose loop writes
   nothing sees the memory it was entered with). */
static bool ssa_quiet_since_idom(Ssa *s, uint32_t block, uint32_t *work, uint32_t *seen, uint32_t stamp) {
  uint32_t dominator = s->blocks[block].idom, top = 0, visits = 0;
  if (dominator == UINT32_MAX || dominator == block) return false;
  SsaBlock *b = &s->blocks[block];
  if (b->preds.count > 64) return false;
  for (uint32_t p = 0; p < b->preds.count; ++p) work[top++] = b->preds.items[p];
  bool looped = false;
  while (top) {
    uint32_t at = work[--top];
    if (at == dominator) continue;
    if (at == block) {
      if (looped) continue;
      looped = true;
      for (uint32_t k = 0; k < b->values.count; ++k)
        if (ssa_value_writes(&s->values[b->values.items[k]])) return false;
      continue;
    }
    if (at >= s->block_count || ++visits > 32) return false;
    if (seen[at] == stamp) continue;
    seen[at] = stamp;
    SsaBlock *x = &s->blocks[at];
    if (!x->preds.count) return false;
    for (uint32_t k = 0; k < x->values.count; ++k)
      if (ssa_value_writes(&s->values[x->values.items[k]])) return false;
    if (top + x->preds.count > 64) return false;
    for (uint32_t p = 0; p < x->preds.count; ++p) work[top++] = x->preds.items[p];
  }
  return true;
}
/* Reuse exact loads only along a chain of blocks and between memory effects.
   An exact full-width store also supplies subsequent loads until a barrier.
   Every store/call/copy is a barrier, including stores through const aliases,
   except that consecutive stores through one base and index at disjoint
   constant offsets cannot overwrite each other, so each still supplies loads,
   and a store leaves the loads of the chain through the same base and index
   whose bytes it cannot reach (`state.at += 1` keeps `state.source`): the
   addresses differ by constants, whatever the types.
   Both carry into a block whose only predecessor is the previous one.
   Checks may fail, but cannot change memory on the path that continues here.
   A join, such as a loop exit, also reuses the loads of blocks that
   dominate it when no path from its immediate dominator writes memory. */
static bool ssa_reuse_loads(Ssa *s, const uint32_t *order, uint32_t n) {
  /* One epoch can span many blocks (a reused dominator epoch, or blocks that
     continue their predecessor), so every load of the function may share the
     table. Size it by all loads, not the largest block, so it stays at most
     half full and the probe below always reaches a free slot. */
  uint32_t loads = 0, capacity = 64, reused = 0, forwarded = 0;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k)
      loads += s->values[block->values.items[k]].op == SO_LOAD;
  }
  while (capacity < (uint64_t)loads * 2) {
    if (capacity > UINT32_MAX / 2) { s->failed = true; return false; }
    capacity *= 2;
  }
  typedef struct { uint64_t epoch; int32_t value; uint32_t block; } LoadEntry;
  LoadEntry *table = ssa_temp_zero(s, (size_t)(capacity) * (sizeof(*table)));
  /* By block: the epoch at its end, or 0 before it is visited. */
  uint64_t *end_epoch = ssa_temp_zero(s, (size_t)s->block_count * sizeof(uint64_t));
  uint32_t *work = ssa_temp(s, 64 * sizeof(uint32_t)), *seen = ssa_temp_zero(s, (size_t)s->block_count * sizeof(uint32_t));
  if (!table || !end_epoch || !work || !seen) { ssa_out_of_memory(s); return false; }
  /* epoch names the memory state; top is the last one handed out. Entries
     of a reused epoch may come from blocks that do not dominate the one
     looking, so then a hit must also dominate. */
  uint64_t epoch = 0, top = 0;
  bool dominated = false;
  enum { STORE_RUN = 8, LIVE_LOADS = 32 };
  int32_t stores[STORE_RUN]; uint32_t store_count = 0;
  /* Loads of this chain of blocks in the table, which a store at other
     bytes of the same base and index keeps. */
  int32_t live[LIVE_LOADS]; uint32_t live_count = 0;
  /* By block: its live loads at its end, for a join that takes over its
     immediate dominator's memory. They dominate the join. */
  uint32_t saved_capacity = 2 * loads + 64, saved_count = 0;
  int32_t *saved = ssa_temp(s, (size_t)saved_capacity * sizeof(int32_t));
  uint32_t *saved_at = ssa_temp_zero(s, (size_t)s->block_count * sizeof(uint32_t));
  uint8_t *saved_n = ssa_temp_zero(s, (size_t)s->block_count);
  if (!saved || !saved_at || !saved_n) { ssa_out_of_memory(s); return false; }

  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    /* A block whose only predecessor is the previous one, a plain block or
       a branch, sees exactly that block's memory at its end. */
    SsaBlock *previous = i ? &s->blocks[order[i - 1]] : NULL;
    bool continues = previous && block->preds.count == 1 && block->preds.items[0] == order[i - 1] &&
                     (previous->kind == SB_PLAIN || previous->kind == SB_IF);
    if (!continues) {
      store_count = live_count = 0;
      uint32_t idom = block->idom;
      /* A block whose only predecessor came earlier, but not just before
         it, sees that block's memory at its end; a join, its immediate
         dominator's when no path between them writes. */
      if (idom < s->block_count && end_epoch[idom] &&
          (block->preds.count == 1 ? block->preds.items[0] == idom
                                   : ssa_quiet_since_idom(s, order[i], work, seen, i + 1))) {
        epoch = end_epoch[idom];
        dominated = true;
        live_count = saved_n[idom];
        memcpy(live, &saved[saved_at[idom]], live_count * sizeof(int32_t));
      } else {
        epoch = ++top;
        dominated = false;
      }
    }
    uint32_t kept = 0;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->op == SO_LOAD) {
        bool replaced = false;
        for (uint32_t r = store_count; r-- > 0 && !replaced;) {
          SsaValue *store = &s->values[stores[r]];
          int32_t value = ssa_resolve(s, store->c);
          /* A 32-bit word of a float store is its bits; a struct copy reads
             float fields this way. */
          if (value >= 0 && s->values[value].cls == SC_F32 && v->cls == SC_INT && !s->ctx->rv32 && !s->ctx->t32 &&
              store->aux2 == SSA_MEM(32, 0, 1) && v->aux2 == SSA_MEM(32, 0, 0) &&
              ssa_same_place(ssa_place(s, store), ssa_place(s, v))) {
            v->op = SO_BITS; v->a = value; v->b = v->c = -1; v->aux = v->aux2 = 0; v->scale = 1; v->effect = false;
            ++forwarded;
            replaced = true;
            block->values.items[kept++] = id;
            continue;
          }
          /* Narrow integers require truncation/extension; f32 is deliberately
             excluded rather than introducing a rounding conversion here. */
          if (value >= 0 && s->values[value].cls == v->cls &&
              ((v->cls == SC_INT && (v->aux2 & 0xff) == 64 && !(v->aux2 & 512)) ||
               (v->cls == SC_F64 && v->aux2 == SSA_MEM(64, 0, 1))) &&
              ssa_same_place(ssa_place(s, store), ssa_place(s, v)) &&
              (store->aux2 == v->aux2 || (v->cls == SC_INT && ((store->aux2 ^ v->aux2) & ~(int64_t)256) == 0))) {
            ssa_replace(s, (int32_t)id, value);
            v->dead = true;
            ++forwarded;
            replaced = true;
          }
        }
        if (replaced) continue;
        uint32_t slot = (uint32_t)ssa_key(v) & (capacity - 1);
        while (table[slot].epoch == epoch && !ssa_same(&s->values[table[slot].value], v))
          slot = (slot + 1) & (capacity - 1);
        if (table[slot].epoch == epoch &&
            (!dominated || ssa_dominates(s, table[slot].block, order[i]))) {
          ssa_replace(s, (int32_t)id, table[slot].value);
          v->dead = true;
          ++reused;
          continue;
        }
        table[slot] = (LoadEntry){epoch, (int32_t)id, order[i]};
        if (live_count < LIVE_LOADS) live[live_count++] = (int32_t)id;
      } else if (ssa_value_writes(v)) {
        epoch = ++top;
        dominated = false;
        if (v->op != SO_STORE) store_count = live_count = 0;
        else {
          /* Carry the loads this store cannot overwrite into its epoch. */
          SsaPlace place = ssa_place(s, v);
          uint64_t bytes = ((uint64_t)v->aux2 & 0xff) / 8;
          uint32_t carried = 0;
          for (uint32_t r = 0; r < live_count; ++r) {
            SsaValue *load = &s->values[live[r]];
            SsaPlace at = ssa_place(s, load);
            uint64_t load_bytes = ((uint64_t)load->aux2 & 0xff) / 8;
            if (load->dead || load->op != SO_LOAD ||
                !ssa_places_disjoint(s, place, bytes, v->tbaa, at, load_bytes, load->tbaa))
              continue;
            uint32_t slot = (uint32_t)ssa_key(load) & (capacity - 1);
            while (table[slot].epoch == epoch) slot = (slot + 1) & (capacity - 1);
            table[slot] = (LoadEntry){epoch, live[r], load->block};
            live[carried++] = live[r];
          }
          live_count = carried;
          /* Join the run only when no earlier store in it can overlap. */
          bool disjoint = store_count < STORE_RUN;
          for (uint32_t r = 0; r < store_count && disjoint; ++r) {
            SsaValue *other = &s->values[stores[r]];
            SsaPlace at = ssa_place(s, other);
            uint64_t other_bytes = ((uint64_t)other->aux2 & 0xff) / 8;
            disjoint = ssa_places_disjoint(s, place, bytes, v->tbaa, at, other_bytes, other->tbaa);
          }
          if (!disjoint) store_count = 0;
          stores[store_count++] = (int32_t)id;
        }
      }
      block->values.items[kept++] = id;
    }
    block->values.count = kept;
    end_epoch[order[i]] = epoch;
    if (live_count && saved_count + live_count <= saved_capacity) {
      saved_at[order[i]] = saved_count;
      saved_n[order[i]] = (uint8_t)live_count;
      memcpy(&saved[saved_count], live, live_count * sizeof(int32_t));
      saved_count += live_count;
    }
  }
  if (reused && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: %u repeated loads reused within basic blocks\n", s->f->name, reused);
  if (forwarded && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: %u exact store loads forwarded within basic blocks\n", s->f->name, forwarded);
  return reused != 0 || forwarded != 0;
}
/* Common subexpressions: a later value equal to a dominating one reuses it.
   Checks and overflow-checked arithmetic qualify too: once a check passed,
   an identical one cannot fail. */
/* Numbers the dominator tree depth first: block a dominates block b exactly
   when enter[a] <= enter[b] and leave[b] <= leave[a]. Blocks outside `order`
   get an interval that contains nothing. The last three arrays are scratch,
   each with room for every block. */
static void ssa_dominator_numbers(Ssa *s, const uint32_t *order, uint32_t n, uint32_t *enter, uint32_t *leave,
                                  uint32_t *child, uint32_t *sibling, uint32_t *stack) {
  /* Unreached blocks get an empty interval that contains nothing. */
  for (uint32_t b = 0; b < s->block_count; ++b) { enter[b] = UINT32_MAX; leave[b] = 0; child[b] = UINT32_MAX; }
  for (uint32_t i = n; i-- > 1;) {
    uint32_t b = order[i], parent = s->blocks[b].idom;
    if (parent >= s->block_count) continue;
    sibling[b] = child[parent]; child[parent] = b;
  }
  uint32_t clock = 0, top = 0;
  stack[top++] = order[0]; enter[order[0]] = clock++;
  while (top) {
    uint32_t b = stack[top - 1], next = child[b];
    if (next != UINT32_MAX) {
      child[b] = sibling[next];
      enter[next] = clock++;
      stack[top++] = next;
    } else {
      leave[b] = clock++;
      --top;
    }
  }
}
static uint64_t ssa_cse_key(const SsaValue *v) {
  uint8_t op = v->op;
  int64_t aux2 = v->aux2;
  if (op == SO_ADDO) { op = SO_ADD; aux2 = 0; }
  else if (op == SO_SUBO) { op = SO_SUB; aux2 = 0; }
  else if (op == SO_MULO) { op = SO_MUL; aux2 = 0; }
  uint64_t h = op * UINT64_C(0x100000001b3) ^ v->cls;
  h = (h ^ (uint64_t)(uint32_t)v->a) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)(uint32_t)v->b) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)(uint32_t)v->c) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)v->aux) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)aux2 ^ (uint64_t)v->cond << 40 ^ (uint64_t)v->scale << 48) * UINT64_C(0x100000001b3);
  return h;
}
static bool ssa_cse(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t capacity = 64;
  while (capacity < 2 * s->value_count) capacity *= 2;
  size_t blocks = s->block_count ? s->block_count : 1;
  /* The hash table, then the dominator numbering. */
  int32_t *table = ssa_temp(s, capacity * sizeof(int32_t) + (n ? 5 * blocks * sizeof(uint32_t) : 0));
  if (!table) { ssa_out_of_memory(s); return false; }
  for (uint32_t i = 0; i < capacity; ++i) table[i] = -1;
  uint32_t *numbers = n ? (uint32_t *)(table + capacity) : NULL;
  uint32_t *enter = numbers, *leave = numbers ? numbers + blocks : NULL;
  if (numbers) ssa_dominator_numbers(s, order, n, enter, leave, numbers + 2 * blocks, numbers + 3 * blocks, numbers + 4 * blocks);
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    uint32_t kept = 0;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (s->has_copies) {
        uint32_t oc = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t o = 0; o < oc; ++o)
          if (*ssa_slots[o] >= 0) *ssa_slots[o] = ssa_resolve(s, *ssa_slots[o]);
      }
      bool candidate = ssa_pure(v) || v->op == SO_CHECK || v->op == SO_ADDO || v->op == SO_SUBO ||
                       v->op == SO_MULO || v->op == SO_DIV || v->op == SO_REM;
      if (candidate) {
        uint32_t slot = (uint32_t)ssa_cse_key(v) & (capacity - 1);
        int32_t found = -1;
        while (table[slot] >= 0) {
          SsaValue *other = &s->values[table[slot]];
          uint32_t at = other->block;
          bool dominates = !numbers ? ssa_dominates(s, at, b)
                           : at < s->block_count && enter[at] <= enter[b] && leave[b] <= leave[at];
          /* Unchecked arithmetic can reuse a dominating checked version of the
             same operation (never the reverse). */
          bool match = ssa_same(other, v) ||
                       (v->op == SO_ADD && other->op == SO_ADDO && other->cls == v->cls && other->a == v->a && other->b == v->b) ||
                       (v->op == SO_SUB && other->op == SO_SUBO && other->cls == v->cls && other->a == v->a && other->b == v->b) ||
                       (v->op == SO_MUL && other->op == SO_MULO && other->cls == v->cls && other->a == v->a && other->b == v->b);
          if (match && !other->dead && other->op != SO_COPY && dominates) { found = table[slot]; break; }
          slot = (slot + 1) & (capacity - 1);
        }
        if (found >= 0) {
          if (v->op == SO_CHECK) v->dead = true;
          else { ssa_replace(s, id, found); v->dead = true; }
          changed = true;
          continue;
        }
        table[slot] = (int32_t)id;
      }
      block->values.items[kept++] = id;
    }
    block->values.count = kept;
  }
  return changed;
}
/* ---- Frame memory forwarding ----

   Struct literals, call results and by-value parameters live in frame
   regions. A region whose address never escapes is touched only by loads,
   stores, copies and zeroing at known offsets. Within a block a load from
   such a region takes the value last stored to the same bytes, a copy out of
   a fully known region becomes plain stores to the destination, and stores to
   a region nobody reads are removed. Go's compiler gets the same effect by
   decomposing small structs into SSA values (decompose.go). */
enum { SSA_TRACKED = 64, SSA_UNKNOWN = -1, SSA_ZERO = -2 };
enum { REGION_ESCAPED = 1, REGION_READ = 2, REGION_SIMD = 4 };
typedef struct { int32_t value; uint32_t offset, width; int64_t type; } SsaKnown;
/* Frame offset an address points at, through copies and constant LEAs. */
static bool ssa_frame_offset(Ssa *s, int32_t id, int64_t *offset) {
  int64_t disp = 0;
  for (unsigned depth = 0; id >= 0 && depth < 16; ++depth) {
    SsaValue *v = &s->values[id];
    if (v->op == SO_COPY) id = v->a;
    else if (v->op == SO_LEA && v->b < 0) { disp += v->aux; id = v->a; }
    else if (v->op == SO_FRAME) { *offset = (int32_t)v->aux + disp; return true; }
    else return false;
  }
  return false;
}
/* Eliminate SO_ZEROMEM of a small frame object when subsequent stores in the
   same basic block completely overwrite every byte before any read. */
static bool ssa_dead_zeromem(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->dead || v->op != SO_ZEROMEM || v->aux <= 0 || v->aux > 64) continue;
      int64_t zoff = 0;
      if (!ssa_frame_offset(s, v->a, &zoff)) continue;
      int64_t zsize = v->aux;
      uint64_t full = zsize == 64 ? ~UINT64_C(0) : ((UINT64_C(1) << (unsigned)zsize) - 1);
      uint64_t covered = 0;
      for (uint32_t k2 = k + 1; k2 < block->values.count; ++k2) {
        SsaValue *u = &s->values[block->values.items[k2]];
        if (u->dead) continue;
        if (u->op == SO_STORE) {
          int64_t soff = 0, idx_off = 0;
          unsigned w = (unsigned)((u->aux2 & 0xff) / 8);
          bool idx_ok = u->b < 0;
          if (!idx_ok) {
            uint64_t ic = 0;
            if (ssa_is_const(s, u->b, &ic)) { idx_off = (int64_t)ic * u->scale; idx_ok = true; }
          }
          if (idx_ok && w > 0 && w <= 8 && ssa_frame_offset(s, u->a, &soff)) {
            int64_t pos = soff + u->aux + idx_off;
            if (pos >= zoff && pos + (int64_t)w <= zoff + zsize) {
              uint64_t mask = (w == 8 ? UINT64_C(0xff) : ((UINT64_C(1) << w) - 1)) << (unsigned)(pos - zoff);
              covered |= mask;
              if (covered == full) { v->dead = true; v->effect = false; changed = true; break; }
            }
          }
          continue;
        }
        if (u->op == SO_LOAD) {
          int64_t loff = 0;
          unsigned lw = (unsigned)((u->aux2 & 0xff) / 8);
          if (u->b < 0 && lw > 0 && ssa_frame_offset(s, u->a, &loff)) {
            int64_t lpos = loff + u->aux;
            if (lpos + (int64_t)lw <= zoff || lpos >= zoff + zsize) continue;
            if (lpos >= zoff && lpos + (int64_t)lw <= zoff + zsize) {
              uint64_t lmask = (lw == 8 ? UINT64_C(0xff) : ((UINT64_C(1) << lw) - 1)) << (unsigned)(lpos - zoff);
              if ((covered & lmask) == lmask) continue;
            }
            break;
          }
          int32_t lr = ssa_ptr_root(s, u->a);
          if (lr >= 0 && (s->values[lr].op == SO_PARAM || (s->values[lr].op == SO_SYMBOL && s->values[lr].aux2 == SYM_GLOBAL)))
            continue;
          break;
        }
        if (ssa_pure(u) || u->op == SO_CHECK || u->op == SO_CHECK_SHL || u->op == SO_ADDO || u->op == SO_SUBO ||
            u->op == SO_MULO || u->op == SO_DIV || u->op == SO_REM)
          continue;
        break;
      }
    }
  }
  return changed;
}
/* Region containing a frame offset, or -1. Offsets fall as regions are reserved. */
static int32_t ssa_region(Ssa *s, int64_t offset) {
  uint32_t lo = 0, hi = s->region_count;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if ((int32_t)s->regions[mid].offset > offset) lo = mid + 1; else hi = mid;
  }
  if (lo == s->region_count || offset >= (int64_t)(int32_t)s->regions[lo].offset + s->regions[lo].size) return -1;
  return (int32_t)lo;
}
/* Region and offset within it that a memory operation addresses, or -1. */
static int32_t ssa_region_access(Ssa *s, int32_t address, int64_t disp, uint64_t size, uint32_t *at, bool *inside) {
  int64_t offset;
  *inside = false;
  if (!ssa_frame_offset(s, address, &offset)) return -1;
  int32_t r = ssa_region(s, offset + disp);
  if (r < 0) r = ssa_region(s, offset);
  if (r < 0) return -1;
  int64_t start = (int32_t)s->regions[r].offset, rel = offset + disp - start;
  *inside = rel >= 0 && (uint64_t)rel + size <= s->regions[r].size;
  *at = (uint32_t)rel;
  return r;
}
static uint64_t ssa_access_size(const SsaValue *v) {
  return v->op == SO_LOAD || v->op == SO_STORE ? (uint64_t)(v->aux2 & 0xff) / 8 : (uint64_t)v->aux;
}
/* Marks regions whose address escapes and regions something reads. */
static void ssa_classify_regions(Ssa *s, const uint32_t *order, uint32_t n, uint8_t *state) {
  memset(state, 0, s->region_count);
  if (s->x87_offset) {
    int32_t r = ssa_region(s, (int32_t)s->x87_offset);
    if (r >= 0) state[r] |= REGION_ESCAPED;
  }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < count; ++j) {
        int32_t operand = *ssa_slots[j];
        int64_t offset;
        if (operand < 0 || !ssa_frame_offset(s, operand, &offset)) continue;
        int32_t r = ssa_region(s, offset);
        if (r < 0) continue;
        bool address = ssa_slots[j] == &v->a, source = ssa_slots[j] == &v->b;
        if (v->op == SO_COPY || (v->op == SO_LEA && v->b < 0)) continue; /* checked at their uses */
        bool memory = ((v->op == SO_LOAD || v->op == SO_STORE) && address && v->b < 0) ||
                      ((v->op == SO_COPYMEM || v->op == SO_ZEROMEM) && address) || (v->op == SO_COPYMEM && source);
        uint32_t at;
        bool inside = false;
        if (memory) ssa_region_access(s, operand, source || v->op == SO_COPYMEM || v->op == SO_ZEROMEM ? 0 : v->aux,
                                      ssa_access_size(v), &at, &inside);
        if (!memory || !inside) {
          state[r] |= REGION_ESCAPED;
          if (((v->op == SO_BYTE_COUNT || v->op == SO_SUM || v->op == SO_AXPY || v->op == SO_SVECTOR) && address) ||
              (v->op == SO_COPYN && source) ||
              (v->op == SO_SIMD && !address) ||
              v->op == SO_SIMD_CMP) state[r] |= REGION_READ;
          if (v->op == SO_SIMD || v->op == SO_SIMD_CMP) state[r] |= REGION_SIMD;
          continue;
        }
        if (v->op == SO_LOAD || source) state[r] |= REGION_READ;
      }
    }
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) {
      int64_t offset;
      int32_t r = controls[c] >= 0 && ssa_frame_offset(s, controls[c], &offset) ? ssa_region(s, offset) : -1;
      if (r >= 0) state[r] |= REGION_ESCAPED;
    }
  }
  /* Propagate REGION_SIMD across 16/32-byte SO_COPYMEM so ssa_snapshot_copy
     keeps vector loads/stores intact for ssa_promote_simd. */
  bool simd_changed = true;
  for (unsigned pass = 0; pass < 4 && simd_changed; ++pass) {
    simd_changed = false;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      for (uint32_t k = 0; k < block->values.count; ++k) {
        SsaValue *v = &s->values[block->values.items[k]];
        if (v->op != SO_COPYMEM || (v->aux != 16 && v->aux != 32)) continue;
        int64_t doff = 0, soff = 0;
        int32_t dr = v->a >= 0 && ssa_frame_offset(s, v->a, &doff) ? ssa_region(s, doff) : -1;
        int32_t sr = v->b >= 0 && ssa_frame_offset(s, v->b, &soff) ? ssa_region(s, soff) : -1;
        if (dr >= 0 && sr >= 0) {
          if ((state[dr] & REGION_SIMD) && !(state[sr] & REGION_SIMD)) { state[sr] |= REGION_SIMD; simd_changed = true; }
          if ((state[sr] & REGION_SIMD) && !(state[dr] & REGION_SIMD)) { state[dr] |= REGION_SIMD; simd_changed = true; }
        }
      }
    }
  }
}
/* Replaces the value at position k of block b with `count` new values. */
static void ssa_splice(Ssa *s, uint32_t b, uint32_t k, const int32_t *items, uint32_t count) {
  SsaList *list = &s->blocks[b].values;
  for (uint32_t i = 1; i < count; ++i) ssa_push(s, list, 0);
  if (s->failed) return;
  memmove(list->items + k + count, list->items + k + 1, (list->count - k - count) * sizeof(uint32_t));
  for (uint32_t i = 0; i < count; ++i) list->items[k + i] = (uint32_t)items[i];
}
static bool ssa_address_facts(Ssa *s, int32_t id, unsigned *align, bool guard, unsigned depth);
/* A copy out of a region whose bytes are all known becomes stores; returns
   whether it did. */
static bool ssa_copy_known(Ssa *s, uint32_t b, uint32_t k, const int32_t *owner, const SsaKnown *known) {
  SsaValue *v = &s->values[s->blocks[b].values.items[k]];
  int32_t destination = v->a;
  uint32_t size = (uint32_t)v->aux, at = 0, count = 0;
  /* An empty copy needs no stores; ssa_splice requires a nonempty replacement. */
  if (!size) return false;
  bool all_zero = true;
  for (uint32_t i = 0; i < size; ++i)
    if (owner[i] != SSA_ZERO) { all_zero = false; break; }
  if (all_zero) {
    /* Keep the fill as one operation: its target emitter handles arbitrary
       destination alignment without manufacturing byte stores here. */
    v->op = SO_ZEROMEM;
    v->b = v->c = -1;
    v->aux2 = 0;
    return true;
  }
  int32_t items[2 * SSA_TRACKED + 1];
  int32_t zero = -1;
  unsigned alignment = 0;
  if (!ssa_address_facts(s, destination, &alignment, false, 0)) alignment = 0;
  /* x86-64 and AArch64 scalar stores work at any address, as LLVM assumes
     for both without strict alignment. */
  if (!s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32) alignment = 3;
  while (at < size) {
    int32_t owned = owner[at];
    uint32_t width;
    int32_t value;
    int64_t type;
    if (owned == SSA_ZERO) {
      /* A byte-array destination may be odd even when the source region
         and copy size are aligned. Widen only with destination address proof. */
      width = 1u << (alignment < 3 ? alignment : 3);
      while (width > 1 && (at % width || at + width > size)) width /= 2;
      for (uint32_t i = 0; i < width; ++i) if (owner[at + i] != SSA_ZERO) width = 1;
      if (zero < 0) { zero = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, 0, 0); items[count++] = zero; }
      value = zero; type = SSA_MEM(width * 8, 0, 0);
    } else if (owned >= 0 && known[owned].offset == at && at + known[owned].width <= size) {
      width = known[owned].width;
      /* Known payloads keep their original type and width. If the destination
         cannot support that width, leave the copy for bytewise lowering. */
      if (width > (1u << (alignment < 3 ? alignment : 3)) || at % width) return false;
      for (uint32_t i = 0; i < width; ++i) if (owner[at + i] != owned) return false;
      value = known[owned].value; type = known[owned].type;
    } else return false;
    if (s->failed) return false;
    items[count++] = ssa_value(s, b, SO_STORE, SC_NONE, destination, -1, value, at, type);
    at += width;
  }
  if (s->failed) return false;
  s->values[s->blocks[b].values.items[k]].dead = true;
  ssa_splice(s, b, k, items, count);
  return !s->failed;
}
/* Expose small aggregate snapshots to forwarding. Read the complete source
   before writing the private destination, preserving overlap and snapshot
   semantics even if later code changes the source. x86 and AArch64 permit
   these unaligned word loads; other targets retain their copy lowering. */
static bool ssa_snapshot_copy(Ssa *s, uint32_t b, uint32_t k) {
  SsaValue original = s->values[s->blocks[b].values.items[k]];
  if (s->ctx->rv64 || original.aux <= 0 || original.aux > 32) return false;
  /* Copying a struct of 32-bit fields in 64-bit words would miss store
     forwarding from the field stores before it. */
  bool x86 = !s->ctx->rv32 && !s->ctx->t32;
  uint32_t width = original.aux % 8 == 0 && (!x86 || original.scale != 4) ? 8 : 4;
  if (original.aux % width || (width == 4 && !x86)) return false;
  int32_t items[16], loads[8];
  uint32_t words = (uint32_t)original.aux / width, count = 0;
  int64_t type = SSA_MEM(width * 8, 0, 0);
  for (uint32_t i = 0; i < words; ++i) {
    loads[i] = ssa_value(s, b, SO_LOAD, SC_INT, original.b, -1, -1, i * width, type);
    items[count++] = loads[i];
  }
  for (uint32_t i = 0; i < words; ++i)
    items[count++] = ssa_value(s, b, SO_STORE, SC_NONE, original.a, -1, loads[i], i * width, type);
  if (s->failed) return false;
  s->values[s->blocks[b].values.items[k]].dead = true;
  ssa_splice(s, b, k, items, count);
  return !s->failed;
}
/* SO_COPYN of a constant count up to eight bytes, as a one-character
   `fmt.write` or writer put has once the text's length is known, becomes
   byte loads and stores in the forward loop's order: load byte i, store
   byte i. Overlapping ranges see what the loop would see, and the copy no
   longer ties up RDI, RSI and RCX or runs the length dispatch. */
static bool ssa_small_copies(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    for (uint32_t k = 0; k < s->blocks[b].values.count && !s->failed; ++k) {
      SsaValue *v = &s->values[s->blocks[b].values.items[k]];
      uint64_t count;
      if (v->dead || v->op != SO_COPYN || !ssa_is_const(s, ssa_resolve(s, v->c), &count) || count > 8) continue;
      if (!count) { v->dead = true; changed = true; continue; }
      int32_t destination = ssa_resolve(s, v->a), source = ssa_resolve(s, v->b), items[16];
      int64_t type = SSA_MEM(8, 0, 0);
      for (uint32_t j = 0; j < count; ++j) {
        items[2 * j] = ssa_value(s, b, SO_LOAD, SC_INT, source, -1, -1, j, type);
        if (s->failed) return changed;
        items[2 * j + 1] = ssa_value(s, b, SO_STORE, SC_NONE, destination, -1, items[2 * j], j, type);
      }
      if (s->failed) return changed;
      s->values[s->blocks[b].values.items[k]].dead = true;
      ssa_splice(s, b, k, items, 2 * (uint32_t)count);
      k += 2 * (uint32_t)count - 1;
      changed = true;
    }
  }
  return changed;
}
/* Object a copy operand addresses: frame region r + 1, or -(symbol + 1) for
   a global addressed directly; 0 when unknown. */
static int64_t ssa_copy_object(Ssa *s, int32_t address, uint64_t size) {
  bool inside;
  uint32_t at;
  int32_t r = ssa_region_access(s, address, 0, size, &at, &inside);
  if (r >= 0) return inside ? r + 1 : 0;
  while (address >= 0 && s->values[address].op == SO_COPY) address = s->values[address].a;
  SsaValue *v = address >= 0 ? &s->values[address] : NULL;
  if (v && v->op == SO_SYMBOL && v->aux2 == SYM_GLOBAL && v->c == 0) return -(int64_t)v->aux - 1;
  return 0;
}
/* Copies between different objects, or out of a region whose address never
   escapes, cannot overlap; they skip memmove's direction test. */
static void ssa_disjoint_copies(Ssa *s, const uint32_t *order, uint32_t n, const uint8_t *state) {
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->op != SO_COPYMEM || v->aux2) continue;
      int64_t to = ssa_copy_object(s, v->a, (uint64_t)v->aux), from = ssa_copy_object(s, v->b, (uint64_t)v->aux);
      bool hidden = (from > 0 && !(state[from - 1] & REGION_ESCAPED)) || (to > 0 && !(state[to - 1] & REGION_ESCAPED));
      if ((to && from && to != from) || (hidden && to != from)) v->aux2 = 1;
    }
  }
}
static int32_t ssa_insert(Ssa *s, uint32_t b, uint32_t *k, SsaOp op, int32_t a, int32_t c, int64_t aux, int64_t aux2);
/* An integer load that spans several known stores and zeroed bytes, as a
   copy of a small struct built field by field reads them (a literal passed
   by value or returned in registers): its value is built from the stored
   values, each zero-extended, shifted into place and or-ed in. The CPU
   cannot forward a load wider than the stores it covers; that stall cost
   the lang-compare parser's add_node most of its time. The new values go
   before the load at *k, which becomes a copy of the result. */
static bool ssa_compose_load(Ssa *s, uint32_t b, uint32_t *k, uint32_t id, const int32_t *bytes, uint32_t at,
                             uint64_t size, bool sign, const SsaKnown *known, uint32_t local, uint32_t region_size) {
  int32_t parts[8];
  unsigned count = 0;
  for (uint32_t j = 0; j < size;) {
    int32_t e = bytes[j];
    if (e == SSA_ZERO) { ++j; continue; }
    if (e < 0) return false;
    const SsaKnown *x = &known[e];
    if (x->offset != at + j || x->width > size - j || (x->type >> 9 & 1) || s->values[x->value].cls != SC_INT) return false;
    for (uint32_t m = 1; m < x->width; ++m) if (bytes[j + m] != e) return false;
    /* As for a whole value: across blocks only constants and small structs. */
    if ((uint32_t)e < local && s->values[x->value].op != SO_CONST && region_size > 32) return false;
    parts[count++] = e;
    j += x->width;
  }
  if (!count) return false;
  int32_t result = -1;
  for (unsigned i = 0; i < count && !s->failed; ++i) {
    const SsaKnown *x = &known[parts[i]];
    int32_t value = x->value;
    unsigned shift = 8 * (x->offset - at);
    if (x->width < 8) value = ssa_insert(s, b, k, SO_EXT, value, -1, 8 * x->width, 0);
    if (shift) value = ssa_insert(s, b, k, SO_SHL, value, ssa_insert(s, b, k, SO_CONST, -1, -1, shift, 0), 0, 0);
    result = result < 0 ? value : ssa_insert(s, b, k, SO_OR, result, value, 0, 0);
  }
  if (size < 8 && sign && !s->failed) result = ssa_insert(s, b, k, SO_EXT, result, -1, 8 * size, 1);
  if (s->failed) return false;
  ssa_replace(s, id, result);
  return true;
}
static bool ssa_forward(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t regions = s->region_count;
  if (!regions) return false;
  /* One block: owner, saved, touched, saved_regions, writer, then state. */
  int32_t *owner = ssa_temp(s, (size_t)regions * (2 * SSA_TRACKED * sizeof(int32_t) + 3 * sizeof(uint32_t) + 1));
  int32_t *saved = owner ? owner + (size_t)regions * SSA_TRACKED : NULL;
  uint32_t *touched = owner ? (uint32_t *)(saved + (size_t)regions * SSA_TRACKED) : NULL, touched_count = 0;
  uint32_t *saved_regions = touched ? touched + regions : NULL, saved_count = 0;
  /* A region written in one block only: what that block leaves holds
     wherever the block dominates. */
  uint32_t *writer = saved_regions ? saved_regions + regions : NULL;
  uint8_t *state = writer ? (uint8_t *)(writer + regions) : NULL;
  SsaKnown *known = NULL;
  uint32_t known_count = 0, known_capacity = 0;
  bool changed = false;
  if (!state || !owner || !touched || !saved_regions || !writer || !saved) { ssa_out_of_memory(s); goto done; }
  ssa_classify_regions(s, order, n, state);
  memset(owner, 0xff, (size_t)regions * SSA_TRACKED * sizeof(int32_t));
  for (uint32_t r = 0; r < regions; ++r) writer[r] = UINT32_MAX;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if ((v->op != SO_STORE || v->b >= 0) && v->op != SO_COPYMEM && v->op != SO_ZEROMEM) continue;
      bool inside;
      uint32_t at;
      int32_t r = ssa_region_access(s, v->a, v->op == SO_STORE ? v->aux : 0, ssa_access_size(v), &at, &inside);
      if (r >= 0) writer[r] = writer[r] == UINT32_MAX || writer[r] == order[i] ? order[i] : UINT32_MAX - 1;
    }
  }
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    for (uint32_t t = 0; t < touched_count; ++t)
      memset(owner + (size_t)touched[t] * SSA_TRACKED, 0xff, SSA_TRACKED * sizeof(int32_t));
    touched_count = 0;
    uint32_t local = known_count; /* entries from here on belong to this block */
    for (uint32_t si = 0; si < saved_count; ++si) {
      uint32_t r = saved_regions[si];
      if (!ssa_dominates(s, writer[r], b)) continue;
      memcpy(owner + (size_t)r * SSA_TRACKED, saved + (size_t)r * SSA_TRACKED, SSA_TRACKED * sizeof(int32_t));
      touched[touched_count++] = r;
    }
    for (uint32_t k = 0; k < s->blocks[b].values.count && !s->failed; ++k) {
      uint32_t id = s->blocks[b].values.items[k];
      SsaValue *v = &s->values[id];
      if (v->op != SO_LOAD && v->op != SO_STORE && v->op != SO_COPYMEM && v->op != SO_ZEROMEM) continue;
      bool inside;
      uint32_t at;
      uint64_t size = ssa_access_size(v);
      /* A copy out of a tracked region. */
      if (v->op == SO_COPYMEM) {
        uint32_t from;
        int32_t source = ssa_region_access(s, v->b, 0, size, &from, &inside), target;
        uint32_t to;
        bool target_inside;
        target = ssa_region_access(s, v->a, 0, size, &to, &target_inside);
        if (source >= 0 && inside && !(state[source] & REGION_ESCAPED) && s->regions[source].size <= SSA_TRACKED &&
            target != source && ssa_copy_known(s, b, k, owner + (size_t)source * SSA_TRACKED + from, known)) {
          changed = true;
          --k; /* the new stores update what the destination holds */
          continue;
        }
        if (target >= 0 && target_inside && !(state[target] & (REGION_ESCAPED | REGION_SIMD)) &&
            s->regions[target].size <= SSA_TRACKED && ssa_snapshot_copy(s, b, k)) {
          changed = true;
          --k;
          continue;
        }
        /* A rejected forwarding attempt may still grow the value array. */
        if (s->failed) break;
        v = &s->values[id];
      }
      if (s->failed) break;
      /* Copy expansion can grow the value array even when it cannot finish. */
      v = &s->values[id];
      if (v->op == SO_LOAD && v->b >= 0) continue;
      int32_t r = ssa_region_access(s, v->a, v->op == SO_LOAD || v->op == SO_STORE ? v->aux : 0, size, &at, &inside);
      if (r < 0 || !inside || (state[r] & REGION_ESCAPED) || s->regions[r].size > SSA_TRACKED) continue;
      int32_t *bytes = owner + (size_t)r * SSA_TRACKED + at;
      bool seen = false;
      for (uint32_t t = 0; t < touched_count && !seen; ++t) seen = touched[t] == (uint32_t)r;
      if (!seen) touched[touched_count++] = (uint32_t)r;
      if (v->op == SO_LOAD) {
        unsigned bits = (unsigned)(v->aux2 & 0xff);
        bool sign = v->aux2 >> 8 & 1, floating = v->aux2 >> 9 & 1;
        bool zero = true;
        for (uint32_t j = 0; j < size; ++j) zero = zero && bytes[j] == SSA_ZERO;
        if (zero) {
          v->op = SO_CONST; v->a = v->b = v->c = -1; v->aux = 0; v->aux2 = 0; v->effect = false;
          changed = true;
          continue;
        }
        int32_t e = bytes[0];
        if (e >= 0 && !floating && size < known[e].width && !(known[e].type >> 9 & 1) &&
            at >= known[e].offset && at + size <= known[e].offset + known[e].width &&
            !((uint32_t)e < local && s->values[known[e].value].op != SO_CONST && s->regions[r].size > 32)) {
          /* Narrower integer load contained inside one wider integer store
             (e.g. T!Err payload or u16 field read from a copied 32/64-bit word). */
          bool whole = true;
          for (uint32_t j = 0; j < size; ++j) whole = whole && bytes[j] == e;
          if (whole) {
            int32_t src_val = known[e].value;
            unsigned shift = (at - known[e].offset) * 8;
            if (shift) {
              int32_t sc = ssa_insert(s, b, &k, SO_CONST, -1, -1, shift, 0);
              src_val = ssa_insert(s, b, &k, SO_SHR, src_val, sc, 0, 0);
              if (s->failed) break;
              v = &s->values[id];
            }
            v->op = SO_EXT; v->a = src_val; v->b = v->c = -1; v->aux = bits; v->aux2 = sign; v->effect = false; v->cls = SC_INT;
            changed = true;
            continue;
          }
        }
        if (e < 0 || known[e].offset != at || known[e].width != size) {
          if (!floating && size <= 8 && ssa_compose_load(s, b, &k, id, bytes, at, size, sign, known, local, s->regions[r].size))
            changed = true;
          continue;
        }
        /* Across blocks only constants and small structs: other values would
           stay live through the gap and cost registers or spills. */
        if ((uint32_t)e < local && s->values[known[e].value].op != SO_CONST && s->regions[r].size > 32) continue;
        bool whole = true;
        for (uint32_t j = 0; j < size; ++j) whole = whole && bytes[j] == e;
        int64_t stored = known[e].type;
        if (!whole || (stored & 0xff) != bits) continue;
        /* A snapshot stores float fields through integer registers. */
        if (floating && !(stored >> 9 & 1) && (bits == 32 || bits == 64) && s->values[known[e].value].cls == SC_INT) {
          v->op = SO_BITS; v->a = known[e].value; v->b = v->c = -1; v->aux = v->aux2 = 0; v->effect = false;
          changed = true;
          continue;
        }
        if ((stored >> 9 & 1) != floating) continue;
        if (floating || bits == 64) ssa_replace(s, id, known[e].value);
        else { v->op = SO_EXT; v->a = known[e].value; v->b = v->c = -1; v->aux = bits; v->aux2 = sign; v->effect = false; v->cls = SC_INT; }
        changed = true;
        continue;
      }
      int32_t fill = SSA_UNKNOWN;
      if (v->op == SO_ZEROMEM) fill = SSA_ZERO;
      else if (v->op == SO_STORE && v->b < 0) {
        known = ssa_grow_temp(s, known, &known_capacity, known_count + 1, sizeof(SsaKnown));
        if (s->failed) break;
        known[known_count] = (SsaKnown){v->c, at, (uint32_t)size, v->aux2};
        fill = (int32_t)known_count++;
      }
      for (uint32_t j = 0; j < size; ++j) bytes[j] = fill;
    }
    for (uint32_t t = 0; t < touched_count; ++t) {
      uint32_t r = touched[t];
      if (writer[r] == b && !(state[r] & REGION_ESCAPED) && owner[(size_t)r * SSA_TRACKED] != SSA_UNKNOWN) {
        memcpy(saved + (size_t)r * SSA_TRACKED, owner + (size_t)r * SSA_TRACKED, SSA_TRACKED * sizeof(int32_t));
        saved_regions[saved_count++] = r;
      }
    }
  }
  if (s->failed) goto done;
  /* Stores to regions nothing reads any more. Without a forwarded load the
     classification from the start still holds. */
  if (changed) ssa_classify_regions(s, order, n, state);
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    uint32_t kept = 0;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->op == SO_STORE || v->op == SO_COPYMEM || v->op == SO_ZEROMEM) {
        bool inside;
        uint32_t at;
        int32_t r = ssa_region_access(s, v->a, v->op == SO_STORE ? v->aux : 0, ssa_access_size(v), &at, &inside);
        if (r >= 0 && inside && !(state[r] & (REGION_ESCAPED | REGION_READ)) && (v->op != SO_STORE || v->b < 0)) {
          v->dead = true;
          changed = true;
          continue;
        }
      }
      block->values.items[kept++] = id;
    }
    block->values.count = kept;
  }
  ssa_disjoint_copies(s, order, n, state);
done:
  return changed;
}
/* Unsigned bounds of a value where `block` executes: arithmetic over
   constants, induction variables and the branch conditions that dominate
   the block, in the spirit of Go's prove pass. */
static bool ssa_nonnegative(Ssa *s, int32_t id, unsigned depth);
static void ssa_range(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth);
static bool ssa_nonnegative(Ssa *s, int32_t id, unsigned depth) {
  if (id < 0 || depth > 6) return false;
  SsaValue *v = &s->values[id];
  uint64_t c;
  switch (v->op) {
  case SO_CONST: return v->cls == SC_INT && (int64_t)v->aux >= 0;
  case SO_EXT: return !v->aux2 && v->aux < 64;
  case SO_CMP: case SO_FCMP: return true;
  case SO_AND: return ssa_nonnegative(s, v->a, depth + 1) || ssa_nonnegative(s, v->b, depth + 1);
  case SO_SHR: return ssa_is_const(s, v->b, &c) && c > 0;
  case SO_LOAD: return !(v->aux2 >> 9 & 1) && !(v->aux2 >> 8 & 1) && (v->aux2 & 0xff) < 64;
  case SO_ADDO: case SO_MULO:
    /* Checked signed arithmetic of non-negative values stays non-negative. */
    return v->aux2 && ssa_nonnegative(s, v->a, depth + 1) && ssa_nonnegative(s, v->b, depth + 1);
  case SO_PHI: {
    /* An induction variable: every operand non-negative or the phi plus a
       non-negative step through checked addition. */
    for (uint32_t i = 0; i < v->count; ++i) {
      int32_t op = (int32_t)s->lists[v->list + i];
      SsaValue *o = &s->values[op];
      if (o->op == SO_ADDO && o->aux2 && o->a == id && ssa_nonnegative(s, o->b, depth + 1)) continue;
      /* Steps of signed loop counters stay below their exit bound. */
      if (o->op == SO_ADD && o->a == id && o->aux2 == 1) continue;
      if (!ssa_nonnegative(s, op, depth + 1)) return false;
    }
    return true;
  }
  default: return false;
  }
}
static bool ssa_fact(Ssa *s, uint32_t block, int32_t *compare, bool *holds, uint32_t *next) {
  /* The condition a single-predecessor block is reached under. */
  SsaBlock *b = &s->blocks[block];
  *next = b->idom;
  if (b->preds.count != 1) return false;
  SsaBlock *p = &s->blocks[b->preds.items[0]];
  if (p->kind != SB_IF || p->control < 0 || s->values[p->control].op != SO_CMP) return false;
  *compare = p->control;
  *holds = p->succ[0] == block;
  return p->succ[0] != p->succ[1];
}
/* The blocks a fact query for `id` visits: of the 64 nearest dominators of
   `block` (itself included), those that may carry a fact, nearest first.
   ssa_prove indexes facts by the values they compare, so a query visits
   only those; elsewhere it walks the dominator chain. Facts can vanish
   while proving, never appear, so callers still check ssa_fact. */
static uint32_t ssa_fact_blocks(Ssa *s, int32_t id, uint32_t block, uint32_t out[64]) {
  uint32_t count = 0;
  if (!s->fact_start || id < 0 || (uint32_t)id >= s->fact_value_count) {
    if (s->fact_start) return 0; /* created while proving: no fact compares it */
    uint32_t at = block;
    for (unsigned steps = 0; steps < 64 && at != UINT32_MAX; ++steps) {
      out[count++] = at;
      if (at == s->blocks[at].idom || !s->blocks[at].depth) break;
      at = s->blocks[at].idom;
    }
    return count;
  }
  uint32_t depth = s->blocks[block].depth;
  for (uint32_t i = s->fact_start[id]; i < s->fact_start[id + 1]; ++i) {
    uint32_t f = s->fact_blocks[i], fd = s->blocks[f].depth;
    if (fd > depth || depth - fd >= 64) continue;
    if (s->dom_enter[f] > s->dom_enter[block] || s->dom_leave[block] > s->dom_leave[f]) continue;
    /* Distinct dominators have distinct depths: insert nearest first. */
    uint32_t j = count++;
    while (j && s->blocks[out[j - 1]].depth < fd) { out[j] = out[j - 1]; --j; }
    out[j] = f;
  }
  return count;
}
/* Indexes every block entry fact by the values its comparison reads, and
   numbers the dominator tree so dominance is an interval test. */
static bool ssa_fact_index(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t values = s->value_count, blocks = s->block_count ? s->block_count : 1;
  /* dom_enter owns one block: the intervals, then the numbering's scratch. */
  s->dom_enter = ssa_temp(s, 5 * (size_t)blocks * sizeof(uint32_t));
  s->dom_leave = s->dom_enter ? s->dom_enter + blocks : NULL;
  s->fact_start = ssa_temp_zero(s, (size_t)((size_t)values + 2) * (sizeof(uint32_t)));
  if (!s->dom_enter || !s->fact_start || !n) {
    s->dom_enter = s->dom_leave = s->fact_start = NULL;
    return false;
  }
  ssa_dominator_numbers(s, order, n, s->dom_enter, s->dom_leave, s->dom_enter + 2 * blocks,
                        s->dom_enter + 3 * blocks, s->dom_enter + 4 * blocks);
  for (int pass = 0; pass < 2; ++pass) {
    for (uint32_t b = 0; b < s->block_count; ++b) {
      int32_t compare; bool holds; uint32_t next;
      if (!ssa_fact(s, b, &compare, &holds, &next)) continue;
      SsaValue *cmp = &s->values[compare];
      int32_t operands[2] = {cmp->a, cmp->b};
      for (int k = 0; k < 2; ++k) {
        int32_t v = operands[k];
        if (v < 0 || (k && v == operands[0])) continue;
        if (!pass) ++s->fact_start[v + 2];
        else s->fact_blocks[s->fact_start[v + 1]++] = b;
      }
    }
    if (!pass) {
      for (uint32_t v = 0; v < values; ++v) s->fact_start[v + 2] += s->fact_start[v + 1];
      s->fact_blocks = ssa_temp(s, ((size_t)s->fact_start[values + 1] + 1) * sizeof(uint32_t));
      if (!s->fact_blocks) {
        s->fact_start = s->dom_enter = s->dom_leave = NULL;
        return false;
      }
    }
  }
  s->fact_value_count = values;
  return true;
}
static Cond ssa_negate(Cond c) { return (Cond)(c ^ 1); }
static Cond ssa_swap(Cond c) {
  switch (c) {
  case CC_B: return CC_A; case CC_A: return CC_B; case CC_BE: return CC_AE; case CC_AE: return CC_BE;
  case CC_L: return CC_G; case CC_G: return CC_L; case CC_LE: return CC_GE; case CC_GE: return CC_LE;
  default: return c;
  }
}
enum { SSA_RANGE_MEMO = 4096 };
typedef struct SsaRangeMemo {
  int32_t id;
  uint32_t block, depth, stamp;
  uint64_t lo, hi;
} SsaRangeMemo;
static void ssa_range_compute(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth);
/* The result depends on the depth through the recursion limit, so the memo
   keys on it too and returns exactly what the computation would. */
static void ssa_range(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth) {
  *lo = 0; *hi = UINT64_MAX;
  if (id < 0 || depth > 8) return;
  if (!s->range_memo) { ssa_range_compute(s, id, block, lo, hi, depth); return; }
  SsaRangeMemo *slot = &s->range_memo[((uint32_t)id * 9 + depth + block * 0x9e3779b1u) & (SSA_RANGE_MEMO - 1)];
  if (slot->stamp == s->range_stamp && slot->id == id && slot->block == block && slot->depth == depth) {
    *lo = slot->lo; *hi = slot->hi;
    return;
  }
  ssa_range_compute(s, id, block, lo, hi, depth);
  slot = &s->range_memo[((uint32_t)id * 9 + depth + block * 0x9e3779b1u) & (SSA_RANGE_MEMO - 1)];
  *slot = (SsaRangeMemo){id, block, depth, s->range_stamp, *lo, *hi};
}
static void ssa_range(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth);
/* Match unsigned (x / c) * c (optionally wrapped in unsigned SO_EXT on the
   quotient or product when x already fits in the extended width). Returns
   the dividend id (or -1) and sets *out_c to the positive divisor c. */
static int32_t ssa_match_div_mul(Ssa *s, int32_t id, uint32_t block, unsigned depth, uint64_t *out_c) {
  if (id < 0 || depth > 8) return -1;
  uint64_t mul_mask = UINT64_MAX;
  SsaValue *mv = &s->values[id];
  if (mv->op == SO_EXT && !mv->aux2 && mv->aux > 0 && mv->aux < 64 && mv->a >= 0) {
    mul_mask = (UINT64_C(1) << mv->aux) - 1;
    mv = &s->values[mv->a];
  }
  if (!((mv->op == SO_MUL || (mv->op == SO_MULO && !mv->aux2)) && mv->a >= 0 && mv->b >= 0)) return -1;
  int32_t qid = -1; uint64_t dc = 0;
  if (ssa_is_const(s, mv->b, &dc) && dc > 0) qid = mv->a;
  else if (ssa_is_const(s, mv->a, &dc) && dc > 0) qid = mv->b;
  if (qid < 0) return -1;
  uint64_t q_mask = UINT64_MAX;
  SsaValue *qv = &s->values[qid];
  if (qv->op == SO_EXT && !qv->aux2 && qv->aux > 0 && qv->aux < 64 && qv->a >= 0) {
    q_mask = (UINT64_C(1) << qv->aux) - 1;
    qv = &s->values[qv->a];
  }
  uint64_t qc = 0;
  if (qv->op != SO_DIV || qv->aux2 || qv->a < 0 || !ssa_is_const(s, qv->b, &qc) || qc != dc) return -1;
  uint64_t req_mask = mul_mask < q_mask ? mul_mask : q_mask;
  if (req_mask < UINT64_MAX) {
    uint64_t xlo = 0, xhi = UINT64_MAX;
    ssa_range(s, qv->a, block, &xlo, &xhi, depth + 1);
    if (xhi > req_mask) return -1;
  }
  *out_c = dc;
  return qv->a;
}
/* Whether a and b represent the same non-negative value up to a no-op unsigned SO_EXT. */
static bool ssa_same_uval(Ssa *s, int32_t a, int32_t b, uint32_t block, unsigned depth) {
  if (a == b) return true;
  if (a < 0 || b < 0) return false;
  SsaValue *va = &s->values[a], *vb = &s->values[b];
  if (va->op == SO_EXT && !va->aux2 && va->aux > 0 && va->aux < 64 && va->a == b) {
    uint64_t lo = 0, hi = UINT64_MAX;
    ssa_range(s, b, block, &lo, &hi, depth + 1);
    return hi <= (UINT64_C(1) << va->aux) - 1;
  }
  if (vb->op == SO_EXT && !vb->aux2 && vb->aux > 0 && vb->aux < 64 && vb->a == a) {
    uint64_t lo = 0, hi = UINT64_MAX;
    ssa_range(s, a, block, &lo, &hi, depth + 1);
    return hi <= (UINT64_C(1) << vb->aux) - 1;
  }
  return false;
}
static void ssa_range_compute(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth) {
  SsaValue *v = &s->values[id];
  uint64_t alo, ahi, blo, bhi, c;
  if (v->w32) { *hi = UINT32_MAX; return; }
  switch (v->op) {
  case SO_CONST: if (v->cls == SC_INT) *lo = *hi = (uint64_t)v->aux; return;
  case SO_EXT:
    if (!v->aux2 && v->aux < 64) { ssa_range(s, v->a, block, &alo, &ahi, depth + 1);
      uint64_t mask = (UINT64_C(1) << v->aux) - 1;
      if (ahi <= mask) { *lo = alo; *hi = ahi; } else *hi = mask; }
    break;
  case SO_AND:
    if (ssa_is_const(s, v->b, &c)) *hi = c;
    else if (ssa_is_const(s, v->a, &c)) *hi = c;
    break;
  case SO_CMP: case SO_FCMP: *hi = 1; return;
  case SO_LOAD:
    if (!(v->aux2 >> 9 & 1) && !(v->aux2 >> 8 & 1) && (v->aux2 & 0xff) < 64) *hi = (UINT64_C(1) << (v->aux2 & 0xff)) - 1;
    break;
  case SO_ADD: case SO_ADDO:
    if (v->op == SO_ADD && v->a >= 0 && s->values[v->a].op == SO_PHI && depth > 0) break; /* wrapping counter step */
    ssa_range(s, v->a, block, &alo, &ahi, depth + 1); ssa_range(s, v->b, block, &blo, &bhi, depth + 1);
    if (ahi <= UINT64_MAX - bhi) { *lo = alo + blo; *hi = ahi + bhi; }
    break;
  case SO_SUB: case SO_SUBO:
    /* Unsigned intervals only: never infer through signed checked subtraction. */
    if (v->op == SO_SUBO && v->aux2) break;
    /* Exact remainder pattern: x - (x / c) * c is always in [0, c - 1]. */
    if (v->a >= 0 && v->b >= 0) {
      uint64_t dc = 0;
      int32_t dx = ssa_match_div_mul(s, v->b, block, depth + 1, &dc);
      if (dx >= 0 && ssa_same_uval(s, dx, v->a, block, depth + 1)) {
        *lo = 0; *hi = dc - 1;
        break;
      }
    }
    ssa_range(s, v->a, block, &alo, &ahi, depth + 1); ssa_range(s, v->b, block, &blo, &bhi, depth + 1);
    if (alo >= bhi) { *lo = alo - bhi; *hi = ahi - blo; }
    break;
  case SO_MUL: case SO_MULO:
    /* (x / c) * c <= x for unsigned division by nonzero constant c. */
    if ((v->op == SO_MUL || !v->aux2) && v->a >= 0 && v->b >= 0) {
      uint64_t dc = 0;
      int32_t dx = ssa_match_div_mul(s, id, block, depth + 1, &dc);
      if (dx >= 0) {
        ssa_range(s, dx, block, &alo, &ahi, depth + 1);
        *lo = (alo / dc) * dc;
        *hi = (ahi / dc) * dc;
        break;
      }
    }
    ssa_range(s, v->a, block, &alo, &ahi, depth + 1); ssa_range(s, v->b, block, &blo, &bhi, depth + 1);
    if (!bhi || ahi <= UINT64_MAX / bhi) { *lo = alo * blo; *hi = ahi * bhi; }
    break;
  case SO_SHL:
    if (ssa_is_const(s, v->b, &c) && c < 64) {
      ssa_range(s, v->a, block, &alo, &ahi, depth + 1);
      if (ahi <= UINT64_MAX >> c) { *lo = alo << c; *hi = ahi << c; }
    }
    break;
  case SO_SHR:
    if (ssa_is_const(s, v->b, &c) && c < 64) { ssa_range(s, v->a, block, &alo, &ahi, depth + 1); *lo = alo >> c; *hi = ahi >> c; }
    break;
  case SO_REM:
    if (!v->aux2 && ssa_is_const(s, v->b, &c) && c) *hi = c - 1;
    else if (v->aux2 && ssa_is_const(s, v->b, &c) && (int64_t)c > 0 && ssa_nonnegative(s, v->a, 0)) *hi = c - 1;
    break;
  case SO_DIV:
    if (!v->aux2 && ssa_is_const(s, v->b, &c) && c) { ssa_range(s, v->a, block, &alo, &ahi, depth + 1); *lo = alo / c; *hi = ahi / c; }
    break;
  case SO_PHI: {
    /* The union of the incoming ranges, each on its edge. Around a loop the
       phi's own operand counts as no input, and a cycle through other
       values bottoms out at the depth limit as the full range. So a probe
       index such as (at + 1) & mask stays within mask. */
    bool bounded = depth < 6 && v->count <= 8 && v->block < s->block_count &&
                   s->blocks[v->block].preds.count == v->count;
    uint64_t ulo = UINT64_MAX, uhi = 0;
    for (uint32_t p = 0; p < v->count && bounded; ++p) {
      int32_t op = (int32_t)s->lists[v->list + p];
      if (op == id) continue;
      if (op >= 0) {
        SsaValue *ov = &s->values[op];
        if ((ov->op == SO_DIV && !ov->aux2 && ov->a == id) ||
            (ov->op == SO_SHR && ov->a == id) ||
            (ov->op == SO_AND && (ov->a == id || ov->b == id))) {
          ulo = 0;
          continue;
        }
      }
      ssa_range(s, op, s->blocks[v->block].preds.items[p], &alo, &ahi, depth + 1);
      if (alo < ulo) ulo = alo;
      if (ahi > uhi) uhi = ahi;
    }
    if (bounded && ulo <= uhi) { *lo = ulo; *hi = uhi; }
    if (*hi > UINT64_C(0x7fffffffffffffff) && ssa_nonnegative(s, id, 0)) *hi = UINT64_C(0x7fffffffffffffff);
    break;
  }
  default: break;
  }
  if (*lo > *hi) { *lo = 0; *hi = UINT64_MAX; }
  /* Dominating conditions on this value. */
  bool nonnegative = *hi <= UINT64_C(0x7fffffffffffffff);
  uint32_t facts[64], fact_count = ssa_fact_blocks(s, id, block, facts);
  for (uint32_t f = 0; f < fact_count; ++f) {
    uint32_t at = facts[f];
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *cmp = &s->values[compare];
      Cond cond = holds ? (Cond)cmp->cond : ssa_negate((Cond)cmp->cond);
      int32_t other = -1;
      if (cmp->a == id) other = cmp->b;
      else if (cmp->b == id) { other = cmp->a; cond = ssa_swap(cond); }
      if (other >= 0) {
        bool sign = cond == CC_L || cond == CC_LE || cond == CC_G || cond == CC_GE;
        uint64_t olo, ohi;
        ssa_range(s, other, block, &olo, &ohi, depth + 1);
        /* A signed >= or > against a non-negative value (or > -1) proves id >= 0
           and <= INT64_MAX even before `nonnegative` was known. */
        if (cond == CC_GE && ohi <= UINT64_C(0x7fffffffffffffff)) {
          if (olo > *lo) *lo = olo;
          if (UINT64_C(0x7fffffffffffffff) < *hi) *hi = UINT64_C(0x7fffffffffffffff);
          nonnegative = true;
        } else if (cond == CC_G && ohi < UINT64_C(0x7fffffffffffffff)) {
          if (olo + 1 > *lo) *lo = olo + 1;
          if (UINT64_C(0x7fffffffffffffff) < *hi) *hi = UINT64_C(0x7fffffffffffffff);
          nonnegative = true;
        } else if (cond == CC_G && olo == UINT64_MAX && ohi == UINT64_MAX) {
          if (UINT64_C(0x7fffffffffffffff) < *hi) *hi = UINT64_C(0x7fffffffffffffff);
          nonnegative = true;
        }
        bool usable = !sign || (nonnegative && ohi <= UINT64_C(0x7fffffffffffffff));
        if (usable) {
          if ((cond == CC_B || cond == CC_L) && ohi && ohi - 1 < *hi) *hi = ohi - 1;
          if ((cond == CC_BE || cond == CC_LE) && ohi < *hi) *hi = ohi;
          if ((cond == CC_A || cond == CC_G) && olo < UINT64_MAX && olo + 1 > *lo) *lo = olo + 1;
          if ((cond == CC_AE || cond == CC_GE) && olo > *lo) *lo = olo;
          if (cond == CC_E) { if (olo > *lo) *lo = olo; if (ohi < *hi) *hi = ohi; }
          /* Not equal to a range end trims that end: n != 0 gives n >= 1. */
          if (cond == CC_NE && olo == ohi && olo == *lo && *lo < *hi) ++*lo;
          else if (cond == CC_NE && olo == ohi && olo == *hi && *lo < *hi) --*hi;
        }
      }
    }
  }
  if (*lo > *hi) { *lo = 0; *hi = UINT64_MAX; }
}
/* Intervals cannot express a dynamic relation such as i < length. Reuse
   exactly that relation from a dominating branch, without extrapolating
   through arithmetic, phi inputs or signed comparisons. */
static bool ssa_unsigned_bound_fact(Ssa *s, uint32_t block, int32_t index, int32_t length) {
  uint32_t facts[64], fact_count = ssa_fact_blocks(s, index, block, facts);
  for (uint32_t f = 0; f < fact_count; ++f) {
    uint32_t at = facts[f];
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *cmp = &s->values[compare];
      Cond cond = holds ? (Cond)cmp->cond : ssa_negate((Cond)cmp->cond);
      if (cmp->a == index && cmp->b == length && cond == CC_B) return true;
      if (cmp->b == index && cmp->a == length && cond == CC_A) return true;
    }
  }
  return false;
}
/* Removes checks and overflow tests the ranges prove. */
/* Whether an address is known non-null, and log2 of the alignment it is
   known to have. Globals start 8-byte aligned and frame offsets are relative
   to a 16-byte aligned FP. Constant offsets and scaled indexes keep a valid
   object address valid; they lower only the alignment. */
static unsigned ssa_low_zero_bits(uint64_t x, unsigned cap) {
  unsigned bits = 0;
  while (bits < cap && !(x >> bits & 1)) ++bits;
  return bits;
}
/* Low bits of an integer value known to be zero, up to 6. */
static unsigned ssa_zero_bits(Ssa *s, int32_t id, unsigned depth) {
  if (id < 0 || depth > 8) return 0;
  SsaValue *v = &s->values[id];
  uint64_t x;
  if (ssa_is_const(s, id, &x)) return ssa_low_zero_bits(x, 6);
  switch (v->op) {
  case SO_COPY: return ssa_zero_bits(s, v->a, depth + 1);
  case SO_SHL: {
    if (!ssa_is_const(s, v->b, &x) || x > 6) return 0;
    unsigned bits = ssa_zero_bits(s, v->a, depth + 1) + (unsigned)x;
    return bits > 6 ? 6 : bits;
  }
  case SO_MUL: case SO_AND: {
    unsigned a = ssa_zero_bits(s, v->a, depth + 1), b = ssa_zero_bits(s, v->b, depth + 1);
    unsigned bits = v->op == SO_MUL ? a + b : (a > b ? a : b);
    return bits > 6 ? 6 : bits;
  }
  case SO_ADD: case SO_SUB: {
    unsigned a = ssa_zero_bits(s, v->a, depth + 1), b = ssa_zero_bits(s, v->b, depth + 1);
    return a < b ? a : b;
  }
  default: return 0;
  }
}
/* Only compiler-owned global storage has the backend's minimum alignment.
   Foreign symbols retain their linker-provided address and alignment. */
static bool ssa_defined_global(Ssa *s, const SsaValue *v) {
  if (v->op != SO_SYMBOL || v->aux2 != SYM_GLOBAL || v->aux < 0) return false;
  for (size_t i = 0; i < s->ir->global_count; ++i)
    if ((uint64_t)v->aux == s->ctx->global_symbols[i]) return !s->ir->globals[i].foreign;
  return false;
}
/* guard: for the compiler's own pointer checks before an access. Those
   also trust element addresses, which a checked index keeps valid, through
   phis; a program's own comparisons may see a forged wrapping address. */
static bool ssa_address_facts(Ssa *s, int32_t id, unsigned *align, bool guard, unsigned depth) {
  if (id < 0 || depth > 8) return false;
  SsaValue *v = &s->values[id];
  switch (v->op) {
  case SO_COPY: return ssa_address_facts(s, v->a, align, guard, depth + 1);
  case SO_PHI: {
    /* Every incoming address, ignoring the phi itself around a loop. */
    if (!guard) return false;
    unsigned least = 6;
    bool any = false;
    for (uint32_t p = 0; p < v->count; ++p) {
      int32_t op = (int32_t)s->lists[v->list + p];
      unsigned each;
      if (op == id) continue;
      if (!ssa_address_facts(s, op, &each, guard, depth + 1)) return false;
      if (each < least) least = each;
      any = true;
    }
    *align = least;
    return any;
  }
  case SO_FRAME: *align = ssa_low_zero_bits((uint64_t)v->aux, 4); return true;
  case SO_SYMBOL:
    if (!ssa_defined_global(s, v)) return false;
    *align = ssa_low_zero_bits((uint64_t)v->c, 3);
    return true;
  case SO_LEA: {
    unsigned base;
    if (guard && v->element_address) { *align = v->element_align; return true; }
    if (!ssa_address_facts(s, v->a, &base, guard, depth + 1)) return false;
    unsigned index = v->b >= 0 ? ssa_low_zero_bits(v->scale, 3) + ssa_zero_bits(s, v->b, 0) : 6;
    unsigned offset = ssa_low_zero_bits((uint64_t)v->aux, 6);
    *align = base < index ? base : index;
    if (offset < *align) *align = offset;
    return true;
  }
  default: return false;
  }
}
/* Whether x <u y is known for some y at position `before` of block: from an
   earlier unsigned bound check or a dominating branch. Then x + 1 cannot
   overflow, which covers the index step after a bounds check. */
static bool ssa_checks_below(Ssa *s, uint32_t block, uint32_t before, int32_t x) {
  SsaBlock *b = &s->blocks[block];
  for (uint32_t k = 0; k < before && k < b->values.count; ++k) {
    SsaValue *v = &s->values[b->values.items[k]];
    if (v->op == SO_CHECK && v->a == x && v->cond == CC_B) return true;
  }
  return false;
}
/* Whether x != 0 is already established by an earlier check or dominating
   branch (matching any constant-zero operand by value, not just value ID). */
static bool ssa_established_nonzero(Ssa *s, uint32_t block, uint32_t before, int32_t x) {
  uint32_t at = block, limit = before;
  for (unsigned depth = 0; depth < 32 && at < s->block_count; ++depth) {
    SsaBlock *here = &s->blocks[at];
    for (uint32_t k = 0; k < limit && k < here->values.count; ++k) {
      SsaValue *v = &s->values[here->values.items[k]];
      uint64_t z;
      if (v->op == SO_CHECK && ((v->a == x && (v->cond == CC_NE || v->cond == CC_A) && ssa_is_const(s, v->b, &z) && z == 0) ||
                                (v->b == x && (v->cond == CC_NE || v->cond == CC_B) && ssa_is_const(s, v->a, &z) && z == 0)))
        return true;
    }
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *c = &s->values[compare];
      Cond fact = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      uint64_t z;
      if ((c->a == x && (fact == CC_NE || fact == CC_A) && ssa_is_const(s, c->b, &z) && z == 0) ||
          (c->b == x && (fact == CC_NE || fact == CC_B) && ssa_is_const(s, c->a, &z) && z == 0))
        return true;
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) return false;
    at = next; limit = UINT32_MAX;
  }
  return false;
}
/* Whether x >= 1 holds at position `before` of block: a check or a branch
   fact says x != 0, x >u y or y <u x for some y. */
static bool ssa_established_positive(Ssa *s, uint32_t block, uint32_t before, int32_t x) {
  uint32_t at = block, limit = before;
  for (unsigned depth = 0; depth < 32 && at < s->block_count; ++depth) {
    SsaBlock *here = &s->blocks[at];
    for (uint32_t k = 0; k < limit && k < here->values.count; ++k) {
      SsaValue *v = &s->values[here->values.items[k]];
      uint64_t z;
      if (v->op == SO_CHECK && ((v->a == x && (v->cond == CC_A || (v->cond == CC_NE && ssa_is_const(s, v->b, &z) && !z))) ||
                                (v->b == x && (v->cond == CC_B || (v->cond == CC_NE && ssa_is_const(s, v->a, &z) && !z)))))
        return true;
    }
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *c = &s->values[compare];
      Cond fact = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      uint64_t z;
      if ((c->a == x && (fact == CC_A || (fact == CC_NE && ssa_is_const(s, c->b, &z) && !z))) ||
          (c->b == x && (fact == CC_B || (fact == CC_NE && ssa_is_const(s, c->a, &z) && !z))))
        return true;
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) return false;
    at = next; limit = UINT32_MAX;
  }
  return false;
}
/* Whether a check that passed before position `before` of block, or a
   branch fact on the way there, establishes a <cond> b. */
static bool ssa_established(Ssa *s, uint32_t block, uint32_t before, int32_t a, int32_t b, Cond cond) {
  uint32_t at = block, limit = before;
  for (unsigned depth = 0; depth < 32 && at < s->block_count; ++depth) {
    SsaBlock *here = &s->blocks[at];
    for (uint32_t k = 0; k < limit && k < here->values.count; ++k) {
      SsaValue *v = &s->values[here->values.items[k]];
      if (v->op == SO_CHECK && v->a == a && v->b == b && v->cond == cond) return true;
      /* A dominating unsigned checked subtraction (b - a) guarantees a <=u b. */
      if (cond == CC_BE && v->op == SO_SUBO && !v->aux2 && v->a == b && v->b == a) return true;
      if (cond == CC_AE && v->op == SO_SUBO && !v->aux2 && v->a == a && v->b == b) return true;
    }
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *c = &s->values[compare];
      Cond fact = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      if ((c->a == a && c->b == b && fact == cond) || (c->a == b && c->b == a && fact == ssa_swap(cond))) return true;
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) return false;
    at = next; limit = UINT32_MAX;
  }
  return false;
}
/* 1 or 0 when a dominating branch edge decided a <cond> b, with the
   operands in either order; -1 when none did. Only the branches indexed
   under a are visited (ssa_fact_blocks), so it stays cheap per branch. */
static int ssa_decided(Ssa *s, uint32_t block, int32_t a, int32_t b, Cond cond) {
  if (a < 0 || b < 0) return -1;
  uint32_t facts[64], fact_count = ssa_fact_blocks(s, a, block, facts);
  for (uint32_t f = 0; f < fact_count; ++f) {
    int32_t compare; bool holds; uint32_t next;
    if (!ssa_fact(s, facts[f], &compare, &holds, &next)) continue;
    SsaValue *c = &s->values[compare];
    Cond fact = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
    if (c->a == b && c->b == a) fact = ssa_swap(fact);
    else if (c->a != a || c->b != b) continue;
    if (fact == cond) return 1;
    if (fact == ssa_negate(cond)) return 0;
  }
  return -1;
}
/* Whether a <u b because a is b made smaller: b minus a constant b is at
   least, b shifted right or divided while b is at least 1, or something
   no larger than such a value (a mask of it). A middle index
   (#len(xs) - 1) / 2 under #len(xs) >= 1 is below the length this way. */
static bool ssa_shrinks(Ssa *s, uint32_t block, int32_t a, int32_t b, unsigned depth) {
  if (a < 0 || b < 0 || depth > 4) return false;
  SsaValue *v = &s->values[a];
  uint64_t c, lo, hi;
  if (v->op == SO_SUB && v->a == b && ssa_is_const(s, v->b, &c) && c) {
    ssa_range(s, b, block, &lo, &hi, 0);
    return lo >= c;
  }
  if ((v->op == SO_SHR && ssa_is_const(s, v->b, &c) && c && c < 64) ||
      (v->op == SO_DIV && !v->aux2 && ssa_is_const(s, v->b, &c) && c >= 2)) {
    if (v->a != b) return ssa_shrinks(s, block, v->a, b, depth + 1);
    ssa_range(s, b, block, &lo, &hi, 0);
    return lo >= 1;
  }
  if (v->op == SO_AND) return ssa_shrinks(s, block, v->a, b, depth + 1) || ssa_shrinks(s, block, v->b, b, depth + 1);
  return false;
}
static bool ssa_below_some(Ssa *s, uint32_t block, uint32_t before, int32_t x) {
  if (ssa_checks_below(s, block, before, x)) return true;
  uint32_t at = block;
  for (unsigned depth = 0; depth < 32 && at < s->block_count; ++depth) {
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *c = &s->values[compare];
      Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      if ((c->a == x && cond == CC_B) || (c->b == x && cond == CC_A)) return true;
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) return false;
    if (ssa_checks_below(s, next, s->blocks[next].values.count, x)) return true;
    at = next;
  }
  return false;
}
/* The explicit unsigned overflow check of x + 1, (x + 1) >=u x, when x <u y
   is known for some y. */
static bool ssa_increment_fits(Ssa *s, uint32_t block, uint32_t before, int32_t sum, int32_t x) {
  if (sum < 0 || x < 0) return false;
  SsaValue *r = &s->values[sum];
  uint64_t c;
  if (r->op != SO_ADD) return false;
  bool step = (r->a == x && ssa_is_const(s, r->b, &c) && c == 1) || (r->b == x && ssa_is_const(s, r->a, &c) && c == 1);
  return step && ssa_below_some(s, block, before, x);
}
/* A frame or unoffset defined symbol is nonnull. Derived addresses may wrap,
   so the broader alignment facts alone cannot prove arbitrary E/NE branches. */
static bool ssa_direct_nonnull(Ssa *s, int32_t id, unsigned depth) {
  if (id < 0 || depth > 8) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_COPY) return ssa_direct_nonnull(s, v->a, depth + 1);
  return v->op == SO_FRAME || (ssa_defined_global(s, v) && v->c == 0);
}
/* Cleanup turns pointer checks into branch controls rather than SO_CHECK.
   Prove only the same address facts used below; never rewrite a shared CMP. */
static bool ssa_address_comparison(Ssa *s, const SsaValue *cmp, bool *holds) {
  if (cmp->op != SO_CMP || (cmp->cond != CC_E && cmp->cond != CC_NE)) return false;
  uint64_t zero, mask;
  int32_t address;
  if (ssa_is_const(s, cmp->b, &zero) && zero == 0) address = cmp->a;
  else if (ssa_is_const(s, cmp->a, &zero) && zero == 0) address = cmp->b;
  else return false;
  unsigned align;
  if (ssa_direct_nonnull(s, address, 0)) {
    *holds = cmp->cond == CC_NE;
    return true;
  }
  if (address < 0) return false;
  SsaValue *bits = &s->values[address];
  if (bits->op != SO_AND) return false;
  int32_t base;
  if (ssa_is_const(s, bits->b, &mask)) base = bits->a;
  else if (ssa_is_const(s, bits->a, &mask)) base = bits->b;
  else return false;
  if (!ssa_address_facts(s, base, &align, false, 0) || (mask & ~((UINT64_C(1) << align) - 1))) return false;
  *holds = cmp->cond == CC_E;
  return true;
}
/* Whether an earlier check in `block` established (x + step) <u bound (or <=u
   bound) for some step >= 1 whose addition cannot wrap. Then x <u x + step
   <=u bound, proving x <u bound without a second check. */
static bool ssa_established_step_above(Ssa *s, uint32_t block, uint32_t before, int32_t x, int32_t bound, uint64_t x_hi) {
  SsaBlock *here = &s->blocks[block];
  for (uint32_t k = 0; k < before && k < here->values.count; ++k) {
    SsaValue *c = &s->values[here->values.items[k]];
    if (c->op != SO_CHECK || c->b != bound || (c->cond != CC_B && c->cond != CC_BE) || c->a < 0) continue;
    SsaValue *sum = &s->values[c->a];
    if (sum->op != SO_ADD && !(sum->op == SO_ADDO && !sum->aux2)) continue;
    uint64_t step = 0;
    if (sum->a == x && ssa_is_const(s, sum->b, &step)) {}
    else if (sum->b == x && ssa_is_const(s, sum->a, &step)) {}
    else continue;
    if (!step) continue;
    if (sum->op == SO_ADDO || x_hi <= UINT64_MAX - step ||
        (step == 1 && ssa_below_some(s, block, k, x)) ||
        ssa_established(s, block, k, c->a, x, CC_AE))
      return true;
  }
  return false;
}
/* Proves `val <u bound` at the end of `pred` for an inductive phi check:
   base arms use established checks, bound facts, or disjoint ranges;
   never relies on a SO_CHECK of another phi to avoid circular proofs. */
static bool ssa_phi_arm_below(Ssa *s, uint32_t pred, int32_t val, int32_t bound, int32_t target_phi, uint32_t target_block, unsigned depth) {
  if (val < 0 || bound < 0 || pred >= s->block_count) return false;
  if (val == target_phi) return true;
  SsaValue *v = &s->values[val];
  if (v->op == SO_COPY) return depth < 4 && ssa_phi_arm_below(s, pred, v->a, bound, target_phi, target_block, depth + 1);
  if (v->op == SO_PHI) {
    if (depth >= 6 || v->block == target_block || v->block >= s->block_count) return false;
    if (!s->dom_enter || s->dom_enter[target_block] > s->dom_enter[v->block] ||
        s->dom_leave[v->block] > s->dom_leave[target_block]) return false;
    SsaBlock *vb = &s->blocks[v->block];
    if (v->count != vb->preds.count || !v->count) return false;
    for (uint32_t p = 0; p < v->count; ++p) {
      uint32_t pp = vb->preds.items[p];
      if (pp >= s->block_count) return false;
      /* Reject inner loop phis (predecessors dominated by vb). */
      if (s->dom_enter[v->block] <= s->dom_enter[pp] && s->dom_leave[pp] <= s->dom_leave[v->block]) return false;
    }
    for (uint32_t p = 0; p < v->count; ++p) {
      int32_t arm = (int32_t)s->lists[v->list + p];
      if (!ssa_phi_arm_below(s, vb->preds.items[p], arm, bound, target_phi, target_block, depth + 1)) return false;
    }
    return true;
  }
  if (v->op == SO_SELECT) {
    if (depth >= 2) return false;
    return ssa_phi_arm_below(s, pred, v->b, bound, target_phi, target_block, depth + 1) &&
           ssa_phi_arm_below(s, pred, v->c, bound, target_phi, target_block, depth + 1);
  }
  uint64_t vlo, vhi, blo, bhi;
  ssa_range(s, val, pred, &vlo, &vhi, 0);
  ssa_range(s, bound, pred, &blo, &bhi, 0);
  if (vhi < blo) return true;
  if (ssa_unsigned_bound_fact(s, pred, val, bound)) return true;
  if (ssa_established(s, pred, UINT32_MAX, val, bound, CC_B)) return true;
  return false;
}
/* A counter counting down, `for at > used { at -= 1; line[at] = ... }`:
   a = x - 1 is below bound when x >= 1 holds here and x is a loop phi each
   of whose arms is either at most bound where it enters (a value checked
   against bound before the loop) or a itself on a back edge through this
   block. Every value x takes is then at most bound (a is x - 1 of an x of
   at least 1), so a is below it. bound must come from outside the loop. */
static bool ssa_down_count_below(Ssa *s, uint32_t block, uint32_t before, int32_t a, int32_t bound) {
  if (a < 0 || bound < 0 || !s->dom_enter) return false;
  SsaValue *step = &s->values[a];
  uint64_t one;
  if (step->op != SO_SUB || step->a < 0 || !ssa_is_const(s, step->b, &one) || one != 1) return false;
  int32_t x = step->a;
  SsaValue *phi = &s->values[x];
  if (phi->op != SO_PHI || !phi->count) return false;
  uint32_t h = phi->block, bb = s->values[bound].block;
  if (h >= s->block_count || bb >= s->block_count || bb == h || !ssa_dominates(s, bb, h)) return false;
  SsaBlock *header = &s->blocks[h];
  if (phi->count != header->preds.count || !ssa_established_positive(s, block, before, x)) return false;
  bool base = false;
  for (uint32_t p = 0; p < phi->count; ++p) {
    int32_t arm = ssa_resolve(s, (int32_t)s->lists[phi->list + p]);
    uint32_t pred = header->preds.items[p];
    if (pred >= s->block_count || arm < 0) return false;
    if (arm == a) {
      if (!ssa_dominates(s, block, pred)) return false;
      continue;
    }
    uint64_t lo, hi, blo, bhi;
    ssa_range(s, arm, pred, &lo, &hi, 0);
    ssa_range(s, bound, pred, &blo, &bhi, 0);
    if (hi > blo && !ssa_established(s, pred, UINT32_MAX, arm, bound, CC_B) &&
        !ssa_established(s, pred, UINT32_MAX, arm, bound, CC_BE))
      return false;
    base = true;
  }
  return base;
}
static bool ssa_phi_bounded(Ssa *s, int32_t id, int32_t bound) {
  if (id < 0 || bound < 0 || !s->dom_enter) return false;
  SsaValue *v = &s->values[id];
  if (v->op != SO_PHI || !v->count) return false;
  uint32_t h = v->block, bb = s->values[bound].block;
  if (bb == h || bb >= s->block_count || h >= s->block_count) return false;
  if (s->dom_enter[bb] > s->dom_enter[h] || s->dom_leave[h] > s->dom_leave[bb]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (v->count != hb->preds.count) return false;
  bool any_base = false;
  for (uint32_t p = 0; p < v->count; ++p) {
    int32_t arm = (int32_t)s->lists[v->list + p];
    if (arm != id) any_base = true;
    if (!ssa_phi_arm_below(s, hb->preds.items[p], arm, bound, id, h, 0)) return false;
  }
  return any_base;
}
/* Checks whether a check `y <u bound` holds along `block`'s dominator chain,
   where `y` equals `base + want` (mod 2^64). Since `y <u bound <= UINT64_MAX`,
   `y + 1` cannot wrap and `y + 1 <=u bound` holds unconditionally. */
static bool ssa_established_add_below(Ssa *s, uint32_t block, int32_t base, uint64_t want, int32_t bound) {
  if (!want) return ssa_established(s, block, UINT32_MAX, base, bound, CC_B);
  uint32_t at = block;
  for (unsigned depth = 0; depth < 32 && at < s->block_count; ++depth) {
    SsaBlock *here = &s->blocks[at];
    for (uint32_t k = 0; k < here->values.count; ++k) {
      SsaValue *c = &s->values[here->values.items[k]];
      if (c->op != SO_CHECK || c->b != bound || c->cond != CC_B || c->a < 0) continue;
      SsaValue *y = &s->values[c->a];
      uint64_t yc;
      if (y->op == SO_ADD && y->cls == SC_INT &&
          ((y->a == base && ssa_is_const(s, y->b, &yc) && yc == want) ||
           (y->b == base && ssa_is_const(s, y->a, &yc) && yc == want)))
        return true;
    }
    uint32_t next = here->idom;
    if (next == UINT32_MAX || next == at || next >= s->block_count) return false;
    at = next;
  }
  return false;
}
static bool ssa_is_sub_of(Ssa *s, int32_t id, int32_t bound, int32_t base, unsigned depth) {
  if (id < 0 || depth > 4) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_COPY) return ssa_is_sub_of(s, v->a, bound, base, depth + 1);
  return (v->op == SO_SUB || v->op == SO_SUBO) && v->cls == SC_INT && !v->aux2 && v->a == bound && v->b == base;
}
static bool ssa_select_min_of(Ssa *s, int32_t id, int32_t *out_a, int32_t *out_b) {
  if (id < 0) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_COPY && v->a >= 0) v = &s->values[v->a];
  if (v->op != SO_SELECT || v->a < 0 || v->b < 0 || v->c < 0) return false;
  SsaValue *c = &s->values[v->a];
  if (c->op != SO_CMP || c->a < 0 || c->b < 0) return false;
  if (((c->cond == CC_B || c->cond == CC_BE) && v->b == c->a && v->c == c->b) ||
      ((c->cond == CC_A || c->cond == CC_AE) && v->b == c->b && v->c == c->a)) {
    *out_a = c->a; *out_b = c->b;
    return true;
  }
  return false;
}
/* Whether a dominating fact, min() select, or non-loop phi at `block` proves
   addend <=u (bound - base). Combined with base <=u bound, this proves
   base + addend neither wraps nor exceeds bound. */
static bool ssa_sub_covers_depth(Ssa *s, uint32_t block, int32_t base, int32_t addend, int32_t bound, unsigned depth) {
  if (base < 0 || addend < 0 || bound < 0 || block >= s->block_count || depth > 2) return false;
  if (ssa_is_sub_of(s, addend, bound, base, 0)) return true;
  int32_t ma = -1, mb = -1;
  if (ssa_select_min_of(s, addend, &ma, &mb) &&
      (ssa_is_sub_of(s, ma, bound, base, 0) || ssa_is_sub_of(s, mb, bound, base, 0)))
    return true;
  SsaValue *av = &s->values[addend];
  if (av->op == SO_PHI && av->count == 2 && av->block < s->block_count) {
    SsaBlock *pb = &s->blocks[av->block];
    if (pb->preds.count == 2 && s->blocks[pb->preds.items[0]].order < pb->order &&
        s->blocks[pb->preds.items[1]].order < pb->order &&
        ssa_sub_covers_depth(s, pb->preds.items[0], base, (int32_t)s->lists[av->list], bound, depth + 1) &&
        ssa_sub_covers_depth(s, pb->preds.items[1], base, (int32_t)s->lists[av->list + 1], bound, depth + 1))
      return true;
  }
  uint64_t need = 0;
  bool need_const = ssa_is_const(s, addend, &need);
  uint32_t at = block;
  for (unsigned d = 0; d < 12 && at < s->block_count; ++d) {
    int32_t cmp_id = -1; bool holds = false; uint32_t next = UINT32_MAX;
    if (ssa_fact(s, at, &cmp_id, &holds, &next)) {
      SsaValue *c = &s->values[cmp_id];
      Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      int32_t rhs = -1;
      bool strict = false;
      if (ssa_is_sub_of(s, c->a, bound, base, 0) && (cond == CC_AE || cond == CC_A)) { rhs = c->b; strict = cond == CC_A; }
      else if (ssa_is_sub_of(s, c->b, bound, base, 0) && (cond == CC_BE || cond == CC_B)) { rhs = c->a; strict = cond == CC_B; }
      if (rhs >= 0) {
        if (rhs == addend) return true;
        uint64_t k = 0;
        if (need_const && ssa_is_const(s, rhs, &k)) {
          if (!strict && need <= k) return true;
          if (strict && (need <= k || (k < UINT64_MAX && need <= k + 1))) return true;
        }
      }
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) break;
    at = next;
  }
  return false;
}
static bool ssa_sub_covers(Ssa *s, uint32_t block, int32_t base, int32_t addend, int32_t bound) {
  return ssa_sub_covers_depth(s, block, base, addend, bound, 0);
}
static bool ssa_phi_arm_le(Ssa *s, uint32_t pred, int32_t val, int32_t bound, int32_t target_phi, uint32_t target_block, unsigned depth) {
  if (val < 0 || bound < 0 || pred >= s->block_count) return false;
  if (val == target_phi) return true;
  SsaValue *v = &s->values[val];
  if (v->op == SO_COPY) return depth < 4 && ssa_phi_arm_le(s, pred, v->a, bound, target_phi, target_block, depth + 1);
  if (v->op == SO_PHI) {
    if (depth >= 6 || v->block == target_block || v->block >= s->block_count) return false;
    if (!s->dom_enter || s->dom_enter[target_block] > s->dom_enter[v->block] ||
        s->dom_leave[v->block] > s->dom_leave[target_block]) return false;
    SsaBlock *vb = &s->blocks[v->block];
    if (v->count != vb->preds.count || !v->count) return false;
    for (uint32_t p = 0; p < v->count; ++p) {
      uint32_t pp = vb->preds.items[p];
      if (pp >= s->block_count) return false;
      if (s->dom_enter[v->block] <= s->dom_enter[pp] && s->dom_leave[pp] <= s->dom_leave[v->block]) return false;
    }
    for (uint32_t p = 0; p < v->count; ++p) {
      int32_t arm = (int32_t)s->lists[v->list + p];
      if (!ssa_phi_arm_le(s, vb->preds.items[p], arm, bound, target_phi, target_block, depth + 1)) return false;
    }
    return true;
  }
  if (v->op == SO_SELECT) {
    if (depth >= 2) return false;
    return ssa_phi_arm_le(s, pred, v->b, bound, target_phi, target_block, depth + 1) &&
           ssa_phi_arm_le(s, pred, v->c, bound, target_phi, target_block, depth + 1);
  }
  uint64_t vlo, vhi, blo, bhi;
  ssa_range(s, val, pred, &vlo, &vhi, 0);
  ssa_range(s, bound, pred, &blo, &bhi, 0);
  if (vhi <= blo) return true;
  if (ssa_established(s, pred, UINT32_MAX, val, bound, CC_BE) || ssa_established(s, pred, UINT32_MAX, val, bound, CC_B)) return true;
  if (v->op == SO_ADD && v->cls == SC_INT) {
    uint64_t step = 0;
    int32_t base = -1;
    if (v->a >= 0 && ssa_is_const(s, v->b, &step)) base = v->a;
    else if (v->b >= 0 && ssa_is_const(s, v->a, &step)) base = v->b;
    if (base >= 0 && step >= 1 && ssa_established_add_below(s, pred, base, step - 1, bound)) return true;
    /* Induction step: target_phi <=u bound and c <=u bound - target_phi at pred
       implies target_phi + c neither wraps nor exceeds bound. */
    if (v->a == target_phi && v->b >= 0 && ssa_sub_covers(s, pred, target_phi, v->b, bound)) return true;
    if (v->b == target_phi && v->a >= 0 && ssa_sub_covers(s, pred, target_phi, v->a, bound)) return true;
  }
  return false;
}
static bool ssa_phi_bounded_le(Ssa *s, int32_t id, int32_t bound) {
  if (id < 0 || bound < 0 || !s->dom_enter) return false;
  SsaValue *v = &s->values[id];
  if (v->op != SO_PHI || !v->count) return false;
  uint32_t h = v->block, bb = s->values[bound].block;
  if (bb == h || bb >= s->block_count || h >= s->block_count) return false;
  if (s->dom_enter[bb] > s->dom_enter[h] || s->dom_leave[h] > s->dom_leave[bb]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (v->count != hb->preds.count) return false;
  bool any_base = false;
  for (uint32_t p = 0; p < v->count; ++p) {
    int32_t arm = (int32_t)s->lists[v->list + p];
    if (arm != id) any_base = true;
    if (!ssa_phi_arm_le(s, hb->preds.items[p], arm, bound, id, h, 0)) return false;
  }
  return any_base;
}
static bool ssa_below_via_phi_le(Ssa *s, uint32_t block, int32_t x, int32_t bound) {
  uint32_t fblocks[64];
  uint32_t fc = ssa_fact_blocks(s, x, block, fblocks);
  for (uint32_t i = 0; i < fc; ++i) {
    int32_t cmp_id; bool holds; uint32_t next;
    if (!ssa_fact(s, fblocks[i], &cmp_id, &holds, &next)) continue;
    SsaValue *c = &s->values[cmp_id];
    Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
    int32_t upper = -1;
    if (c->a == x && cond == CC_B) upper = c->b;
    else if (c->b == x && cond == CC_A) upper = c->a;
    if (upper >= 0 && upper != bound && ssa_phi_bounded_le(s, upper, bound)) return true;
  }
  return false;
}
/* Whether `id` is `x & (cap - 1)` (directly, or a phi whose every arm is). */
static bool ssa_masked_by_cap_m1(Ssa *s, int32_t id, int32_t cap, unsigned depth) {
  if (id < 0 || cap < 0 || depth > 2) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_COPY) return ssa_masked_by_cap_m1(s, v->a, cap, depth + 1);
  if (v->op == SO_AND) {
    for (unsigned side = 0; side < 2; ++side) {
      int32_t m = side ? v->b : v->a;
      if (m < 0) continue;
      SsaValue *mv = &s->values[m];
      uint64_t mc;
      if (mv->op == SO_SUB && mv->a == cap && ssa_is_const(s, mv->b, &mc) && mc == 1) return true;
      if (mv->op == SO_ADD && ((mv->a == cap && ssa_is_const(s, mv->b, &mc) && mc == UINT64_MAX) ||
                               (mv->b == cap && ssa_is_const(s, mv->a, &mc) && mc == UINT64_MAX))) return true;
    }
    return false;
  }
  if (v->op == SO_PHI && v->count && depth == 0) {
    for (uint32_t p = 0; p < v->count; ++p) {
      int32_t arm = (int32_t)s->lists[v->list + p];
      if (arm == id) continue;
      if (!ssa_masked_by_cap_m1(s, arm, cap, depth + 1)) return false;
    }
    return true;
  }
  return false;
}
/* Whether id is an unsigned remainder by cap, or a phi of such remainders
   and itself: x % cap <u cap whenever the remainder ran, since it cannot
   run with cap == 0 (its own check or the hardware stops first). So
   `xs[h % xs.len]` and a probe `i = (i + 1) % xs.len` stay in bounds. */
static bool ssa_reduced_by_cap(Ssa *s, int32_t id, int32_t cap, unsigned depth) {
  if (id < 0 || cap < 0 || depth > 2) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_COPY) return ssa_reduced_by_cap(s, v->a, cap, depth + 1);
  if (v->op == SO_REM) return !v->aux2 && v->cls == SC_INT && ssa_resolve(s, v->b) == ssa_resolve(s, cap);
  if (v->op == SO_PHI && v->count && depth == 0) {
    for (uint32_t p = 0; p < v->count; ++p) {
      int32_t arm = (int32_t)s->lists[v->list + p];
      if (arm == id) continue;
      if (!ssa_reduced_by_cap(s, arm, cap, depth + 1)) return false;
    }
    return true;
  }
  return false;
}
static bool ssa_phi_step_le_sibling(Ssa *s, uint32_t block, uint32_t before, int32_t x, int32_t bound) {
  if (x < 0 || bound < 0 || !s->dom_enter) return false;
  int32_t p1 = x;
  uint64_t off = 0;
  SsaValue *xv = &s->values[x];
  if (xv->op == SO_ADD && xv->cls == SC_INT) {
    uint64_t c;
    if (xv->a >= 0 && ssa_is_const(s, xv->b, &c)) { p1 = xv->a; off = c; }
    else if (xv->b >= 0 && ssa_is_const(s, xv->a, &c)) { p1 = xv->b; off = c; }
  }
  SsaValue *v1 = &s->values[p1];
  if (v1->op != SO_PHI || v1->cls != SC_INT || v1->count != 2) return false;
  uint32_t h = v1->block;
  if (h >= s->block_count || s->dom_enter[h] > s->dom_enter[block] || s->dom_leave[block] > s->dom_leave[h]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (hb->preds.count != 2) return false;
  unsigned back = s->blocks[hb->preds.items[0]].order >= hb->order ? 0 : 1;
  uint32_t entry_pred = hb->preds.items[1 - back], back_pred = hb->preds.items[back];
  if (s->blocks[entry_pred].order >= hb->order || s->blocks[back_pred].order < hb->order) return false;
  int32_t init1 = (int32_t)s->lists[v1->list + 1 - back];
  int32_t next1 = (int32_t)s->lists[v1->list + back];
  uint64_t c1;
  if (!ssa_is_const(s, init1, &c1) || next1 < 0) return false;
  /* p1 advances by at most +1 on the backedge (directly, unchanged, or via select). */
  SsaValue *n1 = &s->values[next1];
  bool step1_ok = next1 == p1;
  if (!step1_ok && n1->op == SO_ADD && n1->cls == SC_INT) {
    uint64_t st;
    if ((n1->a == p1 && ssa_is_const(s, n1->b, &st) && st <= 1) ||
        (n1->b == p1 && ssa_is_const(s, n1->a, &st) && st <= 1))
      step1_ok = true;
  } else if (!step1_ok && n1->op == SO_SELECT && n1->b >= 0 && n1->c >= 0) {
    int32_t arms[2] = {n1->b, n1->c};
    step1_ok = true;
    for (unsigned a = 0; a < 2 && step1_ok; ++a) {
      if (arms[a] == p1) continue;
      SsaValue *av = &s->values[arms[a]];
      uint64_t st;
      if (!(av->op == SO_ADD && av->cls == SC_INT &&
            ((av->a == p1 && ssa_is_const(s, av->b, &st) && st <= 1) ||
             (av->b == p1 && ssa_is_const(s, av->a, &st) && st <= 1))))
        step1_ok = false;
    }
  }
  if (!step1_ok) return false;
  /* Find a sibling phi p2 in the same header stepping by +1 with c1 + off <= c2
     and p2 <u bound both at block and at the backedge predecessor (no wrap). */
  for (uint32_t k = 0; k < hb->values.count; ++k) {
    int32_t p2 = (int32_t)hb->values.items[k];
    SsaValue *v2 = &s->values[p2];
    if (v2->op != SO_PHI) break;
    if (p2 == p1 || v2->dead || v2->cls != SC_INT || v2->count != 2) continue;
    int32_t init2 = (int32_t)s->lists[v2->list + 1 - back];
    int32_t next2 = (int32_t)s->lists[v2->list + back];
    uint64_t c2, st2;
    if (!ssa_is_const(s, init2, &c2) || next2 < 0) continue;
    if (c1 > c2 || off > c2 - c1) continue;
    SsaValue *n2 = &s->values[next2];
    if (!(n2->op == SO_ADD && n2->cls == SC_INT &&
          ((n2->a == p2 && ssa_is_const(s, n2->b, &st2) && st2 == 1) ||
           (n2->b == p2 && ssa_is_const(s, n2->a, &st2) && st2 == 1))))
      continue;
    bool p2_at_block = ssa_established(s, block, before, p2, bound, CC_B) ||
                       ssa_unsigned_bound_fact(s, block, p2, bound);
    if (!p2_at_block) continue;
    bool p2_at_back = ssa_established(s, back_pred, UINT32_MAX, p2, bound, CC_B) ||
                      ssa_unsigned_bound_fact(s, back_pred, p2, bound);
    if (p2_at_back) return true;
  }
  return false;
}
static bool ssa_le_bound(Ssa *s, uint32_t block, uint32_t before, int32_t base, int32_t bound) {
  if (base < 0 || bound < 0) return false;
  uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
  ssa_range(s, base, block, &alo, &ahi, 0);
  ssa_range(s, bound, block, &blo, &bhi, 0);
  if (ahi <= blo) return true;
  return ssa_established(s, block, before, base, bound, CC_BE) ||
         ssa_established(s, block, before, base, bound, CC_B) ||
         ssa_phi_bounded_le(s, base, bound);
}
/* Whether some bound B satisfies base <=u B and addend <=u B - base at `block`,
   which proves base + addend cannot wrap unsigned (so base <=u base + addend). */
static bool ssa_sub_proves_nowrap(Ssa *s, uint32_t block, uint32_t before, int32_t base, int32_t addend) {
  if (base < 0 || addend < 0 || block >= s->block_count) return false;
  int32_t cands[2] = {-1, -1};
  int32_t ma = -1, mb = -1;
  if (ssa_select_min_of(s, addend, &ma, &mb)) { cands[0] = ma; cands[1] = mb; }
  else if (s->values[addend].op == SO_PHI && s->values[addend].count == 2) {
    cands[0] = (int32_t)s->lists[s->values[addend].list];
    cands[1] = (int32_t)s->lists[s->values[addend].list + 1];
  } else cands[0] = addend;
  for (unsigned i = 0; i < 2; ++i) {
    if (cands[i] < 0) continue;
    SsaValue *sv = &s->values[cands[i]];
    if (sv->op == SO_COPY && sv->a >= 0) sv = &s->values[sv->a];
    if ((sv->op == SO_SUB || sv->op == SO_SUBO) && sv->cls == SC_INT && !sv->aux2 && sv->a >= 0 && sv->b == base &&
        ssa_le_bound(s, block, before, base, sv->a) && ssa_sub_covers(s, block, base, addend, sv->a))
      return true;
  }
  uint64_t need = 0;
  bool need_const = ssa_is_const(s, addend, &need);
  uint32_t at = block;
  for (unsigned depth = 0; depth < 12 && at < s->block_count; ++depth) {
    int32_t cmp_id = -1; bool holds = false; uint32_t next = UINT32_MAX;
    if (ssa_fact(s, at, &cmp_id, &holds, &next)) {
      SsaValue *c = &s->values[cmp_id];
      Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      int32_t lhs = -1, rhs = -1;
      bool strict = false;
      if (cond == CC_AE || cond == CC_A) { lhs = c->a; rhs = c->b; strict = cond == CC_A; }
      else if (cond == CC_BE || cond == CC_B) { lhs = c->b; rhs = c->a; strict = cond == CC_B; }
      if (lhs >= 0 && rhs >= 0) {
        SsaValue *sv = &s->values[lhs];
        if (sv->op == SO_COPY && sv->a >= 0) sv = &s->values[sv->a];
        if ((sv->op == SO_SUB || sv->op == SO_SUBO) && sv->cls == SC_INT && !sv->aux2 && sv->a >= 0 && sv->b == base) {
          bool ok = rhs == addend;
          uint64_t k = 0;
          if (!ok && need_const && ssa_is_const(s, rhs, &k))
            ok = !strict ? need <= k : (need <= k || (k < UINT64_MAX && need <= k + 1));
          if (ok && ssa_le_bound(s, block, before, base, sv->a)) return true;
        }
      }
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) break;
    at = next;
  }
  return false;
}
/* Whether a dominating branch at `block` establishes (phi + K) <u bound for some
   constant K >= min_k (and returns K in *out_k when non-NULL). */
static bool ssa_fact_add_below(Ssa *s, uint32_t block, int32_t phi, uint64_t min_k, int32_t bound, uint64_t *out_k) {
  if (phi < 0 || bound < 0 || block >= s->block_count) return false;
  uint32_t at = block;
  for (unsigned depth = 0; depth < 12 && at < s->block_count; ++depth) {
    int32_t cmp_id = -1; bool holds = false; uint32_t next = UINT32_MAX;
    if (ssa_fact(s, at, &cmp_id, &holds, &next)) {
      SsaValue *c = &s->values[cmp_id];
      Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      int32_t sum_id = -1;
      if (c->b == bound && cond == CC_B) sum_id = c->a;
      else if (c->a == bound && cond == CC_A) sum_id = c->b;
      if (sum_id >= 0) {
        SsaValue *av = &s->values[sum_id];
        if (av->op == SO_COPY && av->a >= 0) av = &s->values[av->a];
        uint64_t k = 0;
        if (av->op == SO_ADD && av->cls == SC_INT &&
            ((av->a == phi && ssa_is_const(s, av->b, &k)) || (av->b == phi && ssa_is_const(s, av->a, &k))) &&
            k >= min_k && k >= 1) {
          if (out_k) *out_k = k;
          return true;
        }
      }
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) break;
    at = next;
  }
  return false;
}
/* For a monotonic loop phi starting at constant c0 <= UINT64_MAX - K and
   stepping by at most +1 while guarded by (phi + K) <u bound on the backedge,
   phi + K never wraps, so (phi + off) <u bound holds for every 0 <= off <= K. */
static bool ssa_phi_offset_below(Ssa *s, uint32_t block, int32_t x, int32_t bound) {
  if (x < 0 || bound < 0 || !s->dom_enter) return false;
  int32_t phi = x;
  uint64_t off = 0;
  SsaValue *xv = &s->values[x];
  if (xv->op == SO_ADD && xv->cls == SC_INT) {
    uint64_t c = 0;
    if (xv->a >= 0 && ssa_is_const(s, xv->b, &c)) { phi = xv->a; off = c; }
    else if (xv->b >= 0 && ssa_is_const(s, xv->a, &c)) { phi = xv->b; off = c; }
  }
  SsaValue *pv = &s->values[phi];
  if (pv->op != SO_PHI || pv->cls != SC_INT || pv->count != 2) return false;
  uint32_t h = pv->block;
  if (h >= s->block_count || s->dom_enter[h] > s->dom_enter[block] || s->dom_leave[block] > s->dom_leave[h]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (hb->preds.count != 2) return false;
  unsigned back = s->blocks[hb->preds.items[0]].order >= hb->order ? 0 : 1;
  uint32_t entry_pred = hb->preds.items[1 - back], back_pred = hb->preds.items[back];
  if (s->blocks[entry_pred].order >= hb->order || s->blocks[back_pred].order < hb->order) return false;
  int32_t init = (int32_t)s->lists[pv->list + 1 - back];
  int32_t next = (int32_t)s->lists[pv->list + back];
  uint64_t c0 = 0;
  if (!ssa_is_const(s, init, &c0) || next < 0) return false;
  SsaValue *nv = &s->values[next];
  bool step_ok = next == phi;
  if (!step_ok && nv->op == SO_ADD && nv->cls == SC_INT) {
    uint64_t st = 0;
    if ((nv->a == phi && ssa_is_const(s, nv->b, &st) && st <= 1) ||
        (nv->b == phi && ssa_is_const(s, nv->a, &st) && st <= 1))
      step_ok = true;
  }
  if (!step_ok) return false;
  uint64_t k = 0;
  if (!ssa_fact_add_below(s, block, phi, off, bound, &k)) return false;
  if (c0 > UINT64_MAX - k) return false;
  return ssa_fact_add_below(s, back_pred, phi, k, bound, NULL);
}
/* Whether x <=u y is statically guaranteed at `block` (before position `before`):
   bitwise AND / unsigned right shift / unsigned division never increase an
   unsigned value, and established <=/< facts or bounded phis carry through. */
static bool ssa_unsigned_le_value(Ssa *s, uint32_t block, uint32_t before, int32_t x, int32_t y, unsigned depth) {
  if (x < 0 || y < 0 || depth > 4) return false;
  x = ssa_resolve(s, x);
  y = ssa_resolve(s, y);
  if (x == y) return true;
  if (ssa_established(s, block, before, x, y, CC_BE) || ssa_established(s, block, before, x, y, CC_B) ||
      ssa_phi_bounded_le(s, x, y))
    return true;
  SsaValue *v = &s->values[x];
  uint64_t c = 0;
  if (v->op == SO_AND)
    return ssa_unsigned_le_value(s, block, before, v->a, y, depth + 1) ||
           ssa_unsigned_le_value(s, block, before, v->b, y, depth + 1);
  if (v->op == SO_SHR)
    return ssa_unsigned_le_value(s, block, before, v->a, y, depth + 1);
  if (v->op == SO_DIV && !v->aux2 && ssa_is_const(s, v->b, &c) && c >= 1)
    return ssa_unsigned_le_value(s, block, before, v->a, y, depth + 1);
  return false;
}
/* Whether a dominating branch establishes x <u upper with upper <=u bound
   (e.g. j < (n & ~3) where row.len == n). */
static bool ssa_below_via_le_value(Ssa *s, uint32_t block, uint32_t before, int32_t x, int32_t bound) {
  if (x < 0 || bound < 0 || !s->dom_enter) return false;
  uint32_t fblocks[64];
  uint32_t fc = ssa_fact_blocks(s, x, block, fblocks);
  for (uint32_t i = 0; i < fc; ++i) {
    int32_t cmp_id; bool holds; uint32_t next;
    if (!ssa_fact(s, fblocks[i], &cmp_id, &holds, &next)) continue;
    SsaValue *c = &s->values[cmp_id];
    Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
    int32_t upper = -1;
    if (c->a == x && cond == CC_B) upper = c->b;
    else if (c->b == x && cond == CC_A) upper = c->a;
    if (upper >= 0 && upper != bound && ssa_unsigned_le_value(s, block, before, upper, bound, 0))
      return true;
  }
  return false;
}
/* For a loop phi starting at a multiple of step = 2^k (1 <= k <= 6) and
   stepping by +step while guarded by phi <u limit where limit is also a
   multiple of step: phi stays a multiple of step, phi + step never wraps,
   and phi + off <u limit holds for every 0 <= off < step. If bound >= 0,
   also requires limit <=u bound; if bound < 0, merely proves phi + off
   cannot wrap unsigned. */
static bool ssa_aligned_stride_below(Ssa *s, uint32_t block, uint32_t before, int32_t x, uint64_t extra_off, int32_t bound) {
  if (x < 0 || !s->dom_enter) return false;
  uint64_t off = extra_off;
  int32_t phi = x;
  SsaValue *xv = &s->values[x];
  if (xv->op == SO_COPY && xv->a >= 0) { phi = xv->a; xv = &s->values[phi]; }
  if ((xv->op == SO_ADD || (xv->op == SO_ADDO && !xv->aux2)) && xv->cls == SC_INT) {
    uint64_t c = 0;
    if (xv->a >= 0 && ssa_is_const(s, xv->b, &c) && c <= UINT64_MAX - off) { phi = xv->a; off += c; }
    else if (xv->b >= 0 && ssa_is_const(s, xv->a, &c) && c <= UINT64_MAX - off) { phi = xv->b; off += c; }
  }
  SsaValue *pv = &s->values[phi];
  if (pv->op != SO_PHI || pv->cls != SC_INT || pv->count != 2) return false;
  uint32_t h = pv->block;
  if (h >= s->block_count || s->dom_enter[h] > s->dom_enter[block] || s->dom_leave[block] > s->dom_leave[h]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (hb->preds.count != 2) return false;
  unsigned back = s->blocks[hb->preds.items[0]].order >= hb->order ? 0 : 1;
  uint32_t entry_pred = hb->preds.items[1 - back], back_pred = hb->preds.items[back];
  if (s->blocks[entry_pred].order >= hb->order || s->blocks[back_pred].order < hb->order) return false;
  int32_t init = (int32_t)s->lists[pv->list + 1 - back];
  int32_t next = (int32_t)s->lists[pv->list + back];
  uint64_t c0 = 0, step = 0;
  if (!ssa_is_const(s, init, &c0) || next < 0) return false;
  SsaValue *nv = &s->values[next];
  if (nv->op != SO_ADD && !(nv->op == SO_ADDO && !nv->aux2)) return false;
  if (nv->cls != SC_INT) return false;
  if (nv->a == phi && ssa_is_const(s, nv->b, &step)) {}
  else if (nv->b == phi && ssa_is_const(s, nv->a, &step)) {}
  else return false;
  if (step < 2 || step > 64 || (step & (step - 1)) != 0) return false;
  if ((c0 & (step - 1)) != 0 || off >= step) return false;
  unsigned k = ssa_low_zero_bits(step, 6);
  uint32_t fblocks[64];
  uint32_t fc = ssa_fact_blocks(s, phi, block, fblocks);
  for (uint32_t i = 0; i < fc; ++i) {
    int32_t cmp_id; bool holds; uint32_t next_b;
    if (!ssa_fact(s, fblocks[i], &cmp_id, &holds, &next_b)) continue;
    SsaValue *c = &s->values[cmp_id];
    Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
    int32_t limit = -1;
    if (c->a == phi && cond == CC_B) limit = c->b;
    else if (c->b == phi && cond == CC_A) limit = c->a;
    if (limit < 0 || ssa_zero_bits(s, limit, 0) < k) continue;
    if (!ssa_unsigned_bound_fact(s, back_pred, phi, limit)) continue;
    if (bound < 0 || ssa_unsigned_le_value(s, block, before, limit, bound, 0))
      return true;
  }
  return false;
}
/* Whether an unsigned loop accumulator `acc` (a phi at a counted loop header H
   starting at 0, incremented by at most `k` per iteration) is bounded by the
   header's index phi `idx` (starting at c0 >= 0, stepping by `k`, and known
   idx <u bound at block b), proving acc + step <= idx + step <= bound. */
static bool ssa_acc_step_matches(Ssa *s, int32_t val, int32_t acc, uint64_t max_step) {
  if (val == acc) return true;
  if (val < 0) return false;
  SsaValue *v = &s->values[val];
  uint64_t d = 0;
  if ((v->op == SO_ADD || (v->op == SO_ADDO && !v->aux2)) && v->cls == SC_INT) {
    if (v->a == acc && ssa_is_const(s, v->b, &d) && d <= max_step) return true;
    if (v->b == acc && ssa_is_const(s, v->a, &d) && d <= max_step) return true;
  }
  return false;
}
static bool ssa_acc_bounded_by_index(Ssa *s, uint32_t b, uint32_t kept, int32_t acc, uint64_t step) {
  if (acc < 0 || step == 0 || !s->dom_enter) return false;
  SsaValue *ap = &s->values[acc];
  if (ap->op != SO_PHI || ap->count != 2) return false;
  uint32_t h = ap->block;
  if (h >= s->block_count || s->dom_enter[h] > s->dom_enter[b] || s->dom_leave[b] > s->dom_leave[h]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (hb->kind != SB_IF || hb->control < 0 || hb->preds.count != 2) return false;
  uint64_t c0 = 0;
  int entry_slot = -1;
  for (int p = 0; p < 2; ++p) {
    int32_t inc = (int32_t)s->lists[ap->list + (uint32_t)p];
    if (ssa_is_const(s, inc, &c0) && c0 == 0) { entry_slot = p; break; }
  }
  if (entry_slot < 0) return false;
  int latch_slot = 1 - entry_slot;
  SsaValue *cmp = &s->values[hb->control];
  if (cmp->op != SO_CMP) return false;
  int32_t idx = -1, bound = -1;
  if (cmp->cond == CC_B) { idx = cmp->a; bound = cmp->b; }
  else if (cmp->cond == CC_A) { idx = cmp->b; bound = cmp->a; }
  else if (cmp->cond == CC_AE) { idx = cmp->a; bound = cmp->b; }
  else if (cmp->cond == CC_BE) { idx = cmp->b; bound = cmp->a; }
  else return false;
  if (idx < 0 || bound < 0 || idx == acc) return false;
  SsaValue *ip = &s->values[idx];
  if (ip->op != SO_PHI || ip->block != h || ip->count != 2) return false;
  uint64_t idx0 = 0, k = 0;
  if (!ssa_is_const(s, (int32_t)s->lists[ip->list + (uint32_t)entry_slot], &idx0)) return false;
  int32_t idx_next = (int32_t)s->lists[ip->list + (uint32_t)latch_slot];
  if (idx_next < 0) return false;
  SsaValue *in = &s->values[idx_next];
  if (!((in->op == SO_ADD || (in->op == SO_ADDO && !in->aux2)) && in->cls == SC_INT)) return false;
  if (!((in->a == idx && ssa_is_const(s, in->b, &k)) || (in->b == idx && ssa_is_const(s, in->a, &k)))) return false;
  if (k < step || step != 1) return false;
  /* Check idx <u bound is established at b. */
  if (!ssa_established(s, b, kept, idx, bound, CC_B)) return false;
  /* Every path into the latch updates acc by at most k. */
  int32_t acc_next = (int32_t)s->lists[ap->list + (uint32_t)latch_slot];
  if (ssa_acc_step_matches(s, acc_next, acc, k)) return true;
  if (acc_next >= 0 && s->values[acc_next].op == SO_PHI && s->values[acc_next].count <= 8) {
    SsaValue *np = &s->values[acc_next];
    for (uint32_t j = 0; j < np->count; ++j)
      if (!ssa_acc_step_matches(s, (int32_t)s->lists[np->list + j], acc, k)) return false;
    return true;
  }
  return false;
}
static bool ssa_prove(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  /* Proving replaces branch controls with constants but never adds a
     comparison, so this index stays a superset of what ssa_fact returns. */
  ssa_fact_index(s, order, n);
  /* Each prove starts a new stamp, and so does rewriting an overflow test or
     a branch control, which changes ranges. Stamp 0 marks unused slots. */
  /* Without a pool, or if the memo cannot be made, ranges are computed
     directly; the memo returns exactly what the computation would. */
  SsaPool *pool = s->pool;
  if (pool && !pool->range_memo) pool->range_memo = calloc(SSA_RANGE_MEMO, sizeof(SsaRangeMemo));
  s->range_memo = pool ? pool->range_memo : NULL;
  s->range_stamp = pool ? ++pool->range_stamp : 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    uint32_t kept = 0;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      uint64_t alo, ahi, blo, bhi;
      if (v->op == SO_CHECK) {
        ssa_range(s, v->a, b, &alo, &ahi, 0);
        ssa_range(s, v->b, b, &blo, &bhi, 0);
        bool proven = false;
        switch (v->cond) {
        case CC_B:
          proven = ahi < blo || ssa_unsigned_bound_fact(s, b, v->a, v->b) ||
                   ssa_established(s, b, kept, v->a, v->b, CC_B) || ssa_shrinks(s, b, v->a, v->b, 0) ||
                   ssa_established_step_above(s, b, kept, v->a, v->b, ahi) ||
                   ssa_phi_bounded(s, v->a, v->b) ||
                   ssa_down_count_below(s, b, kept, v->a, v->b) ||
                   ssa_below_via_phi_le(s, b, v->a, v->b) ||
                   ssa_phi_step_le_sibling(s, b, kept, v->a, v->b) ||
                   ssa_phi_offset_below(s, b, v->a, v->b) ||
                   ssa_below_via_le_value(s, b, kept, v->a, v->b) ||
                   ssa_aligned_stride_below(s, b, kept, v->a, 0, v->b) ||
                   ssa_reduced_by_cap(s, v->a, v->b, 0);
          /* Exact equivalence for all uint64 x, cap: (x & (cap - 1)) <u cap
             iff cap != 0. Rewriting makes the check loop-invariant so CSE and
             guarded hoisting collapse every probe/ring-buffer check into one. */
          if (!proven && v->a >= 0 && v->b >= 0 && ssa_masked_by_cap_m1(s, v->a, v->b, 0)) {
            int32_t cap = v->b;
            if (ssa_established_nonzero(s, b, kept, cap)) { proven = true; }
            else {
              int32_t zero = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, 0, 0);
              if (!s->failed) {
                v = &s->values[id];
                v->a = cap; v->b = zero; v->cond = CC_NE;
                ssa_push(s, &block->values, 0);
                if (!s->failed) {
                  memmove(block->values.items + kept + 1, block->values.items + kept,
                          (block->values.count - kept - 1) * sizeof(uint32_t));
                  block->values.items[kept++] = (uint32_t)zero;
                  ++k;
                }
                changed = true;
              }
            }
          }
          break;
        case CC_BE: {
          /* x < n, already checked, gives x <= n and x + 1 <= n: the bounds
             of xs[..j + 1] and xs[j + 1..] after xs[j] was read. */
          SsaValue *x = &s->values[v->a];
          int32_t step = x->op == SO_ADD && ssa_is_const(s, x->b, &blo) && blo == 1 ? x->a
                       : x->op == SO_ADD && ssa_is_const(s, x->a, &blo) && blo == 1 ? x->b : -1;
          ssa_range(s, v->b, b, &blo, &bhi, 0);
          proven = ahi <= blo || ssa_established(s, b, kept, v->a, v->b, CC_BE) ||
                   ssa_established(s, b, kept, v->a, v->b, CC_B) || ssa_shrinks(s, b, v->a, v->b, 0) ||
                   (step >= 0 && ssa_established(s, b, kept, step, v->b, CC_B));
          if (!proven && x->op == SO_ADD && x->cls == SC_INT && x->a >= 0 && x->b >= 0) {
            if ((s->values[x->a].op != SO_CONST && ssa_sub_covers(s, b, x->a, x->b, v->b) && ssa_le_bound(s, b, kept, x->a, v->b)) ||
                (s->values[x->b].op != SO_CONST && ssa_sub_covers(s, b, x->b, x->a, v->b) && ssa_le_bound(s, b, kept, x->b, v->b)))
              proven = true;
          }
          if (!proven && v->b >= 0) {
            SsaValue *y = &s->values[v->b];
            if ((y->op == SO_ADD || (y->op == SO_ADDO && !y->aux2)) && y->cls == SC_INT && y->a >= 0 && y->b >= 0) {
              bool y_nowrap = y->op == SO_ADDO;
              if ((y->a == v->a && (y_nowrap || ssa_sub_proves_nowrap(s, b, kept, v->a, y->b))) ||
                  (y->b == v->a && (y_nowrap || ssa_sub_proves_nowrap(s, b, kept, v->a, y->a))))
                proven = true;
              /* (base + c1) <=u (base + c2) whenever c1 <= c2 and base + c2 did not wrap. */
              if (!proven && (x->op == SO_ADD || (x->op == SO_ADDO && !x->aux2)) && x->cls == SC_INT) {
                uint64_t c1 = 0, c2 = 0;
                int32_t b1 = ssa_is_const(s, x->b, &c1) ? x->a : ssa_is_const(s, x->a, &c1) ? x->b : -1;
                int32_t b2 = ssa_is_const(s, y->b, &c2) ? y->a : ssa_is_const(s, y->a, &c2) ? y->b : -1;
                int32_t c2_id = ssa_is_const(s, y->b, &c2) ? y->b : y->a;
                if (b1 >= 0 && b1 == b2 && c1 <= c2 && (y_nowrap || ssa_sub_proves_nowrap(s, b, kept, b2, c2_id)))
                  proven = true;
              }
            }
          }
          break;
        }
        case CC_AE:
          proven = alo >= bhi || ssa_increment_fits(s, b, kept, v->a, v->b) ||
                   ssa_established(s, b, kept, v->a, v->b, CC_AE) ||
                   ssa_established(s, b, kept, v->b, v->a, CC_BE) ||
                   ssa_established(s, b, kept, v->a, v->b, CC_A) ||
                   ssa_established(s, b, kept, v->b, v->a, CC_B);
          break;
        case CC_NE: proven = (blo == 0 && bhi == 0 && alo > 0) || (alo == 0 && ahi == 0 && blo > 0) || ahi < blo || bhi < alo ||
                             ssa_established(s, b, kept, v->a, v->b, CC_NE) ||
                             (blo == 0 && bhi == 0 && ssa_established_nonzero(s, b, kept, v->a)) ||
                             (alo == 0 && ahi == 0 && ssa_established_nonzero(s, b, kept, v->b));
          break;
        case CC_E: {
          /* Narrowing checks: EXT(t) == t holds when t fits the width. */
          SsaValue *x = &s->values[v->a];
          if (x->op == SO_EXT && x->a == v->b && x->aux < 64) {
            uint64_t limit = x->aux2 ? (UINT64_C(1) << (x->aux - 1)) - 1 : (UINT64_C(1) << x->aux) - 1;
            proven = blo <= limit && bhi <= limit;
          } else proven = alo == ahi && blo == bhi && alo == blo;
          break;
        }
        default: break;
        }
        unsigned align;
        if (v->aux == GUARD_NONNULL && ssa_address_facts(s, v->a, &align, true, 0)) proven = true;
        if (v->aux == GUARD_ALIGNED && s->values[v->a].op == SO_AND && ssa_is_const(s, s->values[v->a].b, &blo) &&
            ssa_address_facts(s, s->values[v->a].a, &align, true, 0) && !(blo & ~((UINT64_C(1) << align) - 1))) proven = true;
        if (proven) { changed = true; continue; }
      } else if (v->op == SO_ITOF && v->aux) {
        ssa_range(s, v->a, b, &alo, &ahi, 0);
        if (ahi <= UINT64_C(0x7fffffffffffffff)) { v->aux = 0; changed = true; }
      } else if (v->op == SO_ADDO || v->op == SO_MULO || v->op == SO_SUBO) {
        ssa_range(s, v->a, b, &alo, &ahi, 0);
        ssa_range(s, v->b, b, &blo, &bhi, 0);
        uint64_t limit = v->aux2 ? UINT64_C(0x7fffffffffffffff) : UINT64_MAX;
        bool fits = false;
        if (v->op == SO_ADDO) fits = (ahi <= limit && bhi <= limit - ahi) ||
            (!v->aux2 && ((blo == 1 && bhi == 1 && (ssa_below_some(s, b, kept, v->a) || ssa_acc_bounded_by_index(s, b, kept, v->a, 1))) ||
                          (alo == 1 && ahi == 1 && (ssa_below_some(s, b, kept, v->b) || ssa_acc_bounded_by_index(s, b, kept, v->b, 1))) ||
                          ssa_sub_proves_nowrap(s, b, kept, v->a, v->b) ||
                          ssa_sub_proves_nowrap(s, b, kept, v->b, v->a)));
        else if (v->op == SO_MULO) fits = ahi <= limit && bhi <= limit && (!bhi || ahi <= limit / bhi);
        else {
          fits = !v->aux2 ? (alo >= bhi || ssa_le_bound(s, b, kept, v->b, v->a)) : (ahi <= limit && bhi <= limit);
          /* Unsigned x - (x / c) * c never underflows. */
          if (!fits && !v->aux2 && v->a >= 0 && v->b >= 0) {
            uint64_t dc = 0;
            int32_t dx = ssa_match_div_mul(s, v->b, b, 0, &dc);
            if (dx >= 0 && ssa_same_uval(s, dx, v->a, b, 0)) fits = true;
          }
        }
        if (fits) {
          v->op = v->op == SO_ADDO ? SO_ADD : v->op == SO_MULO ? SO_MUL : SO_SUB;
          v->effect = false; v->aux2 = 0;
          ++s->range_stamp;
          changed = true;
        }
      }
      block->values.items[kept++] = id;
    }
    block->values.count = kept;
    /* A check with pending cleanup is an ordinary conditional branch,
       rather than SO_CHECK. Prove its exact unsigned relation too. Replace
       only this use: CSE may share its comparison with an earlier branch. */
    if (block->kind == SB_IF && block->control >= 0) {
      SsaValue *cmp = &s->values[block->control];
      bool address_holds;
      /* A comparison a dominating branch or an earlier check already
         decided, as the inlined `if text.len > room { ... }` of a writer's
         put followed by the copy's own `destination.len < source.len`
         test of the same values. */
      int known = cmp->op == SO_CMP ? ssa_decided(s, b, cmp->a, cmp->b, (Cond)cmp->cond) : -1;
      if (known >= 0) {
        int32_t constant = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, known, 0);
        if (!s->failed) {
          ssa_push(s, &block->values, (uint32_t)constant);
          block->control = constant;
          changed = true;
        }
      } else if (ssa_address_comparison(s, cmp, &address_holds)) {
        int32_t constant = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, address_holds, 0);
        if (!s->failed) {
          ssa_push(s, &block->values, (uint32_t)constant);
          block->control = constant;
          changed = true;
        }
      } else if (cmp->op == SO_CMP &&
          (cmp->cond == CC_B || cmp->cond == CC_AE || cmp->cond == CC_A || cmp->cond == CC_BE)) {
        bool reversed = cmp->cond == CC_A || cmp->cond == CC_BE;
        if (cmp->cond == CC_AE && ssa_increment_fits(s, b, block->values.count, cmp->a, cmp->b)) {
          int32_t constant = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, 1, 0);
          if (!s->failed) ssa_push(s, &block->values, (uint32_t)constant);
          block->control = constant;
          changed = true;
        } else if (ssa_unsigned_bound_fact(s, b, reversed ? cmp->b : cmp->a, reversed ? cmp->a : cmp->b)) {
          bool holds = cmp->cond == CC_B || cmp->cond == CC_A;
          int32_t constant = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, holds, 0);
          if (!s->failed) ssa_push(s, &block->values, (uint32_t)constant);
          block->control = constant;
          changed = true; /* The next folding round repairs the CFG. */
        }
      }
    }
    if (changed) ++s->range_stamp;
  }
  if (pool) pool->range_stamp = s->range_stamp;
  s->range_memo = NULL;
  s->fact_start = s->fact_blocks = s->dom_enter = s->dom_leave = NULL; s->fact_value_count = 0;
  return changed;
}
/* (high:0) / d for d > high, by shift and subtract; *remainder gets the rest. */
static uint64_t ssa_divide_wide(uint64_t high, uint64_t d, uint64_t *remainder) {
  uint64_t quotient = 0, r = high;
  for (int bit = 63; bit >= 0; --bit) {
    bool carry = r >> 63;
    r <<= 1;
    quotient <<= 1;
    if (carry || r >= d) { r -= d; quotient |= 1; }
  }
  *remainder = r;
  return quotient;
}
static int32_t ssa_insert(Ssa *s, uint32_t b, uint32_t *k, SsaOp op, int32_t a, int32_t c, int64_t aux, int64_t aux2) {
  int32_t v = ssa_value(s, b, op, SC_INT, a, c, -1, aux, aux2);
  if (s->failed) return 0;
  SsaList *list = &s->blocks[b].values;
  ssa_push(s, list, 0);
  if (s->failed) return 0;
  memmove(list->items + *k + 1, list->items + *k, (list->count - *k - 1) * sizeof(uint32_t));
  list->items[(*k)++] = (uint32_t)v;
  return v;
}
static int32_t ssa_index_root_offset(Ssa *s, int32_t id, uint64_t *offset) {
  *offset = 0;
  for (unsigned depth = 0; id >= 0 && depth < 8; ++depth) {
    SsaValue *v = &s->values[id];
    uint64_t c;
    if (v->op == SO_COPY && v->a >= 0) id = v->a;
    else if ((v->op == SO_ADD || (v->op == SO_ADDO && !v->aux2)) && v->a >= 0 && ssa_is_const(s, v->b, &c) && c <= UINT64_MAX - *offset) {
      *offset += c; id = v->a;
    } else if ((v->op == SO_ADD || (v->op == SO_ADDO && !v->aux2)) && v->b >= 0 && ssa_is_const(s, v->a, &c) && c <= UINT64_MAX - *offset) {
      *offset += c; id = v->b;
    } else break;
  }
  return id;
}
/* Coalesce consecutive pure-read index checks on the same (root, len, origin)
   in one basic block: e.g. v[i+1], v[i+2], v[i+3] after v[i] becomes one
   overflow-free check `max_off <u (len - root)` once `root <= len` is known. */
static bool ssa_coalesce_checks(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->debug_mode || !ssa_pass_on("coalesce_checks")) return false;
  ssa_fact_index(s, order, n);
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    if (block->values.count < 2) continue;
    for (uint32_t k = 0; k < block->values.count && !s->failed; ++k) {
      uint32_t first_id = block->values.items[k];
      SsaValue *first = &s->values[first_id];
      if (first->dead || first->op != SO_CHECK || first->cond != CC_B || first->aux != GUARD_INDEX) continue;
      if (first->a < 0 || first->b < 0) continue;
      uint64_t off0 = 0;
      int32_t root = ssa_index_root_offset(s, first->a, &off0);
      int32_t len = first->b;
      uint32_t origin = first->check_origin;
      if (root < 0) continue;
      uint64_t const_root = 0;
      bool root_const = ssa_is_const(s, root, &const_root);
      if (root_const && const_root > UINT64_MAX - off0) continue;
      uint64_t max_off = off0;
      uint32_t run_end = k;
      uint32_t matched = 1;
      for (uint32_t q = k + 1; q < block->values.count; ++q) {
        SsaValue *u = &s->values[block->values.items[q]];
        if (u->dead) continue;
        if (u->op == SO_STORE || u->op == SO_CALL || u->op == SO_PANIC || u->op == SO_TRAP || u->op == SO_VLOOP ||
            u->op == SO_VLOAD || u->op == SO_VSTORE ||
            (u->op == SO_ASM && s->asm_blocks[u->aux].memory)) break;
        if (u->op == SO_CHECK) {
          if (u->cond != CC_B || u->aux != GUARD_INDEX || u->b != len || u->check_origin != origin || u->a < 0) break;
          uint64_t offq = 0;
          int32_t rq = ssa_index_root_offset(s, u->a, &offq);
          if (rq != root) break;
          if (root_const && const_root > UINT64_MAX - offq) break;
          if (offq > max_off) max_off = offq;
          run_end = q;
          ++matched;
        }
      }
      if (matched < 2) continue;
      if (root_const) {
        uint64_t total = const_root + max_off;
        int32_t k_val = ssa_insert(s, b, &k, SO_CONST, -1, -1, (int64_t)total, 0);
        if (s->failed) break;
        ++run_end;
        first = &s->values[first_id];
        first->a = k_val;
      } else {
        /* Need root <= len proven before `first` so (len - root) cannot underflow. */
        bool le_proven = ssa_established(s, b, k, root, len, CC_B) || ssa_established(s, b, k, root, len, CC_BE) ||
                         ssa_below_via_phi_le(s, b, root, len);
        if (!le_proven) {
          uint64_t step_off = 0;
          int32_t prev = ssa_index_root_offset(s, root, &step_off);
          if (step_off == 1 && prev >= 0 &&
              (ssa_established(s, b, k, prev, len, CC_B) || ssa_below_via_phi_le(s, b, prev, len))) le_proven = true;
        }
        if (!le_proven) {
          /* If root + max_off cannot wrap unsigned, (root + max_off) <u len
             alone implies (root + off) <u len for every 0 <= off <= max_off. */
          uint64_t rlo = 0, rhi = UINT64_MAX;
          ssa_range(s, root, b, &rlo, &rhi, 0);
          bool nowrap = rhi <= UINT64_MAX - max_off ||
                        ssa_aligned_stride_below(s, b, k, root, max_off, -1);
          if (!nowrap) continue;
          if (max_off > 0) {
            uint32_t ins = k;
            int32_t max_c = ssa_insert(s, b, &ins, SO_CONST, -1, -1, (int64_t)max_off, 0);
            int32_t top = ssa_insert(s, b, &ins, SO_ADD, root, max_c, 0, 0);
            if (s->failed) break;
            k = ins;
            run_end += 2;
            first = &s->values[first_id];
            first->a = top;
          } else {
            first = &s->values[first_id];
            first->a = root;
          }
        } else {
          uint32_t ins = k;
          int32_t rem = ssa_insert(s, b, &ins, SO_SUB, len, root, 0, 0);
          int32_t max_c = ssa_insert(s, b, &ins, SO_CONST, -1, -1, (int64_t)max_off, 0);
          if (s->failed) break;
          k = ins;
          run_end += 2;
          first = &s->values[first_id];
          first->a = max_c;
          first->b = rem;
        }
      }
      /* Remove all subsequent checks in this pure-read run from block->values
         (ssa_dce keeps SO_CHECK alive by effect=true, so compacting is required). */
      block = &s->blocks[b];
      uint32_t write = k + 1;
      for (uint32_t q = k + 1; q < block->values.count; ++q) {
        uint32_t qid = block->values.items[q];
        if (q <= run_end && !s->values[qid].dead && s->values[qid].op == SO_CHECK) {
          s->values[qid].dead = true;
          continue;
        }
        block->values.items[write++] = qid;
      }
      block->values.count = write;
      changed = true;
    }
  }
  s->fact_start = s->fact_blocks = s->dom_enter = s->dom_leave = NULL; s->fact_value_count = 0;
  return changed;
}
/* Reuse a dominating runtime quotient for remainder. The direct-mapped cache
   is initialized only for functions with runtime division; collisions merely
   miss an optimization. Checks retain their original positions. If remainder
   comes first, introduce the quotient at that exact operation, never above its
   checks. Computing x - q*d uses unchecked SSA arithmetic (no new panics). */
static void ssa_division_pair(Ssa *s, uint32_t b, uint32_t *k, uint32_t id,
                              uint32_t recent[64], bool *initialized, unsigned *budget) {
  if (!*budget) return;
  SsaValue *v = &s->values[id];
  if (!*initialized) { memset(recent, 0xff, 64 * sizeof(*recent)); *initialized = true; }
  int32_t x = v->a, d = v->b;
  int64_t sign = v->aux2;
  uint32_t slot = ((uint32_t)x * 31u + (uint32_t)d * 17u + (uint32_t)sign) & 63u;
  uint32_t previous = recent[slot];
  if (previous == UINT32_MAX || s->values[previous].a != x || s->values[previous].b != d ||
      s->values[previous].aux2 != sign) {
    recent[slot] = id;
    return;
  }
  SsaValue *first = &s->values[previous];
  uint32_t ancestor = b;
  for (unsigned steps = 0; steps < 64 && s->blocks[ancestor].depth > s->blocks[first->block].depth; ++steps)
    ancestor = s->blocks[ancestor].idom;
  if (ancestor != first->block) { recent[slot] = id; return; }
  if (first->op == v->op) return;
  bool remainder_first = first->op == SO_REM;
  if (remainder_first && first->block != b) {
    // Do not add arithmetic to a remainder whose later quotient is conditional.
    uint32_t next = first->block;
    for (unsigned steps = 0; steps < 64 && next != b; ++steps) {
      if (s->blocks[next].kind != SB_PLAIN || s->blocks[next].succ[0] == UINT32_MAX) break;
      next = s->blocks[next].succ[0];
    }
    if (next != b) { recent[slot] = id; return; }
  }
  uint32_t rem = v->op == SO_REM ? id : previous;
  int32_t quotient = v->op == SO_DIV ? (int32_t)id : (int32_t)previous;
  uint32_t at = s->values[rem].block, position = *k;
  SsaList *list = &s->blocks[at].values;
  if (rem != id) {
    position = at == b ? *k : list->count;
    uint32_t stop = position > 64 ? position - 64 : 0;
    bool found = false;
    while (position > stop) {
      --position;
      if (list->items[position] == rem) { found = true; break; }
    }
    if (!found) { recent[slot] = id; return; }
  }
  uint32_t original_position = position;
  if (remainder_first) {
    quotient = ssa_insert(s, at, &position, SO_DIV, x, d, 0, sign);
  }
  int32_t product = ssa_insert(s, at, &position, SO_MUL, quotient, d, 0, 0);
  int32_t remainder = ssa_insert(s, at, &position, SO_SUB, x, product, 0, 0);
  if (s->failed) return;
  ssa_replace(s, rem, remainder);
  if (remainder_first) ssa_replace(s, id, quotient);
  /* Inserts before the current cursor must not make us visit values twice. */
  if (at == b && original_position <= *k) *k += position - original_position;
  recent[slot] = (uint32_t)quotient;
  --*budget;
}
/* Division by a constant becomes shifts or a multiply by its reciprocal
   (Granlund and Montgomery, as libdivide computes it). The checks before it
   already ran; the result is bit-identical to the hardware division. */
/* For every x < 2^32, x / d == (x * m) >> (32 + shift) with m < 2^32, so
   the product fits in 64 bits. m = ceil(2^(32 + shift) / d); its error
   e = m * d - 2^(32 + shift) keeps the quotient exact while e * (2^32 - 1)
   < 2^(32 + shift). The smallest such shift is used. */
static bool ssa_magic32(uint64_t d, uint64_t *m, unsigned *shift) {
  if (d < 2 || d >= (UINT64_C(1) << 32)) return false;
  /* 2^63 at most: every step fits in 64 bits (error < d < 2^32). */
  for (unsigned sh = 0; sh < 32; ++sh) {
    uint64_t power = UINT64_C(1) << (32 + sh);
    uint64_t magic = (power + d - 1) / d;
    if (magic >= (UINT64_C(1) << 32)) return false;
    uint64_t error = magic * d - power;
    if (error * UINT64_C(0xFFFFFFFF) < power) { *m = magic; *shift = sh; return true; }
  }
  return false;
}
/* Whether x is below 2^32 where block runs: by its range, or because it
   only shrinks a value that is (a copy, an unsigned division by a constant,
   a right shift, a mask). A loop phi is, by induction, when each arm is
   while the phi itself is assumed to be (`rest = rest / 10`). */
static bool ssa_fits32_walk(Ssa *s, int32_t x, uint32_t block, int32_t assumed, unsigned depth) {
  if (x < 0 || depth > 8) return false;
  if (x == assumed) return true;
  for (unsigned i = 0; i < s->narrow_quotient_count; ++i) if (s->narrow_quotients[i] == x) return true;
  uint64_t lo, hi;
  ssa_range(s, x, block, &lo, &hi, 0);
  if (hi <= 0xFFFFFFFFu) return true;
  SsaValue *v = &s->values[x];
  uint64_t c;
  switch (v->op) {
  case SO_COPY: return ssa_fits32_walk(s, v->a, block, assumed, depth + 1);
  case SO_DIV: return !v->aux2 && ssa_is_const(s, v->b, &c) && c >= 1 && ssa_fits32_walk(s, v->a, block, assumed, depth + 1);
  case SO_SHR: return (ssa_is_const(s, v->b, &c) && c >= 32 && c < 64) || ssa_fits32_walk(s, v->a, block, assumed, depth + 1);
  case SO_AND: return ssa_fits32_walk(s, v->a, block, assumed, depth + 1) || ssa_fits32_walk(s, v->b, block, assumed, depth + 1);
  case SO_EXT: return !v->aux2 && v->aux <= 32;
  case SO_LOAD: return !(v->aux2 >> 8 & 1) && !(v->aux2 >> 9 & 1) && (v->aux2 & 0xff) <= 32;
  case SO_PHI:
    if (assumed >= 0 || !v->count) return false;
    for (uint32_t p = 0; p < v->count; ++p)
      if (!ssa_fits32_walk(s, ssa_resolve(s, (int32_t)s->lists[v->list + p]), block, x, depth + 1)) return false;
    return true;
  default: return false;
  }
}
/* For every x below 2^bits, x / d == mulhi(x, m) >> shift with m < 2^64:
   m = ceil(2^(64 + shift) / d) and its error e = m * d - 2^(64 + shift)
   keep the quotient exact while e * (2^bits - 1) < 2^(64 + shift). The
   smallest such shift is used; none exists when m would need 65 bits. */
static bool ssa_magic64(uint64_t d, unsigned bits, uint64_t *m, unsigned *shift) {
  if (d < 2 || !(d & (d - 1)) || bits < 1 || bits > 64) return false;
  unsigned log = 63 - (unsigned)__builtin_clzll(d);
  for (unsigned sh = 0; sh <= log; ++sh) {
    uint64_t r, q = ssa_divide_wide(UINT64_C(1) << sh, d, &r);
    uint64_t error = d - r; /* d is not a power of two, so r != 0 */
    if (q == UINT64_MAX) return false;
    /* error * (2^bits - 1) < 2^(64 + sh): the high word of the 128-bit
       product, by 32-bit halves, is below 2^sh. */
    uint64_t limit = bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
    uint64_t a0 = error & 0xFFFFFFFFu, a1 = error >> 32, b0 = limit & 0xFFFFFFFFu, b1 = limit >> 32;
    uint64_t middle = (a0 * b0 >> 32) + (a1 * b0 & 0xFFFFFFFFu) + (a0 * b1 & 0xFFFFFFFFu);
    uint64_t hi = a1 * b1 + (a1 * b0 >> 32) + (a0 * b1 >> 32) + (middle >> 32);
    if (hi < (UINT64_C(1) << sh)) { *m = q + 1; *shift = sh; return true; }
  }
  return false;
}
/* x / d, unsigned, as mulhi(x >> z, m) >> shift, the form compilers use:
   the magic number fits 64 bits for the dividend's known width or, for an
   even divisor, after its trailing zero bits leave the dividend
   (x / 100 == (x >> 2) / 25). Divisors that need neither keep the
   add-and-halve sequence. */
static bool ssa_magic_unsigned(Ssa *s, uint32_t b, uint32_t *k, int32_t x, uint64_t d, int32_t *q) {
  uint64_t lo = 0, hi = UINT64_MAX;
  ssa_range(s, x, b, &lo, &hi, 0);
  unsigned bits = hi ? 64 - (unsigned)__builtin_clzll(hi) : 1;
  unsigned zeros = (unsigned)__builtin_ctzll(d);
  uint64_t m = 0;
  unsigned shift = 0;
  int32_t dividend = x;
  if (!ssa_magic64(d, bits, &m, &shift)) {
    if (!zeros || bits <= zeros || !ssa_magic64(d >> zeros, bits - zeros, &m, &shift)) return false;
    dividend = ssa_insert(s, b, k, SO_SHR, x, ssa_insert(s, b, k, SO_CONST, -1, -1, zeros, 0), 0, 0);
  }
  int32_t t = ssa_insert(s, b, k, SO_MULH, dividend, ssa_insert(s, b, k, SO_CONST, -1, -1, (int64_t)m, 0), 0, 0);
  *q = shift ? ssa_insert(s, b, k, SO_SHR, t, ssa_insert(s, b, k, SO_CONST, -1, -1, shift, 0), 0, 0) : t;
  return true;
}
static bool ssa_fits32_known(Ssa *s, int32_t x, uint32_t block, const int32_t *known, unsigned count) {
  for (unsigned i = 0; i < count; ++i) if (known[i] == x) return true;
  return ssa_fits32_walk(s, x, block, -1, 0);
}
static void ssa_divisions(Ssa *s, const uint32_t *order, uint32_t n) {
  /* Pair targets use the ISA's division helpers; reciprocal reduction would
     introduce SO_MULH, which their slot emitter does not implement. */
  if (s->ctx->rv32 || s->ctx->t32) return;
  s->narrow_quotient_count = 0;
  uint32_t recent[64]; bool initialized = false; unsigned pair_budget = 32;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    for (uint32_t k = 0; k < s->blocks[b].values.count; ++k) {
      uint32_t id = s->blocks[b].values.items[k];
      SsaValue *v = &s->values[id];
      uint64_t d;
      if (v->op != SO_DIV && v->op != SO_REM) continue;
      if (!ssa_is_const(s, v->b, &d)) {
        ssa_division_pair(s, b, &k, id, recent, &initialized, &pair_budget);
        if (s->failed) return;
        continue;
      }
      if (d == 0) continue;
      bool sign = v->aux2 != 0, rem = v->op == SO_REM;
      int32_t x = v->a, q;
      uint64_t magic;
      unsigned magic_shift;
      bool fits = !sign && ssa_fits32_known(s, x, b, s->narrow_quotients, s->narrow_quotient_count);
      if (sign && (int64_t)d <= 1) continue; /* negative divisors keep IDIV */
      if (!sign && d == 1) { ssa_replace(s, id, rem ? ssa_insert(s, b, &k, SO_CONST, -1, -1, 0, 0) : x); continue; }
      unsigned log = 63 - (unsigned)__builtin_clzll(d);
      if (!(d & (d - 1))) {
        if (!sign) {
          q = rem ? ssa_insert(s, b, &k, SO_AND, x, ssa_insert(s, b, &k, SO_CONST, -1, -1, (int64_t)(d - 1), 0), 0, 0)
                  : ssa_insert(s, b, &k, SO_SHR, x, ssa_insert(s, b, &k, SO_CONST, -1, -1, log, 0), 0, 0);
          ssa_replace(s, id, q);
          continue;
        }
        /* Signed: bias negative values by d - 1 so the shift truncates toward zero. */
        int32_t sh63 = ssa_insert(s, b, &k, SO_SAR, x, ssa_insert(s, b, &k, SO_CONST, -1, -1, 63, 0), 0, 0);
        int32_t bias = ssa_insert(s, b, &k, SO_SHR, sh63, ssa_insert(s, b, &k, SO_CONST, -1, -1, 64 - log, 0), 0, 0);
        int32_t biased = ssa_insert(s, b, &k, SO_ADD, x, bias, 0, 0);
        q = ssa_insert(s, b, &k, SO_SAR, biased, ssa_insert(s, b, &k, SO_CONST, -1, -1, log, 0), 0, 0);
      } else if (fits && d < (UINT64_C(1) << 32) && ssa_magic32(d, &magic, &magic_shift)) {
        /* A dividend below 2^32 (a u32 value, as a digit loop's) takes a
           32-bit magic number: x * m fits in 64 bits, so one IMUL and a
           shift replace MUL's 128-bit product and its fixed registers. */
        int32_t product = ssa_insert(s, b, &k, SO_MUL, x, ssa_insert(s, b, &k, SO_CONST, -1, -1, (int64_t)magic, 0), 0, 0);
        q = ssa_insert(s, b, &k, SO_SHR, product, ssa_insert(s, b, &k, SO_CONST, -1, -1, 32 + magic_shift, 0), 0, 0);
      } else if (!sign && ssa_magic_unsigned(s, b, &k, x, d, &q)) {
        /* mulhi and a shift, after a shift for an even divisor */
      } else if (!sign) {
        uint64_t r, m = ssa_divide_wide(UINT64_C(1) << log, d, &r), e = d - r;
        bool add = e >= (UINT64_C(1) << log);
        if (add) { uint64_t twice = r + r; m += m; if (twice >= d || twice < r) m += 1; }
        int32_t t = ssa_insert(s, b, &k, SO_MULH, x, ssa_insert(s, b, &k, SO_CONST, -1, -1, (int64_t)(m + 1), 0), 0, 0);
        if (add) {
          int32_t diff = ssa_insert(s, b, &k, SO_SUB, x, t, 0, 0);
          int32_t half = ssa_insert(s, b, &k, SO_SHR, diff, ssa_insert(s, b, &k, SO_CONST, -1, -1, 1, 0), 0, 0);
          int32_t sum = ssa_insert(s, b, &k, SO_ADD, half, t, 0, 0);
          q = ssa_insert(s, b, &k, SO_SHR, sum, ssa_insert(s, b, &k, SO_CONST, -1, -1, log, 0), 0, 0);
        } else q = log ? ssa_insert(s, b, &k, SO_SHR, t, ssa_insert(s, b, &k, SO_CONST, -1, -1, log, 0), 0, 0) : t;
      } else {
        uint64_t r, m = ssa_divide_wide(UINT64_C(1) << (log - 1), d, &r), e = d - r;
        bool add = e >= (UINT64_C(1) << log);
        unsigned shift = log - 1;
        if (add) { uint64_t twice = r + r; m += m; if (twice >= d || twice < r) m += 1; shift = log; }
        int32_t t = ssa_insert(s, b, &k, SO_MULH, x, ssa_insert(s, b, &k, SO_CONST, -1, -1, (int64_t)(m + 1), 0), 0, 1);
        if (add) t = ssa_insert(s, b, &k, SO_ADD, t, x, 0, 0);
        int32_t shifted = shift ? ssa_insert(s, b, &k, SO_SAR, t, ssa_insert(s, b, &k, SO_CONST, -1, -1, shift, 0), 0, 0) : t;
        int32_t negative = ssa_insert(s, b, &k, SO_SHR, shifted, ssa_insert(s, b, &k, SO_CONST, -1, -1, 63, 0), 0, 0);
        q = ssa_insert(s, b, &k, SO_ADD, shifted, negative, 0, 0);
      }
      if (rem) {
        int32_t product = ssa_insert(s, b, &k, SO_MUL, q, ssa_insert(s, b, &k, SO_CONST, -1, -1, (int64_t)d, 0), 0, 0);
        q = ssa_insert(s, b, &k, SO_SUB, x, product, 0, 0);
      }
      /* A quotient or remainder of a dividend below 2^32 is below it too,
         however it was computed: later divisions of it (a phi of it) can
         use the 32-bit form. */
      if (fits && s->narrow_quotient_count < 16) s->narrow_quotients[s->narrow_quotient_count++] = q;
      ssa_replace(s, id, q);
    }
  }
}
/* ---- Accumulator recursion ----

   `return f(a) + x` in a function that only computes, where + is checked
   unsigned 64-bit addition, becomes a jump back to the start with the
   arguments as the new parameters and x added to an accumulator; every other
   return adds the accumulator. Fibonacci-style recursion then makes one call
   per level instead of two. Unsigned partial sums only grow, so the
   accumulated additions overflow exactly when the original ones do. The
   function's only checks are overflow checks, which all report the same
   message, so a different order among them cannot change the outcome.
   Without overflow checks, as in release builds, + wraps: wrapping addition
   of 64-bit integers, signed or not, regroups freely. */
static bool ssa_accumulate(Ssa *s, const uint32_t *order, uint32_t n) {
  const DynIrProgram *ir = s->ir;
  const DynIrFunction *f = s->f;
  size_t index = (size_t)(f - ir->functions);
  DynType returned = index < ir->function_count ? storage_type(ir, f->return_type) : DYN_TYPE_VOID;
  if (f->is_main || index >= ir->function_count || (returned != DYN_TYPE_U64 && returned != DYN_TYPE_I64) || !n) return false;
  /* The addition the tails use: SO_ADDO with overflow checks, else SO_ADD. */
  int add_op = -1, add_signed = -1;
  unsigned self = s->ctx->function_symbols[index];
  uint32_t entry = order[0];
  int32_t params[16]; unsigned param_count = 0;
  int32_t tails[16]; unsigned tail_count = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    if (block->kind != SB_PLAIN && block->kind != SB_IF && block->kind != SB_RETURN) return false;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->effect && v->check_origin && v->check_origin != index + 1) return false;
      switch (v->op) {
      case SO_PARAM:
        if (b != entry || param_count == 16 || v->aux >= SSA_TARGET) return false;
        params[param_count++] = (int32_t)id;
        break;
      case SO_CALL:
        if (v->aux2 || (unsigned)v->aux != self || v->cond) return false;
        break;
      case SO_ADDO: case SO_SUBO: case SO_MULO: case SO_RESULT: case SO_LOAD: break;
      case SO_CHECK: if (v->aux != GUARD_OVERFLOW) return false; break;
      case SO_PHI: return false; /* keeps the rewrite to straight-line returns */
      default: if (v->effect) return false;
      }
    }
    if (block->kind != SB_RETURN || block->control2 >= 0) continue;
    /* A tail: the block returns unsigned call result + other, the call is
       its last call, and nothing after the call uses the result. */
    uint32_t count = block->values.count;
    SsaValue *add = &s->values[block->control];
    if (!count || (add->op != SO_ADDO && add->op != SO_ADD) || add->cls != SC_INT ||
        (add->op == SO_ADD && add->aux2) ||
        block->values.items[count - 1] != (uint32_t)block->control) continue;
    /* Checked unsigned addition always preserves overflow order; checked signed
       addition does so when every recursive call passes non-negative arguments
       and every base return is non-negative (verified below). */
    int is_signed = add->op == SO_ADDO && add->aux2 ? 1 : 0;
    if ((add->op == SO_ADDO && !is_signed && returned != DYN_TYPE_U64) ||
        (add->op == SO_ADDO && is_signed && returned != DYN_TYPE_I64) ||
        (add_op >= 0 && (add->op != add_op || is_signed != add_signed))) return false;
    int32_t last = -1;
    for (uint32_t k = 0; k < count; ++k)
      if (s->values[block->values.items[k]].op == SO_CALL) last = (int32_t)block->values.items[k];
    int32_t result = add->b, other = add->a;
    if (s->values[result].op != SO_RESULT || s->values[result].a != last) { result = add->a; other = add->b; }
    SsaValue *r = &s->values[result];
    if (last < 0 || r->op != SO_RESULT || r->a != last || r->aux || other == result) continue;
    bool after = false, tail = true;
    for (uint32_t k = 0; k < count && tail; ++k) {
      uint32_t id = block->values.items[k];
      if ((int32_t)id == r->a) { after = true; continue; }
      if (!after || (int32_t)id == block->control) continue;
      SsaValue *v = &s->values[id];
      if (v->op == SO_RESULT && v->a == r->a) continue;
      if (v->op == SO_CALL) tail = false;
      uint32_t operands = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < operands; ++o) if (*ssa_slots[o] == result || *ssa_slots[o] == r->a) tail = false;
    }
    if (tail && after && tail_count < 16) { tails[tail_count++] = (int32_t)b; add_op = add->op; add_signed = is_signed; }
  }
  if (!tail_count || !param_count) return false;
  if (add_signed > 0) {
    /* For checked signed i64 accumulation, prove every recursive call passes
       non-negative arguments and every non-tail return is non-negative (or a
       parameter, which is non-negative after any tail iteration and added to 0
       on direct base-case entry). */
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t b = order[i];
      SsaBlock *block = &s->blocks[b];
      for (uint32_t k = 0; k < block->values.count; ++k) {
        SsaValue *v = &s->values[block->values.items[k]];
        if (v->dead || v->op != SO_CALL) continue;
        for (uint32_t a = 0; a < v->count; ++a) {
          int32_t arg = (int32_t)s->lists[v->list + 3 * a];
          uint64_t alo, ahi;
          ssa_range(s, arg, b, &alo, &ahi, 0);
          if (ahi > UINT64_C(0x7fffffffffffffff)) return false;
        }
      }
      if (block->kind == SB_RETURN && block->control >= 0) {
        bool is_tail_b = false;
        for (unsigned t = 0; t < tail_count; ++t) if (tails[t] == (int32_t)b) is_tail_b = true;
        if (!is_tail_b) {
          uint64_t rlo, rhi;
          ssa_range(s, block->control, b, &rlo, &rhi, 0);
          if (rhi > UINT64_C(0x7fffffffffffffff)) {
            bool is_param = false;
            for (unsigned p = 0; p < param_count; ++p)
              if (params[p] == block->control) is_param = true;
            if (!is_param) return false;
          }
        }
      }
    }
  }
  /* Each tail call passes one register argument per parameter, and its
     result feeds only the addition. */
  int32_t calls[16];
  for (unsigned t = 0; t < tail_count; ++t) {
    SsaBlock *block = &s->blocks[tails[t]];
    int32_t last = -1;
    for (uint32_t k = 0; k < block->values.count; ++k)
      if (s->values[block->values.items[k]].op == SO_CALL) last = (int32_t)block->values.items[k];
    calls[t] = last;
    SsaValue *call = &s->values[calls[t]];
    if (call->count != param_count) return false;
    for (uint32_t a = 0; a < call->count; ++a) {
      int32_t location = (int32_t)s->lists[call->list + 3 * a + 1], bytes = (int32_t)s->lists[call->list + 3 * a + 2];
      bool found = false;
      for (unsigned p = 0; p < param_count; ++p) found |= s->values[params[p]].aux == location;
      if (!found || bytes) return false;
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t count = ssa_operands(s, block->values.items[k], ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < count; ++o) {
        SsaValue *used = &s->values[*ssa_slots[o]];
        if (used->op == SO_RESULT && s->values[block->values.items[k]].op != add_op) return false;
      }
    }
  }
  /* The old entry's work moves to a loop header after the parameters. */
  uint32_t header = ssa_block(s);
  if (s->failed) return false;
  SsaBlock *e = &s->blocks[entry], *h = &s->blocks[header];
  h->kind = e->kind; h->control = e->control; h->control2 = e->control2;
  h->succ[0] = e->succ[0]; h->succ[1] = e->succ[1]; h->loop_depth = e->loop_depth; h->sealed = true;
  for (unsigned k = 0; k < 2; ++k) {
    if (h->succ[k] == UINT32_MAX) continue;
    SsaBlock *next = &s->blocks[h->succ[k]];
    for (uint32_t p = 0; p < next->preds.count; ++p) if (next->preds.items[p] == entry) next->preds.items[p] = header;
  }
  int32_t phis[17];
  for (unsigned p = 0; p <= param_count; ++p) {
    phis[p] = ssa_value(s, header, SO_PHI, p < param_count ? s->values[params[p]].cls : SC_INT, -1, -1, -1, 0, 0);
    if (s->failed) return false;
    ssa_push(s, &s->blocks[header].values, (uint32_t)phis[p]);
  }
  int32_t zero = ssa_value(s, entry, SO_CONST, SC_INT, -1, -1, -1, 0, 0);
  if (s->failed) return false;
  e = &s->blocks[entry];
  uint32_t kept = 0;
  for (uint32_t k = 0; k < e->values.count; ++k) {
    uint32_t id = e->values.items[k];
    if (s->values[id].op == SO_PARAM) e->values.items[kept++] = id;
    else { s->values[id].block = header; ssa_push(s, &s->blocks[header].values, id); e = &s->blocks[entry]; }
  }
  e->values.count = kept;
  ssa_push(s, &e->values, (uint32_t)zero);
  e = &s->blocks[entry];
  e->kind = SB_PLAIN; e->control = e->control2 = -1; e->succ[0] = e->succ[1] = UINT32_MAX;
  ssa_edge(s, entry, header);
  /* Parameters are read through the phis from here on. */
  for (uint32_t i = 0; i <= n; ++i) {
    SsaBlock *block = &s->blocks[i < n ? order[i] : header];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      if (s->values[id].op == SO_PHI) continue;
      uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < count; ++o)
        for (unsigned p = 0; p < param_count; ++p) if (*ssa_slots[o] == params[p]) *ssa_slots[o] = phis[p];
    }
    int32_t *controls[4] = {&block->control, &block->control2, &block->control3, &block->control4};
    for (unsigned c = 0; c < 4; ++c)
      for (unsigned p = 0; p < param_count; ++p) if (*controls[c] == params[p]) *controls[c] = phis[p];
  }
  /* Incoming values: the parameters first, then one set per tail. */
  int32_t incoming[17][17];
  for (unsigned p = 0; p < param_count; ++p) incoming[p][0] = params[p];
  incoming[param_count][0] = zero;
  for (unsigned t = 0; t < tail_count; ++t) {
    uint32_t b = (uint32_t)tails[t];
    SsaBlock *block = &s->blocks[b];
    int32_t call_id = calls[t];
    SsaValue *add = &s->values[block->control];
    int32_t other = s->values[add->a].op == SO_RESULT && s->values[add->a].a == call_id ? add->b : add->a;
    if (other == add->b && s->values[add->b].op == SO_RESULT && s->values[add->b].a == call_id) other = add->a;
    SsaValue *call = &s->values[call_id];
    for (uint32_t a = 0; a < call->count; ++a) {
      int32_t value = (int32_t)s->lists[call->list + 3 * a], location = (int32_t)s->lists[call->list + 3 * a + 1];
      for (unsigned p = 0; p < param_count; ++p) if (s->values[params[p]].aux == location) incoming[p][t + 1] = value;
    }
    /* The addition now takes the accumulator in place of the call. */
    int32_t sum = block->control;
    s->values[sum].a = phis[param_count]; s->values[sum].b = other;
    uint32_t kept = 0;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if ((int32_t)id == call_id || (v->op == SO_RESULT && v->a == call_id)) { v->dead = true; continue; }
      block->values.items[kept++] = id;
    }
    block->values.count = kept;
    block->kind = SB_PLAIN; block->control = -1;
    ssa_edge(s, b, header);
    incoming[param_count][t + 1] = sum;
  }
  for (unsigned p = 0; p <= param_count && !s->failed; ++p) {
    uint32_t at = ssa_list(s, incoming[p], tail_count + 1);
    s->values[phis[p]].list = at; s->values[phis[p]].count = tail_count + 1;
  }
  /* Every other return adds the accumulator. */
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (block->kind != SB_RETURN || block->control < 0) continue;
    int32_t sum = ssa_value(s, order[i], add_op, SC_INT, phis[param_count], block->control, -1, 0, add_signed > 0 ? 1 : 0);
    if (s->failed) break;
    if (add_op == SO_ADDO) s->values[sum].effect = true;
    ssa_push(s, &s->blocks[order[i]].values, (uint32_t)sum);
    s->blocks[order[i]].control = sum;
  }
  if (!s->failed && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: self-recursive tail additions accumulate in a loop\n", f->name);
  return !s->failed;
}
/* ---- Recursive inlining ----

   After ssa_accumulate a Fibonacci-style function is one loop with one
   self-call left in it:

     fib(n): acc = 0; while n >= 2 { acc += fib(n - 1); n -= 2 }; return acc + n

   That call becomes a copy of the loop, whose own call becomes another copy,
   and so on a few levels down, as GCC does with recursive inlining. Most
   calls of such a recursion land on the deepest levels, so each level takes
   out a call and return per call it replaces. The entry block holds only
   the parameters and constants, so a copy reads the call's arguments where
   the original reads its parameters. All copies come from the untouched
   loop before any call site is rewired. */
enum { SSA_SELF_INLINE_DEPTH = 6, SSA_SELF_INLINE_VALUES = 192 };
static bool ssa_self_inline(Ssa *s, const uint32_t *order, uint32_t n) {
  const DynIrProgram *ir = s->ir;
  size_t index = (size_t)(s->f - ir->functions);
  if (n < 2 || index >= ir->function_count || s->ctx->rv32 || s->ctx->t32) return false;
  unsigned self = s->ctx->function_symbols[index];
  uint32_t entry = order[0];
  int32_t call = -1, result = -1;
  uint32_t call_block = UINT32_MAX, values = 0, return_count = 0;
  for (uint32_t k = 0; k < s->blocks[entry].values.count; ++k) {
    uint8_t op = s->values[s->blocks[entry].values.items[k]].op;
    if (op != SO_PARAM && op != SO_CONST) return false;
  }
  if (s->blocks[entry].kind != SB_PLAIN) return false;
  for (uint32_t i = 1; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (block->kind != SB_PLAIN && block->kind != SB_IF && block->kind != SB_RETURN) return false;
    if (block->kind == SB_RETURN) {
      if (block->control < 0 || block->control2 >= 0 || block->control3 >= 0 || block->control4 >= 0) return false;
      ++return_count;
    }
    values += block->values.count;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      int32_t id = (int32_t)block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->op == SO_PARAM || v->op == SO_FRAME) return false;
      if (v->op == SO_CALL) {
        if (call >= 0 || v->aux2 || (unsigned)v->aux != self || v->cond || v->abi_group_count || v->x87 || v->al_count) return false;
        call = id; call_block = order[i];
      } else if (v->op == SO_RESULT && v->a == call && call >= 0) {
        if (result >= 0 || v->aux) return false;
        result = id;
      } else if (v->op == SO_RESULT) return false;
    }
  }
  /* Wiring a copy reads the original blocks' kinds, so the split block stays plain or a branch. */
  if (call < 0 || result < 0 || !return_count || return_count > 16 || s->blocks[call_block].kind == SB_RETURN) return false;
  unsigned depth = SSA_SELF_INLINE_VALUES / (values ? values : 1);
  if (depth > SSA_SELF_INLINE_DEPTH) depth = SSA_SELF_INLINE_DEPTH;
  if (!depth) return false;
  /* Each parameter is one register argument of the call. */
  SsaValue *c = &s->values[call];
  int32_t params[16], arguments[16];
  unsigned param_count = 0;
  for (uint32_t k = 0; k < s->blocks[entry].values.count; ++k) {
    int32_t id = (int32_t)s->blocks[entry].values.items[k];
    if (s->values[id].op != SO_PARAM) continue;
    if (param_count == 16 || s->values[id].aux >= SSA_TARGET) return false;
    int32_t argument = -1;
    for (uint32_t a = 0; a < c->count; ++a)
      if ((int32_t)s->lists[c->list + 3 * a + 1] == s->values[id].aux && !s->lists[c->list + 3 * a + 2])
        argument = (int32_t)s->lists[c->list + 3 * a];
    if (argument < 0) return false;
    params[param_count] = id; arguments[param_count++] = argument;
  }
  if (param_count != c->count) return false;
  /* The original loop, copied depth times before anything changes. */
  uint32_t original_blocks = s->block_count, original_values = s->value_count;
  uint32_t *maps[SSA_SELF_INLINE_DEPTH], *block_maps[SSA_SELF_INLINE_DEPTH];
  for (unsigned d = 0; d < depth; ++d) {
    maps[d] = ssa_temp(s, ((size_t)original_values + 1) * sizeof(uint32_t));
    block_maps[d] = ssa_temp(s, ((size_t)original_blocks + 1) * sizeof(uint32_t));
    if (!maps[d] || !block_maps[d]) { ssa_out_of_memory(s); return false; }
    for (uint32_t v = 0; v < original_values; ++v) maps[d][v] = v;
    for (uint32_t b = 0; b < original_blocks; ++b) block_maps[d][b] = b;
    for (uint32_t i = 1; i < n && !s->failed; ++i) {
      uint32_t copy = ssa_block(s);
      if (s->failed) return false;
      SsaBlock *source = &s->blocks[order[i]], *target = &s->blocks[copy];
      SsaList none = {0};
      *target = *source;
      target->values = none; target->preds = none;
      block_maps[d][order[i]] = copy;
    }
    uint32_t base = s->value_count;
    for (uint32_t i = 1; i < n && !s->failed; ++i) {
      uint32_t b = order[i];
      for (uint32_t k = 0; k < s->blocks[b].values.count && !s->failed; ++k) {
        uint32_t id = s->blocks[b].values.items[k];
        int32_t copy = ssa_value(s, block_maps[d][b], SO_CONST, SC_INT, -1, -1, -1, 0, 0);
        if (s->failed) return false;
        s->values[copy] = s->values[id];
        s->values[copy].block = block_maps[d][b];
        uint32_t words = s->values[copy].op == SO_PHI || s->values[copy].op == SO_ASM ? s->values[copy].count
                         : s->values[copy].op == SO_CALL ? 3 * s->values[copy].count : 0;
        if (s->values[copy].op == SO_ASM && !ssa_clone_asm(s, copy)) return false;
        if (words) {
          int32_t *items = ssa_temp(s, words * sizeof(int32_t));
          if (!items) { ssa_out_of_memory(s); return false; }
          for (uint32_t w = 0; w < words; ++w) items[w] = (int32_t)s->lists[s->values[copy].list + w];
          s->values[copy].list = ssa_list(s, items, words);
        }
        maps[d][id] = (uint32_t)copy;
        ssa_push(s, &s->blocks[block_maps[d][b]].values, (uint32_t)copy);
      }
    }
    if (s->failed) return false;
    /* Parameters read the arguments of the call this copy replaces: the
       original call for the first copy, the previous copy's call after. */
    for (unsigned p = 0; p < param_count; ++p)
      maps[d][params[p]] = d ? maps[d - 1][arguments[p]] : (uint32_t)arguments[p];
    for (uint32_t v = base; v < s->value_count; ++v) {
      uint32_t count = ssa_operands(s, v, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t q = 0; q < count; ++q)
        if (*ssa_slots[q] >= 0 && (uint32_t)*ssa_slots[q] < original_values) *ssa_slots[q] = (int32_t)maps[d][*ssa_slots[q]];
    }
    for (uint32_t i = 1; i < n; ++i) {
      SsaBlock *copy = &s->blocks[block_maps[d][order[i]]];
      int32_t *controls[4] = {&copy->control, &copy->control2, &copy->control3, &copy->control4};
      for (unsigned k = 0; k < 4; ++k) if (*controls[k] >= 0) *controls[k] = (int32_t)maps[d][*controls[k]];
      for (unsigned k = 0; k < 2; ++k) if (copy->succ[k] != UINT32_MAX) copy->succ[k] = block_maps[d][copy->succ[k]];
      SsaBlock *source = &s->blocks[order[i]];
      for (uint32_t p = 0; p < source->preds.count && !s->failed; ++p)
        ssa_push(s, &s->blocks[block_maps[d][order[i]]].preds, block_maps[d][source->preds.items[p]]);
    }
    if (s->failed) return false;
  }
  /* Each call site jumps into its copy; the copy's returns meet in the
     rest of the call's block. */
  uint32_t header = s->blocks[entry].succ[0];
  for (unsigned d = 0; d < depth && !s->failed; ++d) {
    uint32_t site = d ? block_maps[d - 1][call_block] : call_block;
    int32_t site_call = d ? (int32_t)maps[d - 1][call] : call, site_result = d ? (int32_t)maps[d - 1][result] : result;
    uint32_t rest = ssa_block(s);
    if (s->failed) return false;
    SsaBlock *from = &s->blocks[site], *to = &s->blocks[rest];
    to->kind = from->kind; to->control = from->control; to->control2 = from->control2;
    to->control3 = from->control3; to->control4 = from->control4;
    to->succ[0] = from->succ[0]; to->succ[1] = from->succ[1];
    to->loop_depth = from->loop_depth; to->sealed = true; to->cold = from->cold;
    for (unsigned k = 0; k < 2; ++k) {
      if (to->succ[k] == UINT32_MAX) continue;
      SsaBlock *next = &s->blocks[to->succ[k]];
      for (uint32_t p = 0; p < next->preds.count; ++p) if (next->preds.items[p] == site) next->preds.items[p] = rest;
    }
    uint32_t kept = 0, at = UINT32_MAX;
    for (uint32_t k = 0; k < s->blocks[site].values.count && !s->failed; ++k) {
      uint32_t id = s->blocks[site].values.items[k];
      if ((int32_t)id == site_call) { at = k; continue; }
      if ((int32_t)id == site_result) continue;
      if (at == UINT32_MAX) { s->blocks[site].values.items[kept++] = id; continue; }
      s->values[id].block = rest;
      ssa_push(s, &s->blocks[rest].values, id);
    }
    if (s->failed) return false;
    from = &s->blocks[site];
    from->values.count = kept;
    from->kind = SB_PLAIN; from->control = from->control2 = from->control3 = from->control4 = -1;
    from->succ[0] = block_maps[d][header]; from->succ[1] = UINT32_MAX;
    SsaBlock *copy_header = &s->blocks[block_maps[d][header]];
    for (uint32_t p = 0; p < copy_header->preds.count; ++p) if (copy_header->preds.items[p] == entry) copy_header->preds.items[p] = site;
    int32_t returned[16];
    uint32_t returns = 0;
    for (uint32_t i = 1; i < n; ++i) {
      if (s->blocks[order[i]].kind != SB_RETURN) continue;
      uint32_t b = block_maps[d][order[i]];
      SsaBlock *block = &s->blocks[b];
      returned[returns++] = block->control;
      block->kind = SB_PLAIN; block->control = -1; block->succ[0] = block->succ[1] = UINT32_MAX;
      ssa_edge(s, b, rest);
    }
    int32_t value = returned[0];
    if (returns > 1) {
      value = ssa_new_phi(s, rest, s->values[site_result].cls);
      if (s->failed) return false;
      s->values[value].list = ssa_list(s, returned, returns);
      s->values[value].count = returns;
    }
    s->values[site_call].dead = true;
    ssa_replace(s, (uint32_t)site_result, value);
    s->values[site_result].dead = true;
  }
  if (!s->failed && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: recursive call inlined %u levels deep\n", s->f->name, depth);
  return !s->failed;
}
/* ---- Unroll and jam ----

   A loop nest such as matrix multiply,

     for j in 0..n { sum := 0.0  for k in 0..m { sum += a[..k] * b[k..j] }  c[j] = sum }

   is bound by the latency of the floating add that carries `sum` across
   iterations of the inner loop. Unrolling the outer loop by two and fusing
   the copies of the inner loop runs two independent sums side by side and
   shares every value that does not depend on j. Each sum still adds the same
   terms in the same order, so results are bit-identical. This applies only
   when it is plainly safe: an even, constant trip count; no calls, checks or
   phis outside the inner loop header except ordered floating carries updated
   in the outer latch; no branch that depends on j or those carries; and
   stores only to globals the nest never loads from. */
static int32_t ssa_global_base(Ssa *s, int32_t address) {
  for (unsigned depth = 0; address >= 0 && depth < 16; ++depth) {
    SsaValue *v = &s->values[address];
    if (v->op == SO_COPY || v->op == SO_LEA) address = v->a;
    else if (v->op == SO_SYMBOL && v->aux2 == SYM_GLOBAL) return (int32_t)v->aux;
    else return -1;
  }
  return -1;
}
static bool ssa_jam_loop(Ssa *s, const uint32_t *order, uint32_t n, uint32_t index, uint32_t *stamp, uint32_t mark,
                         uint32_t *work, uint8_t *depends) {
  uint32_t header = order[index];
  SsaBlock *h = &s->blocks[header];
  if (h->kind != SB_IF || h->preds.count != 2) return false;
  uint32_t entry = h->preds.items[0], latch = h->preds.items[1];
  if (s->blocks[entry].order >= h->order) { uint32_t t = entry; entry = latch; latch = t; }
  if (s->blocks[latch].order < h->order || s->blocks[entry].order >= h->order) return false;
  /* The comparison identifies the counter; other header phis may carry
     ordered floating updates performed only after the inner loop. */
  int32_t compare = h->control;
  if (compare < 0 || s->values[compare].op != SO_CMP) return false;
  int32_t counter = s->values[compare].a;
  if (counter < 0 || s->values[counter].op != SO_PHI) return false;
  int32_t reductions[16], incoming[16]; unsigned reduction_count = 0;
  uint32_t reduction_block = UINT32_MAX;
  uint32_t back_input = h->preds.items[0] == latch ? 0 : 1;
  for (uint32_t k = 0; k < h->values.count; ++k) {
    int32_t id = (int32_t)h->values.items[k];
    SsaValue *v = &s->values[id];
    if (id == counter || id == compare) continue;
    if (v->op != SO_PHI || v->count != 2 ||
        (v->cls != SC_F32 && v->cls != SC_F64) || reduction_count == 16) return false;
    int32_t update = (int32_t)s->lists[v->list + back_input];
    if (update < 0 || s->values[update].cls != v->cls) return false;
    uint32_t tail = s->values[update].block;
    if (tail != latch && (s->blocks[tail].kind != SB_PLAIN || s->blocks[tail].succ[0] != latch ||
                          s->blocks[latch].preds.count != 1)) return false;
    if (reduction_block != UINT32_MAX && reduction_block != tail) return false;
    reduction_block = tail;
    reductions[reduction_count] = id;
    incoming[reduction_count++] = update;
  }
  if (counter < 0 || compare < 0) return false;
  SsaValue *c = &s->values[compare], *phi = &s->values[counter];
  uint64_t start, bound, one;
  int32_t step = (int32_t)s->lists[phi->list + (h->preds.items[0] == latch ? 0 : 1)];
  int32_t initial = (int32_t)s->lists[phi->list + (h->preds.items[0] == latch ? 1 : 0)];
  if (c->op != SO_CMP || (c->cond != CC_B && c->cond != CC_AE) || c->a != counter || !ssa_is_const(s, c->b, &bound) ||
      !ssa_is_const(s, initial, &start) || start >= bound || (bound - start) % 2) return false;
  SsaValue *increment = &s->values[step];
  if (increment->op != SO_ADD || increment->a != counter || !ssa_is_const(s, increment->b, &one) || one != 1 ||
      increment->block != latch) return false;
  /* The body: blocks reaching the latch without passing the header. */
  uint32_t top = 0;
  stamp[header] = mark;
  stamp[latch] = mark; work[top++] = latch;
  while (top) {
    SsaBlock *x = &s->blocks[work[--top]];
    for (uint32_t p = 0; p < x->preds.count; ++p) {
      uint32_t pred = x->preds.items[p];
      if (stamp[pred] != mark) { stamp[pred] = mark; work[top++] = pred; }
    }
  }
  /* One inner loop whose header holds the only other phis, at least one of
     them a floating accumulator. */
  uint32_t inner = UINT32_MAX;
  int32_t stores = -1;
  int32_t loads[64]; unsigned load_count = 0;
  for (uint32_t i = index + 1; i < n; ++i) {
    uint32_t b = order[i];
    if (stamp[b] != mark) continue;
    SsaBlock *block = &s->blocks[b];
    bool back = false;
    for (uint32_t p = 0; p < block->preds.count; ++p) back |= s->blocks[block->preds.items[p]].order >= block->order;
    if (back) {
      if (inner != UINT32_MAX || block->kind != SB_IF) return false;
      inner = b;
    }
    if (block->kind == SB_RETURN || block->kind == SB_EXIT || block->kind == SB_SWITCH) return false;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->op == SO_PHI && b != inner) return false;
      if (v->op == SO_STORE) {
        int32_t base = ssa_global_base(s, v->a);
        if (base < 0 || (stores >= 0 && stores != base)) return false;
        stores = base;
      } else if (v->op == SO_LOAD) {
        int32_t base = ssa_global_base(s, v->a);
        int64_t offset;
        if (base < 0 && !ssa_frame_offset(s, v->a, &offset)) return false;
        if (base >= 0 && load_count < 64) loads[load_count++] = base;
        else if (base >= 0) return false;
      } else if (v->effect) return false;
    }
  }
  /* The body starts with a plain block of its own, where counter + 1 goes. */
  if (h->succ[0] == UINT32_MAX || h->succ[1] == UINT32_MAX || (stamp[h->succ[0]] == mark) == (stamp[h->succ[1]] == mark)) return false;
  uint32_t first = stamp[h->succ[0]] == mark ? h->succ[0] : h->succ[1];
  /* The body runs while counter < bound. */
  if ((first == h->succ[0]) != (c->cond == CC_B)) return false;
  if (inner == UINT32_MAX || first == inner || s->blocks[first].preds.count != 1) return false;
  if (reduction_count && (reduction_block == inner || stamp[reduction_block] != mark)) return false;
  for (unsigned i = 0; i < load_count; ++i) if (loads[i] == stores) return false;
  /* A reduction's first result must be available before second-copy uses.
     Restrict every use depending on these phis to the latch. In particular,
     no jammed inner computation, address, store or branch may depend on it. */
  memset(depends, 0, s->value_count);
  for (unsigned r = 0; r < reduction_count; ++r) depends[reductions[r]] = 1;
  bool reduction_grew = true;
  while (reduction_grew) {
    reduction_grew = false;
    for (uint32_t i = index + 1; i < n; ++i) {
      uint32_t b = order[i];
      if (stamp[b] != mark) continue;
      SsaBlock *block = &s->blocks[b];
      for (uint32_t k = 0; k < block->values.count; ++k) {
        uint32_t id = block->values.items[k];
        if (depends[id]) continue;
        uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t o = 0; o < count; ++o) {
          if (*ssa_slots[o] < 0 || !depends[*ssa_slots[o]]) continue;
          SsaValue *v = &s->values[id];
          if (b != reduction_block || (v->op != SO_FADD && v->op != SO_FSUB &&
                            v->op != SO_FMUL && v->op != SO_FNEG)) return false;
          depends[id] = 1; reduction_grew = true; break;
        }
      }
    }
  }
  /* Values that depend on the counter, to a fixed point through the inner phis. */
  memset(depends, 0, s->value_count);
  depends[counter] = 1;
  for (unsigned r = 0; r < reduction_count; ++r) depends[reductions[r]] = 1;
  bool grew = true, floating = false;
  while (grew) {
    grew = false;
    for (uint32_t i = index + 1; i < n; ++i) {
      uint32_t b = order[i];
      if (stamp[b] != mark) continue;
      SsaBlock *block = &s->blocks[b];
      for (uint32_t k = 0; k < block->values.count; ++k) {
        uint32_t id = block->values.items[k];
        if (depends[id] || (int32_t)id == step) continue;
        uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t o = 0; o < count; ++o)
          if (*ssa_slots[o] >= 0 && depends[*ssa_slots[o]]) { depends[id] = 1; grew = true; break; }
      }
    }
  }
  for (unsigned r = 0; r < reduction_count; ++r)
    if (!depends[incoming[r]]) return false;
  for (uint32_t i = index + 1; i < n; ++i) {
    uint32_t b = order[i];
    if (stamp[b] != mark) continue;
    SsaBlock *block = &s->blocks[b];
    int32_t controls[2] = {block->control, block->control2};
    for (unsigned k = 0; k < 2; ++k)
      if ((block->kind == SB_IF) && controls[k] >= 0 && depends[controls[k]]) return false;
    if (b != inner) continue;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->op == SO_PHI && depends[block->values.items[k]] && (v->cls == SC_F64 || v->cls == SC_F32)) floating = true;
    }
  }
  if (!floating) return false;
  /* The second copy reads counter + 1. */
  uint32_t value_limit = s->value_count;
  int32_t *map = ssa_temp(s, value_limit * sizeof(int32_t));
  if (!map) { ssa_out_of_memory(s); return false; }
  for (uint32_t i = 0; i < value_limit; ++i) map[i] = -1;
  int32_t next = ssa_value(s, first, SO_ADD, SC_INT, counter, -1, -1, 0, 0);
  int32_t constant = ssa_value(s, first, SO_CONST, SC_INT, -1, -1, -1, 1, 0);
  if (s->failed) { return false; }
  s->values[next].b = constant;
  map[counter] = next;
  for (unsigned r = 0; r < reduction_count; ++r) map[reductions[r]] = incoming[r];
  SsaList *list = &s->blocks[first].values;
  ssa_push(s, list, 0); ssa_push(s, list, 0);
  if (s->failed) { return false; }
  memmove(list->items + 2, list->items, (list->count - 2) * sizeof(uint32_t));
  list->items[0] = (uint32_t)constant; list->items[1] = (uint32_t)next;
  /* Phi copies first, since the inner loop's back edges refer to them. */
  SsaBlock *ib = &s->blocks[inner];
  for (uint32_t k = 0; k < ib->values.count; ++k) {
    uint32_t id = ib->values.items[k];
    if (s->values[id].op != SO_PHI || !depends[id]) continue;
    int32_t copy = ssa_value(s, inner, SO_PHI, s->values[id].cls, -1, -1, -1, 0, 0);
    if (s->failed) { return false; }
    map[id] = copy;
  }
  for (uint32_t i = index + 1; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    if (stamp[b] != mark) continue;
    SsaList *values = &s->blocks[b].values;
    uint32_t count = values->count;
    uint32_t *items = ssa_temp(s, 2 * (count + 1) * sizeof(uint32_t)), out = 0;
    if (!items) { ssa_out_of_memory(s); break; }
    /* Ordered updates can read another phi's first-iteration result, even
       when that result occurs later in the original latch. Finish the whole
       first latch before appending any second-iteration instructions. */
    bool ordered_latch = reduction_count && b == reduction_block;
    if (ordered_latch) {
      memcpy(items, s->blocks[b].values.items, count * sizeof(uint32_t));
      out = count;
    }
    for (uint32_t k = 0; k < count; ++k) {
      uint32_t id = s->blocks[b].values.items[k];
      if (!ordered_latch) items[out++] = id;
      if (id >= value_limit || !depends[id] || (int32_t)id == next || (int32_t)id == constant) continue;
      if (s->values[id].op == SO_PHI) { items[out++] = (uint32_t)map[id]; continue; }
      int32_t copy = ssa_value(s, b, (SsaOp)s->values[id].op, s->values[id].cls, -1, -1, -1, 0, 0);
      if (s->failed) break;
      SsaValue saved = s->values[id];
      saved.reg = saved.slot = saved.hint = -1;
      s->values[copy] = saved;
      uint32_t operands = ssa_operands(s, (uint32_t)copy, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < operands; ++o)
        if (*ssa_slots[o] >= 0 && (uint32_t)*ssa_slots[o] < value_limit && map[*ssa_slots[o]] >= 0) *ssa_slots[o] = map[*ssa_slots[o]];
      map[id] = copy;
      items[out++] = (uint32_t)copy;
    }
    SsaList *target = &s->blocks[b].values;
    for (uint32_t k = target->count; k < out; ++k) ssa_push(s, target, 0);
    if (!s->failed) { memcpy(target->items, items, out * sizeof(uint32_t)); target->count = out; }
  }
  /* Phi copies take the copies of their incoming values. */
  for (uint32_t k = 0; k < s->blocks[inner].values.count && !s->failed; ++k) {
    uint32_t id = s->blocks[inner].values.items[k];
    if (id >= value_limit || s->values[id].op != SO_PHI || !depends[id]) continue;
    SsaValue *original = &s->values[id];
    int32_t operands[64];
    if (original->count > 64) { s->failed = true; break; }
    for (uint32_t p = 0; p < original->count; ++p) {
      int32_t op = (int32_t)s->lists[original->list + p];
      operands[p] = op >= 0 && (uint32_t)op < value_limit && map[op] >= 0 ? map[op] : op;
    }
    uint32_t at = ssa_list(s, operands, s->values[id].count);
    s->values[map[id]].list = at; s->values[map[id]].count = s->values[id].count;
  }
  if (!s->failed) {
    for (unsigned r = 0; r < reduction_count; ++r) {
      if (map[incoming[r]] < 0) { s->failed = true; break; }
      /* Entry inputs stay unchanged; the back edge now carries both updates. */
      s->lists[s->values[reductions[r]].list + back_input] = map[incoming[r]];
    }
  }
  if (s->failed) return false;
  /* The counter now steps by two. */
  int32_t two = ssa_value(s, latch, SO_CONST, SC_INT, -1, -1, -1, 2, 0);
  ssa_push(s, &s->blocks[latch].values, 0);
  if (s->failed) return false;
  SsaList *latch_values = &s->blocks[latch].values;
  memmove(latch_values->items + 1, latch_values->items, (latch_values->count - 1) * sizeof(uint32_t));
  latch_values->items[0] = (uint32_t)two;
  s->values[step].b = two;
  return true;
}
static bool ssa_jam(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t *stamp = ssa_temp_zero(s, (size_t)(s->block_count) * (sizeof(uint32_t))), *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  uint32_t depends_size = s->value_count + 1;
  uint8_t *depends = ssa_temp(s, depends_size);
  bool changed = false;
  if (!stamp || !work || !depends) { ssa_out_of_memory(s); goto done; }
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    if (s->value_count > 100000) break;
    if (depends_size < s->value_count + 1) {
      uint8_t *grown = ssa_temp(s, s->value_count + 1);
      if (!grown) break;
      memcpy(grown, depends, depends_size);
      depends = grown;
      depends_size = s->value_count + 1;
    }
    if (!ssa_jam_loop(s, order, n, i, stamp, i + 1, work, depends)) continue;
    changed = true;
    if (s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: unrolled and jammed a loop nest by 2\n", s->f->name);
  }
done:
  return changed;
}
/* Keeps the loop's wide constants (those no instruction takes as a 32-bit
   immediate) in registers instead of rebuilding each with a MOVABS at every
   use. Loop-invariant code motion then takes them to the preheader, and the
   allocator spills constants first: one left without a register is
   rematerialized at its uses again, as before. Copies with identical bits
   meet in the preheader and ordinary CSE merges them. */
static bool ssa_remat_sym(const Ssa *s, const SsaValue *v) {
  return !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32 &&
         v->op == SO_SYMBOL && v->aux2 != SYM_TLS && !v->retain_constant;
}
static bool ssa_retain_loop_constant(Ssa *s, const uint32_t *order, uint32_t n,
                                     const uint32_t *stamp, uint32_t mark) {
  bool any = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (stamp[order[i]] != mark || block->cold) continue;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = *ssa_slots[j];
        if (op < 0) continue;
        SsaValue *v = &s->values[op];
        if (v->retain_constant) continue;
        if (v->op == SO_CONST && v->cls == SC_INT &&
            (v->aux < INT32_MIN || v->aux > INT32_MAX)) {
          for (uint32_t other = 0; other < s->value_count; ++other) {
            SsaValue *w = &s->values[other];
            if (w->op == SO_CONST && w->cls == SC_INT && w->aux == v->aux) w->retain_constant = true;
          }
          any = true;
        } else if (v->op == SO_SYMBOL && v->aux2 != SYM_TLS) {
          for (uint32_t other = 0; other < s->value_count; ++other) {
            SsaValue *w = &s->values[other];
            if (w->op == SO_SYMBOL && w->aux == v->aux && w->aux2 == v->aux2 && w->c == v->c) w->retain_constant = true;
          }
          any = true;
        }
      }
    }
  }
  return any;
}
/* Four-lane f32 loops, the loop vectorizer LLVM and GCC run at -O2/-O3.

   A counted loop `for i in a..b` whose body, after inlining and scalar
   replacement, only loads and stores f32 fields at [base + i*stride + k],
   does f32 arithmetic on them and adds results into running sums runs four
   iterations at a time first. Each lane computes exactly what its scalar
   iteration would; sums add the four lane results one by one in iteration
   order, so every float result matches the scalar loop bit for bit.

   Iterations touch disjoint elements of each array, so only different arrays
   can interfere. The vector part runs only when every stored array's range
   is disjoint from every other array's range, checked at run time as LLVM's
   loop versioning does; otherwise, and for the last few iterations, the
   original scalar loop runs, starting where the vector part stopped. */
enum { VP_LOAD = 1, VP_STORE, VP_STORE2, VP_STORE3, VP_BCAST, VP_CONST, VP_ADD, VP_SUB, VP_MUL, VP_DIV, VP_SUM, VP_LANES, VP_INDEX, VP_AND, VP_OR, VP_XOR, VP_MUL32, VP_SREM_C };
enum { VP_HEADER = 19, VP_WORDS = 6, VP_MAX_OPS = 64, VP_MAX_BASES = 4, VP_MAX_INPUTS = 8, VP_MAX_SUMS = 4,
       VP_TEMP = 14 /* xmm14 and xmm15 are the emitter's temporaries */ };
typedef struct { uint32_t op, dst, x, y, base, off; } VpOp;
typedef struct {
  Ssa *s;
  bool *in_loop;
  int32_t index, map_count;
  int32_t bases[VP_MAX_BASES]; uint32_t strides[VP_MAX_BASES], scales[VP_MAX_BASES], base_count;
  uint64_t step; /* the address index's increment; element stride = step * address scale */
  /* f32 lanes (4 per vector) or f64 lanes (2): every float in the loop. */
  uint8_t cls; uint32_t bytes;
  bool integer; /* i32/u32 lanes: wrapping, so only low 32 bits matter */
  bool avx2;    /* x86-64 AVX2: 256-bit YMM lanes (32 / bytes) */
  bool u27_guard; /* 64-bit int: guard all loads in [0, 2^27) for exact 32-bit mul/rem & no overflow */
  uint64_t max_val[VP_MAX_OPS]; /* upper bound under u27_guard */
  /* The loop counter the test reads, and an address index stepping with it
     when strength reduction made one. */
  int32_t primary, second; uint64_t primary_step, second_step;
  /* Or an address index computed in the body as the counter times a
     constant, when the addressing mode cannot scale by the stride. */
  int32_t derived; uint64_t factor;
  int32_t inputs[VP_MAX_INPUTS]; uint32_t input_count;
  int32_t sums[VP_MAX_SUMS], sum_next[VP_MAX_SUMS]; uint32_t sum_count;
  /* Index checks against invariant lengths: the vector part runs only when
     its last index passes them all, so no check fails inside it. */
  int32_t lengths[VP_MAX_BASES]; uint32_t length_count;
  VpOp ops[VP_MAX_OPS]; uint32_t op_count;
  int32_t *map; /* SSA value -> op index + 1 */
  /* Field values known in this iteration: loaded or stored. Arrays are
     disjoint in the vector part, so only a store to the same array changes
     them. */
  struct { uint32_t base, off; int32_t op; } known[32]; uint32_t known_count;
} Vp;
static bool vp_invariant(Vp *p, int32_t id) {
  return id >= 0 && !p->in_loop[p->s->values[id].block];
}
static int32_t vp_push(Vp *p, VpOp op) {
  if (p->op_count == VP_MAX_OPS) return -1;
  p->ops[p->op_count] = op;
  return (int32_t)p->op_count++;
}
static int32_t vp_const_u64(Vp *p, uint64_t val) {
  uint32_t hi = (uint32_t)(val >> 32), lo = (uint32_t)val;
  for (uint32_t i = 0; i < p->op_count; ++i)
    if (p->ops[i].op == VP_CONST && p->ops[i].y == UINT32_MAX && p->ops[i].base == hi && p->ops[i].off == lo)
      return (int32_t)i;
  int32_t op = vp_push(p, (VpOp){VP_CONST, 0, 0, UINT32_MAX, hi, lo});
  if (op >= 0) p->max_val[op] = val <= UINT64_C(0x7fffffff) ? val : UINT64_MAX;
  return op;
}
/* The op computing SSA value id: a body value, an invariant f32 broadcast or
   an f32 constant. */
static int32_t vp_operand(Vp *p, int32_t id) {
  if (id < 0) return -1;
  if (p->map[id]) return p->map[id] - 1;
  SsaValue *v = &p->s->values[id];
  if (v->cls != p->cls || (v->op != SO_CONST && !vp_invariant(p, id))) return -1;
  if (p->integer && v->op == SO_CONST) {
    uint64_t val = (uint64_t)v->aux;
    int32_t op = p->bytes == 8 ? vp_const_u64(p, val)
                               : vp_push(p, (VpOp){VP_CONST, 0, 0, (uint32_t)id, 0, (uint32_t)v->aux});
    if (op >= 0) {
      p->max_val[op] = val <= UINT64_C(0x7fffffff) ? val : UINT64_MAX;
      p->map[id] = op + 1;
    }
    return op;
  }
  int32_t op;
  if (v->op == SO_CONST) op = vp_push(p, (VpOp){VP_CONST, 0, 0, (uint32_t)id, 0, (uint32_t)v->aux});
  else {
    if (p->input_count == VP_MAX_INPUTS) return -1;
    p->inputs[p->input_count] = id;
    op = vp_push(p, (VpOp){VP_BCAST, 0, 0, 0, p->input_count++, 0});
  }
  if (op >= 0) {
    p->max_val[op] = UINT64_MAX;
    p->map[id] = op + 1;
  }
  return op;
}
static int32_t vp_base(Vp *p, const SsaValue *v) {
  uint64_t stride = p->step * v->scale;
  if (!vp_invariant(p, v->a) || v->b != p->index ||
      (stride != p->bytes && stride != 2 * p->bytes && stride != 3 * p->bytes) ||
      v->aux < 0 || (uint64_t)v->aux >= stride || v->aux % p->bytes ||
      (p->integer ? (v->aux2 & ~(int64_t)0x100) != SSA_MEM(8 * p->bytes, 0, 0) : v->aux2 != SSA_MEM(8 * p->bytes, 0, 1))) return -1;
  for (uint32_t k = 0; k < p->base_count; ++k)
    if (p->bases[k] == v->a) return p->strides[k] == stride && p->scales[k] == v->scale ? (int32_t)k : -1;
  if (p->base_count == VP_MAX_BASES) return -1;
  p->bases[p->base_count] = v->a; p->strides[p->base_count] = (uint32_t)stride; p->scales[p->base_count] = v->scale;
  return (int32_t)p->base_count++;
}
static int32_t vp_known(Vp *p, uint32_t base, uint32_t off) {
  for (uint32_t k = 0; k < p->known_count; ++k)
    if (p->known[k].base == base && p->known[k].off == off) return p->known[k].op;
  return -1;
}
static void vp_learn(Vp *p, uint32_t base, uint32_t off, int32_t op) {
  for (uint32_t k = 0; k < p->known_count; ++k)
    if (p->known[k].base == base && p->known[k].off == off) { p->known[k].op = op; return; }
  if (p->known_count < 32) { p->known[p->known_count].base = base; p->known[p->known_count].off = off; p->known[p->known_count++].op = op; }
}
/* Exact unsigned magic `(v * m) >> (32 + sh) == v / d` for all 0 <= v <= 0x7fffffff.
   Succeeds for every non-power-of-2 d in [2, 2^30) because error < d < 2^(sh+1)
   gives error * 2^31 < 2^(32 + sh). */
static bool vp_magic31(uint64_t d, uint64_t *m, unsigned *shift) {
  if (d < 2 || d >= (UINT64_C(1) << 30)) return false;
  for (unsigned sh = 0; sh < 32; ++sh) {
    uint64_t power = UINT64_C(1) << (32 + sh);
    uint64_t magic = (power + d - 1) / d;
    if (magic >= (UINT64_C(1) << 32)) return false;
    uint64_t error = magic * d - power;
    if (error * UINT64_C(0x7fffffff) < power) { *m = magic; *shift = sh; return true; }
  }
  return false;
}
/* Match signed `x % d` lowered by ssa_divisions (d in [2, 2^30), non-power-of-2)
   so AVX2 64-bit integer vectorization can evaluate 4 lanes via vpmuludq. */
static bool vp_match_srem_const(Ssa *s, const bool *in_loop, int32_t sub_id,
                                int32_t *x_out, uint64_t *d_out,
                                int32_t inter[6], unsigned *inter_count) {
  SsaValue *sub = &s->values[sub_id];
  if (sub->op != SO_SUB || sub->a < 0 || sub->b < 0 || sub->cls != SC_INT) return false;
  int32_t x = sub->a, prod_id = sub->b;
  SsaValue *prod = &s->values[prod_id];
  if (prod->op != SO_MUL || !in_loop[prod->block]) return false;
  uint64_t d = 0;
  int32_t q_id = -1;
  if (ssa_is_const(s, prod->b, &d)) q_id = prod->a;
  else if (ssa_is_const(s, prod->a, &d)) q_id = prod->b;
  else return false;
  if (d < 2 || d >= (UINT64_C(1) << 30) || !(d & (d - 1)) || q_id < 0) return false;
  uint64_t m32 = 0; unsigned sh32 = 0;
  if (!vp_magic31(d, &m32, &sh32)) return false;

  /* Recompute ssa_divisions' exact signed magic to guarantee zero false matches. */
  unsigned log = 63 - (unsigned)__builtin_clzll(d);
  uint64_t r, m = ssa_divide_wide(UINT64_C(1) << (log - 1), d, &r), e = d - r;
  bool expect_add = e >= (UINT64_C(1) << log);
  unsigned expect_shift = log - 1;
  if (expect_add) { uint64_t twice = r + r; m += m; if (twice >= d || twice < r) m += 1; expect_shift = log; }
  uint64_t expect_m = m + 1;

  SsaValue *qv = &s->values[q_id];
  if (qv->op != SO_ADD || !in_loop[qv->block] || qv->a < 0 || qv->b < 0) return false;
  int32_t sh_id = qv->a, neg_id = qv->b;
  SsaValue *nv = &s->values[neg_id];
  uint64_t c63 = 0;
  if (nv->op != SO_SHR || nv->a != sh_id || !ssa_is_const(s, nv->b, &c63) || c63 != 63) {
    sh_id = qv->b; neg_id = qv->a; nv = &s->values[neg_id];
    if (nv->op != SO_SHR || nv->a != sh_id || !ssa_is_const(s, nv->b, &c63) || c63 != 63) return false;
  }
  if (!in_loop[nv->block] || !in_loop[s->values[sh_id].block]) return false;

  unsigned ic = 0;
  inter[ic++] = prod_id;
  inter[ic++] = q_id;
  inter[ic++] = neg_id;
  int32_t t_id = sh_id;
  if (expect_shift) {
    SsaValue *sv = &s->values[sh_id];
    uint64_t shc = 0;
    if (sv->op != SO_SAR || !ssa_is_const(s, sv->b, &shc) || shc != expect_shift) return false;
    inter[ic++] = sh_id;
    t_id = sv->a;
  }
  if (t_id < 0 || !in_loop[s->values[t_id].block]) return false;
  int32_t mulh_id = t_id;
  if (expect_add) {
    SsaValue *tv = &s->values[t_id];
    if (tv->op != SO_ADD || tv->a < 0 || tv->b < 0) return false;
    inter[ic++] = t_id;
    if (tv->b == x) mulh_id = tv->a;
    else if (tv->a == x) mulh_id = tv->b;
    else return false;
  }
  if (mulh_id < 0 || !in_loop[s->values[mulh_id].block]) return false;
  SsaValue *mv = &s->values[mulh_id];
  uint64_t mc = 0;
  if (mv->op != SO_MULH || !mv->aux2 || mv->a != x || !ssa_is_const(s, mv->b, &mc) || mc != expect_m) return false;
  inter[ic++] = mulh_id;
  *x_out = x; *d_out = d; *inter_count = ic;
  return true;
}
static bool vp_body(Vp *p, const uint32_t *body, uint32_t body_count, int32_t step) {
  Ssa *s = p->s;
  /* Pre-detect signed `x % const` expansions in 64-bit AVX2 integer loops. */
  uint8_t *rem_skip = NULL;
  int32_t rem_x[16]; uint64_t rem_d[16]; int32_t rem_sub[16]; unsigned rem_count = 0;
  bool allow_avx2_i64 = p->integer && p->bytes == 8 && s->ctx->avx2 && !s->ctx->a64 && !s->ctx->rv64;
  if (allow_avx2_i64) {
    for (uint32_t b = 0; b < body_count; ++b) {
      SsaBlock *block = &s->blocks[body[b]];
      for (uint32_t k = 0; k < block->values.count && rem_count < 16; ++k) {
        int32_t id = (int32_t)block->values.items[k];
        if (s->values[id].dead || s->values[id].op != SO_SUB) continue;
        int32_t x_id = -1, inter[6]; uint64_t d = 0; unsigned ic = 0;
        if (!vp_match_srem_const(s, p->in_loop, id, &x_id, &d, inter, &ic)) continue;
        /* Verify none of the intermediates escape outside this rem sequence. */
        bool clean = true;
        for (uint32_t bi = 0; bi < s->block_count && clean; ++bi) {
          SsaBlock *ub = &s->blocks[bi];
          for (uint32_t ui = 0; ui < ub->values.count && clean; ++ui) {
            int32_t uid = (int32_t)ub->values.items[ui];
            if (s->values[uid].dead || uid == id) continue;
            bool internal = false;
            for (unsigned j = 0; j < ic; ++j) if (inter[j] == uid) internal = true;
            if (internal) continue;
            uint32_t oc = ssa_operands(s, (uint32_t)uid, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t o = 0; o < oc; ++o)
              for (unsigned j = 0; j < ic; ++j)
                if (*ssa_slots[o] == inter[j]) clean = false;
          }
          int32_t ctrls[4] = {ub->control, ub->control2, ub->control3, ub->control4};
          for (unsigned c = 0; c < 4 && clean; ++c)
            for (unsigned j = 0; j < ic; ++j)
              if (ctrls[c] == inter[j]) clean = false;
        }
        if (!clean) continue;
        if (!rem_skip) {
          rem_skip = ssa_temp_zero(s, (size_t)(s->value_count ? s->value_count : 1));
          if (!rem_skip) return false;
        }
        for (unsigned j = 0; j < ic; ++j) rem_skip[inter[j]] = 1;
        rem_sub[rem_count] = id; rem_x[rem_count] = x_id; rem_d[rem_count] = d;
        ++rem_count;
      }
    }
  }
  bool seen_store = false;
  for (uint32_t b = 0; b < body_count; ++b) {
    SsaBlock *block = &s->blocks[body[b]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      int32_t id = (int32_t)block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->dead || id == step || id == p->derived || (p->second >= 0 && s->values[id].op == SO_ADD &&
                                     (s->values[id].a == p->primary || s->values[id].a == p->second))) continue;
      if (rem_skip && rem_skip[id]) continue;
      if (v->op == SO_CONST) {
        if (v->cls == p->cls && !p->integer) { int32_t op = vp_operand(p, id); if (op < 0) return false; }
        continue; /* integer constants serve the step */
      }
      if (v->op == SO_CHECK && v->a == p->primary && v->cond == CC_B && p->primary_step == 1 && vp_invariant(p, v->b)) {
        uint32_t k = 0;
        while (k < p->length_count && p->lengths[k] != v->b) ++k;
        if (k == p->length_count) {
          if (k == VP_MAX_BASES) return false;
          p->lengths[p->length_count++] = v->b;
        }
        continue;
      }
      if (v->op == SO_LOAD) {
        if (seen_store && p->u27_guard) return false;
        int32_t base = vp_base(p, v);
        if (base < 0) return false;
        uint32_t stride = p->strides[base], off = (uint32_t)v->aux;
        int32_t op = vp_known(p, (uint32_t)base, off);
        if (op < 0) {
          /* All fields of a stride-8 or stride-12 element come from the
             same loads, so they are loaded together, in field order. */
          for (uint32_t f = 0; f < stride / p->bytes && (stride > p->bytes || !f); ++f) {
            uint32_t at = stride == p->bytes ? off : p->bytes * f;
            if (vp_known(p, (uint32_t)base, at) >= 0) continue;
            int32_t field = vp_push(p, (VpOp){VP_LOAD, 0, 0, 0, (uint32_t)base, at});
            if (field < 0) return false;
            p->max_val[field] = (UINT64_C(1) << 27) - 1;
            vp_learn(p, (uint32_t)base, at, field);
          }
          op = vp_known(p, (uint32_t)base, off);
          if (op < 0) return false;
        }
        p->map[id] = op + 1;
        continue;
      }
      if (v->op == SO_STORE) {
        seen_store = true;
        int32_t base = vp_base(p, v), x = vp_operand(p, v->c);
        if (base < 0 || x < 0 || vp_push(p, (VpOp){VP_STORE, 0, (uint32_t)x, 0, (uint32_t)base, (uint32_t)v->aux}) < 0) return false;
        /* A store changes only its own field of this element. */
        vp_learn(p, (uint32_t)base, (uint32_t)v->aux, x);
        continue;
      }
      if ((v->op == SO_FADD || v->op == SO_FSUB) && v->cls == p->cls) {
        int32_t sum = -1;
        for (uint32_t r = 0; r < p->sum_count; ++r)
          if (p->sum_next[r] == id) sum = (int32_t)r;
        if (sum >= 0) {
          int32_t term = v->a == p->sums[sum] ? v->b : v->op == SO_FADD && v->b == p->sums[sum] ? v->a : -1;
          int32_t x = vp_operand(p, term);
          if (x < 0 || vp_push(p, (VpOp){VP_SUM, 0, (uint32_t)x, 0, (uint32_t)sum, v->op == SO_FSUB}) < 0) return false;
          continue;
        }
      }
      if (v->op == SO_ITOF && v->cls == SC_F32 && p->cls == SC_F32 && v->a == p->primary && p->index == p->primary && p->primary_step == 1) {
        /* f32(i) for four lanes: i + {0, 1, 2, 3}, converted while i < 2^31
           so the conversion is exact and matches the scalar one. */
        int32_t lanes = -1;
        for (uint32_t j = 0; j < p->op_count; ++j) if (p->ops[j].op == VP_LANES) lanes = (int32_t)j;
        if (lanes < 0) lanes = vp_push(p, (VpOp){VP_LANES, 0, 0, 0, 0, 0});
        int32_t op = lanes < 0 ? -1 : vp_push(p, (VpOp){VP_INDEX, 0, (uint32_t)lanes, 0, 0, 0});
        if (op < 0) return false;
        p->map[id] = op + 1;
        continue;
      }
      if (p->integer && p->bytes == 8 && v->op == SO_EXT) return false;
      if (p->integer && v->op == SO_EXT && v->aux == 32 && v->cls == SC_INT) {
        /* Lanes hold the low 32 bits: extension changes nothing in them. */
        int32_t x = -1;
        for (uint32_t r = 0; r < p->sum_count; ++r) if (p->sum_next[r] == id) x = -2;
        if (x == -2) continue;
        x = vp_operand(p, v->a);
        if (x < 0) return false;
        p->map[id] = x + 1;
        continue;
      }
      if (p->integer && (v->op == SO_ADD || v->op == SO_SUB) && v->cls == SC_INT) {
        int32_t sum = -1;
        for (uint32_t r = 0; r < p->sum_count; ++r) {
          SsaValue *next = &s->values[p->sum_next[r]];
          if (p->sum_next[r] == id || (next->op == SO_EXT && next->a == id)) sum = (int32_t)r;
        }
        if (sum >= 0) {
          int32_t term = v->a == p->sums[sum] ? v->b : v->op == SO_ADD && v->b == p->sums[sum] ? v->a : -1;
          int32_t x = vp_operand(p, term);
          bool zero_extend = !s->values[p->sum_next[sum]].aux2;
          if (x < 0 || vp_push(p, (VpOp){VP_SUM, 0, (uint32_t)x, 0, (uint32_t)sum, (v->op == SO_SUB) | (uint32_t)zero_extend << 1}) < 0) return false;
          continue;
        }
      }
      if (p->integer) {
        /* Matched signed `x % const_d` in AVX2 64-bit integer loop. */
        if (rem_count) {
          unsigned rm = 0;
          while (rm < rem_count && rem_sub[rm] != id) ++rm;
          if (rm < rem_count) {
            int32_t x = vp_operand(p, rem_x[rm]);
            uint64_t d = rem_d[rm], m32 = 0; unsigned sh32 = 0;
            if (x < 0 || p->max_val[x] > UINT64_C(0x7fffffff) || !vp_magic31(d, &m32, &sh32)) return false;
            int32_t mc = vp_const_u64(p, m32), dc = vp_const_u64(p, d);
            int32_t op = mc < 0 || dc < 0 ? -1 : vp_push(p, (VpOp){VP_SREM_C, 0, (uint32_t)x, (uint32_t)mc, (uint32_t)dc, 32u + sh32});
            if (op < 0) return false;
            p->max_val[op] = d - 1;
            p->u27_guard = true;
            p->map[id] = op + 1;
            continue;
          }
        }
        if (allow_avx2_i64 && v->cls == SC_INT && (v->op == SO_ADDO || v->op == SO_MULO || v->op == SO_MUL)) {
          if ((v->op == SO_ADDO || v->op == SO_MULO) && !v->aux2) return false; /* signed checked only */
          int32_t x = vp_operand(p, v->a), y = vp_operand(p, v->b);
          if (x < 0 || y < 0) return false;
          uint64_t mx = p->max_val[x], my = p->max_val[y];
          if (mx > UINT64_C(0x7fffffff) || my > UINT64_C(0x7fffffff)) return false;
          uint64_t mres = 0;
          uint32_t ik = 0;
          if (v->op == SO_ADDO) {
            if (mx + my > UINT64_C(0x7fffffff)) return false;
            mres = mx + my; ik = VP_ADD;
          } else {
            if (my && mx > UINT64_C(0x7fffffff) / my) return false;
            mres = mx * my; ik = VP_MUL32;
          }
          int32_t op = vp_push(p, (VpOp){ik, 0, (uint32_t)x, (uint32_t)y, 0, 0});
          if (op < 0) return false;
          p->max_val[op] = mres;
          p->u27_guard = true;
          p->map[id] = op + 1;
          continue;
        }
        uint32_t ikind = v->cls != SC_INT ? 0 : v->op == SO_ADD ? VP_ADD : v->op == SO_SUB ? VP_SUB :
                         v->op == SO_MUL && p->bytes == 4 && (s->ctx->a64 || s->ctx->sse41) ? VP_MUL : v->op == SO_AND ? VP_AND :
                         v->op == SO_OR ? VP_OR : v->op == SO_XOR ? VP_XOR : 0;
        if (!ikind) return false;
        int32_t x = vp_operand(p, v->a), y = vp_operand(p, v->b);
        int32_t op = x < 0 || y < 0 ? -1 : vp_push(p, (VpOp){ikind, 0, (uint32_t)x, (uint32_t)y, 0, 0});
        if (op < 0) return false;
        if (ikind == VP_ADD && p->max_val[x] <= UINT64_C(0x7fffffff) && p->max_val[y] <= UINT64_C(0x7fffffff) &&
            p->max_val[x] + p->max_val[y] <= UINT64_C(0x7fffffff))
          p->max_val[op] = p->max_val[x] + p->max_val[y];
        else
          p->max_val[op] = UINT64_MAX;
        p->map[id] = op + 1;
        continue;
      }
      uint32_t kind = v->cls != p->cls ? 0 : v->op == SO_FADD ? VP_ADD : v->op == SO_FSUB ? VP_SUB :
                      v->op == SO_FMUL ? VP_MUL : v->op == SO_FDIV ? VP_DIV : 0;
      if (!kind) return false;
      int32_t x = vp_operand(p, v->a), y = vp_operand(p, v->b);
      int32_t op = x < 0 || y < 0 ? -1 : vp_push(p, (VpOp){kind, 0, (uint32_t)x, (uint32_t)y, 0, 0});
      if (op < 0) return false;
      p->map[id] = op + 1;
    }
  }
  return true;
}
/* Stride-8 stores interleave both fields at once: each field-0 store meets
   the field-1 store of the same array with no access to it between. Stride
   12 stores all three fields in one group the same way. */
static bool vp_group_stores(Vp *p) {
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *a = &p->ops[i];
    if (a->op != VP_STORE || p->strides[a->base] != 3 * p->bytes) continue;
    uint32_t field[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX}, at[3] = {0}, j = i;
    unsigned seen = 0;
    for (; j < p->op_count && seen < 3; ++j) {
      VpOp *b = &p->ops[j];
      if (b->op == VP_LOAD && b->base == a->base) return false;
      if (b->op != VP_STORE || b->base != a->base) continue;
      uint32_t f = b->off / p->bytes;
      if (field[f] != UINT32_MAX) return false;
      field[f] = b->x; at[f] = j; ++seen;
    }
    if (seen != 3) return false;
    uint32_t end = at[0] > at[1] ? at[0] : at[1];
    if (at[2] > end) end = at[2];
    for (unsigned f = 0; f < 3; ++f) if (at[f] != end) p->ops[at[f]].op = 0;
    p->ops[end] = (VpOp){VP_STORE3, 0, field[0], field[1], a->base, field[2]};
  }
  return true;
}
static bool vp_pair_stores(Vp *p) {
  if (!vp_group_stores(p)) return false;
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *a = &p->ops[i];
    if (a->op != VP_STORE || p->strides[a->base] != 2 * p->bytes) continue;
    uint32_t j = i + 1;
    for (; j < p->op_count; ++j) {
      VpOp *b = &p->ops[j];
      if ((b->op == VP_LOAD || b->op == VP_STORE) && b->base == a->base) break;
    }
    if (j == p->op_count || p->ops[j].op != VP_STORE || p->ops[j].off == a->off) return false;
    VpOp *b = &p->ops[j];
    uint32_t first = a->off ? b->x : a->x, second = a->off ? a->x : b->x;
    *b = (VpOp){VP_STORE2, 0, first, second, a->base, 0};
    a->op = 0;
  }
  return true;
}
/* Registers xmm0-13: constants, broadcasts and sums for the whole loop, the
   rest freed after their last use. */
static bool vp_registers(Vp *p) {
  uint32_t last[VP_MAX_OPS] = {0};
  bool needed[VP_MAX_OPS] = {0};
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *o = &p->ops[i];
    bool two = (o->op >= VP_ADD && o->op <= VP_DIV) || (o->op >= VP_AND && o->op <= VP_XOR) || o->op == VP_MUL32;
    if (o->op == VP_STORE || o->op == VP_STORE2 || o->op == VP_STORE3 || o->op == VP_SUM || o->op == VP_SREM_C || two) needed[o->x] = true;
    if (o->op == VP_STORE2 || o->op == VP_STORE3 || o->op == VP_SREM_C || two) needed[o->y] = true;
    if (o->op == VP_STORE3) needed[o->off] = true;
    if (o->op == VP_SREM_C) needed[o->base] = true;
  }
  /* A three-field group loads together, so its unused fields stay. */
  for (uint32_t i = 0; i < p->op_count; ++i)
    if (p->ops[i].op == VP_LOAD && !needed[i] && p->strides[p->ops[i].base] != 3 * p->bytes) p->ops[i].op = 0;
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *o = &p->ops[i];
    if (!o->op) continue;
    bool two = (o->op >= VP_ADD && o->op <= VP_DIV) || (o->op >= VP_AND && o->op <= VP_XOR) || o->op == VP_MUL32;
    if (o->op == VP_STORE || o->op == VP_STORE2 || o->op == VP_STORE3 || o->op == VP_SUM || o->op == VP_SREM_C || two) last[o->x] = i;
    if (o->op == VP_STORE2 || o->op == VP_STORE3 || o->op == VP_SREM_C || two) last[o->y] = i;
    if (o->op == VP_STORE3) last[o->off] = i;
    if (o->op == VP_SREM_C) last[o->base] = i;
  }
  bool used[VP_TEMP] = {0};
  uint32_t sum_regs[VP_MAX_SUMS];
  for (uint32_t r = 0; r < p->sum_count; ++r) {
    uint32_t reg = 0;
    while (reg < VP_TEMP && used[reg]) ++reg;
    if (reg == VP_TEMP) return false;
    used[reg] = true; sum_regs[r] = reg;
  }
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *o = &p->ops[i];
    if (o->op != VP_CONST && o->op != VP_BCAST && o->op != VP_LANES) continue;
    uint32_t reg = 0;
    while (reg < VP_TEMP && used[reg]) ++reg;
    if (reg == VP_TEMP) return false;
    used[reg] = true; o->dst = reg;
  }
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *o = &p->ops[i];
    if (!o->op || o->op == VP_CONST || o->op == VP_BCAST || o->op == VP_LANES) continue;
    if (o->op == VP_SUM) { o->dst = sum_regs[o->base]; }
    bool two = (o->op >= VP_ADD && o->op <= VP_DIV) || (o->op >= VP_AND && o->op <= VP_XOR) || o->op == VP_MUL32;
    uint32_t prefer = UINT32_MAX, avoid = UINT32_MAX;
    if (o->op == VP_STORE || o->op == VP_STORE2 || o->op == VP_STORE3 || o->op == VP_SUM || o->op == VP_SREM_C || two) {
      VpOp *x = &p->ops[o->x];
      if (last[o->x] == i && x->op != VP_CONST && x->op != VP_BCAST) { used[x->dst] = false; prefer = x->dst; }
    }
    if (o->op == VP_STORE2 || o->op == VP_STORE3 || two) {
      VpOp *y = &p->ops[o->y];
      avoid = y->dst;
      if (last[o->y] == i && o->y != o->x && y->op != VP_CONST && y->op != VP_BCAST) used[y->dst] = false;
    }
    if (o->op == VP_STORE3) {
      VpOp *z = &p->ops[o->off];
      if (last[o->off] == i && o->off != o->x && o->off != o->y && z->op != VP_CONST && z->op != VP_BCAST) used[z->dst] = false;
    }
    if (o->op == VP_LOAD || o->op == VP_INDEX || o->op == VP_SREM_C || two) {
      uint32_t reg = prefer != UINT32_MAX && !used[prefer] ? prefer : 0;
      if (reg != prefer) while (reg < VP_TEMP && (used[reg] || reg == avoid)) ++reg;
      if (reg == VP_TEMP) return false;
      used[reg] = true; o->dst = reg;
    }
  }
  return true;
}
static bool ssa_vloops(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->no_float) return false; /* SIMD lowering */
  BackendContext *ctx = s->ctx;
  if (!ctx->vectorize || ctx->rv64 || ctx->rv32 || ctx->t32 || ctx->win64) return false;
  bool changed = false;
  bool *in_loop = ssa_temp_zero(s, (size_t)(s->block_count + n + 1) * (sizeof(bool)));
  int32_t *map = ssa_temp_zero(s, (size_t)(s->value_count ? s->value_count : 1) * (sizeof(int32_t)));
  uint32_t *body = ssa_temp(s, (s->block_count ? s->block_count : 1) * sizeof(uint32_t));
  if (!in_loop || !map || !body) { ssa_out_of_memory(s); return false; }
  uint32_t value_limit = s->value_count;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t h = order[i];
    SsaBlock *head = &s->blocks[h];
    if (head->kind != SB_IF || head->preds.count != 2 || head->control < 0) continue;
    SsaValue *test = &s->values[head->control];
    if (test->op != SO_CMP || test->cond != CC_AE || test->a < 0 || s->values[test->a].op != SO_PHI ||
        s->values[test->a].block != h) continue;
    /* The body: single-entry plain blocks from the stay edge back to the head. */
    uint32_t body_count = 0, at = head->succ[1], latch = UINT32_MAX;
    bool shape = true;
    while (shape) {
      SsaBlock *b = &s->blocks[at];
      if (b->kind != SB_PLAIN || b->preds.count != 1 || body_count == s->block_count) { shape = false; break; }
      body[body_count++] = at;
      if (b->succ[0] == h) { latch = at; break; }
      at = b->succ[0];
    }
    if (!shape || latch == UINT32_MAX) continue;
    uint32_t outside = head->preds.items[0] == latch ? 1 : 0, inside = 1 - outside;
    if (head->preds.items[inside] != latch) continue;
    uint32_t pre = head->preds.items[outside];
    SsaBlock *preheader = &s->blocks[pre];
    if (preheader->kind != SB_PLAIN && preheader->kind != SB_IF) continue;
    if (preheader->kind == SB_PLAIN && preheader->succ[0] != h) continue;
    if (preheader->kind == SB_IF && preheader->succ[0] != h && preheader->succ[1] != h) continue;
    memset(in_loop, 0, s->block_count * sizeof(bool));
    in_loop[h] = true;
    for (uint32_t b = 0; b < body_count; ++b) in_loop[body[b]] = true;
    Vp p = {.s = s, .in_loop = in_loop, .index = test->a, .primary = test->a, .second = -1, .derived = -1, .map = map};
    if (!vp_invariant(&p, test->b)) continue;
    /* Phis: the index stepping by one, and sums. */
    int32_t step = -1, second_step = -1;
    bool ok = true;
    for (uint32_t k = 0; k < head->values.count && ok; ++k) {
      int32_t id = (int32_t)head->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->dead || id == head->control) continue;
      if (v->op != SO_PHI || v->count != 2) { ok = false; break; }
      int32_t next = (int32_t)s->lists[v->list + inside];
      SsaValue *w = &s->values[next];
      uint64_t by = 0;
      bool counter = v->cls == SC_INT && w->op == SO_ADD && w->a == id && ssa_is_const(s, w->b, &by) &&
                     by >= 1 && by <= 24 && in_loop[w->block]; /* lanes * step fits an imm8 */
      if (id == p.primary) {
        ok = counter;
        p.primary_step = by;
        step = next;
      } else if (counter && p.second < 0) {
        p.second = id; p.second_step = by; second_step = next;
      } else if ((v->cls == SC_F32 || v->cls == SC_F64) && p.sum_count < VP_MAX_SUMS && (w->op == SO_FADD || w->op == SO_FSUB) && in_loop[w->block]) {
        p.sums[p.sum_count] = id; p.sum_next[p.sum_count++] = next;
      } else if (v->cls == SC_INT && p.sum_count < VP_MAX_SUMS && w->op == SO_EXT && w->aux == 32 && in_loop[w->block] &&
                 w->a >= 0 && (s->values[w->a].op == SO_ADD || s->values[w->a].op == SO_SUB) &&
                 (s->values[w->a].a == id || s->values[w->a].b == id)) {
        /* A wrapping 32-bit sum: any order gives the same bits. */
        p.sums[p.sum_count] = id; p.sum_next[p.sum_count++] = next;
      } else ok = false;
    }
    if (!ok || step < 0) continue;
    /* Memory goes through one of the two counters. */
    p.index = -1;
    for (uint32_t b = 0; b < body_count && ok; ++b) {
      SsaBlock *block = &s->blocks[body[b]];
      for (uint32_t k = 0; k < block->values.count && ok; ++k) {
        SsaValue *v = &s->values[block->values.items[k]];
        if (v->dead || (v->op != SO_LOAD && v->op != SO_STORE)) continue;
        if (p.index < 0) {
          p.index = v->b;
          SsaValue *d = v->b >= 0 ? &s->values[v->b] : NULL;
          uint64_t c = 0;
          if (d && in_loop[d->block] && d->a == p.primary && ssa_is_const(s, d->b, &c) &&
              ((d->op == SO_SHL && c < 6) || (d->op == SO_MUL && c >= 1 && c <= 32))) {
            p.derived = v->b; p.factor = d->op == SO_SHL ? UINT64_C(1) << c : c;
          }
        }
        ok = v->b == p.index && (v->b == p.primary || v->b == p.second || v->b == p.derived);
      }
    }
    if (!ok || p.index < 0) continue;
    p.step = p.index == p.primary ? p.primary_step : p.index == p.derived ? p.primary_step * p.factor : p.second_step;
    if (p.step > 24) continue;
    /* The lane type: the first memory access's. */
    p.cls = SC_NONE;
    bool wide_int = false;
    for (uint32_t b = 0; b < body_count && p.cls == SC_NONE; ++b) {
      SsaBlock *block = &s->blocks[body[b]];
      for (uint32_t k = 0; k < block->values.count; ++k) {
        SsaValue *v = &s->values[block->values.items[k]];
        if (v->dead || (v->op != SO_LOAD && v->op != SO_STORE)) continue;
        if (v->aux2 == SSA_MEM(32, 0, 1)) p.cls = SC_F32;
        else if (v->aux2 == SSA_MEM(64, 0, 1)) p.cls = SC_F64;
        else if ((v->aux2 & ~(int64_t)0x100) == SSA_MEM(32, 0, 0)) p.cls = SC_INT;
        else if ((v->aux2 & ~(int64_t)0x100) == SSA_MEM(64, 0, 0)) { p.cls = SC_INT; wide_int = true; }
        break;
      }
    }
    if (p.cls == SC_NONE) continue;
    /* 64-bit integer lanes (two per vector) add, subtract and combine bits;
       they keep no sums, which the 32-bit lanes' widening covers. */
    p.bytes = p.cls == SC_F64 || wide_int ? 8 : 4;
    if (wide_int && p.sum_count) continue;
    p.integer = p.cls == SC_INT;
    for (uint32_t r = 0; r < p.sum_count; ++r) ok &= s->values[p.sums[r]].cls == p.cls;
    if (!ok) continue;
    for (uint32_t j = 0; j < value_limit; ++j) map[j] = 0;
    if (!vp_body(&p, body, body_count, p.index == p.second ? second_step : step) || !vp_pair_stores(&p)) continue;
    /* The index feeds only addresses, its step and the test; a sum feeds only
       its own addition. */
    for (uint32_t b = 0; b < body_count && ok; ++b) {
      SsaBlock *block = &s->blocks[body[b]];
      for (uint32_t k = 0; k < block->values.count && ok; ++k) {
        SsaValue *v = &s->values[block->values.items[k]];
        if (v->dead) continue;
        int32_t operands[3] = {v->a, v->b, v->c};
        for (unsigned j = 0; j < 3; ++j) {
          if (operands[j] < 0) continue;
          int32_t self = (int32_t)block->values.items[k];
          bool address = j == 1 && (v->op == SO_LOAD || v->op == SO_STORE) && operands[j] == p.index;
          if (operands[j] == p.primary && !address && !(j == 0 && (v->op == SO_CHECK || v->op == SO_ITOF)) &&
              self != step && self != p.derived) ok = false;
          if (p.second >= 0 && operands[j] == p.second && !address && self != second_step) ok = false;
          for (uint32_t r = 0; r < p.sum_count; ++r)
            if (operands[j] == p.sums[r] && self != p.sum_next[r] && self != s->values[p.sum_next[r]].a) ok = false;
        }
      }
    }
    bool any_work = false;
    for (uint32_t j = 0; j < p.op_count; ++j) any_work |= p.ops[j].op >= VP_ADD;
    /* The emitter loads a 12-byte element's three fields as one group. */
    for (uint32_t j = 0; j < p.op_count && ok; ++j) {
      VpOp *o = &p.ops[j];
      if (o->op != VP_LOAD || p.strides[o->base] != 3 * p.bytes) continue;
      ok = o->off == 0 && j + 2 < p.op_count && p.ops[j + 1].op == VP_LOAD && p.ops[j + 1].base == o->base &&
           p.ops[j + 1].off == p.bytes && p.ops[j + 2].op == VP_LOAD && p.ops[j + 2].base == o->base &&
           p.ops[j + 2].off == 2 * p.bytes;
      j += 2;
    }
    if (!ok || !any_work || !vp_registers(&p)) continue;
    /* Upgrade to 256-bit AVX2 on x86-64 when all strides are 1x or 2x element
       size, no float sums (exact scalar order), and no 4-lane VP_INDEX. */
    if (ctx->avx2 && !ctx->a64 && !ctx->rv64) {
      bool can_avx2 = (p.sum_count == 0 || p.integer);
      for (uint32_t k = 0; k < p.base_count && can_avx2; ++k)
        if (p.strides[k] != p.bytes && p.strides[k] != 2 * p.bytes) can_avx2 = false;
      for (uint32_t j = 0; j < p.op_count && can_avx2; ++j)
        if (p.ops[j].op == VP_INDEX || p.ops[j].op == VP_LANES || p.ops[j].op == VP_STORE3) can_avx2 = false;
      if (can_avx2) p.avx2 = true;
    }
    if (p.u27_guard && !p.avx2) continue;
    /* Frame: {i, end, bases, sums, inputs}; the vector part leaves i and the
       sums where the scalar loop resumes. */
    uint32_t sum_bytes = p.integer ? 8 : p.bytes;
    uint32_t sums_at = 24 + 8 * p.base_count, inputs_at = sums_at + sum_bytes * p.sum_count;
    uint32_t lengths_at = (inputs_at + p.bytes * p.input_count + 7) & ~7u;
    uint32_t size = lengths_at + 8 * p.length_count;
    /* Emitting below may move the value/block arrays: keep ids, not pointers. */
    int32_t bound = test->b;
    test = NULL;
    if (s->blocks[pre].kind != SB_PLAIN) {
      uint32_t new_pre = ssa_block(s);
      if (s->failed) break;
      SsaBlock *pb = &s->blocks[pre];
      if (pb->succ[0] == h) pb->succ[0] = new_pre;
      if (pb->succ[1] == h) pb->succ[1] = new_pre;
      ssa_push(s, &s->blocks[new_pre].preds, pre);
      s->blocks[new_pre].kind = SB_PLAIN;
      s->blocks[new_pre].succ[0] = h;
      s->blocks[new_pre].succ[1] = UINT32_MAX;
      s->blocks[new_pre].sealed = true;
      s->blocks[new_pre].loop_depth = s->blocks[h].loop_depth > 0 ? s->blocks[h].loop_depth - 1 : 0;
      s->blocks[h].preds.items[outside] = new_pre;
      pre = new_pre;
    }
    uint32_t saved = s->current;
    s->current = pre;
    int32_t frame = ssa_frame(s, ssa_reserve(s, size, 8));
    ssa_store(s, frame, -1, 1, 0, SSA_MEM(64, 0, 0), (int32_t)s->lists[s->values[p.primary].list + outside]);
    ssa_store(s, frame, -1, 1, 8, SSA_MEM(64, 0, 0), bound);
    int32_t address_start;
    if (p.index == p.derived)
      address_start = ssa_emit(s, SO_MUL, SC_INT, (int32_t)s->lists[s->values[p.primary].list + outside],
                               ssa_const(s, p.factor, SC_INT), -1, 0, 0);
    else address_start = (int32_t)s->lists[s->values[p.index].list + outside];
    ssa_store(s, frame, -1, 1, 16, SSA_MEM(64, 0, 0), address_start);
    for (uint32_t k = 0; k < p.base_count; ++k) ssa_store(s, frame, -1, 1, 24 + 8 * k, SSA_MEM(64, 0, 0), p.bases[k]);
    for (uint32_t r = 0; r < p.sum_count; ++r)
      ssa_store(s, frame, -1, 1, sums_at + sum_bytes * r, p.integer ? SSA_MEM(64, 0, 0) : SSA_MEM(8 * p.bytes, 0, 1),
                (int32_t)s->lists[s->values[p.sums[r]].list + outside]);
    for (uint32_t k = 0; k < p.input_count; ++k)
      ssa_store(s, frame, -1, 1, inputs_at + p.bytes * k, SSA_MEM(8 * p.bytes, 0, !p.integer), p.inputs[k]);
    for (uint32_t k = 0; k < p.length_count; ++k) ssa_store(s, frame, -1, 1, lengths_at + 8 * k, SSA_MEM(64, 0, 0), p.lengths[k]);
    uint32_t words[VP_HEADER + VP_WORDS * VP_MAX_OPS] = {p.base_count, p.sum_count, p.input_count, 0,
                                                         0, 0, 0, 0, sums_at, inputs_at, p.length_count, lengths_at,
                                                         0, 0, 0, 0, 0, 0, 0};
    uint32_t count = VP_HEADER;
    for (uint32_t k = 0; k < p.base_count; ++k) { words[4 + k] = p.strides[k]; words[12 + k] = p.scales[k]; }
    words[16] = (uint32_t)p.step; words[17] = (uint32_t)p.primary_step;
    words[18] = p.bytes | ((uint32_t)p.integer << 8) | ((uint32_t)p.avx2 << 9) | ((uint32_t)p.u27_guard << 10);
    for (uint32_t j = 0; j < p.op_count; ++j) {
      VpOp *o = &p.ops[j];
      if (!o->op) continue;
      uint32_t x = o->x, y = o->y;
      /* Operands as registers. */
      uint32_t xr = x < p.op_count ? p.ops[x].dst : 0, yr = y < p.op_count ? p.ops[y].dst : 0;
      uint32_t w[VP_WORDS] = {o->op, o->dst, xr, yr,
                              o->op == VP_SREM_C ? p.ops[o->base].dst : o->base,
                              o->op == VP_STORE3 ? p.ops[o->off].dst : o->off};
      if (o->op == VP_CONST) {
        w[4] = 0;
        if (o->y == UINT32_MAX) { w[3] = o->base; w[5] = o->off; }
        else { w[3] = (uint32_t)((uint64_t)s->values[o->y].aux >> 32); w[5] = (uint32_t)s->values[o->y].aux; }
      }
      memcpy(words + count, w, sizeof(w));
      count += VP_WORDS; ++words[3];
    }
    uint32_t list = ssa_list(s, (const int32_t *)words, count);
    int32_t loop = ssa_emit(s, SO_VLOOP, SC_NONE, frame, -1, -1, 0, 0);
    if (s->failed) break;
    s->values[loop].list = list; s->values[loop].count = count;
    int32_t resume = ssa_load(s, frame, -1, 1, 0, SSA_MEM(64, 0, 0));
    s->lists[s->values[p.primary].list + outside] = (uint32_t)resume;
    if (p.index != p.primary && p.index != p.derived) {
      int32_t address = ssa_load(s, frame, -1, 1, 16, SSA_MEM(64, 0, 0));
      s->lists[s->values[p.index].list + outside] = (uint32_t)address;
    }
    for (uint32_t r = 0; r < p.sum_count; ++r) {
      int32_t sum = ssa_load(s, frame, -1, 1, sums_at + sum_bytes * r, p.integer ? SSA_MEM(64, 0, 0) : SSA_MEM(8 * p.bytes, 0, 1));
      s->lists[s->values[p.sums[r]].list + outside] = (uint32_t)sum;
    }
    s->current = saved;
    changed = true;
    ++s->vectorized;
    if (ctx->optimization_remarks)
      fprintf(stderr, "remark: %s: vectorized %s%u loop (%u lanes%s, %u ops, %u arrays)\n", s->f->name,
              p.integer ? "i" : "f", 8 * p.bytes, (p.avx2 ? 32u : 16u) / p.bytes, p.avx2 ? " avx2" : "",
              words[3], p.base_count);
  }
  return changed;
}
/* Pairs of f32 lanes, a small SLP vectorizer in the manner of LLVM's: two
   adjacent f32 stores whose values come from the same operations on
   adjacent loads become one 8-byte store of lanewise operations, which use
   the low half of a float register. Each lane computes exactly what its
   scalar did, and a + b over the two products of a pair adds them in the
   source's order, so results match the scalar code bit for bit. */
typedef struct { int32_t x, y, v; uint32_t block, anchor; } SsaPairMemo;
typedef struct { int32_t id; uint32_t block, anchor; } SsaPairAdded;
typedef struct {
  Ssa *s; uint32_t block, at;
  SsaPairMemo memo[64]; uint32_t memo_count;
  SsaPairAdded *added; uint32_t added_count, added_capacity;
  unsigned gains;
} SsaPairs;
static uint32_t ssa_pairs_index(Ssa *s, uint32_t block, int32_t id) {
  SsaBlock *b = &s->blocks[block];
  for (uint32_t k = 0; k < b->values.count; ++k) if ((int32_t)b->values.items[k] == id) return k;
  return UINT32_MAX;
}
static int32_t ssa_pairs_add(SsaPairs *p, uint32_t block, uint32_t anchor, SsaOp op, uint8_t cls,
                             int32_t a, int32_t b, int64_t aux, int64_t aux2) {
  Ssa *s = p->s;
  int32_t id = ssa_value(s, block, op, cls, a, b, -1, aux, aux2);
  if (s->failed) return -1;
  p->added = ssa_grow_temp(s, p->added, &p->added_capacity, p->added_count + 1, sizeof(*p->added));
  if (s->failed) return -1;
  p->added[p->added_count++] = (SsaPairAdded){id, block, anchor};
  return id;
}
/* Whether a value exists before at: one of this block before it, or of a
   dominating block, as every operand reaching this block is. */
static bool ssa_pairs_before(SsaPairs *p, int32_t id) {
  Ssa *s = p->s;
  for (uint32_t j = 0; j < p->added_count; ++j)
    if (p->added[j].id == id)
      return !s->values[id].dead && (p->added[j].block != p->block || p->added[j].anchor <= p->at);
  if (s->values[id].block != p->block) return true;
  uint32_t k = ssa_pairs_index(s, p->block, id);
  return k != UINT32_MAX && k < p->at;
}
/* Whether nothing between loads x and y of one block writes memory they read. */
static bool ssa_pairs_loads(SsaPairs *p, int32_t x, int32_t y, uint32_t *block, uint32_t *anchor) {
  Ssa *s = p->s;
  uint32_t blk = s->values[x].block;
  if (s->values[y].block != blk) return false;
  uint32_t i = ssa_pairs_index(s, blk, x), j = ssa_pairs_index(s, blk, y);
  if (i == UINT32_MAX || j == UINT32_MAX) return false;
  if (blk == p->block && (i >= p->at || j >= p->at)) return false;
  SsaBlock *b = &s->blocks[blk];
  uint32_t low = i < j ? i : j, high = i < j ? j : i;
  for (uint32_t k = low + 1; k < high; ++k) {
    SsaValue *w = &s->values[b->values.items[k]];
    if (w->dead || !w->effect || w->op == SO_LOAD || w->op == SO_CHECK || w->op == SO_CHECK_SHL ||
        w->op == SO_ADDO || w->op == SO_SUBO || w->op == SO_MULO || w->op == SO_DIV || w->op == SO_REM) continue;
    return false;
  }
  *block = blk; *anchor = high;
  return true;
}
/* y reads the four bytes right after x's. */
static bool ssa_pairs_adjacent(Ssa *s, const SsaValue *x, const SsaValue *y) {
  SsaPlace a = ssa_place(s, x), b = ssa_place(s, y);
  return a.base == b.base && a.index == b.index && a.scale == b.scale && b.displacement == a.displacement + 4;
}
static int32_t ssa_pairs_pack(SsaPairs *p, int32_t x, int32_t y, unsigned depth, bool *free_pack) {
  Ssa *s = p->s;
  x = ssa_resolve(s, x); y = ssa_resolve(s, y);
  *free_pack = true;
  for (uint32_t i = 0; i < p->memo_count; ++i)
    if (p->memo[i].x == x && p->memo[i].y == y && (p->memo[i].block != p->block || p->memo[i].anchor <= p->at)) {
      *free_pack = s->values[p->memo[i].v].op != SO_VPACK;
      return p->memo[i].v;
    }
  SsaValue vx = s->values[x], vy = s->values[y];
  if (vx.cls != SC_F32 || vy.cls != SC_F32) return -1;
  int32_t v = -1;
  uint32_t blk = p->block, anchor = p->at;
  if (vx.op == SO_VLANE && vy.op == SO_VLANE && vx.a == vy.a && vx.aux == 0 && vy.aux == 1 &&
      ssa_pairs_before(p, vx.a)) v = vx.a;
  else if (x == y && vx.op == SO_CONST) {
    /* Beside the scalar constant, which hoisting may have moved out of a loop. */
    uint64_t bits = (uint64_t)vx.aux & 0xffffffffu;
    uint32_t k = ssa_pairs_index(s, vx.block, x);
    if (vx.block != p->block && k != UINT32_MAX) { blk = vx.block; anchor = k; }
    v = ssa_pairs_add(p, blk, anchor, SO_CONST, SC_F64, -1, -1, (int64_t)(bits | bits << 32), 0);
  } else if (vx.op == SO_LOAD && vy.op == SO_LOAD && vx.aux2 == SSA_MEM(32, 0, 1) && vy.aux2 == vx.aux2 &&
             ssa_pairs_adjacent(s, &vx, &vy) && ssa_pairs_loads(p, x, y, &blk, &anchor)) {
    SsaPlace at = ssa_place(s, &vx);
    v = ssa_pairs_add(p, blk, anchor, SO_LOAD, SC_F64, at.base, at.index, at.displacement, SSA_MEM(64, 0, 1));
    if (v >= 0) { s->values[v].scale = (uint8_t)at.scale; s->values[v].effect = true; ++p->gains; }
  } else if (vx.op == vy.op && (vx.op == SO_FADD || vx.op == SO_FSUB || vx.op == SO_FMUL) && depth < 8) {
    bool free_a, free_b;
    int32_t a = ssa_pairs_pack(p, vx.a, vy.a, depth + 1, &free_a);
    int32_t b = a >= 0 ? ssa_pairs_pack(p, vx.b, vy.b, depth + 1, &free_b) : -1;
    if (a >= 0 && b >= 0) {
      v = ssa_pairs_add(p, p->block, p->at, SO_VPAIR, SC_F64, a, b, vx.op == SO_FADD ? 0x58 : vx.op == SO_FSUB ? 0x5c : 0x59, 0);
      if (v >= 0) ++p->gains;
    }
  }
  if (v < 0 && ssa_pairs_before(p, x) && ssa_pairs_before(p, y)) {
    v = ssa_pairs_add(p, p->block, p->at, SO_VPACK, SC_F64, x, y, 0, 0);
    *free_pack = false;
    blk = p->block; anchor = p->at;
  }
  if (v >= 0 && p->memo_count < 64) p->memo[p->memo_count++] = (SsaPairMemo){x, y, v, blk, anchor};
  return v;
}
/* Whether a value of this block before at reads id. */
static bool ssa_pairs_read_before(SsaPairs *p, int32_t id) {
  Ssa *s = p->s;
  SsaBlock *b = &s->blocks[p->block];
  for (uint32_t k = 0; k < p->at; ++k) {
    uint32_t n = ssa_operands(s, b->values.items[k], ssa_slots, SSA_MAX_OPERANDS);
    for (uint32_t j = 0; j < n; ++j) if (ssa_resolve(s, *ssa_slots[j]) == id) return true;
  }
  return false;
}
static void ssa_pairs_undo(SsaPairs *p, uint32_t mark, uint32_t memo_mark, unsigned gains) {
  for (uint32_t j = mark; j < p->added_count; ++j) p->s->values[p->added[j].id].dead = true;
  p->added_count = mark; p->memo_count = memo_mark; p->gains = gains;
}
static bool ssa_pairs(Ssa *s, const uint32_t *order, uint32_t n) {
  unsigned stores = 0, sums = 0;
  SsaPairs p = {.s = s};
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t block_id = order[i];
    if (s->blocks[block_id].values.count > 512) continue;
    p.block = block_id; p.memo_count = 0;
    for (uint32_t k = 0; k + 1 < s->blocks[block_id].values.count && !s->failed; ++k) {
      SsaBlock *b = &s->blocks[block_id];
      int32_t first = (int32_t)b->values.items[k];
      SsaValue *s1 = &s->values[first];
      if (s1->dead || s1->op != SO_STORE || s1->aux2 != SSA_MEM(32, 0, 1)) continue;
      /* The partner store follows with only pure values between. */
      uint32_t m = k + 1;
      while (m < b->values.count && !s->values[b->values.items[m]].effect) ++m;
      if (m == b->values.count) continue;
      int32_t second = (int32_t)b->values.items[m];
      SsaValue *s2 = &s->values[second];
      if (s2->op != SO_STORE || s2->aux2 != s1->aux2) continue;
      SsaPlace p1 = ssa_place(s, s1), p2 = ssa_place(s, s2);
      if (p1.base != p2.base || p1.index != p2.index || p1.scale != p2.scale ||
          p2.displacement != p1.displacement + 4) continue;
      int32_t x = ssa_resolve(s, s1->c), y = ssa_resolve(s, s2->c);
      p.at = k;
      if (!ssa_pairs_before(&p, y)) continue;
      uint32_t mark = p.added_count, memo_mark = p.memo_count; unsigned gains = p.gains;
      bool free_pack;
      int32_t v = ssa_pairs_pack(&p, x, y, 0, &free_pack);
      if (v < 0 || p.gains - gains < 2) { ssa_pairs_undo(&p, mark, memo_mark, gains); continue; }
      s1 = &s->values[first]; s2 = &s->values[second];
      s1->c = v; s1->aux2 = SSA_MEM(64, 0, 1);
      s2->dead = true;
      ++stores;
      /* Later scalar reads of the stored values read their lanes. The lanes
         exist only from here on, so this needs every other read to come
         later: x and y made in this block (so no earlier block reads them)
         and not read in it before the store. */
      if (s->values[v].op == SO_VPAIR && x != y && s->values[x].block == block_id && s->values[y].block == block_id &&
          !ssa_pairs_read_before(&p, x) && !ssa_pairs_read_before(&p, y)) {
        int32_t lane0 = ssa_pairs_add(&p, block_id, k, SO_VLANE, SC_F32, v, -1, 0, 0);
        int32_t lane1 = ssa_pairs_add(&p, block_id, k, SO_VLANE, SC_F32, v, -1, 1, 0);
        if (lane0 >= 0 && lane1 >= 0) { ssa_replace(s, (uint32_t)x, lane0); ssa_replace(s, (uint32_t)y, lane1); }
      }
    }
    /* Dot products: a.x * b.x + a.y * b.y whose pairs come for free. */
    for (uint32_t k = 0; k < s->blocks[block_id].values.count && !s->failed; ++k) {
      int32_t id = (int32_t)s->blocks[block_id].values.items[k];
      SsaValue add = s->values[id];
      if (add.dead || add.op != SO_FADD || add.cls != SC_F32) continue;
      int32_t l = ssa_resolve(s, add.a), r = ssa_resolve(s, add.b);
      SsaValue lv = s->values[l], rv = s->values[r];
      if (lv.op != SO_FMUL || rv.op != SO_FMUL || lv.cls != SC_F32 || rv.cls != SC_F32) continue;
      p.at = k;
      uint32_t mark = p.added_count, memo_mark = p.memo_count; unsigned gains = p.gains;
      bool free_a = false, free_b = false;
      int32_t a = ssa_pairs_pack(&p, lv.a, rv.a, 1, &free_a);
      int32_t b = a >= 0 ? ssa_pairs_pack(&p, lv.b, rv.b, 1, &free_b) : -1;
      if (a < 0 || b < 0 || !free_a || !free_b) { ssa_pairs_undo(&p, mark, memo_mark, gains); continue; }
      int32_t product = ssa_pairs_add(&p, block_id, k, SO_VPAIR, SC_F64, a, b, 0x59, 0);
      int32_t sum = product >= 0 ? ssa_pairs_add(&p, block_id, k, SO_VHADD, SC_F32, product, -1, 0, 0) : -1;
      if (sum < 0) break;
      ssa_replace(s, (uint32_t)id, sum);
      ++sums;
    }
  }
  /* Splice the new values in before their anchors, block by block. */
  for (uint32_t i = 0; i < n && !s->failed && p.added_count; ++i) {
    uint32_t block_id = order[i], extra = 0;
    for (uint32_t j = 0; j < p.added_count; ++j) extra += p.added[j].block == block_id;
    if (!extra) continue;
    SsaBlock *b = &s->blocks[block_id];
    uint32_t total = b->values.count + extra, *items = ssa_words(s, total), out = 0;
    if (!items) break;
    for (uint32_t k = 0; k <= b->values.count; ++k) {
      for (uint32_t j = 0; j < p.added_count; ++j)
        if (p.added[j].block == block_id && p.added[j].anchor == k && !s->values[p.added[j].id].dead)
          items[out++] = (uint32_t)p.added[j].id;
      if (k < b->values.count && !s->values[b->values.items[k]].dead) items[out++] = b->values.items[k];
    }
    b->values.items = items; b->values.count = out; b->values.capacity = total;
  }
  if ((stores || sums) && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: paired %u f32 stores and %u dot products into two-lane vectors\n", s->f->name, stores, sums);
  return stores || sums;
}
static bool ssa_is_frame_addr(Ssa *s, int32_t id, unsigned depth) {
  if (id < 0 || depth > 4) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_FRAME) return true;
  if (v->op == SO_COPY || v->op == SO_LEA) return ssa_is_frame_addr(s, v->a, depth + 1);
  return false;
}
/* Replaces a bounds-check-free counted loop `for i in 0..N` whose body only
   stores zero to 1 or 2 slices (`base[i] = 0`, element size 1/2/4/8) with
   hardware REP STOSB (`SO_FILLMEM`). Runs after `ssa_prove` when all bounds
   checks are already proven away and phis are sealed. */
static bool ssa_zero_loops(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->debug_mode || !s->ctx->byte_fill || s->ctx->a64 || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32)
    return false;
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t h_id = order[i];
    SsaBlock *h = &s->blocks[h_id];
    if (h->kind != SB_IF || h->control < 0 || h->preds.count != 2) continue;
    SsaValue *cmp = &s->values[h->control];
    if (cmp->dead || cmp->op != SO_CMP || cmp->block != h_id) continue;
    /* Match a straight-line body `body_id` (optionally followed by a single
       latch block `latch_id`) jumping back directly to `h_id`. */
    uint32_t body_id = UINT32_MAX, latch_id = UINT32_MAX, exit_id = UINT32_MAX;
    uint32_t entry_slot = UINT32_MAX, latch_slot = UINT32_MAX;
    for (unsigned s_idx = 0; s_idx < 2; ++s_idx) {
      uint32_t cand = h->succ[s_idx];
      if (cand == h_id || cand >= s->block_count) continue;
      SsaBlock *cb = &s->blocks[cand];
      if (cb->kind != SB_PLAIN || cb->preds.count != 1 || cb->preds.items[0] != h_id) continue;
      if (cb->succ[0] == h_id) {
        body_id = cand; latch_id = cand; exit_id = h->succ[1 - s_idx]; break;
      }
      uint32_t lcand = cb->succ[0];
      if (lcand != h_id && lcand != cand && lcand < s->block_count) {
        SsaBlock *lb = &s->blocks[lcand];
        if (lb->kind == SB_PLAIN && lb->succ[0] == h_id && lb->preds.count == 1 && lb->preds.items[0] == cand) {
          body_id = cand; latch_id = lcand; exit_id = h->succ[1 - s_idx]; break;
        }
      }
    }
    if (body_id == UINT32_MAX || exit_id == h_id || exit_id >= s->block_count) continue;
    if (h->preds.items[0] == latch_id) { latch_slot = 0; entry_slot = 1; }
    else if (h->preds.items[1] == latch_id) { latch_slot = 1; entry_slot = 0; }
    else continue;
    uint32_t entry_id = h->preds.items[entry_slot];
    if (entry_id >= s->block_count || s->blocks[entry_id].kind != SB_PLAIN) continue;
    /* Header must contain only one counter phi (0 -> i + 1) and the exit cmp. */
    int32_t iv_id = -1;
    bool h_ok = true;
    for (uint32_t hk = 0; hk < h->values.count && h_ok; ++hk) {
      uint32_t vid = h->values.items[hk];
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (v->op == SO_PHI) {
        if (iv_id >= 0) { h_ok = false; break; }
        iv_id = (int32_t)vid;
      } else if ((int32_t)vid != h->control && !(v->op == SO_CONST && v->cls == SC_INT)) h_ok = false;
    }
    if (!h_ok || iv_id < 0) continue;
    SsaValue *iv = &s->values[iv_id];
    uint64_t init_c = 0;
    if (iv->count != 2 || !ssa_is_const(s, (int32_t)s->lists[iv->list + entry_slot], &init_c) || init_c != 0) continue;
    int32_t step_id = (int32_t)s->lists[iv->list + latch_slot];
    if (step_id < 0 || s->values[step_id].op != SO_ADD ||
        (s->values[step_id].block != body_id && s->values[step_id].block != latch_id)) continue;
    SsaValue *step = &s->values[step_id];
    uint64_t sc = 0;
    if (!((step->a == iv_id && ssa_is_const(s, step->b, &sc) && sc == 1) ||
          (step->b == iv_id && ssa_is_const(s, step->a, &sc) && sc == 1))) continue;
    /* Exit when iv >=u N (body runs while iv <u N). */
    bool body_on_yes = h->succ[0] == body_id;
    Cond body_cond = body_on_yes ? (Cond)cmp->cond : ssa_negate((Cond)cmp->cond);
    int32_t limit_id = -1;
    if (cmp->a == iv_id && body_cond == CC_B) limit_id = cmp->b;
    else if (cmp->b == iv_id && body_cond == CC_A) limit_id = cmp->a;
    if (limit_id < 0 || s->values[limit_id].block == h_id || s->values[limit_id].block == body_id ||
        s->values[limit_id].block == latch_id) continue;
    /* Body (+ optional latch) must contain only 1 or 2 zero stores to base[iv],
       the step, and pure address/const helpers. */
    int32_t bases[2] = {-1, -1};
    unsigned shifts[2] = {0, 0};
    unsigned store_count = 0;
    bool body_ok = true;
    uint32_t scan_blocks[2] = {body_id, latch_id};
    unsigned scan_n = body_id == latch_id ? 1 : 2;
    for (unsigned bi = 0; bi < scan_n && body_ok; ++bi) {
      SsaBlock *cur = &s->blocks[scan_blocks[bi]];
      for (uint32_t bk = 0; bk < cur->values.count && body_ok; ++bk) {
        uint32_t vid = cur->values.items[bk];
        SsaValue *v = &s->values[vid];
        if (v->dead || (int32_t)vid == step_id || v->op == SO_CONST || v->op == SO_LEA || v->op == SO_COPY) continue;
        if (v->op == SO_STORE && store_count < 2 && v->c >= 0) {
          SsaValue *zv = &s->values[v->c];
          bool is_zero = (zv->op == SO_CONST && zv->aux == 0);
          unsigned bits = (unsigned)(v->aux2 & 0xff);
          unsigned sh = bits == 8 ? 0 : bits == 16 ? 1 : bits == 32 ? 2 : bits == 64 ? 3 : 99;
          int32_t base = -1, idx = -1;
          uint8_t scale = 0;
          int64_t disp = v->aux;
          if (v->b >= 0) { base = v->a; idx = v->b; scale = v->scale; }
          else if (v->a >= 0 && s->values[v->a].op == SO_LEA) {
            SsaValue *lea = &s->values[v->a];
            base = lea->a; idx = lea->b; scale = lea->scale; disp += lea->aux;
          }
          if (is_zero && sh <= 3 && disp == 0 && idx == iv_id && scale == (1u << sh) &&
              base >= 0 && s->values[base].block != h_id && s->values[base].block != body_id &&
              s->values[base].block != latch_id) {
            bases[store_count] = base;
            shifts[store_count++] = sh;
            continue;
          }
        }
        body_ok = false;
      }
    }
    if (!body_ok || !store_count || !ssa_can_bypass_block(s, h_id, exit_id)) continue;
    /* Check exit_id has no phis referencing h_id's iv (can_bypass already guarantees no direct uses). */
    SsaBlock *eb = &s->blocks[exit_id];
    bool exit_ok = true;
    for (uint32_t ek = 0; ek < eb->values.count && exit_ok; ++ek) {
      SsaValue *ep = &s->values[eb->values.items[ek]];
      if (ep->op != SO_PHI) break;
      exit_ok = false;
    }
    if (!exit_ok) continue;
    /* Replace the loop in `entry_id` with dynamic SO_FILLMEM and jump to `exit_id`. */
    for (unsigned si = 0; si < store_count && !s->failed; ++si) {
      int32_t bytes = limit_id;
      if (shifts[si]) {
        int32_t sc_val = ssa_value(s, entry_id, SO_CONST, SC_INT, -1, -1, -1, shifts[si], 0);
        if (s->failed) return changed;
        ssa_push(s, &s->blocks[entry_id].values, (uint32_t)sc_val);
        bytes = ssa_value(s, entry_id, SO_SHL, SC_INT, limit_id, sc_val, -1, 0, 0);
        if (s->failed) return changed;
        ssa_push(s, &s->blocks[entry_id].values, (uint32_t)bytes);
      }
      int32_t fill = ssa_value(s, entry_id, SO_FILLMEM, SC_NONE, bases[si], bytes, -1, 0, 0);
      if (s->failed) return changed;
      ssa_push(s, &s->blocks[entry_id].values, (uint32_t)fill);
    }
    if (s->failed) return changed;
    s->blocks[entry_id].succ[0] = exit_id;
    eb = &s->blocks[exit_id];
    for (uint32_t ep = 0; ep < eb->preds.count; ++ep)
      if (eb->preds.items[ep] == h_id) eb->preds.items[ep] = entry_id;
    changed = true;
  }
  return changed;
}
/* An address operand with no operands of its own (a constant, frame or
   symbol address): a copy of it computes the same value anywhere. */
static bool ssa_rematerializable(const SsaValue *v) {
  return (v->op == SO_CONST && v->cls == SC_INT) || v->op == SO_FRAME || (v->op == SO_SYMBOL && v->aux2 != SYM_TLS);
}
static bool ssa_same_operand(Ssa *s, int32_t x, int32_t y) {
  if (x == y) return true;
  if (x < 0 || y < 0) return false;
  const SsaValue *a = &s->values[x], *b = &s->values[y];
  return ssa_rematerializable(a) && a->op == b->op && a->cls == b->cls && a->aux == b->aux && a->aux2 == b->aux2 &&
         a->c == b->c;
}
/* A load in `entry` (or along a straight single-predecessor dominator chain
   ending at `entry`) reading what load `id` reads, with no conflicting write
   after it, or -1. */
static int32_t ssa_entry_load(Ssa *s, uint32_t entry, uint32_t id) {
  const SsaValue *v = &s->values[id];
  SsaPlace vp = ssa_place(s, v);
  uint64_t vbytes = ((uint64_t)v->aux2 & 0xff) / 8;
  uint32_t at = entry;
  for (unsigned hops = 0; hops < 16 && at < s->block_count; ++hops) {
    SsaBlock *e = &s->blocks[at];
    for (uint32_t k = e->values.count; k-- > 0;) {
      uint32_t other = e->values.items[k];
      const SsaValue *o = &s->values[other];
      if (o->dead) continue;
      if (ssa_value_writes(o)) {
        if (o->op != SO_STORE) return -1;
        SsaPlace op = ssa_place(s, o);
        uint64_t obytes = ((uint64_t)o->aux2 & 0xff) / 8;
        if (!ssa_places_disjoint(s, vp, vbytes, v->tbaa, op, obytes, o->tbaa)) return -1;
        continue;
      }
      if (o->op == SO_LOAD && other != id && o->cls == v->cls && o->aux2 == v->aux2) {
        SsaPlace op = ssa_place(s, o);
        if (op.displacement == vp.displacement && op.scale == vp.scale &&
            ssa_same_operand(s, op.base, vp.base) && ssa_same_operand(s, op.index, vp.index))
          return (int32_t)other;
      }
    }
    if (e->preds.count != 1) break;
    uint32_t pred = e->preds.items[0];
    if (pred == at || pred >= s->block_count) break;
    at = pred;
  }
  return -1;
}
/* Loop-invariant loads. In a loop where nothing writes memory (no store,
   call, copy, fill, asm or volatile access), a load whose address comes from
   outside the loop reads the same bytes on every iteration. It moves to
   `entry` when that cannot add a memory access the program would not make:
   `entry` already reads the same place after its last write, so the loop's
   load takes that value; or the load is in the header with nothing before
   it there that can fail or read memory, so it runs on every entry before
   anything observable, and runs at the end of `entry` instead. Loads of
   `p.field`, `p.items.len` or a frame local in a probe loop then read memory
   once per loop instead of once per iteration. */
static bool ssa_hoist_loads(Ssa *s, const uint32_t *order, uint32_t n, uint32_t first, const uint32_t *chain,
                            uint32_t chain_count, uint32_t entry, const uint32_t *stamp, uint32_t mark) {
  /* Collect all writes in the loop. If only SO_STORE writes exist (up to 32),
     a loop-invariant load proven disjoint from every store can still hoist! */
  uint32_t loop_stores[32], loop_store_count = 0;
  for (uint32_t j = first; j < n; ++j) {
    uint32_t b = order[j];
    if (stamp[b] != mark) continue;
    SsaBlock *block = &s->blocks[b];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t wid = block->values.items[k];
      const SsaValue *v = &s->values[wid];
      if (v->dead || !ssa_value_writes(v)) continue;
      if (v->op != SO_STORE || loop_store_count >= 32) return false;
      loop_stores[loop_store_count++] = wid;
    }
  }
  uint32_t chain_at = 0;
  bool chain_ok = true;
  bool changed = false;
  for (uint32_t j = first; j < n && !s->failed; ++j) {
    uint32_t b = order[j];
    if (stamp[b] != mark) continue;
    /* On that path, the prefix before a load runs nothing that can fail
       or touch memory, except loads already moved. */
    bool clean = chain_ok && chain_at < chain_count && chain[chain_at] == b;
    bool in_chain = clean;
    uint32_t kept = 0;
    for (uint32_t k = 0; k < s->blocks[b].values.count; ++k) {
      uint32_t id = s->blocks[b].values.items[k];
      SsaValue *v = &s->values[id];
      if (v->dead) { s->blocks[b].values.items[kept++] = id; continue; }
      if (v->op != SO_LOAD) {
        if (v->op != SO_PHI && !ssa_pure(v)) clean = false;
        s->blocks[b].values.items[kept++] = id;
        continue;
      }
      bool invariant = true;
      int32_t operands[2] = {ssa_resolve(s, v->a), ssa_resolve(s, v->b)};
      v->a = operands[0];
      v->b = operands[1];
      for (unsigned o = 0; o < 2 && invariant; ++o) {
        int32_t op = operands[o];
        if (op >= 0 && stamp[s->values[op].block] == mark &&
            !ssa_rematerializable(&s->values[op]) &&
            !(s->values[op].op == SO_SYMBOL && s->values[op].aux2 != SYM_TLS))
          invariant = false;
      }
      if (invariant && loop_store_count) {
        SsaPlace lp = ssa_place(s, v);
        uint64_t lbytes = ((uint64_t)v->aux2 & 0xff) / 8;
        for (uint32_t si = 0; si < loop_store_count && invariant; ++si) {
          const SsaValue *st = &s->values[loop_stores[si]];
          SsaPlace sp = ssa_place(s, st);
          uint64_t sbytes = ((uint64_t)st->aux2 & 0xff) / 8;
          if (!ssa_places_disjoint(s, lp, lbytes, v->tbaa, sp, sbytes, st->tbaa)) invariant = false;
        }
      }
      int32_t same = invariant ? ssa_entry_load(s, entry, id) : -1;
      if (same >= 0) {
        ssa_replace(s, id, same);
        s->values[id].dead = true;
        changed = true;
        continue;
      }
      bool safe_addr = v->a >= 0 && v->b < 0 &&
                       (s->values[v->a].op == SO_FRAME ||
                        (s->values[v->a].op == SO_SYMBOL && s->values[v->a].aux2 != SYM_TLS));
      if (!invariant || (!clean && !safe_addr)) {
        clean = false;
        s->blocks[b].values.items[kept++] = id;
        continue;
      }
      /* Operands computed in the loop get copies in `entry`. */
      for (unsigned o = 0; o < 2 && !s->failed; ++o) {
        int32_t op = o ? s->values[id].b : s->values[id].a;
        if (op < 0 || stamp[s->values[op].block] != mark) continue;
        SsaValue original = s->values[op];
        int32_t copy = ssa_value(s, entry, (SsaOp)original.op, original.cls, original.a, original.b, original.c,
                                 original.aux, original.aux2);
        if (s->failed) return changed;
        s->values[copy].retain_constant = original.retain_constant;
        ssa_push(s, &s->blocks[entry].values, (uint32_t)copy);
        if (o) s->values[id].b = copy;
        else s->values[id].a = copy;
      }
      if (s->failed) return changed;
      s->values[id].block = entry;
      ssa_push(s, &s->blocks[entry].values, id);
      changed = true;
    }
    s->blocks[b].values.count = kept;
    if (in_chain) { chain_ok = clean; ++chain_at; }
  }
  if (changed && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: loop-invariant loads moved out of a loop that writes no memory\n", s->f->name);
  return changed;
}
/* Loop-invariant code motion: pure values whose operands come from outside
   a loop move to the block that enters the loop. Loads move only from loops
   that write no memory (ssa_hoist_loads), and checks only where no other
   failure or memory effect can come first, so panics and memory effects
   keep their order. Calls stay where they are. */
static bool ssa_hoist(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t stamp_cap = s->block_count + 32;
  uint32_t *stamp = ssa_temp_zero(s, (size_t)stamp_cap * sizeof(uint32_t)), *work = ssa_temp(s, ((size_t)stamp_cap + 1) * sizeof(uint32_t));
  if (!stamp || !work) { ssa_out_of_memory(s); return false; }
  bool changed = false;
  uint32_t mark = 0, guards_added = 0;
  for (uint32_t i = n; i-- > 0;) {
    uint32_t header = order[i];
    SsaBlock *h = &s->blocks[header];
    /* A header has one predecessor before it in the order and back edges. */
    uint32_t entry = UINT32_MAX, entries = 0, latches = 0;
    for (uint32_t p = 0; p < h->preds.count; ++p) {
      uint32_t pred = h->preds.items[p];
      if (s->blocks[pred].order >= h->order) ++latches;
      else { entry = pred; ++entries; }
    }
    if (!latches || entries != 1) continue;
    /* Ensure loops entered from a branch (`SB_IF`, e.g. right after an early
       `if err { return }` guard) get a dedicated `SB_PLAIN` preheader so pure
       values, TBAA-invariant loads, and checks can hoist out of them. */
    if (s->blocks[entry].kind != SB_PLAIN) {
      if (s->blocks[entry].kind != SB_IF || s->block_count + 1 >= stamp_cap) continue;
      SsaBlock *eb = &s->blocks[entry];
      uint32_t edge = (eb->succ[0] == header) ? 0 : (eb->succ[1] == header) ? 1 : 2;
      if (edge == 2 || (eb->succ[0] == header && eb->succ[1] == header)) continue;
      uint32_t pre_id = ssa_block(s);
      if (s->failed || pre_id >= stamp_cap) return changed;
      s->blocks[pre_id].kind = SB_PLAIN;
      s->blocks[pre_id].succ[0] = header;
      s->blocks[pre_id].idom = entry;
      s->blocks[pre_id].order = s->blocks[entry].order;
      s->blocks[pre_id].cold = s->blocks[entry].cold;
      s->blocks[pre_id].reachable = true;
      ssa_push(s, &s->blocks[pre_id].preds, entry);
      if (s->failed) return changed;
      s->blocks[entry].succ[edge] = pre_id;
      h = &s->blocks[header];
      for (uint32_t p = 0; p < h->preds.count; ++p)
        if (h->preds.items[p] == entry) h->preds.items[p] = pre_id;
      h->idom = pre_id;
      entry = pre_id;
      changed = true;
    }
    /* The loop: blocks reaching a latch without passing the header. */
    ++mark;
    uint32_t top = 0;
    stamp[header] = mark;
    for (uint32_t p = 0; p < h->preds.count; ++p) {
      uint32_t pred = h->preds.items[p];
      if (s->blocks[pred].order >= h->order && stamp[pred] != mark) { stamp[pred] = mark; work[top++] = pred; }
    }
    while (top) {
      SsaBlock *x = &s->blocks[work[--top]];
      for (uint32_t p = 0; p < x->preds.count; ++p) {
        uint32_t pred = x->preds.items[p];
        if (stamp[pred] != mark) { stamp[pred] = mark; work[top++] = pred; }
      }
    }
    if (!s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32)
      (void)ssa_retain_loop_constant(s, order, n, stamp, mark);
    SsaBlock *pre = &s->blocks[entry];
    for (uint32_t j = i; j < n; ++j) {
      uint32_t b = order[j];
      if (stamp[b] != mark || s->blocks[b].cold) continue;
      SsaBlock *block = &s->blocks[b];
      uint32_t kept = 0;
      for (uint32_t k = 0; k < block->values.count; ++k) {
        uint32_t id = block->values.items[k];
        SsaValue *v = &s->values[id];
        bool invariant = ssa_pure(v) && !(v->op == SO_CONST && v->cls == SC_INT && !v->retain_constant) &&
                         !ssa_remat_sym(s, v) && v->op != SO_FRAME;
        uint32_t count = 0, constants = 0;
        if (invariant) {
          count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t o = 0; o < count && invariant; ++o) {
            int32_t op = *ssa_slots[o];
            if (op < 0 || stamp[s->values[op].block] != mark) continue;
            /* A small integer constant or rematerializable symbol stays in the
               loop; the hoisted value takes a copy of it. */
            if ((s->values[op].op == SO_CONST && s->values[op].cls == SC_INT) ||
                ssa_remat_sym(s, &s->values[op])) ++constants;
            else invariant = false;
          }
        }
        if (!invariant) { block->values.items[kept++] = id; continue; }
        for (uint32_t o = 0; o < count && constants; ++o) {
          ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
          int32_t op = *ssa_slots[o];
          if (op < 0 || stamp[s->values[op].block] != mark) continue;
          SsaValue original = s->values[op];
          int32_t copy = ssa_value(s, entry, (SsaOp)original.op, original.cls, original.a, original.b, original.c,
                                   original.aux, original.aux2);
          if (s->failed) return changed;
          s->values[copy].retain_constant = original.retain_constant;
          ssa_push(s, &s->blocks[entry].values, (uint32_t)copy);
          ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
          *ssa_slots[o] = copy;
          --constants;
        }
        v = &s->values[id];
        pre = &s->blocks[entry]; block = &s->blocks[b];
        v->block = entry;
        ssa_push(s, &pre->values, id);
        pre = &s->blocks[entry]; block = &s->blocks[b];
        changed = true;
      }
      block->values.count = kept;
    }
    /* The header and the blocks it falls straight into: they run on every
       entry, in this order. */
    uint32_t chain[8], chain_count = 0;
    for (uint32_t at = header; chain_count < 8;) {
      chain[chain_count++] = at;
      SsaBlock *x = &s->blocks[at];
      if (x->kind != SB_PLAIN || x->succ[0] >= s->block_count || stamp[x->succ[0]] != mark) break;
      at = x->succ[0];
      if (at == header || s->blocks[at].preds.count != 1) break;
    }
    if (ssa_pass_on("hoist_loads") && ssa_hoist_loads(s, order, n, i, chain, chain_count, entry, stamp, mark))
      changed = true;
    if (s->failed) return changed;
    /* Hoist loop-invariant SO_CHECKs from `header` itself unconditionally into
       `entry`: a loop header always executes on entry from `entry`, so moving
       invariant checks before any side effect needs no trip guard. Past the
       header, along the blocks it falls straight into, only while nothing
       before the check can fail or read memory: then no other failure can
       come first. */
    bool hstop = false, effects = false;
    for (uint32_t ci = 0; ci < chain_count && !hstop && !(ci && effects) && !s->ctx->debug_mode &&
                          ssa_pass_on("hoist_checks"); ++ci) {
      h = &s->blocks[chain[ci]];
      uint32_t hkept = 0;
      for (uint32_t hk = 0; hk < h->values.count; ++hk) {
        uint32_t hid = h->values.items[hk];
        SsaValue *hv = &s->values[hid];
        if (!hstop && !hv->dead && hv->op != SO_CHECK && hv->effect) {
          effects = true;
          if (ci) hstop = true;
        }
        if (!hstop && !hv->dead) {
          if (hv->op == SO_CALL || hv->op == SO_PANIC || hv->op == SO_TRAP || hv->op == SO_VLOOP ||
              hv->op == SO_VLOAD || hv->op == SO_VSTORE ||
              (hv->op == SO_ASM && s->asm_blocks[hv->aux].memory)) hstop = true;
          else if (hv->op == SO_STORE && !ssa_is_frame_addr(s, hv->a, 0)) hstop = true;
          else if (hv->op == SO_CHECK) {
            bool inv = true;
            uint32_t oc = ssa_operands(s, hid, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t o = 0; o < oc && inv; ++o) {
              int32_t op = *ssa_slots[o];
              if (op >= 0 && stamp[s->values[op].block] == mark &&
                  !(s->values[op].op == SO_CONST && s->values[op].cls == SC_INT)) inv = false;
            }
            if (inv) {
              for (uint32_t o = 0; o < oc; ++o) {
                ssa_operands(s, hid, ssa_slots, SSA_MAX_OPERANDS);
                int32_t op = *ssa_slots[o];
                if (op >= 0 && stamp[s->values[op].block] == mark) {
                  SsaValue orig = s->values[op];
                  int32_t copy = ssa_value(s, entry, SO_CONST, orig.cls, -1, -1, -1, orig.aux, orig.aux2);
                  if (s->failed) return changed;
                  ssa_push(s, &s->blocks[entry].values, (uint32_t)copy);
                  ssa_operands(s, hid, ssa_slots, SSA_MAX_OPERANDS);
                  *ssa_slots[o] = copy;
                }
              }
              s->values[hid].block = entry;
              ssa_push(s, &s->blocks[entry].values, hid);
              h = &s->blocks[chain[ci]];
              changed = true;
              continue;
            }
            hstop = true;
          }
        }
        h->values.items[hkept++] = hid;
      }
      h->values.count = hkept;
    }
    /* Hoist loop-invariant SO_CHECKs (e.g. non-zero divisor) from a counted
       loop's first body block into a guarded preheader so 0-trip loops never
       panic and >=1-trip loops check once before iteration 0. Runs after pure
       hoisting so invariant operand expressions are already in `entry`. */
    h = &s->blocks[header];
    if (!s->ctx->debug_mode && ssa_pass_on("hoist_checks") && guards_added < 32 && h->kind == SB_IF && h->control >= 0 &&
        h->preds.count == 2) {
      int32_t hcmp_id = h->control;
      SsaValue *hcmp = &s->values[hcmp_id];
      bool h_simple = !hcmp->dead && hcmp->op == SO_CMP && hcmp->block == header;
      for (uint32_t hk = 0; hk < h->values.count && h_simple; ++hk) {
        uint32_t hid = h->values.items[hk];
        SsaValue *hv = &s->values[hid];
        if (!hv->dead && hv->op != SO_PHI && (int32_t)hid != hcmp_id &&
            !(hv->op == SO_CONST && hv->cls == SC_INT)) h_simple = false;
      }
      if (h_simple) {
        uint32_t entry_slot = h->preds.items[0] == entry ? 0 : h->preds.items[1] == entry ? 1 : UINT32_MAX;
        uint32_t body_id = UINT32_MAX, exit_id = UINT32_MAX;
        bool body_on_yes = true;
        if (stamp[h->succ[0]] == mark && stamp[h->succ[1]] != mark) { body_id = h->succ[0]; exit_id = h->succ[1]; body_on_yes = true; }
        else if (stamp[h->succ[1]] == mark && stamp[h->succ[0]] != mark) { body_id = h->succ[1]; exit_id = h->succ[0]; body_on_yes = false; }
        if (entry_slot != UINT32_MAX && body_id != UINT32_MAX && body_id != header && exit_id != header &&
            exit_id < s->block_count && s->blocks[body_id].preds.count == 1 &&
            s->blocks[body_id].preds.items[0] == header && ssa_can_bypass_block(s, header, exit_id)) {
          /* Find loop-invariant checks across the straight-line prefix of
             `body` (following single-predecessor SB_PLAIN blocks created by
             inlining) before any externally observable side effect. */
          uint32_t hoist_checks[8], hoist_blocks[8], hoist_count = 0;
          uint32_t cur_id = body_id;
          bool stop_scan = false;
          for (unsigned hops = 0; hops < 8 && !stop_scan && hoist_count < 8; ++hops) {
            SsaBlock *cur = &s->blocks[cur_id];
            for (uint32_t bk = 0; bk < cur->values.count && hoist_count < 8; ++bk) {
              uint32_t bid = cur->values.items[bk];
              SsaValue *bv = &s->values[bid];
              if (bv->dead) continue;
              if (bv->op == SO_CALL || bv->op == SO_PANIC || bv->op == SO_TRAP || bv->op == SO_VLOOP ||
                  bv->op == SO_VLOAD || bv->op == SO_VSTORE ||
                  (bv->op == SO_ASM && s->asm_blocks[bv->aux].memory)) { stop_scan = true; break; }
              if (bv->op == SO_STORE && !ssa_is_frame_addr(s, bv->a, 0)) { stop_scan = true; break; }
              if (bv->op == SO_CHECK) {
                bool inv = true;
                uint32_t oc = ssa_operands(s, bid, ssa_slots, SSA_MAX_OPERANDS);
                for (uint32_t o = 0; o < oc && inv; ++o) {
                  int32_t op = *ssa_slots[o];
                  if (op >= 0 && stamp[s->values[op].block] == mark &&
                      !(s->values[op].op == SO_CONST && s->values[op].cls == SC_INT)) inv = false;
                }
                if (inv) { hoist_checks[hoist_count] = bid; hoist_blocks[hoist_count++] = cur_id; }
                else { stop_scan = true; break; } /* preserve panic order vs loop-varying checks */
              }
            }
            if (stop_scan || cur->kind != SB_PLAIN) break;
            uint32_t next_id = cur->succ[0];
            if (next_id == header || next_id >= s->block_count || stamp[next_id] != mark ||
                s->blocks[next_id].preds.count != 1 || s->blocks[next_id].preds.items[0] != cur_id) break;
            cur_id = next_id;
          }
          /* Ensure exit's phis have room for the new edge from `entry`. */
          SsaBlock *eb = &s->blocks[exit_id];
          uint32_t exit_via = UINT32_MAX;
          for (uint32_t ep = 0; ep < eb->preds.count; ++ep)
            if (eb->preds.items[ep] == header) { exit_via = ep; break; }
          bool exit_ok = hoist_count > 0 && exit_via != UINT32_MAX;
          for (uint32_t ek = 0; ek < eb->values.count && exit_ok; ++ek) {
            SsaValue *ep = &s->values[eb->values.items[ek]];
            if (ep->op != SO_PHI) break;
            if (ep->count >= 255) exit_ok = false;
          }
          /* Both operands of header's compare must be available at `entry`. */
          int32_t init_a = hcmp->a, init_b = hcmp->b;
          if (init_a >= 0 && s->values[init_a].op == SO_PHI && s->values[init_a].block == header)
            init_a = (int32_t)s->lists[s->values[init_a].list + entry_slot];
          else if (init_a >= 0 && stamp[s->values[init_a].block] == mark &&
                   !(s->values[init_a].op == SO_CONST && s->values[init_a].cls == SC_INT)) exit_ok = false;
          if (init_b >= 0 && s->values[init_b].op == SO_PHI && s->values[init_b].block == header)
            init_b = (int32_t)s->lists[s->values[init_b].list + entry_slot];
          else if (init_b >= 0 && stamp[s->values[init_b].block] == mark &&
                   !(s->values[init_b].op == SO_CONST && s->values[init_b].cls == SC_INT)) exit_ok = false;
          if (exit_ok) {
            uint32_t guard = ssa_block(s);
            if (s->failed) return changed;
            if (init_a >= 0 && stamp[s->values[init_a].block] == mark) {
              SsaValue orig = s->values[init_a];
              init_a = ssa_value(s, entry, SO_CONST, orig.cls, -1, -1, -1, orig.aux, orig.aux2);
              if (s->failed) return changed;
              ssa_push(s, &s->blocks[entry].values, (uint32_t)init_a);
            }
            if (init_b >= 0 && stamp[s->values[init_b].block] == mark) {
              SsaValue orig = s->values[init_b];
              init_b = ssa_value(s, entry, SO_CONST, orig.cls, -1, -1, -1, orig.aux, orig.aux2);
              if (s->failed) return changed;
              ssa_push(s, &s->blocks[entry].values, (uint32_t)init_b);
            }
            int32_t init_cmp = ssa_value(s, entry, SO_CMP, SC_INT, init_a, init_b, -1, 0, 0);
            if (s->failed) return changed;
            s->values[init_cmp].cond = s->values[hcmp_id].cond;
            ssa_push(s, &s->blocks[entry].values, (uint32_t)init_cmp);
            /* Move invariant checks from `body` into `guard`, copying any
               loop-local integer constant operands into `guard`. */
            for (uint32_t ci = 0; ci < hoist_count && !s->failed; ++ci) {
              uint32_t cid = hoist_checks[ci];
              uint32_t oc = ssa_operands(s, cid, ssa_slots, SSA_MAX_OPERANDS);
              for (uint32_t o = 0; o < oc; ++o) {
                ssa_operands(s, cid, ssa_slots, SSA_MAX_OPERANDS);
                int32_t op = *ssa_slots[o];
                if (op >= 0 && stamp[s->values[op].block] == mark) {
                  SsaValue orig = s->values[op];
                  int32_t copy = ssa_value(s, guard, SO_CONST, orig.cls, -1, -1, -1, orig.aux, orig.aux2);
                  if (s->failed) return changed;
                  ssa_push(s, &s->blocks[guard].values, (uint32_t)copy);
                  ssa_operands(s, cid, ssa_slots, SSA_MAX_OPERANDS);
                  *ssa_slots[o] = copy;
                }
              }
              s->values[cid].block = guard;
              ssa_push(s, &s->blocks[guard].values, cid);
            }
            if (s->failed) return changed;
            /* Compact hoisted checks out of their original blocks. */
            for (uint32_t ci = 0; ci < hoist_count; ++ci) {
              SsaBlock *src = &s->blocks[hoist_blocks[ci]];
              uint32_t bk_kept = 0;
              for (uint32_t bk = 0; bk < src->values.count; ++bk)
                if (src->values.items[bk] != hoist_checks[ci]) src->values.items[bk_kept++] = src->values.items[bk];
              src->values.count = bk_kept;
            }
            /* Wire entry -> (guard, exit), guard -> header, and update exit's phis. */
            s->blocks[guard].kind = SB_PLAIN;
            s->blocks[guard].succ[0] = header;
            ssa_push(s, &s->blocks[guard].preds, entry);
            s->blocks[entry].kind = SB_IF;
            s->blocks[entry].control = init_cmp;
            s->blocks[entry].succ[0] = body_on_yes ? guard : exit_id;
            s->blocks[entry].succ[1] = body_on_yes ? exit_id : guard;
            h = &s->blocks[header];
            h->preds.items[entry_slot] = guard;
            ssa_push(s, &s->blocks[exit_id].preds, entry);
            for (uint32_t ek = 0; ek < s->blocks[exit_id].values.count && !s->failed; ++ek) {
              SsaValue *ep = &s->values[s->blocks[exit_id].values.items[ek]];
              if (ep->op != SO_PHI) break;
              int32_t items[256];
              for (uint32_t p = 0; p < ep->count; ++p) items[p] = (int32_t)s->lists[ep->list + p];
              int32_t val = items[exit_via];
              if (val >= 0 && s->values[val].op == SO_PHI && s->values[val].block == header)
                val = (int32_t)s->lists[s->values[val].list + entry_slot];
              items[ep->count] = val;
              uint32_t list = ssa_list(s, items, ep->count + 1);
              if (s->failed) return changed;
              ep = &s->values[s->blocks[exit_id].values.items[ek]];
              ep->list = list; ep->count++;
            }
            ++guards_added;
            changed = true;
          }
        }
      }
    }
  }
  return changed;
}
/* Removes values nothing needs; counts the uses of the rest. */
static void ssa_dce(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t *work = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t)), top = 0;
  if (!work) { ssa_out_of_memory(s); return; }
  for (uint32_t i = 0; i < s->value_count; ++i) { s->values[i].uses = 0; s->values[i].dead = true; }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      v->block = order[i];
      if ((v->effect && v->op != SO_RESULT && v->op != SO_PARAM && v->op != SO_DIV && v->op != SO_REM &&
           v->op != SO_LOAD) && v->dead) { v->dead = false; work[top++] = id; }
    }
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) {
      if (controls[c] < 0 || (block->kind != SB_IF && block->kind != SB_RETURN && block->kind != SB_SWITCH)) continue;
      ++s->values[controls[c]].uses;
      if (s->values[controls[c]].dead) { s->values[controls[c]].dead = false; work[top++] = (uint32_t)controls[c]; }
    }
  }
  while (top) {
    uint32_t id = work[--top];
    uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
    for (uint32_t k = 0; k < count; ++k) {
      int32_t op = *ssa_slots[k];
      if (op < 0) continue;
      ++s->values[op].uses;
      if (s->values[op].dead) { s->values[op].dead = false; work[top++] = (uint32_t)op; }
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    uint32_t kept = 0;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      /* A call stays for its effect; results and parameters follow it. */
      SsaValue *v = &s->values[id];
      if (v->dead && (v->op == SO_CALL || v->op == SO_PARAM || v->op == SO_RESULT)) v->dead = v->op != SO_CALL;
      if (!v->dead || v->op == SO_PARAM) block->values.items[kept++] = id;
    }
    block->values.count = kept;
  }
}
#include "ssa_simd_promote.inc"
/* Folds address arithmetic into loads and stores. */
static void ssa_addressing(Ssa *s, const uint32_t *order, uint32_t n) {
  /* Count non-address uses of each value so x86 index displacement folding
     only rewrites [base + (idx +/- c)*scale] when (idx +/- c) has no other
     live uses (e.g. a phi backedge or bounds check) that would extend idx's
     live range and cause interference copies. */
  bool x86_fold = !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32;
  uint8_t *non_addr = x86_fold ? ssa_temp_zero(s, s->value_count + 1) : NULL;
  if (non_addr) {
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      int32_t ctrls[4] = {block->control, block->control2, block->control3, block->control4};
      for (unsigned c = 0; c < 4; ++c)
        if (ctrls[c] >= 0 && (uint32_t)ctrls[c] < s->value_count) non_addr[ctrls[c]] = 1;
      for (uint32_t k = 0; k < block->values.count; ++k) {
        uint32_t vid = block->values.items[k];
        SsaValue *v = &s->values[vid];
        if (v->dead) continue;
        bool is_addr = v->op == SO_LOAD || v->op == SO_STORE || v->op == SO_LEA || v->op == SO_VLOAD_VEC || v->op == SO_VSTORE_VEC;
        uint32_t oc = ssa_operands(s, vid, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t o = 0; o < oc; ++o) {
          int32_t op = *ssa_slots[o];
          if (op < 0 || (uint32_t)op >= s->value_count) continue;
          if (is_addr && ssa_slots[o] == &v->b && v->scale) continue;
          non_addr[op] = 1;
        }
      }
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->op != SO_LOAD && v->op != SO_STORE && v->op != SO_LEA && v->op != SO_VLOAD_VEC && v->op != SO_VSTORE_VEC) continue;
      for (unsigned rounds = 0; rounds < 4 && v->a >= 0; ++rounds) {
        SsaValue *base = &s->values[v->a];
        if (base->op != SO_LEA) break;
        int64_t disp = v->aux + base->aux;
        if (disp != (int32_t)disp) break;
        if (base->b >= 0 && v->b >= 0) break;
        if (base->b >= 0) { v->b = base->b; v->scale = base->scale; }
        v->a = base->a; v->aux = disp;
      }
      /* x86-64: fold [base + (idx +/- c) * scale + disp] into
         [base + idx * scale + (disp +/- c * scale)] when (idx +/- c) has no
         non-address uses (so folding eliminates it without extending idx). */
      if (non_addr && v->b >= 0 && v->scale && (uint32_t)v->b < s->value_count && !non_addr[v->b]) {
        SsaValue *idx = &s->values[v->b];
        uint64_t c = 0;
        int64_t sc = 0;
        int32_t base_idx = -1;
        if (idx->op == SO_ADD && idx->cls == SC_INT) {
          if (idx->a >= 0 && ssa_is_const(s, idx->b, &c)) { base_idx = idx->a; sc = (int64_t)c; }
          else if (idx->b >= 0 && ssa_is_const(s, idx->a, &c)) { base_idx = idx->b; sc = (int64_t)c; }
        } else if (idx->op == SO_SUB && idx->cls == SC_INT && idx->a >= 0 && ssa_is_const(s, idx->b, &c)) {
          base_idx = idx->a; sc = -(int64_t)c;
        }
        if (base_idx >= 0 && sc >= -1024 && sc <= 1024) {
          int64_t disp = v->aux + sc * (int64_t)v->scale;
          if (disp == (int32_t)disp) { v->b = base_idx; v->aux = disp; }
        }
      }
      /* LEA with no index and no displacement is its base. */
    }
  }
}
/* After load/store combining collapses byte accesses into a single word access
   on x86-64, fold single-use or same-block base-only SO_LEA / SO_ADD operands
   into the combined memory operand so the slice base+offset addition disappears. */
static void ssa_fold_combined_addresses(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->a64 || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32) return;
  SsaMark mark = ssa_mark(s);
  uint8_t *info = ssa_temp_zero(s, s->value_count + 1);
  if (!info) return;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    int32_t ctrls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c)
      if (ctrls[c] >= 0 && (uint32_t)ctrls[c] < s->value_count)
        info[ctrls[c]] = (uint8_t)((info[ctrls[c]] | 2u) + ((info[ctrls[c]] & 12u) < 8u ? 4u : 0u));
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t vid = block->values.items[k];
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      bool is_addr = v->op == SO_LOAD || v->op == SO_STORE || v->op == SO_LEA;
      uint32_t oc = ssa_operands(s, vid, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < oc; ++o) {
        int32_t op = *ssa_slots[o];
        if (op < 0 || (uint32_t)op >= s->value_count) continue;
        uint8_t u = info[op];
        if ((u & 12u) < 8u) u = (uint8_t)(u + 4u);
        if (!(is_addr && ssa_slots[o] == &v->a) || s->values[op].block != order[i]) u |= 2u;
        info[op] = u;
      }
    }
  }
  bool folded = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->dead || (v->op != SO_LOAD && v->op != SO_STORE)) continue;
      for (unsigned rounds = 0; rounds < 4 && v->a >= 0; ++rounds) {
        SsaValue *base = &s->values[v->a];
        if (base->op == SO_LEA) {
          int64_t disp = v->aux + base->aux;
          if (disp != (int32_t)disp || (base->b >= 0 && v->b >= 0)) break;
          if (base->b >= 0 && (info[v->a] & 12u) > 4u && (base->block != order[i] || (info[v->a] & 2u))) break;
          if (base->b >= 0) { v->b = base->b; v->scale = base->scale; }
          v->a = base->a; v->aux = disp; folded = true;
          continue;
        }
        if (base->op == SO_ADD && base->cls == SC_INT && base->a >= 0 && base->b >= 0 &&
            ((info[v->a] & 12u) <= 4u || (base->block == order[i] && !(info[v->a] & 2u)))) {
          uint64_t c = 0;
          int32_t other = -1;
          if (ssa_is_const(s, base->b, &c)) other = base->a;
          else if (ssa_is_const(s, base->a, &c)) other = base->b;
          if (other >= 0) {
            int64_t disp = v->aux + (int64_t)c;
            if (disp != (int32_t)disp || s->values[other].op == SO_CONST) break;
            if (s->values[other].op == SO_FRAME && (disp + s->values[other].aux) != (int32_t)(disp + s->values[other].aux)) break;
            v->a = other; v->aux = disp; folded = true;
            continue;
          }
          if (v->b >= 0) break;
          int32_t a = base->a, b = base->b;
          if (s->values[a].op == SO_CONST || s->values[b].op == SO_CONST) break;
          if (s->values[b].op == SO_FRAME && s->values[a].op != SO_FRAME) { int32_t t = a; a = b; b = t; }
          if (s->values[b].op == SO_FRAME) break;
          if (s->values[a].op == SO_FRAME && (v->aux + s->values[a].aux) != (int32_t)(v->aux + s->values[a].aux)) break;
          v->a = a; v->b = b; v->scale = 1; folded = true;
          continue;
        }
        break;
      }
    }
  }
  ssa_rewind(s, mark);
  if (folded) ssa_dce(s, order, n);
}

/* ---- Register allocation ---- */

/* Hardware registers 0-15 are RAX..R15, 16-31 XMM0..XMM15. R10, R11, XMM14
   and XMM15 stay free for the emitter; RSP and RBP hold the frame. */
static const unsigned char ssa_gp_order[] = {X_RAX, X_RCX, X_RDX, X_RSI, X_RDI, X_R8, X_R9,
                                             X_RBX, X_R12, X_R13, X_R14, X_R15};
static const unsigned char ssa_arguments[] = {X_RDI, X_RSI, X_RDX, X_RCX, X_R8, X_R9};
/* AArch64: x14-x17 are emitter scratch, x18 is the platform register, x29 and
   x30 hold the frame; v29-v31 are floating scratch, and v8-v15 (callee
   saved) are not allocated. */
static const unsigned char a64_gp_order[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
                                             19, 20, 21, 22, 23, 24, 25, 26, 27, 28};
static const unsigned char a64_fp_order[] = {0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28};
#define A64_CALLER_SAVED (UINT64_C(0x7ffff) | UINT64_C(0xff) << X_XMM0 | UINT64_C(0xffff0000) << X_XMM0)
#define A64_CALLEE_SAVED (UINT64_C(0x1ff80000))
/* Microsoft x64: four callee-saved registers fit the caller's home area,
   where the prologue saves them; XMM3-XMM5 are scratch and XMM6-XMM15 stay
   untouched. */
static const unsigned char win64_gp_order[] = {X_RAX, X_RCX, X_RDX, X_R8, X_R9, X_RSI, X_RDI, X_RBX, X_R12};
static const unsigned char win64_home[] = {X_RSI, X_RDI, X_RBX, X_R12};
#define WIN64_CALLER_SAVED ((UINT64_C(1) << X_RAX) | (UINT64_C(1) << X_RCX) | (UINT64_C(1) << X_RDX) | (UINT64_C(1) << X_R8) | \
                            (UINT64_C(1) << X_R9) | (UINT64_C(1) << X_R10) | (UINT64_C(1) << X_R11) | UINT64_C(0x3f) << X_XMM0)
/* RISC-V: a0-a7 and s1-s11 are allocated; t0-t6 are emitter scratch and s0
   is the frame pointer. Floating: ft0-ft7, fa0-fa7 and ft8; ft9-ft11 are scratch. */
static const unsigned char rv_gp_order[] = {10, 11, 12, 13, 14, 15, 16, 17, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
static const unsigned char rv_fp_order[] = {0, 1, 2, 3, 4, 5, 6, 7, 10, 11, 12, 13, 14, 15, 16, 17, 28};
#define RV_CALLER_SAVED (UINT64_C(0xf003fce2) | (UINT64_C(0xf003fcff) << X_XMM0))
#define RV_CALLEE_SAVED (UINT64_C(0x0ffc0200))
/* Register an argument location names on this target. */
static int ssa_location_register(const BackendContext *ctx, int location) {
  if (location == SSA_RESULT_POINTER) return 8;
  if (location == SSA_TARGET) return ctx->a64 ? 9 : ctx->rv64 ? 28 : X_RAX;
  if (ctx->win64) { static const unsigned char order[] = {X_RCX, X_RDX, X_R8, X_R9}; return location >= 8 ? X_XMM0 + location - 8 : order[location & 3]; }
  if (ctx->rv64) return location >= 16 ? X_XMM0 + 10 + location - 16 : location >= 8 ? X_XMM0 + 10 + location - 8 : 10 + location;
  if (location >= 8) return X_XMM0 + location - 8;
  return ctx->a64 ? location : ssa_arguments[location];
}
#define SSA_CALLER_SAVED ((UINT64_C(1) << X_RAX) | (UINT64_C(1) << X_RCX) | (UINT64_C(1) << X_RDX) | (UINT64_C(1) << X_RSI) | \
                          (UINT64_C(1) << X_RDI) | (UINT64_C(1) << X_R8) | (UINT64_C(1) << X_R9) | (UINT64_C(1) << X_R10) | \
                          (UINT64_C(1) << X_R11) | UINT64_C(0xffff) << X_XMM0)
static uint64_t ssa_caller_saved(const BackendContext *ctx) {
  return ctx->a64 ? A64_CALLER_SAVED : ctx->rv64 ? RV_CALLER_SAVED : ctx->win64 ? WIN64_CALLER_SAVED : SSA_CALLER_SAVED;
}
/* A register clobber at position. A saveable one is an unprotected call:
   a value may keep a clobbered register across it when the call saves and
   restores that register around itself, at cost per crossing. */
typedef struct { uint32_t position; uint64_t mask; uint32_t block, value; uint64_t cost; bool saveable; } SsaClobber;
/* A value the call at `call` saves before itself and restores after. */
typedef struct { uint32_t call, value; int32_t slot; } SsaSave;

/* Hardware register of result part aux: 0 and 1 the integer result
   registers, X_XMM0 + n floating result register n. */
static int ssa_result_register(const BackendContext *ctx, int64_t aux) {
  if (ctx->rv64) return aux >= X_XMM0 ? (int)aux + 10 : 10 + (int)aux;
  if (aux >= X_XMM0 || ctx->a64) return (int)aux;
  return aux == 0 ? X_RAX : aux == 1 ? X_RDX : X_RCX;
}
/* Whether a value occupies a register or slot (constants and frame
   addresses are rematerialized at each use). */
static bool ssa_located(const Ssa *s, const SsaValue *v) {
  bool constant = v->op == SO_CONST && v->cls == SC_INT && !v->retain_constant;
  return !v->dead && v->cls != SC_NONE && !constant && !ssa_remat_sym(s, v) && v->op != SO_FRAME && !v->fused;
}
static uint64_t ssa_clobbers(Ssa *s, const SsaValue *v) {
  if (v->op == SO_ASM) return s->asm_blocks[v->aux].clobbers;
  if (s->ctx->a64 && (v->op == SO_VLOOP || v->op == SO_SVECTOR)) return A64_CALLER_SAVED;
  if ((s->ctx->a64 || s->ctx->rv64) && v->op != SO_CALL && v->op != SO_PANIC) return 0;
  switch (v->op) {
  case SO_VLOOP: return SSA_CALLER_SAVED;
  case SO_CALL: case SO_PANIC:
    return s->ctx->a64 ? A64_CALLER_SAVED : s->ctx->rv64 ? RV_CALLER_SAVED : s->ctx->win64 ? WIN64_CALLER_SAVED : SSA_CALLER_SAVED;
  case SO_DIV: case SO_REM: case SO_MULH: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RDX;
  case SO_MULO: return v->aux2 ? 0 : UINT64_C(1) << X_RAX | UINT64_C(1) << X_RDX;
  case SO_SHL: case SO_SHR: case SO_SAR: {
    uint64_t c;
    return ssa_is_const(s, v->b, &c) || s->ctx->bmi2 ? 0 : UINT64_C(1) << X_RCX;
  }
  case SO_COPYMEM: return v->aux > 64 ? (UINT64_C(1) << X_RCX | UINT64_C(1) << X_RSI | UINT64_C(1) << X_RDI) : UINT64_C(1) << X_RCX;
  /* rep stosb (ssa_zero_memory): over 4096 bytes, or over 256 with
     --no-float, which has no 16-byte store loop. */
  case SO_ZEROMEM:
    return v->aux > 4096 || (v->aux > 256 && s->ctx->no_float) ? (UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDI) : 0;
  case SO_FILLMEM: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDI;
  case SO_SUM:
  case SO_AXPY:
  case SO_BYTE_COUNT: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDX |
                            UINT64_C(1) << X_R10 | UINT64_C(1) << X_R11;
  case SO_SVECTOR: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDX |
                          UINT64_C(1) << X_R8 | UINT64_C(1) << X_R9 | UINT64_C(1) << X_R10 | UINT64_C(1) << X_R11;
  case SO_COPYN: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RSI | UINT64_C(1) << X_RDI |
                        UINT64_C(1) << X_R11;
  case SO_SIMD: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDX;
  case SO_SIMD_CMP: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RDX;
  case SO_VOP: return v->aux2 == DYN_OP_NEG && dyn_simd_is_float((DynType)v->aux) ? (UINT64_C(1) << X_RAX) : 0;
  default: return 0;
  }
}
/* Loop depth from the control flow, as LLVM's LoopInfo has it: the number of
   natural loops, each a header with back edges, that contain the block. A
   one-shot loop, such as the frame of an inlined call, never branches back
   and adds nothing. */
static void ssa_loop_depths(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  uint32_t *seen = ssa_temp_zero(s, (size_t)(s->block_count + 1) * (sizeof(uint32_t)));
  if (!work || !seen) { return; }
  for (uint32_t i = 0; i < n; ++i) s->blocks[order[i]].loop_depth = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t header = order[i];
    SsaBlock *h = &s->blocks[header];
    uint32_t top = 0, mark = i + 1;
    for (uint32_t p = 0; p < h->preds.count; ++p) {
      uint32_t pred = h->preds.items[p];
      if (s->blocks[pred].order >= h->order && seen[pred] != mark) { seen[pred] = mark; work[top++] = pred; }
    }
    if (!top) continue;
    seen[header] = mark;
    ++h->loop_depth;
    while (top) {
      uint32_t x = work[--top];
      ++s->blocks[x].loop_depth;
      for (uint32_t p = 0; p < s->blocks[x].preds.count; ++p) {
        uint32_t pred = s->blocks[x].preds.items[p];
        if (seen[pred] != mark && s->blocks[pred].reachable) { seen[pred] = mark; work[top++] = pred; }
      }
    }
  }
  
}
/* Static block frequency in the way LLVM estimates it without a profile: a
   block every path from which ends in a failure exit is cold. The entry
   block never is. */
static void ssa_mark_cold(Ssa *s, const uint32_t *order, uint32_t n) {
  for (uint32_t i = 0; i < n; ++i) s->blocks[order[i]].cold = false;
  /* With a profile, so is a block that never ran in training, and every
     block it dominates: order is a reverse postorder, so a block's
     dominator comes before it. */
  for (uint32_t i = 1; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    uint32_t idom = block->idom;
    block->cold = block->profile_cold || (idom < s->block_count && idom != order[0] && s->blocks[idom].cold);
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t i = n; i-- > 1;) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->cold) continue;
      bool now = block->kind == SB_EXIT;
      uint32_t count = ssa_successors(s, block);
      if (!now && count && block->kind != SB_RETURN) {
        now = true;
        for (uint32_t j = 0; j < count && now; ++j) {
          uint32_t succ = ssa_successor(s, block, j);
          now = succ != UINT32_MAX && s->blocks[succ].cold;
        }
      }
      if (now) { block->cold = true; changed = true; }
    }
  }
}
/* Relative execution cost of a block: 8x per loop level, 1 when cold. */
static uint64_t ssa_block_cost(const SsaBlock *b) {
  if (b->cold) return 1;
  return UINT64_C(16) << (3 * (b->loop_depth < 5 ? b->loop_depth : 5));
}
typedef struct { uint32_t block, pos; } SsaDeadUse;
typedef struct {
  Ssa *s;
  const uint32_t *order; uint32_t n;
  uint32_t *block_start, *block_end;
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
  uint32_t *dead_used, *dead_seen, *dead_work;
  uint32_t dead_stamp;
  bool dead_indexed;
} SsaAlloc;
/* value holds reg inside its loop. evicted, when not UINT32_MAX, held reg
   through the loop without a use there: it goes to evicted_slot at the
   preheader and comes back at each exit. carried marks a phi of the loop's
   header: its back edges write reg alone, so each exit stores reg to the
   phi's slot. cache_member rows hold 1 for a loop block and 2 for an exit. */
typedef struct SsaCache { uint32_t value, preheader, evicted; int reg; int32_t evicted_slot; bool carried; } SsaCache;
/* Whether id is used in block at or after position. */
static bool ssa_used_from(SsaAlloc *a, uint32_t block, uint32_t position, uint32_t id) {
  Ssa *s = a->s;
  SsaBlock *b = &s->blocks[block];
  if (b->control == (int32_t)id || b->control2 == (int32_t)id || b->control3 == (int32_t)id || b->control4 == (int32_t)id)
    return true;
  for (uint32_t k = 0; k < b->values.count; ++k) {
    uint32_t user = b->values.items[k];
    SsaValue *u = &s->values[user];
    if (u->dead || (!u->fused && u->start < position)) continue;
    uint32_t n = ssa_operands(s, user, ssa_slots, SSA_MAX_OPERANDS);
    for (uint32_t j = 0; j < n; ++j)
      if (*ssa_slots[j] == (int32_t)id) return true;
  }
  return false;
}
/* Whether clobber i takes reg from value id. */
static bool ssa_clobber_hits(SsaAlloc *a, uint32_t i, unsigned reg, uint32_t id) {
  if (!(a->clobbers[i].mask >> reg & 1)) return false;
  SsaBlock *b = &a->s->blocks[a->clobbers[i].block];
  return !(b->kind == SB_EXIT && id != UINT32_MAX && !ssa_used_from(a, a->clobbers[i].block, a->clobbers[i].position, id));
}
static uint32_t ssa_first_clobber(SsaAlloc *a, uint32_t start) {
  uint32_t low = 0, high = a->clobber_count;
  while (low < high) { uint32_t mid = (low + high) / 2; if (a->clobbers[mid].position <= start) low = mid + 1; else high = mid; }
  return low;
}
/* Cost of keeping reg across (start, end) by saving it around each call
   that clobbers it, or UINT64_MAX when another clobber takes it. */
static uint64_t ssa_save_cost(SsaAlloc *a, unsigned reg, uint32_t start, uint32_t end, uint32_t id) {
  uint64_t cost = 0;
  for (uint32_t i = ssa_first_clobber(a, start); i < a->clobber_count && a->clobbers[i].position < end; ++i) {
    if (!ssa_clobber_hits(a, i, reg, id)) continue;
    if (!a->clobbers[i].saveable) return UINT64_MAX;
    cost += 2 * a->clobbers[i].cost;
  }
  return cost;
}
static bool ssa_clobbered(SsaAlloc *a, unsigned reg, uint32_t start, uint32_t end, uint32_t id) {
  /* Any clobber of reg strictly inside (start, end)? Clobbers are sorted.
     A clobber in a failure exit block, which never continues, only matters
     when the value is still used there. Without this, a cold cleanup call
     on a check's failure path keeps hot loop values out of caller-saved
     registers. */
  uint32_t low = 0, high = a->clobber_count;
  while (low < high) { uint32_t mid = (low + high) / 2; if (a->clobbers[mid].position <= start) low = mid + 1; else high = mid; }
  for (uint32_t i = low; i < a->clobber_count && a->clobbers[i].position < end; ++i) {
    if (!(a->clobbers[i].mask >> reg & 1)) continue;
    SsaBlock *b = &a->s->blocks[a->clobbers[i].block];
    if ((b->kind == SB_EXIT || b->kind == SB_RETURN) && id != UINT32_MAX &&
        !ssa_used_from(a, a->clobbers[i].block, a->clobbers[i].position, id)) continue;
    return true;
  }
  return false;
}
/* Live intervals: each value's definition through its last use, widened to
   the end of every block it is live out of. */
static bool ssa_intervals(SsaAlloc *a) {
  Ssa *s = a->s;
  uint32_t position = 0;
  a->block_start = ssa_keep(s, s->block_count * sizeof(uint32_t));
  a->block_end = ssa_keep(s, s->block_count * sizeof(uint32_t));
  uint32_t *stamp = ssa_temp_zero(s, (size_t)(s->block_count) * (sizeof(uint32_t)));
  uint32_t *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  if (!a->block_start || !a->block_end || !stamp || !work) { return false; }
  uint32_t clobber_capacity = 0;
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    a->block_start[b] = position;
    position += 2;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->op == SO_PHI) { v->start = v->end = a->block_start[b]; continue; }
      v->start = v->end = position;
      uint64_t mask = ssa_clobbers(s, v);
      if (mask) {
        a->clobbers = ssa_grow(s, a->clobbers, &clobber_capacity, a->clobber_count + 1, sizeof(SsaClobber));
        if (s->failed) { return false; }
        uint64_t cost = ssa_block_cost(block);
        a->clobbers[a->clobber_count++] = (SsaClobber){position, mask, b, block->values.items[k], cost,
                                                       v->op == SO_CALL && !v->cond};
      }
      position += 2;
    }
    a->block_end[b] = position;
    position += 2;
  }
  /* Each use extends the interval of its operand. */
  typedef struct { uint32_t value, block; } SsaLiveIn;
  SsaLiveIn *live = NULL; uint32_t live_count = 0, live_capacity = 0;
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    for (uint32_t k = 0; k <= block->values.count; ++k) {
      int32_t operands[SSA_MAX_OPERANDS]; uint32_t count = 0, at;
      int32_t phi = -1;
      if (k < block->values.count) {
        uint32_t id = block->values.items[k];
        SsaValue *v = &s->values[id];
        uint32_t c = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t j = 0; j < c; ++j) operands[count++] = *ssa_slots[j];
        at = v->start;
        if (v->op == SO_PHI) phi = (int32_t)id;
        if (v->fused) at = a->block_end[b];
      } else {
        if (block->kind == SB_IF || block->kind == SB_RETURN || block->kind == SB_SWITCH) {
          if (block->control >= 0) operands[count++] = block->control;
          if (block->control2 >= 0) operands[count++] = block->control2;
          if (block->control3 >= 0) operands[count++] = block->control3;
          if (block->control4 >= 0) operands[count++] = block->control4;
        }
        at = a->block_end[b];
      }
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = operands[j];
        if (op < 0) continue;
        SsaValue *o = &s->values[op];
        /* Where the use happens: phi operands at the end of their predecessor. */
        uint32_t use_block = phi >= 0 ? block->preds.items[j] : b;
        uint32_t use_at = phi >= 0 ? a->block_end[use_block] : at;
        if (use_at > o->end) o->end = use_at;
        if (use_block == o->block) continue;
        if (phi >= 0) {
          /* Live out of the predecessor itself. */
          if (a->block_end[use_block] > o->end) o->end = a->block_end[use_block];
        }
        /* Live into use_block: walked below, grouped by value. */
        if (live_count == live_capacity) {
          uint32_t capacity = live_capacity ? 2 * live_capacity : 256;
          live = ssa_grow_temp(s, live, &live_capacity, capacity, sizeof(*live));
          if (s->failed) return false;
        }
        live[live_count++] = (SsaLiveIn){(uint32_t)op, use_block};
      }
    }
  }
  /* Walk predecessors back to each definition. Interval ends only grow, so
     the order is free: grouping a value's uses lets one stamp per value skip
     every block an earlier walk for the same value already covered. */
  uint32_t *first = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(uint32_t)));
  SsaLiveIn *sorted = ssa_temp(s, (live_count ? live_count : 1) * sizeof(*sorted));
  if (!first || !sorted) { ssa_out_of_memory(s); return false; }
  for (uint32_t i = 0; i < live_count; ++i) ++first[live[i].value + 1];
  for (uint32_t v = 0; v < s->value_count; ++v) first[v + 1] += first[v];
  for (uint32_t i = 0; i < live_count; ++i) sorted[first[live[i].value]++] = live[i];
  for (uint32_t i = 0; i < live_count; ++i) {
    SsaValue *o = &s->values[sorted[i].value];
    uint32_t visit = sorted[i].value + 1, use_block = sorted[i].block, top = 0;
    if (stamp[use_block] == visit) continue;
    stamp[use_block] = visit; work[top++] = use_block;
    while (top) {
      uint32_t x = work[--top];
      if (x == o->block) continue;
      SsaBlock *xb = &s->blocks[x];
      for (uint32_t p = 0; p < xb->preds.count; ++p) {
        uint32_t pred = xb->preds.items[p];
        if (a->block_end[pred] > o->end) o->end = a->block_end[pred];
        if (stamp[pred] != visit) { stamp[pred] = visit; work[top++] = pred; }
      }
    }
  }
  
  return true;
}
static bool ssa_two_address(const SsaValue *v) {
  switch (v->op) {
  case SO_ADD: case SO_SUB: case SO_ADDO: case SO_SUBO: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR: case SO_SHL: case SO_SHR:
  case SO_SAR: case SO_NEG: case SO_NOT: case SO_EXT: case SO_LEA: case SO_VOP: return !v->dead;
  default: return false;
  }
}
/* Register preferences that remove moves: phis and their operands share a
   register, two-address results reuse their first operand's, and values
   headed to or from fixed registers prefer them. */
/* The register an #asm operand would best take now that the function is
   simplified: a parameter's arrival register for an input, the result
   register for an output the function returns; -1 for none. */
static int asm_preference(SsaAlloc *a, const struct SsaAsm *info, const SsaValue *v, uint32_t hole, int32_t output) {
  Ssa *s = a->s;
  if (info->input[hole] >= 0) {
    int32_t at = (int32_t)s->lists[v->list + (uint32_t)info->input[hole]];
    for (unsigned depth = 0; depth < 8 && at >= 0; ++depth) {
      const SsaValue *x = &s->values[at];
      if (x->op == SO_PARAM) return ssa_location_register(s->ctx, (int)x->aux);
      if (x->op == SO_COPY || (x->op == SO_EXT && x->a >= 0 && s->values[x->a].end == x->start)) { at = x->a; continue; }
      if (x->op == SO_PHI && x->count) {
        int32_t first = (int32_t)s->lists[x->list];
        bool same = true;
        for (uint32_t p = 1; p < x->count; ++p) same = same && (int32_t)s->lists[x->list + p] == first;
        if (same) { at = first; continue; }
      }
      break;
    }
  }
  if (output >= 0) {
    for (uint32_t i = 0; i < a->n; ++i) {
      const SsaBlock *block = &s->blocks[a->order[i]];
      if (block->kind != SB_RETURN || block->control < 0) continue;
      int32_t at = block->control;
      for (unsigned depth = 0; depth < 4 && at >= 0 && at != output; ++depth) {
        const SsaValue *x = &s->values[at];
        at = x->op == SO_EXT || x->op == SO_COPY ? x->a : -1;
      }
      if (at == output) return ssa_result_register(s->ctx, 0);
    }
  }
  return -1;
}
/* Chooses each #asm block's operand registers again, now that copies and
   trivial phis are gone: a value stays in the register it is in where it
   can, so free register choice costs no moves. Holes keep distinct
   registers (or the register they share), so the text means the same. */
static void ssa_asm_assign(SsaAlloc *a) {
  Ssa *s = a->s;
  if (!s->asm_count) return;
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->dead || v->op != SO_ASM) continue;
      struct SsaAsm *info = &s->asm_blocks[v->aux];
      const DynIrExpr *x = &s->ir->expressions[info->expression];
      uint32_t holes = x->item_count;
      uint8_t pool[32];
      size_t pool_count = asm_pool(s->ctx, pool);
      uint64_t taken = info->taken;
      int16_t chosen[32];
      /* The outputs follow their SO_ASM; each belongs to the hole group
         whose register it was written in. */
      int32_t output[32];
      for (uint32_t h = 0; h < holes; ++h) chosen[h] = -1, output[h] = -1;
      for (uint32_t j = k + 1; j < block->values.count; ++j) {
        uint32_t id = block->values.items[j];
        if (s->values[id].op != SO_ASM_OUT || s->values[id].a != (int32_t)block->values.items[k]) break;
        for (uint32_t h = 0; h < holes; ++h)
          if (info->leader[h] >= 0 && info->values[h].reg == s->values[id].aux) output[info->leader[h]] = (int32_t)id;
      }
      for (uint32_t h = 0; h < holes; ++h) {
        if (info->leader[h] != (int8_t)h) continue;
        int pref = asm_preference(a, info, v, h, output[h]);
        for (uint32_t j = h + 1; j < holes && pref < 0; ++j)
          if (info->leader[j] == (int8_t)h) pref = asm_preference(a, info, v, j, output[h]);
        bool allowed = false;
        for (size_t p = 0; p < pool_count; ++p) allowed = allowed || pool[p] == pref;
        if (pref >= 0 && allowed && !(taken >> pref & 1)) {
          chosen[h] = (int16_t)pref;
          taken |= UINT64_C(1) << pref;
        }
      }
      size_t next = 0;
      for (uint32_t h = 0; h < holes; ++h) {
        if (info->leader[h] != (int8_t)h || chosen[h] >= 0) continue;
        while (next < pool_count && (taken >> pool[next] & 1)) ++next;
        if (next == pool_count) return; /* cannot happen: the builder found as many */
        chosen[h] = pool[next];
        taken |= UINT64_C(1) << pool[next];
      }
      uint64_t clobbers = info->written;
      for (uint32_t h = 0; h < holes; ++h) {
        if (info->values[h].as != ASM_OPERAND_REG) continue;
        if (info->leader[h] >= 0) {
          int16_t reg = chosen[info->leader[h]];
          info->values[h].reg = reg;
          if (info->input[h] >= 0) info->input_reg[info->input[h]] = (uint8_t)reg;
        }
        clobbers |= UINT64_C(1) << info->values[h].reg;
      }
      for (uint32_t h = 0; h < holes; ++h)
        if (output[h] >= 0) s->values[output[h]].aux = chosen[h];
      if (info->call) clobbers |= ssa_caller_saved(s->ctx);
      info->clobbers = clobbers;
      /* ssa_intervals recorded the builder's registers; the allocator must
         see the ones chosen here, or a value may live in a register this
         block now writes (a parameter's arrival register, say). */
      for (uint32_t c = 0; c < a->clobber_count; ++c)
        if (a->clobbers[c].value == block->values.items[k]) a->clobbers[c].mask = clobbers;
    }
  }
}
static void ssa_hints(SsaAlloc *a) {
  Ssa *s = a->s;
  ssa_asm_assign(a);
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      switch (v->op) {
      case SO_PHI:
        for (uint32_t p = 0; p < v->count; ++p) {
          int32_t op = (int32_t)s->lists[v->list + p];
          SsaValue *o = &s->values[op];
          if (o->op == SO_CONST || o->op == SO_FRAME || ssa_remat_sym(s, o)) continue;
          if (o->start < v->start) {
            if (v->hint == -1 || (o->op == SO_PHI && s->values[v->hint].op != SO_PHI)) v->hint = op;
          } else if (o->hint == -1) o->hint = (int32_t)id;
        }
        break;
      case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR: case SO_SHL: case SO_SHR:
      case SO_SAR: case SO_NEG: case SO_NOT: case SO_EXT: case SO_ADDO: case SO_SUBO: case SO_FADD: case SO_FSUB:
      case SO_FMUL: case SO_FDIV: case SO_FNEG: case SO_MATH: case SO_LEA: case SO_VPAIR: case SO_VPACK: case SO_VOP:
        if (v->hint == -1 && v->a >= 0 && s->values[v->a].op != SO_CONST && s->values[v->a].op != SO_FRAME &&
            !ssa_remat_sym(s, &s->values[v->a]) &&
            s->values[v->a].end == v->start)
          v->hint = v->a;
        break;
      case SO_PARAM:
        v->hint = -2 - ssa_location_register(s->ctx, (int)v->aux);
        break;
      case SO_RESULT: if (v->aux < X_X87) v->hint = -2 - ssa_result_register(s->ctx, v->aux); break;
      case SO_ASM:
        for (uint32_t p = 0; p < v->count; ++p) {
          int32_t op = (int32_t)s->lists[v->list + p];
          SsaValue *o = &s->values[op];
          if (o->hint != -1 || o->end != v->start || o->op == SO_CONST || o->op == SO_FRAME || ssa_remat_sym(s, o)) continue;
          o->hint = -2 - (int32_t)s->asm_blocks[v->aux].input_reg[p];
        }
        break;
      case SO_ASM_OUT: v->hint = -2 - (int32_t)v->aux; break;
      case SO_DIV: v->hint = -2 - X_RAX; break;
      case SO_MULH: v->hint = -2 - X_RDX; break;
      case SO_REM: v->hint = -2 - X_RDX; break;
      case SO_CALL:
        for (uint32_t p = 0; p < v->count; ++p) {
          int32_t op = (int32_t)s->lists[v->list + 3 * p], location = (int32_t)s->lists[v->list + 3 * p + 1];
          SsaValue *o = &s->values[op];
          if (o->hint != -1 || o->end != v->start || location >= SSA_STACK) continue;
          o->hint = -2 - ssa_location_register(s->ctx, location);
        }
        break;
      default: break;
      }
    }
    if (block->kind == SB_RETURN && block->control >= 0) {
      SsaValue *r = &s->values[block->control];
      if (r->hint == -1) r->hint = -2 - ssa_result_register(s->ctx, r->cls == SC_F64 || r->cls == SC_F32 ? X_XMM0 : 0);
    }
  }
  /* A phi's next value is often a short two-address chain, such as
     `at = (at + 1) & mask`: (at + 1) dies into the AND that the phi takes
     along its back edge. The whole chain prefers the phi's register, so the
     phi's hole may begin at the chain's first value (ssa_phi_chain). */
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *p = &s->values[id];
      if (p->op != SO_PHI || p->dead) continue;
      for (uint32_t j = 0; j < p->count; ++j) {
        int32_t at = (int32_t)s->lists[p->list + j];
        for (unsigned depth = 0; depth < 4 && at >= 0; ++depth) {
          SsaValue *v = &s->values[at];
          if (v->hint != (int32_t)id || !ssa_two_address(v) || v->a < 0 || v->a == (int32_t)id) break;
          SsaValue *x = &s->values[v->a];
          if (x->hint != -1 || !ssa_two_address(x) || x->end != v->start || x->block != v->block) break;
          x->hint = (int32_t)id;
          at = v->a;
        }
      }
      /* Conditional update inside a loop: `p = phi(init, q)` where `q = phi(p, upd)`.
         Hint `upd` to `p` so both `upd` and `q` can coalesce into `p`'s register. */
      for (uint32_t j = 0; j < p->count; ++j) {
        uint32_t qid = s->lists[p->list + j];
        SsaValue *q = &s->values[qid];
        if (q->op != SO_PHI || q->dead || q->hint != (int32_t)id) continue;
        for (uint32_t m = 0; m < q->count; ++m) {
          uint32_t op = s->lists[q->list + m];
          if (op == id) continue;
          SsaValue *ov = &s->values[op];
          if (ov->hint == -1 && !ov->dead && ov->op != SO_PHI && ov->op != SO_CONST &&
              ov->op != SO_FRAME && !ssa_remat_sym(s, ov))
            ov->hint = (int32_t)id;
        }
      }
    }
  }
}
/* Whether the allocator may assign a register on this target. */
static bool ssa_allocatable(const BackendContext *ctx, unsigned reg) {
  const unsigned char *list; unsigned count, id = reg;
  if (reg >= X_XMM0) {
    id = reg - X_XMM0;
    if (ctx->a64) { list = a64_fp_order; count = sizeof(a64_fp_order); }
    else if (ctx->rv64) { list = rv_fp_order; count = sizeof(rv_fp_order); }
    else return id < (ctx->win64 ? 3u : 13u);
  } else if (ctx->a64) { list = a64_gp_order; count = ctx->winarm64 ? 14 : sizeof(a64_gp_order); }
  else if (ctx->win64) { list = win64_gp_order; count = sizeof(win64_gp_order); }
  else if (ctx->rv64) { list = rv_gp_order; count = sizeof(rv_gp_order); }
  else { list = ssa_gp_order; count = sizeof(ssa_gp_order); }
  for (unsigned i = 0; i < count; ++i) if (list[i] == id) return true;
  return false;
}
/* qsort has no context argument in C11; emission is single-threaded per context. */
static _Thread_local SsaValue *ssa_sort_values;
static int ssa_sort_start(const void *x, const void *y) {
  const SsaValue *v = ssa_sort_values;
  uint32_t a = *(const uint32_t *)x, b = *(const uint32_t *)y;
  if (v[a].start != v[b].start) return v[a].start < v[b].start ? -1 : 1;
  return a < b ? -1 : a > b;
}
static int ssa_save_order(const void *x, const void *y) {
  const SsaSave *a = x, *b = y;
  if (a->call != b->call) return a->call < b->call ? -1 : 1;
  return a->value < b->value ? -1 : a->value > b->value;
}
/* Whether value v, the operand phi p takes along a loop's back edge, may
   share p's register although p's interval covers v's. A single interval
   cannot show the hole after v where p is dead, as LLVM's segmented live
   ranges do: from v to the back edge nothing reads p and nothing leaves the
   loop or jumps back into it before v, so the register holds v there and p
   again everywhere else, the phi move becomes nothing. */
static bool ssa_dead_over(SsaAlloc *a, uint32_t w, uint32_t from, uint32_t to);
static bool ssa_phi_hole(SsaAlloc *a, uint32_t phi, uint32_t id, const bool *saved) {
  Ssa *s = a->s;
  SsaValue *p = &s->values[phi], *v = &s->values[id];
  if (p->op != SO_PHI || p->block == v->block) return false;
  if (v->op == SO_PHI) {
    /* A merge phi (e.g. `if cond { count += 1 }`) may share an outer loop phi's
       register only when EVERY incoming operand is already in `p->reg` (so
       ssa_phi_moves emits zero moves in predecessors). */
    for (uint32_t m = 0; m < v->count; ++m) {
      uint32_t op = s->lists[v->list + m];
      if (op == phi) continue;
      if (s->values[op].reg != p->reg || (saved && saved[op])) return false;
    }
  }
  SsaBlock *header = &s->blocks[p->block];
  /* id is the back-edge operand, a two-address chain into it, or feeds a merge
     phi that is the back-edge operand (e.g. `if cond { x += 1 }`). */
  uint32_t operand = id;
  bool reached = false;
  for (unsigned depth = 0; depth < 4; ++depth) {
    for (uint32_t j = 0; j < p->count; ++j)
      if (s->lists[p->list + j] == operand) { reached = true; break; }
    if (reached) break;
    SsaBlock *block = &s->blocks[s->values[operand].block];
    uint32_t next = UINT32_MAX;
    for (uint32_t k = 0; k < block->values.count && next == UINT32_MAX; ++k) {
      SsaValue *u = &s->values[block->values.items[k]];
      if (ssa_two_address(u) && u->a == (int32_t)operand && u->hint == (int32_t)phi && u->start == s->values[operand].end)
        next = block->values.items[k];
    }
    if (next == UINT32_MAX) {
      /* Check if `operand` feeds a merge SO_PHI `q` that is a back-edge operand of `phi`. */
      for (uint32_t j = 0; j < p->count && next == UINT32_MAX; ++j) {
        uint32_t qid = s->lists[p->list + j];
        SsaValue *q = &s->values[qid];
        if (q->op != SO_PHI || q->dead || q->hint != (int32_t)phi) continue;
        for (uint32_t m = 0; m < q->count; ++m)
          if (s->lists[q->list + m] == operand) { next = qid; break; }
      }
    }
    if (next == UINT32_MAX) return false;
    operand = next;
  }
  if (!reached) {
    for (uint32_t j = 0; j < p->count; ++j)
      if (s->lists[p->list + j] == operand) { reached = true; break; }
    if (!reached) return false;
  }
  uint32_t latch = UINT32_MAX;
  for (uint32_t j = 0; j < p->count; ++j)
    if (s->lists[p->list + j] == operand) {
      if (latch != UINT32_MAX) return false;
      latch = header->preds.items[j];
    }
  if (latch == UINT32_MAX || a->block_end[latch] < v->start) return false;
  uint32_t from = v->start, to = a->block_end[latch];
  if (to - from > 4096) return false;
  bool need_dead_check = v->end > to;
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    bool inside = a->block_end[b] > from && a->block_start[b] <= to;
    if (inside) {
      if (block->kind != SB_PLAIN && block->kind != SB_IF) return false;
      for (uint32_t j = 0; j < ssa_successors(s, block); ++j) {
        uint32_t next = ssa_successor(s, block, j);
        if (next != p->block && !(a->block_start[next] > from && a->block_start[next] <= to))
          need_dead_check = true;
      }
    }
    /* No read of p inside the hole. */
    for (uint32_t k = 0; k <= block->values.count; ++k) {
      int32_t operands[SSA_MAX_OPERANDS]; uint32_t count = 0; bool is_phi = false; uint32_t at = a->block_end[b];
      if (k < block->values.count) {
        uint32_t user = block->values.items[k];
        SsaValue *u = &s->values[user];
        if (u->dead) continue;
        uint32_t c = ssa_operands(s, user, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t j = 0; j < c; ++j) operands[count++] = *ssa_slots[j];
        is_phi = u->op == SO_PHI;
        at = u->fused ? a->block_end[b] : u->start;
        if ((u->op == SO_CALL || u->op == SO_PANIC) && u->cond) at = u->start + 1;
      } else {
        if (block->control >= 0) operands[count++] = block->control;
        if (block->control2 >= 0) operands[count++] = block->control2;
        if (block->control3 >= 0) operands[count++] = block->control3;
        if (block->control4 >= 0) operands[count++] = block->control4;
      }
      for (uint32_t j = 0; j < count; ++j) {
        if (operands[j] != (int32_t)phi) continue;
        uint32_t use = is_phi ? a->block_end[block->preds.items[j]] : at;
        if (use > from && use <= to) return false;
      }
    }
  }
  if (need_dead_check) {
    uint32_t check_to = v->end > to ? v->end : to;
    if (!ssa_dead_over(a, phi, from, check_to)) return false;
  }
  /* No call or other clobber in the hole: a save of p there would restore
     over v. */
  for (uint32_t c = ssa_first_clobber(a, from); c < a->clobber_count && a->clobbers[c].position <= to; ++c)
    if (ssa_clobber_hits(a, c, (unsigned)p->reg, phi)) return false;
  return true;
}
/* Whether w holds nothing anyone reads over positions [from, to]: no use of
   w lies in that range or later in the blocks it covers, and no path from
   those blocks reaches a use of w without first passing w's definition (SSA
   values are defined once, so a path through it sees a new value). A
   single interval cannot show such a hole; LLVM's segmented live ranges
   can. Bounded: large functions answer no. */
/* Build per-value use lists once per allocation for ssa_dead_over. */
static bool ssa_dead_index(SsaAlloc *a) {
  Ssa *s = a->s;
  a->dead_indexed = true;
  uint32_t vc = s->value_count, bc = s->block_count;
  uint32_t *off = ssa_keep_zero(s, (size_t)(vc + 1) * sizeof(uint32_t));
  uint32_t *used = ssa_keep_zero(s, (size_t)(bc + 1) * sizeof(uint32_t));
  uint32_t *seen = ssa_keep_zero(s, (size_t)(bc + 1) * sizeof(uint32_t));
  uint32_t *work = ssa_keep(s, (size_t)(bc + 1) * sizeof(uint32_t));
  if (!off || !used || !seen || !work) return false;
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *u = &s->values[id];
      if (u->dead) continue;
      uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = *ssa_slots[j];
        if (op >= 0) ++off[op + 1];
      }
    }
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned j = 0; j < 4; ++j) if (controls[j] >= 0) ++off[controls[j] + 1];
  }
  for (uint32_t v = 0; v < vc; ++v) off[v + 1] += off[v];
  uint32_t total = off[vc];
  SsaDeadUse *uses = ssa_keep(s, (size_t)(total ? total : 1) * sizeof(SsaDeadUse));
  SsaMark cur_mark = ssa_mark(s);
  uint32_t *cur = ssa_temp(s, (size_t)(vc + 1) * sizeof(uint32_t));
  if (!uses || !cur) { ssa_rewind(s, cur_mark); return false; }
  memcpy(cur, off, (size_t)(vc + 1) * sizeof(uint32_t));
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *u = &s->values[id];
      if (u->dead) continue;
      uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      bool phi = u->op == SO_PHI;
      uint32_t at = u->fused ? a->block_end[b] : u->start;
      if ((u->op == SO_CALL || u->op == SO_PANIC) && u->cond) at = u->start + 1;
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = *ssa_slots[j];
        if (op < 0) continue;
        uint32_t user = phi ? block->preds.items[j] : b;
        uint32_t position = phi ? a->block_end[user] : at;
        uses[cur[op]++] = (SsaDeadUse){user, position};
      }
    }
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    uint32_t bend = a->block_end[b];
    for (unsigned j = 0; j < 4; ++j)
      if (controls[j] >= 0) uses[cur[controls[j]]++] = (SsaDeadUse){b, bend};
  }
  ssa_rewind(s, cur_mark);
  a->dead_use_off = off;
  a->dead_uses = uses;
  a->dead_used = used;
  a->dead_seen = seen;
  a->dead_work = work;
  a->dead_stamp = 0;
  return true;
}
static bool ssa_dead_over(SsaAlloc *a, uint32_t w, uint32_t from, uint32_t to) {
  Ssa *s = a->s;
  if (s->block_count > 4096) return false;
  if (!a->dead_indexed) ssa_dead_index(a);
  if (!a->dead_use_off) return false;
  uint32_t home = s->values[w].block;
  uint32_t stamp = ++a->dead_stamp;
  if (!stamp) {
    memset(a->dead_used, 0, (size_t)(s->block_count + 1) * sizeof(uint32_t));
    memset(a->dead_seen, 0, (size_t)(s->block_count + 1) * sizeof(uint32_t));
    stamp = a->dead_stamp = 1;
  }
  uint32_t *used = a->dead_used, *seen = a->dead_seen, *work = a->dead_work;
  const SsaDeadUse *uses = a->dead_uses;
  for (uint32_t k = a->dead_use_off[w], kend = a->dead_use_off[w + 1]; k < kend; ++k) {
    uint32_t user = uses[k].block, position = uses[k].pos;
    /* The value itself may read w at its start, before it writes. */
    if (position > from && position <= to) return false;
    used[user] = stamp;
    /* A use after the range, in a block the range covers, still reads w. */
    if (position > to && a->block_start[user] <= to) return false;
  }
  uint32_t lo = 0, hi = a->n;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (a->block_end[a->order[mid]] < from) lo = mid + 1; else hi = mid;
  }
  uint32_t top = 0;
  for (uint32_t i = lo; i < a->n; ++i) {
    uint32_t b = a->order[i];
    if (a->block_start[b] > to) break;
    for (uint32_t j = 0; j < ssa_successors(s, &s->blocks[b]); ++j) {
      uint32_t next = ssa_successor(s, &s->blocks[b], j);
      if (seen[next] != stamp) { seen[next] = stamp; work[top++] = next; }
    }
  }
  while (top) {
    uint32_t b = work[--top];
    if (b == home) continue; /* w is defined again before any read */
    if (used[b] == stamp) return false;
    for (uint32_t j = 0; j < ssa_successors(s, &s->blocks[b]); ++j) {
      uint32_t next = ssa_successor(s, &s->blocks[b], j);
      if (seen[next] != stamp) { seen[next] = stamp; work[top++] = next; }
    }
  }
  return true;
}
typedef struct {
  uint32_t lo, hi, index;
  uint8_t kind; /* 0 = spilled value, 1 = call-save entry */
} SsaSpillItem;
static int ssa_spill_item_order(const void *x, const void *y) {
  const SsaSpillItem *a = x, *b = y;
  if (a->lo != b->lo) return a->lo < b->lo ? -1 : 1;
  if (a->hi != b->hi) return a->hi < b->hi ? -1 : 1;
  if (a->kind != b->kind) return a->kind < b->kind ? -1 : 1;
  return a->index < b->index ? -1 : a->index > b->index;
}
static bool ssa_allocate(SsaAlloc *a) {
  Ssa *s = a->s;
  uint32_t *list = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t)), count = 0;
  uint32_t *active = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t)), actives = 0;
  uint64_t *weight = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(uint64_t)));
  bool *saved = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(bool)));
  /* shares[v]: the phi whose register v holds through that phi's hole, plus one. */
  uint32_t *shares = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(uint32_t)));
  if (!list || !active || !weight || !saved || !shares) {
    return false;
  }
  /* Weight actual uses in loops; cap the depth estimate. */
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *b = &s->blocks[a->order[i]];
    uint64_t cost = ssa_block_cost(b);
    if (b->control >= 0) weight[b->control] += cost;
    for (uint32_t k = 0; k < b->values.count; ++k) {
      uint32_t id = b->values.items[k];
      if (s->values[id].dead) continue;
      uint32_t n = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < n; ++j)
        if (*ssa_slots[j] >= 0) weight[*ssa_slots[j]] += cost;
    }
  }
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      v->reg = v->slot = -1;
      if (ssa_located(s, v)) list[count++] = id;
    }
  }
  ssa_sort_values = s->values;
  qsort(list, count, sizeof(uint32_t), ssa_sort_start);
  uint32_t owner[64];
  for (unsigned r = 0; r < 64; ++r) owner[r] = UINT32_MAX;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = list[i];
    SsaValue *v = &s->values[id];
    /* Expire intervals that ended before this one starts. */
    uint32_t kept = 0;
    for (uint32_t j = 0; j < actives; ++j) {
      SsaValue *w = &s->values[active[j]];
      if (w->end < v->start || (w->end == v->start && v->op != SO_PHI)) {
        if (w->reg >= 0 && owner[w->reg] == active[j]) {
          /* The phi whose hole this value filled has the register back. */
          uint32_t back = shares[active[j]] ? shares[active[j]] - 1 : UINT32_MAX;
          owner[w->reg] = back != UINT32_MAX && s->values[back].reg == w->reg && s->values[back].end > v->start ? back : UINT32_MAX;
        }
      }
      else active[kept++] = active[j];
    }
    actives = kept;
    bool floating = ssa_float_class(v->cls);
    int chosen = -1;
    /* Hints: >= 0 another value's register, <= -2 register -2 - hint. */
    int want = v->hint >= 0 ? s->values[v->hint].reg : v->hint <= -2 ? -2 - v->hint : -1;
    if (want >= 0 && !ssa_allocatable(s->ctx, (unsigned)want)) want = -1;
    if (want >= 0 && (want >= X_XMM0) == floating && owner[want] == UINT32_MAX &&
        !ssa_clobbered(a, (unsigned)want, v->start, v->end, id))
      chosen = want;
    /* The back-edge operand of a phi may fill the phi's hole. */
    if (chosen < 0 && want >= 0 && v->hint >= 0 && owner[want] == (uint32_t)v->hint && !saved[v->hint] &&
        (want >= X_XMM0) == floating && !ssa_clobbered(a, (unsigned)want, v->start, v->end, id) &&
        ssa_phi_hole(a, (uint32_t)v->hint, id, saved)) {
      chosen = want;
      shares[id] = (uint32_t)v->hint + 1;
    }
    /* The register's owner may be dead where this value lives (a hole in
       its interval): share it, and hand it back when this value ends. A phi
       never takes a hole: its moves write the register in predecessors,
       before its interval starts. */
    if (chosen < 0 && want >= 0 && (want >= X_XMM0) == floating && owner[want] != UINT32_MAX &&
        v->op != SO_PHI && owner[want] != id && !saved[owner[want]] && !shares[owner[want]] &&
        s->values[owner[want]].reg == want && !ssa_clobbered(a, (unsigned)want, v->start, v->end, id) &&
        ssa_dead_over(a, owner[want], v->start, v->end)) {
      chosen = want;
      shares[id] = owner[want] + 1;
    }
    if (chosen >= 0) {}
    else if (floating) {
      unsigned count = s->ctx->a64 ? sizeof(a64_fp_order) : s->ctx->rv64 ? sizeof(rv_fp_order) : s->ctx->win64 ? 3 : 13;
      for (unsigned j = 0; j < count && chosen < 0; ++j) {
        unsigned r = X_XMM0 + (s->ctx->a64 ? a64_fp_order[j] : s->ctx->rv64 ? rv_fp_order[j] : j);
        if (owner[r] == UINT32_MAX && !ssa_clobbered(a, r, v->start, v->end, id)) chosen = (int)r;
      }
    } else {
      const unsigned char *gp = s->ctx->a64 ? a64_gp_order : s->ctx->rv64 ? rv_gp_order : s->ctx->win64 ? win64_gp_order : ssa_gp_order;
      unsigned count = s->ctx->a64 ? (s->ctx->winarm64 ? 14 : sizeof(a64_gp_order)) : s->ctx->rv64 ? sizeof(rv_gp_order)
                     : s->ctx->win64 ? sizeof(win64_gp_order) : sizeof(ssa_gp_order);
      for (unsigned j = 0; j < count && chosen < 0; ++j) {
        unsigned r = gp[j];
        if (owner[r] == UINT32_MAX && !ssa_clobbered(a, r, v->start, v->end, id)) chosen = (int)r;
      }
    }
    if (chosen < 0 && v->op != SO_PHI && a->block_start && a->block_end && a->n <= 512 && ssa_pass_on("hole_share")) {
      /* Generalized dead-hole sharing: reuse any register whose active owner
         is dead across [v->start, v->end] before paying call saves or spills. */
      const unsigned char *regs = floating
        ? (s->ctx->a64 ? a64_fp_order : s->ctx->rv64 ? rv_fp_order : NULL)
        : (s->ctx->a64 ? a64_gp_order : s->ctx->rv64 ? rv_gp_order : s->ctx->win64 ? win64_gp_order : ssa_gp_order);
      unsigned rcount = floating
        ? (s->ctx->a64 ? sizeof(a64_fp_order) : s->ctx->rv64 ? sizeof(rv_fp_order) : s->ctx->win64 ? 3u : 13u)
        : (s->ctx->a64 ? (s->ctx->winarm64 ? 14u : sizeof(a64_gp_order)) : s->ctx->rv64 ? sizeof(rv_gp_order)
           : s->ctx->win64 ? sizeof(win64_gp_order) : sizeof(ssa_gp_order));
      for (unsigned j = 0; j < rcount && chosen < 0; ++j) {
        unsigned r = floating ? (X_XMM0 + (regs ? regs[j] : j)) : regs[j];
        uint32_t own = owner[r];
        if (own == UINT32_MAX || own == id || saved[own] || shares[own]) continue;
        if (s->values[own].reg != (int)r || ssa_clobbered(a, r, v->start, v->end, id)) continue;
        if (s->values[own].op == SO_PHI) {
          SsaBlock *pb = &s->blocks[s->values[own].block];
          bool hits_edge = false;
          for (uint32_t p = 0; p < pb->preds.count; ++p) {
            uint32_t pe = a->block_end[pb->preds.items[p]];
            if (pe >= v->start && pe <= v->end) { hits_edge = true; break; }
          }
          if (hits_edge) continue;
        }
        SsaMark hole_mark = ssa_mark(s);
        bool dead = ssa_dead_over(a, own, v->start, v->end);
        ssa_rewind(s, hole_mark);
        if (dead) {
          chosen = (int)r;
          shares[id] = own + 1;
        }
      }
    }
    if (chosen < 0) {
      /* A caller-saved register saved around the calls it crosses, when
         that costs less than reloading the value at every use. */
      uint64_t best = weight[id] + 1;
      for (unsigned r = 0; r < 64; ++r) {
        if (owner[r] != UINT32_MAX || (r >= X_XMM0) != floating || !ssa_allocatable(s->ctx, r)) continue;
        uint64_t cost = ssa_save_cost(a, r, v->start, v->end, id);
        if (cost < best) { best = cost; chosen = (int)r; }
      }
      if (chosen >= 0) saved[id] = true;
    }
    if (chosen < 0) {
      /* Spill weight as LLVM's greedy allocator defines it: uses scaled by
         block frequency over the length of the interval. The value of the
         lowest density spills, which may be the incoming one. A constant
         that can be rematerialized at each use spills before any regular
         value, ordered by its own use density so repeatedly used wide loop
         constants stay in registers ahead of single-use ones. */
      int victim = -1;
      bool x64_remat = !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32;
      bool v_remat = v->op == SO_CONST || (x64_remat && v->op == SO_SYMBOL && v->aux2 != SYM_TLS);
      double v_density = (double)weight[id] / (double)(v->end - v->start + 1);
      double lowest = v_remat ? -1.0 / (1.0 + v_density) : v_density;
      for (uint32_t j = 0; j < actives; ++j) {
        SsaValue *w = &s->values[active[j]];
        if (w->reg < 0 || (w->reg >= X_XMM0) != floating || ssa_clobbered(a, (unsigned)w->reg, v->start, v->end, id)) continue;
        /* A shared register stays with both of its values. */
        if (shares[active[j]] || owner[w->reg] != active[j]) continue;
        bool w_remat = w->op == SO_CONST || (x64_remat && w->op == SO_SYMBOL && w->aux2 != SYM_TLS);
        double w_density = (double)weight[active[j]] / (double)(w->end - w->start + 1);
        double density = w_remat ? -1.0 / (1.0 + w_density) : w_density;
        if (density < lowest || (density == lowest && victim >= 0 && w->end > s->values[active[victim]].end)) {
          lowest = density; victim = (int)j;
        }
      }
      if (victim >= 0) {
        SsaValue *w = &s->values[active[victim]];
        chosen = w->reg;
        w->reg = -1;
        active[victim] = active[--actives];
      }
    }
    if (chosen >= 0) {
      v->reg = chosen;
      owner[chosen] = id;
      active[actives++] = id;
    }
  }
  /* Spill slots and callee-saved registers. */
  bool reuse_slots = ssa_pass_on("spill_reuse");
  uint32_t spilled_count = 0;
  for (uint32_t i = 0; i < count; ++i) {
    SsaValue *v = &s->values[list[i]];
    bool remat_ok = v->op == SO_CONST ||
                    (!s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32 &&
                     v->op == SO_SYMBOL && v->aux2 != SYM_TLS);
    if (v->reg < 0 && remat_ok && v->retain_constant) v->retain_constant = false;
    else if (v->reg < 0) {
      if (reuse_slots) { v->slot = -2; ++spilled_count; }
      else { v->slot = (int32_t)a->spill_slots; a->spill_slots += ssa_class_slots(v->cls); }
    } else if (s->ctx->a64 ? (A64_CALLEE_SAVED >> v->reg & 1) : s->ctx->rv64 ? (RV_CALLEE_SAVED >> v->reg & 1)
                         : s->ctx->win64 ? (v->reg == X_RSI || v->reg == X_RDI || v->reg == X_RBX || v->reg == X_R12)
                         : (v->reg == X_RBX || (v->reg >= X_R12 && v->reg <= X_R15)))
      a->used_callee |= UINT64_C(1) << v->reg;
  }
  /* Callee-saved registers an #asm writes are preserved like allocated ones. */
  for (uint32_t i = 0; i < s->value_count; ++i) {
    const SsaValue *v = &s->values[i];
    if (v->op != SO_ASM || v->dead) continue;
    uint64_t callee = s->ctx->a64 ? A64_CALLEE_SAVED : s->ctx->rv64 ? RV_CALLEE_SAVED : s->ctx->win64
        ? (UINT64_C(1) << X_RSI | UINT64_C(1) << X_RDI | UINT64_C(1) << X_RBX | UINT64_C(1) << X_R12 |
           UINT64_C(1) << X_R13 | UINT64_C(1) << X_R14 | UINT64_C(1) << X_R15)
        : (UINT64_C(1) << X_RBX | UINT64_C(1) << X_R12 | UINT64_C(1) << X_R13 | UINT64_C(1) << X_R14 | UINT64_C(1) << X_R15);
    a->used_callee |= s->asm_blocks[v->aux].clobbers & callee;
  }
  /* Each saved value gets an entry at every call it crosses. */
  uint32_t save_capacity = 0;
  for (uint32_t i = 0; i < count && !s->failed; ++i) {
    uint32_t id = list[i];
    SsaValue *v = &s->values[id];
    if (!saved[id] || v->reg < 0) continue;
    int32_t slot = -1;
    if (!reuse_slots) { slot = (int32_t)a->spill_slots; a->spill_slots += ssa_class_slots(v->cls); }
    for (uint32_t c = ssa_first_clobber(a, v->start); c < a->clobber_count && a->clobbers[c].position < v->end; ++c) {
      if (!ssa_clobber_hits(a, c, (unsigned)v->reg, id)) continue;
      a->saves = ssa_grow(s, a->saves, &save_capacity, a->save_count + 1, sizeof(SsaSave));
      if (s->failed) break;
      a->saves[a->save_count++] = (SsaSave){a->clobbers[c].value, id, slot};
    }
  }
  /* Left-edge interval coloring for spill slots: non-overlapping spilled values
     and per-call save entries reuse the same stack slots, shrinking frames. */
  if (reuse_slots && !s->failed && (spilled_count || a->save_count)) {
    uint32_t total = spilled_count + a->save_count;
    SsaMark spill_mark = ssa_mark(s);
    SsaSpillItem *items = ssa_temp(s, (size_t)total * sizeof(SsaSpillItem));
    uint32_t *slot_end = ssa_temp(s, (size_t)total * 4 * sizeof(uint32_t));
    if (!items || !slot_end) { ssa_out_of_memory(s); return false; }
    uint32_t item_count = 0;
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t id = list[i];
      SsaValue *v = &s->values[id];
      if (v->slot != -2) continue;
      uint32_t lo = v->start, hi = v->end;
      if (v->op == SO_PHI && v->block < s->block_count && a->block_start && a->block_end) {
        SsaBlock *pb = &s->blocks[v->block];
        bool has_back = false;
        for (uint32_t p = 0; p < pb->preds.count; ++p) {
          uint32_t pe = a->block_end[pb->preds.items[p]];
          if (pe < lo) lo = pe;
          if (pe > hi) hi = pe;
          if (pe >= v->start) has_back = true;
        }
        /* A carried loop-header phi (ssa_cache_loops) stores back to its slot
           at the start of every loop exit block. */
        if (has_back) {
          uint32_t loop_hi = hi;
          for (uint32_t bi = 0; bi < a->n; ++bi) {
            uint32_t b = a->order[bi];
            if (a->block_start[b] < v->start || a->block_end[b] > loop_hi) continue;
            SsaBlock *bb = &s->blocks[b];
            uint32_t sc = ssa_successors(s, bb);
            for (uint32_t si = 0; si < sc; ++si) {
              uint32_t succ = ssa_successor(s, bb, si);
              if (succ < s->block_count && a->block_start[succ] > hi) hi = a->block_start[succ];
            }
          }
        }
      }
      items[item_count++] = (SsaSpillItem){lo, hi, id, 0};
    }
    for (uint32_t k = 0; k < a->save_count; ++k) {
      uint32_t call_id = a->saves[k].call;
      uint32_t lo = s->values[call_id].start, hi = lo;
      SsaBlock *cb = &s->blocks[s->values[call_id].block];
      /* ssa_call_emit stores all trailing SO_RESULTs before reloading saves. */
      for (uint32_t j = 0; j < cb->values.count; ++j) {
        if (cb->values.items[j] != call_id) continue;
        while (j + 1 < cb->values.count) {
          SsaValue *r = &s->values[cb->values.items[j + 1]];
          if (r->op != SO_RESULT || r->a != (int32_t)call_id) break;
          if (r->start > hi) hi = r->start;
          ++j;
        }
        break;
      }
      items[item_count++] = (SsaSpillItem){lo, hi, k, 1};
    }
    if (item_count > 1) qsort(items, item_count, sizeof(SsaSpillItem), ssa_spill_item_order);
    for (uint32_t i = 0; i < item_count; ++i) {
      uint8_t cls = items[i].kind == 0 ? s->values[items[i].index].cls
                                       : s->values[a->saves[items[i].index].value].cls;
      uint32_t need = ssa_class_slots(cls);
      uint32_t chosen_slot = UINT32_MAX;
      for (uint32_t sl = 0; sl + need <= a->spill_slots; ++sl) {
        bool free_run = true;
        for (uint32_t j = 0; j < need; ++j)
          if (slot_end[sl + j] >= items[i].lo) { free_run = false; break; }
        if (free_run) { chosen_slot = sl; break; }
      }
      if (chosen_slot == UINT32_MAX) {
        chosen_slot = a->spill_slots;
        a->spill_slots += need;
      }
      for (uint32_t j = 0; j < need; ++j) slot_end[chosen_slot + j] = items[i].hi;
      if (items[i].kind == 0) s->values[items[i].index].slot = (int32_t)chosen_slot;
      else a->saves[items[i].index].slot = (int32_t)chosen_slot;
    }
    ssa_rewind(s, spill_mark);
  }
  if (a->save_count > 1) qsort(a->saves, a->save_count, sizeof(SsaSave), ssa_save_order);
  return !s->failed;
}

/* Live range splitting around loops, in the spirit of LLVM's region
   splitting. A value spilled for its whole interval, defined before a loop
   and used in it, gets a register of its own through the loop when one is
   free there and no call in the loop takes it: the preheader loads it once
   and every use in the loop reads the register. SSA values never change,
   so the slot stays valid and the loop's exits need no stores.

   A phi of the loop's header, such as a counter that later calls push out
   of registers, is carried the same way: the preheader loads the entry
   value, back edges move the next value into the register, and each exit,
   entered from the loop alone, stores the register to the phi's slot.
   Critical edges are split, so loops with breaks have such exits too. */
enum { SSA_CACHES = 64 };
static bool ssa_cache_free(SsaAlloc *a, unsigned reg, const bool *member, uint32_t preheader,
                           uint32_t from, uint32_t to, uint32_t except) {
  Ssa *s = a->s;
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    if (!member[b] && b != preheader) continue;
    uint32_t bstart = a->block_start[b], bend = a->block_end[b];
    if (b == preheader) bstart = bend;
    for (uint32_t k = 0; k < s->blocks[b].values.count; ++k) {
      uint32_t id = s->blocks[b].values.items[k];
      SsaValue *w = &s->values[id];
      if (id != except && w->reg == (int)reg && !w->dead && w->start <= bend && w->end >= bstart) return false;
    }
  }
  /* Also check values defined outside the loop that are live across any loop block. */
  for (uint32_t id = 0; id < s->value_count; ++id) {
    SsaValue *w = &s->values[id];
    if (id == except || w->reg != (int)reg || w->dead) continue;
    if (w->end < from || w->start > to) continue;
    if (w->block < s->block_count && member[w->block]) return false;
    for (uint32_t b = 0; b < s->block_count; ++b) {
      if (!member[b] || !s->blocks[b].reachable) continue;
      if (w->start <= a->block_end[b] && w->end >= a->block_start[b]) return false;
    }
  }
  for (uint32_t c = 0; c < a->cache_count; ++c) {
    if (a->caches[c].reg != (int)reg) continue;
    if (a->caches[c].evicted == except && except != UINT32_MAX) continue;
    for (uint32_t i = 0; i < a->n; ++i) {
      uint32_t b = a->order[i];
      if (!member[b] && b != preheader) continue;
      if (a->cache_member[(size_t)c * s->block_count + b] || b == a->caches[c].preheader) return false;
    }
  }
  /* Only clobbers strictly inside loop member blocks can clobber a loop-cached reg. */
  uint32_t low = 0, high = a->clobber_count;
  while (low < high) { uint32_t mid = (low + high) / 2; if (a->clobbers[mid].position <= from) low = mid + 1; else high = mid; }
  for (uint32_t i = low; i < a->clobber_count && a->clobbers[i].position < to; ++i) {
    if (!(a->clobbers[i].mask >> reg & 1)) continue;
    if (member[a->clobbers[i].block]) return false;
  }
  return true;
}
/* Whether a carried phi's register is free at the start of every exit, where
   it is stored: a phi of the exit itself would already hold it. */
static bool ssa_exits_free(SsaAlloc *a, const bool *exit_block, int reg) {
  Ssa *s = a->s;
  for (uint32_t b = 0; b < s->block_count; ++b) {
    if (!exit_block[b]) continue;
    SsaBlock *block = &s->blocks[b];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *w = &s->values[block->values.items[k]];
      if (w->op != SO_PHI) break;
      if (!w->dead && w->reg == reg) return false;
    }
  }
  return true;
}
/* A spilled value used more than once in a block reloads its slot at every
   use: the JSON decoder read its cursor from the stack a dozen times on its
   fast path, spilled for living across calls further on. Splitting its
   range there, LLVM's local splitting, gives each run of uses in a block a
   register that no other value holds and no clobber touches over the run:
   one load before the first use, then the register. The slot stays the
   value's home, so nothing is stored back. x86-64 release code only. */
/* defined: the split starts at the value's definition, which then writes the
   register and stores it to the slot once, instead of reloading it. */
typedef struct SsaSplit { uint32_t value, block, first, last; int reg; bool defined, stored; } SsaSplit;
typedef struct { uint32_t start, end; } SsaSpan;
typedef struct { uint32_t value, position; } SsaUse;
static int ssa_use_order(const void *x, const void *y) {
  const SsaUse *a = x, *b = y;
  if (a->value != b->value) return a->value < b->value ? -1 : 1;
  return a->position < b->position ? -1 : a->position > b->position;
}
static int ssa_split_order(const void *x, const void *y) {
  const SsaSplit *a = x, *b = y;
  return a->first < b->first ? -1 : a->first > b->first;
}
static int ssa_span_order(const void *x, const void *y) {
  const SsaSpan *a = x, *b = y;
  return a->start < b->start ? -1 : a->start > b->start;
}
static bool ssa_loop_header(Ssa *s, uint32_t b) {
  SsaBlock *block = &s->blocks[b];
  for (uint32_t p = 0; p < block->preds.count; ++p)
    if (s->blocks[block->preds.items[p]].order >= block->order) return true;
  return false;
}
/* Whether a call (or a panic) lies strictly between two positions. */
static bool ssa_call_between(SsaAlloc *a, uint32_t from, uint32_t to) {
  for (uint32_t c = ssa_first_clobber(a, from); c < a->clobber_count && a->clobbers[c].position < to; ++c) {
    uint8_t op = a->s->values[a->clobbers[c].value].op;
    if (op == SO_CALL || op == SO_PANIC) return true;
  }
  return false;
}
static void ssa_local_splits(SsaAlloc *a) {
  Ssa *s = a->s;
  BackendContext *ctx = s->ctx;
  if (ctx->rv32 || ctx->t32 || ctx->debug_mode) return;
  /* DYN_NO_SPLIT=1 turns local splitting off, for tests comparing both. */
  static _Atomic(const char *) env_slot = dyn_env_unread;
  const char *off = dyn_env_once(&env_slot, "DYN_NO_SPLIT");
  if (off && *off && strcmp(off, "0")) return;
  /* Occupied spans per register, by start, with the largest end so far. */
  uint32_t counts[64] = {0}, at[64] = {0};
  for (uint32_t id = 0; id < s->value_count; ++id) {
    SsaValue *v = &s->values[id];
    if (v->reg >= 0 && v->reg < 64 && !v->dead) ++counts[v->reg];
  }
  SsaSpan *spans[64];
  for (unsigned r = 0; r < 64; ++r) {
    spans[r] = counts[r] ? ssa_temp(s, counts[r] * sizeof(SsaSpan)) : NULL;
    if (counts[r] && !spans[r]) { ssa_out_of_memory(s); return; }
  }
  for (uint32_t id = 0; id < s->value_count; ++id) {
    SsaValue *v = &s->values[id];
    if (v->reg >= 0 && v->reg < 64 && !v->dead) spans[v->reg][at[v->reg]++] = (SsaSpan){v->start, v->end};
  }
  for (unsigned r = 0; r < 64; ++r) {
    if (counts[r] > 1) qsort(spans[r], counts[r], sizeof(SsaSpan), ssa_span_order);
    for (uint32_t i = 1; i < counts[r]; ++i) if (spans[r][i].end < spans[r][i - 1].end) spans[r][i].end = spans[r][i - 1].end;
  }
  uint32_t capacity = 0;
  SsaUse *uses_list = NULL;
  uint32_t uses_capacity = 0, uses_count = 0;
  /* Regions: runs of consecutive blocks where each later block is entered
     from the one before it alone, such as a fast path past its checks. A
     register loaded in one of them is still there in the next. */
  bool *cached = ssa_temp_zero(s, (size_t)(s->block_count + 1) * sizeof(bool));
  if (!cached) { ssa_out_of_memory(s); return; }
  for (uint32_t c = 0; c < a->cache_count; ++c)
    for (uint32_t b = 0; b < s->block_count; ++b)
      if (a->cache_member[(size_t)c * s->block_count + b]) cached[b] = true;
  /* Loop caches set and clear their values' registers block by block. */
  bool *cache_value = ssa_temp_zero(s, (size_t)(s->value_count + 1) * sizeof(bool));
  if (!cache_value) { ssa_out_of_memory(s); return; }
  for (uint32_t c = 0; c < a->cache_count; ++c) {
    cache_value[a->caches[c].value] = true;
    if (a->caches[c].evicted != UINT32_MAX) cache_value[a->caches[c].evicted] = true;
  }
  for (uint32_t i = 0; i < a->n && !s->failed;) {
    if (cached[a->order[i]]) { ++i; continue; }
    /* Loop rotation emits a header again at its latches, which then jump to
       the header's successors: a region must not continue past a loop
       header, nor past the comparison after a header of phis. */
    uint32_t end = i + 1;
    while (end < a->n && !cached[a->order[end]] && s->blocks[a->order[end]].preds.count == 1 &&
           s->blocks[a->order[end]].preds.items[0] == a->order[end - 1] &&
           !ssa_loop_header(s, a->order[end - 1]) &&
           !(s->blocks[a->order[end - 1]].preds.count == 1 && ssa_loop_header(s, s->blocks[a->order[end - 1]].preds.items[0])))
      ++end;
    uint32_t head = a->order[i], region_start = a->block_start[head];
    uses_count = 0;
    for (uint32_t r_index = i; r_index < end; ++r_index) {
    uint32_t b = a->order[r_index];
    SsaBlock *block = &s->blocks[b];
    for (uint32_t k = 0; k <= block->values.count; ++k) {
      int32_t operands[SSA_MAX_OPERANDS]; uint32_t count = 0, position;
      if (k < block->values.count) {
        SsaValue *user = &s->values[block->values.items[k]];
        if (user->dead || user->op == SO_PHI) continue;
        uint32_t c = ssa_operands(s, block->values.items[k], ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t j = 0; j < c; ++j) operands[count++] = *ssa_slots[j];
        /* A fused value is emitted by its user, at the latest by the
           terminator: its operands count as used there. */
        position = user->fused ? a->block_end[b] : user->start;
      } else {
        /* The terminator, including phi moves into the successors. */
        int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
        for (unsigned j = 0; j < 4; ++j) if (controls[j] >= 0) operands[count++] = controls[j];
        for (uint32_t j = 0; j < ssa_successors(s, block) && count < SSA_MAX_OPERANDS - 64; ++j) {
          SsaBlock *next = &s->blocks[ssa_successor(s, block, j)];
          for (uint32_t p = 0; p < next->preds.count; ++p) {
            if (next->preds.items[p] != b) continue;
            for (uint32_t q = 0; q < next->values.count && count < SSA_MAX_OPERANDS; ++q) {
              SsaValue *phi = &s->values[next->values.items[q]];
              if (phi->op == SO_PHI && p < phi->count) operands[count++] = (int32_t)s->lists[phi->list + p];
            }
          }
        }
        position = a->block_end[b];
      }
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = operands[j];
        if (op < 0) continue;
        SsaValue *v = &s->values[op];
        if (v->reg >= 0 || v->slot < 0 || v->dead || v->cls == SC_NONE || ssa_vec_class(v->cls) || v->op == SO_CONST || cache_value[op]) continue;
        uses_list = ssa_grow_temp(s, uses_list, &uses_capacity, uses_count + 1, sizeof(SsaUse));
        if (s->failed) return;
        uses_list[uses_count++] = (SsaUse){(uint32_t)op, position};
      }
    }
    }
    if (uses_count > 1) qsort(uses_list, uses_count, sizeof(SsaUse), ssa_use_order);
    for (uint32_t u = 0; u < uses_count;) {
      uint32_t id = uses_list[u].value;
      SsaValue *v = &s->values[id];
      /* Segments: uses with no call between consecutive ones. A register
         that survives calls is rarely free, so each run between calls gets
         its own split, the first one possibly from the definition. */
      bool first_segment = true;
      while (u < uses_count && uses_list[u].value == id) {
        uint32_t from = uses_list[u].position, to = from, n = 1, w = u + 1;
        while (w < uses_count && uses_list[w].value == id &&
               !ssa_call_between(a, to, uses_list[w].position)) { to = uses_list[w].position; ++n; ++w; }
        u = w;
        bool may_define = first_segment;
        first_segment = false;
        /* A definition earlier in this region starts the split. A call result
           starts it at its call, whose emission moves the result into place;
           not past a protected call, whose results arrive in the next block,
           nor from the x87 stack. */
        bool result = v->op == SO_RESULT && v->a >= 0 && !s->values[v->a].cond && v->aux < X_X87 &&
                      s->values[v->a].start >= region_start;
        /* So does an #asm output at its block, which writes it in place
           (ssa_asm_emit) before the output's own position comes. */
        if (v->op == SO_ASM_OUT && v->a >= 0 && s->values[v->a].start >= region_start) result = true;
        bool defined = may_define && v->start >= region_start && v->start < from && v->op != SO_PHI &&
                       ((v->op != SO_RESULT && v->op != SO_ASM_OUT) || result) && v->op != SO_PARAM &&
                       v->op != SO_CALL && !v->fused;
        if (defined && ssa_call_between(a, result ? s->values[v->a].start + 1 : v->start, from)) defined = false;
        if (defined) from = result ? s->values[v->a].start : v->start;
        else if (n < 2 || to == from) continue;
        /* A phi's predecessors write its slot in their phi moves: a split
           holding the phi through one of them would take that write instead. */
        bool written = false;
        if (v->op == SO_PHI) {
          SsaBlock *home = &s->blocks[v->block];
          for (uint32_t p = 0; p < home->preds.count && !written; ++p) {
            uint32_t at = a->block_end[home->preds.items[p]];
            written = at >= from && at <= to;
          }
        }
        if (written) continue;
        bool floating = v->cls == SC_F64 || v->cls == SC_F32;
        int chosen = -1;
        for (unsigned r = floating ? X_XMM0 : 0; r < (floating ? 64u : (unsigned)X_XMM0) && chosen < 0; ++r) {
          /* The first use may itself clobber (a call taking the value as an
             argument), unlike a definition there: include it. */
          if (!ssa_allocatable(ctx, r) || ssa_clobbered(a, r, defined ? from : from - 1, to, id)) continue;
          /* Occupied when some span in r starts by `to` and ends at `from` or later. */
          uint32_t lo = 0, hi = counts[r];
          while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (spans[r][mid].start <= to) lo = mid + 1; else hi = mid; }
          if (lo && spans[r][lo - 1].end >= from) continue;
          /* Nor another split of this region over the same stretch. */
          bool taken = false;
          for (uint32_t q = a->split_count; q-- > 0 && a->splits[q].block == head && !taken;)
            taken = a->splits[q].reg == (int)r && a->splits[q].first <= to && a->splits[q].last >= from;
          if (!taken) chosen = (int)r;
        }
        if (chosen < 0) continue;
        a->splits = ssa_grow(s, a->splits, &capacity, a->split_count + 1, sizeof(SsaSplit));
        if (s->failed) return;
        a->splits[a->split_count++] = (SsaSplit){id, head, from, to, chosen, defined, false};
        if (ctx->a64 ? (A64_CALLEE_SAVED >> chosen & 1) : ctx->rv64 ? (RV_CALLEE_SAVED >> chosen & 1)
            : chosen == X_RBX || (chosen >= X_R12 && chosen <= X_R15) || (ctx->win64 && (chosen == X_RSI || chosen == X_RDI)))
          a->used_callee |= UINT64_C(1) << chosen;
      }
    }
    i = end;
  }
  /* Emission activates splits in order of their first position. */
  if (a->split_count > 1) qsort(a->splits, a->split_count, sizeof(SsaSplit), ssa_split_order);
}
static void ssa_cache_loops(SsaAlloc *a) {
  Ssa *s = a->s;
  uint32_t cache_capacity = a->cache_count, member_capacity = a->cache_count;
  if (s->ctx->rv32 || s->ctx->t32) return;
  bool *member = ssa_temp_zero(s, (size_t)(s->block_count + 1) * (sizeof(bool)));
  uint32_t *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  uint32_t *uses = ssa_temp(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
  bool *exit_block = ssa_temp_zero(s, (size_t)(s->block_count + 1) * (sizeof(bool)));
  if (!member || !work || !uses || !exit_block) { return; }
  /* Innermost loops first: they hold the hottest uses. */
  for (unsigned depth = 6; depth-- > 1 && a->cache_count < SSA_CACHES;) {
    for (uint32_t i = 0; i < a->n && a->cache_count < SSA_CACHES; ++i) {
      uint32_t header = a->order[i];
      SsaBlock *h = &s->blocks[header];
      if (h->loop_depth != depth) continue;
      uint32_t preheader = UINT32_MAX, entries = 0, latches = 0;
      for (uint32_t p = 0; p < h->preds.count; ++p) {
        uint32_t pred = h->preds.items[p];
        if (s->blocks[pred].order < h->order) { preheader = pred; ++entries; } else ++latches;
      }
      if (entries != 1 || !latches || s->blocks[preheader].kind != SB_PLAIN || s->blocks[preheader].succ[0] != header) continue;
      /* The loop: blocks that reach a back edge without passing the header. */
      for (uint32_t b = 0; b < s->block_count; ++b) member[b] = false;
      uint32_t top = 0;
      member[header] = true;
      bool natural = true;
      for (uint32_t p = 0; p < h->preds.count; ++p) {
        uint32_t pred = h->preds.items[p];
        if (pred != preheader && !member[pred]) { member[pred] = true; work[top++] = pred; }
      }
      while (top && natural) {
        uint32_t x = work[--top];
        if (s->blocks[x].order < h->order) natural = false;
        for (uint32_t p = 0; p < s->blocks[x].preds.count; ++p) {
          uint32_t pred = s->blocks[x].preds.items[p];
          if (pred == preheader) natural = false;
          if (!member[pred]) { member[pred] = true; work[top++] = pred; }
        }
      }
      if (!natural) continue;
      /* Exits: blocks outside the loop with a predecessor in it. An eviction
         reloads in each, so each must be entered from the loop alone. */
      bool exits_closed = true;
      for (uint32_t b = 0; b < s->block_count; ++b) exit_block[b] = false;
      for (uint32_t b = 0; b < s->block_count; ++b) {
        if (!member[b] || !s->blocks[b].reachable) continue;
        for (unsigned k = 0; k < ssa_successors(s, &s->blocks[b]); ++k) {
          uint32_t succ = ssa_successor(s, &s->blocks[b], k);
          if (succ == UINT32_MAX || member[succ]) continue;
          exit_block[succ] = true;
          for (uint32_t p = 0; p < s->blocks[succ].preds.count; ++p)
            if (!member[s->blocks[succ].preds.items[p]]) exits_closed = false;
        }
      }
      uint32_t from = a->block_end[preheader], to = 0;
      for (uint32_t b = 0; b < s->block_count; ++b)
        if (member[b] && s->blocks[b].reachable && a->block_end[b] > to) to = a->block_end[b];
      /* Spilled values defined outside and used inside, hottest first. */
      for (uint32_t v = 0; v < s->value_count; ++v) uses[v] = 0;
      for (uint32_t j = 0; j < a->n; ++j) {
        uint32_t b = a->order[j];
        if (!member[b]) continue;
        SsaBlock *block = &s->blocks[b];
        int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
        for (unsigned c = 0; c < 4; ++c) if (controls[c] >= 0) ++uses[controls[c]];
        for (uint32_t k = 0; k < block->values.count; ++k) {
          uint32_t count = ssa_operands(s, block->values.items[k], ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t o = 0; o < count; ++o) if (*ssa_slots[o] >= 0) ++uses[*ssa_slots[o]];
        }
      }
      for (;;) {
        if (a->cache_count >= SSA_CACHES) break;
        int32_t best = -1;
        uint32_t best_uses = 0;
        for (uint32_t id = 0; id < s->value_count; ++id) {
          SsaValue *v = &s->values[id];
          if (uses[id] <= best_uses || v->reg >= 0 || v->slot < 0 || v->dead || ssa_vec_class(v->cls) || !ssa_located(s, v)) continue;
          if (member[v->block]) {
            /* A header phi, unless an inner loop already caches it: that
               cache loads from the slot, which a carried phi leaves stale. */
            bool cached = false;
            for (uint32_t c = 0; c < a->cache_count && !cached; ++c) cached = a->caches[c].value == id;
            if (v->op != SO_PHI || v->block != header || !exits_closed || cached) continue;
          }
          best = (int32_t)id; best_uses = uses[id];
        }
        if (best < 0) break;
        SsaValue *v = &s->values[best];
        bool floating = v->cls == SC_F64 || v->cls == SC_F32;
        bool carried = member[v->block];
        int chosen = -1;
        uint32_t evicted = UINT32_MAX;
        for (unsigned r = 0; r < 64 && chosen < 0; ++r) {
          if ((r >= X_XMM0) != floating || !ssa_allocatable(s->ctx, r)) continue;
          if (ssa_cache_free(a, r, member, preheader, from, to, UINT32_MAX) && (!carried || ssa_exits_free(a, exit_block, (int)r)))
            chosen = (int)r;
        }
        /* Or take the register of a value live through the loop and unused
           in it, when every exit is entered only from the loop. */
        for (uint32_t j = 0; j < a->n && chosen < 0 && exits_closed; ++j) {
          SsaBlock *block = &s->blocks[a->order[j]];
          for (uint32_t k = 0; k < block->values.count && chosen < 0; ++k) {
            uint32_t id = block->values.items[k];
            SsaValue *w = &s->values[id];
            if (w->dead || w->reg < 0 || (w->reg >= X_XMM0) != floating || uses[id] || w->cls != v->cls) continue;
            if (!(w->start < from && w->end > to) || member[w->block]) continue;
            bool busy = false;
            for (uint32_t c = 0; c < a->cache_count && !busy; ++c)
              busy = a->caches[c].value == id || a->caches[c].evicted == id;
            for (uint32_t q = 0; q < a->save_count && !busy; ++q) busy = a->saves[q].value == id;
            /* Nothing else may hold the register inside w's interval, as a
               value filling a hole in it does (ssa_dead_over): the exits
               restore w there. */
            for (uint32_t q = 0; q < s->value_count && !busy; ++q) {
              SsaValue *x = &s->values[q];
              busy = q != id && !x->dead && x->reg == w->reg && x->start <= w->end && x->end >= w->start;
            }
            if (busy || !ssa_cache_free(a, (unsigned)w->reg, member, preheader, from, to, id)) continue;
            if (carried && !ssa_exits_free(a, exit_block, w->reg)) continue;
            chosen = w->reg;
            evicted = id;
          }
        }
        uses[best] = 0;
        if (chosen < 0) continue;
        a->caches = ssa_grow(s, a->caches, &cache_capacity, a->cache_count + 1, sizeof(SsaCache));
        /* One row of block_count bytes per cache. */
        a->cache_member = ssa_grow(s, a->cache_member, &member_capacity, a->cache_count + 1, s->block_count);
        if (s->failed) break;
        a->caches[a->cache_count] = (SsaCache){(uint32_t)best, preheader, evicted, chosen,
                                               evicted == UINT32_MAX ? -1 : (int32_t)a->spill_slots++, carried};
        uint8_t *row = &a->cache_member[(size_t)a->cache_count * s->block_count];
        for (uint32_t b = 0; b < s->block_count; ++b) row[b] = member[b] ? 1 : exit_block[b] ? 2 : 0;
        ++a->cache_count;
        if (chosen >= 0 && (s->ctx->a64 ? (A64_CALLEE_SAVED >> chosen & 1) : s->ctx->rv64 ? (RV_CALLEE_SAVED >> chosen & 1)
                            : s->ctx->win64 ? (chosen == X_RSI || chosen == X_RDI || chosen == X_RBX || chosen == X_R12)
                            : (chosen == X_RBX || (chosen >= X_R12 && chosen <= X_R15))))
          a->used_callee |= UINT64_C(1) << chosen;
      }
    }
  }
  
}
/* ---- x86-64 emission ---- */

typedef struct { int base, index; unsigned scale; int32_t disp; } SsaMemory;
/* Parallel moves between registers, frame slots, outgoing stack slots and
   constants (see ssa_parallel). */
enum { L_REG, L_SLOT, L_OUT, L_CONST, L_FRAME, L_SYM };
typedef struct { uint8_t dst_kind, src_kind, cls; int64_t dst, src; } SsaMove;
typedef struct {
  SsaAlloc *alloc;
  Ssa *s;
  BackendContext *ctx;
  uint32_t frame_bytes, spill_base, save_base;
  uint32_t check_origin, check_pos;
  /* Debug index checks: where the index and the limit are, for the
     failure path to report them. */
  bool check_values;
  SsaMove check_index, check_limit;
  struct { size_t at, target; unsigned kind, origin; uint32_t pos; bool values; SsaMove index, limit; } *stub_uses;
  uint32_t stub_use_count, stub_use_capacity;
  /* Debug information for this emission, applied once the final emission
     succeeds: line rows by statement position, epilogue starts, and where
     the frame is set up. last_pos tracks the statement the code being
     emitted belongs to. */
  struct { size_t pc; const char *path; unsigned line, column; uint32_t pos; bool prologue_end; } *rows; uint32_t row_count, row_capacity;
  size_t *epilogues; uint32_t epilogue_count, epilogue_capacity;
  size_t prologue_pc;
  uint32_t last_pos; unsigned last_line;
  struct { size_t at; uint32_t block; bool short_branch; } *jumps; uint32_t jump_count, jump_capacity;
  /* From a first emission: block and jump offsets from the function start,
     so the final emission can pick short branches. */
  size_t start, *measured_blocks, *measured_jumps; uint32_t measured_jump_count;
  /* x86-64: the line each loop header starts on (0, 16 or 32 bytes); see
     ssa_loop_alignment. */
  uint8_t *header_align;
  unsigned rv_a, rv_b; /* RISC-V: operands of the comparison the next branch tests */
  struct { size_t at, anchor; uint32_t block; } *tables; uint32_t table_count, table_capacity;
  size_t anchor;
  size_t call_end; /* text offset just after the last call instruction */
  int32_t flags_cmp; /* fused SO_CMP whose flags are currently live, or -1 */
  Cond flags_cond;
  bool omit_fp; /* pure zero-frame leaf without calls/checks/stack params */
  bool has_avx2; /* x86-64: function executes 256-bit VEX ops; emit vzeroupper at calls/epilogue */
} SsaEmit;

/* x86-64 floating scratch: XMM13-XMM15, or XMM3-XMM5 on Windows,
   where XMM6-XMM15 are callee-saved. Every user has `ctx` in scope. */
#define SSA_XS1 (ctx->win64 ? X_XMM0 + 5u : X_XMM0 + 15u)
#define SSA_XS2 (ctx->win64 ? X_XMM0 + 4u : X_XMM0 + 14u)
#define SSA_XS3 (ctx->win64 ? X_XMM0 + 3u : X_XMM0 + 13u)
static void x86_rex(BackendContext *ctx, bool w, unsigned reg, unsigned index, unsigned base, bool byte_reg) {
  unsigned rex = 0x40 | (w ? 8 : 0) | (reg >> 3 & 1) << 2 | (index >> 3 & 1) << 1 | (base >> 3 & 1);
  if (rex != 0x40 || byte_reg) byte(ctx, rex);
}
/* ModRM, SIB and displacement for a memory operand. RIP-relative operands
   are written by their callers. */
static void x86_memory_operand(BackendContext *ctx, unsigned reg, SsaMemory m) {
  unsigned base = (unsigned)m.base & 7;
  int32_t disp = m.disp;
  unsigned mode = disp == 0 && base != 5 ? 0 : disp >= -128 && disp <= 127 ? 1 : 2;
  if (m.index >= 0) {
    unsigned scale = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
    byte(ctx, mode << 6 | (reg & 7) << 3 | 4);
    byte(ctx, scale << 6 | ((unsigned)m.index & 7) << 3 | base);
  } else {
    byte(ctx, mode << 6 | (reg & 7) << 3 | base);
    if (base == 4) byte(ctx, 0x24);
  }
  if (mode == 1) byte(ctx, (uint8_t)disp);
  else if (mode == 2) word(ctx, (uint32_t)disp);
}
/* Opcodes of one or two bytes, packed with their length: OP1(0x8b), OP2(0x0f, 0xb6). */
#define OP1(a) ((uint32_t)(a) | 1u << 24)
#define OP2(a, b) ((uint32_t)(a) | (uint32_t)(b) << 8 | 2u << 24)
#define OP3(a, b, c) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | 3u << 24)
static void x86_opcode(BackendContext *ctx, uint32_t opcode) {
  for (unsigned i = 0; i < opcode >> 24; ++i) byte(ctx, opcode >> (8 * i) & 0xff);
}
/* [prefix] REX opcode modrm(mem) */
static void x86_mem_op(BackendContext *ctx, int prefix, bool w, uint32_t opcode, unsigned reg, SsaMemory m, bool byte_reg) {
  if (prefix >= 0) byte(ctx, (unsigned)prefix);
  x86_rex(ctx, w, reg, m.index >= 0 ? (unsigned)m.index : 0, (unsigned)m.base, byte_reg && reg >= 4 && reg < 8);
  x86_opcode(ctx, opcode);
  x86_memory_operand(ctx, reg, m);
}
static void x86_reg_op(BackendContext *ctx, int prefix, bool w, uint32_t opcode, unsigned reg, unsigned rm, bool byte_reg) {
  if (prefix >= 0) byte(ctx, (unsigned)prefix);
  x86_rex(ctx, w, reg, 0, rm, byte_reg && ((reg >= 4 && reg < 8) || (rm >= 4 && rm < 8)));
  x86_opcode(ctx, opcode);
  byte(ctx, 0xc0 | (reg & 7) << 3 | (rm & 7));
}
static void x86_vex3(BackendContext *ctx, unsigned map, bool w, unsigned pp, bool l256,
                     unsigned reg, unsigned vvvv, unsigned index, unsigned base) {
  byte(ctx, 0xc4);
  byte(ctx, (uint8_t)((((reg >> 3) ^ 1u) << 7) | (((index >> 3) ^ 1u) << 6) |
                      (((base >> 3) ^ 1u) << 5) | (map & 0x1fu)));
  byte(ctx, (uint8_t)(((w ? 1u : 0u) << 7) | (((~vvvv) & 0xfu) << 3) |
                      ((l256 ? 1u : 0u) << 2) | (pp & 3u)));
}
static void x86_vex_mem(BackendContext *ctx, unsigned map, bool w, unsigned pp, bool l256,
                        unsigned reg, unsigned vvvv, uint8_t opcode, SsaMemory m) {
  x86_vex3(ctx, map, w, pp, l256, reg, vvvv, m.index >= 0 ? (unsigned)m.index : 0, (unsigned)m.base);
  byte(ctx, opcode);
  x86_memory_operand(ctx, reg, m);
}
static void x86_vex_reg(BackendContext *ctx, unsigned map, bool w, unsigned pp, bool l256,
                        unsigned reg, unsigned vvvv, uint8_t opcode, unsigned rm) {
  x86_vex3(ctx, map, w, pp, l256, reg, vvvv, 0, rm);
  byte(ctx, opcode);
  byte(ctx, (uint8_t)(0xc0 | ((reg & 7) << 3) | (rm & 7)));
}
static void x86_mov(BackendContext *ctx, unsigned to, unsigned from) {
  if (to == from) return;
  if (to >= X_XMM0 && from >= X_XMM0) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), to - X_XMM0, from - X_XMM0, false); /* movaps */
  else if (to >= X_XMM0) x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), to - X_XMM0, from, false); /* movq xmm, r64 */
  else if (from >= X_XMM0) x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x7e), from - X_XMM0, to, false); /* movq r64, xmm */
  else x86_reg_op(ctx, -1, true, OP1(0x89), from, to, false);
}
static void x86_vmov(BackendContext *ctx, unsigned to, unsigned from, uint8_t cls) {
  if (to == from) return;
  if (cls == SC_V256 && to >= X_XMM0 && from >= X_XMM0)
    x86_vex_reg(ctx, 1, false, 0, true, to - X_XMM0, 0, 0x28, from - X_XMM0); /* vmovaps ymm, ymm */
  else x86_mov(ctx, to, from);
}
static void x86_move_immediate(BackendContext *ctx, unsigned reg, uint64_t n) {
  if (reg >= X_XMM0) {
    if (!n) { x86_reg_op(ctx, -1, false, OP2(0x0f, 0x57), reg - X_XMM0, reg - X_XMM0, false); return; } /* xorps */
    x86_move_immediate(ctx, X_R10, n);
    x86_mov(ctx, reg, X_R10);
    return;
  }
  if (!n) { x86_reg_op(ctx, -1, false, OP1(0x31), reg, reg, false); return; } /* xor r32, r32 */
  if (n <= UINT32_MAX) { if (reg >= 8) byte(ctx, 0x41); byte(ctx, 0xb8 + (reg & 7)); word(ctx, (uint32_t)n); return; }
  if ((int64_t)n >= INT32_MIN && (int64_t)n <= INT32_MAX) {
    x86_reg_op(ctx, -1, true, OP1(0xc7), 0, reg, false); word(ctx, (uint32_t)n); return;
  }
  byte(ctx, 0x48 | (reg >> 3 & 1)); byte(ctx, 0xb8 + (reg & 7)); immediate(ctx, n);
}
static void x86_vmove_zero(BackendContext *ctx, unsigned reg, uint8_t cls) {
  if (cls == SC_V256 && reg >= X_XMM0)
    x86_vex_reg(ctx, 1, false, 0, true, reg - X_XMM0, reg - X_XMM0, 0x57, reg - X_XMM0); /* vxorps ymm, ymm, ymm */
  else x86_move_immediate(ctx, reg, 0);
}
static bool ssa_imm32(Ssa *s, int32_t id, int32_t *out) {
  uint64_t c;
  if (!ssa_is_const(s, id, &c) || (int64_t)c < INT32_MIN || (int64_t)c > INT32_MAX) return false;
  *out = (int32_t)c;
  return true;
}
static SsaMemory ssa_slot_memory(SsaEmit *e, const SsaValue *v) {
  uint32_t extra = ssa_class_slots(v->cls) - 1;
  return (SsaMemory){X_RBP, -1, 1, (int32_t)(e->spill_base - 8 * ((uint32_t)v->slot + extra))};
}
static void x86_emit_symbol(BackendContext *ctx, unsigned d, const SsaValue *v) {
  bool got = v->aux2 != SYM_LOCAL && !ctx->win64; /* COFF has no GOT */
  x86_rex(ctx, true, d, 0, 0, false);
  byte(ctx, got ? 0x8b : 0x8d); byte(ctx, 0x05 | (d & 7) << 3);
  relocate(ctx, (unsigned)v->aux, got ? R_X86_64_GOTPCREL : R_X86_64_PC32, got ? -4 : (int64_t)v->c - 4);
  word(ctx, 0);
}
/* A register holding the value: its own, or `scratch` after a reload. */
static unsigned ssa_get(SsaEmit *e, int32_t id, unsigned scratch) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  SsaValue *v = &s->values[id];
  if (v->op == SO_CONST && !ssa_located(s, v)) {
    bool fl = ssa_float_class(v->cls);
    if (fl && scratch < X_XMM0) scratch = SSA_XS1;
    if (ssa_vec_class(v->cls) && !v->aux) x86_vmove_zero(ctx, scratch, v->cls);
    else x86_move_immediate(ctx, scratch, (uint64_t)v->aux);
    return scratch;
  }
  if (v->op == SO_FRAME) {
    x86_mem_op(ctx, -1, true, OP1(0x8d), scratch, (SsaMemory){X_RBP, -1, 1, (int32_t)v->aux}, false);
    return scratch;
  }
  if (ssa_remat_sym(s, v)) {
    x86_emit_symbol(ctx, scratch, v);
    return scratch;
  }
  if (v->reg >= 0) return (unsigned)v->reg;
  if (v->slot < 0) { e->ctx->text.failed = true; return scratch; }
  SsaMemory m = ssa_slot_memory(e, v);
  if (ssa_float_class(v->cls)) {
    if (scratch < X_XMM0) scratch = SSA_XS1;
    if (v->cls == SC_V256) x86_vex_mem(ctx, 1, false, 0, true, scratch - X_XMM0, 0, 0x10, m); /* vmovups */
    else if (v->cls == SC_V128) x86_mem_op(ctx, -1, false, OP2(0x0f, 0x10), scratch - X_XMM0, m, false); /* movups */
    else x86_mem_op(ctx, 0xf2, false, OP2(0x0f, 0x10), scratch - X_XMM0, m, false); /* movsd */
  } else x86_mem_op(ctx, -1, true, OP1(0x8b), scratch, m, false);
  return scratch;
}
/* Destination register; ssa_put stores it when the value is spilled. */
static unsigned ssa_target(SsaEmit *e, const SsaValue *v) {
  BackendContext *ctx = e->ctx;
  if (v->reg >= 0) return (unsigned)v->reg;
  return ssa_float_class(v->cls) ? SSA_XS1 : X_R11;
}
static void ssa_put(SsaEmit *e, const SsaValue *v, unsigned reg) {
  if (v->reg >= 0) { x86_vmov(e->ctx, (unsigned)v->reg, reg, v->cls); return; }
  if (v->slot < 0) return;
  SsaMemory m = ssa_slot_memory(e, v);
  if (v->cls == SC_V256) x86_vex_mem(e->ctx, 1, false, 0, true, reg - X_XMM0, 0, 0x11, m);
  else if (v->cls == SC_V128) x86_mem_op(e->ctx, -1, false, OP2(0x0f, 0x11), reg - X_XMM0, m, false);
  else if (reg >= X_XMM0) x86_mem_op(e->ctx, 0xf2, false, OP2(0x0f, 0x11), reg - X_XMM0, m, false);
  else x86_mem_op(e->ctx, -1, true, OP1(0x89), reg, m, false);
}
/* Memory operand for a value's address: frame addresses fold into RBP. */
static SsaMemory ssa_address_of(SsaEmit *e, int32_t base, int32_t index, unsigned scale, int64_t disp, unsigned base_scratch,
                                unsigned index_scratch) {
  Ssa *s = e->s;
  SsaMemory m = {X_RBP, -1, 1, 0};
  int64_t total = disp;
  if (base >= 0 && s->values[base].op == SO_FRAME) { total += s->values[base].aux; m.base = X_RBP; }
  else if (base >= 0) m.base = (int)ssa_get(e, base, base_scratch);
  uint64_t c;
  if (index >= 0 && ssa_is_const(s, index, &c) && (int64_t)(total + (int64_t)c * scale) == (int32_t)(total + (int64_t)c * scale)) {
    total += (int64_t)c * scale;
    index = -1;
  }
  if (index >= 0) { m.index = (int)ssa_get(e, index, index_scratch); m.scale = scale; }
  if (total != (int32_t)total) { e->ctx->text.failed = true; total = 0; }
  m.disp = (int32_t)total;
  if (m.index == X_RSP) e->ctx->text.failed = true;
  return m;
}
/* Parallel moves between registers, frame slots, outgoing stack slots and
   constants, resolving cycles through R11 or XMM15. */
static SsaMove ssa_source(SsaEmit *e, int32_t id) {
  SsaValue *v = &e->s->values[id];
  SsaMove m = {0};
  m.cls = v->cls;
  if (v->op == SO_CONST && !ssa_located(e->s, v)) { m.src_kind = L_CONST; m.src = v->aux; }
  else if (v->op == SO_FRAME) { m.src_kind = L_FRAME; m.src = v->aux; }
  else if (ssa_remat_sym(e->s, v)) { m.src_kind = L_SYM; m.src = id; }
  else if (v->reg >= 0) { m.src_kind = L_REG; m.src = v->reg; }
  else { m.src_kind = L_SLOT; m.src = ssa_slot_memory(e, v).disp; }
  return m;
}
static void ssa_destination(SsaEmit *e, SsaMove *m, int32_t id) {
  SsaValue *v = &e->s->values[id];
  if (v->reg >= 0) { m->dst_kind = L_REG; m->dst = v->reg; }
  else { m->dst_kind = L_SLOT; m->dst = ssa_slot_memory(e, v).disp; }
}
/* Moves one value between any two locations, with `via` as the scratch for
   memory-to-memory transfers. */
static void a64s_transfer(SsaEmit *e, uint8_t dst_kind, int64_t dst, uint8_t src_kind, int64_t src, uint8_t cls);
static void rvs_transfer(SsaEmit *e, uint8_t dst_kind, int64_t dst, uint8_t src_kind, int64_t src, uint8_t cls);
static void ssa_transfer(SsaEmit *e, uint8_t dst_kind, int64_t dst, uint8_t src_kind, int64_t src, uint8_t cls, unsigned via) {
  BackendContext *ctx = e->ctx;
  if (ctx->a64) { a64s_transfer(e, dst_kind, dst, src_kind, src, cls); return; }
  if (ctx->rv64) { rvs_transfer(e, dst_kind, dst, src_kind, src, cls); return; }
  bool fl = ssa_float_class(cls);
  if (fl && via < X_XMM0) via = SSA_XS2;
  unsigned reg;
  if (dst_kind == L_REG) reg = (unsigned)dst;
  else reg = via;
  if (src_kind == L_REG) { if (dst_kind == L_REG) { x86_vmov(ctx, reg, (unsigned)src, cls); return; } reg = (unsigned)src; }
  else if (src_kind == L_CONST) {
    int64_t value = src;
    if (dst_kind != L_REG && !fl && value == (int32_t)value) {
      SsaMemory m = {dst_kind == L_SLOT ? X_RBP : X_RSP, -1, 1, (int32_t)dst};
      x86_mem_op(ctx, -1, true, OP1(0xc7), 0, m, false); word(ctx, (uint32_t)value);
      return;
    }
    if (ssa_vec_class(cls) && !value) x86_vmove_zero(ctx, reg, cls);
    else x86_move_immediate(ctx, reg, (uint64_t)value);
  } else if (src_kind == L_FRAME) {
    if (fl) { ctx->text.failed = true; return; }
    x86_mem_op(ctx, -1, true, OP1(0x8d), reg, (SsaMemory){X_RBP, -1, 1, (int32_t)src}, false);
  } else if (src_kind == L_SYM) {
    if (fl) { ctx->text.failed = true; return; }
    x86_emit_symbol(ctx, reg, &e->s->values[src]);
  } else {
    SsaMemory m = {src_kind == L_SLOT ? X_RBP : X_RSP, -1, 1, (int32_t)src};
    if (cls == SC_V256) x86_vex_mem(ctx, 1, false, 0, true, reg - X_XMM0, 0, 0x10, m);
    else if (cls == SC_V128) x86_mem_op(ctx, -1, false, OP2(0x0f, 0x10), reg - X_XMM0, m, false);
    else if (fl) x86_mem_op(ctx, 0xf2, false, OP2(0x0f, 0x10), reg - X_XMM0, m, false);
    else x86_mem_op(ctx, -1, true, OP1(0x8b), reg, m, false);
  }
  if (dst_kind == L_REG) return;
  SsaMemory m = {dst_kind == L_SLOT ? X_RBP : X_RSP, -1, 1, (int32_t)dst};
  if (cls == SC_V256) x86_vex_mem(ctx, 1, false, 0, true, reg - X_XMM0, 0, 0x11, m);
  else if (cls == SC_V128) x86_mem_op(ctx, -1, false, OP2(0x0f, 0x11), reg - X_XMM0, m, false);
  else if (reg >= X_XMM0) x86_mem_op(ctx, 0xf2, false, OP2(0x0f, 0x11), reg - X_XMM0, m, false);
  else x86_mem_op(ctx, -1, true, OP1(0x89), reg, m, false);
}
static bool ssa_reads(const SsaMove *m, uint8_t kind, int64_t location) {
  return (m->src_kind == L_REG || m->src_kind == L_SLOT || m->src_kind == L_OUT) && m->src_kind == kind && m->src == location;
}
static void ssa_parallel(SsaEmit *e, SsaMove *moves, uint32_t count) {
  BackendContext *ctx = e->ctx;
  /* Drop moves onto themselves. */
  uint32_t n = 0;
  for (uint32_t i = 0; i < count; ++i)
    if (!(moves[i].dst_kind == moves[i].src_kind && moves[i].dst == moves[i].src)) moves[n++] = moves[i];
  while (n) {
    bool progress = false;
    for (uint32_t i = 0; i < n; ++i) {
      bool blocked = false;
      for (uint32_t j = 0; j < n && !blocked; ++j)
        if (j != i && ssa_reads(&moves[j], moves[i].dst_kind, moves[i].dst)) blocked = true;
      if (blocked) continue;
      ssa_transfer(e, moves[i].dst_kind, moves[i].dst, moves[i].src_kind, moves[i].src, moves[i].cls, X_R10);
      moves[i] = moves[--n];
      progress = true;
      break;
    }
    if (progress) continue;
    /* Every remaining move is in a cycle: park one destination's value. */
    SsaMove *m = &moves[0];
    bool fl = ssa_float_class(m->cls);
    unsigned temp = e->ctx->a64 ? (fl ? X_XMM0 + 31 : 16) : e->ctx->rv64 ? (fl ? X_XMM0 + 31 : 30) : fl ? SSA_XS1 : X_R11;
    ssa_transfer(e, L_REG, temp, m->dst_kind, m->dst, m->cls, X_R10);
    for (uint32_t j = 0; j < n; ++j)
      if (ssa_reads(&moves[j], m->dst_kind, m->dst)) { moves[j].src_kind = L_REG; moves[j].src = temp; }
  }
}
/* Branches to blocks: short forms when the first emission measured the
   target within reach. Code between a branch and its target only shrinks
   in the final emission, so a measured distance stays an upper bound. */
static size_t rvs_branch(SsaEmit *e, int condition, bool short_branch);
static void rvs_patch_near(BackendContext *ctx, size_t at, size_t target);
/* The block control really reaches through b: past plain blocks that emit
   nothing and move no phis, so a branch targets their successor directly. */
/* Whether the edge from -> to moves nothing: each phi's incoming value
   already sits where the phi lives. */
static bool ssa_edge_moves_nothing(SsaEmit *e, uint32_t from, uint32_t to) {
  Ssa *s = e->s;
  SsaBlock *target = &s->blocks[to];
  uint32_t index = UINT32_MAX;
  for (uint32_t p = 0; p < target->preds.count; ++p) if (target->preds.items[p] == from) { index = p; break; }
  if (index == UINT32_MAX) return false;
  for (uint32_t k = 0; k < target->values.count; ++k) {
    uint32_t id = target->values.items[k];
    SsaValue *phi = &s->values[id];
    if (phi->op != SO_PHI) break;
    if (phi->dead || (phi->reg < 0 && phi->slot < 0)) continue;
    SsaMove m = ssa_source(e, (int32_t)s->lists[phi->list + index]);
    ssa_destination(e, &m, (int32_t)id);
    if (m.src_kind != m.dst_kind || m.src != m.dst || (m.src_kind != L_REG && m.src_kind != L_SLOT)) return false;
  }
  return true;
}
/* Whether b emits loop cache moves (a preheader's loads, or an exit's
   stores and reloads), so jumps cannot pass through it. */
static bool ssa_cache_moves(SsaEmit *e, uint32_t b) {
  for (uint32_t c = 0; c < e->alloc->cache_count; ++c)
    if (e->alloc->caches[c].preheader == b ||
        ((e->alloc->caches[c].evicted != UINT32_MAX || e->alloc->caches[c].carried) &&
         e->alloc->cache_member[(size_t)c * e->s->block_count + b] == 2))
      return true;
  return false;
}
static uint32_t ssa_landing(SsaEmit *e, uint32_t b) {
  Ssa *s = e->s;
  /* Follow the whole chain. A cap shorter than the chain would return a block
     that itself forwards: emission skips it, so jumps to it had no address.
     block_count hops bound a cycle of forwarding blocks. */
  for (uint32_t hops = 0; hops < s->block_count && b < s->block_count; ++hops) {
    if (ssa_cache_moves(e, b)) return b;
    SsaBlock *block = &s->blocks[b];
    if (block->kind != SB_PLAIN || block->succ[0] == b || block->succ[0] >= s->block_count) return b;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (!(v->dead && v->op != SO_CALL) && v->op != SO_COPY && v->op != SO_PARAM && v->op != SO_FRAME &&
          !(v->op == SO_CONST && !ssa_located(s, v)) && !ssa_remat_sym(s, v)) return b;
    }
    if (!ssa_edge_moves_nothing(e, b, block->succ[0])) return b;
    b = block->succ[0];
  }
  return b;
}
static void ssa_jump_to(SsaEmit *e, int condition, uint32_t block) {
  BackendContext *ctx = e->ctx;
  block = ssa_landing(e, block);
  bool short_branch = false;
  if (e->measured_blocks && e->jump_count < e->measured_jump_count) {
    int64_t distance = (int64_t)e->measured_blocks[block] - (int64_t)e->measured_jumps[e->jump_count];
    short_branch = ctx->a64 ? condition >= 0 && distance > -(1 << 20) && distance < (1 << 20)
         : ctx->rv64 ? (condition >= 0 ? distance > -4000 && distance < 4000 : distance > -(1 << 19) && distance < (1 << 19))
         : distance > -100 && distance < 100;
  }
  size_t at;
  if (ctx->rv64) at = rvs_branch(e, condition, short_branch);
  else if (short_branch && ctx->a64) { at = ctx->text.n; a64_word(ctx, 0x54000000u | a64_cond[condition]); }
  else if (short_branch) {
    byte(ctx, condition >= 0 ? 0x70 | (x86_jcc[condition] & 0x0f) : 0xeb);
    at = ctx->text.n; byte(ctx, 0);
  } else at = isa_branch(ctx, condition);
  e->jumps = ssa_grow(e->s, e->jumps, &e->jump_capacity, e->jump_count + 1, sizeof(*e->jumps));
  if (!e->s->failed) {
    e->jumps[e->jump_count].at = at; e->jumps[e->jump_count].block = block; e->jumps[e->jump_count++].short_branch = short_branch;
  }
}
/* Branch to the shared failure path of a check kind when `failure` holds. */
static void ssa_fail_when(SsaEmit *e, int failure, unsigned kind) {
  size_t at = isa_branch(e->ctx, failure);
  e->stub_uses = ssa_grow(e->s, e->stub_uses, &e->stub_use_capacity, e->stub_use_count + 1, sizeof(*e->stub_uses));
  if (!e->s->failed) { e->stub_uses[e->stub_use_count].at = at; e->stub_uses[e->stub_use_count].origin = e->check_origin; e->stub_uses[e->stub_use_count].pos = e->check_pos;
    e->stub_uses[e->stub_use_count].values = e->check_values;
    e->stub_uses[e->stub_use_count].index = e->check_index; e->stub_uses[e->stub_use_count].limit = e->check_limit;
    e->stub_uses[e->stub_use_count++].kind = kind; }
}
/* Sets flags for a against b; returns the condition to use (swapped when
   the constant had to move to the right). */
static Cond ssa_compare_values(SsaEmit *e, int32_t a, int32_t b, Cond cond) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  int32_t imm = 0;
  /* `x & mask` against zero (ssa_fuse): test x, mask. */
  if (s->values[b].op == SO_AND && s->values[b].fused) { int32_t t = a; a = b; b = t; cond = ssa_swap(cond); }
  if (s->values[a].op == SO_AND && s->values[a].fused) {
    SsaValue *m = &s->values[a];
    int32_t x = m->a;
    if (!ssa_imm32(s, m->b, &imm)) { x = m->b; ssa_imm32(s, m->a, &imm); }
    x86_reg_op(ctx, -1, false, OP1(0xf7), 0, ssa_get(e, x, X_R11), false);
    word(ctx, (uint32_t)imm);
    return cond;
  }
  if (s->values[b].op == SO_LOAD && s->values[b].fused) { int32_t t = a; a = b; b = t; cond = ssa_swap(cond); }
  if (s->values[a].op == SO_LOAD && s->values[a].fused) {
    SsaValue *la = &s->values[a], *vb = &s->values[b];
    unsigned bits = (unsigned)(la->aux2 & 0xff);
    bool wide = bits == 64;
    SsaMemory m = ssa_address_of(e, la->a, la->b, la->scale, la->aux, X_R10, X_R11);
    uint64_t uimm;
    if (bits == 8 && ssa_is_const(s, b, &uimm) && uimm <= UINT8_MAX) {
      x86_mem_op(ctx, -1, false, OP1(0x80), 7, m, false);
      byte(ctx, (uint8_t)uimm);
      return cond;
    }
    if (wide && ssa_imm32(s, b, &imm)) {
      if (imm >= -128 && imm <= 127) { x86_mem_op(ctx, -1, true, OP1(0x83), 7, m, false); byte(ctx, (uint8_t)imm); }
      else { x86_mem_op(ctx, -1, true, OP1(0x81), 7, m, false); word(ctx, (uint32_t)imm); }
      return cond;
    }
    if (!wide && ssa_is_const(s, b, &uimm) && uimm <= UINT32_MAX) {
      if (uimm <= 127) { x86_mem_op(ctx, -1, false, OP1(0x83), 7, m, false); byte(ctx, (uint8_t)uimm); }
      else { x86_mem_op(ctx, -1, false, OP1(0x81), 7, m, false); word(ctx, (uint32_t)uimm); }
      return cond;
    }
    if (vb->reg >= 0) {
      x86_mem_op(ctx, -1, wide, OP1(0x39), (unsigned)vb->reg, m, false);
      return cond;
    }
    x86_mem_op(ctx, -1, wide, OP1(0x8b), X_R10, m, false);
    unsigned rb = ssa_get(e, b, X_R11);
    x86_reg_op(ctx, -1, wide, OP1(0x39), rb, X_R10, false);
    return cond;
  }
  if (ssa_imm32(s, a, &imm) && !ssa_imm32(s, b, &imm)) { int32_t t = a; a = b; b = t; cond = ssa_swap(cond); }
  /* Fold a spilled left operand against an existing register. Immediate
     comparisons keep the register TEST/CMP forms used by branch fusion. */
  SsaValue *va = &s->values[a], *vb = &s->values[b];
  if (va->reg < 0 && va->slot >= 0 && vb->reg >= 0) {
    x86_mem_op(ctx, -1, true, OP1(0x39), (unsigned)vb->reg, ssa_slot_memory(e, va), false);
    return cond;
  }
  unsigned ra = ssa_get(e, a, X_R11);
  if (ssa_imm32(s, b, &imm)) {
    if (!imm) x86_reg_op(ctx, -1, true, OP1(0x85), ra, ra, false); /* test */
    else if (imm >= -128 && imm <= 127) { x86_reg_op(ctx, -1, true, OP1(0x83), 7, ra, false); byte(ctx, (uint8_t)imm); }
    else { x86_reg_op(ctx, -1, true, OP1(0x81), 7, ra, false); word(ctx, (uint32_t)imm); }
    return cond;
  }
  if (vb->reg < 0 && vb->slot >= 0) { x86_mem_op(ctx, -1, true, OP1(0x3b), ra, ssa_slot_memory(e, vb), false); return cond; }
  unsigned rb = ssa_get(e, b, X_R10);
  x86_reg_op(ctx, -1, true, OP1(0x39), rb, ra, false);
  return cond;
}
/* d = a op b for two-address integer instructions. */
static void ssa_alu(SsaEmit *e, SsaValue *v, unsigned extension, unsigned char opcode, bool commutative) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  int32_t a = v->a, b = v->b, imm;
  bool wide = !v->w32;
  unsigned d = ssa_target(e, v);
  if (commutative && ssa_imm32(s, a, &imm) && !ssa_imm32(s, b, &imm)) { int32_t t = a; a = b; b = t; }
  if (ssa_imm32(s, b, &imm)) {
    x86_mov(ctx, d, ssa_get(e, a, d));
    if (imm >= -128 && imm <= 127) { x86_reg_op(ctx, -1, wide, OP1(0x83), extension, d, false); byte(ctx, (uint8_t)imm); }
    else { x86_reg_op(ctx, -1, wide, OP1(0x81), extension, d, false); word(ctx, (uint32_t)imm); }
    return;
  }
  SsaValue *vb = &s->values[b];
  if (vb->reg >= 0 && (unsigned)vb->reg == d && a != b) {
    if (commutative) { int32_t t = a; a = b; b = t; vb = &s->values[b]; }
    else { x86_mov(ctx, X_R10, d); x86_mov(ctx, d, ssa_get(e, a, d)); x86_reg_op(ctx, -1, wide, OP1(opcode), d, X_R10, false); return; }
  }
  x86_mov(ctx, d, ssa_get(e, a, d));
  if (vb->reg < 0 && vb->slot >= 0) x86_mem_op(ctx, -1, wide, OP1(opcode), d, ssa_slot_memory(e, vb), false);
  else x86_reg_op(ctx, -1, wide, OP1(opcode), d, ssa_get(e, b, X_R10), false);
}
static void ssa_float_op(SsaEmit *e, SsaValue *v, unsigned char opcode, bool commutative) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  int prefix = v->cls == SC_F32 ? 0xf3 : 0xf2;
  int32_t a = v->a, b = v->b;
  unsigned d = ssa_target(e, v);
  SsaValue *vb = &s->values[b];
  if (vb->reg >= 0 && (unsigned)vb->reg == d && a != b) {
    if (commutative) { int32_t t = a; a = b; b = t; vb = &s->values[b]; }
    else { x86_mov(ctx, SSA_XS2, d); x86_mov(ctx, d, ssa_get(e, a, d)); x86_reg_op(ctx, prefix, false, OP2(0x0f, opcode), d - X_XMM0, SSA_XS2 - X_XMM0, false); return; }
  }
  x86_mov(ctx, d, ssa_get(e, a, d));
  if (vb->op != SO_CONST && vb->reg < 0) x86_mem_op(ctx, prefix, false, OP2(0x0f, opcode), d - X_XMM0, ssa_slot_memory(e, vb), false);
  else x86_reg_op(ctx, prefix, false, OP2(0x0f, opcode), d - X_XMM0, ssa_get(e, b, SSA_XS2) - X_XMM0, false);
}
static void ssa_extend_register(BackendContext *ctx, unsigned d, unsigned source, unsigned bits, bool sign) {
  if (bits == 1) { x86_mov(ctx, d, source); x86_reg_op(ctx, -1, false, OP1(0x83), 4, d, false); byte(ctx, 1); }
  else if (bits == 8) x86_reg_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbe) : OP2(0x0f, 0xb6), d, source, true);
  else if (bits == 16) x86_reg_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbf) : OP2(0x0f, 0xb7), d, source, false);
  else if (bits == 32) { if (sign) x86_reg_op(ctx, -1, true, OP1(0x63), d, source, false); else x86_reg_op(ctx, -1, false, OP1(0x89), source, d, false); }
  else x86_mov(ctx, d, source);
}
static void ssa_setcc(BackendContext *ctx, unsigned d, int cond) {
  x86_reg_op(ctx, -1, false, OP2(0x0f, x86_setcc[cond]), 0, d, true);
}
static void ssa_fail_raw(SsaEmit *e, unsigned char jcc, unsigned kind) {
  BackendContext *ctx = e->ctx;
  CODE(0x0f, jcc);
  size_t at = ctx->text.n; word(ctx, 0);
  e->stub_uses = ssa_grow(e->s, e->stub_uses, &e->stub_use_capacity, e->stub_use_count + 1, sizeof(*e->stub_uses));
  if (!e->s->failed) { e->stub_uses[e->stub_use_count].at = at; e->stub_uses[e->stub_use_count].origin = e->check_origin; e->stub_uses[e->stub_use_count].pos = e->check_pos;
    e->stub_uses[e->stub_use_count].values = e->check_values;
    e->stub_uses[e->stub_use_count].index = e->check_index; e->stub_uses[e->stub_use_count].limit = e->check_limit;
    e->stub_uses[e->stub_use_count++].kind = kind; }
}
enum { JCC_O = 0x80, JCC_B = 0x82 };
/* Copies size bytes from [r11] to [r10] through RCX, forwards or backwards. */
static void ssa_copy_words(BackendContext *ctx, uint32_t size, bool backward) {
  uint32_t at = backward ? size : 0, remaining = size;
  while (remaining) {
    unsigned width = remaining >= 8 ? 8 : remaining >= 4 ? 4 : remaining >= 2 ? 2 : 1;
    if (backward) at -= width;
    SsaMemory from = {X_R11, -1, 1, (int32_t)at}, to = {X_R10, -1, 1, (int32_t)at};
    int prefix = width == 2 ? 0x66 : -1;
    x86_mem_op(ctx, prefix, width == 8, width == 1 ? OP1(0x8a) : OP1(0x8b), X_RCX, from, false);
    x86_mem_op(ctx, prefix, width == 8, width == 1 ? OP1(0x88) : OP1(0x89), X_RCX, to, false);
    if (!backward) at += width;
    remaining -= width;
  }
}
static void ssa_copy_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  uint32_t size = (uint32_t)v->aux;
  if (!size) return;
  if (size <= 64) {
    /* Destination in R10, source in R11; RCX carries the data. */
    SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
    moves[0].dst_kind = moves[1].dst_kind = L_REG; moves[0].dst = X_R10; moves[1].dst = X_R11;
    moves[0].cls = moves[1].cls = SC_INT;
    if (moves[0].src_kind == L_REG && moves[0].src == X_R11 && moves[1].src_kind == L_REG && moves[1].src == X_R10) {
      x86_mov(ctx, X_RCX, X_R10); x86_mov(ctx, X_R10, X_R11); x86_mov(ctx, X_R11, X_RCX);
    } else if (moves[1].src_kind == L_REG && moves[1].src == X_R10) {
      ssa_transfer(e, L_REG, X_R11, moves[1].src_kind, moves[1].src, SC_INT, X_RCX);
      ssa_transfer(e, L_REG, X_R10, moves[0].src_kind, moves[0].src, SC_INT, X_RCX);
    } else {
      ssa_transfer(e, L_REG, X_R10, moves[0].src_kind, moves[0].src, SC_INT, X_RCX);
      ssa_transfer(e, L_REG, X_R11, moves[1].src_kind, moves[1].src, SC_INT, X_RCX);
    }
    if (v->aux2) { ssa_copy_words(ctx, size, false); return; }
    CODE(0x4d, 0x39, 0xda, 0x0f, 0x86); size_t forward = ctx->text.n; word(ctx, 0); /* cmp r10, r11; jbe */
    ssa_copy_words(ctx, size, true);
    byte(ctx, 0xe9); size_t done = ctx->text.n; word(ctx, 0);
    patch_word(ctx, forward, (uint32_t)(ctx->text.n - forward - 4));
    ssa_copy_words(ctx, size, false);
    patch_word(ctx, done, (uint32_t)(ctx->text.n - done - 4));
    return;
  }
  SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
  moves[0].dst_kind = moves[1].dst_kind = L_REG; moves[0].dst = X_RDI; moves[1].dst = X_RSI;
  moves[0].cls = moves[1].cls = SC_INT;
  if (ctx->win64) CODE(0x56, 0x57); /* RSI and RDI are callee-saved on Windows */
  ssa_parallel(e, moves, 2);
  /* The tree emitter's memmove: backwards only when the ranges overlap with
     the destination above the source. */
  CODE(0xb9); word(ctx, size);
  CODE(0x48, 0x39, 0xf7, 0x0f, 0x86); size_t forward = ctx->text.n; word(ctx, 0);
  CODE(0x48, 0x8d, 0x8e); word(ctx, size);
  CODE(0x48, 0x39, 0xcf, 0xb9); word(ctx, size);
  CODE(0x0f, 0x83); size_t disjoint = ctx->text.n; word(ctx, 0);
  CODE(0x48, 0x81, 0xc6); word(ctx, size - 1); CODE(0x48, 0x81, 0xc7); word(ctx, size - 1);
  CODE(0xfd, 0xf3, 0xa4, 0xfc, 0xe9); size_t done = ctx->text.n; word(ctx, 0);
  patch_word(ctx, forward, (uint32_t)(ctx->text.n - forward - 4));
  patch_word(ctx, disjoint, (uint32_t)(ctx->text.n - disjoint - 4));
  CODE(0xfc, 0xf3, 0xa4);
  patch_word(ctx, done, (uint32_t)(ctx->text.n - done - 4));
  if (ctx->win64) CODE(0x5f, 0x5e);
}
static void ssa_zero_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  uint32_t size = (uint32_t)v->aux;
  if (!size) return;
  if (size <= 256) {
    /* Unaligned stores: 16 bytes at a time from a zeroed scratch register,
       then the tail. --no-float uses 8-byte immediate stores throughout. */
    SsaMemory m = ssa_address_of(e, v->a, -1, 1, 0, X_R10, X_R11);
    uint32_t at = 0;
    if (size >= 32 && !ctx->no_float) {
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), SSA_XS1 - X_XMM0, SSA_XS1 - X_XMM0, false); /* pxor */
      for (; size - at >= 16; at += 16) {
        SsaMemory slot = m; slot.disp += (int32_t)at;
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), SSA_XS1 - X_XMM0, slot, false); /* movdqu */
      }
    }
    while (at < size) {
      unsigned width = size - at >= 8 ? 8 : size - at >= 4 ? 4 : size - at >= 2 ? 2 : 1;
      SsaMemory slot = m; slot.disp += (int32_t)at;
      if (width == 1) { x86_mem_op(ctx, -1, false, OP1(0xc6), 0, slot, false); byte(ctx, 0); }
      else if (width == 2) { x86_mem_op(ctx, 0x66, false, OP1(0xc7), 0, slot, false); byte(ctx, 0); byte(ctx, 0); }
      else { x86_mem_op(ctx, -1, width == 8, OP1(0xc7), 0, slot, false); word(ctx, 0); }
      at += width;
    }
    return;
  }
  if (size <= 4096 && !ctx->no_float) {
    /* A loop of two 16-byte stores, then the tail: rep stosb costs a fixed
       30 or so cycles to start, which dominated a 296-byte status struct
       zeroed per loop iteration, and unrolled stores would cost about ten
       bytes of code per 16 bytes. R11 walks the bytes; R10 counts. */
    SsaMemory m = ssa_address_of(e, v->a, -1, 1, 0, X_R10, X_R11);
    x86_mem_op(ctx, -1, true, OP1(0x8d), X_R11, m, false);                                   /* lea r11, [address] */
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), SSA_XS1 - X_XMM0, SSA_XS1 - X_XMM0, false); /* pxor */
    CODE(0x41, 0xba); word(ctx, size / 32);                                                    /* mov r10d, size / 32 */
    size_t loop = ctx->text.n;
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), SSA_XS1 - X_XMM0, (SsaMemory){X_R11, -1, 1, 0}, false);  /* movdqu [r11] */
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), SSA_XS1 - X_XMM0, (SsaMemory){X_R11, -1, 1, 16}, false); /* movdqu [r11 + 16] */
    CODE(0x49, 0x83, 0xc3, 0x20);                                                              /* add r11, 32 */
    CODE(0x41, 0xff, 0xca);                                                                    /* dec r10d */
    CODE(0x0f, 0x85); word(ctx, (uint32_t)((int64_t)loop - (int64_t)(ctx->text.n + 4)));     /* jnz loop */
    uint32_t tail = size % 32, at = 0;
    if (tail >= 16) {
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), SSA_XS1 - X_XMM0, (SsaMemory){X_R11, -1, 1, 0}, false);
      at = 16;
    }
    while (at < tail) {
      unsigned width = tail - at >= 8 ? 8 : tail - at >= 4 ? 4 : tail - at >= 2 ? 2 : 1;
      SsaMemory slot = {X_R11, -1, 1, (int32_t)at};
      if (width == 1) { x86_mem_op(ctx, -1, false, OP1(0xc6), 0, slot, false); byte(ctx, 0); }
      else if (width == 2) { x86_mem_op(ctx, 0x66, false, OP1(0xc7), 0, slot, false); byte(ctx, 0); byte(ctx, 0); }
      else { x86_mem_op(ctx, -1, width == 8, OP1(0xc7), 0, slot, false); word(ctx, 0); }
      at += width;
    }
    return;
  }
  SsaMove move = ssa_source(e, v->a);
  if (ctx->win64) CODE(0x57);
  ssa_transfer(e, L_REG, X_RDI, move.src_kind, move.src, SC_INT, X_R10);
  CODE(0x31, 0xc0, 0xb9); word(ctx, size); CODE(0xfc, 0xf3, 0xaa);
  if (ctx->win64) CODE(0x5f);
}
/* #asm: the inputs into the registers the builder chose (one parallel
   move), the instructions from the built-in assembler, then every output
   from its register to where the allocator keeps it. */
static uint8_t asm_target_arch(const BackendContext *ctx) {
  return ctx->a64 ? ASM_AARCH64 : ctx->rv64 ? ASM_RISCV64 : ctx->rv32 ? ASM_RISCV32 : ctx->t32 ? ASM_THUMB : ASM_X86_64;
}
static unsigned asm_relocation(const BackendContext *ctx, uint8_t kind) {
  switch (kind) {
  case ASM_RELOC_X86_PLT32: return R_X86_64_PLT32;
  case ASM_RELOC_X86_PC32: return 2; /* R_X86_64_PC32 */
  case ASM_RELOC_A64_CALL26: return R_AARCH64_CALL26;
  case ASM_RELOC_A64_JUMP26: return 282; /* R_AARCH64_JUMP26 */
  case ASM_RELOC_RV_CALL: return 19; /* R_RISCV_CALL_PLT */
  case ASM_RELOC_ARM_THM_CALL: return 10;
  case ASM_RELOC_ARM_THM_JUMP24: return 30;
  default: (void)ctx; return 0;
  }
}
/* Splits a template into lines for the assembler. */
static size_t asm_lines(const DynIrString *text, const char **lines, size_t *lengths, size_t capacity) {
  size_t count = 0, begin = 0;
  for (size_t i = 0; i <= text->length && count < capacity; ++i)
    if (i == text->length || text->data[i] == '\n') {
      lines[count] = (const char *)text->data + begin;
      lengths[count++] = i - begin;
      begin = i + 1;
    }
  return count;
}
/* Encodes an #asm block at the current text position with the given hole
   values; fixups become relocations against the hole's function symbol. */
static bool asm_place(BackendContext *ctx, const DynIrProgram *ir, DynExprId expression, const AsmHoleInfo *infos,
                      const AsmHoleValue *values, const uint32_t *symbols, size_t limit) {
  const DynIrExpr *x = &ir->expressions[expression];
  const char *lines[256];
  size_t lengths[256];
  size_t n = asm_lines(&ir->strings[x->integer], lines, lengths, 256);
  if (limit && limit < n) n = limit;
  AsmBlock block;
  AsmOutput out = {0};
  char error[256];
  bool ok = asm_parse(asm_target_arch(ctx), lines, lengths, n, infos, x->item_count, &block) &&
            asm_encode(&block, values, &out, error, sizeof(error));
  if (!ok) {
    backend_report(ctx, "#asm cannot be encoded here: %s\n", block.error[0] ? block.error : error);
    asm_block_free(&block);
    asm_output_free(&out);
    return false;
  }
  size_t fixup = 0;
  for (size_t i = 0; i < out.count; ++i) {
    while (fixup < out.fixup_count && out.fixups[fixup].offset == i) {
      const AsmFixup *f = &out.fixups[fixup++];
      unsigned symbol = 0;
      for (uint32_t h = 0; h < x->item_count; ++h)
        if (values[h].as == ASM_OPERAND_SYMBOL && values[h].symbol && !strcmp(values[h].symbol, f->symbol)) symbol = symbols[h];
      unsigned type = asm_relocation(ctx, f->kind);
      if (!symbol || !type) {
        backend_report(ctx, "#asm: %s cannot refer to %s here\n", "an instruction", f->symbol);
        asm_block_free(&block);
        asm_output_free(&out);
        return false;
      }
      relocate(ctx, symbol, type, f->addend);
    }
    byte(ctx, out.bytes[i]);
  }
  asm_block_free(&block);
  asm_output_free(&out);
  return true;
}
static void ssa_asm_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  Ssa *s = e->s;
  struct SsaAsm *info = &s->asm_blocks[v->aux];
  SsaMove moves[64];
  uint32_t n = 0;
  for (uint32_t i = 0; i < v->count && n < 64; ++i) {
    moves[n] = ssa_source(e, (int32_t)s->lists[v->list + i]);
    moves[n].dst_kind = L_REG;
    moves[n].dst = info->input_reg[i];
    moves[n].cls = SC_INT;
    ++n;
  }
  ssa_parallel(e, moves, n);
  if (!asm_place(ctx, s->ir, info->expression, info->infos, info->values, info->symbols, info->lines)) {
    ctx->text.failed = true;
    return;
  }
  n = 0;
  SsaBlock *block = &s->blocks[v->block];
  bool after = false;
  for (uint32_t k = 0; k < block->values.count && n < 64; ++k) {
    uint32_t id = block->values.items[k];
    if (&s->values[id] == v) { after = true; continue; }
    if (!after) continue;
    SsaValue *out = &s->values[id];
    if (out->op != SO_ASM_OUT || out->a != (int32_t)(v - s->values)) break;
    if (!ssa_located(s, out) || (out->reg < 0 && out->slot < 0 && out->slot != -2)) continue;
    moves[n].src_kind = L_REG;
    moves[n].src = out->aux;
    moves[n].cls = SC_INT;
    ssa_destination(e, &moves[n], (int32_t)id);
    ++n;
  }
  ssa_parallel(e, moves, n);
}
static void ssa_fill_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  if (ctx->win64) CODE(0x57); /* RDI is callee-saved on Windows. */
  if (v->b >= 0) {
    SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
    moves[0].dst_kind = L_REG; moves[0].dst = X_RDI; moves[0].cls = SC_INT;
    moves[1].dst_kind = L_REG; moves[1].dst = X_RCX; moves[1].cls = SC_INT;
    ssa_parallel(e, moves, 2);
    if (!v->aux2) { CODE(0x31, 0xc0); } /* xor eax, eax */
    else { CODE(0xb8); word(ctx, (uint32_t)v->aux2); }
    CODE(0xfc, 0xf3, 0xaa); /* cld; rep stosb */
  } else {
    SsaMove move = ssa_source(e, v->a);
    ssa_transfer(e, L_REG, X_RDI, move.src_kind, move.src, SC_INT, X_R10);
    CODE(0xb8); word(ctx, (uint32_t)v->aux2);
    CODE(0xb9); word(ctx, (uint32_t)v->aux);
    CODE(0xfc, 0xf3, 0xaa); /* cld; rep stosb */
  }
  if (ctx->win64) CODE(0x5f);
}
/* SSE2 only. No vector load crosses the logical end; the byte tail also
   handles a null zero-length slice without dereferencing its address. */
static void ssa_byte_count_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  SsaMove moves[3] = {ssa_source(e, v->a), ssa_source(e, v->b), ssa_source(e, v->c)};
  unsigned registers[3] = {X_R10, X_R11, X_RCX};
  for (unsigned i = 0; i < 3; ++i) {
    moves[i].dst_kind = L_REG; moves[i].dst = registers[i]; moves[i].cls = SC_INT;
  }
  ssa_parallel(e, moves, 3);
  size_t loop = ctx->text.n;
  CODE(0x49,0x83,0xfb,0x10); /* remaining >= 16 */
  size_t short_tail = isa_branch(ctx, CC_B);
  CODE(0x48,0x83,0xf9,0xef); /* count <= UINT64_MAX - 16 */
  size_t overflow_tail = isa_branch(ctx, CC_A);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xef), SSA_XS2 - X_XMM0, SSA_XS2 - X_XMM0, false);
  bool data_loaded = false;
  for (unsigned i = 0; i < (unsigned)v->aux2; ++i) {
    unsigned term = (unsigned)((uint64_t)v->aux >> (10 * i)) & 1023, value = term & 255;
    if ((term & 256) && value == 0) {
      /* LT zero is false; its inverse is true for every unsigned byte. */
      if (term & 512) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x74), SSA_XS3 - X_XMM0, SSA_XS3 - X_XMM0, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xeb), SSA_XS2 - X_XMM0, SSA_XS3 - X_XMM0, false);
      }
      continue;
    }
    if (!data_loaded) {
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f,0x6f), SSA_XS1 - X_XMM0, (SsaMemory){X_R10,-1,1,0}, false);
      data_loaded = true;
    }
    CODE(0xb8); word(ctx, (uint32_t)(term & 256 ? value - 1 : value) * UINT32_C(0x01010101));
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x6e), SSA_XS3 - X_XMM0, X_RAX, false);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), SSA_XS3 - X_XMM0, SSA_XS3 - X_XMM0, false); byte(ctx, 0);
    if (term & 256) {
      /* Saturated byte subtraction is zero exactly when data < value. */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xd8), SSA_XS1 - X_XMM0, SSA_XS3 - X_XMM0, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xef), SSA_XS3 - X_XMM0, SSA_XS3 - X_XMM0, false);
      data_loaded = false;
    }
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x74), SSA_XS3 - X_XMM0, SSA_XS1 - X_XMM0, false);
    if (term & 512) {
      x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x74), SSA_XS1 - X_XMM0, SSA_XS1 - X_XMM0, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xef), SSA_XS3 - X_XMM0, SSA_XS1 - X_XMM0, false);
      data_loaded = false;
    }
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xeb), SSA_XS2 - X_XMM0, SSA_XS3 - X_XMM0, false);
  }
  /* One count per matching lane, with no byte-lane accumulation overflow. */
  CODE(0xb8); word(ctx, UINT32_C(0x01010101));
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x6e), SSA_XS3 - X_XMM0, X_RAX, false);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), SSA_XS3 - X_XMM0, SSA_XS3 - X_XMM0, false); byte(ctx, 0);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xdb), SSA_XS2 - X_XMM0, SSA_XS3 - X_XMM0, false);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xef), SSA_XS1 - X_XMM0, SSA_XS1 - X_XMM0, false);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xf6), SSA_XS2 - X_XMM0, SSA_XS1 - X_XMM0, false);
  x86_reg_op(ctx, 0x66, true, OP2(0x0f,0x7e), SSA_XS2 - X_XMM0, X_RDX, false);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x73), 3, SSA_XS2 - X_XMM0, false); byte(ctx, 8);
  x86_reg_op(ctx, 0x66, true, OP2(0x0f,0x7e), SSA_XS2 - X_XMM0, X_RAX, false);
  CODE(0x48,0x01,0xd1,0x48,0x01,0xc1,0x49,0x83,0xc2,0x10,0x49,0x83,0xeb,0x10);
  isa_patch(ctx, isa_branch(ctx, -1), loop);
  isa_patch(ctx, short_tail, ctx->text.n); isa_patch(ctx, overflow_tail, ctx->text.n);
  CODE(0x4d,0x85,0xdb);
  size_t empty = isa_branch(ctx, CC_E), scalar = ctx->text.n;
  x86_mem_op(ctx, -1, false, OP2(0x0f,0xb6), X_RAX, (SsaMemory){X_R10,-1,1,0}, false);
  size_t matches[3];
  for (unsigned i = 0; i < (unsigned)v->aux2; ++i) {
    unsigned term = (unsigned)((uint64_t)v->aux >> (10 * i)) & 1023;
    if ((term & 255) <= 127) { CODE(0x83,0xf8); byte(ctx, term & 255); }
    else { CODE(0x3d); word(ctx, term & 255); }
    Cond condition = term & 256 ? CC_B : CC_E;
    matches[i] = isa_branch(ctx, term & 512 ? ssa_negate(condition) : condition);
  }
  size_t miss = isa_branch(ctx, -1);
  for (unsigned i = 0; i < (unsigned)v->aux2; ++i) isa_patch(ctx, matches[i], ctx->text.n);
  CODE(0x48,0x83,0xc1,1);
  ssa_fail_when(e, CC_B, GUARD_OVERFLOW);
  isa_patch(ctx, miss, ctx->text.n);
  CODE(0x49,0xff,0xc2,0x49,0xff,0xcb);
  isa_patch(ctx, isa_branch(ctx, CC_NE), scalar);
  isa_patch(ctx, empty, ctx->text.n);
  ssa_put(e, v, X_RCX);
}
/* Lanes match the scalar order unless dst sits less than one vector above src;
   then a later element reads an earlier write, and every element runs alone. */
/* SO_VLOOP: rcx is the index, rdx the end of the vector part, r8-r11 the
   arrays, xmm14/xmm15 temporaries; the program assigned xmm0-13. */
static void vp_sse(BackendContext *ctx, int prefix, unsigned opcode, unsigned to, unsigned from) {
  x86_reg_op(ctx, prefix, false, OP2(0x0f, opcode), to, from, false);
}
/* shufps to, from: lanes a, b of to, then c, d of from. */
static void vp_shuffle(BackendContext *ctx, unsigned to, unsigned from, unsigned a, unsigned b, unsigned c, unsigned d) {
  vp_sse(ctx, -1, 0xc6, to, from); byte(ctx, a | b << 2 | c << 4 | d << 6);
}
static void vp_copy(BackendContext *ctx, unsigned to, unsigned from) {
  if (to != from) vp_sse(ctx, -1, 0x28, to, from);
}
static void vp_element(BackendContext *ctx, unsigned opcode, unsigned reg, unsigned base, unsigned scale, int32_t at) {
  x86_mem_op(ctx, -1, false, OP2(0x0f, opcode), reg, (SsaMemory){(int)(X_R8 + base), X_RCX, scale, at}, false);
}
static void ssa_vloop_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  const uint32_t *w = &e->s->lists[v->list];
  int32_t frame = (int32_t)e->s->values[v->a].aux;
  uint32_t bases = w[0], sums_at = w[8], inputs_at = w[9], ops = w[3], step = w[16];
  const uint32_t *stride = w + 4, *scale = w + 12, *program = w + VP_HEADER;
  const unsigned t1 = 14, t2 = 15;
  uint32_t counter_step = w[17], bytes = w[18] & 0xff;
  bool wide = bytes == 8, integer = (w[18] >> 8) & 1;
  bool avx2 = (w[18] >> 9) & 1, u27_guard = (w[18] >> 10) & 1;
  uint32_t lanes = (avx2 ? 32u : 16u) / bytes;
  int packed = wide ? 0x66 : -1, single = wide ? 0xf2 : 0xf3;
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_RAX, (SsaMemory){X_RBP, -1, 1, frame}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_RDX, (SsaMemory){X_RBP, -1, 1, frame + 8}, false);
  x86_reg_op(ctx, -1, true, OP1(0x39), X_RDX, X_RAX, false);              /* cmp rax, rdx */
  size_t skips[2 + VP_MAX_BASES + VP_MAX_BASES * VP_MAX_BASES]; unsigned skip_count = 0;
  skips[skip_count++] = isa_branch(ctx, CC_AE);
  /* The scalar loop runs ceil((end - i) / step) times; the vector part runs
     rdi of them, whole groups of four. */
  x86_reg_op(ctx, -1, true, OP1(0x29), X_RAX, X_RDX, false);              /* sub rdx, rax */
  x86_reg_op(ctx, -1, true, OP1(0x89), X_RDX, X_RAX, false);              /* mov rax, rdx */
  if (counter_step > 1) {
    CODE(0x48, 0x83, 0xc0); byte(ctx, counter_step - 1);                  /* add rax, step - 1 */
    x86_move_immediate(ctx, X_RSI, counter_step);
    CODE(0x31, 0xd2);                                                     /* xor edx, edx */
    CODE(0x48, 0xf7, 0xf6);                                               /* div rsi */
  }
  CODE(0x48, 0x83, 0xe0); byte(ctx, 256 - lanes);                        /* and rax, -lanes */
  skips[skip_count++] = isa_branch(ctx, CC_E);
  x86_reg_op(ctx, -1, true, OP1(0x89), X_RAX, X_RDI, false);              /* mov rdi, rax */
  /* Every checked index of the vector part is below i + rdi <= length. */
  for (uint32_t k = 0; k < w[10]; ++k) {
    x86_mem_op(ctx, -1, true, OP1(0x8b), X_RSI, (SsaMemory){X_RBP, -1, 1, frame}, false);
    x86_reg_op(ctx, -1, true, OP1(0x01), X_RDI, X_RSI, false);            /* add rsi, rdi */
    x86_mem_op(ctx, -1, true, OP1(0x3b), X_RSI, (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(w[11] + 8 * k)}, false);
    skips[skip_count++] = isa_branch(ctx, CC_A);
  }
  /* rcx walks the address index from its start to rdx. */
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_RCX, (SsaMemory){X_RBP, -1, 1, frame + 16}, false);
  x86_reg_op(ctx, -1, true, OP1(0x89), X_RDI, X_RDX, false);              /* mov rdx, rdi */
  if (step > 1) { CODE(0x48, 0x6b, 0xd2); byte(ctx, step); }             /* imul rdx, rdx, step */
  x86_reg_op(ctx, -1, true, OP1(0x01), X_RCX, X_RDX, false);              /* add rdx, rcx */
  for (uint32_t j = 0; j < ops; ++j) {
    if (program[VP_WORDS * j] != VP_INDEX) continue;
    x86_move_immediate(ctx, X_RAX, UINT64_C(0x80000000));
    x86_reg_op(ctx, -1, true, OP1(0x39), X_RAX, X_RDX, false);            /* cmp rdx, 2^31 */
    skips[skip_count++] = isa_branch(ctx, CC_A);
    break;
  }
  for (uint32_t k = 0; k < bases; ++k)
    x86_mem_op(ctx, -1, true, OP1(0x8b), X_R8 + k, (SsaMemory){X_RBP, -1, 1, frame + 24 + 8 * (int32_t)k}, false);
  /* Each stored array's bytes over the vector part, [base + rcx*scale,
     base + rdx*scale), against every other array's. */
  for (uint32_t a = 0; a < bases; ++a) {
    bool stored = false;
    for (uint32_t j = 0; j < ops; ++j) {
      const uint32_t *o = program + VP_WORDS * j;
      stored |= (o[0] == VP_STORE || o[0] == VP_STORE2 || o[0] == VP_STORE3) && o[4] == a;
    }
    if (!stored) continue;
    for (uint32_t b = 0; b < bases; ++b) {
      if (b == a) continue;
      x86_mem_op(ctx, -1, true, OP1(0x8d), X_RAX, (SsaMemory){(int)(X_R8 + a), X_RCX, scale[a], 0}, false);
      x86_mem_op(ctx, -1, true, OP1(0x8d), X_RSI, (SsaMemory){(int)(X_R8 + b), X_RDX, scale[b], 0}, false);
      x86_reg_op(ctx, -1, true, OP1(0x39), X_RSI, X_RAX, false);          /* cmp rax, rsi */
      size_t fine = isa_branch(ctx, CC_AE);
      x86_mem_op(ctx, -1, true, OP1(0x8d), X_RAX, (SsaMemory){(int)(X_R8 + b), X_RCX, scale[b], 0}, false);
      x86_mem_op(ctx, -1, true, OP1(0x8d), X_RSI, (SsaMemory){(int)(X_R8 + a), X_RDX, scale[a], 0}, false);
      x86_reg_op(ctx, -1, true, OP1(0x39), X_RSI, X_RAX, false);
      skips[skip_count++] = isa_branch(ctx, CC_B);
      isa_patch(ctx, fine, ctx->text.n);
    }
  }
  for (uint32_t j = 0; j < ops; ++j) {
    const uint32_t *o = program + VP_WORDS * j;
    if (avx2) {
      if (o[0] == VP_CONST) {
        x86_move_immediate(ctx, X_RAX, wide ? (uint64_t)o[3] << 32 | o[5] : o[5]);
        x86_vex_reg(ctx, 1, wide, 1, false, o[1], 0, 0x6e, X_RAX);          /* vmovq/vmovd */
        x86_vex_reg(ctx, 2, false, 1, true, o[1], 0, wide ? 0x59 : 0x58, o[1]); /* vpbroadcastq/d */
      } else if (o[0] == VP_BCAST) {
        SsaMemory bm = {X_RBP, -1, 1, frame + (int32_t)(inputs_at + bytes * o[4])};
        x86_vex_mem(ctx, 2, false, 1, true, o[1], 0, wide ? 0x59 : 0x58, bm);
      } else if (o[0] == VP_SUM && integer) {
        x86_vex_mem(ctx, 1, false, 1, false, o[1], 0, 0x6e,
                    (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + 8 * o[4])});
      }
      continue;
    }
    if (o[0] == VP_CONST) {
      x86_move_immediate(ctx, X_RAX, wide ? (uint64_t)o[3] << 32 | o[5] : o[5]);
      x86_reg_op(ctx, 0x66, wide, OP2(0x0f, 0x6e), o[1], X_RAX, false);   /* movd / movq */
      if (wide) vp_sse(ctx, 0x66, 0x14, o[1], o[1]);                      /* unpcklpd */
      else vp_shuffle(ctx, o[1], o[1], 0, 0, 0, 0);
    } else if (o[0] == VP_BCAST && integer && !wide) {
      x86_mem_op(ctx, 0x66, false, OP2(0x0f, 0x6e), o[1], (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(inputs_at + 4 * o[4])}, false);
      vp_sse(ctx, 0x66, 0x70, o[1], o[1]); byte(ctx, 0);                  /* pshufd */
    } else if (o[0] == VP_SUM && integer) {
      /* Lane 0 starts at the sum's low 32 bits, the others at zero. */
      x86_mem_op(ctx, 0x66, false, OP2(0x0f, 0x6e), o[1], (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + 8 * o[4])}, false);
    } else if (o[0] == VP_BCAST) {
      x86_mem_op(ctx, single, false, OP2(0x0f, 0x10), o[1], (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(inputs_at + bytes * o[4])}, false);
      if (wide) vp_sse(ctx, 0x66, 0x14, o[1], o[1]);
      else vp_shuffle(ctx, o[1], o[1], 0, 0, 0, 0);
    } else if (o[0] == VP_SUM) {
      x86_mem_op(ctx, single, false, OP2(0x0f, 0x10), o[1], (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + bytes * o[4])}, false);
    } else if (o[0] == VP_LANES) {
      x86_move_immediate(ctx, X_RAX, UINT64_C(0x0000000100000000));
      x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), o[1], X_RAX, false);   /* movq */
      x86_move_immediate(ctx, X_RAX, UINT64_C(0x0000000300000002));
      x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), 14, X_RAX, false);
      vp_sse(ctx, 0x66, 0x6c, o[1], 14);                                  /* punpcklqdq: 0 1 2 3 */
    }
  }
  size_t bails[VP_MAX_OPS]; unsigned bail_count = 0;
  if (u27_guard) CODE(0x31, 0xf6);                                          /* xor esi, esi */
  size_t loop = ctx->text.n;
  for (uint32_t j = 0; j < ops; ++j) {
    const uint32_t *o = program + VP_WORDS * j;
    unsigned d = o[1], x = o[2], y = o[3], base = o[4], sc = base < bases ? scale[base] : 0;
    if (avx2) {
      switch (o[0]) {
      case VP_LOAD: {
        bool pair = false;
        unsigned next_reg = 0;
        if (stride[base] == bytes) {
          x86_vex_mem(ctx, 1, false, 0, true, d, 0, 0x10, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 0});
        } else {
          const uint32_t *next = j + 1 < ops ? o + VP_WORDS : NULL;
          pair = next && next[0] == VP_LOAD && next[4] == base && next[5] == (o[5] ^ bytes);
          if (pair) next_reg = next[1];
          x86_vex_mem(ctx, 1, false, 0, true, t2, 0, 0x10, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 0});
          x86_vex_mem(ctx, 1, false, 0, true, t1, 0, 0x10, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 32});
          if (wide) {
            x86_vex_reg(ctx, 1, false, 1, true, d, t2, o[5] ? 0x6d : 0x6c, t1);
            if (pair) { x86_vex_reg(ctx, 1, false, 1, true, next_reg, t2, next[5] ? 0x6d : 0x6c, t1); ++j; }
          } else {
            x86_vex_reg(ctx, 1, false, 0, true, d, t2, 0xc6, t1); byte(ctx, o[5] ? 0xdd : 0x88);
            if (pair) { x86_vex_reg(ctx, 1, false, 0, true, next_reg, t2, 0xc6, t1); byte(ctx, next[5] ? 0xdd : 0x88); ++j; }
          }
        }
        if (u27_guard) {
          if (pair) x86_vex_reg(ctx, 1, false, 1, true, t2, d, 0xeb, next_reg); /* vpor */
          else x86_vex_reg(ctx, 1, false, 0, true, t2, 0, 0x28, d);
          x86_vex_reg(ctx, 1, false, 1, true, 2, t2, 0x73, t2); byte(ctx, 27);  /* vpsrlq t2, t2, 27 */
          x86_vex_reg(ctx, 2, false, 1, true, t2, 0, 0x17, t2);                 /* vptest t2, t2 */
          if (bail_count < VP_MAX_OPS) bails[bail_count++] = isa_branch(ctx, CC_NE);
        }
        break;
      }
      case VP_STORE:
        x86_vex_mem(ctx, 1, false, 0, true, x, 0, 0x11, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 0});
        break;
      case VP_STORE2:
        if (wide) {
          x86_vex_reg(ctx, 1, false, 1, true, t1, x, 0x6c, y);
          x86_vex_mem(ctx, 1, false, 0, true, t1, 0, 0x11, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 0});
          x86_vex_reg(ctx, 1, false, 1, true, t1, x, 0x6d, y);
          x86_vex_mem(ctx, 1, false, 0, true, t1, 0, 0x11, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 32});
        } else {
          x86_vex_reg(ctx, 1, false, 0, true, t1, x, 0x14, y);
          x86_vex_mem(ctx, 1, false, 0, true, t1, 0, 0x11, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 0});
          x86_vex_reg(ctx, 1, false, 0, true, t1, x, 0x15, y);
          x86_vex_mem(ctx, 1, false, 0, true, t1, 0, 0x11, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 32});
        }
        break;
      case VP_MUL32:
        x86_vex_reg(ctx, 1, false, 1, true, d, x, 0xf4, y);                     /* vpmuludq */
        break;
      case VP_SREM_C:
        x86_vex_reg(ctx, 1, false, 1, true, t1, x, 0xf4, y);                    /* vpmuludq t1, x, m32 */
        x86_vex_reg(ctx, 1, false, 1, true, 2, t1, 0x73, t1); byte(ctx, (uint8_t)o[5]); /* vpsrlq */
        x86_vex_reg(ctx, 1, false, 1, true, t1, t1, 0xf4, base);                /* vpmuludq t1, t1, d */
        x86_vex_reg(ctx, 1, false, 1, true, d, x, 0xfb, t1);                    /* vpsubq d, x, t1 */
        break;
      case VP_AND: case VP_OR: case VP_XOR:
      case VP_ADD: case VP_SUB: case VP_MUL: case VP_DIV:
        if (integer) {
          if (o[0] == VP_MUL) x86_vex_reg(ctx, 2, false, 1, true, d, x, 0x40, y); /* vpmulld */
          else {
            uint8_t code = o[0] == VP_ADD ? (wide ? 0xd4 : 0xfe) : o[0] == VP_SUB ? (wide ? 0xfb : 0xfa) :
                           o[0] == VP_AND ? 0xdb : o[0] == VP_OR ? 0xeb : 0xef;
            x86_vex_reg(ctx, 1, false, 1, true, d, x, code, y);
          }
        } else {
          static const uint8_t codes[] = {0x58, 0x5c, 0x59, 0x5e};
          x86_vex_reg(ctx, 1, false, wide ? 1u : 0u, true, d, x, codes[o[0] - VP_ADD], y);
        }
        break;
      case VP_SUM:
        if (integer) x86_vex_reg(ctx, 1, false, 1, true, d, d, o[5] & 1 ? 0xfa : 0xfe, x);
        break;
      default: break;
      }
      continue;
    }
    switch (o[0]) {
    case VP_LOAD:
      if (stride[base] == bytes) vp_element(ctx, 0x10, d, base, sc, 0);
      else if (wide && stride[base] == 16) {
        /* Two f64 fields: lo = x0 y0, hi = x1 y1. */
        const uint32_t *next = j + 1 < ops ? o + VP_WORDS : NULL;
        bool pair = next && next[0] == VP_LOAD && next[4] == base && next[5] == (o[5] ^ 8);
        vp_element(ctx, 0x10, d, base, sc, 0);
        vp_element(ctx, 0x10, t1, base, sc, 16);
        if (pair) vp_copy(ctx, next[1], d);
        vp_sse(ctx, 0x66, o[5] ? 0x15 : 0x14, d, t1);
        if (pair) { vp_sse(ctx, 0x66, next[5] ? 0x15 : 0x14, next[1], t1); ++j; }
      } else if (wide) {
        /* Three f64 fields: a = x0 y0, b = z0 x1, c = y1 z1. */
        unsigned rx = d, ry = o[VP_WORDS + 1], rz = o[2 * VP_WORDS + 1];
        vp_element(ctx, 0x10, rx, base, sc, 0);
        vp_element(ctx, 0x10, ry, base, sc, 16);
        vp_element(ctx, 0x10, rz, base, sc, 32);
        vp_copy(ctx, t1, rx); vp_sse(ctx, 0x66, 0xc6, t1, ry); byte(ctx, 2); /* x0 x1 */
        vp_sse(ctx, 0x66, 0xc6, rx, rz); byte(ctx, 1);                     /* y0 y1 */
        vp_sse(ctx, 0x66, 0xc6, ry, rz); byte(ctx, 2);                     /* z0 z1 */
        vp_copy(ctx, rz, ry); vp_copy(ctx, ry, rx); vp_copy(ctx, rx, t1);
        j += 2;
      } else if (stride[base] == 8) {
        /* The other field of the same elements, next in the program, shares
           the two loads. */
        const uint32_t *next = j + 1 < ops ? o + VP_WORDS : NULL;
        bool pair = next && next[0] == VP_LOAD && next[4] == base && next[5] == (o[5] ^ 4);
        vp_element(ctx, 0x10, d, base, sc, 0);
        vp_element(ctx, 0x10, t1, base, sc, 16);
        if (pair) vp_copy(ctx, next[1], d);
        vp_sse(ctx, -1, 0xc6, d, t1); byte(ctx, o[5] ? 0xdd : 0x88);
        if (pair) { vp_sse(ctx, -1, 0xc6, next[1], t1); byte(ctx, next[5] ? 0xdd : 0x88); ++j; }
      } else {
        /* Fields 0, 4 and 8 of four 12-byte elements: a = x0 y0 z0 x1,
           b = y1 z1 x2 y2, c = z2 x3 y3 z3. */
        unsigned rx = d, ry = o[VP_WORDS + 1], rz = o[2 * VP_WORDS + 1];
        vp_element(ctx, 0x10, rx, base, sc, 0);
        vp_element(ctx, 0x10, ry, base, sc, 16);
        vp_element(ctx, 0x10, rz, base, sc, 32);
        vp_copy(ctx, t1, rx); vp_shuffle(ctx, t1, ry, 1, 1, 0, 0);       /* a1 a1 b0 b0 */
        vp_copy(ctx, t2, ry); vp_shuffle(ctx, t2, rz, 3, 3, 2, 2);       /* b3 b3 c2 c2 */
        vp_shuffle(ctx, t1, t2, 0, 2, 0, 2);                             /* y */
        vp_copy(ctx, t2, ry); vp_shuffle(ctx, t2, rz, 2, 0, 1, 0);       /* b2 b0 c1 c0 */
        vp_shuffle(ctx, ry, rx, 1, 1, 2, 2);                             /* b1 b1 a2 a2 */
        vp_shuffle(ctx, rz, rz, 0, 0, 3, 3);                             /* c0 c0 c3 c3 */
        vp_shuffle(ctx, ry, rz, 2, 0, 0, 2);                             /* z */
        vp_shuffle(ctx, rx, t2, 0, 3, 0, 2);                             /* x */
        vp_copy(ctx, rz, ry);
        vp_copy(ctx, ry, t1);
        j += 2;
      }
      break;
    case VP_STORE:
      vp_element(ctx, 0x11, x, base, sc, 0);
      break;
    case VP_INDEX:
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), t1, X_RCX, false);    /* movd t1, ecx */
      vp_sse(ctx, 0x66, 0x70, t1, t1); byte(ctx, 0);                      /* pshufd */
      vp_sse(ctx, 0x66, 0xfe, t1, x);                                     /* paddd */
      vp_sse(ctx, -1, 0x5b, d, t1);                                       /* cvtdq2ps */
      break;
    case VP_STORE2:
      vp_copy(ctx, t1, x); vp_sse(ctx, packed, 0x14, t1, y);
      vp_element(ctx, 0x11, t1, base, sc, 0);
      vp_copy(ctx, t1, x); vp_sse(ctx, packed, 0x15, t1, y);
      vp_element(ctx, 0x11, t1, base, sc, 16);
      break;
    case VP_STORE3: {
      unsigned z = o[5];
      if (wide) {
        vp_copy(ctx, t1, x); vp_sse(ctx, 0x66, 0x14, t1, y);              /* x0 y0 */
        vp_element(ctx, 0x11, t1, base, sc, 0);
        vp_copy(ctx, t1, z); vp_sse(ctx, 0x66, 0xc6, t1, x); byte(ctx, 2); /* z0 x1 */
        vp_element(ctx, 0x11, t1, base, sc, 16);
        vp_copy(ctx, t1, y); vp_sse(ctx, 0x66, 0x15, t1, z);              /* y1 z1 */
        vp_element(ctx, 0x11, t1, base, sc, 32);
        break;
      }
      vp_copy(ctx, t1, x); vp_shuffle(ctx, t1, y, 0, 0, 0, 0);           /* x0 x0 y0 y0 */
      vp_copy(ctx, t2, z); vp_shuffle(ctx, t2, x, 0, 0, 1, 1);           /* z0 z0 x1 x1 */
      vp_shuffle(ctx, t1, t2, 0, 2, 0, 2);
      vp_element(ctx, 0x11, t1, base, sc, 0);
      vp_copy(ctx, t1, y); vp_shuffle(ctx, t1, z, 1, 1, 1, 1);           /* y1 y1 z1 z1 */
      vp_copy(ctx, t2, x); vp_shuffle(ctx, t2, y, 2, 2, 2, 2);           /* x2 x2 y2 y2 */
      vp_shuffle(ctx, t1, t2, 0, 2, 0, 2);
      vp_element(ctx, 0x11, t1, base, sc, 16);
      vp_copy(ctx, t1, z); vp_shuffle(ctx, t1, x, 2, 2, 3, 3);           /* z2 z2 x3 x3 */
      vp_copy(ctx, t2, y); vp_shuffle(ctx, t2, z, 3, 3, 3, 3);           /* y3 y3 z3 z3 */
      vp_shuffle(ctx, t1, t2, 0, 2, 0, 2);
      vp_element(ctx, 0x11, t1, base, sc, 32);
      break;
    }
    case VP_AND: case VP_OR: case VP_XOR:
    case VP_ADD: case VP_SUB: case VP_MUL: case VP_DIV: if (integer) {
      bool commutes = o[0] != VP_SUB;
      unsigned code = o[0] == VP_ADD ? (wide ? 0xd4 : 0xfe) : o[0] == VP_SUB ? (wide ? 0xfb : 0xfa) :
                      o[0] == VP_AND ? 0xdb : o[0] == VP_OR ? 0xeb : 0xef; /* paddq/paddd, psubq/psubd */
      #define VP_INT_OP(to, from) do { if (o[0] == VP_MUL) x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, 0x40), to, from, false); \
                                       else vp_sse(ctx, 0x66, code, to, from); } while (0)
      if (d == x) VP_INT_OP(d, y);
      else if (d == y && commutes) VP_INT_OP(d, x);
      else if (d == y) { vp_copy(ctx, t2, x); VP_INT_OP(t2, y); vp_copy(ctx, d, t2); }
      else { vp_copy(ctx, d, x); VP_INT_OP(d, y); }
      #undef VP_INT_OP
      break;
    } else {
      static const unsigned char codes[] = {0x58, 0x5c, 0x59, 0x5e};
      unsigned code = codes[o[0] - VP_ADD];
      if (d == x) vp_sse(ctx, packed, code, d, y);
      else if (d == y && (o[0] == VP_ADD || o[0] == VP_MUL)) vp_sse(ctx, packed, code, d, x);
      else if (d == y) { vp_copy(ctx, t2, x); vp_sse(ctx, packed, code, t2, y); vp_copy(ctx, d, t2); }
      else { vp_copy(ctx, d, x); vp_sse(ctx, packed, code, d, y); }
      break;
    }
    case VP_SUM: {
      if (integer) { vp_sse(ctx, 0x66, o[5] & 1 ? 0xfa : 0xfe, d, x); break; } /* paddd / psubd */
      /* Lane 0, then lanes 1, 2 and 3: the scalar loop's order. */
      unsigned code = o[5] ? 0x5c : 0x58;
      vp_sse(ctx, single, code, d, x);
      for (unsigned lane = 1; lane < lanes; ++lane) {
        vp_sse(ctx, 0x66, 0x70, t1, x); byte(ctx, wide ? 0xee : lane * 0x55); /* pshufd t1, x, lane */
        vp_sse(ctx, single, code, d, t1);
      }
      break;
    }
    default: break;
    }
  }
  uint32_t advance = lanes * step;
  if (advance <= 127) { CODE(0x48, 0x83, 0xc1); byte(ctx, (uint8_t)advance); } /* add rcx, lanes * step */
  else { CODE(0x48, 0x81, 0xc1); word(ctx, advance); }
  if (u27_guard) { CODE(0x48, 0x83, 0xc6); byte(ctx, (uint8_t)lanes); }     /* add rsi, lanes */
  x86_reg_op(ctx, -1, true, OP1(0x39), X_RDX, X_RCX, false);                /* cmp rcx, rdx */
  isa_patch(ctx, isa_branch(ctx, CC_B), loop);
  for (unsigned b = 0; b < bail_count; ++b) isa_patch(ctx, bails[b], ctx->text.n);
  /* Where the scalar loop resumes: the address index, and the counter
     advanced by completed iterations (rsi under guard, else rdi). */
  x86_mem_op(ctx, -1, true, OP1(0x89), X_RCX, (SsaMemory){X_RBP, -1, 1, frame + 16}, false);
  unsigned done_reg = u27_guard ? X_RSI : X_RDI;
  if (counter_step > 1) {
    x86_reg_op(ctx, -1, true, OP1(0x6b), done_reg, done_reg, false);
    byte(ctx, (uint8_t)counter_step);
  }
  x86_mem_op(ctx, -1, true, OP1(0x01), done_reg, (SsaMemory){X_RBP, -1, 1, frame}, false);
  for (uint32_t j = 0; j < ops; ++j) {
    const uint32_t *o = program + VP_WORDS * j;
    if (o[0] == VP_SUM && integer) {
      if (avx2) {
        x86_vex_reg(ctx, 3, false, 1, true, o[1], 0, 0x39, t1); byte(ctx, 1); /* vextracti128 xmm_t1, ymm_o1, 1 */
        x86_vex_reg(ctx, 1, false, 1, false, o[1], o[1], 0xfe, t1);         /* vpaddd */
        x86_vex_reg(ctx, 1, false, 1, false, t1, 0, 0x70, o[1]); byte(ctx, 0x4e);
        x86_vex_reg(ctx, 1, false, 1, false, o[1], o[1], 0xfe, t1);
        x86_vex_reg(ctx, 1, false, 1, false, t1, 0, 0x70, o[1]); byte(ctx, 0xb1);
        x86_vex_reg(ctx, 1, false, 1, false, o[1], o[1], 0xfe, t1);
        x86_vex_reg(ctx, 1, false, 1, false, o[1], 0, 0x7e, X_RAX);         /* vmovd eax, xmm */
      } else {
        /* Fold the lanes, then extend 32 bits as the scalar sum does. */
        vp_sse(ctx, 0x66, 0x70, t1, o[1]); byte(ctx, 0x4e); vp_sse(ctx, 0x66, 0xfe, o[1], t1);
        vp_sse(ctx, 0x66, 0x70, t1, o[1]); byte(ctx, 0xb1); vp_sse(ctx, 0x66, 0xfe, o[1], t1);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x7e), o[1], X_RAX, false);  /* movd eax, sum */
      }
      if (!(o[5] & 2)) CODE(0x48, 0x63, 0xc0);                              /* movsxd rax, eax */
      x86_mem_op(ctx, -1, true, OP1(0x89), X_RAX, (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + 8 * o[4])}, false);
    } else if (o[0] == VP_SUM)
      x86_mem_op(ctx, single, false, OP2(0x0f, 0x11), o[1], (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + bytes * o[4])}, false);
  }
  if (avx2) CODE(0xc5, 0xf8, 0x77);                                         /* vzeroupper */
  for (unsigned k = 0; k < skip_count; ++k) isa_patch(ctx, skips[k], ctx->text.n);
}
static void ssa_pad_nops(BackendContext *ctx, unsigned pad) {
  static const unsigned char nops[][9] = {{0x90}, {0x66, 0x90}, {0x0f, 0x1f, 0x00}, {0x0f, 0x1f, 0x40, 0x00},
    {0x0f, 0x1f, 0x44, 0x00, 0x00}, {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00}, {0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00},
    {0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00}};
  while (pad) { unsigned n = pad > 9 ? 9 : pad; code(ctx, nops[n - 1], n); pad -= n; }
}
static void ssa_svector_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  int32_t frame = (int32_t)e->s->values[v->a].aux;
  unsigned bytes = (unsigned)(v->aux & 0xf), lanes = 16 / bytes;
  bool is_flt = (v->aux & 16) != 0, wide = bytes == 8;
  unsigned one = SSA_XS1 - X_XMM0, two = SSA_XS2 - X_XMM0;
  unsigned op = (unsigned)v->aux2;
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_R10, (SsaMemory){X_RBP, -1, 1, frame}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_R8,  (SsaMemory){X_RBP, -1, 1, frame + 8}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_R9,  (SsaMemory){X_RBP, -1, 1, frame + 16}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_RCX, (SsaMemory){X_RBP, -1, 1, frame + 24}, false);
  /* Fall back to scalar loop if dst overlaps lhs or rhs within a 16-byte vector window. */
  CODE(0x4c,0x89,0xd0, 0x4c,0x29,0xc0, 0x48,0x8d,0x50,0xff, 0x48,0x83,0xfa,0x0f); /* dst - lhs - 1 < 15 */
  size_t overlap1 = isa_branch(ctx, CC_B);
  CODE(0x4c,0x89,0xd0, 0x4c,0x29,0xc8, 0x48,0x8d,0x50,0xff, 0x48,0x83,0xfa,0x0f); /* dst - rhs - 1 < 15 */
  size_t overlap2 = isa_branch(ctx, CC_B);
  CODE(0x48,0x89,0xc8);                           /* mov rax, rcx */
  CODE(0x48,0x83,0xe0); byte(ctx, 256 - lanes);   /* and rax, -lanes */
  CODE(0x48,0xc1,0xe0); byte(ctx, wide ? 3 : 2);  /* shl rax, log2(bytes) */
  CODE(0x48,0x85,0xc0);                           /* test rax, rax */
  size_t tail = isa_branch(ctx, CC_E);
  CODE(0x31,0xd2);                                /* xor edx, edx */
  size_t loop = ctx->text.n;
  x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), two, (SsaMemory){X_R8, X_RDX, 1, 0}, false);
  x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), one, (SsaMemory){X_R9, X_RDX, 1, 0}, false);
  if (is_flt) {
    unsigned char fop = op == DYN_OP_ADD ? 0x58 : op == DYN_OP_SUB ? 0x5c : 0x59;
    x86_reg_op(ctx, wide ? 0x66 : -1, false, OP2(0x0f, fop), two, one, false);
  } else {
    unsigned char iop = op == DYN_OP_ADD ? (wide ? 0xd4 : 0xfe) : op == DYN_OP_SUB ? (wide ? 0xfb : 0xfa)
                      : op == DYN_OP_BIT_AND ? 0xdb : op == DYN_OP_BIT_OR ? 0xeb : 0xef;
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, iop), two, one, false);
  }
  x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), two, (SsaMemory){X_R10, X_RDX, 1, 0}, false);
  CODE(0x48,0x83,0xc2,0x10);                      /* add rdx, 16 */
  CODE(0x48,0x39,0xc2);                           /* cmp rdx, rax */
  isa_patch(ctx, isa_branch(ctx, CC_B), loop);
  x86_reg_op(ctx, -1, true, OP1(0x01), X_RAX, X_R10, false);
  x86_reg_op(ctx, -1, true, OP1(0x01), X_RAX, X_R8, false);
  x86_reg_op(ctx, -1, true, OP1(0x01), X_RAX, X_R9, false);
  CODE(0x48,0x83,0xe1); byte(ctx, lanes - 1);     /* and rcx, lanes - 1 */
  isa_patch(ctx, overlap1, ctx->text.n);
  isa_patch(ctx, overlap2, ctx->text.n);
  isa_patch(ctx, tail, ctx->text.n);
  CODE(0x48,0x85,0xc9);                           /* test rcx, rcx */
  size_t done = isa_branch(ctx, CC_E), scalar = ctx->text.n;
  if (is_flt) {
    int single = wide ? 0xf2 : 0xf3;
    unsigned char fop = op == DYN_OP_ADD ? 0x58 : op == DYN_OP_SUB ? 0x5c : 0x59;
    x86_mem_op(ctx, single, false, OP2(0x0f, 0x10), two, (SsaMemory){X_R8, -1, 1, 0}, false);
    x86_mem_op(ctx, single, false, OP2(0x0f, 0x10), one, (SsaMemory){X_R9, -1, 1, 0}, false);
    x86_reg_op(ctx, single, false, OP2(0x0f, fop), two, one, false);
    x86_mem_op(ctx, single, false, OP2(0x0f, 0x11), two, (SsaMemory){X_R10, -1, 1, 0}, false);
  } else {
    x86_mem_op(ctx, -1, wide, OP1(0x8b), X_RAX, (SsaMemory){X_R8, -1, 1, 0}, false);
    x86_mem_op(ctx, -1, wide, OP1(0x8b), X_RDX, (SsaMemory){X_R9, -1, 1, 0}, false);
    unsigned char iop = op == DYN_OP_ADD ? 0x01 : op == DYN_OP_SUB ? 0x29
                      : op == DYN_OP_BIT_AND ? 0x21 : op == DYN_OP_BIT_OR ? 0x09 : 0x31;
    x86_reg_op(ctx, -1, wide, OP1(iop), X_RDX, X_RAX, false);
    x86_mem_op(ctx, -1, wide, OP1(0x89), X_RAX, (SsaMemory){X_R10, -1, 1, 0}, false);
  }
  x86_reg_op(ctx, -1, true, OP1(0x83), 0, X_R10, false); byte(ctx, bytes);
  x86_reg_op(ctx, -1, true, OP1(0x83), 0, X_R8, false);  byte(ctx, bytes);
  x86_reg_op(ctx, -1, true, OP1(0x83), 0, X_R9, false);  byte(ctx, bytes);
  CODE(0x48,0xff,0xc9);                           /* dec rcx */
  isa_patch(ctx, isa_branch(ctx, CC_NE), scalar);
  isa_patch(ctx, done, ctx->text.n);
}
static void ssa_axpy_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  int32_t frame = (int32_t)e->s->values[v->a].aux;
  unsigned bytes = (unsigned)v->aux, lanes = 16 / bytes, one = SSA_XS1 - X_XMM0, two = SSA_XS2 - X_XMM0, factor = SSA_XS3 - X_XMM0;
  bool wide = bytes == 8;
  int packed = wide ? 0x66 : -1, single = wide ? 0xf2 : 0xf3;
  unsigned char op = v->aux2 == DYN_OP_SUB ? 0x5c : 0x58;
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_R10, (SsaMemory){X_RBP,-1,1,frame}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_R11, (SsaMemory){X_RBP,-1,1,frame + 8}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_RCX, (SsaMemory){X_RBP,-1,1,frame + 16}, false);
  x86_mem_op(ctx, single, false, OP2(0x0f,0x10), factor, (SsaMemory){X_RBP,-1,1,frame + 24}, false);
  if (wide) x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x14), factor, factor, false);
  else { x86_reg_op(ctx, -1, false, OP2(0x0f,0xc6), factor, factor, false); byte(ctx, 0); }
  CODE(0x4c,0x89,0xd0,0x4c,0x29,0xd8,0x48,0x8d,0x50,0xff,0x48,0x83,0xfa,0x0f); /* rdx = dst - src - 1; cmp 15 */
  size_t overlap = isa_branch(ctx, CC_B);
  /* Whole vectors with one byte index into both arrays and one bottom-tested
     branch, as LLVM and GCC lay this loop out; the pointers and the count
     move past them once, after the loop. */
  CODE(0x48,0x89,0xc8);                       /* mov rax, rcx */
  CODE(0x48,0x83,0xe0); byte(ctx, 256 - lanes); /* and rax, -lanes */
  CODE(0x48,0xc1,0xe0); byte(ctx, wide ? 3 : 2); /* shl rax, log2(bytes) */
  CODE(0x48,0x85,0xc0);                       /* test rax, rax */
  size_t tail = isa_branch(ctx, CC_E);
  CODE(0x31,0xd2);                            /* xor edx, edx */
  /* The 38-byte vector loop fits inside one 64-byte fetch line when started on
     a line boundary; crossing a line splits its cmp/jb and costs ~1.85x on matmul. */
  if (!ctx->debug_mode && !ctx->dwarf && !ctx->trace_table) {
    ctx->text_aligned_64 = true;
    if (ctx->shard) ctx->shard->aligned_entry = true;
    unsigned pad = !e->measured_blocks ? SSA_LOOP_ENTRY_ALIGN - 1 : (unsigned)(-ctx->text.n & (SSA_LOOP_ENTRY_ALIGN - 1));
    ssa_pad_nops(ctx, pad);
  }
  size_t loop = ctx->text.n;
  x86_mem_op(ctx, -1, false, OP2(0x0f,0x10), one, (SsaMemory){X_R11,X_RDX,1,0}, false);
  x86_reg_op(ctx, packed, false, OP2(0x0f,0x59), one, factor, false);
  x86_mem_op(ctx, -1, false, OP2(0x0f,0x10), two, (SsaMemory){X_R10,X_RDX,1,0}, false);
  x86_reg_op(ctx, packed, false, OP2(0x0f,op), two, one, false);
  x86_mem_op(ctx, -1, false, OP2(0x0f,0x11), two, (SsaMemory){X_R10,X_RDX,1,0}, false);
  CODE(0x48,0x83,0xc2,0x10);                  /* add rdx, 16 */
  CODE(0x48,0x39,0xc2);                       /* cmp rdx, rax */
  isa_patch(ctx, isa_branch(ctx, CC_B), loop);
  CODE(0x49,0x01,0xc2,0x49,0x01,0xc3);        /* add r10, rax; add r11, rax */
  CODE(0x48,0x83,0xe1); byte(ctx, lanes - 1); /* and rcx, lanes - 1 */
  isa_patch(ctx, overlap, ctx->text.n); isa_patch(ctx, tail, ctx->text.n);
  CODE(0x48,0x85,0xc9);
  size_t done = isa_branch(ctx, CC_E), scalar = ctx->text.n;
  x86_mem_op(ctx, single, false, OP2(0x0f,0x10), one, (SsaMemory){X_R11,-1,1,0}, false);
  x86_reg_op(ctx, single, false, OP2(0x0f,0x59), one, factor, false);
  x86_mem_op(ctx, single, false, OP2(0x0f,0x10), two, (SsaMemory){X_R10,-1,1,0}, false);
  x86_reg_op(ctx, single, false, OP2(0x0f,op), two, one, false);
  x86_mem_op(ctx, single, false, OP2(0x0f,0x11), two, (SsaMemory){X_R10,-1,1,0}, false);
  CODE(0x49,0x83,0xc2); byte(ctx, bytes);
  CODE(0x49,0x83,0xc3); byte(ctx, bytes);
  CODE(0x48,0xff,0xc9);
  isa_patch(ctx, isa_branch(ctx, CC_NE), scalar);
  isa_patch(ctx, done, ctx->text.n);
}
/* Wrapping integer addition is associative, so whole lanes sum in XS3. SSE2 has
   no 32-bit lane multiply: odd and even lanes square separately and recombine. */
static void ssa_sum_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  SsaMove moves[3] = {ssa_source(e, v->a), ssa_source(e, v->b), ssa_source(e, v->c)};
  unsigned registers[3] = {X_R10, X_R11, X_RCX};
  for (unsigned i = 0; i < 3; ++i) {
    moves[i].dst_kind = L_REG; moves[i].dst = registers[i]; moves[i].cls = SC_INT;
  }
  ssa_parallel(e, moves, 3);
  unsigned bytes = (unsigned)v->aux, lanes = 16 / bytes, one = SSA_XS1 - X_XMM0, two = SSA_XS2 - X_XMM0, total = SSA_XS3 - X_XMM0;
  bool wide = bytes == 8, square = v->aux2 & 1, sign = v->aux2 & 2;
  unsigned char add = wide ? 0xd4 : 0xfe;
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xef), total, total, false);
  CODE(0x49,0x83,0xfb); byte(ctx, lanes);
  size_t short_input = isa_branch(ctx, CC_B), loop = ctx->text.n;
  x86_mem_op(ctx, 0xf3, false, OP2(0x0f,0x6f), one, (SsaMemory){X_R10,-1,1,0}, false);
  if (square) {
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), two, one, false); byte(ctx, 0xf5);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xf4), one, one, false);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xf4), two, two, false);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), one, one, false); byte(ctx, 0x08);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), two, two, false); byte(ctx, 0x08);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x62), one, two, false);
  }
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,add), total, one, false);
  CODE(0x49,0x83,0xc2,0x10,0x49,0x83,0xeb); byte(ctx, lanes);
  CODE(0x49,0x83,0xfb); byte(ctx, lanes);
  isa_patch(ctx, isa_branch(ctx, CC_AE), loop);
  isa_patch(ctx, short_input, ctx->text.n);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), one, total, false); byte(ctx, 0x4e);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,add), total, one, false);
  if (!wide) {
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), one, total, false); byte(ctx, 0xb1);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,add), total, one, false);
  }
  x86_reg_op(ctx, 0x66, wide, OP2(0x0f,0x7e), total, X_RAX, false);
  if (wide) byte(ctx, 0x48);
  CODE(0x01,0xc1);
  CODE(0x4d,0x85,0xdb);
  size_t empty = isa_branch(ctx, CC_E), scalar = ctx->text.n;
  x86_mem_op(ctx, -1, wide, OP1(0x8b), X_RAX, (SsaMemory){X_R10,-1,1,0}, false);
  if (square) CODE(0x0f,0xaf,0xc0);
  if (wide) byte(ctx, 0x48);
  CODE(0x01,0xc1,0x49,0x83,0xc2); byte(ctx, bytes);
  CODE(0x49,0xff,0xcb);
  isa_patch(ctx, isa_branch(ctx, CC_NE), scalar);
  isa_patch(ctx, empty, ctx->text.n);
  if (!wide) { if (sign) CODE(0x48,0x63,0xc9); else CODE(0x89,0xc9); }
  ssa_put(e, v, X_RCX);
}
/* SO_COPYN: c bytes from b to a with the result of a forward byte loop,
   overlap included. Disjoint ranges of 32 to 1023 bytes move 16 bytes at a
   time; larger or overlapping ones, and every one under --no-float, use
   rep movsb from 32 bytes. Below that, disjoint ranges
   copy 8 or 4 bytes at a time, the last move overlapping the one before;
   overlapping ranges go one byte at a time. RAX and R11 carry the data. */
static void ssa_copy_bytes(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  SsaMove moves[3] = {ssa_source(e, v->a), ssa_source(e, v->b), ssa_source(e, v->c)};
  moves[0].dst_kind = moves[1].dst_kind = moves[2].dst_kind = L_REG;
  moves[0].dst = X_RDI; moves[1].dst = X_RSI; moves[2].dst = X_RCX;
  moves[0].cls = moves[1].cls = moves[2].cls = SC_INT;
  if (ctx->win64) CODE(0x56, 0x57); /* RSI and RDI are callee-saved on Windows */
  ssa_parallel(e, moves, 3);
  CODE(0x48, 0x83, 0xf9, 0x20, 0x0f, 0x83); size_t large = ctx->text.n; word(ctx, 0); /* cmp rcx, 32; jae */
  /* Disjoint: rdi - rsi >= rcx and rsi - rdi >= rcx, unsigned. */
  CODE(0x48, 0x89, 0xf8, 0x48, 0x29, 0xf0, 0x48, 0x39, 0xc8, 0x0f, 0x82);              /* rax = rdi - rsi; cmp rax, rcx; jb */
  size_t overlap1 = ctx->text.n; word(ctx, 0);
  CODE(0x48, 0x89, 0xf0, 0x48, 0x29, 0xf8, 0x48, 0x39, 0xc8, 0x0f, 0x82);              /* rax = rsi - rdi; cmp rax, rcx; jb */
  size_t overlap2 = ctx->text.n; word(ctx, 0);
  CODE(0x48, 0x83, 0xf9, 0x08, 0x0f, 0x82); size_t under8 = ctx->text.n; word(ctx, 0); /* cmp rcx, 8; jb */
  /* 8 to 31 bytes: the last 8 first, then 8 at a time from the start. */
  CODE(0x4c, 0x8b, 0x5c, 0x0e, 0xf8, 0x4c, 0x89, 0x5c, 0x0f, 0xf8);                    /* r11 = [rsi+rcx-8]; [rdi+rcx-8] = r11 */
  size_t words = ctx->text.n;
  CODE(0x48, 0x8b, 0x06, 0x48, 0x89, 0x07);                                           /* rax = [rsi]; [rdi] = rax */
  CODE(0x48, 0x83, 0xc6, 0x08, 0x48, 0x83, 0xc7, 0x08, 0x48, 0x83, 0xe9, 0x08);       /* rsi += 8; rdi += 8; rcx -= 8 */
  CODE(0x48, 0x83, 0xf9, 0x08, 0x0f, 0x83); word(ctx, (uint32_t)((int64_t)words - (int64_t)(ctx->text.n + 4))); /* cmp 8; jae */
  byte(ctx, 0xe9); size_t done_words = ctx->text.n; word(ctx, 0);
  patch_word(ctx, under8, (uint32_t)(ctx->text.n - under8 - 4));
  CODE(0x48, 0x83, 0xf9, 0x04, 0x0f, 0x82); size_t under4 = ctx->text.n; word(ctx, 0); /* cmp rcx, 4; jb */
  CODE(0x8b, 0x06, 0x44, 0x8b, 0x5c, 0x0e, 0xfc, 0x89, 0x07, 0x44, 0x89, 0x5c, 0x0f, 0xfc); /* 4 from each end */
  byte(ctx, 0xe9); size_t done_halves = ctx->text.n; word(ctx, 0);
  patch_word(ctx, under4, (uint32_t)(ctx->text.n - under4 - 4));
  patch_word(ctx, overlap1, (uint32_t)(ctx->text.n - overlap1 - 4));
  patch_word(ctx, overlap2, (uint32_t)(ctx->text.n - overlap2 - 4));
  CODE(0x48, 0x85, 0xc9, 0x0f, 0x84); size_t done_bytes = ctx->text.n; word(ctx, 0);  /* test rcx, rcx; jz */
  size_t bytes = ctx->text.n;
  CODE(0x8a, 0x06, 0x88, 0x07, 0x48, 0xff, 0xc6, 0x48, 0xff, 0xc7, 0x48, 0xff, 0xc9); /* one byte; rsi++; rdi++; rcx-- */
  CODE(0x0f, 0x85); word(ctx, (uint32_t)((int64_t)bytes - (int64_t)(ctx->text.n + 4)));
  byte(ctx, 0xe9); size_t done_tail = ctx->text.n; word(ctx, 0);
  patch_word(ctx, large, (uint32_t)(ctx->text.n - large - 4));
  size_t done_vector = SIZE_MAX;
  if (!ctx->no_float) {
    /* 32 to 1023 disjoint bytes: the last 32 first, then 32 at a time from
       the start with unaligned 16-byte moves. rep movsb costs a fixed 20 to
       30 cycles to start, which dominated short string writes. */
    unsigned x = SSA_XS1 - X_XMM0;
    CODE(0x48, 0x81, 0xf9); word(ctx, 1024); CODE(0x0f, 0x83); size_t huge = ctx->text.n; word(ctx, 0); /* cmp rcx, 1024; jae */
    CODE(0x48, 0x89, 0xf8, 0x48, 0x29, 0xf0, 0x48, 0x39, 0xc8, 0x0f, 0x82);            /* rax = rdi - rsi; cmp rax, rcx; jb */
    size_t overlap3 = ctx->text.n; word(ctx, 0);
    CODE(0x48, 0x89, 0xf0, 0x48, 0x29, 0xf8, 0x48, 0x39, 0xc8, 0x0f, 0x82);            /* rax = rsi - rdi; cmp rax, rcx; jb */
    size_t overlap4 = ctx->text.n; word(ctx, 0);
    for (int32_t at = -32; at < 0; at += 16) {
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x, (SsaMemory){X_RSI, X_RCX, 1, at}, false); /* movdqu */
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x, (SsaMemory){X_RDI, X_RCX, 1, at}, false);
    }
    size_t vector = ctx->text.n;
    for (int32_t at = 0; at < 32; at += 16) {
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x, (SsaMemory){X_RSI, -1, 1, at}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x, (SsaMemory){X_RDI, -1, 1, at}, false);
    }
    CODE(0x48, 0x83, 0xc6, 0x20, 0x48, 0x83, 0xc7, 0x20, 0x48, 0x83, 0xe9, 0x20);     /* rsi += 32; rdi += 32; rcx -= 32 */
    CODE(0x48, 0x83, 0xf9, 0x20, 0x0f, 0x87); word(ctx, (uint32_t)((int64_t)vector - (int64_t)(ctx->text.n + 4))); /* cmp 32; ja */
    byte(ctx, 0xe9); done_vector = ctx->text.n; word(ctx, 0);
    patch_word(ctx, huge, (uint32_t)(ctx->text.n - huge - 4));
    patch_word(ctx, overlap3, (uint32_t)(ctx->text.n - overlap3 - 4));
    patch_word(ctx, overlap4, (uint32_t)(ctx->text.n - overlap4 - 4));
  }
  CODE(0xf3, 0xa4);                                                                    /* rep movsb */
  if (done_vector != SIZE_MAX) patch_word(ctx, done_vector, (uint32_t)(ctx->text.n - done_vector - 4));
  patch_word(ctx, done_words, (uint32_t)(ctx->text.n - done_words - 4));
  patch_word(ctx, done_halves, (uint32_t)(ctx->text.n - done_halves - 4));
  patch_word(ctx, done_bytes, (uint32_t)(ctx->text.n - done_bytes - 4));
  patch_word(ctx, done_tail, (uint32_t)(ctx->text.n - done_tail - 4));
  if (ctx->win64) CODE(0x5f, 0x5e);
}
static void a64s_store_outgoing(SsaEmit *e, int32_t value, uint32_t offset, unsigned width);
/* The name dyn_check_failed reports: the function, and in debug builds
   "at path:line" for the statement, as the tree emitter writes it. */
static size_t ssa_check_name(SsaEmit *e, uint32_t origin, uint32_t pos, size_t *length) {
  BackendContext *ctx = e->ctx; Ssa *s = e->s;
  const char *name = report_name(origin && origin <= s->ir->function_count ? &s->ir->functions[origin - 1] : s->f);
  size_t n = strlen(name);
  if (n > 800) n = 800;
  char located[801];
  if (ctx->debug_mode && ctx->debug_locations && pos) {
    const char *path; unsigned line, column;
    dyn_location_get(ctx->debug_locations, ctx->debug_source, pos - 1, &path, &line, &column);
    int written = snprintf(located, sizeof(located), "%.*s at %s:%u", (int)n, name, path, line);
    if (written > 0) {
      name = located;
      n = (size_t)written < sizeof(located) ? (size_t)written : sizeof(located) - 1;
    }
  }
  *length = n;
  return literal(ctx, name, n);
}
static void a64s_slot_access(BackendContext *ctx, bool store, unsigned reg, SsaMemory m);
static void rvs_slot_access(BackendContext *ctx, bool store, unsigned reg, SsaMemory m);
/* Records where an index check's operands are, before its failure branch. */
static SsaMove ssa_source(SsaEmit *e, int32_t id);
static void ssa_parallel(SsaEmit *e, SsaMove *moves, uint32_t count);
static void ssa_check_values(SsaEmit *e, const SsaValue *v) {
  e->check_values = e->ctx->debug_mode && v->aux == GUARD_INDEX;
  if (!e->check_values) return;
  e->check_index = ssa_source(e, v->a);
  e->check_limit = ssa_source(e, v->b);
}
/* dyn_check_failed's third and fourth arguments: the index and the limit. */
static void ssa_report_values(SsaEmit *e, SsaMove index, SsaMove limit) {
  SsaMove moves[2] = {index, limit};
  for (unsigned i = 0; i < 2; ++i) {
    moves[i].dst_kind = L_REG; moves[i].dst = ssa_location_register(e->ctx, 2 + (int)i); moves[i].cls = SC_INT;
  }
  ssa_parallel(e, moves, 2);
}
/* Debug builds: the statement at pos begins. Records a line row for the
   debugger and for stack traces. */
static void ssa_debug_position(SsaEmit *e, uint32_t pos) {
  BackendContext *ctx = e->ctx;
  if (!pos || pos == e->last_pos || !ctx->debug_locations) return;
  e->last_pos = pos;
  if (!ctx->dwarf && !ctx->trace_table) return;
  const char *path; unsigned line, column;
  dyn_location_get(ctx->debug_locations, ctx->debug_source, pos - 1, &path, &line, &column);
  e->rows = ssa_grow(e->s, e->rows, &e->row_capacity, e->row_count + 1, sizeof(*e->rows));
  if (e->s->failed) return;
  e->rows[e->row_count].pc = ctx->text.n; e->rows[e->row_count].path = path;
  e->rows[e->row_count].line = line; e->rows[e->row_count].column = column;
  e->rows[e->row_count].pos = pos; e->rows[e->row_count++].prologue_end = false;
}
static void ssa_debug_epilogue(SsaEmit *e) {
  if (!e->ctx->dwarf) return;
  e->epilogues = ssa_grow(e->s, e->epilogues, &e->epilogue_capacity, e->epilogue_count + 1, sizeof(*e->epilogues));
  if (!e->s->failed) e->epilogues[e->epilogue_count++] = e->ctx->text.n;
}
/* Where a call result part arrives: its register, or for x87 parts the
   slot ssa_x87_pop stored it in. */
static SsaMove ssa_result_source(SsaEmit *e, const SsaValue *r) {
  if (r->aux >= X_X87)
    return (SsaMove){.src_kind = L_SLOT, .src = (int32_t)e->s->x87_offset + 8 * (int32_t)(r->aux - X_X87), .cls = r->cls};
  return (SsaMove){.src_kind = L_REG, .src = ssa_result_register(e->ctx, r->aux), .cls = r->cls};
}
/* Empties the x87 stack after a call that returned float leaves there,
   st(0) first, into Ssa.x87_offset: the stack must be empty again before
   any other call. */
static void ssa_x87_pop(SsaEmit *e, const SsaValue *call) {
  BackendContext *ctx = e->ctx;
  unsigned count = call->x87 & 3u;
  for (unsigned j = 0; j < count; ++j) {
    bool f32 = (call->x87 >> (2 + j)) & 1u;
    /* fstp dword/qword [rbp + disp32] */
    byte(ctx, f32 ? 0xd9 : 0xdd); byte(ctx, 0x9d); word(ctx, (uint32_t)((int32_t)e->s->x87_offset + 8 * (int32_t)j));
  }
}
static void ssa_call_emit(SsaEmit *e, SsaBlock *block, uint32_t *k) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  uint32_t id = block->values.items[*k];
  SsaValue *v = &s->values[id];
  SsaMove moves[1100]; uint32_t count = 0;
  if (v->count > 1000) { ctx->text.failed = true; return; }
  /* Values kept in caller-saved registers across this call. */
  SsaAlloc *alloc = e->alloc;
  uint32_t first_save = 0, high = alloc->save_count;
  while (first_save < high) {
    uint32_t mid = (first_save + high) / 2;
    if (alloc->saves[mid].call < id) first_save = mid + 1; else high = mid;
  }
  uint32_t end_save = first_save;
  while (end_save < alloc->save_count && alloc->saves[end_save].call == id) ++end_save;
  for (uint32_t i = first_save; i < end_save; ++i) {
    SsaValue *w = &s->values[alloc->saves[i].value];
    uint32_t extra = ssa_class_slots(w->cls) - 1;
    ssa_transfer(e, L_SLOT, (int32_t)(e->spill_base - 8 * ((uint32_t)alloc->saves[i].slot + extra)), L_REG, w->reg, w->cls, X_R11);
  }
  /* Memory-class arguments copy into the outgoing area first; registers
     still hold every other argument. */
  for (uint32_t i = 0; i < v->count; ++i) {
    int32_t value = (int32_t)s->lists[v->list + 3 * i], location = (int32_t)s->lists[v->list + 3 * i + 1];
    int32_t bytes = (int32_t)s->lists[v->list + 3 * i + 2];
    if (bytes <= 0) continue;
    SsaMove from = ssa_source(e, value);
    if (ctx->rv64) {
      /* x7 walks the source; eight-byte words then single bytes. */
      rvs_transfer(e, L_REG, 7, from.src_kind, from.src, SC_INT);
      for (int32_t at = 0; at < bytes;) {
        bool whole = bytes - at >= 8;
        rv_memory(ctx, false, 6, 7, at, whole ? 3 : 4, false);
        rv_memory(ctx, true, 6, 2, location - SSA_STACK + at, whole ? 3 : 0, false);
        at += whole ? 8 : 1;
      }
      continue;
    }
    ssa_transfer(e, L_REG, X_R10, from.src_kind, from.src, SC_INT, X_R11);
    if (bytes >= 64) {
      /* Large copies use rep movsb with RSI, RDI and RCX saved around it:
         they may hold arguments already. The pushes move RSP by 24. */
      CODE(0x56, 0x57, 0x51);                                      /* push rsi; push rdi; push rcx */
      CODE(0x4c, 0x89, 0xd6);                                      /* mov rsi, r10 */
      CODE(0x48, 0x8d, 0xbc, 0x24); word(ctx, (uint32_t)(location - SSA_STACK + 24)); /* lea rdi, [rsp + 24 + at] */
      byte(ctx, 0xb9); word(ctx, (uint32_t)bytes);                 /* mov ecx, bytes */
      CODE(0xf3, 0xa4);                                            /* rep movsb */
      CODE(0x59, 0x5f, 0x5e);                                      /* pop rcx; pop rdi; pop rsi */
      continue;
    }
    for (int32_t at = 0; at < bytes;) {
      unsigned width = bytes - at >= 8 ? 8 : bytes - at >= 4 ? 4 : bytes - at >= 2 ? 2 : 1;
      int prefix = width == 2 ? 0x66 : -1;
      x86_mem_op(ctx, prefix, width == 8, width == 1 ? OP1(0x8a) : OP1(0x8b), X_R11, (SsaMemory){X_R10, -1, 1, at}, true);
      x86_mem_op(ctx, prefix, width == 8, width == 1 ? OP1(0x88) : OP1(0x89), X_R11,
                 (SsaMemory){X_RSP, -1, 1, location - SSA_STACK + at}, true);
      at += (int32_t)width;
    }
  }
  for (uint32_t i = 0; i < v->count && ctx->a64; ++i) {
    int32_t value = (int32_t)s->lists[v->list + 3 * i], location = (int32_t)s->lists[v->list + 3 * i + 1];
    int32_t bytes = (int32_t)s->lists[v->list + 3 * i + 2];
    if (location < SSA_STACK || bytes > 0) continue;
    a64s_store_outgoing(e, value, (uint32_t)(location - SSA_STACK), bytes ? (unsigned)-bytes : 8);
  }
  for (uint32_t i = 0; i < v->count; ++i) {
    int32_t value = (int32_t)s->lists[v->list + 3 * i], location = (int32_t)s->lists[v->list + 3 * i + 1];
    int32_t bytes = (int32_t)s->lists[v->list + 3 * i + 2];
    if (bytes > 0 || (ctx->a64 && location >= SSA_STACK)) continue;
    SsaMove m = ssa_source(e, value);
    if (location >= SSA_STACK) { m.dst_kind = L_OUT; m.dst = location - SSA_STACK; }
    else { m.dst_kind = L_REG; m.dst = ssa_location_register(ctx, location); }
    moves[count++] = m;
  }
  ssa_parallel(e, moves, count);
  if (e->has_avx2 && !ctx->a64 && !ctx->rv64) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
  if (v->aux2 == 2 && ctx->a64) a64_word(ctx, 0xd63f0120u); /* blr x9 */
  else if (v->aux2 == 2 && ctx->rv64) rv_i(ctx, 0x67, 1, 28, 0, 0); /* jalr ra, x28 */
  else if (v->aux2 == 2 && v->al_count) {
    CODE(0x49, 0x89, 0xc3);                       /* mov r11, rax */
    byte(ctx, 0xb8); word(ctx, v->al_count - 1u); /* mov eax, count */
    CODE(0x41, 0xff, 0xd3);                       /* call r11 */
  }
  else if (v->aux2 == 2) CODE(0xff, 0xd0); /* call rax */
  else if (v->aux2 == 1) {
    if (v->aux == 1) trace_start_argument(ctx);
    if (v->aux == RUNTIME_PROFILE_WRITE) profile_write_argument(ctx);
    runtime_call(ctx, (unsigned)v->aux);
  }
  else if (ctx->win64) { byte(ctx, 0xe8); relocate(ctx, (unsigned)v->aux, R_X86_64_PLT32, -4); word(ctx, 0); } /* home area is in the frame */
  else isa_call_symbol(ctx, (unsigned)v->aux);
  e->call_end = ctx->text.n;
  ssa_x87_pop(e, v);
  /* Results follow their call directly. */
  count = 0;
  while (*k + 1 < block->values.count && s->values[block->values.items[*k + 1]].op == SO_RESULT &&
         s->values[block->values.items[*k + 1]].a == (int32_t)id) {
    ++*k;
    SsaValue *r = &s->values[block->values.items[*k]];
    if (r->dead || (r->reg < 0 && r->slot < 0)) continue;
    SsaMove m = ssa_result_source(e, r);
    ssa_destination(e, &m, (int32_t)block->values.items[*k]);
    moves[count++] = m;
  }
  ssa_parallel(e, moves, count);
  for (uint32_t i = first_save; i < end_save; ++i) {
    SsaValue *w = &s->values[alloc->saves[i].value];
    uint32_t extra = ssa_class_slots(w->cls) - 1;
    ssa_transfer(e, L_REG, w->reg, L_SLOT, (int32_t)(e->spill_base - 8 * ((uint32_t)alloc->saves[i].slot + extra)), w->cls, X_R11);
  }
}
#include "ssa_simd_emit.inc"
static void ssa_emit_value(SsaEmit *e, SsaBlock *block, uint32_t *k) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  uint32_t id = block->values.items[*k];
  SsaValue *v = &s->values[id];
  e->check_origin = v->check_origin;
  e->check_pos = v->pos;
  if (v->dead && v->op != SO_CALL) return;
  /* An and or 1-bit bool ext fused into its test (ssa_fuse) is emitted there. */
  if ((v->op == SO_AND || (v->op == SO_EXT && v->aux == 1)) && v->fused) return;
  unsigned d;
  int32_t imm, imm32_scratch = 0;
  switch (v->op) {
  case SO_CONST:
    if (ssa_located(s, v)) {
      d = ssa_target(e, v);
      if (ssa_vec_class(v->cls) && !v->aux) x86_vmove_zero(ctx, d, v->cls);
      else x86_move_immediate(ctx, d, (uint64_t)v->aux);
      ssa_put(e, v, d);
    }
    return;
  case SO_RESULT:
    /* After a protected call, results arrive in the next block. */
    if (s->values[v->a].block != v->block && (v->reg >= 0 || v->slot >= 0)) {
      SsaMove m = ssa_result_source(e, v);
      ssa_destination(e, &m, (int32_t)id);
      uint32_t count = 1;
      while (*k + count < block->values.count && s->values[block->values.items[*k + count]].op == SO_RESULT) ++count;
      SsaMove moves[4]; uint32_t n = 0;
      for (uint32_t j = 0; j < count && j < 4; ++j) {
        SsaValue *r = &s->values[block->values.items[*k + j]];
        if (r->dead || (r->reg < 0 && r->slot < 0)) continue;
        SsaMove move = ssa_result_source(e, r);
        ssa_destination(e, &move, (int32_t)block->values.items[*k + j]);
        moves[n++] = move;
      }
      (void)m;
      ssa_parallel(e, moves, n);
      *k += count - 1;
    }
    return;
  case SO_FRAME: case SO_PHI: case SO_PARAM: case SO_COPY:
    return;
  case SO_ADD: {
    /* Three-address addition through LEA when the result has its own register. */
    SsaValue *x = &s->values[v->a], *y = &s->values[v->b];
    d = ssa_target(e, v);
    bool imm = ssa_imm32(s, v->b, &imm32_scratch);
    if (x->reg >= 0 && (unsigned)x->reg != d && (imm || (y->reg >= 0 && (unsigned)y->reg != d))) {
      SsaMemory m = imm ? (SsaMemory){x->reg, -1, 1, imm32_scratch} : (SsaMemory){x->reg, y->reg, 1, 0};
      if (m.index == X_RSP) { m.index = m.base; m.base = X_RSP; }
      x86_mem_op(ctx, -1, !v->w32, OP1(0x8d), d, m, false);
    } else ssa_alu(e, v, 0, 0x03, true);
    ssa_put(e, v, d);
    return;
  }
  case SO_SUB: ssa_alu(e, v, 5, 0x2b, false); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_AND: {
    uint64_t mask;
    if (!v->w32 && ssa_is_const(s, v->b, &mask) && mask == UINT32_MAX && v->a >= 0) {
      /* x & 0xffffffff: a 32-bit move zero-extends. */
      d = ssa_target(e, v);
      x86_reg_op(ctx, -1, false, OP1(0x8b), d, ssa_get(e, v->a, d), false);
      ssa_put(e, v, d);
      return;
    }
    ssa_alu(e, v, 4, 0x23, true);
    ssa_put(e, v, ssa_target(e, v));
    return;
  }
  case SO_OR: ssa_alu(e, v, 1, 0x0b, true); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_XOR: ssa_alu(e, v, 6, 0x33, true); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_ADDO: case SO_SUBO:
    ssa_alu(e, v, v->op == SO_ADDO ? 0 : 5, v->op == SO_ADDO ? 0x03 : 0x2b, v->op == SO_ADDO);
    ssa_fail_raw(e, v->aux2 ? JCC_O : JCC_B, GUARD_OVERFLOW);
    ssa_put(e, v, ssa_target(e, v));
    return;
  case SO_MUL: case SO_MULO: {
    if (v->op == SO_MULO && !v->aux2) {
      /* Unsigned checked multiply: MUL sets CF and OF on a high half. */
      unsigned rb = ssa_get(e, v->b, X_R11);
      if (rb != X_R11) x86_mov(ctx, X_R11, rb);
      x86_mov(ctx, X_RAX, ssa_get(e, v->a, X_RAX));
      CODE(0x49, 0xf7, 0xe3); /* mul r11 */
      ssa_fail_raw(e, JCC_O, GUARD_OVERFLOW);
      ssa_put(e, v, X_RAX);
      return;
    }
    d = ssa_target(e, v);
    int32_t a = v->a, b = v->b;
    if (ssa_imm32(s, a, &imm) && !ssa_imm32(s, b, &imm)) { int32_t t = a; a = b; b = t; }
    if (ssa_imm32(s, b, &imm)) {
      unsigned ra = ssa_get(e, a, d);
      x86_reg_op(ctx, -1, !v->w32, OP1(0x69), d, ra, false); word(ctx, (uint32_t)imm);
    } else {
      SsaValue *vb = &s->values[b];
      if (vb->reg >= 0 && (unsigned)vb->reg == d && a != b) { int32_t t = a; a = b; b = t; vb = &s->values[b]; }
      x86_mov(ctx, d, ssa_get(e, a, d));
      if (vb->reg < 0 && vb->slot >= 0) x86_mem_op(ctx, -1, !v->w32, OP2(0x0f, 0xaf), d, ssa_slot_memory(e, vb), false);
      else x86_reg_op(ctx, -1, !v->w32, OP2(0x0f, 0xaf), d, ssa_get(e, b, X_R10), false);
    }
    if (v->op == SO_MULO) ssa_fail_raw(e, JCC_O, GUARD_OVERFLOW);
    ssa_put(e, v, d);
    return;
  }
  case SO_SHL: case SO_SHR: case SO_SAR: {
    unsigned extension = v->rotate ? 1 : v->op == SO_SHL ? 4 : v->op == SO_SHR ? 5 : 7;
    d = ssa_target(e, v);
    uint64_t c;
    if (ssa_is_const(s, v->b, &c)) {
      x86_mov(ctx, d, ssa_get(e, v->a, d));
      x86_reg_op(ctx, -1, !v->w32, OP1(0xc1), extension, d, false); byte(ctx, (uint8_t)(c & (v->w32 ? 31 : 63)));
    } else if (ctx->bmi2) {
      unsigned ra = ssa_get(e, v->a, X_R11), rc = ssa_get(e, v->b, X_R10);
      byte(ctx, 0xc4);
      byte(ctx, (~(d >> 3) & 1) << 7 | 1 << 6 | (~(ra >> 3) & 1) << 5 | 0x02);
      byte(ctx, 0x80 | (~rc & 15) << 3 | (v->op == SO_SHL ? 1 : v->op == SO_SHR ? 3 : 2));
      byte(ctx, 0xf7);
      byte(ctx, 0xc0 | (d & 7) << 3 | (ra & 7));
    } else {
      x86_mov(ctx, X_R11, ssa_get(e, v->a, X_R11));
      x86_mov(ctx, X_RCX, ssa_get(e, v->b, X_RCX));
      x86_reg_op(ctx, -1, true, OP1(0xd3), extension, X_R11, false);
      x86_mov(ctx, d, X_R11);
    }
    ssa_put(e, v, d);
    return;
  }
  case SO_DIV: case SO_REM: {
    unsigned rb = ssa_get(e, v->b, X_R11);
    if (rb != X_R11) x86_mov(ctx, X_R11, rb);
    x86_mov(ctx, X_RAX, ssa_get(e, v->a, X_RAX));
    if (v->aux2) CODE(0x48, 0x99, 0x49, 0xf7, 0xfb); /* cqo; idiv r11 */
    else if (v->w32) CODE(0x31, 0xd2, 0x41, 0xf7, 0xf3); /* xor edx, edx; div r11d */
    else CODE(0x31, 0xd2, 0x49, 0xf7, 0xf3); /* xor edx, edx; div r11 */
    ssa_put(e, v, v->op == SO_DIV ? X_RAX : X_RDX);
    return;
  }
  case SO_SELECT: {
    d = ssa_target(e, v);
    SsaValue *c = &s->values[v->a];
    int32_t base = v->c, other = v->b; /* d = base, then CMOVcc d, other */
    bool invert = false;
    SsaValue *vt = &s->values[v->b], *vf = &s->values[v->c];
    bool t_const = vt->op == SO_CONST && !ssa_located(s, vt), f_const = vf->op == SO_CONST && !ssa_located(s, vf);
    if ((t_const && !f_const) || (vt->reg >= 0 && (unsigned)vt->reg == d)) { base = v->b; other = v->c; invert = true; }
    SsaValue *vo = &s->values[other];
    bool other_ok = !(vo->op == SO_CONST && !ssa_located(s, vo)) && vo->op != SO_FRAME && !ssa_remat_sym(s, vo) &&
                    !(vo->reg >= 0 && (unsigned)vo->reg == d) && (vo->reg >= 0 || vo->slot >= 0);
    /* A comparison fused into the select (ssa_fuse) is emitted here: d gets
       its base value first, since immediate loads may write flags, so d must
       not hold a compare operand. */
      SsaValue *vb = &s->values[base];
      bool base_in_d = vb->reg >= 0 && (unsigned)vb->reg == d;
      bool cmp_uses_d = false;
      for (unsigned side = 0; side < 2; ++side) {
        int32_t operand = side ? c->b : c->a;
        if (operand < 0) continue;
        const SsaValue *o = &s->values[operand];
        cmp_uses_d = cmp_uses_d || (o->reg >= 0 && (unsigned)o->reg == d);
        /* An and fused into the compare reads its operands there. */
        if (o->op == SO_AND && o->fused)
          for (unsigned k = 0; k < 2; ++k) {
            int32_t x = k ? o->b : o->a;
            cmp_uses_d = cmp_uses_d || (x >= 0 && s->values[x].reg >= 0 && (unsigned)s->values[x].reg == d);
          }
      }
      /* When d already holds base, no move precedes CMP; safe if c is only used
         once or if live flags already hold c (cmov preserves RFLAGS). */
      if (c->fused && c->op == SO_CMP && other_ok && v->reg >= 0 &&
          (!cmp_uses_d || (base_in_d && (c->uses == 1 || e->flags_cmp == v->a)))) {
      bool base_keeps_flags = (vb->reg >= 0) || (vb->op != SO_CONST && vb->op != SO_FRAME && vb->slot >= 0);
      Cond cond;
      if (e->flags_cmp == v->a && base_keeps_flags) {
        if (!base_in_d) x86_mov(ctx, d, ssa_get(e, base, d));
        cond = e->flags_cond;
      } else {
        if (!base_in_d) x86_mov(ctx, d, ssa_get(e, base, d));
        cond = ssa_compare_values(e, c->a, c->b, (Cond)c->cond);
        e->flags_cmp = v->a;
        e->flags_cond = cond;
      }
      unsigned char op = (unsigned char)(x86_setcc[cond] - 0x50);
      if (invert) op ^= 1;
      if (vo->reg >= 0) x86_reg_op(ctx, -1, true, OP2(0x0f, op), d, (unsigned)vo->reg, false);
      else x86_mem_op(ctx, -1, true, OP2(0x0f, op), d, ssa_slot_memory(e, vo), false);
      ssa_put(e, v, d);
      return;
    }
    e->flags_cmp = -1;
    /* Otherwise the condition as a value in a register, then TEST and CMOV.
       d may be a scratch register itself (a spilled select). */
    unsigned rc;
    if (c->fused && c->op == SO_CMP) {
      Cond cond = ssa_compare_values(e, c->a, c->b, (Cond)c->cond);
      ssa_setcc(ctx, X_R10, cond);
      x86_reg_op(ctx, -1, false, OP2(0x0f, 0xb6), X_R10, X_R10, true); /* movzx r10d, r10b */
      rc = X_R10;
    } else rc = ssa_get(e, v->a, X_R10);
    if (rc == d) { x86_mov(ctx, X_R10, rc); rc = X_R10; }
    /* base goes into d first; other is the CMOV source. */
    unsigned char cmov = 0x45; /* cmovne: d = other when the condition holds */
    base = v->c; other = v->b;
    if (vt->reg >= 0 && (unsigned)vt->reg == d) { base = v->b; other = v->c; cmov = 0x44; }
    if (!(s->values[base].reg >= 0 && (unsigned)s->values[base].reg == d)) x86_mov(ctx, d, ssa_get(e, base, d));
    x86_reg_op(ctx, -1, true, OP1(0x85), rc, rc, false);
    vo = &s->values[other];
    if (vo->reg >= 0) x86_reg_op(ctx, -1, true, OP2(0x0f, cmov), d, (unsigned)vo->reg, false);
    else if (vo->op != SO_CONST && vo->op != SO_FRAME && vo->slot >= 0)
      x86_mem_op(ctx, -1, true, OP2(0x0f, cmov), d, ssa_slot_memory(e, vo), false);
    else {
      /* A constant or frame address: into a scratch register the condition
         no longer needs, without touching the flags (no XOR). */
      unsigned scratch = d == X_R10 ? X_R11 : X_R10;
      if (vo->op == SO_CONST) {
        uint64_t n = (uint64_t)vo->aux;
        if (n <= UINT32_MAX) { if (scratch >= 8) byte(ctx, 0x41); byte(ctx, 0xb8 + (scratch & 7)); word(ctx, (uint32_t)n); }
        else x86_move_immediate(ctx, scratch, n);
      } else if (ssa_remat_sym(s, vo)) x86_emit_symbol(ctx, scratch, vo);
      else x86_mem_op(ctx, -1, true, OP1(0x8d), scratch, (SsaMemory){X_RBP, -1, 1, (int32_t)vo->aux}, false);
      x86_reg_op(ctx, -1, true, OP2(0x0f, cmov), d, scratch, false);
    }
    ssa_put(e, v, d);
    return;
  }
  case SO_MULH: {
    /* A register operand serves as it is (a loop keeps a division's magic
       constant in one); only rax, which takes a, needs a copy. */
    unsigned rb = ssa_get(e, v->b, X_R11);
    if (rb == X_RAX) { x86_mov(ctx, X_R11, rb); rb = X_R11; }
    x86_mov(ctx, X_RAX, ssa_get(e, v->a, X_RAX));
    x86_reg_op(ctx, -1, true, OP1(0xf7), v->aux2 ? 5 : 4, rb, false); /* imul or mul: rdx:rax */
    ssa_put(e, v, X_RDX);
    return;
  }
  case SO_NEG: case SO_NOT:
    d = ssa_target(e, v);
    x86_mov(ctx, d, ssa_get(e, v->a, d));
    x86_reg_op(ctx, -1, !v->w32, OP1(0xf7), v->op == SO_NEG ? 3 : 2, d, false);
    ssa_put(e, v, d);
    return;
  case SO_EXT:
    d = ssa_target(e, v);
    ssa_extend_register(ctx, d, ssa_get(e, v->a, d), (unsigned)v->aux, v->aux2 != 0);
    ssa_put(e, v, d);
    return;
  case SO_CMP: {
    if (v->fused) return;
    Cond cond = ssa_compare_values(e, v->a, v->b, (Cond)v->cond);
    d = ssa_target(e, v);
    ssa_setcc(ctx, d, cond);
    ssa_extend_register(ctx, d, d, 8, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_FCMP: {
    if (v->fused) return;
    bool f32 = s->values[v->a].cls == SC_F32;
    unsigned ra = ssa_get(e, v->a, SSA_XS1), rb = ssa_get(e, v->b, SSA_XS2);
    x86_reg_op(ctx, f32 ? -1 : 0x66, false, OP2(0x0f, 0x2e), ra - X_XMM0, rb - X_XMM0, false);
    static const unsigned char predicates[] = {0x94, 0x95, 0x92, 0x96, 0x97, 0x93};
    d = ssa_target(e, v);
    unsigned op = (unsigned)v->aux;
    x86_reg_op(ctx, -1, false, OP2(0x0f, predicates[op]), 0, d, true);
    x86_reg_op(ctx, -1, false, OP2(0x0f, op == 1 ? 0x9a : 0x9b), 0, X_R10, true);
    x86_reg_op(ctx, -1, false, OP1(op == 1 ? 0x08 : 0x20), X_R10, d, true);
    ssa_extend_register(ctx, d, d, 8, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_VPAIR: {
    /* addps/subps/mulps: ssa_float_op's form without a scalar prefix. */
    int32_t a = v->a, b = v->b;
    unsigned opcode = (unsigned)v->aux;
    d = ssa_target(e, v);
    SsaValue *vb = &s->values[b];
    if (vb->reg >= 0 && (unsigned)vb->reg == d && a != b) {
      if (opcode != 0x5c) { int32_t t = a; a = b; b = t; vb = &s->values[b]; }
      else { x86_mov(ctx, SSA_XS2, d); x86_mov(ctx, d, ssa_get(e, a, d)); x86_reg_op(ctx, -1, false, OP2(0x0f, opcode), d - X_XMM0, SSA_XS2 - X_XMM0, false); ssa_put(e, v, d); return; }
    }
    x86_mov(ctx, d, ssa_get(e, a, d));
    x86_reg_op(ctx, -1, false, OP2(0x0f, opcode), d - X_XMM0, ssa_get(e, b, SSA_XS2) - X_XMM0, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_VPACK: {
    d = ssa_target(e, v);
    unsigned second = ssa_get(e, v->b, SSA_XS2);
    if (second == d && v->a != v->b) { x86_mov(ctx, SSA_XS2, d); second = SSA_XS2; }
    x86_mov(ctx, d, ssa_get(e, v->a, d));
    x86_reg_op(ctx, -1, false, OP2(0x0f, 0x14), d - X_XMM0, second - X_XMM0, false); /* unpcklps */
    ssa_put(e, v, d);
    return;
  }
  case SO_VLANE: {
    d = ssa_target(e, v);
    unsigned source = ssa_get(e, v->a, d);
    if (v->aux == 0) x86_mov(ctx, d, source);
    else { x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), d - X_XMM0, source - X_XMM0, false); byte(ctx, 0x55); } /* pshufd */
    ssa_put(e, v, d);
    return;
  }
  case SO_VHADD: {
    d = ssa_target(e, v);
    unsigned source = ssa_get(e, v->a, SSA_XS1);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), SSA_XS2 - X_XMM0, source - X_XMM0, false); byte(ctx, 0x55);
    x86_mov(ctx, d, source);
    x86_reg_op(ctx, 0xf3, false, OP2(0x0f, 0x58), d - X_XMM0, SSA_XS2 - X_XMM0, false); /* addss */
    ssa_put(e, v, d);
    return;
  }
  case SO_FADD: ssa_float_op(e, v, 0x58, true); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_FSUB: ssa_float_op(e, v, 0x5c, false); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_FMUL: ssa_float_op(e, v, 0x59, true); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_FDIV: ssa_float_op(e, v, 0x5e, false); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_MATH:
    if (v->aux == DYN_MATH_INTRINSIC_FMA) {
      /* Snapshot every source before the destructive 213 form. The three
         scratch registers are excluded from allocation on both x64 ABIs. */
      x86_mov(ctx, SSA_XS1, ssa_get(e, v->a, SSA_XS1));
      x86_mov(ctx, SSA_XS2, ssa_get(e, v->b, SSA_XS2));
      x86_mov(ctx, SSA_XS3, ssa_get(e, v->c, SSA_XS3));
      unsigned rd = SSA_XS1 - X_XMM0, rb = SSA_XS2 - X_XMM0, rc = SSA_XS3 - X_XMM0;
      byte(ctx,0xc4);
      byte(ctx,0x42 | ((~rd >> 3 & 1) << 7) | ((~rc >> 3 & 1) << 5));
      byte(ctx,(v->cls == SC_F64 ? 0x80 : 0) | ((~rb & 15) << 3) | 1);
      CODE(0xa9); byte(ctx,0xc0 | (rd & 7) << 3 | (rc & 7));
      ssa_put(e, v, SSA_XS1);
      return;
    }
    d = ssa_target(e, v);
    if (v->aux == DYN_MATH_INTRINSIC_SQRT)
      x86_reg_op(ctx, v->cls == SC_F32 ? 0xf3 : 0xf2, false, OP2(0x0f, 0x51),
                 d - X_XMM0, ssa_get(e, v->a, SSA_XS1) - X_XMM0, false);
    else if (v->aux == DYN_MATH_INTRINSIC_FLOOR || v->aux == DYN_MATH_INTRINSIC_CEIL || v->aux == DYN_MATH_INTRINSIC_TRUNC) {
      x86_reg_op(ctx, 0x66, false, OP3(0x0f,0x3a,v->cls == SC_F32 ? 0x0a : 0x0b), d - X_XMM0,
                 ssa_get(e, v->a, SSA_XS1) - X_XMM0, false);
      byte(ctx,v->aux == DYN_MATH_INTRINSIC_FLOOR ? 9 : v->aux == DYN_MATH_INTRINSIC_CEIL ? 10 : 11);
    } else { ctx->text.failed = true; return; }
    ssa_put(e, v, d);
    return;
  case SO_FNEG:
    d = ssa_target(e, v);
    x86_mov(ctx, d, ssa_get(e, v->a, d));
    x86_move_immediate(ctx, X_R11, v->cls == SC_F32 ? UINT64_C(0x80000000) : UINT64_C(1) << 63);
    x86_mov(ctx, SSA_XS2, X_R11);
    x86_reg_op(ctx, -1, false, OP2(0x0f, 0x57), d - X_XMM0, SSA_XS2 - X_XMM0, false);
    ssa_put(e, v, d);
    return;
  case SO_ITOF: {
    bool f32 = v->cls == SC_F32;
    int prefix = f32 ? 0xf3 : 0xf2;
    d = ssa_target(e, v);
    unsigned ra = ssa_get(e, v->a, X_R11);
    x86_reg_op(ctx, -1, false, OP2(0x0f, 0x57), d - X_XMM0, d - X_XMM0, false);
    if (v->aux) {
      /* Unsigned 64-bit: halve values with the top bit set, keeping a sticky
         low bit, convert, then double. */
      x86_mov(ctx, X_R11, ra);
      CODE(0x4d, 0x85, 0xdb, 0x0f, 0x89); size_t ordinary = ctx->text.n; word(ctx, 0); /* test r11, r11; jns */
      CODE(0x4d, 0x89, 0xda, 0x41, 0x83, 0xe2, 0x01, 0x49, 0xd1, 0xeb, 0x4d, 0x09, 0xd3); /* r10=r11&1; r11>>=1; r11|=r10 */
      x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2a), d - X_XMM0, X_R11, false);
      x86_reg_op(ctx, prefix, false, OP2(0x0f, 0x58), d - X_XMM0, d - X_XMM0, false);
      byte(ctx, 0xe9); size_t done = ctx->text.n; word(ctx, 0);
      patch_word(ctx, ordinary, (uint32_t)(ctx->text.n - ordinary - 4));
      x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2a), d - X_XMM0, X_R11, false);
      patch_word(ctx, done, (uint32_t)(ctx->text.n - done - 4));
    } else x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2a), d - X_XMM0, ra, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_FTOI: {
    bool f32 = s->values[v->a].cls == SC_F32;
    int prefix = f32 ? 0xf3 : 0xf2;
    d = ssa_target(e, v);
    unsigned ra = ssa_get(e, v->a, SSA_XS1);
    if (v->aux) {
      x86_mov(ctx, SSA_XS1, ra);
      x86_move_immediate(ctx, X_R11, f32 ? UINT64_C(0x5f000000) : UINT64_C(0x43e0000000000000));
      x86_mov(ctx, SSA_XS2, X_R11);
      x86_reg_op(ctx, f32 ? -1 : 0x66, false, OP2(0x0f, 0x2e), SSA_XS1 - X_XMM0, SSA_XS2 - X_XMM0, false);
      CODE(0x0f, 0x82); size_t ordinary = ctx->text.n; word(ctx, 0);
      x86_reg_op(ctx, prefix, false, OP2(0x0f, 0x5c), SSA_XS1 - X_XMM0, SSA_XS2 - X_XMM0, false);
      x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2c), X_R11, SSA_XS1 - X_XMM0, false);
      x86_move_immediate(ctx, X_R10, UINT64_C(1) << 63);
      x86_reg_op(ctx, -1, true, OP1(0x31), X_R10, X_R11, false);
      byte(ctx, 0xe9); size_t done = ctx->text.n; word(ctx, 0);
      patch_word(ctx, ordinary, (uint32_t)(ctx->text.n - ordinary - 4));
      x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2c), X_R11, SSA_XS1 - X_XMM0, false);
      patch_word(ctx, done, (uint32_t)(ctx->text.n - done - 4));
      x86_mov(ctx, d, X_R11);
    } else x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2c), d, ra - X_XMM0, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_FCVT: {
    d = ssa_target(e, v);
    bool to32 = v->cls == SC_F32;
    x86_reg_op(ctx, to32 ? 0xf2 : 0xf3, false, OP2(0x0f, 0x5a), d - X_XMM0, ssa_get(e, v->a, SSA_XS1) - X_XMM0, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_BITS: {
    d = ssa_target(e, v);
    unsigned ra = ssa_get(e, v->a, d >= X_XMM0 ? X_R11 : SSA_XS1);
    bool wide = v->cls == SC_F64 || s->values[v->a].cls == SC_F64;
    if (d >= X_XMM0) x86_reg_op(ctx, 0x66, wide, OP2(0x0f, 0x6e), d - X_XMM0, ra, false);
    else x86_reg_op(ctx, 0x66, wide, OP2(0x0f, 0x7e), ra - X_XMM0, d, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_VLOAD:
  case SO_LOAD: {
    if (v->fused) return;
    d = ssa_target(e, v);
    SsaMemory m = ssa_address_of(e, v->a, v->b, v->scale, v->aux, X_R10, X_R11);
    unsigned bits = v->aux2 & 0xff;
    bool sign = v->aux2 >> 8 & 1, fl = v->aux2 >> 9 & 1;
    if (fl) x86_mem_op(ctx, bits == 32 ? 0xf3 : 0xf2, false, OP2(0x0f, 0x10), d - X_XMM0, m, false);
    else if (bits == 8) x86_mem_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbe) : OP2(0x0f, 0xb6), d, m, false);
    else if (bits == 16) x86_mem_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbf) : OP2(0x0f, 0xb7), d, m, false);
    else if (bits == 32) x86_mem_op(ctx, -1, sign, sign ? OP1(0x63) : OP1(0x8b), d, m, false);
    else x86_mem_op(ctx, -1, true, OP1(0x8b), d, m, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_VSTORE:
  case SO_STORE: {
    unsigned bits = v->aux2 & 0xff;
    bool fl = v->aux2 >> 9 & 1;
    SsaValue *value = &s->values[v->c];
    int32_t constant;
    bool immediate_store = !fl && ssa_imm32(s, v->c, &constant);
    unsigned rv = 0;
    bool base_scratch = v->a >= 0 && s->values[v->a].op != SO_FRAME && s->values[v->a].reg < 0;
    uint64_t c;
    bool index_scratch = v->b >= 0 && !ssa_is_const(s, v->b, &c) && s->values[v->b].reg < 0;
    bool value_scratch = !immediate_store && !fl && value->reg < 0;
    SsaMemory m;
    if (base_scratch && index_scratch && value_scratch) {
      unsigned base = ssa_get(e, v->a, X_R10), index = ssa_get(e, v->b, X_R11);
      x86_mem_op(ctx, -1, true, OP1(0x8d), X_R10, (SsaMemory){(int)base, (int)index, v->scale, 0}, false);
      m = (SsaMemory){X_R10, -1, 1, (int32_t)v->aux};
      rv = ssa_get(e, v->c, X_R11);
    } else {
      if (!immediate_store) rv = ssa_get(e, v->c, fl ? SSA_XS1 : (base_scratch ? X_R11 : X_R10));
      m = ssa_address_of(e, v->a, v->b, v->scale, v->aux, value_scratch && rv == X_R10 ? X_R11 : X_R10,
                         value_scratch && rv == X_R11 ? X_R10 : X_R11);
    }
    if (fl) x86_mem_op(ctx, bits == 32 ? 0xf3 : 0xf2, false, OP2(0x0f, 0x11), rv - X_XMM0, m, false);
    else if (immediate_store) {
      if (bits == 8) { x86_mem_op(ctx, -1, false, OP1(0xc6), 0, m, false); byte(ctx, (uint8_t)constant); }
      else if (bits == 16) { x86_mem_op(ctx, 0x66, false, OP1(0xc7), 0, m, false); byte(ctx, (uint8_t)constant); byte(ctx, (uint8_t)(constant >> 8)); }
      else { x86_mem_op(ctx, -1, bits == 64, OP1(0xc7), 0, m, false); word(ctx, (uint32_t)constant); }
    } else if (bits == 8) x86_mem_op(ctx, -1, false, OP1(0x88), rv, m, true);
    else if (bits == 16) x86_mem_op(ctx, 0x66, false, OP1(0x89), rv, m, false);
    else x86_mem_op(ctx, -1, bits == 64, OP1(0x89), rv, m, false);
    return;
  }
  case SO_LEA: {
    d = ssa_target(e, v);
    SsaMemory m = ssa_address_of(e, v->a, v->b, v->scale, v->aux, X_R10, X_R11);
    if (m.index < 0 && !m.disp) x86_mov(ctx, d, (unsigned)m.base);
    else x86_mem_op(ctx, -1, true, OP1(0x8d), d, m, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_SYMBOL: {
    if (ssa_remat_sym(s, v)) return;
    d = ssa_target(e, v);
    if (v->aux2 == SYM_TLS) {
      isa_tls_address_reg(ctx, d, (unsigned)v->aux);
      ssa_put(e, v, d);
      return;
    }
    x86_emit_symbol(ctx, d, v);
    ssa_put(e, v, d);
    return;
  }
  case SO_CHECK: {
    Cond cond = ssa_compare_values(e, v->a, v->b, (Cond)v->cond);
    ssa_check_values(e, v);
    ssa_fail_when(e, cond ^ 1, (unsigned)v->aux);
    e->check_values = false;
    return;
  }
  case SO_SIMD: ssa_simd_emit_x64(e, v); return;
  case SO_SIMD_CMP: ssa_simd_cmp_x64(e, v); return;
  case SO_VLOAD_VEC: {
    d = ssa_target(e, v);
    SsaMemory m = ssa_address_of(e, v->a, v->b, v->scale, v->aux, X_R10, X_R11);
    if (v->cls == SC_V256) x86_vex_mem(ctx, 1, false, 0, true, d - X_XMM0, 0, 0x10, m);
    else x86_mem_op(ctx, -1, false, OP2(0x0f, 0x10), d - X_XMM0, m, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_VSTORE_VEC: {
    unsigned rv = ssa_get(e, v->c, SSA_XS1);
    SsaMemory m = ssa_address_of(e, v->a, v->b, v->scale, v->aux, X_R10, X_R11);
    if (s->values[v->c].cls == SC_V256) x86_vex_mem(ctx, 1, false, 0, true, rv - X_XMM0, 0, 0x11, m);
    else x86_mem_op(ctx, -1, false, OP2(0x0f, 0x11), rv - X_XMM0, m, false);
    return;
  }
  case SO_VOP: ssa_vop_emit_x64(e, v); return;
  case SO_VECTOR: {
    /* R11 walks the three frame arrays by byte offset; XMM14/15 carry lanes. */
    int32_t destination = (int32_t)s->values[v->a].aux, left = (int32_t)s->values[v->b].aux, right = (int32_t)s->values[v->c].aux;
    unsigned bytes = (unsigned)(v->aux2 >> 8), op = (unsigned)(v->aux2 & 0xff);
    uint32_t limit = (uint32_t)v->aux * bytes;
    x86_move_immediate(ctx, X_R11, 0);
    size_t begin = ctx->text.n;
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), SSA_XS2 - X_XMM0, (SsaMemory){X_RBP, X_R11, 1, left}, false);
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), SSA_XS1 - X_XMM0, (SsaMemory){X_RBP, X_R11, 1, right}, false);
    unsigned char opcode = op == DYN_OP_ADD ? (bytes == 8 ? 0xd4 : 0xfe) : op == DYN_OP_SUB ? (bytes == 8 ? 0xfb : 0xfa)
                         : op == DYN_OP_BIT_AND ? 0xdb : op == DYN_OP_BIT_OR ? 0xeb : 0xef;
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, opcode), SSA_XS2 - X_XMM0, SSA_XS1 - X_XMM0, false);
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), SSA_XS2 - X_XMM0, (SsaMemory){X_RBP, X_R11, 1, destination}, false);
    x86_reg_op(ctx, -1, true, OP1(0x83), 0, X_R11, false); byte(ctx, 16);
    x86_reg_op(ctx, -1, true, OP1(0x81), 7, X_R11, false); word(ctx, limit);
    isa_patch(ctx, isa_branch(ctx, CC_NE), begin);
    return;
  }
  case SO_TRAP: isa_trap(ctx); return;
  case SO_COPYMEM: ssa_copy_memory(e, v); return;
  case SO_ZEROMEM: ssa_zero_memory(e, v); return;
  case SO_FILLMEM: ssa_fill_memory(e, v); return;
  case SO_ASM: ssa_asm_emit(e, v); return;
  case SO_ASM_OUT: return;
  case SO_BYTE_COUNT: ssa_byte_count_emit(e, v); return;
  case SO_SUM: ssa_sum_emit(e, v); return;
  case SO_SVECTOR: ssa_svector_emit(e, v); return;
  case SO_COPYN: ssa_copy_bytes(e, v); return;
  case SO_AXPY: ssa_axpy_emit(e, v); return;
  case SO_VLOOP: ssa_vloop_emit(e, v); return;
  case SO_CALL: ssa_call_emit(e, block, k); return;
  case SO_PANIC: {
    SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
    moves[0].dst_kind = moves[1].dst_kind = L_REG;
    moves[0].dst = ssa_location_register(ctx, 0); moves[1].dst = ssa_location_register(ctx, 1);
    moves[0].cls = moves[1].cls = SC_INT;
    ssa_parallel(e, moves, 2);
    if (e->omit_fp) CODE(0x55, 0x48, 0x89, 0xe5); /* push rbp; mov rbp, rsp */
    runtime_call(ctx, 0);
    isa_trap(ctx);
    return;
  }
  default:
    ctx->text.failed = true;
    return;
  }
}
#include "ssa_a64.inc"
#include "ssa_rv64.inc"
/* Moves a split value between its slot and its split register. */
static void ssa_split_transfer(SsaEmit *e, bool load, int reg, const SsaValue *v) {
  int32_t disp = (int32_t)(e->spill_base - 8 * (uint32_t)v->slot);
  if (e->ctx->a64) {
    if (load) a64s_transfer(e, L_REG, reg, L_SLOT, disp, v->cls); else a64s_transfer(e, L_SLOT, disp, L_REG, reg, v->cls);
  } else if (e->ctx->rv64) {
    if (load) rvs_transfer(e, L_REG, reg, L_SLOT, disp, v->cls); else rvs_transfer(e, L_SLOT, disp, L_REG, reg, v->cls);
  } else if (load) ssa_transfer(e, L_REG, reg, L_SLOT, disp, v->cls, X_R11);
  else ssa_transfer(e, L_SLOT, disp, L_REG, reg, v->cls, X_R11);
}
/* A comparison used only by its block's branch is emitted at the branch. */
/* Flags for a fused ordered float comparison; returns the condition. */
static int ssa_float_branch(SsaEmit *e, const SsaValue *c) {
  Ssa *s = e->s;
  BackendContext *ctx = e->ctx;
  bool swap = c->aux == 2 || c->aux == 3;
  int32_t left = swap ? c->b : c->a, right = swap ? c->a : c->b;
  bool f32 = s->values[left].cls == SC_F32;
  unsigned ra = ssa_get(e, left, SSA_XS1), rb = ssa_get(e, right, SSA_XS2);
  x86_reg_op(ctx, f32 ? -1 : 0x66, false, OP2(0x0f, 0x2e), ra - X_XMM0, rb - X_XMM0, false);
  return c->aux == 2 || c->aux == 4 ? CC_A : CC_AE;
}
/* x86-64 and AArch64: a 32-bit zero-extension whose operand is an integer operation
   used nowhere else becomes that operation on 32-bit registers, which
   zero-extends its result for free. Then x >> c | x << (32 - c), with x
   known to fit in 32 bits, becomes ROR. Runs after dce, which counts uses. */
/* Which values are below 2^32, as a fixpoint: phis start optimistic (a u32
   loop variable carried around a loop), and anything an operand disproves
   drops out until nothing changes. */
static bool ssa_fits32_value(Ssa *s, const bool *fits, uint32_t id) {
  SsaValue *v = &s->values[id];
  uint64_t c;
  if (v->cls != SC_INT) return false;
  if (v->w32) return true;
  switch (v->op) {
  case SO_CONST: return (uint64_t)v->aux <= UINT32_MAX;
  case SO_EXT: return !v->aux2 && v->aux <= 32;
  case SO_LOAD: return !(v->aux2 >> 9 & 1) && !(v->aux2 >> 8 & 1) && (v->aux2 & 0xff) <= 32;
  case SO_CMP: case SO_FCMP: return true;
  case SO_AND: return (v->a >= 0 && fits[v->a]) || (v->b >= 0 && fits[v->b]);
  case SO_OR: case SO_XOR: return v->a >= 0 && v->b >= 0 && fits[v->a] && fits[v->b];
  case SO_SHR: return v->a >= 0 && fits[v->a];
  case SO_COPY: return v->a >= 0 && fits[v->a];
  case SO_REM: return !v->aux2 && ssa_is_const(s, v->b, &c) && c && c - 1 <= UINT32_MAX;
  case SO_PHI:
    for (uint32_t k = 0; k < v->count; ++k) {
      int32_t operand = (int32_t)s->lists[v->list + k];
      if (operand < 0 || !fits[operand]) return false;
    }
    return true;
  default: return false;
  }
}
static bool *ssa_fits32_all(Ssa *s, const uint32_t *order, uint32_t n) {
  bool *fits = ssa_temp(s, (s->value_count + 1) * sizeof(bool));
  if (!fits) return NULL;
  for (uint32_t i = 0; i < s->value_count; ++i) fits[i] = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k)
      fits[block->values.items[k]] = s->values[block->values.items[k]].cls == SC_INT;
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      for (uint32_t k = 0; k < block->values.count; ++k) {
        uint32_t id = block->values.items[k];
        if (fits[id] && !ssa_fits32_value(s, fits, id)) { fits[id] = false; changed = true; }
      }
    }
  }
  return fits;
}
/* An extension whose every use reads only bits it leaves alone is its
   operand: in `line[at] = #cast(u8, rest - q * 10) + '0'` the byte store
   reads 8 bits, so neither the cast's zero extension nor the u8 addition's
   is needed. Demand flows backward from the uses: a store of w bits or an
   extension from w bits reads the low w; addition, subtraction,
   multiplication, bitwise operations, left shifts (their first operand),
   copies and phis read the low n bits of their operands for the low n bits
   of their result; everything else, and anything a branch, return or
   32-bit operation (ssa_narrow32) reads, takes all 64. */
/* Whether v's low n result bits depend only on its operands' low n bits
   (for a left shift, its first operand's). */
static bool ssa_low_bits_only(const SsaValue *v) {
  if (v->cls != SC_INT || v->w32) return false;
  switch (v->op) {
  case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR: case SO_NOT: case SO_NEG:
  case SO_COPY: case SO_PHI: return true;
  case SO_SHL: return !v->rotate;
  default: return false;
  }
}
static bool ssa_drop_extensions(Ssa *s, const uint32_t *order, uint32_t n) {
  if (!ssa_pass_on("drop_extensions")) return false;
  /* Only where an extension can be dropped: a narrow store or an
     extension reading one, directly or through low-bit operations. */
  bool any = false;
  for (uint32_t i = 0; i < n && !any; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count && !any; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      int32_t x = v->dead ? -1 : v->op == SO_STORE && (v->aux2 & 0xff) < 64 && !(v->aux2 >> 9 & 1) ? v->c
                : v->op == SO_EXT && v->aux < 64 ? v->a : -1;
      if (x < 0) continue;
      const SsaValue *w = &s->values[x];
      any = w->op == SO_EXT || (ssa_low_bits_only(w) && w->op != SO_PHI &&
                                ((w->a >= 0 && s->values[w->a].op == SO_EXT) || (w->b >= 0 && s->values[w->b].op == SO_EXT)));
    }
  }
  if (!any) return false;
  /* need: bits some use reads. One pass gives every use whose demand is
     its own (a store, an extension, all 64); a work list carries demand
     through the operations that pass low bits on. */
  size_t count = (size_t)s->value_count + 1;
  uint8_t *need = ssa_temp_zero(s, count);
  bool *queued = ssa_temp_zero(s, count * sizeof(bool));
  uint32_t *work = ssa_temp(s, count * sizeof(uint32_t));
  if (!need || !queued || !work) { ssa_out_of_memory(s); return false; }
  uint32_t top = 0;
#define SSA_DEMAND(operand, bits) do { int32_t o_ = (operand); unsigned b_ = (bits); \
    if (o_ >= 0 && need[o_] < b_) { need[o_] = (uint8_t)b_; \
      if (!queued[o_] && ssa_low_bits_only(&s->values[o_])) { queued[o_] = true; work[top++] = (uint32_t)o_; } } } while (0)
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) SSA_DEMAND(controls[c], 64);
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->dead || ssa_low_bits_only(v)) continue;
      uint32_t operands = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < operands; ++j) {
        unsigned demand = 64;
        if (v->op == SO_STORE && ssa_slots[j] == &v->c && !(v->aux2 >> 9 & 1)) demand = (unsigned)(v->aux2 & 0xff);
        else if (v->op == SO_EXT) demand = (unsigned)v->aux;
        SSA_DEMAND(*ssa_slots[j], demand > 64 ? 64 : demand);
      }
    }
  }
  while (top) {
    uint32_t id = work[--top];
    queued[id] = false;
    SsaValue *v = &s->values[id];
    uint32_t operands = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
    for (uint32_t j = 0; j < operands; ++j)
      SSA_DEMAND(*ssa_slots[j], v->op == SO_SHL && ssa_slots[j] != &v->a ? 64u : need[id]);
  }
#undef SSA_DEMAND
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->dead || v->op != SO_EXT || v->a < 0 || v->aux >= 64 || need[id] > v->aux || v->cls != SC_INT ||
          s->values[v->a].cls != SC_INT)
        continue;
      /* The operand takes over the extension's uses; no dce pass needed. */
      SsaValue *x = &s->values[v->a];
      x->uses += v->uses ? v->uses - 1 : 0;
      ssa_replace(s, id, v->a);
      changed = true;
    }
  }
  if (changed) ssa_resolve_all(s);
  return changed;
}
static void ssa_narrow32(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->dead || v->op != SO_EXT || v->aux != 32 || v->aux2 || v->a < 0) continue;
      SsaValue *x = &s->values[v->a];
      if (x->dead || x->cls != SC_INT || x->uses != 1 || x->w32) continue;
      uint64_t c;
      bool narrow = false;
      switch (x->op) {
      case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR: case SO_NEG: case SO_NOT:
        narrow = true;
        break;
      case SO_SHL:
        narrow = ssa_is_const(s, x->b, &c) && c < 32;
        break;
      default:
        break;
      }
      if (!narrow) continue;
      x->w32 = true;
      ssa_replace(s, id, v->a);
      changed = true;
    }
  }
  if (changed) {
    ssa_resolve_all(s);
    ssa_dce(s, order, n);
  }
  bool has_udiv = false;
  for (uint32_t i = 0; i < n && !has_udiv; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (!v->dead && (v->op == SO_DIV || v->op == SO_REM) && !v->aux2 && !v->w32) { has_udiv = true; break; }
    }
  }
  if (!changed && !has_udiv) return;
  ++s->range_stamp;
  bool *fits = ssa_fits32_all(s, order, n);
  if (!fits) return;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->dead || v->cls != SC_INT || v->a < 0 || v->b < 0) continue;
      if ((v->op == SO_DIV || v->op == SO_REM) && !v->aux2 && !v->w32 && fits[v->a] && fits[v->b]) {
        v->w32 = true;
        continue;
      }
      if (!changed || v->op != SO_OR) continue;
      int32_t right = v->a, left = v->b;
      if (s->values[right].op != SO_SHR) { int32_t t = right; right = left; left = t; }
      SsaValue *r = &s->values[right], *l = &s->values[left];
      uint64_t rc, lc;
      if (r->op != SO_SHR || r->rotate || l->op != SO_SHL || !l->w32 || r->a != l->a || r->a < 0 ||
          !ssa_is_const(s, r->b, &rc) || !ssa_is_const(s, l->b, &lc) || rc == 0 || rc >= 32 || lc != 32 - rc ||
          !fits[r->a])
        continue;
      v->op = SO_SHR;
      v->a = r->a;
      v->b = r->b;
      v->w32 = v->rotate = true;
    }
  }
  if (changed) ssa_dce(s, order, n);
}
/* x86-64 and AArch64: x >> c | x << (64 - c) on 64-bit values becomes one
   ROR, as BLAKE2b, SHA-512 and Argon2 write their rotations. */
static void ssa_rotate64(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->dead || v->op != SO_OR || v->cls != SC_INT || v->w32 || v->a < 0 || v->b < 0) continue;
      int32_t right = v->a, left = v->b;
      if (s->values[right].op != SO_SHR) { int32_t t = right; right = left; left = t; }
      SsaValue *r = &s->values[right], *l = &s->values[left];
      uint64_t rc, lc;
      if (r->op != SO_SHR || r->rotate || r->w32 || l->op != SO_SHL || l->w32 || r->a != l->a || r->a < 0 ||
          r->cls != SC_INT || !ssa_is_const(s, r->b, &rc) || !ssa_is_const(s, l->b, &lc) || rc == 0 || rc >= 64 ||
          lc != 64 - rc)
        continue;
      v->op = SO_SHR;
      v->a = r->a;
      v->b = r->b;
      v->rotate = true;
      changed = true;
    }
  }
  if (changed) ssa_dce(s, order, n);
}
/* x86-64, after the loop passes, which look for adds and shifts, and after
   ssa_narrow32: t + (p << k)
   with k in 1..3 is one LEA [t + p*2^k], as in a + b + 2 * x * y. */
/* Load combining: an OR of unsigned integer loads from one base and index,
   each shifted left by eight times its distance from the lowest offset, and
   together covering 16, 32 or 64 contiguous bits, is one load of that width
   on little-endian targets that allow unaligned access (x86-64, AArch64).
   `x[0] | x[1] << 8 | ...` written byte by byte becomes one MOV. The same
   bytes are read, so no new fault is possible; the combined load sits at the
   OR, so only loads in its block with nothing that writes memory between
   them and the OR take part. */
typedef struct { int32_t load; unsigned shift; } SsaLoadPiece;
static bool ssa_load_pieces(Ssa *s, int32_t id, unsigned shift, SsaLoadPiece *pieces, unsigned *count, unsigned depth) {
  if (id < 0 || depth > 16 || shift >= 64) return false;
  SsaValue *v = &s->values[id];
  uint64_t c;
  if (v->cls != SC_INT || v->w32) return false;
  switch (v->op) {
  case SO_OR:
    return ssa_load_pieces(s, v->a, shift, pieces, count, depth + 1) &&
           ssa_load_pieces(s, v->b, shift, pieces, count, depth + 1);
  case SO_SHL:
    return ssa_is_const(s, v->b, &c) && c % 8 == 0 && c < 64 &&
           ssa_load_pieces(s, v->a, shift + (unsigned)c, pieces, count, depth + 1);
  case SO_EXT: {
    /* A zero extension changes nothing when every piece under it fits. */
    if (v->aux2 || v->a < 0) return false;
    unsigned before = *count;
    if (!ssa_load_pieces(s, v->a, shift, pieces, count, depth + 1)) return false;
    for (unsigned q = before; q < *count; ++q)
      if (pieces[q].shift + (unsigned)(s->values[pieces[q].load].aux2 & 0xff) > shift + (uint64_t)v->aux) return false;
    return true;
  }
  case SO_LOAD: {
    unsigned bits = (unsigned)(v->aux2 & 0xff);
    if (v->aux2 != SSA_MEM(bits, 0, 0) || (bits != 8 && bits != 16 && bits != 32) || *count >= 8) return false;
    pieces[(*count)++] = (SsaLoadPiece){id, shift};
    return true;
  }
  default:
    return false;
  }
}
/* A value as a root plus a constant: x + 1 and x + 2 share the root x. */
static int32_t ssa_constant_offset(Ssa *s, int32_t id, int64_t *offset) {
  uint64_t c;
  for (unsigned depth = 0; id >= 0 && depth < 8; ++depth) {
    const SsaValue *v = &s->values[id];
    if (v->op == SO_COPY && v->a >= 0) id = v->a;
    else if (v->op == SO_ADD && v->cls == SC_INT && !v->w32 && v->b >= 0 && ssa_is_const(s, v->b, &c)) {
      *offset += (int64_t)c;
      id = v->a;
    } else if (v->op == SO_ADD && v->cls == SC_INT && !v->w32 && v->a >= 0 && ssa_is_const(s, v->a, &c)) {
      *offset += (int64_t)c;
      id = v->b;
    } else break;
  }
  return id;
}
/* A load's address [base + index * scale + offset], with constants moved
   out of base and index into offset. */
typedef struct { int32_t base, index; int64_t offset; } SsaAddress;
static SsaAddress ssa_load_address(Ssa *s, const SsaValue *load) {
  SsaAddress address = {-1, -1, load->aux};
  address.base = ssa_constant_offset(s, load->a, &address.offset);
  uint64_t c;
  if (load->b >= 0 && ssa_is_const(s, load->b, &c)) {
    address.offset += (int64_t)c * (int64_t)load->scale;
  } else if (load->b >= 0) {
    int64_t steps = 0;
    address.index = ssa_constant_offset(s, load->b, &steps);
    address.offset += steps * (int64_t)load->scale;
  }
  return address;
}
/* The values a byte store's value passes through, each with the bit position
   of the stored byte in it: x >> 8 stores bit 8 of x and bit 0 of x >> 8.
   Zero extensions that keep the byte pass through. Returns how many. */
typedef struct { int32_t value; unsigned shift; } SsaByteSource;
static unsigned ssa_byte_sources(Ssa *s, int32_t id, SsaByteSource *chain) {
  uint64_t c;
  unsigned shift = 0, count = 0;
  for (unsigned depth = 0; id >= 0 && depth < 8; ++depth) {
    const SsaValue *v = &s->values[id];
    if (v->cls != SC_INT) break;
    chain[count++] = (SsaByteSource){id, shift};
    if (v->w32) break;
    if (v->op == SO_SHR && v->b >= 0 && ssa_is_const(s, v->b, &c) && c % 8 == 0 && shift + c < 64) {
      shift += (unsigned)c;
      id = v->a;
    } else if (v->op == SO_EXT && !v->aux2 && v->a >= 0 && (uint64_t)v->aux >= 8 && shift + 8 <= (uint64_t)v->aux) {
      id = v->a;
    } else if (v->op == SO_COPY && v->a >= 0) {
      id = v->a;
    } else {
      break;
    }
  }
  return count;
}
static bool ssa_byte_source_at(const SsaByteSource *chain, unsigned count, int32_t value, unsigned shift) {
  for (unsigned q = 0; q < count; ++q)
    if (chain[q].value == value && chain[q].shift == shift) return true;
  return false;
}
/* Store combining: byte stores of the successive bytes of one value to
   consecutive addresses, with nothing between them that reads or writes
   memory, are one 16-, 32- or 64-bit store on x86-64 and AArch64. The same
   bytes are written; the store happens at the last of them. */
static bool ssa_combine_stores(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32) return false;
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      const SsaValue *head = &s->values[block->values.items[k]];
      if (head->dead || head->op != SO_STORE || head->aux2 != SSA_MEM(8, 0, 0) || head->c < 0) continue;
      /* Up to eight byte stores, only pure values between them. */
      uint32_t at[8];
      unsigned count = 0;
      for (uint32_t q = k; q < block->values.count && count < 8; ++q) {
        const SsaValue *v = &s->values[block->values.items[q]];
        if (v->dead) continue;
        if (v->op == SO_STORE && v->aux2 == SSA_MEM(8, 0, 0) && v->c >= 0) { at[count++] = q; continue; }
        if (v->effect) break;
      }
      unsigned sizes[3] = {8, 4, 2};
      for (unsigned z = 0; z < 3; ++z) {
        unsigned m = sizes[z];
        if (m > count) continue;
        const SsaValue *first = &s->values[block->values.items[at[0]]];
        SsaAddress address = ssa_load_address(s, first);
        if (address.base < 0) continue;
        SsaByteSource chain[8];
        unsigned length = ssa_byte_sources(s, first->c, chain);
        /* The deepest value that holds the first byte at bit 0 and every
           later byte q at bit 8q. */
        int32_t root = -1;
        for (unsigned d = length; d-- > 0 && root < 0;) {
          if (chain[d].shift != 0) continue;
          bool match = true;
          for (unsigned q = 1; q < m && match; ++q) {
            const SsaValue *v = &s->values[block->values.items[at[q]]];
            SsaAddress here = ssa_load_address(s, v);
            SsaByteSource other[8];
            unsigned others = ssa_byte_sources(s, v->c, other);
            match = ssa_byte_source_at(other, others, chain[d].value, 8 * q) && here.base == address.base &&
                    here.index == address.index && (v->b < 0 || v->scale == first->scale) &&
                    here.offset == address.offset + (int64_t)q;
          }
          if (match) root = chain[d].value;
        }
        /* Constant bytes, such as a literal stored byte by byte, become
           one constant word. */
        uint64_t word = 0, byte;
        bool constant = true;
        for (unsigned q = 0; q < m && constant; ++q) {
          const SsaValue *v = &s->values[block->values.items[at[q]]];
          SsaAddress here = ssa_load_address(s, v);
          constant = ssa_is_const(s, v->c, &byte) && here.base == address.base && here.index == address.index &&
                     (v->b < 0 || v->scale == first->scale) && here.offset == address.offset + (int64_t)q;
          word |= (byte & 0xff) << (8 * q);
        }
        if (root < 0 && constant) {
          root = ssa_value(s, order[i], SO_CONST, SC_INT, -1, -1, -1, (int64_t)word, 0);
          if (s->failed) return false;
          uint32_t place = at[m - 1];
          ssa_push(s, &block->values, 0);
          memmove(block->values.items + place + 1, block->values.items + place,
                  (block->values.count - place - 1) * sizeof(uint32_t));
          block->values.items[place] = (uint32_t)root;
          ++at[m - 1];
        }
        bool match = root >= 0;
        if (!match) continue;
        /* ssa_value may have moved the values: read through indexes. */
        uint8_t scale = s->values[block->values.items[at[0]]].scale;
        SsaValue *last = &s->values[block->values.items[at[m - 1]]];
        last->a = address.base; last->b = address.index; last->c = root;
        last->scale = address.index >= 0 ? scale : 1;
        last->aux = address.offset; last->aux2 = SSA_MEM(8 * m, 0, 0);
        for (unsigned q = 0; q + 1 < m; ++q) s->values[block->values.items[at[q]]].dead = true;
        changed = true;
        break;
      }
    }
    if (changed) {
      uint32_t kept = 0;
      for (uint32_t k = 0; k < block->values.count; ++k) {
        uint32_t id = block->values.items[k];
        if (!(s->values[id].dead && s->values[id].op == SO_STORE)) block->values.items[kept++] = id;
      }
      block->values.count = kept;
    }
  }
  if (changed) ssa_dce(s, order, n);
  return changed;
}
static bool ssa_combine_loads(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32) return false;
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      int32_t root = (int32_t)block->values.items[k];
      SsaValue *v = &s->values[root];
      if (v->dead || v->op != SO_OR || v->cls != SC_INT || v->w32) continue;
      SsaLoadPiece pieces[8];
      unsigned count = 0;
      if (!ssa_load_pieces(s, root, 0, pieces, &count, 0) || count < 2) continue;
      const SsaValue *first = &s->values[pieces[0].load];
      SsaAddress address = ssa_load_address(s, first);
      int64_t offsets[8];
      int64_t lowest = address.offset;
      unsigned total = 0;
      bool same = address.base >= 0;
      for (unsigned q = 0; q < count && same; ++q) {
        const SsaValue *load = &s->values[pieces[q].load];
        SsaAddress at = ssa_load_address(s, load);
        offsets[q] = at.offset;
        same = at.base == address.base && at.index == address.index && (load->b < 0 || load->scale == first->scale) &&
               load->block == order[i];
        if (offsets[q] < lowest) lowest = offsets[q];
        total += (unsigned)(load->aux2 & 0xff);
      }
      if (!same || (total != 16 && total != 32 && total != 64)) continue;
      /* Each piece sits at its byte distance, and the pieces do not overlap. */
      uint64_t covered = 0;
      bool placed = true;
      for (unsigned q = 0; q < count && placed; ++q) {
        const SsaValue *load = &s->values[pieces[q].load];
        unsigned bits = (unsigned)(load->aux2 & 0xff);
        int64_t distance = offsets[q] - lowest;
        uint64_t mask = (bits == 64 ? ~0ull : (1ull << bits) - 1) << pieces[q].shift;
        placed = distance >= 0 && (uint64_t)distance * 8 == pieces[q].shift && pieces[q].shift + bits <= total &&
                 !(covered & mask);
        covered |= mask;
      }
      if (!placed || covered != (total == 64 ? ~0ull : (1ull << total) - 1)) continue;
      /* Nothing between the earliest piece and the OR writes memory. */
      uint32_t start = k;
      for (uint32_t q = 0; q < k; ++q)
        for (unsigned r = 0; r < count; ++r)
          if (block->values.items[q] == (uint32_t)pieces[r].load && q < start) start = q;
      bool quiet = start < k;
      for (uint32_t q = start; q < k && quiet; ++q) quiet = !ssa_value_writes(&s->values[block->values.items[q]]);
      if (!quiet) continue;
      /* The index keeps its scale; the constants it carried are in lowest. */
      uint8_t scale = first->scale;
      v->op = SO_LOAD; v->a = address.base; v->b = address.index; v->c = -1; v->scale = address.index >= 0 ? scale : 1;
      v->aux = lowest; v->aux2 = SSA_MEM(total, 0, 0); v->effect = first->effect;
      changed = true;
    }
  }
  if (changed) ssa_dce(s, order, n);
  return changed;
}
static void ssa_late_lea(Ssa *s, const uint32_t *order, uint32_t n) {
  if (!x86_lea_target(s)) return;
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      /* A 32-bit add (ssa_narrow32) stays one: LEA here is 64-bit. */
      if (v->dead || v->op != SO_ADD || v->cls != SC_INT || v->w32 || v->a < 0 || v->b < 0) continue;
      for (unsigned side = 0; side < 2; ++side) {
        int32_t shifted = side ? v->a : v->b, other = side ? v->b : v->a;
        SsaValue *sh = &s->values[shifted];
        uint64_t bits;
        if (sh->op != SO_SHL || sh->w32 || sh->cls != SC_INT || sh->a < 0 || !ssa_is_const(s, sh->b, &bits) || bits < 1 || bits > 3)
          continue;
        v->op = SO_LEA; v->a = other; v->b = sh->a; v->scale = (uint8_t)(1u << bits); v->aux = 0;
        changed = true;
        break;
      }
    }
  }
  if (changed) ssa_dce(s, order, n);
}
static void ssa_fuse(Ssa *s, const uint32_t *order, uint32_t n) {
  /* A comparison used only by selects in its block sits right before the first
     select and is emitted by it: CMP then CMOVcc (reusing flags across
     consecutive selects), or CSEL on AArch64. */
  for (uint32_t i = 0; i < n && !s->ctx->rv64; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 1; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->op != SO_SELECT || v->dead || v->a < 0) continue;
      SsaValue *c = &s->values[v->a];
      if (c->op != SO_CMP || c->uses == 0 || c->block != order[i] || c->fused) continue;
      if (c->uses > 1) {
        uint32_t select_uses = 0;
        for (uint32_t q = 0; q < block->values.count; ++q) {
          SsaValue *u = &s->values[block->values.items[q]];
          if (!u->dead && u->op == SO_SELECT && u->a == v->a) ++select_uses;
        }
        if (select_uses != c->uses) continue;
      }
      uint32_t at = UINT32_MAX;
      for (uint32_t q = 0; q < k; ++q) if (block->values.items[q] == (uint32_t)v->a) at = q;
      if (at == UINT32_MAX) continue;
      memmove(&block->values.items[at], &block->values.items[at + 1], (k - at - 1) * sizeof(uint32_t));
      block->values.items[k - 1] = (uint32_t)v->a;
      c->fused = true;
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (block->kind != SB_IF || block->control < 0) continue;
    SsaValue *v = &s->values[block->control];
    /* Ordered float comparisons branch directly on x86-64: ucomis then ja or
       jae, with the operands swapped for < and <=, so NaN needs no parity
       test. Equality keeps the materialized form. */
    bool float_branch = v->op == SO_FCMP && !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32 &&
                        v->aux >= 2 && v->aux <= 5;
    int32_t and_imm = 0;
    bool and_branch = v->op == SO_AND && v->cls == SC_INT && !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 &&
                      !s->ctx->t32 && ssa_pass_on("and_test") && v->a >= 0 && v->b >= 0 &&
                      ((ssa_imm32(s, v->b, &and_imm) && and_imm >= 0) ||
                       (ssa_imm32(s, v->a, &and_imm) && and_imm >= 0));
    bool bool_ext_branch = v->op == SO_EXT && v->aux == 1 && v->cls == SC_INT && !s->ctx->a64 && !s->ctx->rv64 &&
                           !s->ctx->rv32 && !s->ctx->t32 && ssa_pass_on("and_test") && v->a >= 0;
    if ((v->op != SO_CMP && !float_branch && !and_branch && !bool_ext_branch) || v->uses != 1) continue;
    if (v->block != order[i]) {
      /* A comparison used only by this branch moves down to it; its block
         dominates this one, so its operands are available here too. */
      SsaBlock *home = &s->blocks[v->block];
      uint32_t kept = 0;
      bool found = false;
      for (uint32_t k = 0; k < home->values.count; ++k) {
        if (home->values.items[k] == (uint32_t)block->control) { found = true; continue; }
        home->values.items[kept++] = home->values.items[k];
      }
      if (!found) continue;
      home->values.count = kept;
      ssa_push(s, &block->values, (uint32_t)block->control);
      if (s->failed) return;
      v = &s->values[block->control];
      v->block = order[i];
    }
    v->fused = true;
    /* Keep it last so its operands stay live to the branch. */
    for (uint32_t k = 0; k < block->values.count; ++k) {
      if (block->values.items[k] != (uint32_t)block->control) continue;
      memmove(&block->values.items[k], &block->values.items[k + 1], (block->values.count - k - 1) * sizeof(uint32_t));
      block->values.items[block->values.count - 1] = (uint32_t)block->control;
      break;
    }
  }
  /* x86-64: `(x & mask) == 0` or `!= 0`, as alignment checks and flag
     tests are, is one `test x, mask` when nothing else reads the and. */
  if (!s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32 && ssa_pass_on("and_test")) {
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      for (uint32_t k = 1; k < block->values.count; ++k) {
        SsaValue *c = &s->values[block->values.items[k]];
        if (c->dead || (c->op != SO_CHECK && c->op != SO_CMP) || (c->cond != CC_E && c->cond != CC_NE) ||
            c->a < 0 || c->b < 0)
          continue;
        uint64_t zero;
        int32_t and_id = ssa_is_const(s, c->b, &zero) && !zero ? c->a : ssa_is_const(s, c->a, &zero) && !zero ? c->b : -1;
        if (and_id < 0) continue;
        SsaValue *m = &s->values[and_id];
        int32_t imm;
        if (m->op != SO_AND || m->dead || m->fused || m->uses != 1 || m->cls != SC_INT ||
            m->a < 0 || m->b < 0)
          continue;
        bool right = ssa_imm32(s, m->b, &imm) && imm >= 0, left = !right && ssa_imm32(s, m->a, &imm) && imm >= 0;
        if (!right && !left) continue;
        if (m->block != order[i]) {
          /* Sink a single-use `x & imm32` from a dominating block (e.g. hoisted
             out of a loop) right before its check/compare so it fuses into `test`. */
          SsaBlock *home = &s->blocks[m->block];
          uint32_t kept = 0;
          bool found = false;
          for (uint32_t q = 0; q < home->values.count; ++q) {
            if (home->values.items[q] == (uint32_t)and_id) { found = true; continue; }
            home->values.items[kept++] = home->values.items[q];
          }
          if (!found) continue;
          home->values.count = kept;
          ssa_push(s, &block->values, 0);
          if (s->failed) return;
          memmove(&block->values.items[k + 1], &block->values.items[k],
                  (block->values.count - 1 - k) * sizeof(uint32_t));
          block->values.items[k] = (uint32_t)and_id;
          m = &s->values[and_id];
          m->block = order[i];
          m->fused = true;
          ++k;
          continue;
        }
        uint32_t at = UINT32_MAX;
        for (uint32_t q = 0; q < k; ++q)
          if (block->values.items[q] == (uint32_t)and_id) at = q;
        if (at == UINT32_MAX) continue;
        /* Right before its user, so its operand's interval reaches the test. */
        memmove(&block->values.items[at], &block->values.items[at + 1], (k - 1 - at) * sizeof(uint32_t));
        block->values.items[k - 1] = (uint32_t)and_id;
        m->fused = true;
      }
    }
  }
  /* x86-64: fold a single-use 64-bit or u32 load directly into a branch-fused
     SO_CMP when no memory effect intervenes, emitting one `cmp reg/imm, mem`. */
  if (!s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32) {
    bool *fits = NULL;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->kind != SB_IF || block->control < 0 || block->values.count < 2) continue;
      SsaValue *c = &s->values[block->control];
      if (c->op != SO_CMP || !c->fused || c->dead || c->a < 0 || c->b < 0) continue;
      if (block->values.items[block->values.count - 1] != (uint32_t)block->control) continue;
      for (unsigned side = 0; side < 2; ++side) {
        int32_t lid = side ? c->b : c->a, oid = side ? c->a : c->b;
        SsaValue *ld = &s->values[lid];
        if (ld->op != SO_LOAD || ld->dead || ld->fused || ld->cls != SC_INT || ld->uses != 1 || ld->block != order[i])
          continue;
        bool is64 = (ld->aux2 & 0xff) == 64;
        bool is_unsigned_cmp = c->cond == CC_E || c->cond == CC_NE || c->cond == CC_B ||
                               c->cond == CC_BE || c->cond == CC_A || c->cond == CC_AE;
        uint64_t uimm8 = 0;
        bool is_u8 = ld->aux2 == SSA_MEM(8, 0, 0) && is_unsigned_cmp &&
                     ssa_is_const(s, oid, &uimm8) && uimm8 <= UINT8_MAX;
        bool is_u32 = ld->aux2 == SSA_MEM(32, 0, 0) && is_unsigned_cmp;
        if (!is64 && !is_u32 && !is_u8) continue;
        if (is_u32) {
          if (!fits) { ++s->range_stamp; fits = ssa_fits32_all(s, order, n); }
          if (!fits || !fits[oid]) continue;
        }
        uint32_t at = UINT32_MAX;
        for (uint32_t q = 0; q + 1 < block->values.count; ++q)
          if (block->values.items[q] == (uint32_t)lid) { at = q; break; }
        if (at == UINT32_MAX) continue;
        bool hazard = false;
        for (uint32_t q = at + 1; q + 1 < block->values.count; ++q) {
          SsaValue *u = &s->values[block->values.items[q]];
          if (!u->dead && u->effect && u->op != SO_LOAD) { hazard = true; break; }
        }
        if (hazard) continue;
        /* Place ld right before c so ssa_intervals keeps its address operands live. */
        uint32_t dst = block->values.count - 2;
        if (at < dst) {
          memmove(&block->values.items[at], &block->values.items[at + 1], (dst - at) * sizeof(uint32_t));
          block->values.items[dst] = (uint32_t)lid;
        }
        ld->fused = true;
        break;
      }
    }
  }
}
static void ssa_phi_moves(SsaEmit *e, uint32_t from, uint32_t to) {
  Ssa *s = e->s;
  SsaBlock *target = &s->blocks[to];
  uint32_t index = UINT32_MAX;
  for (uint32_t p = 0; p < target->preds.count; ++p) if (target->preds.items[p] == from) { index = p; break; }
  if (index == UINT32_MAX) return;
  SsaMove stack_moves[64], *moves = stack_moves;
  uint32_t count = 0, capacity = 64;
  for (uint32_t k = 0; k < target->values.count; ++k) {
    uint32_t id = target->values.items[k];
    SsaValue *phi = &s->values[id];
    if (phi->op != SO_PHI) break;
    if (phi->dead || (phi->reg < 0 && phi->slot < 0)) continue;
    if (count == capacity) {
      SsaMove *grown = ssa_temp(s, 2 * capacity * sizeof(SsaMove));
      if (!grown) return;
      memcpy(grown, moves, count * sizeof(SsaMove));
      moves = grown; capacity *= 2;
    }
    SsaMove m = ssa_source(e, (int32_t)s->lists[phi->list + index]);
    m.cls = phi->cls;
    ssa_destination(e, &m, (int32_t)id);
    moves[count++] = m;
  }
  ssa_parallel(e, moves, count);
}
static void ssa_epilogue(SsaEmit *e) {
  BackendContext *ctx = e->ctx;
  unsigned k = 0;
  if (ctx->rv64) {
    for (unsigned r = 0; r < 32; ++r)
      if (e->alloc->used_callee >> r & 1)
        rvs_slot_access(ctx, false, r, (SsaMemory){8, -1, 1, (int32_t)(e->save_base - 8 * k++)});
    ssa_debug_epilogue(e);
    rv_move(ctx, 2, 8);
    rv_memory(ctx, false, 8, 2, 0, 3, false); rv_memory(ctx, false, 1, 2, 8, 3, false);
    rv_i(ctx, 0x13, 2, 2, 16, 0); rv_i(ctx, 0x67, 0, 1, 0, 0);
    return;
  }
  if (ctx->a64) {
    if (ctx->winarm64) {
      /* isa_return would mark the epilogue directly; SSA marks it once the
         final emission is known to stand. */
      BackendDwarf *dwarf = ctx->dwarf;
      ssa_debug_epilogue(e);
      ctx->dwarf = NULL; isa_return(ctx); ctx->dwarf = dwarf;
      return;
    }
    for (unsigned r = 0; r < 32; ++r)
      if (e->alloc->used_callee >> r & 1)
        a64s_slot_access(ctx, false, r, (SsaMemory){A64_FP, -1, 1, (int32_t)(e->save_base - 8 * k++)});
    ssa_debug_epilogue(e);
    if (e->omit_fp) { a64_word(ctx, 0xd65f03c0u); return; } /* ret */
    a64_word(ctx, 0x910003bfu); /* mov sp, x29 */
    a64_word(ctx, 0xa8c17bfdu); /* ldp x29, x30, [sp], #16 */
    a64_word(ctx, 0xd65f03c0u); /* ret */
    return;
  }
  if (ctx->win64) {
    for (unsigned h = 0; h < 4; ++h)
      if (e->alloc->used_callee >> win64_home[h] & 1)
        x86_mem_op(ctx, -1, true, OP1(0x8b), win64_home[h], (SsaMemory){X_RBP, -1, 1, 16 + 8 * (int32_t)h}, false);
  } else for (unsigned r = 0; r < 16; ++r) {
    if (!(e->alloc->used_callee >> r & 1)) continue;
    x86_mem_op(ctx, -1, true, OP1(0x8b), r, (SsaMemory){X_RBP, -1, 1, (int32_t)(e->save_base - 8 * k++)}, false);
  }
  if (e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
  ssa_debug_epilogue(e);
  if (e->omit_fp) { CODE(0xc3); return; } /* ret */
  CODE(0xc9, 0xc3); /* leave; ret */
}
/* Shrink-wrapping by duplication: when a path from the entry reaches a
   return through blocks without effects, that path runs once before the
   prologue, straight from the argument registers. Its loads go to scratch
   registers, its checks and every branch off the path jump to the regular
   entry, which repeats the work with the frame in place. Emission is
   speculative: a path that meets anything else is rewound. */
typedef struct {
  uint8_t kind; /* 0 not yet known, 1 constant k, 2 register reg + k, 3 same as value k */
  uint8_t reg;
  int64_t k;
} SsaSymbol;
typedef struct {
  SsaEmit *e;
  SsaSymbol *sym;
  uint8_t *visited;
  unsigned scratch;
  size_t exits[16];
  unsigned exit_count;
} SsaEarly;
static bool ssa_early_pure(uint8_t op) {
  switch (op) {
  case SO_CONST: case SO_PARAM: case SO_PHI: case SO_COPY: case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND:
  case SO_OR: case SO_XOR: case SO_SHL: case SO_SHR: case SO_SAR: case SO_NEG: case SO_NOT: case SO_EXT: case SO_CMP:
  case SO_FCMP: case SO_FADD: case SO_FSUB: case SO_FMUL: case SO_FDIV: case SO_FNEG: case SO_ITOF: case SO_FCVT:
  case SO_BITS: case SO_SYMBOL: case SO_FRAME: case SO_LEA: case SO_SELECT: case SO_MULH: case SO_LOAD: return true;
  default: return false;
  }
}
static int ssa_early_scratch(SsaEarly *w) {
  static const unsigned char x86[] = {X_RAX, X_R10, X_R11}, a64[] = {9, 10, 11, 12, 13};
  if (w->e->ctx->a64) return w->scratch < sizeof(a64) ? a64[w->scratch++] : -1;
  return w->scratch < sizeof(x86) ? x86[w->scratch++] : -1;
}
/* A register holding the symbol exactly, emitting a move or an add if needed. */
static int ssa_early_register(SsaEarly *w, SsaSymbol x) {
  BackendContext *ctx = w->e->ctx;
  if (x.kind == 2 && !x.k) return x.reg;
  int d = ssa_early_scratch(w);
  if (d < 0) return -1;
  if (ctx->a64) {
    if (x.kind == 1) a64s_immediate(ctx, (unsigned)d, (uint64_t)x.k);
    else if (x.k > -4096 && x.k < 4096) a64s_add_immediate(ctx, (unsigned)d, x.reg, x.k);
    else return -1;
    return d;
  }
  if (x.kind == 1) x86_move_immediate(ctx, (unsigned)d, (uint64_t)x.k);
  else if (x.k >= INT32_MIN && x.k <= INT32_MAX)
    x86_mem_op(ctx, -1, true, OP1(0x8d), (unsigned)d, (SsaMemory){(int)x.reg, -1, 1, (int32_t)x.k}, false);
  else return -1;
  return d;
}
static bool ssa_early_value(SsaEarly *w, int32_t id, SsaSymbol *out) {
  Ssa *s = w->e->s; BackendContext *ctx = w->e->ctx;
  for (unsigned hops = 0; w->sym[id].kind == 3 && hops < 64; ++hops) id = (int32_t)w->sym[id].k;
  if (w->sym[id].kind == 3) return false;
  if (w->sym[id].kind) { *out = w->sym[id]; return true; }
  SsaValue *v = &s->values[id];
  /* 32-bit forms (ssa_narrow32) take the regular path. */
  if (v->cls != SC_INT || !w->visited[v->block] || v->w32) return false;
  SsaSymbol x = {0, 0, 0}, y = {0, 0, 0}, r = {0, 0, 0};
  switch (v->op) {
  case SO_CONST: r = (SsaSymbol){1, 0, v->aux}; break;
  case SO_COPY: if (!ssa_early_value(w, v->a, &r)) return false; break;
  case SO_ADD: case SO_SUB: case SO_AND: case SO_OR: case SO_XOR: {
    if (!ssa_early_value(w, v->a, &x) || !ssa_early_value(w, v->b, &y)) return false;
    uint64_t a = (uint64_t)x.k, b = (uint64_t)y.k;
    if (x.kind == 1 && y.kind == 1) {
      uint64_t n = v->op == SO_ADD ? a + b : v->op == SO_SUB ? a - b : v->op == SO_AND ? (a & b) : v->op == SO_OR ? (a | b) : (a ^ b);
      r = (SsaSymbol){1, 0, (int64_t)n};
    } else if (v->op == SO_ADD && (x.kind == 1 || y.kind == 1)) {
      SsaSymbol base = x.kind == 1 ? y : x;
      r = (SsaSymbol){2, base.reg, (int64_t)((uint64_t)base.k + (x.kind == 1 ? a : b))};
    } else if (v->op == SO_SUB && y.kind == 1) {
      r = (SsaSymbol){2, x.reg, (int64_t)(a - b)};
    } else if (v->op != SO_SUB && v->op != SO_ADD && y.kind == 1 && y.k >= INT32_MIN && y.k <= INT32_MAX && !ctx->a64) {
      int source = ssa_early_register(w, x), d = ssa_early_scratch(w);
      if (source < 0 || d < 0) return false;
      x86_mov(ctx, (unsigned)d, (unsigned)source);
      unsigned extension = v->op == SO_AND ? 4 : v->op == SO_OR ? 1 : 6;
      if (y.k >= -128 && y.k <= 127) { x86_reg_op(ctx, -1, true, OP1(0x83), extension, (unsigned)d, false); byte(ctx, (uint8_t)y.k); }
      else { x86_reg_op(ctx, -1, true, OP1(0x81), extension, (unsigned)d, false); word(ctx, (uint32_t)y.k); }
      r = (SsaSymbol){2, (uint8_t)d, 0};
    } else if (v->op != SO_SUB && v->op != SO_ADD && ctx->a64) {
      int left = ssa_early_register(w, x), right = ssa_early_register(w, y), d = ssa_early_scratch(w);
      if (left < 0 || right < 0 || d < 0) return false;
      uint32_t opcode = v->op == SO_AND ? 0x8a000000u : v->op == SO_OR ? 0xaa000000u : 0xca000000u;
      a64_word(ctx, opcode | (uint32_t)right << 16 | (uint32_t)left << 5 | (uint32_t)d);
      r = (SsaSymbol){2, (uint8_t)d, 0};
    } else return false;
    break;
  }
  case SO_LOAD: {
    unsigned bits = v->aux2 & 0xff;
    bool sign = v->aux2 >> 8 & 1;
    if (v->b >= 0 || v->aux2 >> 9 & 1 || !ssa_early_value(w, v->a, &x) || x.kind != 2) return false;
    int64_t disp = x.k + v->aux;
    int d = ssa_early_scratch(w);
    if (d < 0 || disp < INT32_MIN || disp > INT32_MAX) return false;
    SsaMemory m = {(int)x.reg, -1, 1, (int32_t)disp};
    if (ctx->a64) a64s_memory(ctx, bits, sign, false, false, (unsigned)d, m);
    else if (bits == 8) x86_mem_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbe) : OP2(0x0f, 0xb6), (unsigned)d, m, false);
    else if (bits == 16) x86_mem_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbf) : OP2(0x0f, 0xb7), (unsigned)d, m, false);
    else if (bits == 32) x86_mem_op(ctx, -1, sign, sign ? OP1(0x63) : OP1(0x8b), (unsigned)d, m, false);
    else x86_mem_op(ctx, -1, true, OP1(0x8b), (unsigned)d, m, false);
    r = (SsaSymbol){2, (uint8_t)d, 0};
    break;
  }
  default: return false;
  }
  w->sym[id] = r;
  *out = r;
  return true;
}
/* Sets the flags for a cond b; the condition to branch on comes back. */
static bool ssa_early_compare(SsaEarly *w, int32_t a, int32_t b, Cond *cond) {
  BackendContext *ctx = w->e->ctx;
  SsaSymbol x, y;
  if (*cond >= 10 || !ssa_early_value(w, b, &y)) return false;
  /* (p & mask) == 0, as an alignment check tests: TEST without the AND. */
  SsaValue *and = &w->e->s->values[a];
  if (!ctx->a64 && (*cond == CC_E || *cond == CC_NE) && y.kind == 1 && !y.k && and->op == SO_AND && !w->sym[a].kind) {
    SsaSymbol mask;
    if (ssa_early_value(w, and->b, &mask) && mask.kind == 1 && mask.k >= INT32_MIN && mask.k <= INT32_MAX &&
        ssa_early_value(w, and->a, &x) && x.kind == 2) {
      int left = ssa_early_register(w, x);
      if (left < 0) return false;
      x86_reg_op(ctx, -1, true, OP1(0xf7), 0, (unsigned)left, false);
      word(ctx, (uint32_t)mask.k);
      return true;
    }
  }
  if (!ssa_early_value(w, a, &x)) return false;
  if (x.kind == 1 && y.kind != 1) { SsaSymbol t = x; x = y; y = t; *cond = ssa_swap(*cond); }
  int left = ssa_early_register(w, x);
  if (left < 0) return false;
  if (ctx->a64) {
    if (y.kind == 1 && (uint64_t)y.k < 4096) a64_word(ctx, 0xf100001fu | (uint32_t)y.k << 10 | (uint32_t)left << 5);
    else if (y.kind == 1 && 0 - (uint64_t)y.k < 4096) a64_word(ctx, 0xb100001fu | (uint32_t)(0 - (uint64_t)y.k) << 10 | (uint32_t)left << 5);
    else {
      int right = ssa_early_register(w, y);
      if (right < 0) return false;
      a64_word(ctx, 0xeb00001fu | (uint32_t)right << 16 | (uint32_t)left << 5);
    }
    return true;
  }
  if (y.kind == 1 && !y.k) x86_reg_op(ctx, -1, true, OP1(0x85), (unsigned)left, (unsigned)left, false);
  else if (y.kind == 1 && y.k >= -128 && y.k <= 127) { x86_reg_op(ctx, -1, true, OP1(0x83), 7, (unsigned)left, false); byte(ctx, (uint8_t)y.k); }
  else if (y.kind == 1 && y.k >= INT32_MIN && y.k <= INT32_MAX) { x86_reg_op(ctx, -1, true, OP1(0x81), 7, (unsigned)left, false); word(ctx, (uint32_t)y.k); }
  else {
    int right = ssa_early_register(w, y);
    if (right < 0) return false;
    x86_reg_op(ctx, -1, true, OP1(0x39), (unsigned)right, (unsigned)left, false);
  }
  return true;
}
/* A branch to the regular entry when cond holds; patched at the end. */
static bool ssa_early_leave(SsaEarly *w, Cond cond) {
  BackendContext *ctx = w->e->ctx;
  if (w->exit_count >= sizeof(w->exits) / sizeof(w->exits[0])) return false;
  w->exits[w->exit_count++] = ctx->text.n + (ctx->a64 ? 0 : 1);
  if (ctx->a64) a64_word(ctx, 0x54000000u | a64_cond[cond]);
  else { byte(ctx, (unsigned char)(x86_jcc[cond] - 0x10)); byte(ctx, 0); }
  return true;
}
static bool ssa_early_walk(SsaEarly *w, uint32_t b, uint32_t from, unsigned depth) {
  Ssa *s = w->e->s; BackendContext *ctx = w->e->ctx;
  if (depth > 8 || w->visited[b]) return false;
  w->visited[b] = 1;
  SsaBlock *block = &s->blocks[b];
  uint32_t edge = 0;
  if (from != UINT32_MAX) {
    while (edge < block->preds.count && block->preds.items[edge] != from) ++edge;
    if (edge == block->preds.count) return false;
  }
  for (uint32_t i = 0; i < block->values.count; ++i) {
    uint32_t id = block->values.items[i];
    SsaValue *v = &s->values[id];
    if (v->dead) continue;
    if (v->op == SO_PHI) {
      if (edge >= v->count) return false;
      w->sym[id] = (SsaSymbol){3, 0, s->lists[v->list + edge]};
    } else if (v->op == SO_PARAM) {
      if (from != UINT32_MAX) return false;
      if (v->cls == SC_INT && v->aux >= 0 && v->aux < 8) w->sym[id] = (SsaSymbol){2, (uint8_t)ssa_location_register(ctx, (int)v->aux), 0};
    } else if (v->op == SO_CHECK) {
      Cond cond = (Cond)v->cond;
      if (!ssa_early_compare(w, v->a, v->b, &cond) || !ssa_early_leave(w, ssa_negate(cond))) return false;
    } else if ((v->effect && v->op != SO_LOAD) || !ssa_early_pure(v->op)) return false;
  }
  if (block->kind == SB_PLAIN) return ssa_early_walk(w, block->succ[0], b, depth + 1);
  if (block->kind == SB_RETURN) {
    if (block->control2 >= 0) return false;
    if (block->control < 0) {
      if (s->f->return_type != DYN_TYPE_VOID) return false;
    } else {
      SsaSymbol r;
      if (s->values[block->control].cls != SC_INT || !ssa_early_value(w, block->control, &r)) return false;
      if (ctx->a64) {
        if (r.kind == 1) a64s_immediate(ctx, 0, (uint64_t)r.k);
        else if (r.k > -4096 && r.k < 4096) a64s_add_immediate(ctx, 0, r.reg, r.k);
        else return false;
      } else {
        if (r.kind == 1) x86_move_immediate(ctx, X_RAX, (uint64_t)r.k);
        else if (!r.k) x86_mov(ctx, X_RAX, r.reg);
        else if (r.k >= INT32_MIN && r.k <= INT32_MAX)
          x86_mem_op(ctx, -1, true, OP1(0x8d), X_RAX, (SsaMemory){(int)r.reg, -1, 1, (int32_t)r.k}, false);
        else return false;
      }
    }
    if (ctx->a64) a64_word(ctx, 0xd65f03c0u); /* ret */
    else byte(ctx, 0xc3);
    return true;
  }
  if (block->kind != SB_IF || block->control < 0) return false;
  SsaValue *c = &s->values[block->control];
  Cond cond = CC_NE;
  if (c->op == SO_CMP && c->cls == SC_INT) {
    cond = (Cond)c->cond;
    if (!ssa_early_compare(w, c->a, c->b, &cond)) return false;
  } else {
    SsaSymbol x;
    if (!ssa_early_value(w, block->control, &x)) return false;
    int left = ssa_early_register(w, x);
    if (left < 0) return false;
    if (ctx->a64) a64_word(ctx, 0xf100001fu | (uint32_t)left << 5);
    else x86_reg_op(ctx, -1, true, OP1(0x85), (unsigned)left, (unsigned)left, false);
  }
  /* Try the warm side first; the other one leaves for the regular entry. */
  size_t n = (size_t)(s->value_count + 1);
  SsaSymbol *saved = ssa_temp(s, n * sizeof(SsaSymbol));
  uint8_t *seen = ssa_temp(s, s->block_count + 1);
  if (!saved || !seen) return false;
  memcpy(saved, w->sym, n * sizeof(SsaSymbol));
  memcpy(seen, w->visited, s->block_count + 1);
  size_t text = ctx->text.n;
  unsigned scratch = w->scratch, exits = w->exit_count;
  bool cold_first = s->blocks[block->succ[0]].cold && !s->blocks[block->succ[1]].cold;
  for (unsigned attempt = 0; attempt < 2; ++attempt) {
    unsigned side = attempt ^ (cold_first ? 1u : 0u);
    if (ssa_early_leave(w, side ? cond : ssa_negate(cond)) && ssa_early_walk(w, block->succ[side], b, depth + 1)) return true;
    ctx->text.n = text; w->scratch = scratch; w->exit_count = exits;
    memcpy(w->sym, saved, n * sizeof(SsaSymbol));
    memcpy(w->visited, seen, s->block_count + 1);
  }
  return false;
}
static void ssa_early_return(SsaEmit *e, const uint32_t *order) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  const DynIrFunction *f = s->f;
  if (ctx->rv64 || ctx->win64 || ctx->winarm64 || f->is_main || f->variadic || ctx->debug_mode || ctx->dwarf ||
      ctx->trace_table || !e->alloc->used_callee || s->return_slot != UINT32_MAX || s->x87_offset) return;
  SsaEarly w = {.e = e};
  w.sym = ssa_temp_zero(s, (size_t)(s->value_count + 1) * sizeof(SsaSymbol));
  w.visited = ssa_temp_zero(s, s->block_count + 1);
  if (!w.sym || !w.visited) return;
  size_t start = ctx->text.n;
  bool ok = ssa_early_walk(&w, order[0], UINT32_MAX, 0);
  /* Worth it only when short: the regular entry repeats this work. */
  if (ok && ctx->text.n - start > (ctx->a64 ? 64 : 48)) ok = false;
  for (unsigned i = 0; ok && i < w.exit_count; ++i) {
    size_t at = w.exits[i];
    if (ctx->a64) {
      uint32_t instruction;
      memcpy(&instruction, ctx->text.data + at, 4);
      instruction |= (uint32_t)((ctx->text.n - at) / 4) << 5;
      memcpy(ctx->text.data + at, &instruction, 4);
    } else if (ctx->text.n - at - 1 > 127) ok = false;
    else ctx->text.data[at] = (unsigned char)(ctx->text.n - at - 1);
  }
  if (!ok) ctx->text.n = start;
}
/* order with cold blocks moved to the end, keeping relative order within
   each group. A block is cold when it is a failure exit or every successor
   is cold. The entry block stays first. */
static uint32_t *ssa_cold_layout(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t *layout = ssa_keep(s, (n + 1) * sizeof(uint32_t));
  if (!layout) return NULL;
  uint32_t at = 0;
  for (uint32_t i = 0; i < n; ++i) if (i == 0 || !s->blocks[order[i]].cold) layout[at++] = order[i];
  for (uint32_t i = 1; i < n; ++i) if (s->blocks[order[i]].cold) layout[at++] = order[i];
  return layout;
}
static bool ssa_emit_function(SsaEmit *e, const uint32_t *order, uint32_t n) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  SsaAlloc *a = e->alloc;
  /* Local splits (ssa_local_splits), in order of first position: active
     ones hold their register from the first use to the last. */
  uint32_t split_next = 0, split_active[64], split_actives = 0;
  /* Unset until emitted, so a jump to a block that never gets an address
     fails the build instead of branching into another function. */
  for (uint32_t b = 0; b < s->block_count; ++b) s->blocks[b].at = SIZE_MAX;
  unsigned saves = 0;
  for (unsigned r = 0; r < 32 && !ctx->win64; ++r) saves += a->used_callee >> r & 1;
  uint32_t frame = (s->frame + 7) / 8 * 8;
  e->save_base = 0u - frame - 8;
  e->spill_base = 0u - frame - 8 * saves - 8;
  /* Microsoft x64: every call needs the 32-byte home area, even one
     without stack arguments such as main's initializer call. */
  if (ctx->win64 && s->calls && s->outgoing < 32) s->outgoing = 32;
  uint64_t total = (uint64_t)frame + 8 * saves + 8 * (uint64_t)a->spill_slots + s->outgoing;
  total = (total + 15) / 16 * 16;
  if (total > MAX_AGGREGATE + (1u << 20)) return false;
  e->frame_bytes = (uint32_t)total;
  bool leaf_plain = !ctx->rv64 && !ctx->win64 && !ctx->winarm64 && !ctx->debug_mode &&
                    !ctx->dwarf && !ctx->trace_table && total == 0 && saves == 0 &&
                    s->return_slot == UINT32_MAX && !s->x87_offset && ssa_pass_on("omit_fp");
  for (uint32_t i = 0; i < n && leaf_plain; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t vk = 0; vk < block->values.count && leaf_plain; ++vk) {
      SsaValue *v = &s->values[block->values.items[vk]];
      if (v->dead) continue;
      /* A check or panic sets up a frame on its own non-returning path, so a
         leaf with only checks/panics/traps needs no frame in its prologue. */
      if (v->op == SO_CALL || (v->op == SO_ASM && s->asm_blocks[v->aux].call) ||
          v->op == SO_FRAME || v->op == SO_VLOOP || (v->op == SO_PARAM && v->aux >= SSA_STACK) ||
          ((v->op == SO_CHECK || v->op == SO_PANIC) && !ssa_pass_on("frameless_checks")))
        leaf_plain = false;
    }
  }
  e->omit_fp = leaf_plain;
  e->has_avx2 = false;
  if (ctx->avx2 && !ctx->a64 && !ctx->rv64) {
    for (uint32_t i = 0; i < n && !e->has_avx2; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      for (uint32_t vk = 0; vk < block->values.count; ++vk) {
        SsaValue *v = &s->values[block->values.items[vk]];
        if (v->dead) continue;
        if (v->cls == SC_V256 ||
            (v->op == SO_VLOOP && (s->lists[v->list + 18] >> 9 & 1)) ||
            (v->op == SO_SIMD && dyn_simd_bytes((DynType)v->aux) == 32 &&
             v->aux2 != DYN_OP_NEG && v->aux2 != DYN_OP_BIT_NOT)) {
          e->has_avx2 = true;
          break;
        }
      }
    }
  }
  bare_stack_check(ctx,e->frame_bytes + 16);
  unsigned k = 0;
  e->row_count = e->epilogue_count = 0;
  e->last_pos = 0; e->last_line = 0;
  ssa_early_return(e, order);
  e->prologue_pc = ctx->text.n;
  if (ctx->rv64) {
    rv_i(ctx, 0x13, 2, 2, -16, 0);
    rv_memory(ctx, true, 8, 2, 0, 3, false); rv_memory(ctx, true, 1, 2, 8, 3, false);
    rv_move(ctx, 8, 2);
    if (total) rv_address(ctx, 2, 2, -(int64_t)total);
    for (unsigned r = 0; r < 32; ++r)
      if (a->used_callee >> r & 1)
        rvs_slot_access(ctx, true, r, (SsaMemory){8, -1, 1, (int32_t)(e->save_base - 8 * k++)});
  } else if (ctx->winarm64) {
    /* Windows unwind metadata describes the canonical page-probing prologue.
       Keep x19-x28 unallocated until their save locations can be described. */
    ctx->frame_bytes = (uint32_t)total;
    ctx->allocator_used = 0;
    isa_enter(ctx);
  } else if (ctx->a64) {
    if (!e->omit_fp) {
      a64_word(ctx, 0xa9bf7bfdu); /* stp x29, x30, [sp, #-16]! */
      a64_word(ctx, 0x910003fdu); /* mov x29, sp */
      if (total) a64_sp_adjust(ctx, -(int64_t)total);
      for (unsigned r = 0; r < 32; ++r)
        if (a->used_callee >> r & 1)
          a64s_slot_access(ctx, true, r, (SsaMemory){A64_FP, -1, 1, (int32_t)(e->save_base - 8 * k++)});
    }
  } else if (ctx->win64) {
    /* Callee-saved registers go to the caller's home area, in a fixed order
       the unwind codes describe (coff_unwind_info). */
    size_t start = ctx->text.n;
    if (ctx->unwind_frame_count >= ctx->symbol_capacity) { ctx->text.failed = true; return false; }
    uint32_t *frame = ctx->unwind_frames[ctx->unwind_frame_count++];
    CODE(0x55, 0x48, 0x89, 0xe5);
    uint32_t mask = 0;
    for (unsigned h = 0; h < 4; ++h)
      if (a->used_callee >> win64_home[h] & 1) {
        mask |= 1u << h;
        x86_mem_op(ctx, -1, true, OP1(0x89), win64_home[h], (SsaMemory){X_RBP, -1, 1, 16 + 8 * (int32_t)h}, false);
      }
    if (total >= 4096) {
      byte(ctx, 0xb8); word(ctx, (uint32_t)total);
      if (!ctx->runtime_index[RUNTIME_CHKSTK]) ctx->runtime_index[RUNTIME_CHKSTK] = (unsigned)(ctx->runtime_base + ctx->runtime_count++);
      byte(ctx, 0xe8); relocate(ctx, ctx->runtime_index[RUNTIME_CHKSTK], R_X86_64_PLT32, -4); word(ctx, 0);
      CODE(0x48, 0x29, 0xc4);
    } else { CODE(0x48, 0x81, 0xec); word(ctx, (uint32_t)total); }
    frame[0] = (uint32_t)start; frame[1] = (uint32_t)(ctx->text.n - start); frame[2] = (uint32_t)total; frame[3] = mask;
  } else if (!e->omit_fp) {
    CODE(0x55, 0x48, 0x89, 0xe5); /* push rbp; mov rbp, rsp */
    x86_stack_adjust(ctx, -(int64_t)total);
    for (unsigned r = 0; r < 16; ++r) {
      if (!(a->used_callee >> r & 1)) continue;
      x86_mem_op(ctx, -1, true, OP1(0x89), r, (SsaMemory){X_RBP, -1, 1, (int32_t)(e->save_base - 8 * k++)}, false);
    }
  }
  /* Parameters leave the argument registers together. */
  SsaBlock *entry = &s->blocks[order[0]];
  SsaMove moves[600]; uint32_t count = 0;
  for (uint32_t i = 0; i < entry->values.count && count < 600; ++i) {
    SsaValue *v = &s->values[entry->values.items[i]];
    if (v->op != SO_PARAM) continue;
    if (v->dead || (v->reg < 0 && v->slot < 0)) continue;
    SsaMove m = {.src_kind = L_REG, .cls = v->cls};
    m.src = ssa_location_register(ctx, (int)v->aux);
    ssa_destination(e, &m, (int32_t)entry->values.items[i]);
    moves[count++] = m;
  }
  ssa_parallel(e, moves, count);
  if (ctx->dwarf || ctx->trace_table) {
    /* The body begins: where a breakpoint on the function stops. */
    e->rows = ssa_grow(s, e->rows, &e->row_capacity, e->row_count + 1, sizeof(*e->rows));
    if (s->failed) return false;
    const char *path; unsigned line, column;
    dyn_location_get(ctx->debug_locations, ctx->debug_source, s->f->source_offset, &path, &line, &column);
    e->rows[e->row_count].pc = ctx->text.n; e->rows[e->row_count].path = path;
    e->rows[e->row_count].line = line; e->rows[e->row_count].column = column;
    e->rows[e->row_count].pos = 0; e->rows[e->row_count++].prologue_end = true;
  }
  for (uint32_t i = 0; i < n && !ctx->text.failed && !s->failed; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    /* A block that only forwards emits nothing: every jump to it lands on
       its target, and its address becomes the target's below. */
    if (i && ssa_landing(e, b) != b) continue;
    /* Values cached through a loop live in their register inside it; a value
       they evicted lives in its slot there and comes back at each exit. A
       value cached in several loops takes its register from the one that
       holds b, whichever order the caches come in. */
    for (uint32_t c = 0; c < a->cache_count; ++c) s->values[a->caches[c].value].reg = -1;
    for (uint32_t c = 0; c < a->cache_count; ++c) {
      uint8_t place = a->cache_member[(size_t)c * s->block_count + b];
      if (place == 1) s->values[a->caches[c].value].reg = a->caches[c].reg;
      if (a->caches[c].evicted != UINT32_MAX) {
        SsaValue *w = &s->values[a->caches[c].evicted];
        w->reg = place == 1 ? -1 : a->caches[c].reg;
        w->slot = place == 1 ? a->caches[c].evicted_slot : -1;
      }
    }
    /* Loop headers start on the boundary ssa_loop_alignment chose, so short
       loops do not straddle fetch lines; the padding is one multi-byte NOP
       run. Debug code is not tuned and its functions start anywhere: no
       padding, so a function's code does not depend on where it lands and
       emission workers can make it. The measuring pass reserves the most a
       32-byte header can need, so no branch it measured as short grows longer. */
    unsigned align = e->header_align ? e->header_align[b] : 0;
    if (align && !ctx->a64 && !ctx->rv64 && !ctx->debug_mode) {
      unsigned pad = align > SSA_LOOP_HEADER_ALIGN && !e->measured_blocks ? align - 1 : (unsigned)(-ctx->text.n & (align - 1));
      ssa_pad_nops(ctx, pad);
    }
    block->at = ctx->text.n;
    for (uint32_t c = 0; c < a->cache_count; ++c) {
      if (a->cache_member[(size_t)c * s->block_count + b] != 2) continue;
      /* A carried phi leaves the loop in its register. */
      if (a->caches[c].carried) {
        SsaValue *v = &s->values[a->caches[c].value];
        ssa_transfer(e, L_SLOT, (int32_t)(e->spill_base - 8 * (uint32_t)v->slot), L_REG, a->caches[c].reg, v->cls, X_R11);
      }
      if (a->caches[c].evicted == UINT32_MAX) continue;
      SsaValue *w = &s->values[a->caches[c].evicted];
      ssa_transfer(e, L_REG, a->caches[c].reg, L_SLOT, (int32_t)(e->spill_base - 8 * (uint32_t)a->caches[c].evicted_slot), w->cls, X_R11);
    }
    /* Control may arrive from anywhere: the first statement stores again. */
    e->last_pos = 0; e->last_line = 0; e->flags_cmp = -1;
    /* Splits end before anything past their last use is emitted. */
    for (uint32_t q = 0; q < split_actives;) {
      SsaSplit *split = &a->splits[split_active[q]];
      if (split->last < a->block_start[b]) { s->values[split->value].reg = -1; split_active[q] = split_active[--split_actives]; }
      else ++q;
    }
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t position = s->values[block->values.items[k]].start;
      for (uint32_t q = 0; q < split_actives;) {
        SsaSplit *split = &a->splits[split_active[q]];
        if (split->last < position) { s->values[split->value].reg = -1; split_active[q] = split_active[--split_actives]; }
        else ++q;
      }
      uint32_t emitted = block->values.items[k];
      /* A split whose first position passed without emission (a value a
         call consumed) stays unloaded: its uses read the slot. */
      while (split_next < a->split_count && a->splits[split_next].first <= position) {
        SsaSplit *split = &a->splits[split_next++];
        SsaValue *v = &s->values[split->value];
        if (split->first != position || s->values[emitted].op == SO_PHI || split_actives == 64) continue;
        if (!split->defined) { ssa_split_transfer(e, true, split->reg, v); e->flags_cmp = -1; }
        v->reg = split->reg;
        split->stored = false;
        split_active[split_actives++] = (uint32_t)(split - a->splits);
      }
      SsaValue *ev = &s->values[block->values.items[k]];
      if (ev->op != SO_SELECT && !ev->dead && !(ev->op == SO_CMP && ev->fused)) e->flags_cmp = -1;
      ssa_debug_position(e, ev->pos);
      if (ctx->a64) a64s_emit_value(e, block, &k);
      else if (ctx->rv64) rvs_emit_value(e, block, &k);
      else ssa_emit_value(e, block, &k);
      position = s->values[block->values.items[k]].start;
      /* A split definition (or a call's result) wrote its register; the
         slot keeps the value for the rest of the function. */
      (void)emitted;
      for (uint32_t q = 0; q < split_actives; ++q) {
        SsaSplit *split = &a->splits[split_active[q]];
        SsaValue *defined = &s->values[split->value];
        if (split->defined && !split->stored && defined->start <= position && defined->reg == split->reg) {
          ssa_split_transfer(e, false, split->reg, defined);
          e->flags_cmp = -1;
          split->stored = true;
        }
      }
      for (uint32_t q = 0; q < split_actives;) {
        SsaSplit *split = &a->splits[split_active[q]];
        if (split->last <= position) { s->values[split->value].reg = -1; split_active[q] = split_active[--split_actives]; }
        else ++q;
      }
    }
    /* A split whose last use is this terminator keeps its register through
       it; the next block's first value releases it. */
    /* Falling through reaches the next block emitted. */
    uint32_t next = UINT32_MAX;
    for (uint32_t j = i + 1; j < n && next == UINT32_MAX; ++j)
      if (ssa_landing(e, order[j]) == order[j]) next = order[j];
#define SSA_NEXT(b) (ssa_landing(e, (b)) == next)
    if (block->kind == SB_PLAIN) {
      ssa_phi_moves(e, b, block->succ[0]);
      for (uint32_t c = 0; c < a->cache_count; ++c) {
        if (a->caches[c].preheader != b) continue;
        SsaValue *v = &s->values[a->caches[c].value];
        if (a->caches[c].evicted != UINT32_MAX)
          ssa_transfer(e, L_SLOT, (int32_t)(e->spill_base - 8 * (uint32_t)a->caches[c].evicted_slot), L_REG,
                       a->caches[c].reg, v->cls, X_R11);
        ssa_transfer(e, L_REG, a->caches[c].reg, L_SLOT, (int32_t)(e->spill_base - 8 * (uint32_t)v->slot), v->cls, X_R11);
      }
      /* The back edge may pass through forwarding blocks that move nothing. */
      uint32_t head = ssa_landing(e, block->succ[0]);
      SsaBlock *target = &s->blocks[head];
      bool back = target->order < block->order;
      /* A header of phis alone moves nothing once this edge's phi moves are
         done, so the comparison block after it can be repeated instead. */
      if (back && target->kind == SB_PLAIN && target->succ[0] < s->block_count &&
          !ssa_cache_moves(e, head) && ssa_edge_moves_nothing(e, head, target->succ[0]) &&
          s->blocks[target->succ[0]].kind == SB_IF && s->blocks[target->succ[0]].preds.count == 1) {
        bool phis = true;
        for (uint32_t k = 0; phis && k < target->values.count; ++k)
          phis = s->values[target->values.items[k]].op == SO_PHI;
        if (phis) target = &s->blocks[target->succ[0]];
      }
      /* A back edge to a header that only compares and branches repeats the
         comparison here, saving a jump per iteration (loop rotation). */
      bool rotate = !SSA_NEXT(block->succ[0]) && back && target->kind == SB_IF &&
                    s->values[target->control].fused && s->values[target->control].op == SO_CMP;
      for (uint32_t k = 0; rotate && k < target->values.count; ++k) {
        SsaValue *v = &s->values[target->values.items[k]];
        /* Integer constants emit nothing; uses rematerialize them. */
        rotate = v->op == SO_PHI || (int32_t)target->values.items[k] == target->control ||
                 (v->op == SO_CONST && !ssa_located(s, v)) || ssa_remat_sym(s, v);
      }
      /* A header that loads, computes or checks before comparing (such as
         `for values[i] < pivot` with its bounds check) is emitted again here
         instead of jumped to. After this edge's phi moves the registers hold
         exactly what the header starts with, and its own values are not live
         into it, so their registers are free. Calls and cache moves keep the
         jump; so do debug builds, where each statement has one address. */
      bool repeat = false;
      if (!rotate && !SSA_NEXT(block->succ[0]) && back && !ctx->debug_mode && target->kind == SB_IF &&
          s->values[target->control].fused && s->values[target->control].op == SO_CMP &&
          (uint32_t)(target - s->blocks) == head && !ssa_cache_moves(e, head)) {
        unsigned body = 0;
        repeat = true;
        for (uint32_t k = 0; repeat && k < target->values.count; ++k) {
          SsaValue *v = &s->values[target->values.items[k]];
          if (v->op == SO_PHI || v->dead) continue;
          repeat = ++body <= 12 && v->op != SO_CALL && v->op != SO_RESULT && v->op != SO_PARAM && v->op != SO_VLOOP &&
                   v->op != SO_VECTOR && v->op != SO_SIMD && v->op != SO_SIMD_CMP && v->op != SO_PANIC && v->op != SO_TRAP;
        }
        for (uint32_t c = 0; repeat && c < a->cache_count; ++c)
          repeat = a->cache_member[(size_t)c * s->block_count + b] == a->cache_member[(size_t)c * s->block_count + head];
        if (repeat) {
          e->flags_cmp = -1;
          for (uint32_t k = 0; k < target->values.count; ++k) {
            SsaValue *rv = &s->values[target->values.items[k]];
            if (rv->op == SO_PHI) continue;
            if (rv->op != SO_SELECT && !rv->dead && !(rv->op == SO_CMP && rv->fused)) e->flags_cmp = -1;
            if (ctx->a64) a64s_emit_value(e, target, &k);
            else if (ctx->rv64) rvs_emit_value(e, target, &k);
            else ssa_emit_value(e, target, &k);
          }
        }
      }
      if (rotate || repeat) {
        SsaValue *c = &s->values[target->control];
        int cond = ctx->a64 ? a64s_compare(e, c->a, c->b, (Cond)c->cond) : ctx->rv64 ? rvs_compare(e, c->a, c->b, (Cond)c->cond)
                   : ssa_compare_values(e, c->a, c->b, (Cond)c->cond);
        if (SSA_NEXT(target->succ[1])) ssa_jump_to(e, cond, target->succ[0]);
        else if (SSA_NEXT(target->succ[0])) ssa_jump_to(e, cond ^ 1, target->succ[1]);
        else { ssa_jump_to(e, cond, target->succ[0]); ssa_jump_to(e, -1, target->succ[1]); }
      } else if (!SSA_NEXT(block->succ[0])) ssa_jump_to(e, -1, block->succ[0]);
    } else if (block->kind == SB_IF) {
      SsaValue *c = &s->values[block->control];
      int cond;
      /* A fallthrough from one fused integer comparison can test the same
         operands under a different condition without comparing again. Only
         a sole predecessor and an empty emitted body preserve that proof. */
      bool same_flags = false;
      if (c->fused && c->op == SO_CMP && !ctx->a64 && !ctx->rv64 && i && ctx->text.n == block->at &&
          block->preds.count == 1 && block->preds.items[0] == order[i - 1]) {
        SsaBlock *prior = &s->blocks[order[i - 1]];
        if (prior->kind == SB_IF && prior->control >= 0) {
          SsaValue *p = &s->values[prior->control];
          same_flags = p->fused && p->op == SO_CMP && p->a == c->a && p->b == c->b;
        }
      }
      if (same_flags) {
        int32_t imm;
        cond = c->cond;
        if (ssa_imm32(s, c->a, &imm) && !ssa_imm32(s, c->b, &imm)) cond = ssa_swap((Cond)cond);
      } else if (c->fused && c->op == SO_FCMP) cond = ssa_float_branch(e, c);
      else if (c->fused && c->op == SO_EXT && c->aux == 1) {
        x86_reg_op(ctx, -1, false, OP1(0xf6), 0, ssa_get(e, c->a, X_R11), true);
        byte(ctx, 1);
        cond = CC_NE;
      } else if (c->fused && c->op == SO_AND) {
        int32_t x = c->a, imm = 0;
        if (!ssa_imm32(s, c->b, &imm)) { x = c->b; ssa_imm32(s, c->a, &imm); }
        x86_reg_op(ctx, -1, false, OP1(0xf7), 0, ssa_get(e, x, X_R11), false);
        word(ctx, (uint32_t)imm);
        cond = CC_NE;
      } else if (c->fused) cond = ctx->a64 ? a64s_compare(e, c->a, c->b, (Cond)c->cond) : ctx->rv64 ? rvs_compare(e, c->a, c->b, (Cond)c->cond)
                           : ssa_compare_values(e, c->a, c->b, (Cond)c->cond);
      else if (ctx->rv64) { e->rv_a = rvs_get(e, block->control, R_S1); e->rv_b = 0; cond = CC_NE; }
      else if (ctx->a64) {
        a64_word(ctx, 0xf100001fu | a64s_get(e, block->control, A_S1) << 5);
        cond = CC_NE;
      } else {
        unsigned r = ssa_get(e, block->control, X_R11);
        x86_reg_op(ctx, -1, true, OP1(0x85), r, r, false);
        cond = CC_NE;
      }
      if (SSA_NEXT(block->succ[1])) ssa_jump_to(e, cond, block->succ[0]);
      else if (SSA_NEXT(block->succ[0])) ssa_jump_to(e, cond ^ 1, block->succ[1]);
      else { ssa_jump_to(e, cond, block->succ[0]); ssa_jump_to(e, -1, block->succ[1]); }
    } else if (block->kind == SB_SWITCH) {
      /* index = control - minimum; out of range goes to the default target. */
      uint32_t entries = s->lists[block->table + 1], fallback = s->lists[block->table + 2];
      int64_t minimum = s->values[block->control2].aux;
      size_t at;
      if (ctx->rv64) {
        rv_move(ctx, R_S1, rvs_get(e, block->control, R_S1));
        rvs_add_immediate(ctx, R_S1, R_S1, -minimum);
        rv_imm(ctx, R_S2, entries);
        e->rv_a = R_S1; e->rv_b = R_S2;
        ssa_jump_to(e, CC_AE, fallback);
        at = ctx->text.n;
        word(ctx, R_S2 << 7 | 0x17);                     /* auipc x31, table */
        rv_i(ctx, 0x13, R_S2, R_S2, 0, 0);               /* addi x31, x31, table */
        rv_i(ctx, 0x13, R_S1, R_S1, 2, 1);               /* slli x30, x30, 2 */
        rv_r(ctx, 0x33, R_S1, R_S2, R_S1, 0, 0);
        rv_memory(ctx, false, R_S1, R_S1, 0, 2, false);  /* lw */
        rv_r(ctx, 0x33, R_S1, R_S2, R_S1, 0, 0);
        rv_i(ctx, 0x67, 0, R_S1, 0, 0);                  /* jr x30 */
      } else if (ctx->a64) {
        a64s_mov(ctx, A_S1, a64s_get(e, block->control, A_S1));
        a64s_add_immediate(ctx, A_S1, A_S1, -minimum);
        a64_word(ctx, 0xf100001fu | (entries - 1) << 10 | A_S1 << 5);
        ssa_jump_to(e, CC_A, fallback);
        at = ctx->text.n;
        a64_word(ctx, 0x10000000u | A_S2);              /* adr x17, table */
        a64_word(ctx, 0xb8a07800u | A_S1 << 16 | A_S2 << 5 | A_S1); /* ldrsw x16, [x17, x16, lsl #2] */
        a64_word(ctx, 0x8b000000u | A_S1 << 16 | A_S2 << 5 | A_S1); /* add x16, x17, x16 */
        a64_word(ctx, 0xd61f0000u | A_S1 << 5);         /* br x16 */
      } else {
        x86_mov(ctx, X_R11, ssa_get(e, block->control, X_R11));
        if (minimum == (int32_t)minimum) { if (minimum) { x86_reg_op(ctx, -1, true, OP1(0x81), 5, X_R11, false); word(ctx, (uint32_t)minimum); } }
        else { x86_move_immediate(ctx, X_R10, (uint64_t)minimum); x86_reg_op(ctx, -1, true, OP1(0x29), X_R10, X_R11, false); }
        x86_reg_op(ctx, -1, true, OP1(0x81), 7, X_R11, false); word(ctx, entries - 1);
        ssa_jump_to(e, CC_A, fallback);
        /* The table lives in read-only data, so disassemblers never decode it;
           entries are offsets from the address after the second lea. */
        CODE(0x4c, 0x8d, 0x15); at = ctx->relocation_count;
        relocate(ctx, 1, R_X86_64_PC32, -4); word(ctx, 0);   /* lea r10, [rip + table] */
        CODE(0x4f, 0x63, 0x1c, 0x9a);                    /* movsxd r11, [r10 + r11*4] */
        CODE(0x4c, 0x8d, 0x15, 0x00, 0x00, 0x00, 0x00);  /* lea r10, [rip] */
        CODE(0x4d, 0x01, 0xd3, 0x41, 0xff, 0xe3);        /* add r11, r10; jmp r11 */
        e->anchor = ctx->text.n - 6;
      }
      e->tables = ssa_grow(s, e->tables, &e->table_capacity, e->table_count + 1, sizeof(*e->tables));
      if (!s->failed) { e->tables[e->table_count].at = at; e->tables[e->table_count].anchor = e->anchor; e->tables[e->table_count++].block = b; }
    } else if (block->kind == SB_RETURN) {
      SsaMove results[4]; uint32_t parts = 0;
      unsigned integers = 0, floats = 0;
      int32_t values[4] = {block->control, block->control2, block->control3, block->control4};
      /* On x86-64 System V, float parts past XMM1 go to the x87 stack:
         through the x87 slot, loaded last part first so st(0) holds the
         third float. AArch64 returns up to four floats in registers (HFAs). */
      unsigned x87 = 0; uint8_t x87_cls[2] = {0, 0};
      bool x87_results = !ctx->a64 && !ctx->rv64 && !ctx->win64;
      for (unsigned p = 0; p < 4; ++p) {
        if (values[p] < 0) continue;
        SsaMove m = ssa_source(e, values[p]);
        if (x87_results && ssa_float_class(m.cls) && floats >= 2) {
          m.dst_kind = L_SLOT; m.dst = (int32_t)s->x87_offset + 8 * (int32_t)x87;
          x87_cls[x87++] = m.cls; ++floats;
          ssa_parallel(e, &m, 1);
          continue;
        }
        m.dst_kind = L_REG;
        m.dst = ssa_float_class(m.cls) ? ssa_result_register(ctx, X_XMM0 + floats++) : ssa_result_register(ctx, integers++);
        results[parts++] = m;
      }
      ssa_parallel(e, results, parts);
      while (x87) {
        --x87;
        /* fld dword/qword [rbp + disp32] */
        byte(ctx, x87_cls[x87] == SC_F32 ? 0xd9 : 0xdd); byte(ctx, 0x85);
        word(ctx, (uint32_t)((int32_t)s->x87_offset + 8 * (int32_t)x87));
      }
      ssa_epilogue(e);
    }
  }
  /* Share failure paths only when both kind and original callee match. */
  for (uint32_t i = 0; i < e->stub_use_count; ++i) {
    unsigned kind = e->stub_uses[i].kind, origin = e->stub_uses[i].origin;
    /* Debug messages name the statement, so its checks share a path. */
    uint32_t pos = ctx->debug_mode ? e->stub_uses[i].pos : 0;
    size_t target = SIZE_MAX;
    /* A path that reports values serves its own check only. */
    for (uint32_t j = 0; j < i && !e->stub_uses[i].values; ++j) {
      if (e->stub_uses[j].kind == kind && e->stub_uses[j].origin == origin && !e->stub_uses[j].values &&
          (ctx->debug_mode ? e->stub_uses[j].pos : 0) == pos) {
        target = e->stub_uses[j].target; break;
      }
    }
    if (target == SIZE_MAX) {
      target = ctx->text.n;
      /* The out-of-line path belongs to its statement's line, for the
         debugger and stack traces. */
      if (pos) { e->last_pos = 0; ssa_debug_position(e, pos); }
      size_t length, at = ssa_check_name(e, origin, pos, &length);
      /* A function without a frame makes one here, so the call finds the
         stack aligned and the frame chain whole. */
      if (e->omit_fp && ctx->a64) { a64_word(ctx, 0xa9bf7bfdu); a64_word(ctx, 0x910003fdu); } /* stp x29, x30, [sp, #-16]!; mov x29, sp */
      else if (e->omit_fp) CODE(0x55, 0x48, 0x89, 0xe5); /* push rbp; mov rbp, rsp */
      if (e->stub_uses[i].values) ssa_report_values(e, e->stub_uses[i].index, e->stub_uses[i].limit);
      isa_string_arguments(ctx, at, (size_t)kind << 24 | (e->stub_uses[i].values ? 0x800000u : 0) | length);
      runtime_call(ctx, RUNTIME_CHECK_FAILED);
      isa_trap(ctx);
    }
    e->stub_uses[i].target = target;
    isa_patch(ctx, e->stub_uses[i].at, target);
  }
  for (uint32_t i = 1; i < n; ++i) {
    uint32_t landing = ssa_landing(e, order[i]);
    if (landing != order[i]) s->blocks[order[i]].at = s->blocks[landing].at;
  }
  /* Jump tables: 32-bit offsets of each target from the table start. */
  for (uint32_t i = 0; i < e->table_count && !s->failed; ++i) {
    if (!ctx->a64 && !ctx->rv64) {
      /* x86-64: entries in read-only data, relative to the anchor. */
      SsaBlock *block = &s->blocks[e->tables[i].block];
      uint32_t entries = s->lists[block->table + 1];
      char *bytes = ssa_temp(s, (size_t)entries * 4 + 1);
      if (!bytes) { ssa_out_of_memory(s); break; }
      for (uint32_t k = 0; k < entries; ++k) {
        int32_t delta = (int32_t)((int64_t)s->blocks[s->lists[block->table + 3 + k]].at - (int64_t)e->tables[i].anchor);
        for (unsigned j = 0; j < 4; ++j) bytes[4 * k + j] = (char)(delta >> (8 * j));
      }
      size_t table = rodata_words(ctx, bytes, (size_t)entries * 4);
      ctx->relocations[e->tables[i].at].r_addend = (int64_t)table - 4;
      continue;
    }
    while (ctx->text.n & 3) byte(ctx, ctx->a64 || ctx->rv64 ? 0 : 0xcc);
    size_t table = ctx->text.n, at = e->tables[i].at;
    SsaBlock *block = &s->blocks[e->tables[i].block];
    uint32_t entries = s->lists[block->table + 1];
    for (uint32_t k = 0; k < entries; ++k) word(ctx, (uint32_t)(s->blocks[s->lists[block->table + 3 + k]].at - table));
    if (ctx->rv64) {
      int64_t delta = (int64_t)table - (int64_t)at;
      uint32_t high = (uint32_t)((delta + 2048) >> 12), low = (uint32_t)delta & 4095;
      patch_word(ctx, at, high << 12 | R_S2 << 7 | 0x17);
      patch_word(ctx, at + 4, low << 20 | R_S2 << 15 | R_S2 << 7 | 0x13);
    } else if (ctx->a64) {
      uint32_t delta = (uint32_t)(table - at);
      patch_word(ctx, at, 0x10000000u | (delta & 3) << 29 | (delta >> 2 & 0x7ffff) << 5 | A_S2);
    } else patch_word(ctx, at, (uint32_t)(table - (at + 4)));
  }
  for (uint32_t i = 0; i < e->jump_count; ++i) {
    size_t at = e->jumps[i].at, target = s->blocks[e->jumps[i].block].at;
    if (target == SIZE_MAX) { ctx->text.failed = true; continue; }
    if (e->jumps[i].short_branch && ctx->rv64) { rvs_patch_near(ctx, at, target); continue; }
    if (e->jumps[i].short_branch && ctx->a64) {
      int64_t delta = ((int64_t)target - (int64_t)at) / 4;
      if (delta >= (1 << 18) || delta < -(1 << 18)) { ctx->text.failed = true; continue; }
      patch_word(ctx, at, (uint32_t)ctx->text.data[at] | (uint32_t)ctx->text.data[at + 1] << 8 |
                          (uint32_t)ctx->text.data[at + 2] << 16 | (uint32_t)ctx->text.data[at + 3] << 24 |
                          ((uint32_t)delta & 0x7ffff) << 5);
      continue;
    }
    if (e->jumps[i].short_branch) {
      int64_t delta = (int64_t)target - (int64_t)(at + 1);
      if (delta < -128 || delta > 127) { ctx->text.failed = true; continue; }
      ctx->text.data[at] = (unsigned char)(int8_t)delta;
      continue;
    }
    isa_patch(ctx, at, target);
  }
  for (uint32_t q = 0; q < a->split_count; ++q) s->values[a->splits[q].value].reg = -1;
  /* Cached values are spilled outside their loops; the next emission pass
     sets their registers again block by block. */
  for (uint32_t c = 0; c < a->cache_count; ++c) {
    s->values[a->caches[c].value].reg = -1;
    if (a->caches[c].evicted != UINT32_MAX) {
      s->values[a->caches[c].evicted].reg = a->caches[c].reg;
      s->values[a->caches[c].evicted].slot = -1;
    }
  }
  return !ctx->text.failed && !ctx->rodata.failed && !ctx->relocation_failed && !s->failed;
}
#undef SSA_NEXT

/* Paired-register, frame-slot lowering; never enters the native allocator. */
#include "ssa_32.inc"

/* ---- Entry point ---- */

static bool ssa_enabled(BackendContext *ctx, const DynSource *source) {
  const DynOptimization *policy = source->context.optimization;
  /* Debug and debug-info builds use SSA on the 64-bit targets; the paired
     32-bit lowering has no line rows yet. */
  if ((ctx->debug_mode || ctx->dwarf) && (ctx->rv32 || ctx->t32)) return false;
  if (policy && policy->level == 1) return false;
  static _Atomic(const char *) env_slot = dyn_env_unread;
  const char *disabled = dyn_env_once(&env_slot, "DYN_NO_SSA");
  return !disabled || !*disabled || !strcmp(disabled, "0");
}
/* SSA work before emission: construction, optimization and register
   allocation. It reads the context but writes only the function's own state,
   except for string literals: with defer_literals they become placeholder
   symbols, interned in encounter order by ssa_finish. Preparation can then
   run on worker threads while emission stays serial, in function order. */
typedef struct SsaPrepared {
  Ssa s;
  SsaAlloc alloc;
  uint32_t *order, n;
  bool ready;          /* allocated (or paired-target lowered) and emittable */
  bool used;           /* consumed by ssa_function */
  double build_ms, optimize_ms, allocate_ms;
  struct SsaEmitted *emitted; /* emitted by a worker into its shard */
} SsaPrepared;
/* DYN_SKIP=hoist,fold turns those optional SSA passes off, and with them
   the IR optimizer's "inline" and "propagate". tools/bisect-passes.py uses
   it to find the pass behind a release build that differs from debug. */
static bool ssa_pass_on(const char *name) {
  return dyn_optimization_pass_on(name);
}
/* Coalesce single-predecessor SB_PLAIN chains (such as diamonds flattened by
   ssa_selects) into one block so check coalescing and CMP/SELECT fusion see
   the whole straight-line sequence together. */
static bool ssa_merge_plain(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t a = order[i];
    for (;;) {
      SsaBlock *ab = &s->blocks[a];
      if (ab->kind != SB_PLAIN || ab->succ[0] >= s->block_count || ab->succ[0] == a) break;
      uint32_t b = ab->succ[0];
      SsaBlock *bb = &s->blocks[b];
      if (bb->preds.count != 1 || bb->preds.items[0] != a) break;
      bool has_phi = false;
      for (uint32_t k = 0; k < bb->values.count; ++k) {
        SsaValue *v = &s->values[bb->values.items[k]];
        if (v->op == SO_PHI) { has_phi = true; break; }
      }
      if (has_phi) break;
      for (uint32_t k = 0; k < bb->values.count && !s->failed; ++k) {
        uint32_t id = bb->values.items[k];
        s->values[id].block = a;
        ssa_push(s, &ab->values, id);
      }
      if (s->failed) return false;
      ab = &s->blocks[a];
      bb = &s->blocks[b];
      ab->kind = bb->kind;
      ab->control = bb->control;
      ab->control2 = bb->control2;
      ab->control3 = bb->control3;
      ab->control4 = bb->control4;
      ab->succ[0] = bb->succ[0];
      ab->succ[1] = bb->succ[1];
      ab->table = bb->table;
      uint32_t sc = ssa_successors(s, ab);
      for (uint32_t si = 0; si < sc; ++si) {
        uint32_t succ = ssa_successor(s, ab, si);
        if (succ >= s->block_count) continue;
        SsaBlock *sb = &s->blocks[succ];
        for (uint32_t p = 0; p < sb->preds.count; ++p)
          if (sb->preds.items[p] == b) sb->preds.items[p] = a;
      }
      bb->values.count = 0;
      bb->preds.count = 0;
      bb->kind = SB_EXIT;
      bb->succ[0] = bb->succ[1] = UINT32_MAX;
      changed = true;
    }
  }
  return changed;
}
static void ssa_prepare(SsaPrepared *p, BackendContext *ctx, const DynSource *source, const DynIrProgram *ir,
                        const DynIrFunction *f, bool defer_literals, SsaPool *pool) {
  p->s = (Ssa){.ctx = ctx, .ir = ir, .f = f, .current = UINT32_MAX, .defer_literals = defer_literals, .pool = pool};
  p->alloc = (SsaAlloc){.s = &p->s};
  p->order = NULL; p->n = 0; p->ready = false; p->used = false; p->emitted = NULL;
  p->build_ms = p->optimize_ms = p->allocate_ms = 0;
  Ssa *s = &p->s;
  uint32_t *order = NULL, n = 0;
  struct timespec phase = dyn_timing_start(&source->context);
  SsaMark base = ssa_mark(s);
  ssa_build(s);
  p->build_ms += backend_timing(&source->context, &phase);
  /* Construction state, in the scratch arena; a prepared function may wait a
     while for emission. */
  ssa_rewind(s, base);
  s->defs = NULL; s->pending = NULL; s->captures = NULL;
  s->def_capacity = s->def_count = s->pending_count = s->pending_capacity = 0;
  s->capture_count = s->capture_capacity = 0;
  if (s->unsupported && ctx->optimization_remarks && !(ctx->rv32 || ctx->t32))
    fprintf(stderr, "remark: %s: tree emitter (SSA stopped at ssa.inc:%u)\n", f->name, s->reason);
  if (s->unsupported || s->failed) goto done;
  if ((ctx->rv32 || ctx->t32) && !ssa32_boundary(s, false)) goto done;
  ssa_resolve_all(s);
  /* Up to six rounds of five passes. A pass that reported no change and saw
     no change from the others since would report none again, so the rounds
     stop once five passes in a row are quiet, and the last round runs only
     the passes before the final change. */
  enum { SSA_PASSES = 5, SSA_ROUNDS = 6 };
  /* Debug builds keep the program as written: no optimizing passes, so
     every statement keeps its code for stepping and breakpoints. */
  if (ctx->debug_mode) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
    ssa_split_edges(s);
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    for (unsigned i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      for (uint32_t k = 0; k < block->values.count; ++k) s->values[block->values.items[k]].block = order[i];
    }
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
    goto allocate;
  }
  /* Jump tables on a phi with constant arms thread before the rounds, so
     CSE and the prover see the arms with the paths that reach them. */
  bool switches = false;
  for (uint32_t i = 0; i < s->block_count && !switches; ++i) switches = s->blocks[i].kind == SB_SWITCH;
  if (switches && ssa_pass_on("thread_switches")) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    bool threaded = false;
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      if (s->blocks[order[i]].kind == SB_SWITCH && ssa_thread_switch(s, order[i])) threaded = true;
    }
    if (threaded) ssa_resolve_all(s);
  }
  unsigned quiet = 0;
  for (unsigned step = 0; step < SSA_PASSES * SSA_ROUNDS && quiet < SSA_PASSES && !s->failed; ++step) {
    unsigned pass = step % SSA_PASSES;
    ssa_rewind(s, base);
    if (pass == 0) {
      order = ssa_order(s, &n);
      if (!order) goto done;
      ssa_dominators(s, order, n);
    }
    bool changed = false;
    switch (pass) {
    case 0: changed = ssa_pass_on("forward") && ssa_forward(s, order, n); break;
    case 1: changed = ssa_pass_on("fold") && ssa_fold(s, order, n); break;
    case 2: changed = ssa_pass_on("cse") && ssa_cse(s, order, n); break;
    case 3: changed = ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n); break;
    default: changed = ssa_pass_on("prove") && ssa_prove(s, order, n); break;
    }
    /* A pass that changed nothing left every operand resolved. */
    if (changed && pass != 4) ssa_resolve_all(s);
    quiet = changed ? 0 : quiet + 1;
  }
  order = ssa_order(s, &n);
  if (!order || s->failed) goto done;
  if (ssa_pass_on("small_copies") && ssa_small_copies(s, order, n)) {
    /* The bytes a literal holds fold, and loads after the stores reuse. */
    ssa_dominators(s, order, n);
    if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
  }
  if (ssa_pass_on("accumulate") && ssa_accumulate(s, order, n)) {
    ssa_resolve_all(s);
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
    if (ssa_pass_on("self_inline") && ssa_self_inline(s, order, n)) {
      ssa_resolve_all(s);
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
      ssa_dominators(s, order, n);
    }
  }
  for (unsigned i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) s->values[block->values.items[k]].block = order[i];
  }
  if (ssa_pass_on("jam") && ssa_jam(s, order, n)) ssa_resolve_all(s);
  ssa_divisions(s, order, n);
  ssa_resolve_all(s);
  ssa_mark_cold(s, order, n);
  if (ssa_pass_on("hoist") && ssa_hoist(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    /* Hoisted copies of one computation meet in the same preheader. */
    ssa_dominators(s, order, n);
    ssa_cse(s, order, n);
    ssa_resolve_all(s);
  }
  if (ssa_zero_loops(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
  }
  if (ssa_pass_on("unswitch") && ssa_unswitch(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    /* The copy's untaken side is unreachable now; a phi that lost its
       other edges is the value on the one left. */
    for (unsigned i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->preds.count != 1) continue;
      for (uint32_t k = 0; k < block->values.count; ++k) {
        uint32_t id = block->values.items[k];
        if (s->values[id].op != SO_PHI) break;
        ssa_replace(s, id, (int32_t)s->lists[s->values[id].list]);
      }
    }
    ssa_resolve_all(s);
    ssa_dominators(s, order, n);
    for (unsigned i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      for (uint32_t k = 0; k < block->values.count; ++k) s->values[block->values.items[k]].block = order[i];
    }
  }
  if (ssa_pass_on("strength") && ssa_strength(s, order, n)) ssa_resolve_all(s);
  if (ssa_pass_on("thread_conditions")) {
    bool threaded = false;
    for (unsigned tr = 0; tr < 4 && !s->failed; ++tr) {
      if (!ssa_thread_conditions(s, order, n)) break;
      threaded = true;
      ssa_resolve_all(s);
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
    }
    if (threaded) {
      ssa_dominators(s, order, n);
    if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    if (ssa_pass_on("prove") && ssa_prove(s, order, n)) {
      ssa_resolve_all(s);
      if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
      ssa_dominators(s, order, n);
    }
    /* Threading disconnects inlined cold error returns from loop latches,
       exposing TBAA-invariant loads and checks that couldn't hoist earlier. */
    ssa_mark_cold(s, order, n);
    if (ssa_pass_on("hoist") && ssa_hoist(s, order, n)) {
      ssa_resolve_all(s);
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
      ssa_dominators(s, order, n);
      ssa_cse(s, order, n);
      ssa_resolve_all(s);
      if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
      if (ssa_pass_on("prove") && ssa_prove(s, order, n)) {
        ssa_resolve_all(s);
        if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
        order = ssa_order(s, &n);
        if (!order || s->failed) goto done;
        ssa_dominators(s, order, n);
      }
    }
    if (ssa_pass_on("forward") && ssa_forward(s, order, n)) ssa_resolve_all(s);
    if (ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n)) ssa_resolve_all(s);
    }
  }
  if (ssa_split_bool_branches(s)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
  }
  if (ssa_pass_on("selects") && ssa_selects(s, order, n)) {
    ssa_resolve_all(s);
    if (ssa_pass_on("merge_plain") && ssa_merge_plain(s, order, n)) {
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
      bool collapsed = false;
      for (uint32_t i = 0; i < n; ++i) {
        SsaBlock *block = &s->blocks[order[i]];
        if (block->preds.count != 1) continue;
        for (uint32_t k = 0; k < block->values.count; ++k) {
          uint32_t id = block->values.items[k];
          if (s->values[id].op != SO_PHI || s->values[id].count != 1) continue;
          ssa_replace(s, id, (int32_t)s->lists[s->values[id].list]);
          collapsed = true;
        }
      }
      if (collapsed) ssa_resolve_all(s);
      ssa_dominators(s, order, n);
    }
  }
  if (ssa_coalesce_checks(s, order, n)) ssa_resolve_all(s);
  if (s->failed) goto done;
  ssa_split_edges(s);
  order = ssa_order(s, &n);
  if (!order || s->failed) goto done;
  /* AArch64 addressing makes element addresses values of their own. */
  ssa_addressing(s, order, n);
  ssa_dead_zeromem(s, order, n);
  ssa_dce(s, order, n);
  if (ssa_pass_on("promote_simd") && ssa_promote_simd(s, order, n)) {
    ssa_resolve_all(s);
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
  }
  /* After dce: dead frame stores no longer stand between load and use. */
  if (!ctx->rv32 && !ctx->t32 && ssa_pass_on("float_loads") && ssa_float_loads(s, order, n)) {
    ssa_resolve_all(s);
    ssa_dce(s, order, n);
  }
  if (ctx->rv32 || ctx->t32) {
    p->optimize_ms += backend_timing(&source->context, &phase);
    p->ready = true;
    goto done;
  }
  if (ssa_pass_on("vloops") && ssa_vloops(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dce(s, order, n);
  }
allocate:
  if (ctx->vectorize && !ctx->rv64 && ssa_pass_on("pairs") && ssa_pairs(s, order, n)) {
    ssa_resolve_all(s);
    /* Two trees may load the same pair. */
    if (ssa_reuse_loads(s, order, n)) ssa_resolve_all(s);
    ssa_dce(s, order, n);
  }
  bool combined = false;
  if (ssa_pass_on("combine_loads")) combined |= ssa_combine_loads(s, order, n);
  if (ssa_pass_on("combine_stores")) combined |= ssa_combine_stores(s, order, n);
  if (combined) ssa_fold_combined_addresses(s, order, n);
  if (!ctx->rv64 && !ctx->rv32 && !ctx->t32) {
    if (ssa_pass_on("narrow32")) ssa_narrow32(s, order, n);
    if (ssa_pass_on("rotate64")) ssa_rotate64(s, order, n);
    if (ssa_pass_on("late_lea")) ssa_late_lea(s, order, n);
  }
  ssa_drop_extensions(s, order, n);
  ssa_fuse(s, order, n);
  ssa_loop_depths(s, order, n);
  /* Split edges have no dominators yet; profile coldness follows them. */
  for (uint32_t i = 0; i < n; ++i)
    if (s->blocks[order[i]].profile_cold) {
      ssa_dominators(s, order, n);
      break;
    }
  ssa_mark_cold(s, order, n);
  p->optimize_ms += backend_timing(&source->context, &phase);
  p->alloc.order = order; p->alloc.n = n;
  ssa_rewind(s, base);
  if (!ssa_intervals(&p->alloc) || s->failed) goto done;
  ssa_hints(&p->alloc);
  if (!ssa_allocate(&p->alloc) || s->failed) goto done;
  ssa_cache_loops(&p->alloc);
  if (s->failed) goto done;
  ssa_local_splits(&p->alloc);
  if (s->failed) goto done;
  p->allocate_ms += backend_timing(&source->context, &phase);
  p->ready = true;
done:
  ssa_rewind(s, base);
  /* A worker's pool stays with the worker; the emitting thread frees the
     rest of the function to the heap. */
  if (defer_literals) s->pool = NULL;
  p->order = order; p->n = n;
}
static void ssa_prepared_free(SsaPrepared *p) {
  ssa_free(&p->s);
  p->order = NULL; p->alloc.block_start = p->alloc.block_end = NULL; p->alloc.clobbers = NULL; p->alloc.saves = NULL; p->alloc.save_count = 0;
  p->alloc.caches = NULL; p->alloc.cache_member = NULL; p->alloc.cache_count = 0;
  p->alloc.splits = NULL; p->alloc.split_count = 0;
  p->s.literal_uses = NULL;
}
/* Interns deferred literals exactly as ssa_build would have, then gives
   their placeholder symbols the real section offsets. */
static bool ssa_finish_literals(Ssa *s) {
  if (!s->defer_literals) return true;
  BackendContext *ctx = s->ctx;
  for (uint32_t i = 0; i < s->literal_use_count; ++i) {
    const DynIrString *string = &s->ir->strings[s->literal_uses[i]];
    literal(ctx, (const char *)string->data, string->length);
    if (ctx->rodata.failed) return false;
  }
  for (uint32_t i = 0; i < s->value_count; ++i) {
    SsaValue *v = &s->values[i];
    if (v->op != SO_SYMBOL || v->aux != SSA_PENDING_LITERAL) continue;
    const DynIrString *string = &s->ir->strings[v->c];
    size_t at = literal(ctx, (const char *)string->data, string->length);
    if (ctx->rodata.failed) return false;
    /* In a shard the piece is a symbol of its own: offsets do not fit c. */
    if (ctx->shard) { v->aux = SHARD_LITERAL_SYMBOL + ctx->shard->piece_count - 1; v->c = 0; continue; }
    v->aux = 1;
    v->c = (int32_t)at;
  }
  return true;
}
/* x86-64: the boundary each loop header starts on. A header is a block a
   later block in the layout branches back to. An innermost loop, with no
   other header between its header and its last back edge in the layout,
   starts on 32 bytes, so a loop body up to 32 bytes sits in one fetch
   block and up to 64 in one line wherever earlier code ends (a 16-byte
   shift of a formatting loop cost it 10%); outer loops start on 16. With
   --profile-use, a loop whose back edges never ran in training (cold) gets
   no padding. NULL when nothing is aligned. */
static uint8_t *ssa_loop_alignment(const BackendContext *ctx, Ssa *s, const uint32_t *order, uint32_t n) {
  if (ctx->a64 || ctx->rv64 || ctx->rv32 || ctx->t32 || !n) return NULL;
  uint8_t *align = ssa_keep_zero(s, s->block_count + 1);
  SsaMark mark = ssa_mark(s);
  uint32_t *position = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  uint32_t *last = ssa_temp(s, (n + 1) * sizeof(uint32_t));
  if (!align || !position || !last) { ssa_rewind(s, mark); return NULL; }
  for (uint32_t i = 0; i < n; ++i) position[order[i]] = i;
  bool any = false;
  for (uint32_t i = 0; i < n; ++i) {
    const SsaBlock *block = &s->blocks[order[i]];
    last[i] = UINT32_MAX;
    bool hot = false;
    for (uint32_t p = 0; p < block->preds.count; ++p) {
      const SsaBlock *from = &s->blocks[block->preds.items[p]];
      if (from->order < block->order) continue;
      if (last[i] == UINT32_MAX || position[block->preds.items[p]] > last[i]) last[i] = position[block->preds.items[p]];
      if (!from->cold) hot = true;
    }
    if (last[i] == UINT32_MAX) continue;
    if (hot) { align[order[i]] = SSA_LOOP_HEADER_ALIGN; any = true; }
  }
  bool promote = !ctx->debug_mode && !ctx->dwarf && !ctx->trace_table;
  for (uint32_t i = 0; i < n && any && promote; ++i) {
    if (align[order[i]] != SSA_LOOP_HEADER_ALIGN || last[i] < i) continue;
    bool inner = true;
    for (uint32_t j = i + 1; j <= last[i] && j < n && inner; ++j) inner = last[j] == UINT32_MAX;
    if (inner) align[order[i]] = SSA_LOOP_INNER_ALIGN;
  }
  ssa_rewind(s, mark);
  return any ? align : NULL;
}
/* x86-64 release builds start a function with a loop on a 64-byte boundary,
   a whole fetch line, so its loops sit at the same place in their lines
   whatever the linker put before it (and match in a worker shard and the final
   object). */
static bool ssa_aligned_entry(const BackendContext *ctx, const uint8_t *header_align) {
  return header_align && !ctx->debug_mode && !ctx->dwarf && !ctx->trace_table;
}
/* A worker's DWARF for one function, kept in its shard for the driver. */
static bool ssa_shard_dwarf(SsaShard *shard, const SsaEmit *emit) {
  if (emit->row_count > shard->row_capacity) {
    void *grown = realloc(shard->rows, emit->row_count * sizeof(*shard->rows));
    if (!grown) return false;
    shard->rows = grown; shard->row_capacity = emit->row_count;
  }
  if (emit->epilogue_count > shard->epilogue_capacity) {
    void *grown = realloc(shard->epilogues, emit->epilogue_count * sizeof(*shard->epilogues));
    if (!grown) return false;
    shard->epilogues = grown; shard->epilogue_capacity = emit->epilogue_count;
  }
  shard->prologue_pc = (uint32_t)emit->prologue_pc;
  for (uint32_t i = 0; i < emit->row_count; ++i)
    shard->rows[i] = (struct SsaShardRow){(uint32_t)emit->rows[i].pc, emit->rows[i].line, emit->rows[i].column,
                                          emit->rows[i].prologue_end, emit->rows[i].path};
  for (uint32_t i = 0; i < emit->epilogue_count; ++i) shard->epilogues[i] = (uint32_t)emit->epilogues[i];
  shard->row_count = emit->row_count;
  shard->epilogue_count = emit->epilogue_count;
  return true;
}
/* Emits a prepared function into ctx (the driver's, or a worker's shard)
   and releases its SSA. */
static int ssa_emit_prepared(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, const DynIrFunction *f,
                             SsaPrepared *p) {
  (void)ir;
  size_t text = ctx->text.n, relocations = ctx->relocation_count, rodata = ctx->rodata.n;
  unsigned unwind_frames = ctx->unwind_frame_count, arm_epilogues = ctx->arm_epilogue_count;
  uint32_t pieces = ctx->shard ? ctx->shard->piece_count : 0;
  size_t piece_bytes = ctx->shard ? ctx->shard->byte_count : 0;
  /* RISC-V pc-relative pairs name their auipc by anchor symbols, which a
     repeated or abandoned emission must not leave behind. */
  unsigned anchors = ctx->rv_anchor_count;
  ctx->ssa_build_ms += p->build_ms;
  ctx->ssa_optimize_ms += p->optimize_ms;
  ctx->ssa_allocate_ms += p->allocate_ms;
  Ssa *s = &p->s;
  SsaAlloc *alloc = &p->alloc;
  SsaEmit emit = {.alloc = alloc, .s = s, .ctx = ctx};
  uint32_t *order = p->order, n = p->n;
  p->order = NULL;
  int result = SSA_UNSUPPORTED;
  struct timespec phase = dyn_timing_start(&source->context);
  if (!ssa_finish_literals(s)) ssa_out_of_memory(s);
  if (!p->ready || s->failed) goto done;
  if (ctx->rv32 || ctx->t32) {
    result = ssa32_function(s, order, n);
    ctx->ssa_emit_ms += backend_timing(&source->context, &phase);
    goto done;
  }
  /* Emit blocks that can only end in a failure exit after all others, so
     each passing check falls through instead of jumping over cold code. */
  uint32_t *layout = ssa_cold_layout(s, order, n);
  if (!layout) goto done;
  order = layout;
  emit.header_align = ssa_loop_alignment(ctx, s, order, n);
  if (ssa_aligned_entry(ctx, emit.header_align)) {
    ctx->text_aligned_64 = true;
    if (ctx->shard) ctx->shard->aligned_entry = true;
    while (ctx->text.n & (SSA_LOOP_ENTRY_ALIGN - 1)) { byte(ctx, 0xcc); ++ctx->ssa_entry_pad; }
  }
  /* Measure, then emit again with short branches. */
  emit.start = ctx->text.n;
  size_t built_rodata = ctx->rodata.n;
  uint32_t built_pieces = ctx->shard ? ctx->shard->piece_count : 0;
  size_t built_piece_bytes = ctx->shard ? ctx->shard->byte_count : 0;
  bool measured = ssa_emit_function(&emit, order, n);
  /* Debug builds favor compile time: one emission, with long branches. */
  if (measured && !ctx->debug_mode) {
    emit.measured_blocks = ssa_keep(s, s->block_count * sizeof(size_t));
    emit.measured_jumps = ssa_keep(s, (emit.jump_count + 1) * sizeof(size_t));
    if (emit.measured_blocks && emit.measured_jumps) {
      for (uint32_t i = 0; i < n; ++i) emit.measured_blocks[order[i]] = s->blocks[order[i]].at;
      for (uint32_t i = 0; i < emit.jump_count; ++i) emit.measured_jumps[i] = emit.jumps[i].at;
      emit.measured_jump_count = emit.jump_count;
      ctx->text.n = emit.start; ctx->relocation_count = relocations; ctx->rodata.n = built_rodata;
      ctx->unwind_frame_count = unwind_frames; ctx->arm_epilogue_count = arm_epilogues; ctx->rv_anchor_count = anchors;
      if (ctx->shard) { ctx->shard->piece_count = built_pieces; ctx->shard->byte_count = built_piece_bytes; }
      emit.jump_count = emit.stub_use_count = emit.table_count = 0;
      measured = ssa_emit_function(&emit, order, n);
    }
  }
  ctx->ssa_emit_ms += backend_timing(&source->context, &phase);
  if (measured && ctx->dwarf) {
    /* Rows come in emission order, so their addresses only grow. */
    if (ctx->shard) measured = ssa_shard_dwarf(ctx->shard, &emit);
    else {
      measured = backend_dwarf_prologue(ctx->dwarf, emit.prologue_pc);
      for (uint32_t i = 0; i < emit.row_count && measured; ++i)
        measured = backend_dwarf_line(ctx->dwarf, emit.rows[i].pc, emit.rows[i].path, emit.rows[i].line,
                                      emit.rows[i].column, emit.rows[i].prologue_end);
      for (uint32_t i = 0; i < emit.epilogue_count && measured; ++i)
        measured = backend_dwarf_epilogue(ctx->dwarf, emit.epilogues[i]);
    }
    /* Locals in frame memory are where the debugger finds them; others
       (offset 0) have no fixed location and get no variable record. */
    for (uint32_t i = 0; i < f->local_count && i < ctx->local_capacity && measured; ++i) {
      ctx->local_offsets[i] = s->memory_local[i] && s->alias[i] < 0 ? s->local_offset[i] : 0;
      ctx->local_scope_begin[i] = ctx->local_scope_end[i] = 0;
      if (!s->scope_low || !s->scope_low[i]) continue;
      /* The scope's code: from its first statement row to the first later
         row outside it. Debug code keeps statements in source order; the
         out-of-line failure paths of checked operations come after the
         function's other code and stay outside, so sibling scopes, such as
         an if and its else, never overlap. */
      uint32_t low = s->scope_low[i], high = s->scope_high[i];
      size_t begin = SIZE_MAX, end = ctx->text.n;
      for (uint32_t r = 0; r < emit.row_count; ++r) {
        uint32_t pos = emit.rows[r].pos;
        if (pos < low || pos > high) continue;
        if (emit.rows[r].pc < begin) begin = emit.rows[r].pc;
      }
      if (begin == SIZE_MAX) { ctx->local_scope_begin[i] = ctx->local_scope_end[i] = ctx->text.n; continue; }
      for (uint32_t r = 0; r < emit.row_count; ++r) {
        uint32_t pos = emit.rows[r].pos;
        if (emit.rows[r].pc > begin && emit.rows[r].pc < end && (pos < low || pos > high)) end = emit.rows[r].pc;
      }
      ctx->local_scope_begin[i] = begin;
      ctx->local_scope_end[i] = end;
    }
    if (!measured) ctx->text.failed = true;
  }
  if (measured && ctx->trace_table) {
    /* Stack trace rows: the function's own line from its first byte, then
       each statement's. */
    const char *path; unsigned line = 0, column;
    if (ctx->debug_locations) dyn_location_get(ctx->debug_locations, ctx->debug_source, f->source_offset, &path, &line, &column);
    ctx->trace_row_count = ctx->trace_row_mark;
    measured = trace_row(ctx, text, line);
    for (uint32_t i = 0; i < emit.row_count && measured; ++i) measured = trace_row(ctx, emit.rows[i].pc, emit.rows[i].line);
    if (!measured) ctx->text.failed = true;
  }
  if (measured) {
    result = SSA_EMITTED;
  } else {
    /* Roll back; the tree emitter takes the function instead. */
    ctx->text.n = text; ctx->relocation_count = relocations; ctx->rodata.n = rodata;
    ctx->unwind_frame_count = unwind_frames; ctx->arm_epilogue_count = arm_epilogues; ctx->rv_anchor_count = anchors;
    ctx->text.failed = ctx->rodata.failed = ctx->relocation_failed = false;
    ctx->ssa_entry_pad = 0;
    if (ctx->shard) { ctx->shard->piece_count = pieces; ctx->shard->byte_count = piece_bytes; ctx->shard->aligned_entry = false; }
  }
  if (result == SSA_EMITTED && source->context.optimization && source->context.optimization->remarks)
    fprintf(stderr, "remark: %s: SSA code generation, %u spill slots, %u loop-cached values\n", f->name, alloc->spill_slots, alloc->cache_count);
done:
  /* Memory ran out: the object fails, as the tree emitter's would. */
  if (s->out_of_memory) result = SSA_FAILED;
  /* Paired-target preflight emits no instructions. Keep any literals interned
     during SSA construction, just as on the normal build-time fallback path. */
  if ((ctx->rv32 || ctx->t32) && result == SSA_UNSUPPORTED && ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: tree emitter (paired SSA boundary)\n", f->name);
  ssa_prepared_free(p);
  return result;
}
/* A function a worker emitted into its shard, copied out for the driver. */
typedef struct SsaEmitted {
  int result;
  bool retry;          /* no memory for the copy once the SSA was released: prepare again */
  bool aligned_entry;
  unsigned char *text; size_t text_length;
  Elf64_Rela *relocations; size_t relocation_count;
  SsaShard pieces;
  uint32_t *anchors; unsigned anchor_count;
  uint32_t (*unwind_frames)[4]; unsigned unwind_frame_count;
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
/* The record and its arrays are one allocation. */
static void ssa_emitted_free(SsaEmitted *m) { if (m && !m->retry) free(m); }
/* Copies count items into the record's block at *at, 8-byte aligned. */
static void *ssa_copy_out(char *block, size_t *at, const void *from, size_t count, size_t size) {
  if (!count) return NULL;
  void *copy = block + *at;
  memcpy(copy, from, count * size);
  *at += (count * size + 7) & ~(size_t)7;
  return copy;
}
/* Worker side: emits p into the worker's shard and keeps the result for
   the driver. */
static void ssa_shard_emit(BackendContext *shard, const DynSource *source, const DynIrProgram *ir, const DynIrFunction *f,
                          SsaPrepared *p, SsaPool *pool) {
  shard->text.n = shard->rodata.n = 0; shard->text.failed = shard->rodata.failed = false;
  shard->relocation_count = 0; shard->relocation_failed = false;
  shard->shard->piece_count = 0; shard->shard->byte_count = 0; shard->shard->aligned_entry = false;
  shard->rv_anchor_count = shard->unwind_frame_count = shard->arm_epilogue_count = 0;
  shard->ssa_entry_pad = 0;
  shard->trace_row_count = shard->trace_row_mark = 0;
  shard->shard->row_count = shard->shard->epilogue_count = 0;
  shard->ssa_build_ms = shard->ssa_optimize_ms = shard->ssa_allocate_ms = shard->ssa_emit_ms = 0;
  p->s.ctx = shard;
  /* Emission runs on this worker too, so its chunks come from and return to the worker's pool. */
  p->s.pool = pool;
  p->used = true;
  int result = ssa_emit_prepared(shard, source, ir, f, p);
  bool emitted = result == SSA_EMITTED;
  SsaShard *pieces = shard->shard;
  bool dwarf = emitted && shard->dwarf;
  uint32_t locals = f->local_count < shard->local_capacity ? f->local_count : (uint32_t)shard->local_capacity;
  size_t sizes[] = {emitted ? shard->text.n : 0, emitted ? shard->relocation_count * sizeof(Elf64_Rela) : 0,
                    emitted ? pieces->piece_count * sizeof(*pieces->pieces) : 0, emitted ? pieces->byte_count : 0,
                    emitted ? shard->rv_anchor_count * sizeof(uint32_t) : 0,
                    emitted ? shard->unwind_frame_count * sizeof(shard->unwind_frames[0]) : 0,
                    emitted ? shard->arm_epilogue_count * sizeof(shard->arm_epilogues[0]) : 0,
                    emitted ? shard->trace_row_count * sizeof(*shard->trace_rows) : 0,
                    dwarf ? pieces->row_count * sizeof(*pieces->rows) : 0,
                    dwarf ? pieces->epilogue_count * sizeof(uint32_t) : 0,
                    dwarf ? locals * sizeof(uint32_t) : 0, dwarf ? locals * sizeof(size_t) : 0,
                    dwarf ? locals * sizeof(size_t) : 0};
  size_t total = (sizeof(SsaEmitted) + 7) & ~(size_t)7;
  for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) total += (sizes[i] + 7) & ~(size_t)7;
  char *block = malloc(total);
  SsaEmitted *m = (SsaEmitted *)block;
  if (!m) {
    /* The SSA is gone: the driver prepares the function again. */
    static SsaEmitted retry = {.retry = true};
    p->emitted = &retry;
    return;
  }
  *m = (SsaEmitted){.result = result};
  size_t at = (sizeof(SsaEmitted) + 7) & ~(size_t)7;
  if (emitted) {
    m->aligned_entry = pieces->aligned_entry;
    m->text = ssa_copy_out(block, &at, shard->text.data, m->text_length = shard->text.n, 1);
    m->relocations = ssa_copy_out(block, &at, shard->relocations, m->relocation_count = shard->relocation_count, sizeof(Elf64_Rela));
    m->pieces.pieces = ssa_copy_out(block, &at, pieces->pieces, m->pieces.piece_count = pieces->piece_count, sizeof(*pieces->pieces));
    m->pieces.bytes = ssa_copy_out(block, &at, pieces->bytes, m->pieces.byte_count = pieces->byte_count, 1);
    m->anchors = ssa_copy_out(block, &at, shard->rv_anchors, m->anchor_count = shard->rv_anchor_count, sizeof(uint32_t));
    m->unwind_frames = ssa_copy_out(block, &at, shard->unwind_frames, m->unwind_frame_count = shard->unwind_frame_count,
                                    sizeof(shard->unwind_frames[0]));
    m->arm_epilogues = ssa_copy_out(block, &at, shard->arm_epilogues, m->arm_epilogue_count = shard->arm_epilogue_count,
                                    sizeof(shard->arm_epilogues[0]));
    m->trace_rows = ssa_copy_out(block, &at, shard->trace_rows, m->trace_row_count = shard->trace_row_count,
                                 sizeof(*shard->trace_rows));
  }
  if (dwarf) {
    m->dwarf = true;
    m->prologue_pc = pieces->prologue_pc;
    m->dwarf_rows = ssa_copy_out(block, &at, pieces->rows, m->dwarf_row_count = pieces->row_count, sizeof(*pieces->rows));
    m->epilogues = ssa_copy_out(block, &at, pieces->epilogues, m->epilogue_count = pieces->epilogue_count, sizeof(uint32_t));
    m->local_count = locals;
    m->local_offsets = ssa_copy_out(block, &at, shard->local_offsets, locals, sizeof(uint32_t));
    m->scope_begin = ssa_copy_out(block, &at, shard->local_scope_begin, locals, sizeof(size_t));
    m->scope_end = ssa_copy_out(block, &at, shard->local_scope_end, locals, sizeof(size_t));
  }
  m->build_ms = shard->ssa_build_ms; m->optimize_ms = shard->ssa_optimize_ms;
  m->allocate_ms = shard->ssa_allocate_ms; m->emit_ms = shard->ssa_emit_ms;
  p->emitted = m;
}
/* Driver side: places a shard's function at the end of the text, as if the
   driver had emitted it there. */
static int ssa_shard_merge(BackendContext *ctx, const SsaEmitted *m) {
  ctx->ssa_build_ms += m->build_ms; ctx->ssa_optimize_ms += m->optimize_ms;
  ctx->ssa_allocate_ms += m->allocate_ms; ctx->ssa_emit_ms += m->emit_ms;
  if (m->result != SSA_EMITTED) return m->result;
  if (m->aligned_entry) {
    ctx->text_aligned_64 = true;
    while (ctx->text.n & (SSA_LOOP_ENTRY_ALIGN - 1)) { byte(ctx, 0xcc); ++ctx->ssa_entry_pad; }
  }
  size_t base = ctx->text.n;
  if (!reserve(&ctx->text, base + m->text_length)) return SSA_FAILED;
  if (m->text_length) memcpy(ctx->text.data + base, m->text, m->text_length);
  ctx->text.n = base + m->text_length;
  /* Read-only data in the order the shard stored it. */
  size_t *offsets = m->pieces.piece_count ? malloc(m->pieces.piece_count * sizeof(size_t)) : NULL;
  if (m->pieces.piece_count && !offsets) return SSA_FAILED;
  for (uint32_t i = 0; i < m->pieces.piece_count; ++i) {
    const struct SsaShardPiece *piece = &m->pieces.pieces[i];
    const char *bytes = m->pieces.bytes + piece->at;
    if (!piece->raw) { offsets[i] = literal(ctx, bytes, piece->length); continue; }
    static const char zeros[16] = {0};
    if (ctx->rodata.n % piece->align) literal_store(ctx, zeros, piece->align - ctx->rodata.n % piece->align);
    offsets[i] = literal_store(ctx, bytes, piece->length);
  }
  unsigned anchor_base = ctx->rv_anchor_count, frame_base = ctx->unwind_frame_count;
  for (size_t i = 0; i < m->relocation_count && !ctx->relocation_failed; ++i) {
    Elf64_Rela r = m->relocations[i];
    unsigned symbol = (unsigned)ELF64_R_SYM(r.r_info), type = (unsigned)ELF64_R_TYPE(r.r_info);
    if (symbol & 0x80000000u) symbol = 0x80000000u | ((symbol & 0x7fffffffu) + anchor_base);
    else if (symbol >= SHARD_LITERAL_SYMBOL) {
      r.r_addend += (int64_t)offsets[symbol - SHARD_LITERAL_SYMBOL];
      symbol = 1;
    } else if (symbol >= SHARD_RUNTIME_SYMBOL) {
      unsigned runtime = symbol - SHARD_RUNTIME_SYMBOL;
      if (!ctx->runtime_index[runtime]) ctx->runtime_index[runtime] = (unsigned)(ctx->runtime_base + ctx->runtime_count++);
      symbol = ctx->runtime_index[runtime];
    } else if (symbol == 1 && r.r_addend >= SHARD_TAG / 2) {
      uint32_t piece = (uint32_t)((uint64_t)(r.r_addend - SHARD_TAG + (INT64_C(1) << 31)) >> 32);
      r.r_addend = (int64_t)offsets[piece] + (r.r_addend - shard_tag(piece));
    }
    if (ctx->relocation_count == ctx->relocation_capacity &&
        !grow_relocations(&ctx->relocations, &ctx->relocation_capacity)) { ctx->relocation_failed = true; break; }
    r.r_offset += base;
    r.r_info = ELF64_R_INFO(symbol, type);
    ctx->relocations[ctx->relocation_count++] = r;
  }
  free(offsets);
  if (anchor_base + m->anchor_count > MAX_NODES ||
      frame_base + m->unwind_frame_count > ctx->symbol_capacity ||
      ctx->arm_epilogue_count + m->arm_epilogue_count > 8 * ctx->symbol_capacity)
    return SSA_FAILED;
  for (unsigned i = 0; i < m->anchor_count; ++i) ctx->rv_anchors[ctx->rv_anchor_count++] = m->anchors[i] + (uint32_t)base;
  for (unsigned i = 0; i < m->unwind_frame_count; ++i) {
    uint32_t *frame = ctx->unwind_frames[ctx->unwind_frame_count++];
    memcpy(frame, m->unwind_frames[i], sizeof(m->unwind_frames[i]));
    frame[0] += (uint32_t)base;
  }
  for (unsigned i = 0; i < m->arm_epilogue_count; ++i) {
    uint32_t *epilogue = ctx->arm_epilogues[ctx->arm_epilogue_count++];
    epilogue[0] = m->arm_epilogues[i][0] + frame_base; epilogue[1] = m->arm_epilogues[i][1] + (uint32_t)base;
  }
  if (m->dwarf) {
    bool ok = backend_dwarf_prologue(ctx->dwarf, base + m->prologue_pc);
    for (uint32_t i = 0; i < m->dwarf_row_count && ok; ++i)
      ok = backend_dwarf_line(ctx->dwarf, base + m->dwarf_rows[i].pc, m->dwarf_rows[i].path, m->dwarf_rows[i].line,
                              m->dwarf_rows[i].column, m->dwarf_rows[i].prologue_end);
    for (uint32_t i = 0; i < m->epilogue_count && ok; ++i) ok = backend_dwarf_epilogue(ctx->dwarf, base + m->epilogues[i]);
    if (!ok) return SSA_FAILED;
    for (uint32_t i = 0; i < m->local_count; ++i) {
      bool scoped = m->scope_begin[i] || m->scope_end[i];
      ctx->local_offsets[i] = m->local_offsets[i];
      ctx->local_scope_begin[i] = scoped ? base + m->scope_begin[i] : 0;
      ctx->local_scope_end[i] = scoped ? base + m->scope_end[i] : 0;
    }
  }
  /* The shard made the rows as the driver would have, from its own start:
     only their addresses move. */
  if (m->trace_row_count) {
    ctx->trace_row_count = ctx->trace_row_mark;
    size_t needed = ctx->trace_row_count + m->trace_row_count;
    if (needed > ctx->trace_row_capacity) {
      size_t capacity = ctx->trace_row_capacity ? 2 * ctx->trace_row_capacity : 1024;
      while (capacity < needed) capacity *= 2;
      void *grown = realloc(ctx->trace_rows, capacity * sizeof(*ctx->trace_rows));
      if (!grown) return SSA_FAILED;
      ctx->trace_rows = grown; ctx->trace_row_capacity = capacity;
    }
    for (size_t i = 0; i < m->trace_row_count; ++i)
      ctx->trace_rows[ctx->trace_row_count++] = (struct TraceRow){m->trace_rows[i].pc + (uint32_t)base, m->trace_rows[i].line};
  }
  if (ctx->text.failed || ctx->rodata.failed || ctx->relocation_failed) return SSA_FAILED;
  return SSA_EMITTED;
}
static SsaEmitted *ssa_pipeline_emitted(BackendContext *ctx, size_t index);
static int ssa_function(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, const DynIrFunction *f) {
  if (!ssa_enabled(ctx, source)) return SSA_UNSUPPORTED;
  size_t index = (size_t)(f - ir->functions);
  SsaEmitted *emitted = ssa_pipeline_emitted(ctx, index);
  if (emitted && !emitted->retry) return ssa_shard_merge(ctx, emitted);
  SsaPrepared local, *p = ctx->ssa_prepared && index < ctx->ssa_prepared_count && ctx->ssa_prepared[index]
                          ? ctx->ssa_prepared[index] : NULL;
  if (p && p->emitted && !p->emitted->retry) return ssa_shard_merge(ctx, p->emitted);
  if (p && !p->emitted) p->used = true;
  else { p = &local; ssa_prepare(p, ctx, source, ir, f, false, ctx->ssa_pool); }
  return ssa_emit_prepared(ctx, source, ir, f, p);
}

/* Workers also emit, each into a shard, unless the object needs what only
   serial emission records: Windows ARM64 rodata offsets in instruction
   immediates, or loop headers aligned from wherever the function lands
   (optimized code with DWARF, whose entries ssa_aligned_entry leaves
   unaligned). A debug build's stack trace rows and DWARF rows travel with
   the shard, and the driver replays them. DYN_SERIAL_EMISSION=1 keeps emission on the
   driver's thread, for comparison. */
static bool ssa_shards_enabled(const BackendContext *ctx) {
  const char *serial = getenv("DYN_SERIAL_EMISSION");
  return (!ctx->dwarf || ctx->debug_mode) && !ctx->winarm64 && !ctx->rv32 && !ctx->t32 && !(serial && *serial == '1');
}
static unsigned ssa_parallel_workers(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir) {
  if (!ssa_enabled(ctx, source) || ctx->rv32 || ctx->t32 || ctx->optimization_remarks) return 1;
  const char *setting = getenv("DYN_BACKEND_JOBS");
#ifdef _WIN32
  /* Like the frontend pools, Windows stays serial unless asked. */
  long workers = setting && *setting ? strtol(setting, NULL, 10) : 1;
#else
  long workers = setting && *setting ? strtol(setting, NULL, 10) : sysconf(_SC_NPROCESSORS_ONLN);
#endif
  /* Serial emission bounds the speedup at about six workers. Workers that
     emit in shards scale further on large programs: 3874 live functions
     build in 199 ms with 12 instead of 209 with 6. Smaller programs gain
     nothing, and each worker adds its own memory. */
  size_t live = 0;
  for (size_t i = 0; i < ir->function_count; ++i) live += ctx->function_live[i];
  long cap = ssa_shards_enabled(ctx) ? (ctx->debug_mode ? 8 : (live >= 256 ? 16 : 8)) : (ctx->debug_mode ? 2 : 6);
  if (!(setting && *setting) && workers > cap) workers = cap;
  if (workers < 1) workers = 1;
  if (workers > 64) workers = 64;
  if (ir->function_count < 16) return 1;
  return (unsigned)workers;
}
/* Interned literals are keyed by contents, so equal strings must also share
   a placeholder. */
static bool ssa_literal_canonical(BackendContext *ctx, const DynIrProgram *ir) {
  size_t capacity = 16;
  while (capacity < 2 * ir->string_count) capacity *= 2;
  uint32_t *table = malloc(capacity * sizeof(uint32_t));
  ctx->literal_canonical = malloc((ir->string_count ? ir->string_count : 1) * sizeof(uint32_t));
  if (!table || !ctx->literal_canonical) { free(table); free(ctx->literal_canonical); ctx->literal_canonical = NULL; return false; }
  for (size_t i = 0; i < capacity; ++i) table[i] = UINT32_MAX;
  for (size_t i = 0; i < ir->string_count; ++i) {
    const DynIrString *string = &ir->strings[i];
    size_t j = bytes_hash((const char *)string->data, string->length) & (capacity - 1);
    for (; table[j] != UINT32_MAX; j = (j + 1) & (capacity - 1)) {
      const DynIrString *other = &ir->strings[table[j]];
      if (other->length == string->length && !memcmp(other->data, string->data, string->length)) break;
    }
    if (table[j] == UINT32_MAX) table[j] = (uint32_t)i;
    ctx->literal_canonical[i] = table[j];
  }
  free(table);
  return true;
}
/* A worker's emission context: the driver's fields above its arrays, with
   empty outputs of its own, and placeholder runtime symbols. */
static void ssa_shard_free(BackendContext *shard);
static BackendContext *ssa_shard_new(const BackendContext *ctx) {
  BackendContext *shard = calloc(1, sizeof(*shard));
  SsaShard *pieces = calloc(1, sizeof(*pieces));
  if (!shard || !pieces) { free(shard); free(pieces); return NULL; }
  memcpy(shard, ctx, offsetof(BackendContext, symbol_remap));
  shard->text = shard->rodata = shard->globals_data = shard->constants_data = (Bytes){0};
  shard->constant_relocations = NULL; shard->constant_relocation_count = shard->constant_relocation_capacity = 0;
  shard->relocations = NULL; shard->relocation_capacity = shard->relocation_count = 0;
  shard->strings = NULL; shard->string_capacity = shard->string_count = 0;
  shard->trace_rows = NULL; shard->trace_row_count = shard->trace_row_capacity = shard->trace_row_mark = 0;
  shard->trace_functions = NULL; shard->trace_function_count = shard->trace_function_capacity = 0;
  shard->trace_names = NULL; shard->trace_names_size = shard->trace_names_capacity = 0;
  /* The driver's DWARF pointer stays so code is chosen the same way; only
     the driver writes through it (ssa_shard_dwarf records instead). */
  shard->dwarf_types = NULL; shard->dwarf_type_cap = shard->dwarf_type_count = 0;
  shard->ssa_prepared = NULL; shard->ssa_prepared_count = 0; shard->ssa_pipeline = NULL; shard->ssa_pool = NULL;
  shard->rv_anchor_count = shard->unwind_frame_count = shard->arm_epilogue_count = 0;
  for (unsigned r = 0; r < RUNTIME_COUNT; ++r) shard->runtime_index[r] = SHARD_RUNTIME_SYMBOL + r;
  shard->shard = pieces;
  /* The per-symbol inputs are the driver's; these outputs are the shard's. */
  if (ctx->dwarf) {
    shard->local_offsets = calloc(ctx->local_capacity, sizeof(*shard->local_offsets));
    shard->local_scope_begin = calloc(ctx->local_capacity, sizeof(*shard->local_scope_begin));
    shard->local_scope_end = calloc(ctx->local_capacity, sizeof(*shard->local_scope_end));
    if (!shard->local_offsets || !shard->local_scope_begin || !shard->local_scope_end) { ssa_shard_free(shard); return NULL; }
  }
  if (ctx->rv64 || ctx->rv32) {
    shard->rv_anchors = calloc(MAX_NODES, sizeof(*shard->rv_anchors));
    if (!shard->rv_anchors) { ssa_shard_free(shard); return NULL; }
  }
  if (ctx->win64 || ctx->winarm64) {
    shard->unwind_frames = calloc(ctx->symbol_capacity, sizeof(*shard->unwind_frames));
    if (!shard->unwind_frames) { ssa_shard_free(shard); return NULL; }
  }
  if (ctx->winarm64) {
    shard->arm_epilogues = calloc(8 * ctx->symbol_capacity, sizeof(*shard->arm_epilogues));
    if (!shard->arm_epilogues) { ssa_shard_free(shard); return NULL; }
  }
  return shard;
}
static void ssa_shard_free(BackendContext *shard) {
  if (!shard) return;
  free(shard->text.data); free(shard->rodata.data); free(shard->relocations);
  free(shard->shard->pieces); free(shard->shard->bytes); free(shard->shard->rows); free(shard->shard->epilogues);
  free(shard->shard);
  free(shard->local_offsets); free(shard->local_scope_begin); free(shard->local_scope_end); free(shard->rv_anchors);
  free(shard->unwind_frames); free(shard->arm_epilogues); free(shard->trace_rows);
  free(shard);
}
typedef struct SsaDispatch {
  size_t place;
  uint32_t weight;
} SsaDispatch;
static int ssa_dispatch_order(const void *x, const void *y) {
  const SsaDispatch *a = x, *b = y;
  if (a->weight != b->weight) return a->weight > b->weight ? -1 : 1;
  return a->place < b->place ? -1 : a->place > b->place ? 1 : 0;
}
static uint32_t ssa_function_weight(const DynIrProgram *ir, const DynIrFunction *f) {
  uint32_t w = f->body_count + f->local_count * 2;
  if ((uint64_t)f->body_start + f->body_count > ir->child_count) return w;
  for (uint32_t k = 0; k < f->body_count; ++k) {
    uint32_t sid = ir->children[f->body_start + k];
    if (sid >= ir->statement_count) continue;
    const DynIrStmt *st = &ir->statements[sid];
    w += st->body_count * 2 + st->else_count * 2 + st->case_arm_count * 6;
  }
  return w;
}
/* Prepares live functions on worker threads. With shards enabled, workers
   steal functions dynamically largest-first without locking and release each
   SsaPrepared right after emission. Without shards, workers stay at most
   `window` ahead of serial emission. */
typedef struct SsaPipeline {
  BackendContext *ctx;
  const DynSource *source;
  const DynIrProgram *ir;
  size_t *functions, count; /* function indexes in emission order */
  size_t *position;          /* by function index: place in functions, or SIZE_MAX */
  size_t *dispatch;          /* sharded mode: heavy functions first, then emission order */
  size_t heavy_count;        /* prefix of dispatch that runs unthrottled */
  SsaEmitted **emitted;      /* sharded mode: by place, owned until merged */
  atomic_bool *ready;        /* by place */
  size_t consumed, window;
  unsigned workers;
  bool sharded;
  bool stop;
  atomic_bool stop_flag;
  atomic_size_t next_job;
  atomic_size_t waiting_place;
  atomic_size_t consumed_atomic;
  atomic_size_t throttled;
  pthread_mutex_t lock;
  pthread_cond_t changed;
  pthread_cond_t throttle_cond;
  pthread_t threads[64]; unsigned started;
  struct SsaWorker { struct SsaPipeline *pipeline; unsigned id; } starts[64];
  unsigned pointer_bits;
  const DynIrProgram *layout_program;
  LayoutEntry *layout_structs;
  uint32_t *layout_offsets;
  /* Per worker, when workers also emit: its shard of the context. */
  BackendContext *shards[64];
} SsaPipeline;
static void ssa_pipeline_work(SsaPipeline *pipeline, unsigned id, unsigned worker_count) {
  SsaPool pool = {0};
  backend_pointer_bits = pipeline->pointer_bits;
  backend_rv_variadic = false;
  backend_winarm_variadic = false;
  layout_program = pipeline->layout_program;
  layout_structs = pipeline->layout_structs;
  layout_offsets = pipeline->layout_offsets;
  if (pipeline->sharded) {
    BackendContext *shard = pipeline->shards[id];
    SsaPrepared *p = malloc(sizeof(*p));
    for (;;) {
      if (atomic_load_explicit(&pipeline->stop_flag, memory_order_relaxed)) break;
      size_t slot = atomic_fetch_add_explicit(&pipeline->next_job, 1, memory_order_relaxed);
      if (slot >= pipeline->count) break;
      size_t place = pipeline->dispatch[slot];
      if (slot >= pipeline->heavy_count &&
          place >= atomic_load_explicit(&pipeline->consumed_atomic, memory_order_acquire) + pipeline->window) {
        pthread_mutex_lock(&pipeline->lock);
        atomic_fetch_add_explicit(&pipeline->throttled, 1, memory_order_relaxed);
        atomic_thread_fence(memory_order_seq_cst);
        while (!atomic_load_explicit(&pipeline->stop_flag, memory_order_relaxed) &&
               place >= atomic_load_explicit(&pipeline->consumed_atomic, memory_order_acquire) + pipeline->window)
          pthread_cond_wait(&pipeline->throttle_cond, &pipeline->lock);
        atomic_fetch_sub_explicit(&pipeline->throttled, 1, memory_order_relaxed);
        pthread_mutex_unlock(&pipeline->lock);
        if (atomic_load_explicit(&pipeline->stop_flag, memory_order_relaxed)) break;
      }
      size_t index = pipeline->functions[place];
      SsaEmitted *m = NULL;
      if (p) {
        ssa_prepare(p, pipeline->ctx, pipeline->source, pipeline->ir, &pipeline->ir->functions[index], true, &pool);
        ssa_shard_emit(shard, pipeline->source, pipeline->ir, &pipeline->ir->functions[index], p, &pool);
        m = p->emitted;
      }
      pipeline->emitted[place] = m;
      atomic_store_explicit(&pipeline->ready[place], true, memory_order_release);
      atomic_thread_fence(memory_order_seq_cst);
      if (atomic_load_explicit(&pipeline->waiting_place, memory_order_relaxed) == place) {
        pthread_mutex_lock(&pipeline->lock);
        pthread_cond_signal(&pipeline->changed);
        pthread_mutex_unlock(&pipeline->lock);
      }
    }
    free(p);
    ssa_pool_drain(&pool);
    return;
  }
  pthread_mutex_lock(&pipeline->lock);
  for (size_t place = id;; place += worker_count) {
    while (!pipeline->stop && place < pipeline->count && place >= pipeline->consumed + pipeline->window)
      pthread_cond_wait(&pipeline->changed, &pipeline->lock);
    if (pipeline->stop || place >= pipeline->count) break;
    pthread_mutex_unlock(&pipeline->lock);
    size_t index = pipeline->functions[place];
    /* Allocated here, not up front: each holds fixed per-function arrays,
       so only the window's worth is live at once. */
    SsaPrepared *p = malloc(sizeof(*p));
    if (p) ssa_prepare(p, pipeline->ctx, pipeline->source, pipeline->ir, &pipeline->ir->functions[index], true, &pool);
    pthread_mutex_lock(&pipeline->lock);
    pipeline->ctx->ssa_prepared[index] = p;
    atomic_store_explicit(&pipeline->ready[place], true, memory_order_release);
    pthread_cond_broadcast(&pipeline->changed);
  }
  pthread_mutex_unlock(&pipeline->lock);
  ssa_pool_drain(&pool);
}
static void *ssa_pipeline_worker(void *argument) {
  const struct SsaWorker *start = argument;
  ssa_pipeline_work(start->pipeline, start->id, start->pipeline->workers);
  return NULL;
}
static void ssa_pipeline_signal_stop(SsaPipeline *pipeline) {
  if (!pipeline) return;
  atomic_store_explicit(&pipeline->stop_flag, true, memory_order_relaxed);
  pthread_mutex_lock(&pipeline->lock);
  pipeline->stop = true;
  pthread_cond_broadcast(&pipeline->changed);
  pthread_cond_broadcast(&pipeline->throttle_cond);
  pthread_mutex_unlock(&pipeline->lock);
}
static void ssa_pipeline_stop(BackendContext *ctx) {
  if (ctx->ssa_pool) {
    ssa_pool_drain(ctx->ssa_pool);
    free(ctx->ssa_pool);
    ctx->ssa_pool = NULL;
  }
  SsaPipeline *pipeline = ctx->ssa_pipeline;
  if (!pipeline) return;
  atomic_store_explicit(&pipeline->stop_flag, true, memory_order_relaxed);
  pthread_mutex_lock(&pipeline->lock);
  pipeline->stop = true;
  pthread_cond_broadcast(&pipeline->changed);
  pthread_cond_broadcast(&pipeline->throttle_cond);
  pthread_mutex_unlock(&pipeline->lock);
  for (unsigned i = 0; i < pipeline->started; ++i) pthread_join(pipeline->threads[i], NULL);
  /* Whatever emission did not consume. */
  for (size_t i = 0; i < pipeline->count; ++i) {
    bool ready = atomic_load_explicit(&pipeline->ready[i], memory_order_acquire);
    if (pipeline->emitted && ready && pipeline->emitted[i]) {
      ssa_emitted_free(pipeline->emitted[i]);
      pipeline->emitted[i] = NULL;
    }
    SsaPrepared *p = ctx->ssa_prepared[pipeline->functions[i]];
    if (!p) continue;
    if (ready && !p->used) ssa_prepared_free(p);
    if (ready) ssa_emitted_free(p->emitted);
    free(p);
    ctx->ssa_prepared[pipeline->functions[i]] = NULL;
  }
  pthread_mutex_destroy(&pipeline->lock);
  pthread_cond_destroy(&pipeline->changed);
  pthread_cond_destroy(&pipeline->throttle_cond);
  for (unsigned i = 0; i < 64; ++i) ssa_shard_free(pipeline->shards[i]);
  free(pipeline->functions); free(pipeline->position); free(pipeline->dispatch); free(pipeline->emitted); free(pipeline->ready);
  free(pipeline);
  ctx->ssa_pipeline = NULL;
  free(ctx->ssa_prepared); free(ctx->literal_canonical);
  ctx->ssa_prepared = NULL; ctx->ssa_prepared_count = 0; ctx->literal_canonical = NULL;
}
/* Prepares the pipeline structure without starting threads yet. Returns the
   worker count if ready for pooled or dedicated threads, or 0 for serial. */
static unsigned ssa_pipeline_start(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir) {
  /* The emitting thread's pool, for functions it prepares itself. */
  ctx->ssa_pool = calloc(1, sizeof(SsaPool));
  unsigned workers = ssa_parallel_workers(ctx, source, ir);
  if (workers < 2) return 0;
  SsaPipeline *pipeline = calloc(1, sizeof(*pipeline));
  ctx->ssa_prepared = calloc(ir->function_count, sizeof(*ctx->ssa_prepared));
  if (!pipeline || !ctx->ssa_prepared) { free(pipeline); free(ctx->ssa_prepared); ctx->ssa_prepared = NULL; return 0; }
  ctx->ssa_prepared_count = ir->function_count;
  *pipeline = (SsaPipeline){.ctx = ctx, .source = source, .ir = ir, .pointer_bits = backend_pointer_bits,
                            .layout_program = layout_program, .layout_structs = layout_structs,
                            .layout_offsets = layout_offsets, .window = 4 * (size_t)workers};
  atomic_init(&pipeline->stop_flag, false);
  atomic_init(&pipeline->next_job, 0);
  atomic_init(&pipeline->waiting_place, SIZE_MAX);
  atomic_init(&pipeline->consumed_atomic, 0);
  atomic_init(&pipeline->throttled, 0);
  pipeline->functions = malloc(ir->function_count * sizeof(size_t));
  pipeline->position = malloc(ir->function_count * sizeof(size_t));
  pipeline->ready = calloc(ir->function_count, sizeof(*pipeline->ready));
  bool ok = pipeline->functions && pipeline->position && pipeline->ready && ssa_literal_canonical(ctx, ir) &&
            !pthread_mutex_init(&pipeline->lock, NULL);
  if (ok && pthread_cond_init(&pipeline->changed, NULL)) { pthread_mutex_destroy(&pipeline->lock); ok = false; }
  if (ok && pthread_cond_init(&pipeline->throttle_cond, NULL)) {
    pthread_cond_destroy(&pipeline->changed); pthread_mutex_destroy(&pipeline->lock); ok = false;
  }

  for (size_t i = 0; ok && i < ir->function_count; ++i) {
    pipeline->position[i] = SIZE_MAX;
    const DynIrFunction *f = &ir->functions[i];
    if (!ctx->function_live[i] || f->foreign || f->generic) continue;
    pipeline->position[i] = pipeline->count;
    pipeline->functions[pipeline->count++] = i;
  }
  for (size_t i = 0; ok && i < pipeline->count; ++i) atomic_init(&pipeline->ready[i], false);
  if (!ok) {
    free(ctx->ssa_prepared); free(ctx->literal_canonical);
    ctx->ssa_prepared = NULL; ctx->ssa_prepared_count = 0; ctx->literal_canonical = NULL;
    free(pipeline->functions); free(pipeline->position); free(pipeline->ready); free(pipeline);
    return 0;
  }
  ctx->ssa_pipeline = pipeline;
  pipeline->workers = workers;
  if (ssa_shards_enabled(ctx)) {
    bool shards_ok = true;
    for (unsigned w = 0; w < workers; ++w)
      if (!(pipeline->shards[w] = ssa_shard_new(ctx))) {
        for (unsigned k = 0; k < w; ++k) { ssa_shard_free(pipeline->shards[k]); pipeline->shards[k] = NULL; }
        shards_ok = false;
        break;
      }
    if (shards_ok && pipeline->count) {
      SsaDispatch *order = malloc(pipeline->count * sizeof(*order));
      bool *is_heavy = calloc(pipeline->count, sizeof(bool));
      pipeline->dispatch = malloc(pipeline->count * sizeof(size_t));
      pipeline->emitted = calloc(pipeline->count, sizeof(*pipeline->emitted));
      if (order && is_heavy && pipeline->dispatch && pipeline->emitted) {
        for (size_t i = 0; i < pipeline->count; ++i)
          order[i] = (SsaDispatch){i, ssa_function_weight(ir, &ir->functions[pipeline->functions[i]])};
        qsort(order, pipeline->count, sizeof(*order), ssa_dispatch_order);
        size_t max_heavy = pipeline->count < 128 ? pipeline->count : 128;
        size_t heavy = 0;
        while (heavy < max_heavy && order[heavy].weight >= 64) {
          pipeline->dispatch[heavy] = order[heavy].place;
          is_heavy[order[heavy].place] = true;
          ++heavy;
        }
        pipeline->heavy_count = heavy;
        size_t at = heavy;
        for (size_t i = 0; i < pipeline->count; ++i)
          if (!is_heavy[i]) pipeline->dispatch[at++] = i;
        pipeline->window = 4 * (size_t)workers;
        pipeline->sharded = true;
      } else {
        free(pipeline->dispatch);
        free(pipeline->emitted);
        pipeline->dispatch = NULL;
        pipeline->emitted = NULL;
        for (unsigned w = 0; w < workers; ++w) { ssa_shard_free(pipeline->shards[w]); pipeline->shards[w] = NULL; }
      }
      free(is_heavy);
      free(order);
    }
  }
  return workers;
}
typedef bool (*SsaDriverLoopFn)(void *arg);
typedef struct {
  BackendContext *ctx;
  SsaDriverLoopFn drive;
  void *arg;
  bool ok;
} SsaPoolRun;
static void ssa_pipeline_pool_fn(void *raw, unsigned id, unsigned total) {
  SsaPoolRun *run = raw;
  if (id > 0) {
    ssa_pipeline_work(run->ctx->ssa_pipeline, id - 1, total - 1);
    return;
  }
  if (total < 2) {
    /* Pool was busy (reentrant emission): drop pipeline and prepare serially. */
    SsaPool *saved = run->ctx->ssa_pool;
    run->ctx->ssa_pool = NULL;
    ssa_pipeline_stop(run->ctx);
    run->ctx->ssa_pool = saved;
  }
  run->ok = run->drive(run->arg);
  if (total >= 2) ssa_pipeline_signal_stop(run->ctx->ssa_pipeline);
}
static bool ssa_pipeline_run(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir,
                             SsaDriverLoopFn drive, void *arg) {
  unsigned workers = ssa_pipeline_start(ctx, source, ir);
  if (workers < 2) return drive(arg);
  if (workers <= 16) {
    SsaPoolRun run = {.ctx = ctx, .drive = drive, .arg = arg, .ok = false};
    dyn_pool_run(ssa_pipeline_pool_fn, &run, workers + 1);
    return run.ok;
  }
  SsaPipeline *pipeline = ctx->ssa_pipeline;
  for (; pipeline->started < workers; ++pipeline->started) {
    pipeline->starts[pipeline->started] = (struct SsaWorker){pipeline, pipeline->started};
    if (pthread_create(&pipeline->threads[pipeline->started], NULL, ssa_pipeline_worker, &pipeline->starts[pipeline->started])) break;
  }
  if (pipeline->started < workers && (!pipeline->sharded || !pipeline->started)) {
    SsaPool *pool = ctx->ssa_pool;
    ctx->ssa_pool = NULL;
    ssa_pipeline_stop(ctx);
    ctx->ssa_pool = pool;
  }
  return drive(arg);
}
static SsaEmitted *ssa_pipeline_emitted(BackendContext *ctx, size_t index) {
  SsaPipeline *pipeline = ctx->ssa_pipeline;
  if (!pipeline || !pipeline->sharded || index >= ctx->ssa_prepared_count || pipeline->position[index] == SIZE_MAX)
    return NULL;
  return pipeline->emitted[pipeline->position[index]];
}
/* Waits until function `index` is prepared, if it is in the pipeline. */
static void ssa_pipeline_wait(BackendContext *ctx, size_t index) {
  SsaPipeline *pipeline = ctx->ssa_pipeline;
  if (!pipeline || index >= ctx->ssa_prepared_count || pipeline->position[index] == SIZE_MAX) return;
  size_t place = pipeline->position[index];
  if (pipeline->sharded) {
    if (atomic_load_explicit(&pipeline->ready[place], memory_order_acquire)) return;
    pthread_mutex_lock(&pipeline->lock);
    atomic_store_explicit(&pipeline->waiting_place, place, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    while (!atomic_load_explicit(&pipeline->ready[place], memory_order_acquire))
      pthread_cond_wait(&pipeline->changed, &pipeline->lock);
    atomic_store_explicit(&pipeline->waiting_place, SIZE_MAX, memory_order_relaxed);
    pthread_mutex_unlock(&pipeline->lock);
    return;
  }
  pthread_mutex_lock(&pipeline->lock);
  while (!atomic_load_explicit(&pipeline->ready[place], memory_order_acquire))
    pthread_cond_wait(&pipeline->changed, &pipeline->lock);
  pthread_mutex_unlock(&pipeline->lock);
}
/* Emission of function `index` is over: release its preparation and let
   the workers move the window forward. */
static void ssa_pipeline_done(BackendContext *ctx, size_t index) {
  SsaPipeline *pipeline = ctx->ssa_pipeline;
  if (!pipeline || index >= ctx->ssa_prepared_count || pipeline->position[index] == SIZE_MAX) return;
  if (pipeline->sharded) {
    size_t place = pipeline->position[index];
    ssa_emitted_free(pipeline->emitted[place]);
    pipeline->emitted[place] = NULL;
    atomic_store_explicit(&pipeline->consumed_atomic, place + 1, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&pipeline->throttled, memory_order_relaxed) > 0) {
      pthread_mutex_lock(&pipeline->lock);
      pthread_cond_broadcast(&pipeline->throttle_cond);
      pthread_mutex_unlock(&pipeline->lock);
    }
    return;
  }
  SsaPrepared *p = ctx->ssa_prepared[index];
  if (p && !p->used) ssa_prepared_free(p);
  if (p) ssa_emitted_free(p->emitted);
  free(p);
  ctx->ssa_prepared[index] = NULL;
  pthread_mutex_lock(&pipeline->lock);
  pipeline->consumed = pipeline->position[index] + 1;
  pthread_cond_broadcast(&pipeline->changed);
  pthread_mutex_unlock(&pipeline->lock);
}
