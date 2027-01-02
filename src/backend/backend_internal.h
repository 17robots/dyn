#ifndef DYN_BACKEND_INTERNAL_H
#define DYN_BACKEND_INTERNAL_H

#include "frontend.h"
#include "ir.h"
#include "dyn_location.h"
#include "dyn_timing.h"
#include "elf64.h"
#include "dyn_hash.h"
#include "dyn_pool.h"
#include "elf_class.h"
#include "board.h"
#include "profile.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#include "output.h"
#include "dwarf.h"
#include "native_cpu.h"
#include "asm.h"

/* Per-section and per-object byte bound; buffers grow on demand up to it. */
#define LIMIT (1024u * 1024u * 1024u)
/* Fixed per-object capacities; exceeding one fails emission explicitly. */
#define MAX_LOCALS 65536
/* Functions and globals in one object. Relocations name shard placeholders
   from SHARD_RUNTIME_SYMBOL (0x3f000000) up, so symbols stay well below. */
#define SYMBOL_LIMIT (1u << 28)
#define MAX_SCRATCH (1u << 23) /* frame eightbytes: 64 MiB */
#define MAX_AGGREGATE (1u << 26) /* 64 MiB aggregate bound */
#define MAX_LAYOUT (UINT32_MAX - 15u) /* Sparse heap layouts; frame limits remain separate. */
#define MAX_NODES (1u << 22)
/* Recursion bound for expressions, statements and types; matches the syntax depth limit. */
#define MAX_DEPTH 1024
#define MAX_DEFERS 4096
typedef struct { unsigned char *data; size_t n, capacity; bool failed; } Bytes;
enum { RUNTIME_CHKSTK = 10, RUNTIME_CHECK_FAILED = 11, RUNTIME_RV32_DIVIDE, RUNTIME_RV32_MULTIPLY,
       RUNTIME_RV32_INT_TO_FLOAT, RUNTIME_RV32_FLOAT_TO_INT, RUNTIME_STACK_OVERFLOW,
       RUNTIME_SOFT_F32_ADD, RUNTIME_SOFT_F32_SUB, RUNTIME_SOFT_F32_MUL, RUNTIME_SOFT_F32_DIV, RUNTIME_SOFT_F32_REM, RUNTIME_SOFT_F32_EQ, RUNTIME_SOFT_F32_NE, RUNTIME_SOFT_F32_LT, RUNTIME_SOFT_F32_LE, RUNTIME_SOFT_F32_GT, RUNTIME_SOFT_F32_GE, RUNTIME_SOFT_F32_UNORDERED, RUNTIME_SOFT_I64_TO_F32, RUNTIME_SOFT_F32_TO_I64, RUNTIME_SOFT_U64_TO_F32, RUNTIME_SOFT_F32_TO_U64, RUNTIME_SOFT_F64_ADD, RUNTIME_SOFT_F64_SUB, RUNTIME_SOFT_F64_MUL, RUNTIME_SOFT_F64_DIV, RUNTIME_SOFT_F64_REM, RUNTIME_SOFT_F64_EQ, RUNTIME_SOFT_F64_NE, RUNTIME_SOFT_F64_LT, RUNTIME_SOFT_F64_LE, RUNTIME_SOFT_F64_GT, RUNTIME_SOFT_F64_GE, RUNTIME_SOFT_F64_UNORDERED, RUNTIME_SOFT_I64_TO_F64, RUNTIME_SOFT_F64_TO_I64, RUNTIME_SOFT_U64_TO_F64, RUNTIME_SOFT_F64_TO_U64, RUNTIME_SOFT_F32_TO_F64, RUNTIME_SOFT_F64_TO_F32, RUNTIME_STACK_LIMIT,
       RUNTIME_STACK_LIMIT_VALUE, RUNTIME_PROFILE_WRITE, RUNTIME_TLS_INDEX, RUNTIME_TLV_BOOTSTRAP,
       RUNTIME_STACK_CHK_FAIL, RUNTIME_STACK_CHK_GUARD };
#define RUNTIME_COUNT 58
enum { SHNDX_TDATA = 0xff01, SHNDX_TBSS = 0xff02 };
/* Check kinds pass to dyn_check_failed by number; runtime/support/support.dyn
   names them in this order. */
enum { GUARD_OVERFLOW, GUARD_DIVIDE, GUARD_DIVISION_OVERFLOW, GUARD_SHIFT, GUARD_FUNCTION, GUARD_NONNULL, GUARD_ALIGNED, GUARD_INDEX, GUARD_SLICE_ORDER, GUARD_SLICE_BOUNDS, GUARD_ENUM, GUARD_ENUM_TAG, GUARD_COUNT };
typedef struct { DynType type; uint32_t offset; } ArrayPart;
/* One register- or stack-passed piece of an argument. cls: GP index, 8 + FP
   index, or -1 for the next eight-byte stack slot. offset/size locate the
   bytes inside an aggregate; leaf is the scalar type of an array leaf. */
typedef struct { uint32_t offset, size; int cls; DynType leaf; uint32_t stack; } AbiPart;
typedef struct BackendContext_t {
  Bytes text, rodata, globals_data, constants_data; /* globals_data tracks zero-fill size only. */
  struct { uint32_t offset, size, align; } *rodata_chunks;
  size_t rodata_chunk_count, rodata_chunk_capacity;
  BackendDwarf *dwarf;
  const DynSource *debug_source;
  const DynLocationIndex *debug_locations;
  Elf64_Rela *constant_relocations;
  size_t constant_relocation_count, constant_relocation_capacity;
  /* .data (Mach-O __DATA,__data): the initial bytes of mutable globals
     whose initializer is constant, so they hold their value before any code
     runs; and its relocations. global_data marks those globals (global_static is set too). */
  Bytes data_image;
  Elf64_Rela *data_relocations;
  size_t data_relocation_count, data_relocation_capacity;
  bool *global_data;
  bool *global_rodata;
  /* Thread-local storage (.tdata / .tbss; Mach-O __thread_data / __thread_bss;
     COFF .tls). Only used on targets with OS TLS (!ctx->bare). */
  Bytes tdata_image;
  Elf64_Rela *tdata_relocations;
  size_t tdata_relocation_count, tdata_relocation_capacity;
  size_t tbss_size;
  uint32_t tdata_align, tbss_align;
  bool *global_tls;
  bool *global_tdata;
  /* A board's sections (DynBoardSection) for the program's own globals:
     global_placed[i] is 1 + the section global i goes to, or 0. Each section
     keeps its bytes and relocations like .data, and is NOBITS when no global
     in it has a constant initializer. index is its ELF section. */
  unsigned char *global_placed;
  /* Runtime "none": the export fn the board enters at, which initializes
     the program's globals first as main does; or SIZE_MAX. */
  size_t entry_function;
  struct {
    const char *name;
    Bytes image;
    Elf64_Rela *relocations;
    size_t relocation_count, relocation_capacity;
    bool data;
    unsigned index;
    uint32_t align, name_offset;
  } placed[64];
  unsigned placed_count;
  /* Per function or global, sized for the program by object_target_mode:
     symbol_capacity is the larger count plus two (the initializer and the
     DLL entry). */
  size_t symbol_capacity;
  bool *global_static;
  bool *function_live;
  uint8_t *fn_const_enum_state; /* 0 = unchecked, 1 = none, 2 = constant enum tag */
  uint64_t *fn_const_enum_tag;
  bool *global_live;
  unsigned char *expression_live; /* reachability's expression marks; null keeps all */
  unsigned char *case_arm_live; /* reachability's case arm marks; null keeps all */
  double ssa_build_ms, ssa_optimize_ms, ssa_allocate_ms, ssa_emit_ms, serialization_ms;
  /* SSA preparations made ahead on worker threads, indexed by function, and
     each IR string's first index with identical contents. */
  struct SsaPrepared **ssa_prepared; size_t ssa_prepared_count;
  struct SsaPipeline *ssa_pipeline;
  struct SsaPool *ssa_pool; /* the pipeline's, while it runs */
  uint32_t *literal_canonical;
  uint32_t *constant_offsets;
  Elf64_Rela *relocations;
  size_t relocation_capacity;
  size_t relocation_count, runtime_base, runtime_count;
  unsigned *function_symbols, *global_symbols;
  /* Production symbol policy: local bodies named like a foreign link name or exit/_exit get ".dyn". */
  bool *function_suffixed;
  unsigned initializer_symbol, initializer_flag_symbol, first_global, dll_entry_symbol;
  bool shared;
  bool runtime_support; /* Internal freestanding support-object compilation. */
  unsigned runtime_index[RUNTIME_COUNT], stack_slots, frame_bytes;
  /* Bare-metal stack checks (RISC-V and Thumb) read the limit from
     dyn_stack_limit, a word the program defines weakly in .data with
     bare_stack_limit as its value (a runtime or kernel may define it
     instead), and a context switch stores the next stack's limit there.
     bare_stack_limit is the board's default bottom plus 4 KiB headroom for
     bounded assembly helpers, or 0 on hosted targets, which have no check.
     stack_limit_global is 1 + the index of a foreign global the program
     declares under that name, or 0. The board decides the rest:
     bare_stack_checks is false for stack.check = "off" (the word then
     starts at 0), and a stack reserved in the image, whose bottom only the
     linker knows, starts the word at the symbol __dyn_stack_limit. */
  uint64_t bare_stack_limit;
  bool bare_stack_checks, stack_limit_relocated;
  /* --no-float: no FP/SIMD register in generated code (copies and zero
     fills use integer registers, no vector loops). */
  bool no_float;
  uint32_t stack_limit_global;
  const DynIrProgram *active_ir;
  /* Debug builds: stack traces walk frame pointers and look each return
     address up in a table of function ranges and pc-to-line rows, which
     the object carries in its constants (see trace_table_write). main hands
     the table's header to dyn_trace_start; nothing runs per call. */
  bool trace_table;
  uint32_t trace_header; /* constants offset of {text start, table} */
  /* --profile-generate (src/profile.h): counter c is 8 * c bytes into the
     zero-fill symbol profile_symbol; profile_point[s] and profile_entry[f]
     hold 1 + the first counter of statement s and of function f's entry.
     main's return calls dyn_profile_write with the header at
     profile_header in the constants (see profile_header_write). */
  bool profile_generate;
  unsigned profile_symbol;
  uint32_t profile_header, profile_counters;
  uint32_t *profile_point, *profile_entry, *profile_arm;
  char *profile_layout;
  size_t profile_layout_size;
  unsigned trace_base_symbol; uint32_t trace_base_offset; /* the first traced function */
  struct TraceRow { uint32_t pc, line; } *trace_rows;
  size_t trace_row_count, trace_row_capacity, trace_row_mark;
  struct TraceFunction { uint32_t start, end, row_first, row_count, name, name_length; } *trace_functions;
  size_t trace_function_count, trace_function_capacity;
  char *trace_names; size_t trace_names_size, trace_names_capacity;
  /* Struct and array literals whose every field is constant are laid out in
     the constants section once, after literals_symbol (see literal_offsets). */
  unsigned literals_symbol;
  /* Read-only byte strings already written, by content, so each is stored
     once. Entries past a rolled-back end of rodata are ignored. */
  struct StoredString { size_t offset; uint32_t length, hash; } *strings;
  size_t string_capacity, string_count;
  bool debug_mode, relocation_failed;
  uint8_t region_queries_live; /* 0=unchecked, bit0=checked, bit1=stats, bit2=used, bit3=allocs */
  bool report; /* false: the caller selects another backend silently */
  bool vectorize, optimization_remarks;
  bool byte_fill; /* constant fills of global byte arrays become one fill */
  bool bmi2; /* Host-selected flag-preserving variable shifts. */
  bool sse41, fma, avx2, avx512, fp_contract; /* Selected x86/FP extensions. */
  bool rv64;
  bool rv32; /* RV32 pairs each 64-bit model register (rv32.inc) */
  bool t32; /* Thumb-2 (ARMv7E-M) with the same 32-bit model (t32.inc) */
  bool wasm; /* WebAssembly 32-bit linear memory with native i32/i64/f32/f64/v128 */
  const unsigned *wasm_string_symbols; /* 0-based Wasm symbol per IR string */
  const uint8_t *wasm_fn_mv; /* >0: internal function returns N multi-value leaves instead of sret */
  unsigned wasm_browser_console_sym;
  bool wasm_has_browser_console;
  unsigned rv_anchor_count;
  bool soft_float; /* Explicit software FP target or Thumb --no-float; independent of variadic ABI. */
  bool soft_float_abi; /* The target's software FP calling convention (the ELF float ABI flag). */
  bool a64; /* AArch64 encodings, relocations and ABI instead of x86-64 */
  bool winarm64; /* Windows AArch64 calling convention and COFF objects. */
  bool win64; /* x86-64 Windows: Microsoft x64 calling convention and COFF objects */
  bool darwin; /* macOS: Apple's AAPCS64 variant and Mach-O objects */
  uint8_t asm_kernel; /* AsmKernel: what an #asm system call writes */
  unsigned unwind_frame_count; /* see unwind_frames */
  unsigned arm_epilogue_count;
  struct DwarfTypeEntry { DynType key; unsigned value; } *dwarf_types; /* open-addressed DynType -> DWARF id + 1 */
  size_t dwarf_type_cap, dwarf_type_count;
  size_t message_offsets[GUARD_COUNT], message_lengths[GUARD_COUNT];
  uint32_t check_origin, message_origins[GUARD_COUNT], stub_origins[GUARD_COUNT];
  /* Debug builds name the failing statement, so its line keys messages and stubs. */
  uint32_t check_byte, message_bytes[GUARD_COUNT], stub_bytes[GUARD_COUNT];
  /* Per function, the failure path of each runtime check is emitted once;
     later checks of that kind branch to it. */
  size_t guard_stubs[GUARD_COUNT];
  /* x86-64 release builds start a function with loops on a 64-byte
     boundary, so its loop headers align the same wherever it lands; the
     driver's symbol starts after these padding bytes. */
  unsigned ssa_entry_pad;
  bool text_aligned_64; /* true when at least one function/loop used 64-byte alignment */
  uint32_t text_align, rodata_align, bss_align, constants_align, data_align;
  /* Set in an emission shard: a worker's private context, whose read-only
     data goes to the shard's own list for the driver to place in order. */
  struct SsaShard *shard;
  size_t local_capacity;
  /* ---- Arrays: per-node and per-local scratch, and outputs that start
     empty. Emission shards (ssa_shard_new) copy every field above this
     line and leave these zeroed, so they cost nothing until touched. ---- */
  unsigned *symbol_remap; /* 2 * symbol_capacity + RUNTIME_COUNT */
  Bytes cold_text;
  Elf64_Rela *cold_relocations;
  size_t cold_relocation_count, cold_relocation_capacity;
  struct SsaColdPatch *cold_patches;
  size_t cold_patch_count, cold_patch_capacity;
  size_t *function_order;
  size_t function_order_count;
  /* Windows unwind data per function: text start, prologue bytes, frame
     bytes, saved GP mask/base, saved XMM6-15 mask/base; symbol_capacity of
     them. */
  uint32_t (*unwind_frames)[5];
  uint32_t (*arm_epilogues)[2]; /* frame index, text offset; 8 * symbol_capacity */
  uint32_t *local_offsets;
  size_t node_capacity;
  /* Offset + 1 of each constant literal from literals_symbol, or 0. */
  uint32_t *literal_offsets;
  /* DWARF lexical scopes: [begin, end) text offsets per local; zero end means
     the variable is visible in the whole function. */
  size_t *local_scope_begin, *local_scope_end;
  /* SSA DWARF location lists for the active function (!debug_mode). */
  BackendDwarfLoc *local_locs;
  size_t local_loc_used, local_loc_cap;
  uint32_t *local_loc_first, *local_loc_count;
  bool local_locs_active;
  uint32_t *rv_anchors;
} BackendContext;


#ifdef DYN_BACKEND_TEST_ALLOC
void *dyn_backend_malloc(size_t size, const char *caller);
void *dyn_backend_calloc(size_t count, size_t size, const char *caller);
#define malloc(size) dyn_backend_malloc((size), __func__)
#define calloc(count, size) dyn_backend_calloc((count), (size), __func__)
#endif

#define backend_report(ctx, ...) do { if ((ctx)->report) fprintf(stderr, __VA_ARGS__); } while (0)

typedef enum { R_A, R_C, R_D, R_SI, R_DI, R_8, R_10, R_11 } Reg;
typedef enum { CC_E, CC_NE, CC_B, CC_AE, CC_BE, CC_A, CC_L, CC_GE, CC_LE, CC_G,
               CC_NO, CC_NO_CARRY } Cond;
enum { A64_LDR, A64_STR, A64_ADD };
enum { A64_SCRATCH = 16, A64_SCRATCH2 = 17, A64_FP = 29, A64_LR = 30, A64_SP = 31 };
enum { SHIFT_LEFT, SHIFT_RIGHT, SHIFT_ARITHMETIC };
enum { ALU_ADD, ALU_SUB, ALU_AND, ALU_OR, ALU_XOR };
enum { UNARY_NOT, UNARY_NEGATE, UNARY_BOOL_NOT };
enum { FLOAT_ADD, FLOAT_SUB, FLOAT_MUL, FLOAT_DIV };
enum { R32_T1 = 6, R32_T2 = 7, R32_A7 = 17, R32_LA = 30, R32_LB = 31, R32_HA = 26, R32_HB = 27,
       R32_OVERFLOW = 28, R32_CARRY = 29, R32_SAVED = 48 };
enum { T32_T1 = 10, T32_T2 = 12, T32_ADDRESS = 14, T32_FP = 11, T32_SP = 13,
       T32_LOW_A = 24, T32_HIGH_A = 26, T32_FLAGS = 28, T32_SAVED = 64,
       T32_PUSHED = 40, T32_BIAS = 4092, T32_STRUCT_WORDS = 16 };
enum { T32_AND = 0, T32_BIC = 1, T32_ORR = 2, T32_ORN = 3, T32_EOR = 4, T32_ADD = 8,
       T32_ADC = 10, T32_SBC = 11, T32_SUB = 13, T32_RSB = 14 };
enum { T32_LSL, T32_LSR, T32_ASR, T32_ROR };
enum { T32_EQ = 0, T32_NE = 1, T32_HS = 2, T32_LO = 3, T32_MI = 4, T32_VS = 6, T32_VC = 7,
       T32_HI = 8, T32_LS = 9, T32_GE = 10, T32_LT = 11, T32_GT = 12, T32_LE = 13, T32_AL = 14 };
enum { T32_STRB, T32_STRH, T32_STR, T32_LDRB, T32_LDRH, T32_LDR, T32_LDRSB, T32_LDRSH };
enum { T32_UDIV, T32_UREM, T32_SDIV, T32_SREM };
enum { T32_FLOAT32 = 1, T32_UNSIGNED64 = 2 };

typedef enum {
  TARGET_X64_ELF, TARGET_A64_ELF, TARGET_X64_COFF, TARGET_A64_MACHO,
  TARGET_X64_MACHO, TARGET_A64_COFF, TARGET_RV64_ELF, TARGET_RV32_ELF, TARGET_T32_ELF
} ObjectTarget;

enum { SHARD_RUNTIME_SYMBOL = 0x3f000000u, SHARD_LITERAL_SYMBOL = 0x40000000u };
#define SHARD_TAG (INT64_C(1) << 60)
typedef struct SsaShard {
  /* Strings to intern, or raw words placed at an alignment and never shared. */
  struct SsaShardPiece { size_t at, length; uint32_t hash; uint16_t align; bool raw; } *pieces;
  uint32_t piece_count, piece_capacity;
  char *bytes; size_t byte_count, byte_capacity;
  bool aligned_entry; /* the function starts on a SSA_LOOP_ENTRY_ALIGN boundary (ssa_aligned_entry) */
  /* DWARF calls are the driver's: a worker records the function's frame
     setup, line rows and epilogues, from its start, for it to replay. */
  struct SsaShardRow { uint32_t pc, line, column; bool prologue_end; const char *path; } *rows;
  uint32_t row_count, row_capacity;
  uint32_t *epilogues; uint32_t epilogue_count, epilogue_capacity;
  uint32_t prologue_pc;
  uint32_t hot_length;
  struct SsaColdPatch { uint32_t at, target, anchor, piece; uint8_t from_cold; } *cold_patches;
  uint32_t cold_patch_count, cold_patch_capacity;
} SsaShard;


extern DYN_THREAD_LOCAL unsigned backend_pointer_bits;

extern const unsigned char a64_reg[8];
extern const unsigned char a64_cond[12];
extern const unsigned char rv_reg[8];
extern const unsigned char r32_lo[8];
extern const unsigned char r32_hi[8];
extern const unsigned char t32_lo[8];
extern const unsigned char t32_hi[8];
extern const unsigned char x86_jcc[12];
extern const unsigned char x86_setcc[12];

static inline bool reserve(Bytes *b, size_t total) {
  if (total <= b->capacity) return true;
  if (b->failed || total > LIMIT) { b->failed = true; return false; }
  size_t capacity = b->capacity ? b->capacity : 65536;
  while (capacity < total) capacity = capacity > LIMIT / 2 ? LIMIT : capacity * 2;
  unsigned char *data = realloc(b->data, capacity);
  if (!data) { b->failed = true; return false; }
  b->data = data; b->capacity = capacity;
  return true;
}
static inline double backend_timing(const DynContext *context, struct timespec *start) {
  if (!context->timings) return 0;
  struct timespec now = dyn_timing_start(context);
  double ms = (now.tv_sec - start->tv_sec) * 1000.0 + (now.tv_nsec - start->tv_nsec) / 1000000.0;
  *start = now;
  return ms;
}
static inline void byte(BackendContext *ctx, unsigned x) {
  if (ctx->text.n < ctx->text.capacity || reserve(&ctx->text, ctx->text.n + 1))
    ctx->text.data[ctx->text.n++] = (unsigned char)x;
}
static inline void code(BackendContext *ctx, const unsigned char *p, size_t n) { while (n--) byte(ctx, *p++); }
#define CODE(...) do { const unsigned char p[] = {__VA_ARGS__}; code(ctx, p, sizeof(p)); } while (0)
static inline void word(BackendContext *ctx, uint32_t n) {
  for (unsigned i = 0; i < 4; ++i) byte(ctx, n >> (8 * i));
}
static inline void immediate(BackendContext *ctx, uint64_t n) {
  for (unsigned i = 0; i < 8; ++i) byte(ctx, (unsigned)(n >> (8 * i)));
}
static inline void patch_word(BackendContext *ctx, size_t offset, uint32_t n) {
  if (offset > ctx->text.n || ctx->text.n - offset < 4) { ctx->text.failed = true; return; }
  for (unsigned i = 0; i < 4; ++i) ctx->text.data[offset + i] = (unsigned char)(n >> (8 * i));
}
static inline uint64_t bytes_hash(const char *s, size_t length) {
  return dyn_hash_bytes(UINT64_C(1469598103934665603), s, length);
}
static inline int64_t shard_tag(uint32_t piece) { return SHARD_TAG + ((int64_t)piece << 32); }
static inline void put32(unsigned char *p, uint32_t v) {
  for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(v >> (8 * i));
}
static inline void put64(unsigned char *p, uint64_t v) {
  for (unsigned i = 0; i < 8; ++i) p[i] = (unsigned char)(v >> (8 * i));
}

/* driver.c exports */
void be_relocate(BackendContext *ctx, unsigned symbol, unsigned type, int64_t addend);
unsigned be_runtime_symbol(BackendContext *ctx, unsigned runtime);
void be_runtime_call(BackendContext *ctx, unsigned runtime);
bool be_unix_stack_hardening(const BackendContext *ctx);
bool be_tree_dwarf_prologue(BackendContext *ctx, size_t pc);
bool be_tree_dwarf_epilogue(BackendContext *ctx, size_t pc);
bool backend_object_target_mode(const DynSource *source, const DynIrProgram *ir,
                                const char *path, bool debug, bool debug_info, bool report,
                                ObjectTarget target, bool shared);
bool backend_object_mode(const DynSource *source, const DynIrProgram *ir, const char *path, bool debug);

/* a64.c */
size_t a64_branch(BackendContext *ctx, int condition);
void a64_frame(BackendContext *ctx, int kind, Reg r, uint32_t raw);
void a64_frame_raw(BackendContext *ctx, int kind, unsigned rt, uint32_t raw);
void a64_immediate(BackendContext *ctx, unsigned rd, uint64_t n);
void a64_patch(BackendContext *ctx, size_t at, size_t destination);
void a64_sp_adjust(BackendContext *ctx, int64_t bytes);
void a64_sp_offset(BackendContext *ctx, int kind, unsigned rt, uint32_t offset);
void a64_word(BackendContext *ctx, uint32_t instruction);
/* rv64.c */
void rv_address(BackendContext *c,unsigned d,unsigned base,int64_t offset);
void rv_alu(BackendContext *c,int op,Reg dest,Reg source);
void rv_b(BackendContext *c,unsigned a,unsigned b,unsigned f3,int offset);
size_t rv_branch(BackendContext *c,int cond);
void rv_call(BackendContext *c,unsigned symbol);
size_t rv_canary_check(BackendContext *c);
void rv_canary_prologue(BackendContext *c);
void rv_compare(BackendContext *c,unsigned a,unsigned b);
void rv_copy(BackendContext *c,uint32_t size);
void rv_enter(BackendContext *c);
void rv_extend(BackendContext *c,unsigned bits,bool sign);
void rv_float_compare(BackendContext *c,bool f32,unsigned op);
void rv_fp_bits(BackendContext *c,bool to_float,bool f32,unsigned d,unsigned s);
void rv_i(BackendContext *c,unsigned op,unsigned rd,unsigned rs,int64_t imm,unsigned f3);
void rv_imm(BackendContext *c,unsigned d,uint64_t value);
void rv_memory(BackendContext *c,bool store,unsigned reg,unsigned base,int64_t offset,unsigned f3,bool floating);
void rv_move(BackendContext *c,unsigned d,unsigned s);
void rv_multiply(BackendContext *c,bool checked,bool sign);
void rv_patch(BackendContext *c,size_t at,size_t destination);
void rv_pop(BackendContext *c,Reg r);
void rv_push(BackendContext *c,Reg r);
void rv_r(BackendContext *c,unsigned op,unsigned rd,unsigned rs,unsigned rt,unsigned f3,unsigned f7);
void rv_return(BackendContext *c);
void rv_round(BackendContext *c,bool f32,unsigned rm,unsigned out,unsigned in,unsigned t1,unsigned t2,unsigned tx);
unsigned rv_round_mode(DynMathIntrinsic kind);
void rv_set(BackendContext *c,Cond cond);
void rv_symbol(BackendContext *c,unsigned d,unsigned symbol,int64_t addend,bool got);
void rv_unix_stack_alloc(BackendContext *c, uint64_t total);
/* rv32.c */
void r32_a_to_float(BackendContext *c);
void r32_alu(BackendContext *c, int op, Reg to, Reg from);
void r32_argument_load(BackendContext *c, int cls, uint32_t offset);
void r32_argument_to_a(BackendContext *c, int cls);
size_t r32_branch(BackendContext *c, int cond);
void r32_call_stack(BackendContext *c, uint32_t offset);
void r32_compare(BackendContext *c, Reg left, Reg right);
void r32_copy(BackendContext *c, uint32_t size);
void r32_divide(BackendContext *c, bool sign, bool remainder);
void r32_drop(BackendContext *c, unsigned count);
void r32_enter(BackendContext *c);
void r32_extend(BackendContext *c, unsigned bits, bool sign);
void r32_float_arithmetic(BackendContext *c, bool f32, int op);
void r32_float_compare(BackendContext *c, bool f32, unsigned op);
void r32_float_convert(BackendContext *c, bool from32);
void r32_float_operands(BackendContext *c, bool f32);
void r32_float_remainder(BackendContext *c, bool f32);
void r32_float_result(BackendContext *c, bool f32);
void r32_float_to_int(BackendContext *c, bool f32, bool unsigned64);
void r32_immediate(BackendContext *c, Reg r, uint64_t n);
void r32_int_to_float(BackendContext *c, bool f32, bool unsigned64);
void r32_lea(BackendContext *c, Reg r, uint32_t offset);
void r32_li(BackendContext *c, unsigned d, uint32_t value);
void r32_load(BackendContext *c, Reg r, uint32_t offset);
void r32_load_value(BackendContext *c, unsigned bits, bool sign);
void r32_local_address(BackendContext *c, Reg r, unsigned symbol, size_t offset);
void r32_move(BackendContext *c, Reg to, Reg from);
void r32_multiply(BackendContext *c, bool checked, bool sign);
void r32_pair_to_fp(BackendContext *c, unsigned f, unsigned lo, unsigned hi);
void r32_peek(BackendContext *c, Reg r, unsigned slot);
void r32_pop(BackendContext *c, Reg r);
void r32_push(BackendContext *c, Reg r);
void r32_reset_stack(BackendContext *c);
void r32_return(BackendContext *c);
void r32_runtime_arguments(BackendContext *c, unsigned runtime);
void r32_scale(BackendContext *c, Reg r, uint32_t n);
void r32_set(BackendContext *c, Cond cond);
void r32_shift(BackendContext *c, Reg r, int kind);
void r32_stack_store(BackendContext *c, uint32_t from, uint32_t to, uint32_t bytes);
void r32_store(BackendContext *c, Reg r, uint32_t offset);
void r32_store_value(BackendContext *c, unsigned bits);
void r32_string_arguments(BackendContext *c, size_t offset, size_t length);
void r32_symbol_address(BackendContext *c, Reg r, unsigned symbol);
void r32_test(BackendContext *c, Reg r);
void r32_unary(BackendContext *c, int op);
void r32_zero(BackendContext *c, Reg r);
void r32_zero_fill(BackendContext *c, uint32_t size);
/* t32.c */
void t16(BackendContext *c, unsigned h);
void t32_a_to_float(BackendContext *c);
void t32_add_imm(BackendContext *c, unsigned d, unsigned n, int64_t value);
void t32_alu(BackendContext *c, int op, Reg to, Reg from);
void t32_argument_load(BackendContext *c, int cls, uint32_t offset);
void t32_argument_to_a(BackendContext *c, int cls);
size_t t32_branch(BackendContext *c, int cond);
void t32_call(BackendContext *c, unsigned symbol);
void t32_call_result(BackendContext *c, DynType type, bool descriptor_type, bool wide);
void t32_call_stack(BackendContext *c, uint32_t offset);
void t32_compare(BackendContext *c, Reg left, Reg right);
void t32_copy(BackendContext *c, uint32_t size);
void t32_divide(BackendContext *c, bool sign, bool remainder);
void t32_dp(BackendContext *c, unsigned op, bool s, unsigned d, unsigned n, unsigned m, unsigned type, unsigned amount);
void t32_dpi(BackendContext *c, unsigned op, bool s, unsigned d, unsigned n, unsigned e);
void t32_drop(BackendContext *c, unsigned count);
void t32_enter(BackendContext *c);
void t32_extend(BackendContext *c, unsigned bits, bool sign);
void t32_float_arithmetic(BackendContext *c, bool f32, int op);
void t32_float_compare(BackendContext *c, bool f32, unsigned op);
void t32_float_convert(BackendContext *c, bool from32);
void t32_float_operands(BackendContext *c, bool f32);
void t32_float_remainder(BackendContext *c, bool f32);
void t32_float_result(BackendContext *c, bool f32);
void t32_float_to_int(BackendContext *c, bool f32, bool unsigned64);
void t32_frame(BackendContext *c, unsigned kind, unsigned t, uint32_t offset);
void t32_from_s(BackendContext *c, unsigned r, unsigned s);
unsigned t32_high(BackendContext *c, Reg r, unsigned scratch);
void t32_immediate(BackendContext *c, Reg r, uint64_t n);
void t32_int_to_float(BackendContext *c, bool f32, bool unsigned64);
size_t t32_jump(BackendContext *c);
void t32_land(BackendContext *c, size_t at);
void t32_lea(BackendContext *c, Reg r, uint32_t offset);
void t32_li(BackendContext *c, unsigned d, uint32_t value);
void t32_load(BackendContext *c, Reg r, uint32_t offset);
void t32_load_value(BackendContext *c, unsigned bits, bool sign);
void t32_local_address(BackendContext *c, Reg r, unsigned symbol, size_t offset);
void t32_mem(BackendContext *c, unsigned kind, unsigned t, unsigned n, int64_t offset);
int t32_modimm(uint32_t v);
void t32_move(BackendContext *c, Reg to, Reg from);
void t32_multiply(BackendContext *c, bool checked, bool sign);
void t32_mv(BackendContext *c, unsigned d, unsigned m);
void t32_patch(BackendContext *c, size_t at, size_t destination);
void t32_peek(BackendContext *c, Reg r, unsigned slot);
void t32_pop(BackendContext *c, Reg r);
void t32_push(BackendContext *c, Reg r);
void t32_release_bank(BackendContext *c);
void t32_reset_stack(BackendContext *c);
void t32_return(BackendContext *c);
void t32_return_registers(BackendContext *c, DynType type, bool wide);
void t32_runtime_arguments(BackendContext *c, unsigned runtime);
void t32_scale(BackendContext *c, Reg r, uint32_t n);
void t32_set(BackendContext *c, Cond cond);
void t32_shift(BackendContext *c, Reg r, int kind);
void t32_shift_imm(BackendContext *c, unsigned type, unsigned d, unsigned m, unsigned amount);
size_t t32_skip(BackendContext *c, unsigned cond);
void t32_stack_store(BackendContext *c, uint32_t from, uint32_t to, uint32_t bytes);
void t32_store(BackendContext *c, Reg r, uint32_t offset);
void t32_store_value(BackendContext *c, unsigned bits);
void t32_string_arguments(BackendContext *c, size_t offset, size_t length);
void t32_symbol(BackendContext *c, unsigned d, unsigned symbol, int64_t addend);
void t32_symbol_address(BackendContext *c, Reg r, unsigned symbol);
void t32_test(BackendContext *c, Reg r);
void t32_to_d(BackendContext *c, unsigned d, unsigned lo, unsigned hi);
void t32_to_s(BackendContext *c, unsigned s, unsigned r);
void t32_trap(BackendContext *c);
void t32_unary(BackendContext *c, int op);
void t32_vmem(BackendContext *c, bool load, bool dbl, unsigned v, unsigned n, int64_t offset);
void t32_zero_fill(BackendContext *c, uint32_t size);
void t32w(BackendContext *c, unsigned h1, unsigned h2);
/* isa.c */
void a64_unix_stack_alloc(BackendContext *ctx, uint64_t total);
void bare_stack_check(BackendContext *ctx, uint32_t bytes);
size_t canary_emit_check(BackendContext *ctx);
void canary_emit_prologue(BackendContext *ctx);
bool isa_align_call(BackendContext *ctx);
void isa_alu(BackendContext *ctx, int op, Reg to, Reg from);
Reg isa_argument(BackendContext *ctx, unsigned n);
void isa_argument_load(BackendContext *ctx, int cls, uint32_t offset);
void isa_argument_to_a(BackendContext *ctx, int cls);
size_t isa_branch(BackendContext *ctx, int condition);
void isa_call_stack(BackendContext *ctx, uint32_t offset);
void isa_call_symbol(BackendContext *ctx, unsigned symbol);
void isa_compare(BackendContext *ctx, Reg left, Reg right);
void isa_copy(BackendContext *ctx, uint32_t size);
void isa_divide(BackendContext *ctx, bool sign, bool remainder);
void isa_drop(BackendContext *ctx, unsigned count);
void isa_enter(BackendContext *ctx);
void isa_extend(BackendContext *ctx, unsigned bits, bool sign);
void isa_float_arithmetic(BackendContext *ctx, bool f32, int op);
void isa_float_compare(BackendContext *ctx, bool f32, unsigned op);
void isa_float_convert(BackendContext *ctx, bool from32);
void isa_float_operands(BackendContext *ctx, bool f32);
void isa_float_result(BackendContext *ctx, bool f32);
void isa_float_to_int(BackendContext *ctx, bool f32, bool unsigned64);
void isa_immediate(BackendContext *ctx, Reg r, uint64_t n);
void isa_int_to_float(BackendContext *ctx, bool f32, bool unsigned64);
void isa_jump_back(BackendContext *ctx, size_t destination);
void isa_lea(BackendContext *ctx, Reg r, uint32_t offset);
void isa_load(BackendContext *ctx, Reg r, uint32_t offset);
void isa_load_value(BackendContext *ctx, unsigned bits, bool sign);
void isa_local_address(BackendContext *ctx, Reg r, unsigned symbol, size_t offset);
void isa_math(BackendContext *ctx, DynMathIntrinsic kind, DynType type);
bool isa_math_supported(BackendContext *ctx, DynMathIntrinsic kind, DynType type);
void isa_move(BackendContext *ctx, Reg to, Reg from);
void isa_multiply(BackendContext *ctx, bool checked, bool sign);
Cond isa_overflow_condition(BackendContext *ctx, int op, bool sign);
void isa_patch(BackendContext *ctx, size_t at, size_t destination);
void isa_peek(BackendContext *ctx, Reg r, unsigned slot);
void isa_push(BackendContext *ctx, Reg r);
void isa_release(BackendContext *ctx, uint32_t bytes);
void isa_reserve(BackendContext *ctx, uint32_t bytes);
void isa_reset_stack(BackendContext *ctx);
void isa_return(BackendContext *ctx);
void isa_scale(BackendContext *ctx, Reg r, uint32_t n);
void isa_set(BackendContext *ctx, Cond condition);
void isa_shift(BackendContext *ctx, Reg r, int kind);
unsigned isa_slot(BackendContext *ctx);
void isa_stack_store(BackendContext *ctx, uint32_t from, uint32_t to, uint32_t bytes);
void isa_store(BackendContext *ctx, Reg r, uint32_t offset);
void isa_store_value(BackendContext *ctx, unsigned bits);
void isa_string_arguments(BackendContext *ctx, size_t offset, size_t length);
void isa_symbol_address(BackendContext *ctx, Reg r, unsigned symbol);
void isa_test(BackendContext *ctx, Reg r);
void isa_tls_address_reg(BackendContext *ctx, unsigned d, unsigned symbol);
void isa_trap(BackendContext *ctx);
void isa_unalign_call(BackendContext *ctx, bool padded);
void isa_unary(BackendContext *ctx, int op);
void isa_zero(BackendContext *ctx, Reg r);
void isa_zero_fill(BackendContext *ctx, uint32_t size);
void x86_stack_adjust(BackendContext *ctx, int64_t value);
void x86_unix_stack_alloc(BackendContext *ctx, uint64_t total);
/* coff.c */
bool write_coff(BackendContext *ctx, const char *path, const Elf64_Sym *symbols, unsigned symbol_count, const char *strings, const BackendDwarfOutput *debug);
/* macho.c */
bool write_macho(BackendContext *ctx, const char *path, const Elf64_Sym *symbols, unsigned symbol_count, const char *strings, BackendDwarfOutput *debug);

typedef struct { uint32_t size, alignment, height; bool known; } LayoutEntry;
enum { RV32_SPLIT = 64, T32_STACK_STARTED = 1u << 16 };
enum { SSA_UNSUPPORTED, SSA_EMITTED, SSA_FAILED };
typedef bool (*SsaDriverLoopFn)(void *arg);
extern DYN_THREAD_LOCAL bool backend_rv_variadic;
extern DYN_THREAD_LOCAL bool backend_winarm_variadic;
extern DYN_THREAD_LOCAL const DynIrProgram *layout_program;
extern DYN_THREAD_LOCAL LayoutEntry *layout_structs;
extern DYN_THREAD_LOCAL uint32_t *layout_offsets;

/* driver.c helpers shared with SSA */
bool a64_struct_hfa(const DynIrProgram *ir,DynType type,DynType *element,unsigned *count);
bool abi_assign(const BackendContext *ctx,const DynIrProgram *ir,DynType type,unsigned *gp,unsigned *fp,AbiPart *parts,unsigned *count,unsigned capacity,bool *indirect);
bool abi_memory(const BackendContext *ctx,const DynIrProgram *ir,DynType type);
bool abi_supported(const DynIrProgram *ir,DynType type);
bool abi_value(const DynIrProgram *ir,DynType type,unsigned *parts,unsigned cls[2]);
bool aggregate(const DynIrProgram *ir, DynType t);
bool array_parts(const DynIrProgram *ir,DynType type,uint32_t offset,ArrayPart *out,unsigned *count,unsigned depth);
int asm_parameter_register(const BackendContext *ctx, uint32_t index);
bool constant_bits(BackendContext *ctx, const DynIrProgram *ir, const DynIrExpr *e, uint64_t *bits, unsigned depth);
bool descriptor(DynType t);
bool fallible_reg_return(const BackendContext *ctx, const DynIrProgram *ir, DynType type, uint32_t *size_out);
bool field_offset(const DynIrProgram *ir,DynType type,uint32_t field,uint32_t *offset);
uint64_t float_cast_high(bool f32, DynType to);
uint64_t float_cast_low(bool f32, DynType to);
bool float_type(DynType t);
bool fold_integer(const DynIrProgram *ir, const DynIrExpr *e, uint64_t *value, unsigned depth);
bool frame_layout(const DynIrProgram *ir, DynType type, uint32_t *size, uint32_t *alignment, unsigned depth);
const char *function_name(const DynIrFunction *f);
bool grow_relocations(Elf64_Rela **items, size_t *capacity);
void guard(BackendContext *ctx, const DynIrFunction *f, Cond success, unsigned check);
void incoming_part(BackendContext *ctx, AbiPart *part, uint32_t *cursor);
bool int128_type(DynType t);
unsigned integer_bits(DynType t);
uint64_t integer_maximum(DynType to);
uint64_t integer_minimum(DynType to);
bool integer_type(DynType t);
bool layout(const DynIrProgram *ir, DynType type, uint32_t *size, uint32_t *alignment, unsigned depth);
void layout_cache_begin(const DynIrProgram *ir);
void layout_cache_end(void);
size_t literal(BackendContext *ctx, const char *s, size_t length);
size_t literal_hashed(BackendContext *ctx, const char *s, size_t length, uint32_t hash);
size_t literal_store(BackendContext *ctx, const char *s, size_t length);
void rodata_record_chunk(BackendContext *ctx, size_t offset, size_t size, uint32_t align);
unsigned memory_bits(DynType type);
bool pair_value(DynType t);
bool payload_enum(const DynIrProgram *ir,DynType t);
void profile_write_argument(BackendContext *ctx);
bool raw_aggregate(const DynIrProgram *ir,DynType t);
const char *report_name(const DynIrFunction *f);
size_t rodata_words(BackendContext *ctx, const char *bytes, size_t length);
void rv32_call_result(BackendContext *ctx, DynType type);
void rv32_return_registers(BackendContext *ctx, DynType type);
bool scalar(const DynIrProgram *ir, DynType t);
bool signed_scalar(DynType type);
uint32_t stack_slot(const BackendContext *ctx, AbiPart *part, uint32_t *cursor);
uint32_t stack_width(const BackendContext *ctx, const AbiPart *part);
DynType storage_type(const DynIrProgram *ir, DynType t);
bool trace_row(BackendContext *ctx, size_t pc, unsigned line);
void trace_start_argument(BackendContext *ctx);
void trace_start_call(BackendContext *ctx);
bool type_has_array(const DynIrProgram *ir, DynType type, unsigned depth);
bool value_type(const DynIrProgram *ir, DynType t);
bool wide_scalar(BackendContext *ctx, DynType type);

/* SSA entry points called by driver.c */
size_t asm_lines(const DynIrString *text, const char **lines, size_t *lengths, size_t capacity);
uint64_t asm_named_registers(const BackendContext *ctx, const AsmBlock *block, uint64_t *written);
void asm_operands(BackendContext *ctx, const DynIrProgram *ir, const DynIrExpr *e, AsmHoleInfo *infos, uint32_t *symbols, AsmHoleValue *values);
bool asm_place(BackendContext *ctx, const DynIrProgram *ir, DynExprId expression, const AsmHoleInfo *infos, const AsmHoleValue *values, const uint32_t *symbols, size_t limit);
uint8_t asm_target_arch(const BackendContext *ctx);
bool ssa_finalize_cold_text(BackendContext *ctx);
int ssa_function(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, const DynIrFunction *f);
void ssa_precompute_const_enum_tags(BackendContext *ctx, const DynIrProgram *ir);
bool ssa_global_initializer(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir);
void ssa_pipeline_done(BackendContext *ctx, size_t index);
bool ssa_pipeline_run(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, SsaDriverLoopFn drive, void *arg);
void ssa_pipeline_stop(BackendContext *ctx);
void ssa_pipeline_wait(BackendContext *ctx, size_t index);

#endif
