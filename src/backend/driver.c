/* Native x86-64 and AArch64 Linux ELF emitter for checked Dyn IR (debug builds). */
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
/* Ensures capacity for total bytes; failure marks the buffer. */
static bool reserve(Bytes *b, size_t total) {
  if (total <= b->capacity) return true;
  if (b->failed || total > LIMIT) { b->failed = true; return false; }
  size_t capacity = b->capacity ? b->capacity : 65536;
  while (capacity < total) capacity = capacity > LIMIT / 2 ? LIMIT : capacity * 2;
  unsigned char *data = realloc(b->data, capacity);
  if (!data) { b->failed = true; return false; }
  b->data = data; b->capacity = capacity;
  return true;
}
/* Aggregate per-function worker timings; disabled builds do not read clocks. */
static double backend_timing(const DynContext *context, struct timespec *start) {
  if (!context->timings) return 0;
  struct timespec now = dyn_timing_start(context);
  double ms = (now.tv_sec - start->tv_sec) * 1000.0 + (now.tv_nsec - start->tv_nsec) / 1000000.0;
  *start = now;
  return ms;
}
static const char *const runtime_names[] = {"dyn_panic", "dyn_trace_start", "dyn_trace_pop", "dyn_unwind_set", "dyn_unwind_link", "dyn_unwind_unlink", "dyn_unwind_continue", "fmod", "fmodf", "dyn_syscall6", "__chkstk", "dyn_check_failed",
  "dyn_rv32_divide", "dyn_rv32_multiply", "dyn_rv32_int_to_float", "dyn_rv32_float_to_int", "dyn_stack_overflow",
  "dyn_soft_f32_add", "dyn_soft_f32_sub", "dyn_soft_f32_mul", "dyn_soft_f32_div", "dyn_soft_f32_rem", "dyn_soft_f32_eq", "dyn_soft_f32_ne", "dyn_soft_f32_lt", "dyn_soft_f32_le", "dyn_soft_f32_gt", "dyn_soft_f32_ge", "dyn_soft_f32_unordered", "dyn_soft_i64_to_f32", "dyn_soft_f32_to_i64", "dyn_soft_u64_to_f32", "dyn_soft_f32_to_u64", "dyn_soft_f64_add", "dyn_soft_f64_sub", "dyn_soft_f64_mul", "dyn_soft_f64_div", "dyn_soft_f64_rem", "dyn_soft_f64_eq", "dyn_soft_f64_ne", "dyn_soft_f64_lt", "dyn_soft_f64_le", "dyn_soft_f64_gt", "dyn_soft_f64_ge", "dyn_soft_f64_unordered", "dyn_soft_i64_to_f64", "dyn_soft_f64_to_i64", "dyn_soft_u64_to_f64", "dyn_soft_f64_to_u64", "dyn_soft_f32_to_f64", "dyn_soft_f64_to_f32", "dyn_stack_limit", "__dyn_stack_limit", "dyn_profile_write", "_tls_index", "_tlv_bootstrap", "__stack_chk_fail", "__stack_chk_guard"};
/* Thumb-2 names of the 32-bit helpers, in the same order. */
static const char *const t32_runtime_names[] = {"dyn_t32_divide", "dyn_t32_multiply", "dyn_t32_int_to_float", "dyn_t32_float_to_int"};
#define RUNTIME_COUNT 58
enum { RUNTIME_CHKSTK = 10, RUNTIME_CHECK_FAILED = 11, RUNTIME_RV32_DIVIDE, RUNTIME_RV32_MULTIPLY,
       RUNTIME_RV32_INT_TO_FLOAT, RUNTIME_RV32_FLOAT_TO_INT, RUNTIME_STACK_OVERFLOW,
       RUNTIME_SOFT_F32_ADD, RUNTIME_SOFT_F32_SUB, RUNTIME_SOFT_F32_MUL, RUNTIME_SOFT_F32_DIV, RUNTIME_SOFT_F32_REM, RUNTIME_SOFT_F32_EQ, RUNTIME_SOFT_F32_NE, RUNTIME_SOFT_F32_LT, RUNTIME_SOFT_F32_LE, RUNTIME_SOFT_F32_GT, RUNTIME_SOFT_F32_GE, RUNTIME_SOFT_F32_UNORDERED, RUNTIME_SOFT_I64_TO_F32, RUNTIME_SOFT_F32_TO_I64, RUNTIME_SOFT_U64_TO_F32, RUNTIME_SOFT_F32_TO_U64, RUNTIME_SOFT_F64_ADD, RUNTIME_SOFT_F64_SUB, RUNTIME_SOFT_F64_MUL, RUNTIME_SOFT_F64_DIV, RUNTIME_SOFT_F64_REM, RUNTIME_SOFT_F64_EQ, RUNTIME_SOFT_F64_NE, RUNTIME_SOFT_F64_LT, RUNTIME_SOFT_F64_LE, RUNTIME_SOFT_F64_GT, RUNTIME_SOFT_F64_GE, RUNTIME_SOFT_F64_UNORDERED, RUNTIME_SOFT_I64_TO_F64, RUNTIME_SOFT_F64_TO_I64, RUNTIME_SOFT_U64_TO_F64, RUNTIME_SOFT_F64_TO_U64, RUNTIME_SOFT_F32_TO_F64, RUNTIME_SOFT_F64_TO_F32, RUNTIME_STACK_LIMIT,
       RUNTIME_STACK_LIMIT_VALUE, RUNTIME_PROFILE_WRITE, RUNTIME_TLS_INDEX, RUNTIME_TLV_BOOTSTRAP,
       RUNTIME_STACK_CHK_FAIL, RUNTIME_STACK_CHK_GUARD };
_Static_assert(RUNTIME_STACK_CHK_GUARD + 1 == RUNTIME_COUNT, "runtime_names and its enum disagree");
enum { SHNDX_TDATA = 0xff01, SHNDX_TBSS = 0xff02 };
_Static_assert(sizeof(runtime_names) / sizeof(runtime_names[0]) == RUNTIME_COUNT, "runtime_names and RUNTIME_COUNT disagree");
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
  bool report; /* false: the caller selects another backend silently */
  bool vectorize, optimization_remarks;
  bool byte_fill; /* constant fills of global byte arrays become one fill */
  bool bmi2; /* Host-selected flag-preserving variable shifts. */
  bool sse41, fma, avx2; /* Selected x86 scalar/vector extensions. */
  bool rv64;
  bool rv32; /* RV32 pairs each 64-bit model register (rv32.inc) */
  bool t32; /* Thumb-2 (ARMv7E-M) with the same 32-bit model (t32.inc) */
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
#define backend_report(ctx, ...) do { if ((ctx)->report) fprintf(stderr, __VA_ARGS__); } while (0)
static void byte(BackendContext *ctx, unsigned x) {
  if (ctx->text.n < ctx->text.capacity || reserve(&ctx->text, ctx->text.n + 1))
    ctx->text.data[ctx->text.n++] = (unsigned char)x;
}
static void code(BackendContext *ctx, const unsigned char *p, size_t n) { while (n--) byte(ctx, *p++); }
#define CODE(...) do { const unsigned char p[] = {__VA_ARGS__}; code(ctx, p, sizeof(p)); } while (0)
static void word(BackendContext *ctx, uint32_t n) {
  for (unsigned i = 0; i < 4; ++i) byte(ctx, n >> (8 * i));
}
static void immediate(BackendContext *ctx, uint64_t n) {
  for (unsigned i = 0; i < 8; ++i) byte(ctx, (unsigned)(n >> (8 * i)));
}
static void patch_word(BackendContext *ctx, size_t offset, uint32_t n) {
  if (offset > ctx->text.n || ctx->text.n - offset < 4) { ctx->text.failed = true; return; }
  for (unsigned i = 0; i < 4; ++i) ctx->text.data[offset + i] = (unsigned char)(n >> (8 * i));
}
static uint64_t bytes_hash(const char *s, size_t length) {
  return dyn_hash_bytes(UINT64_C(1469598103934665603), s, length);
}
static size_t literal_store(BackendContext *ctx, const char *s, size_t length);
/* ---- Emission shards ----

   A pipeline worker emits a function into a context of its own whose text
   starts at offset zero. What only the whole object can number is named
   within the shard: read-only data by piece, through a placeholder symbol
   or a tagged addend of rodata symbol 1; runtime functions by a placeholder
   symbol; RISC-V anchors by their index in the shard. ssa_shard_merge gives
   each its place when the driver reaches the function, in the order serial
   emission would have used. */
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
/* The rodata addend that names the start of piece. */
static int64_t shard_tag(uint32_t piece) { return SHARD_TAG + ((int64_t)piece << 32); }
static size_t shard_piece(BackendContext *ctx, const char *s, size_t length, uint32_t align, bool raw) {
  SsaShard *shard = ctx->shard;
  if (shard->piece_count == shard->piece_capacity) {
    uint32_t capacity = shard->piece_capacity ? 2 * shard->piece_capacity : 64;
    void *grown = realloc(shard->pieces, capacity * sizeof(*shard->pieces));
    if (!grown) { ctx->rodata.failed = true; return 0; }
    shard->pieces = grown; shard->piece_capacity = capacity;
  }
  if (length > shard->byte_capacity - shard->byte_count) {
    size_t capacity = shard->byte_capacity ? 2 * shard->byte_capacity : 4096;
    while (capacity - shard->byte_count < length) capacity *= 2;
    char *grown = realloc(shard->bytes, capacity);
    if (!grown) { ctx->rodata.failed = true; return 0; }
    shard->bytes = grown; shard->byte_capacity = capacity;
  }
  memcpy(shard->bytes + shard->byte_count, s, length);
  uint32_t hash = raw ? 0u : (uint32_t)bytes_hash(s, length);
  shard->pieces[shard->piece_count] = (struct SsaShardPiece){shard->byte_count, length, hash, (uint16_t)align, raw};
  shard->byte_count += length;
  return (size_t)shard_tag(shard->piece_count++);
}
static bool tree_dwarf_prologue(BackendContext *ctx, size_t pc) {
  if (!ctx->dwarf) return true;
  if (ctx->shard) { ctx->shard->prologue_pc = (uint32_t)pc; return true; }
  return backend_dwarf_prologue(ctx->dwarf, pc);
}
static bool tree_dwarf_epilogue(BackendContext *ctx, size_t pc) {
  if (!ctx->dwarf) return true;
  if (!ctx->shard) return backend_dwarf_epilogue(ctx->dwarf, pc);
  SsaShard *sh = ctx->shard;
  if (sh->epilogue_count == sh->epilogue_capacity) {
    uint32_t cap = sh->epilogue_capacity ? 2 * sh->epilogue_capacity : 16;
    uint32_t *grown = realloc(sh->epilogues, cap * sizeof(*grown));
    if (!grown) { ctx->text.failed = true; return false; }
    sh->epilogues = grown; sh->epilogue_capacity = cap;
  }
  sh->epilogues[sh->epilogue_count++] = (uint32_t)pc;
  return true;
}
static bool literal_rehash(BackendContext *ctx, size_t capacity) {
  struct StoredString *grown = calloc(capacity, sizeof(*grown));
  if (!grown) return false;
  size_t mask = capacity - 1;
  for (size_t i = 0; i < ctx->string_capacity; ++i) {
    if (!ctx->strings[i].length) continue;
    size_t j = (size_t)ctx->strings[i].hash & mask;
    while (grown[j].length) j = (j + 1) & mask;
    grown[j] = ctx->strings[i];
  }
  free(ctx->strings); ctx->strings = grown; ctx->string_capacity = capacity;
  return true;
}
static size_t literal_hashed(BackendContext *ctx, const char *s, size_t length, uint32_t hash) {
  if (!length) return 0;
  if (ctx->shard) return shard_piece(ctx, s, length, 1, false);
  if (2 * (ctx->string_count + 1) > ctx->string_capacity) {
    size_t capacity = ctx->string_capacity ? 2 * ctx->string_capacity : 1024;
    if (!literal_rehash(ctx, capacity)) return literal_store(ctx, s, length);
  }
  size_t mask = ctx->string_capacity - 1, j = (size_t)hash & mask;
  for (; ctx->strings[j].length; j = (j + 1) & mask) {
    if (ctx->strings[j].hash == hash && ctx->strings[j].length == length) {
      size_t at = ctx->strings[j].offset;
      if (at + length <= ctx->rodata.n && !memcmp(ctx->rodata.data + at, s, length)) return at;
    }
  }
  size_t at = literal_store(ctx, s, length);
  if (!ctx->rodata.failed) {
    static const char nul = 0;
    literal_store(ctx, &nul, 1);
  }
  if (!ctx->rodata.failed) {
    ctx->strings[j].offset = at;
    ctx->strings[j].length = (uint32_t)length;
    ctx->strings[j].hash = hash;
    ++ctx->string_count;
  }
  return at;
}
static size_t literal(BackendContext *ctx, const char *s, size_t length) {
  if (!length) return 0;
  if (ctx->shard) return shard_piece(ctx, s, length, 1, false);
  return literal_hashed(ctx, s, length, (uint32_t)bytes_hash(s, length));
}
static size_t literal_store(BackendContext *ctx, const char *s, size_t length) {
  size_t offset = ctx->rodata.n;
  if (length > LIMIT - ctx->rodata.n || !reserve(&ctx->rodata, ctx->rodata.n + length)) { ctx->rodata.failed = true; return 0; }
  if (length) memcpy(ctx->rodata.data + ctx->rodata.n, s, length);
  ctx->rodata.n += length;
  return offset;
}
/* Raw words in read-only data at a 4-byte boundary, never shared. */
static size_t rodata_words(BackendContext *ctx, const char *bytes, size_t length) {
  if (ctx->shard) return shard_piece(ctx, bytes, length, 4, true);
  static const char zeros[4] = {0};
  if (ctx->rodata.n & 3) literal_store(ctx, zeros, 4 - (ctx->rodata.n & 3));
  return literal_store(ctx, bytes, length);
}
static bool grow_relocations(Elf64_Rela **items, size_t *capacity) {
  size_t next = *capacity ? *capacity * 2 : 4096;
  if (next > LIMIT / sizeof(Elf64_Rela)) return false;
  Elf64_Rela *grown = realloc(*items, next * sizeof(**items));
  if (!grown) return false;
  *items = grown; *capacity = next;
  return true;
}
static void relocate(BackendContext *ctx, unsigned symbol, unsigned type, int64_t addend) {
  if (ctx->relocation_count == ctx->relocation_capacity &&
      !grow_relocations(&ctx->relocations, &ctx->relocation_capacity)) {
    ctx->relocation_failed = true; return;
  }
  ctx->relocations[ctx->relocation_count++] = (Elf64_Rela){.r_offset = ctx->text.n,
      .r_info = ELF64_R_INFO(symbol, type), .r_addend = addend};
}
static void isa_call_symbol(BackendContext *ctx, unsigned symbol);
static void r32_runtime_arguments(BackendContext *c, unsigned runtime);
static void t32_runtime_arguments(BackendContext *c, unsigned runtime);
static unsigned runtime_symbol(BackendContext *ctx, unsigned runtime) {
  if (!ctx->runtime_index[runtime]) ctx->runtime_index[runtime] = (unsigned)(ctx->runtime_base + ctx->runtime_count++);
  return ctx->runtime_index[runtime];
}
static void runtime_call(BackendContext *ctx, unsigned runtime) {
  if (ctx->rv32) r32_runtime_arguments(ctx, runtime);
  if (ctx->t32) t32_runtime_arguments(ctx, runtime);
  isa_call_symbol(ctx, runtime_symbol(ctx, runtime));
}
static bool unix_stack_hardening(const BackendContext *ctx) {
  return !ctx->win64 && !ctx->winarm64 && !ctx->bare_stack_limit &&
         !ctx->bare_stack_checks && !ctx->rv32 && !ctx->t32;
}
static bool type_has_array(const DynIrProgram *ir, DynType type, unsigned depth) {
  if (depth > 32) return false;
  if (dyn_type_is_array(type)) return true;
  if (dyn_type_is_struct(type)) {
    size_t idx = type - DYN_TYPE_STRUCT_BASE;
    if (idx >= ir->struct_count) return false;
    const DynIrStruct *rec = &ir->structs[idx];
    for (uint32_t i = 0; i < rec->field_count && (uint64_t)rec->field_start + i < ir->field_count; ++i)
      if (type_has_array(ir, ir->fields[rec->field_start + i].type, depth + 1)) return true;
    return false;
  }
  if (dyn_type_is_enum(type)) {
    size_t idx = type - DYN_TYPE_ENUM_BASE;
    if (idx >= ir->enum_count) return false;
    const DynIrEnum *en = &ir->enums[idx];
    for (uint32_t i = 0; i < en->variant_count && (uint64_t)en->variant_start + i < ir->variant_count; ++i)
      if (ir->variants[en->variant_start + i].payload_type != DYN_TYPE_VOID &&
          type_has_array(ir, ir->variants[en->variant_start + i].payload_type, depth + 1))
        return true;
    return false;
  }
  return false;
}
/* Debug builds: code from pc on runs line, until the next row. A function's
   emission starts again from trace_row_mark, so a retried or abandoned
   emission leaves no rows behind. */
static bool trace_row(BackendContext *ctx, size_t pc, unsigned line) {
  if (!ctx->trace_table) return true;
  if (ctx->trace_row_count > ctx->trace_row_mark) {
    struct TraceRow *last = &ctx->trace_rows[ctx->trace_row_count - 1];
    if (last->line == line) return true;
    if (last->pc == pc) { last->line = line; return true; }
  }
  if (ctx->trace_row_count == ctx->trace_row_capacity) {
    size_t capacity = ctx->trace_row_capacity ? 2 * ctx->trace_row_capacity : 1024;
    void *grown = realloc(ctx->trace_rows, capacity * sizeof(*ctx->trace_rows));
    if (!grown) { ctx->text.failed = true; return false; }
    ctx->trace_rows = grown; ctx->trace_row_capacity = capacity;
  }
  ctx->trace_rows[ctx->trace_row_count++] = (struct TraceRow){(uint32_t)pc, line};
  return true;
}

#include "a64.inc"
#include "rv64.inc"
#include "rv32.inc"
#include "t32.inc"
#include "isa.inc"
#include "coff.inc"
#include "macho.inc"
static size_t align8(size_t n);
static bool constant_relocation(BackendContext *ctx,uint32_t at,unsigned symbol,int64_t addend);
/* Debug builds: main's first call is dyn_trace_start(&header). */
static void trace_start_argument(BackendContext *ctx) {
  isa_local_address(ctx, ctx->rv64 || ctx->a64 || ctx->rv32 || ctx->t32 ? R_A : ctx->win64 ? R_C : R_DI,
                    ctx->literals_symbol, ctx->trace_header);
}
/* --profile-generate: dyn_profile_write(&header) as main returns. */
static void profile_write_argument(BackendContext *ctx) {
  isa_local_address(ctx, ctx->rv64 || ctx->a64 ? R_A : R_DI, ctx->literals_symbol, ctx->profile_header);
}
static void trace_start_call(BackendContext *ctx) {
  trace_start_argument(ctx);
  runtime_call(ctx, 1);
}
/* Debug builds: function at [start, end) of .text, named "name (path:" in
   traces, with the rows emitted since trace_row_mark. */
static const char *report_name(const DynIrFunction *f);
static bool trace_function(BackendContext *ctx, const DynIrFunction *f, const DynSource *source,
                           const DynLocationIndex *locations, uint32_t start, unsigned symbol) {
  const char *path = "?"; unsigned line, column;
  dyn_location_get(locations, source, f->source_offset, &path, &line, &column);
  /* The test harness's main is dyn's, not the program's: a trace ends at
     the test function. */
  size_t path_length = path ? strlen(path) : 0, harness_length = strlen(DYN_HARNESS_FILE);
  if (path_length >= harness_length && !strcmp(path + path_length - harness_length, DYN_HARNESS_FILE) &&
      (path_length == harness_length || path[path_length - harness_length - 1] == '/'))
    return true;
  char label[4096];
  int length = snprintf(label, sizeof(label), "%s (%s:", report_name(f), path ? path : "?");
  if (length < 0) return false;
  if ((size_t)length >= sizeof(label)) length = (int)sizeof(label) - 1;
  if (ctx->trace_names_size + (size_t)length > ctx->trace_names_capacity) {
    size_t capacity = ctx->trace_names_capacity ? 2 * ctx->trace_names_capacity : 4096;
    while (capacity < ctx->trace_names_size + (size_t)length) capacity *= 2;
    char *grown = realloc(ctx->trace_names, capacity);
    if (!grown) return false;
    ctx->trace_names = grown; ctx->trace_names_capacity = capacity;
  }
  if (ctx->trace_function_count == ctx->trace_function_capacity) {
    size_t capacity = ctx->trace_function_capacity ? 2 * ctx->trace_function_capacity : 256;
    void *grown = realloc(ctx->trace_functions, capacity * sizeof(*ctx->trace_functions));
    if (!grown) return false;
    ctx->trace_functions = grown; ctx->trace_function_capacity = capacity;
  }
  if (!ctx->trace_function_count) { ctx->trace_base_symbol = symbol; ctx->trace_base_offset = start; }
  memcpy(ctx->trace_names + ctx->trace_names_size, label, (size_t)length);
  ctx->trace_functions[ctx->trace_function_count++] = (struct TraceFunction){
    start, (uint32_t)ctx->text.n, (uint32_t)ctx->trace_row_mark, (uint32_t)(ctx->trace_row_count - ctx->trace_row_mark),
    (uint32_t)ctx->trace_names_size, (uint32_t)length};
  ctx->trace_names_size += (size_t)length;
  return true;
}
/* Debug builds: the stack trace table, appended to the constants after the
   last function, and the header main hands to dyn_trace_start. The header
   holds two pointers: the first traced function and the table. The table is
   u32 words: magic "DYNT", version 1, flags (1: Thumb code addresses), the
   offsets from a frame pointer of the caller's frame pointer and of the
   return address, the first function's .text offset, .text size, function
   count, row count, name bytes; then per function {start, end, first row,
   row count, name offset, name length}, rows {pc, line}, and names. Offsets
   are from .text; a row's line holds from its pc to the next row. */
/* --profile-generate: numbers the counters of every function the object
   emits, in function order and then dyn_profile_points order, and writes
   the profile's text with a 0x01 byte for each counter's value (see
   runtime/support/profile.dyn and src/native_opt.c profile_use_read). */
static bool profile_text(BackendContext *ctx, size_t *capacity, const char *text, size_t length) {
  if (ctx->profile_layout_size + length > *capacity) {
    size_t grown = *capacity ? *capacity : 4096;
    while (grown < ctx->profile_layout_size + length) grown *= 2;
    char *bigger = realloc(ctx->profile_layout, grown);
    if (!bigger) return false;
    ctx->profile_layout = bigger;
    *capacity = grown;
  }
  memcpy(ctx->profile_layout + ctx->profile_layout_size, text, length);
  ctx->profile_layout_size += length;
  return true;
}
static bool profile_setup(BackendContext *ctx, const DynIrProgram *ir) {
  ctx->profile_point = calloc(ir->statement_count ? ir->statement_count : 1, sizeof(uint32_t));
  ctx->profile_entry = calloc(ir->function_count ? ir->function_count : 1, sizeof(uint32_t));
  ctx->profile_arm = calloc(ir->case_arm_count ? ir->case_arm_count : 1, sizeof(uint32_t));
  DynProfilePoint *points = malloc(65536 * sizeof(*points));
  size_t capacity = 0;
  bool ok = ctx->profile_point && ctx->profile_entry && ctx->profile_arm && points && profile_text(ctx, &capacity, "dyn-profile 1\n", 14);
  uint64_t next = 0;
  for (size_t i = 0; ok && i < ir->function_count; ++i) {
    const DynIrFunction *f = &ir->functions[i];
    if (!ctx->function_live[i] || !dyn_profile_instrumented(ir, f)) continue;
    uint64_t shape;
    uint32_t n = dyn_profile_points(ir, f, points, 65536, &shape);
    if (n == UINT32_MAX) continue;
    char line[64];
    const char *name = f->symbol ? f->symbol : f->name;
    int length = snprintf(line, sizeof(line), " %016llx \x01\n", (unsigned long long)shape);
    ok = profile_text(ctx, &capacity, "fn ", 3);
    /* Instance symbols have spaces: those, '%' and control bytes go as %XX. */
    for (const char *c = name; ok && *c; ++c) {
      char escape[4];
      unsigned char byte = (unsigned char)*c;
      if (byte > ' ' && byte != '%') ok = profile_text(ctx, &capacity, c, 1);
      else ok = profile_text(ctx, &capacity, escape, (size_t)snprintf(escape, sizeof(escape), "%%%02X", byte));
    }
    ok = ok && profile_text(ctx, &capacity, line, (size_t)length);
    ctx->profile_entry[i] = (uint32_t)next + 1;
    next += 1;
    for (uint32_t k = 1; ok && k < n; ++k) {
      const DynProfilePoint *p = &points[k];
      length = snprintf(line, sizeof(line), "%c%u", p->kind == DYN_PROFILE_IF ? 'i' : p->kind == DYN_PROFILE_FOR ? 'l' : 'c', k);
      ok = profile_text(ctx, &capacity, line, (size_t)length);
      for (uint32_t c = 0; ok && c < p->counters; ++c) ok = profile_text(ctx, &capacity, " \x01", 2);
      ok = ok && profile_text(ctx, &capacity, "\n", 1);
      ctx->profile_point[p->statement] = (uint32_t)next + 1;
      if (p->kind == DYN_PROFILE_CASE)
        for (uint32_t c = 0; c < p->counters; ++c)
          ctx->profile_arm[ir->statements[p->statement].case_arm_start + c] = (uint32_t)(next + c) + 1;
      next += p->counters;
    }
    if (next > LIMIT / 8) ok = false;
  }
  free(points);
  ctx->profile_counters = (uint32_t)next;
  return ok;
}
/* The header main hands dyn_profile_write, six words: the counters, their
   count, the layout text and its length, the profile's path (absolute, NUL
   terminated) and its length. */
static bool profile_header_write(BackendContext *ctx, const DynSource *source) {
  if (!ctx->profile_generate || !ctx->literals_symbol) return true;
  const char *path = source->context.optimization->profile_generate;
  size_t path_length = strlen(path), bytes = ctx->profile_layout_size + path_length + 1;
  size_t at = ctx->constants_data.n;
  if (bytes > LIMIT || at > LIMIT - bytes || !reserve(&ctx->constants_data, at + bytes)) return false;
  memcpy(ctx->constants_data.data + at, ctx->profile_layout, ctx->profile_layout_size);
  memcpy(ctx->constants_data.data + at + ctx->profile_layout_size, path, path_length + 1);
  ctx->constants_data.n = at + bytes;
  uint64_t words[6] = {0, ctx->profile_counters, 0, ctx->profile_layout_size, 0, path_length};
  memcpy(ctx->constants_data.data + ctx->profile_header, words, sizeof(words));
  return constant_relocation(ctx, ctx->profile_header, ctx->profile_symbol, 0) &&
         constant_relocation(ctx, ctx->profile_header + 16, ctx->literals_symbol, (int64_t)at) &&
         constant_relocation(ctx, ctx->profile_header + 32, ctx->literals_symbol,
                             (int64_t)(at + ctx->profile_layout_size));
}
static bool trace_table_write(BackendContext *ctx) {
  if (!ctx->trace_table || !ctx->trace_function_count || !ctx->literals_symbol) return true;
  size_t functions = ctx->trace_function_count, rows = ctx->trace_row_count;
  size_t bytes = 40 + 24 * functions + 8 * rows + ctx->trace_names_size;
  size_t at = align8(ctx->constants_data.n);
  if (bytes > LIMIT || at > LIMIT - bytes || !reserve(&ctx->constants_data, at + bytes)) return false;
  memset(ctx->constants_data.data + ctx->constants_data.n, 0, at + bytes - ctx->constants_data.n);
  ctx->constants_data.n = at + bytes;
  unsigned char *out = ctx->constants_data.data + at;
  /* Thumb frames: push {r3-r11, lr}, then r11 = sp - 4092. Every other
     target saves the caller's frame pointer at fp and the return address
     one 8-byte slot above it. */
  uint32_t header[10] = {0x544e5944u, 1, ctx->t32 ? 1u : 0u, ctx->t32 ? 4092 + 32 : 0, ctx->t32 ? 4092 + 36 : 8,
                         ctx->trace_base_offset, (uint32_t)ctx->text.n, (uint32_t)functions, (uint32_t)rows,
                         (uint32_t)ctx->trace_names_size};
  memcpy(out, header, sizeof(header));
  for (size_t i = 0; i < functions; ++i) {
    const struct TraceFunction *f = &ctx->trace_functions[i];
    uint32_t record[6] = {f->start, f->end, f->row_first, f->row_count, f->name, f->name_length};
    memcpy(out + 40 + 24 * i, record, sizeof(record));
  }
  for (size_t i = 0; i < rows; ++i) {
    uint32_t row[2] = {ctx->trace_rows[i].pc, ctx->trace_rows[i].line};
    memcpy(out + 40 + 24 * functions + 8 * i, row, sizeof(row));
  }
  if (ctx->trace_names_size) memcpy(out + 40 + 24 * functions + 8 * rows, ctx->trace_names, ctx->trace_names_size);
  uint32_t pointer = ctx->rv32 || ctx->t32 ? 4 : 8;
  return constant_relocation(ctx, ctx->trace_header, ctx->trace_base_symbol, 0) &&
         constant_relocation(ctx, ctx->trace_header + pointer, ctx->literals_symbol, (int64_t)at);
}
static bool signed_scalar(DynType type) {
  return (type >= DYN_TYPE_I8 && type <= DYN_TYPE_I64) || type == DYN_TYPE_ISIZE;
}
static bool integer_type(DynType t) {
  return (t >= DYN_TYPE_I8 && t <= DYN_TYPE_USIZE) || t == DYN_TYPE_BOOL;
}
/* Width of pointers and usize for the object being emitted. Each emission
   runs on one thread, so the width is per thread. */
static _Thread_local unsigned backend_pointer_bits = 64;
/* Variadic argument classification for the call being lowered, per thread
   so SSA preparation can run on worker threads. */
static _Thread_local bool backend_rv_variadic;
static _Thread_local bool backend_winarm_variadic;
static unsigned integer_bits(DynType t) {
  if (t == DYN_TYPE_USIZE || t == DYN_TYPE_ISIZE) return backend_pointer_bits;
  switch (t) {
  case DYN_TYPE_BOOL: return 1;
  case DYN_TYPE_I8: case DYN_TYPE_U8: return 8;
  case DYN_TYPE_I16: case DYN_TYPE_U16: return 16;
  case DYN_TYPE_I32: case DYN_TYPE_U32: return 32;
  default: return 64;
  }
}
/* Only literal integer trees are folded. Checked overflow remains in the
   emitter, preserving runtime guards and deferred cleanup. */
static bool fold_integer(const DynIrProgram *ir, const DynIrExpr *e,
                         uint64_t *value, unsigned depth) {
  if (depth > MAX_DEPTH || !integer_type(e->type)) return false;
  unsigned bits = integer_bits(e->type);
  uint64_t mask = UINT64_MAX >> (64-bits), sign = UINT64_C(1) << (bits-1);
  uint64_t a, b, result;
  if (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_CHAR || e->kind == DYN_EXPR_BOOL) {
    result = e->kind == DYN_EXPR_BOOL ? e->boolean : e->integer;
  } else {
    if (e->kind != DYN_EXPR_BINARY || e->left >= ir->expression_count ||
        e->right >= ir->expression_count || ir->expressions[e->left].type != e->type ||
        ir->expressions[e->right].type != e->type ||
        !fold_integer(ir, &ir->expressions[e->left], &a, depth+1) ||
        !fold_integer(ir, &ir->expressions[e->right], &b, depth+1)) return false;
    a &= mask; b &= mask;
    bool overflow = false;
    switch (e->op) {
    case DYN_OP_ADD:
      result = (a+b)&mask;
      overflow = signed_scalar(e->type) ? ((~(a^b)&(a^result)&sign) != 0) : b > mask-a;
      break;
    case DYN_OP_SUB:
      result = (a-b)&mask;
      overflow = signed_scalar(e->type) ? (((a^b)&(a^result)&sign) != 0) : a < b;
      break;
    case DYN_OP_MUL: {
      result = (a*b)&mask;
      uint64_t magnitude_a = a, magnitude_b = b, limit = mask;
      if (signed_scalar(e->type)) {
        magnitude_a = (a&sign) ? (0-a)&mask : a;
        magnitude_b = (b&sign) ? (0-b)&mask : b;
        limit = ((a^b)&sign) ? sign : sign-1;
      }
      overflow = magnitude_b && magnitude_a > limit/magnitude_b;
      break;
    }
    case DYN_OP_BIT_AND: result = a&b; break;
    case DYN_OP_BIT_OR: result = a|b; break;
    case DYN_OP_BIT_XOR: result = a^b; break;
    default: return false;
    }
    if (overflow && !e->wrap) return false;
  }
  result &= mask;
  if (signed_scalar(e->type) && (result&sign)) result |= ~mask;
  *value = result;
  return true;
}
static DynType storage_type(const DynIrProgram *ir, DynType t) {
  return dyn_type_is_enum(t) && t-DYN_TYPE_ENUM_BASE<ir->enum_count ? ir->enums[t-DYN_TYPE_ENUM_BASE].tag_type : t;
}
static bool payload_enum(const DynIrProgram *ir,DynType t) {
  return dyn_type_is_enum(t) && t-DYN_TYPE_ENUM_BASE<ir->enum_count && ir->enums[t-DYN_TYPE_ENUM_BASE].has_payload;
}
static bool raw_aggregate(const DynIrProgram *ir,DynType t) { return dyn_type_is_array(t)||dyn_type_is_simd(t)||payload_enum(ir,t); }
static void normalize(BackendContext *ctx, DynType t) {
  if (payload_enum(ctx->active_ir,t)) return;
  t=storage_type(ctx->active_ir,t);
  isa_extend(ctx, integer_bits(t), signed_scalar(t));
}
/* Exclusive range of a float cast: values in [low, high) truncate into the
   type, for both float widths, since every bound is a power of two or zero. */
static uint64_t float_power_bits(bool f32, unsigned power, bool negative) {
  if (f32) return (uint64_t)(127 + power) << 23 | (uint64_t)negative << 31;
  return (uint64_t)(1023 + power) << 52 | (uint64_t)negative << 63;
}
static uint64_t float_cast_low(bool f32, DynType to) {
  return signed_scalar(to) ? float_power_bits(f32, integer_bits(to) - 1, true) : 0;
}
static uint64_t float_cast_high(bool f32, DynType to) {
  return float_power_bits(f32, integer_bits(to) - (signed_scalar(to) ? 1 : 0), false);
}
static uint64_t integer_minimum(DynType to) {
  return signed_scalar(to) ? ~UINT64_C(0) << (integer_bits(to) - 1) : 0;
}
static uint64_t integer_maximum(DynType to) {
  unsigned bits = integer_bits(to) - (signed_scalar(to) ? 1 : 0);
  return bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
}
static unsigned memory_bits(DynType type) {
  if (dyn_type_is_pointer(type) || dyn_type_is_function(type) || type==DYN_TYPE_RAWPTR || type==DYN_TYPE_CSTR) return backend_pointer_bits;
  return type==DYN_TYPE_F32?32:integer_bits(type);
}
/* Address in RAX for loads. */
static void load_memory(BackendContext *ctx, DynType type) {
  type=storage_type(ctx->active_ir,type);
  isa_load_value(ctx, memory_bits(type), signed_scalar(type));
  normalize(ctx, type);
}
/* The object-file symbol: the link name of an extern or export fn, else
   the module path form, heap.io.println (ir.h DynIrFunction.symbol). */
static const char *function_name(const DynIrFunction *f) {
  return f->symbol ? f->symbol : f->foreign || f->exported ? f->link_name : f->name;
}
/* The name a failed check or a trace reports: the symbol. */
static const char *report_name(const DynIrFunction *f) { return function_name(f); }
static void guard(BackendContext *ctx, const DynIrFunction *f, Cond success, unsigned check) {
  if (ctx->message_offsets[check] == SIZE_MAX || ctx->message_origins[check] != ctx->check_origin ||
      ctx->message_bytes[check] != ctx->check_byte) {
    ctx->message_origins[check] = ctx->check_origin;
    ctx->message_bytes[check] = ctx->check_byte;
    /* dyn_check_failed builds "WHAT FAILED (KIND) in NAME" from the
       name and kind << 24 | name length, so each name is stored once. */
    const DynIrFunction *origin = ctx->check_origin && ctx->check_origin <= ctx->active_ir->function_count
        ? &ctx->active_ir->functions[ctx->check_origin - 1] : f;
    const char *name = report_name(origin);
    size_t length = strlen(name);
    if (length > 800) length = 800;
    char located[801];
    if (ctx->debug_mode && ctx->debug_locations) {
      const char *path; unsigned line, column;
      dyn_location_get(ctx->debug_locations, ctx->debug_source, ctx->check_byte, &path, &line, &column);
      int written = snprintf(located, sizeof(located), "%.*s at %s:%u", (int)length, name, path, line);
      if (written > 0) {
        name = located;
        length = (size_t)written < sizeof(located) ? (size_t)written : sizeof(located) - 1;
      }
    }
    ctx->message_lengths[check] = (size_t)check << 24 | length;
    ctx->message_offsets[check] = literal(ctx, name, length);
  }
  /* The caller supplies the success condition of the preceding compare.
     Restore the fixed frame before calling the noreturn runtime: nested
     expression pushes may otherwise leave the call stack misaligned. */
  if (ctx->guard_stubs[check] != SIZE_MAX && ctx->stub_origins[check] == ctx->check_origin &&
      ctx->stub_bytes[check] == ctx->check_byte) {
    /* x86-64 branches straight to the shared failure path on the inverse
       condition; elsewhere a success branch skips a jump to it. */
    static const signed char inverse[] = {1, 0, 3, 2, 5, 4, 7, 6, 9, 8, -1, 2};
    int failure = !ctx->a64 && !ctx->rv64 && !ctx->rv32 && !ctx->t32 && (unsigned)success < sizeof(inverse) ? inverse[success] : -1;
    if (failure >= 0) isa_patch(ctx, isa_branch(ctx, failure), ctx->guard_stubs[check]);
    else {
      size_t skip = isa_branch(ctx, success);
      isa_jump_back(ctx, ctx->guard_stubs[check]);
      isa_patch(ctx, skip, ctx->text.n);
    }
    return;
  }
  size_t branch = isa_branch(ctx, success);
  ctx->guard_stubs[check] = ctx->text.n; ctx->stub_origins[check] = ctx->check_origin; ctx->stub_bytes[check] = ctx->check_byte;
  isa_reset_stack(ctx);
  unsigned saved_stack=ctx->stack_slots; ctx->stack_slots=0;
  {
    /* Debug index checks compare the index in C with the length in D;
       dyn_check_failed reports both. */
    bool values = ctx->debug_mode && check == GUARD_INDEX;
    if (values) {
      /* Third and fourth arguments; the name and kind follow in the first two.
         ILP32 passes each u64 in a register pair after the packed kind
         (a3:a4, a5:a6); AAPCS passes them on the stack after r2:r3. */
      if (ctx->rv32) { rv_move(ctx, 13, 5); rv_move(ctx, 14, 19); rv_move(ctx, 15, 11); rv_move(ctx, 16, 20); }
      else if (ctx->t32) {
        t32_add_imm(ctx, T32_SP, T32_SP, -16);
        t32_mem(ctx, T32_STR, t32_lo[R_C], T32_SP, 0); t32_mem(ctx, T32_STR, t32_high(ctx, R_C, T32_T1), T32_SP, 4);
        t32_mem(ctx, T32_STR, t32_lo[R_D], T32_SP, 8); t32_mem(ctx, T32_STR, t32_high(ctx, R_D, T32_T1), T32_SP, 12);
      }
      else if (ctx->a64) { a64_word(ctx, 0xaa0903e2u); a64_word(ctx, 0xaa0103e3u); } /* mov x2, x9; mov x3, x1 */
      else if (ctx->rv64) { rv_move(ctx, 12, 5); rv_move(ctx, 13, 11); }      /* mv a2, t0; mv a3, a1 */
      else if (ctx->win64) CODE(0x49, 0x89, 0xc8, 0x49, 0x89, 0xd1);           /* mov r8, rcx; mov r9, rdx */
      else CODE(0x48, 0x87, 0xd1);                                             /* xchg rcx, rdx */
    }
    isa_string_arguments(ctx, ctx->message_offsets[check], ctx->message_lengths[check] | (values ? 0x800000u : 0));
    runtime_call(ctx, RUNTIME_CHECK_FAILED); isa_trap(ctx); /* never returns */
  }
  ctx->stack_slots=saved_stack;
  isa_patch(ctx, branch, ctx->text.n);
}
static bool scalar(const DynIrProgram *ir, DynType);
static bool float_type(DynType);
static bool int128_type(DynType t) { return t == DYN_TYPE_I128 || t == DYN_TYPE_U128; }
static bool descriptor(DynType t) { return dyn_type_is_slice(t) || t==DYN_TYPE_STRING || t==DYN_TYPE_ANY; }
static bool pair_value(DynType t) { return descriptor(t) || int128_type(t); }
static bool aggregate(const DynIrProgram *ir, DynType t) { return dyn_type_is_struct(t)||raw_aggregate(ir,t); }
static bool value_type(const DynIrProgram *ir, DynType t) { return scalar(ir, t)||pair_value(t); }
/* Struct layouts and field offsets memoized for the program being emitted.
   Each emission runs on one thread, like backend_pointer_bits. A struct entry
   records its nesting height so a cached hit fails at the same depth an
   uncached walk would. Other programs bypass the cache. */
typedef struct { uint32_t size, alignment, height; bool known; } LayoutEntry;
static _Thread_local const DynIrProgram *layout_program;
static _Thread_local LayoutEntry *layout_structs;
static _Thread_local uint32_t *layout_offsets;
static bool layout(const DynIrProgram *ir, DynType type, uint32_t *size, uint32_t *alignment, unsigned depth);
static bool field_offset(const DynIrProgram *ir,DynType type,uint32_t field,uint32_t *offset);
static void layout_cache_begin(const DynIrProgram *ir) {
  layout_structs = calloc(ir->struct_count ? ir->struct_count : 1, sizeof(*layout_structs));
  layout_offsets = malloc((ir->field_count ? ir->field_count : 1) * sizeof(*layout_offsets));
  if (!layout_structs || !layout_offsets) {
    free(layout_structs); free(layout_offsets);
    layout_structs = NULL; layout_offsets = NULL; layout_program = NULL;
    return;
  }
  for (size_t i = 0; i < ir->field_count; ++i) layout_offsets[i] = UINT32_MAX;
  layout_program = ir;
  /* Fill every entry now, so threads that share the cache only read it. */
  for (size_t i = 0; i < ir->struct_count; ++i) {
    uint32_t size, alignment, offset;
    DynType type = (DynType)(DYN_TYPE_STRUCT_BASE + i);
    layout(ir, type, &size, &alignment, 0);
    for (uint32_t k = 0; k < ir->structs[i].field_count; ++k) field_offset(ir, type, k, &offset);
  }
}
static void layout_cache_end(void) {
  free(layout_structs); free(layout_offsets);
  layout_structs = NULL; layout_offsets = NULL; layout_program = NULL;
}
static bool layout_walk(const DynIrProgram *ir, DynType type, uint32_t *size, uint32_t *alignment, unsigned depth, unsigned *height) {
  *height = 0;
  if (depth > MAX_DEPTH) return false;
  if (dyn_type_is_enum(type)) {
    if (type-DYN_TYPE_ENUM_BASE>=ir->enum_count) return false;
    const DynIrEnum *e=&ir->enums[type-DYN_TYPE_ENUM_BASE];
    if (!e->alignment || e->alignment>65536 || (e->alignment & (e->alignment - 1)) || e->size>MAX_LAYOUT) return false;
    *size=(uint32_t)e->size; *alignment=(uint32_t)e->alignment; return true;
  }
  if (int128_type(type)) { *size=16; *alignment=16; return true; }
  if (dyn_type_is_simd(type)) { *size=dyn_simd_bytes(type); *alignment=dyn_simd_align(type); return true; }
  if (descriptor(type)) {
    /* any keeps a 64-bit type identifier; slices are two pointer-sized words. */
    unsigned word=type==DYN_TYPE_ANY?8:backend_pointer_bits/8;
    *size=type==DYN_TYPE_ANY?16:2*word; *alignment=word; return true;
  }
  if (scalar(ir, type)) { *size=*alignment=(memory_bits(type)+7)/8; return true; }
  if (dyn_type_is_array(type)) {
    size_t index=type-DYN_TYPE_ARRAY_BASE; uint32_t element; unsigned below;
    if (index>=ir->array_count || !layout_walk(ir,ir->arrays[index].element,&element,alignment,depth+1,&below) ||
        ir->arrays[index].length>MAX_LAYOUT || element>MAX_LAYOUT/(ir->arrays[index].length?ir->arrays[index].length:1)) return false;
    *size=element*(uint32_t)ir->arrays[index].length; *height=below+1; return true;
  }
  if (dyn_type_is_struct(type)) {
    size_t index=type-DYN_TYPE_STRUCT_BASE;
    if (index>=ir->struct_count || ir->structs[index].size>MAX_LAYOUT ||
        !ir->structs[index].alignment || ir->structs[index].alignment>65536 ||
        (ir->structs[index].alignment & (ir->structs[index].alignment - 1))) return false;
    LayoutEntry *cached = ir == layout_program ? &layout_structs[index] : NULL;
    if (cached && cached->known) {
      if (depth + cached->height > MAX_DEPTH) return false;
      *size=cached->size; *alignment=cached->alignment; *height=cached->height; return true;
    }
    const DynIrStruct *record=&ir->structs[index];
    if ((uint64_t)record->field_start+record->field_count>ir->field_count) return false;
    unsigned deepest=0;
    for (uint32_t i=0;i<record->field_count;++i) {
      uint32_t n,a; unsigned below;
      if (!layout_walk(ir,ir->fields[record->field_start+i].type,&n,&a,depth+1,&below)) return false;
      if (below+1>deepest) deepest=below+1;
    }
    *size=(uint32_t)record->size; *alignment=(uint32_t)record->alignment; *height=deepest;
    if (*alignment && cached) *cached=(LayoutEntry){*size,*alignment,deepest,true};
    return *alignment!=0;
  }
  return false;
}
static bool layout(const DynIrProgram *ir, DynType type, uint32_t *size, uint32_t *alignment, unsigned depth) {
  unsigned height;
  return layout_walk(ir,type,size,alignment,depth,&height);
}
static bool field_offset(const DynIrProgram *ir,DynType type,uint32_t field,uint32_t *offset) {
  if (!dyn_type_is_struct(type) || type-DYN_TYPE_STRUCT_BASE>=ir->struct_count) return false;
  const DynIrStruct *record=&ir->structs[type-DYN_TYPE_STRUCT_BASE];
  if (field>=record->field_count || (uint64_t)record->field_start+field>=ir->field_count) return false;
  if (record->is_union) { *offset=0; return true; }
  *offset = ir->fields[record->field_start+field].offset;
  return true;
}
/* Classify the bounded <=16-byte SysV struct subset; arrays are storage only. */
static bool abi_classify(const DynIrProgram *ir,DynType type,unsigned offset,unsigned cls[2],unsigned depth) {
  uint32_t size,alignment;
  if (dyn_type_is_simd(type)) return false;
  if (!layout(ir,type,&size,&alignment,depth) || offset+size>16 || offset%alignment) return false;
  if (dyn_type_is_struct(type)) {
    const DynIrStruct *record=&ir->structs[type-DYN_TYPE_STRUCT_BASE];
    for (uint32_t i=0;i<record->field_count;++i) {
      const DynIrField *fld = &ir->fields[record->field_start+i];
      uint32_t at;
      if (!field_offset(ir,type,i,&at) || !abi_classify(ir,fld->type,offset+at,cls,depth+1)) return false;
    }
  } else if (dyn_type_is_array(type)) {
    const DynIrArray *array=&ir->arrays[type-DYN_TYPE_ARRAY_BASE]; uint32_t element,a;
    if (!layout(ir,array->element,&element,&a,depth+1)) return false;
    for (uint64_t i=0;i<array->length;++i) if (!abi_classify(ir,array->element,offset+(unsigned)i*element,cls,depth+1)) return false;
  } else for (unsigned i=offset;i<offset+size;++i) {
    if (!float_type(type)) cls[i/8]=1;
    else if (!cls[i/8]) cls[i/8]=2;
  }
  return true;
}
static bool abi_value(const DynIrProgram *ir,DynType type,unsigned *parts,unsigned cls[2]) {
  cls[0]=cls[1]=1;
  if (scalar(ir, type)) { *parts=1; cls[0]=float_type(type)?2:1; return true; }
  if (pair_value(type)) { *parts=2; return true; }
  uint32_t size,alignment;
  if (!dyn_type_is_struct(type) || !layout(ir,type,&size,&alignment,0) || size>16) return false;
  cls[0]=cls[1]=0; *parts=(size+7)/8;
  return abi_classify(ir,type,0,cls,0);
}
/* LLVM's native array ABI flattens scalar leaves, independently of C struct ABI. */
static bool array_parts(const DynIrProgram *ir,DynType type,uint32_t offset,ArrayPart *out,unsigned *count,unsigned depth) {
  uint32_t size,alignment;
  if (depth > MAX_DEPTH || !layout(ir,type,&size,&alignment,0)) return false;
  if (dyn_type_is_array(type)) {
    const DynIrArray *array=&ir->arrays[type-DYN_TYPE_ARRAY_BASE]; uint32_t element,a;
    if (!layout(ir,array->element,&element,&a,0)) return false;
    for (uint64_t i=0;i<array->length;++i) if (!array_parts(ir,array->element,offset+(uint32_t)i*element,out,count,depth+1)) return false;
  } else if (dyn_type_is_simd(type)) {
    unsigned bytes = dyn_simd_bytes(type);
    unsigned elem_bytes = bytes / dyn_simd_lanes(type);
    unsigned unit_bytes = (bytes % 8 == 0 && backend_pointer_bits != 32) ? 8u
                        : (bytes % 4 == 0) ? 4u : elem_bytes;
    DynType unit = unit_bytes == 8 ? DYN_TYPE_U64 : unit_bytes == 4 ? DYN_TYPE_U32 : unit_bytes == 2 ? DYN_TYPE_U16 : DYN_TYPE_U8;
    unsigned chunks = bytes / unit_bytes;
    if (chunks > 512 - *count) return false;
    for (unsigned i = 0; i < chunks; ++i) out[(*count)++] = (ArrayPart){unit, offset + i * unit_bytes};
  } else if (payload_enum(ir,type)) {
    const DynIrEnum *e=&ir->enums[type-DYN_TYPE_ENUM_BASE];
    uint32_t tag_size=(memory_bits(e->tag_type)+7)/8, a=(uint32_t)e->payload_alignment;
    if (!a || a>8 || *count>=512) return false;
    out[(*count)++]=(ArrayPart){e->tag_type,offset};
    unsigned units=(unsigned)((e->payload_size+a-1)/a);
    DynType unit=a==1?DYN_TYPE_U8:a==2?DYN_TYPE_U16:a==4?DYN_TYPE_U32:DYN_TYPE_U64;
    if (units>512-*count) return false;
    uint32_t base=(tag_size+a-1)&~(a-1);
    for (unsigned i=0;i<units;++i) out[(*count)++]=(ArrayPart){unit,offset+base+i*a};
  } else if (dyn_type_is_struct(type)) {
    const DynIrStruct *record=&ir->structs[type-DYN_TYPE_STRUCT_BASE];
    if (record->is_union) return false;
    for (uint32_t i=0;i<record->field_count;++i) {
      uint32_t at;
      if (!field_offset(ir,type,i,&at) || !array_parts(ir,ir->fields[record->field_start+i].type,offset+at,out,count,depth+1)) return false;
    }
  } else if (pair_value(type)) {
    if (*count>510) return false;
    if (backend_pointer_bits==32 && !int128_type(type)) {
      bool any=type==DYN_TYPE_ANY;
      out[(*count)++]=(ArrayPart){any?DYN_TYPE_U64:DYN_TYPE_USIZE,offset};out[(*count)++]=(ArrayPart){DYN_TYPE_USIZE,offset+(any?8:4)};
    } else { out[(*count)++]=(ArrayPart){DYN_TYPE_U64,offset};out[(*count)++]=(ArrayPart){DYN_TYPE_U64,offset+8}; }
  } else {
    if (!scalar(ir, type) || *count==512) return false;
    out[(*count)++]=(ArrayPart){storage_type(ir,type),offset};
  }
  return true;
}
/* ILP32D C structs flatten to one/two FP leaves, or FP + one XLEN leaf. */
static bool rv32_float_struct(const DynIrProgram *ir,DynType type,ArrayPart leaves[512],unsigned *count,unsigned *gp,unsigned *fp) {
  *count=*gp=*fp=0;
  if (!dyn_type_is_struct(type) || !array_parts(ir,type,0,leaves,count,0) || !*count || *count>2) return false;
  for (unsigned i=0;i<*count;++i) {
    if (float_type(leaves[i].type)) ++*fp;
    else if (memory_bits(leaves[i].type)<=32) ++*gp;
    else return false;
  }
  return *fp!=0;
}
/* AAPCS64 homogeneous floating aggregate: one to four members of one float type. */
static bool a64_hfa(const DynIrProgram *ir,DynType type,DynType *element,unsigned *count,unsigned depth) {
  if (depth>MAX_DEPTH) return false;
  if (float_type(type)) {
    if (*element && *element!=type) return false;
    *element=type; return ++*count<=4;
  }
  if (dyn_type_is_struct(type) && type-DYN_TYPE_STRUCT_BASE<ir->struct_count) {
    const DynIrStruct *record=&ir->structs[type-DYN_TYPE_STRUCT_BASE];
    if (!record->field_count) return false;
    if (record->is_union) {
      unsigned max_count=0;
      for (uint32_t i=0;i<record->field_count;++i) {
        unsigned sub=0;
        if (!a64_hfa(ir,ir->fields[record->field_start+i].type,element,&sub,depth+1)) return false;
        if (sub>max_count) max_count=sub;
      }
      if (!max_count || *count+max_count>4) return false;
      *count+=max_count;
      return true;
    }
    for (uint32_t i=0;i<record->field_count;++i)
      if (!a64_hfa(ir,ir->fields[record->field_start+i].type,element,count,depth+1)) return false;
    return true;
  }
  if (dyn_type_is_array(type) && type-DYN_TYPE_ARRAY_BASE<ir->array_count) {
    const DynIrArray *array=&ir->arrays[type-DYN_TYPE_ARRAY_BASE];
    if (!array->length || array->length>4) return false;
    for (uint64_t i=0;i<array->length;++i) if (!a64_hfa(ir,array->element,element,count,depth+1)) return false;
    return true;
  }
  return false;
}
/* Mirrors codegen_abi.h: an HFA whose size equals its members, else none. */
static bool a64_struct_hfa(const DynIrProgram *ir,DynType type,DynType *element,unsigned *count) {
  uint32_t size,alignment; *element=0; *count=0;
  return dyn_type_is_struct(type) && layout(ir,type,&size,&alignment,0) &&
         a64_hfa(ir,type,element,count,0) && *count && size==*count*(memory_bits(*element)/8);
}
/* Results returned through a hidden pointer. AArch64 Dyn-only raw aggregates
   always use memory; C structs follow AAPCS64. */
/* Microsoft x64 passes and returns structs of 1, 2, 4 or 8 bytes as integers;
   other sizes go through memory. */
static bool win64_scalar_size(const DynIrProgram *ir,DynType type) {
  uint32_t size,alignment;
  return layout(ir,type,&size,&alignment,0) && (size==1 || size==2 || size==4 || size==8);
}
/* Small fallible payload enums (T!E up to 24 bytes on 64-bit targets) are
   internal to Dyn (never C ABI) and return packed into 1-3 GP registers:
   RAX/RDX/RCX on x86-64 (SysV & Win64), x0/x1/x2 on AArch64, a0/a1/a2 on RV64. */
static bool fallible_reg_return(const BackendContext *ctx, const DynIrProgram *ir, DynType type, uint32_t *size_out) {
  if (ctx->rv32 || ctx->t32 || !payload_enum(ir, type)) return false;
  if (!ir->enums[type - DYN_TYPE_ENUM_BASE].fallible) return false;
  uint32_t size, alignment;
  if (!layout(ir, type, &size, &alignment, 0) || !size || size > 24) return false;
  if (size_out) *size_out = size;
  return true;
}
static bool abi_memory(const BackendContext *ctx,const DynIrProgram *ir,DynType type) {
  if (fallible_reg_return(ctx, ir, type, NULL)) return false;
  if (dyn_type_is_simd(type)) return true;
  if (ctx->t32) {
    DynType element; unsigned count; uint32_t size,alignment;
    return raw_aggregate(ir,type) || (dyn_type_is_struct(type) &&
           (ctx->soft_float || backend_rv_variadic || !a64_struct_hfa(ir,type,&element,&count)) &&
           (!layout(ir,type,&size,&alignment,0) || size>4));
  }
  if (ctx->rv32) {
    ArrayPart leaves[512]; unsigned count,gp,fp; uint32_t size,alignment;
    return raw_aggregate(ir,type) || (dyn_type_is_struct(type) && (ctx->soft_float || !rv32_float_struct(ir,type,leaves,&count,&gp,&fp)) &&
           (!layout(ir,type,&size,&alignment,0) || size>8));
  }
  if (ctx->rv64) { uint32_t size,alignment; return raw_aggregate(ir,type) || (dyn_type_is_struct(type) && (!layout(ir,type,&size,&alignment,0) || size>16)); }
  if (ctx->win64) return raw_aggregate(ir,type) || (dyn_type_is_struct(type) && !win64_scalar_size(ir,type));
  if (ctx->a64) {
    if (raw_aggregate(ir,type)) return true;
    DynType element; unsigned count; uint32_t size,alignment;
    return dyn_type_is_struct(type) && !a64_struct_hfa(ir,type,&element,&count) &&
           (!layout(ir,type,&size,&alignment,0) || size>16);
  }
  if (raw_aggregate(ir,type)) {
    ArrayPart parts[512]; unsigned count=0,gp=0,fp=0;
    if (!array_parts(ir,type,0,parts,&count,0)) return true;
    for (unsigned i=0;i<count;++i) { if (float_type(parts[i].type)) ++fp; else ++gp; }
    return count>4 || gp>3 || fp>4;
  }
  unsigned parts,cls[2]; return dyn_type_is_struct(type) && !abi_value(ir,type,&parts,cls);
}
static int abi_gp(bool a64,unsigned *gp) { return *gp<(a64?8u:6u)?(int)(*gp)++:-1; }
static int abi_fp(unsigned *fp) { return *fp<8?(int)(*fp)++ + 8:-1; }
/* Microsoft x64 assigns registers by argument position: the nth of the first
   four uses RCX/RDX/R8/R9 or XMM0-3. *position counts every eight-byte slot. */
static int win64_register(unsigned *position,bool floating) {
  int cls=*position<4?(int)*position+(floating?8:0):-1; ++*position; return cls;
}
/* ILP32/ILP32D: 32-bit values take one GP register, 64-bit integers an adjacent pair
   (class bit 5; class 64 splits a fixed pair across a7 and the stack), and
   hard-float doubles and floats an FP register while one is free. Soft floats
   use integer classes without changing fixed/variadic pair alignment. Eligible named structs
   use flattened FP/GP leaves; otherwise up to eight bytes travel as 32-bit
   words and larger structs as a pointer to a copy. Slices pass
   pointer and length; any passes its 64-bit type and the data pointer. */
enum { RV32_SPLIT = 64, T32_STACK_STARTED = 1u << 16 };
static int rv32_gp(unsigned *gp, bool pair, bool even) {
  if (even && pair) *gp = (*gp + 1) & ~1u;
  if (pair && *gp==7) { *gp=8; return RV32_SPLIT; }
  if (*gp + (pair ? 2 : 1) > 8) { *gp = 8; return -1; }
  int cls = (int)*gp | (pair ? 32 : 0); *gp += pair ? 2 : 1; return cls;
}
static int rv32_scalar(const BackendContext *ctx, DynType type, unsigned *gp, unsigned *fp) {
  if (float_type(type) && !ctx->soft_float && !backend_rv_variadic && *fp < 8) return (int)(*fp)++ + (type == DYN_TYPE_F32 ? 16 : 8);
  return rv32_gp(gp, memory_bits(type) == 64, backend_rv_variadic);
}
static bool rv32_abi_assign(const BackendContext *ctx,const DynIrProgram *ir,DynType type,unsigned *gp,unsigned *fp,
                            AbiPart *parts,unsigned *count,unsigned capacity,bool *indirect) {
  uint32_t size,alignment;
  if (!layout(ir,type,&size,&alignment,0)) return false;
  if (dyn_type_is_struct(type)) {
    ArrayPart leaves[512]; unsigned n,ng,nf;
    if (!ctx->soft_float && !backend_rv_variadic && rv32_float_struct(ir,type,leaves,&n,&ng,&nf) && *gp+ng<=8 && *fp+nf<=8) {
      if (n>capacity) return false;
      for (unsigned i=0;i<n;++i)
        parts[i]=(AbiPart){leaves[i].offset,(memory_bits(leaves[i].type)+7)/8,
          rv32_scalar(ctx,leaves[i].type,gp,fp),leaves[i].type,0};
      *count=n; return true;
    }
    if (size>8) { if (!capacity) return false; *indirect=true; parts[0]=(AbiPart){0,4,rv32_gp(gp,false,false),DYN_TYPE_RAWPTR,0}; *count=1; return true; }
    *count=(size+3)/4; if (*count>capacity) return false;
    /* Unnamed 2*XLEN-aligned values must start at an even register.
       Rounding a7 to 8 also keeps every later unnamed argument on stack. */
    if (backend_rv_variadic && alignment==8) *gp=(*gp+1)&~1u;
    for (unsigned i=0;i<*count;++i) parts[i]=(AbiPart){i*4,size-i*4>4?4:size-i*4,rv32_gp(gp,false,false),DYN_TYPE_U32,0};
    if (*count && parts[0].cls<0) parts[0].stack=alignment;
    return true;
  }
  if (raw_aggregate(ir,type)) {
    ArrayPart leaves[512];
    if (!array_parts(ir,type,0,leaves,count,0) || *count>capacity) return false;
    for (unsigned i=0;i<*count;++i)
      parts[i]=(AbiPart){leaves[i].offset,(memory_bits(leaves[i].type)+7)/8,rv32_scalar(ctx,leaves[i].type,gp,fp),leaves[i].type,0};
    return true;
  }
  if (type==DYN_TYPE_ANY) {
    if (capacity<2) return false;
    parts[0]=(AbiPart){0,8,rv32_gp(gp,true,false),DYN_TYPE_U64,0};
    parts[1]=(AbiPart){8,4,rv32_gp(gp,false,false),DYN_TYPE_USIZE,0};
    *count=2; return true;
  }
  if (descriptor(type)) {
    if (capacity<2) return false;
    for (unsigned i=0;i<2;++i) parts[i]=(AbiPart){i*4,4,rv32_gp(gp,false,false),DYN_TYPE_USIZE,0};
    *count=2; return true;
  }
  if (!capacity) return false;
  parts[0]=(AbiPart){0,(memory_bits(type)+7)/8,rv32_scalar(ctx,type,gp,fp),type,0}; *count=1;
  return true;
}
/* AAPCS with the VFP variant: 32-bit values take one of r0-r3, 64-bit
   integers an even pair (class bit 5), and floating values the s/d registers,
   with floats back-filling single registers that doubles skipped; *fp is a
   mask of the sixteen s registers plus T32_STACK_STARTED. Composites travel
   as words and may split across core registers and stack only while the
   stack is untouched. Every argument of a C variadic function uses base PCS. */
static int t32_gp(unsigned *gp, bool pair) {
  if (pair) *gp = (*gp + 1) & ~1u;
  if (*gp + (pair ? 2 : 1) > 4) { *gp = 4; return -1; }
  int cls = (int)*gp | (pair ? 32 : 0); *gp += pair ? 2 : 1; return cls;
}
/* Allocate a contiguous, naturally aligned VFP sequence, including holes
   left by earlier doubles. Failure closes the whole VFP bank (AAPCS C.2). */
static int t32_vfp(unsigned *fp, DynType element, unsigned count) {
  unsigned stride=element==DYN_TYPE_F32?1:2, width=count*stride;
  unsigned mask=(1u<<width)-1;
  for (unsigned s=0;s+width<=16;s+=stride) {
    if (!(*fp & (mask<<s))) {
      *fp |= mask<<s;
      return element==DYN_TYPE_F32?16+(int)s:8+(int)(s/2);
    }
  }
  *fp |= 0xffff; return -1;
}
static int t32_scalar(const BackendContext *ctx, DynType type, unsigned *gp, unsigned *fp) {
  if (float_type(type) && !ctx->soft_float && !backend_rv_variadic) return t32_vfp(fp,type,1);
  return t32_gp(gp, memory_bits(type) == 64);
}
static bool t32_abi_assign(const BackendContext *ctx,const DynIrProgram *ir,DynType type,unsigned *gp,unsigned *fp,
                           AbiPart *parts,unsigned *count,unsigned capacity) {
  uint32_t size,alignment;
  if (!layout(ir,type,&size,&alignment,0)) return false;
  if (dyn_type_is_struct(type)) {
    DynType element; unsigned members;
    if (!ctx->soft_float && !backend_rv_variadic && a64_struct_hfa(ir,type,&element,&members)) {
      if (members>capacity) return false;
      int first=t32_vfp(fp,element,members);
      unsigned bytes=memory_bits(element)/8;
      for (unsigned i=0;i<members;++i)
        parts[i]=(AbiPart){i*bytes,bytes,first<0?-1:first+(int)i,element,0};
      *count=members; return true;
    }
    *count=(size+3)/4; if (*count>capacity) return false;
    if (alignment>=8) *gp=(*gp+1)&~1u;
    if (*gp+*count>4 && (*fp & T32_STACK_STARTED)) *gp=4;
    for (unsigned i=0;i<*count;++i) parts[i]=(AbiPart){i*4,size-i*4>4?4:size-i*4,t32_gp(gp,false),DYN_TYPE_U32,0};
    if (*count && parts[0].cls<0) parts[0].stack=alignment;
    return true;
  }
  if (raw_aggregate(ir,type)) {
    ArrayPart leaves[512];
    if (!array_parts(ir,type,0,leaves,count,0) || *count>capacity) return false;
    for (unsigned i=0;i<*count;++i)
      parts[i]=(AbiPart){leaves[i].offset,(memory_bits(leaves[i].type)+7)/8,t32_scalar(ctx,leaves[i].type,gp,fp),leaves[i].type,0};
    return true;
  }
  if (type==DYN_TYPE_ANY) {
    if (capacity<2) return false;
    parts[0]=(AbiPart){0,8,t32_gp(gp,true),DYN_TYPE_U64,0};
    parts[1]=(AbiPart){8,4,t32_gp(gp,false),DYN_TYPE_USIZE,0};
    *count=2; return true;
  }
  if (descriptor(type)) {
    if (capacity<2) return false;
    for (unsigned i=0;i<2;++i) parts[i]=(AbiPart){i*4,4,t32_gp(gp,false),DYN_TYPE_USIZE,0};
    *count=2; return true;
  }
  if (!capacity) return false;
  parts[0]=(AbiPart){0,(memory_bits(type)+7)/8,t32_scalar(ctx,type,gp,fp),type,0}; *count=1;
  return true;
}
/* Assign argument registers. *indirect means the single part is a pointer to a
   caller-owned copy (AAPCS64 composites over 16 bytes). */
static bool abi_assign(const BackendContext *ctx,const DynIrProgram *ir,DynType type,unsigned *gp,unsigned *fp,AbiPart *parts,unsigned *count,unsigned capacity,bool *indirect) {
  unsigned cls[2]; uint32_t size=8,alignment;
  bool a64=ctx->a64;
  *indirect=false; *count=0;
  if (ctx->rv32) return rv32_abi_assign(ctx,ir,type,gp,fp,parts,count,capacity,indirect);
  if (ctx->t32) {
    if (!t32_abi_assign(ctx,ir,type,gp,fp,parts,count,capacity)) return false;
    for (unsigned i=0;i<*count;++i) if (parts[i].cls<0) *fp |= T32_STACK_STARTED;
    return true;
  }
  if (ctx->rv64) {
    if (!layout(ir,type,&size,&alignment,0)) return false;
    if (dyn_type_is_struct(type)) {
      ArrayPart leaves[512]; unsigned n=0,ng=0,nf=0;
      bool flat=array_parts(ir,type,0,leaves,&n,0) && n<=2;
      for(unsigned i=0;flat&&i<n;++i) { if(float_type(leaves[i].type))++nf;else ++ng; }
      if (!backend_rv_variadic && flat && nf && *fp+nf<=8 && *gp+ng<=8) {
        if(n>capacity)return false;
        for(unsigned i=0;i<n;++i) parts[i]=(AbiPart){leaves[i].offset,(memory_bits(leaves[i].type)+7)/8,
          float_type(leaves[i].type)?(int)(*fp)+++(leaves[i].type==DYN_TYPE_F32?16:8):abi_gp(true,gp),leaves[i].type,0};
        *count=n;return true;
      }
      if(size>16) { if (!capacity) return false; *indirect=true;parts[0]=(AbiPart){0,8,abi_gp(true,gp),DYN_TYPE_RAWPTR,0};*count=1;return true; }
      *count=(size+7)/8;if(*count>capacity)return false;
      if(backend_rv_variadic && alignment==16)*gp=(*gp+1)&~1u;
      for(unsigned i=0;i<*count;++i)parts[i]=(AbiPart){i*8,size-i*8>8?8:size-i*8,abi_gp(true,gp),DYN_TYPE_U64,0};
      return true;
    }
    if(raw_aggregate(ir,type)) {
      ArrayPart leaves[512];if(!array_parts(ir,type,0,leaves,count,0)||*count>capacity)return false;
      for(unsigned i=0;i<*count;++i)parts[i]=(AbiPart){leaves[i].offset,(memory_bits(leaves[i].type)+7)/8,
        float_type(leaves[i].type)&&*fp<8?(int)(*fp)+++(leaves[i].type==DYN_TYPE_F32?16:8):abi_gp(true,gp),leaves[i].type,0};
      return true;
    }
    *count=pair_value(type)?2:1;
    if (*count>capacity) return false;
    for(unsigned i=0;i<*count;++i)parts[i]=(AbiPart){i*8,8,
      float_type(type)&&!backend_rv_variadic&&*fp<8?(int)(*fp)+++(type==DYN_TYPE_F32?16:8):abi_gp(true,gp),pair_value(type)?DYN_TYPE_U64:type,0};
    return true;
  }
  if (backend_winarm_variadic) {
    if (!layout(ir,type,&size,&alignment,0)) return false;
    *indirect=dyn_type_is_struct(type) && size>16;
    if (*indirect) { if (!capacity) return false; parts[0]=(AbiPart){0,8,abi_gp(true,gp),DYN_TYPE_RAWPTR,0}; *count=1; return true; }
    unsigned chunks=(size+7)/8;
    if (chunks>capacity) return false;
    for(unsigned i=0;i<chunks;++i) parts[i]=(AbiPart){i*8,size-i*8>8?8:size-i*8,abi_gp(true,gp),DYN_TYPE_U64,0};
    *count=chunks; return true;
  }
  if (ctx->win64) {
    if (raw_aggregate(ir,type)) {
      /* Dyn-only fixed arrays: one position per leaf, like LLVM's split aggregate. */
      ArrayPart leaves[512];
      if (!array_parts(ir,type,0,leaves,count,0) || *count>capacity) return false;
      for (unsigned i=0;i<*count;++i)
        parts[i]=(AbiPart){leaves[i].offset,(memory_bits(leaves[i].type)+7)/8,win64_register(gp,float_type(leaves[i].type)),leaves[i].type,0};
      return true;
    }
    if (dyn_type_is_struct(type)) {
      if (!layout(ir,type,&size,&alignment,0)) return false;
      if (!capacity) return false;
      *indirect=!win64_scalar_size(ir,type); *count=1;
      parts[0]=(AbiPart){0,*indirect?8:size,win64_register(gp,false),*indirect?DYN_TYPE_RAWPTR:DYN_TYPE_U64,0};
      return true;
    }
    *count=pair_value(type)?2:1;
    if (*count>capacity) return false;
    for (unsigned i=0;i<*count;++i)
      parts[i]=(AbiPart){i*8,8,win64_register(gp,float_type(type)),pair_value(type)?DYN_TYPE_U64:type,0};
    return true;
  }
  if (raw_aggregate(ir,type)) {
    ArrayPart leaves[512];
    if (!array_parts(ir,type,0,leaves,count,0) || *count>capacity) return false;
    for (unsigned i=0;i<*count;++i)
      parts[i]=(AbiPart){leaves[i].offset,(memory_bits(leaves[i].type)+7)/8,float_type(leaves[i].type)?abi_fp(fp):abi_gp(a64,gp),leaves[i].type,0};
    return true;
  }
  if (dyn_type_is_struct(type) && !layout(ir,type,&size,&alignment,0)) return false;
  if (a64 && dyn_type_is_struct(type)) {
    DynType element; unsigned members;
    unsigned chunks=(size+7)/8;
    bool hfa=a64_struct_hfa(ir,type,&element,&members);
    if (hfa && *fp+members<=8) {
      if (members>capacity) return false;
      for (unsigned i=0;i<members;++i) parts[i]=(AbiPart){i*(memory_bits(element)/8),memory_bits(element)/8,abi_fp(fp),element,0};
      *count=members; return true;
    }
    if (hfa) *fp=8; /* an HFA that does not fit goes entirely to the stack */
    else if (size>16) { if (!capacity) return false; *indirect=true; parts[0]=(AbiPart){0,8,abi_gp(true,gp),DYN_TYPE_RAWPTR,0}; *count=1; return true; }
    bool registers=!hfa && *gp+chunks<=8;
    if (!registers && !hfa) *gp=8;
    if (chunks>capacity) return false;
    for (unsigned i=0;i<chunks;++i)
      parts[i]=(AbiPart){i*8,size-i*8>8?8:size-i*8,registers?abi_gp(true,gp):-1,DYN_TYPE_U64,0};
    *count=chunks; return true;
  }
  if (a64) {
    *count=pair_value(type)?2:1;
    if (*count>capacity) return false;
    for (unsigned i=0;i<*count;++i)
      parts[i]=(AbiPart){i*8,8,float_type(type)?abi_fp(fp):abi_gp(true,gp),pair_value(type)?DYN_TYPE_U64:type,0};
    return true;
  }
  if (abi_memory(ctx,ir,type)) {
    *count=(size+7)/8; if (*count>capacity) return false;
    for (unsigned i=0;i<*count;++i) parts[i]=(AbiPart){i*8,size-i*8>8?8:size-i*8,-1,DYN_TYPE_U64,0};
    return true;
  }
  if (!abi_value(ir,type,count,cls) || *count>capacity) return false;
  unsigned integers=0,floats=0;
  for (unsigned i=0;i<*count;++i) { if (cls[i]==2) ++floats; else ++integers; }
  bool spill=dyn_type_is_struct(type) && (*gp+integers>6 || *fp+floats>8);
  for (unsigned i=0;i<*count;++i) {
    int assigned;
    if (spill) assigned=-1;
    else if (cls[i]==2) assigned=abi_fp(fp);
    else assigned=abi_gp(false,gp);
    parts[i]=(AbiPart){i*8,size-i*8>8?8:size-i*8,assigned,DYN_TYPE_U64,0};
  }
  return true;
}
static bool abi_supported(const DynIrProgram *ir,DynType type) {
  if (raw_aggregate(ir,type)) { ArrayPart leaves[512]; unsigned n=0; return array_parts(ir,type,0,leaves,&n,0); }
  uint32_t size,alignment; return type==DYN_TYPE_VOID || value_type(ir, type) ||
    (dyn_type_is_struct(type) && layout(ir,type,&size,&alignment,0) && size<=MAX_AGGREGATE);
}
/* Bytes a stack-passed part occupies: eight, except that Apple AArch64 packs
   scalars narrower than eight bytes at their natural size and alignment. */
static uint32_t stack_width(const BackendContext *ctx, const AbiPart *part) {
  if (ctx->rv32 && part->cls==RV32_SPLIT) return 4;
  unsigned bits=memory_bits(storage_type(ctx->active_ir,part->leaf));
  if (ctx->rv32 || ctx->t32) return bits==64 ? 8 : 4;
  return ctx->darwin && ctx->a64 && bits<64 ? (bits+7)/8 : 8;
}
/* Assign the next stack offset to a stack-passed part. */
static uint32_t stack_slot(const BackendContext *ctx, AbiPart *part, uint32_t *cursor) {
  uint32_t width=stack_width(ctx,part);
  /* Before allocation, stack holds an optional ILP32 aggregate alignment;
     afterward it holds the assigned byte offset. Each part is assigned once. */
  uint32_t alignment=(ctx->t32 || ctx->rv32) && part->stack>width?part->stack:width;
  *cursor=(*cursor+alignment-1)/alignment*alignment; part->stack=*cursor; *cursor+=width;
  return part->stack;
}
/* A <- an incoming stack-passed part. Arguments sit above the saved FP and
   return address (and, on Windows, the caller's 32-byte register home area). */
static void incoming_stack(BackendContext *ctx, AbiPart *part, uint32_t *cursor) {
  uint32_t at=(ctx->win64?48:ctx->t32?T32_PUSHED:16)+stack_slot(ctx,part,cursor);
  if (stack_width(ctx,part)==8) { isa_load(ctx, R_A, at); return; }
  isa_lea(ctx, R_A, at); load_memory(ctx, part->leaf);
}
/* Reassemble a fixed RV32 pair whose high word arrived on the stack. */
static void incoming_part(BackendContext *ctx, AbiPart *part, uint32_t *cursor) {
  if (ctx->rv32 && part->cls==RV32_SPLIT) {
    isa_argument_to_a(ctx, 7);
    rv_memory(ctx,false,r32_hi[R_A],8,16+stack_slot(ctx,part,cursor),2,false);
  } else if (part->cls>=0) isa_argument_to_a(ctx, part->cls);
  else incoming_stack(ctx, part, cursor);
}
static bool float_type(DynType t) { return t == DYN_TYPE_F32 || t == DYN_TYPE_F64; }
static bool scalar(const DynIrProgram *ir, DynType t) {
  return (dyn_type_is_enum(t) && t-DYN_TYPE_ENUM_BASE<ir->enum_count && !payload_enum(ir,t)) || integer_type(t) || float_type(t) || dyn_type_is_function(t) || dyn_type_is_pointer(t) || t==DYN_TYPE_RAWPTR || t==DYN_TYPE_CSTR;
}
/* A module the runtime support object imports (core/sync/atomic) is weak
   there: a program that imports the same module defines the same symbols,
   and its copy wins. Imported symbols are the dotted ones. */
static bool imported_into_runtime(const DynSource *source, const char *name) {
  return source->context.runtime_support && strchr(name, '.');
}
/* Apple's ld does not drop a weak copy that shares a section with strong
   symbols (Dyn's Mach-O objects have no subsections), so a program that
   imports the same module fails with duplicate symbols. On Darwin the
   support object keeps its own private copy instead. */
static unsigned char runtime_import_binding(const DynSource *source) {
  return strcmp(dyn_context_target(&source->context)->kernel, "darwin") ? STB_WEAK : STB_LOCAL;
}
static bool constant_bits(BackendContext *ctx, const DynIrProgram *ir, const DynIrExpr *e, uint64_t *bits,
                          unsigned depth) {
  if (depth > 8) return false;
  if (e->kind == DYN_EXPR_FLOAT) {
    if (e->type == DYN_TYPE_F32) { float value = (float)e->floating; uint32_t raw; memcpy(&raw, &value, 4); *bits = raw; }
    else memcpy(bits, &e->floating, 8);
    return e->type == DYN_TYPE_F32 || e->type == DYN_TYPE_F64;
  }
  if ((e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_CHAR || e->kind == DYN_EXPR_BOOL) && integer_type(e->type)) {
    uint64_t n = e->kind == DYN_EXPR_BOOL ? e->boolean : e->integer;
    unsigned width = integer_bits(e->type);
    if (width == 1) n &= 1;
    else if (width < 64) {
      uint64_t mask = (UINT64_C(1) << width) - 1;
      n &= mask;
      if (signed_scalar(e->type) && (n >> (width - 1)) & 1) n |= ~mask;
    }
    *bits = n;
    return true;
  }
  if (ctx->debug_mode) return false;
  if (e->kind == DYN_EXPR_BINARY) return fold_integer(ir, e, bits, 0);
  if (e->kind == DYN_EXPR_GLOBAL && e->integer < ir->global_count) {
    const DynIrGlobal *g = &ir->globals[e->integer];
    if (!g->is_const || g->foreign || g->type != e->type || g->initializer >= ir->expression_count) return false;
    const DynIrExpr *value = &ir->expressions[g->initializer];
    return value->type == e->type && constant_bits(ctx, ir, value, bits, depth + 1);
  }
  /* A field of a constant struct (a const global or a literal, as the
     inliner substitutes for a parameter given one) is that field's value. */
  if (e->kind == DYN_EXPR_FIELD && e->left < ir->expression_count) {
    const DynIrExpr *record = &ir->expressions[e->left];
    for (unsigned hops = 0; record->kind == DYN_EXPR_GLOBAL && hops < 8; ++hops) {
      if (record->integer >= ir->global_count) return false;
      const DynIrGlobal *g = &ir->globals[record->integer];
      if (!g->is_const || g->foreign || g->type != record->type || g->initializer >= ir->expression_count) return false;
      record = &ir->expressions[g->initializer];
    }
    if (record->kind != DYN_EXPR_STRUCT || (uint64_t)record->item_start + record->item_count > ir->item_count) return false;
    for (uint32_t i = 0; i < record->item_count; ++i) {
      const DynIrItem *item = &ir->items[record->item_start + i];
      if (item->field_index != e->integer || item->expression >= ir->expression_count) continue;
      const DynIrExpr *value = &ir->expressions[item->expression];
      return value->type == e->type && constant_bits(ctx, ir, value, bits, depth + 1);
    }
  }
  return false;
}
/* RV32 results: a0, a0/a1 for 64-bit integers and slices, a0/a1/a2 for any,
   fa0 for hard floats; soft floats use a0 or a0/a1. */
static bool wide_scalar(BackendContext *ctx, DynType type) {
  return !descriptor(type) && scalar(ctx->active_ir,type) && memory_bits(storage_type(ctx->active_ir,type))==64;
}
static void rv32_return_registers(BackendContext *ctx, DynType type) {
  if (!ctx->soft_float && type==DYN_TYPE_F32) rv_r(ctx,0x53,10,10,0,0,0x78);
  else if (!ctx->soft_float && type==DYN_TYPE_F64) r32_pair_to_fp(ctx,10,10,18);
  else if (type==DYN_TYPE_ANY) { rv_move(ctx,12,11); rv_move(ctx,11,18); }
  else if (!descriptor(type) && scalar(ctx->active_ir,type) && memory_bits(storage_type(ctx->active_ir,type))==64) rv_move(ctx,11,18);
}
static void rv32_call_result(BackendContext *ctx, DynType type) {
  if (float_type(type) && !ctx->soft_float) return; /* isa_float_result reads fa0 */
  if (type==DYN_TYPE_F32) { r32_li(ctx,18,0); return; }
  if (type==DYN_TYPE_ANY) { rv_move(ctx,18,11); rv_move(ctx,11,12); r32_li(ctx,20,0); }
  else if (descriptor(type)) { r32_li(ctx,18,0); r32_li(ctx,20,0); }
  else if (scalar(ctx->active_ir,type) && memory_bits(storage_type(ctx->active_ir,type))==64) rv_move(ctx,18,11);
}
static bool frame_layout(const DynIrProgram *ir, DynType type, uint32_t *size, uint32_t *alignment, unsigned depth) {
  return layout(ir, type, size, alignment, depth) && *size <= MAX_AGGREGATE;
}
#include "ssa.inc"
static uint64_t asm_callee_saved(const BackendContext *ctx) {
  if (ctx->t32 || ctx->rv32) return 0;
  if (ctx->rv64) return UINT64_C(0x0ffc0200); /* s1-s11 */
  if (ctx->a64) return UINT64_C(0x1ff80000); /* x19-x28 */
  if (ctx->win64) return UINT64_C(1) << 3 | UINT64_C(1) << 6 | UINT64_C(1) << 7 | UINT64_C(0xf000);
  return UINT64_C(1) << 3 | UINT64_C(0xf000); /* rbx, r12-r15 */
}
/* The register a function's parameter arrives in, or -1 past them. */
static int asm_parameter_register(const BackendContext *ctx, uint32_t index) {
  static const unsigned char sysv[] = {7, 6, 2, 1, 8, 9}, win64[] = {1, 2, 8, 9};
  if (ctx->t32) return index < 4 ? (int)index : -1;
  if (ctx->rv32 || ctx->rv64) return index < 8 ? 10 + (int)index : -1;
  if (ctx->a64) return index < 8 ? (int)index : -1;
  if (ctx->win64) return index < 4 ? win64[index] : -1;
  return index < 6 ? sysv[index] : -1;
}
/* reg <- other with the assembler's own text. */
static bool asm_move(BackendContext *ctx, int to, int from, bool immediate, int64_t value) {
  uint8_t arch = asm_target_arch(ctx);
  const char *dst = asm_register_name((AsmArch)arch, to, ctx->rv32 || ctx->t32 ? 32 : 64);
  const char *src = immediate ? NULL : asm_register_name((AsmArch)arch, from, ctx->rv32 || ctx->t32 ? 32 : 64);
  if (!dst || (!immediate && !src)) return false;
  char line[96];
  if (immediate) {
    if (ctx->t32) snprintf(line, sizeof(line), "movw %s, #%lld ; movt %s, #%lld", dst, (long long)(value & 0xffff), dst,
                           (long long)((value >> 16) & 0xffff));
    else if (ctx->a64) snprintf(line, sizeof(line), "movz %s, #%lld ; movk %s, #%lld, lsl #16 ; movk %s, #%lld, lsl #32 ; movk %s, #%lld, lsl #48",
                                dst, (long long)(value & 0xffff), dst, (long long)((value >> 16) & 0xffff), dst,
                                (long long)((value >> 32) & 0xffff), dst, (long long)(((uint64_t)value >> 48) & 0xffff));
    else if (ctx->rv32 || ctx->rv64) snprintf(line, sizeof(line), "li %s, %lld", dst, (long long)value);
    else snprintf(line, sizeof(line), value >= INT32_MIN && value <= INT32_MAX ? "mov %s, %lld" : "movabs %s, %lld", dst,
                  (long long)value);
  } else if (ctx->t32 || ctx->a64 || !(ctx->rv32 || ctx->rv64)) snprintf(line, sizeof(line), "mov %s, %s", dst, src);
  else snprintf(line, sizeof(line), "mv %s, %s", dst, src);
  const char *lines[1] = {line};
  AsmBlock block;
  AsmOutput out = {0};
  char error[128];
  bool ok = asm_parse((AsmArch)arch, lines, NULL, 1, NULL, 0, &block) && asm_encode(&block, NULL, &out, error, sizeof(error));
  for (size_t i = 0; ok && i < out.count; ++i) byte(ctx, out.bytes[i]);
  asm_block_free(&block);
  asm_output_free(&out);
  return ok;
}
/* A function whose body is only #asm: the blocks with parameters in their
   ABI registers (moved first into the registers an instruction requires),
   then the return unless the last block ends control flow. No prologue,
   frame, stack check or trace rows. */
static bool asm_only_function(BackendContext *ctx, const DynIrProgram *ir, const DynIrFunction *f) {
  for (uint32_t i = 0; i < f->body_count; ++i) {
    const DynIrStmt *st = &ir->statements[ir->children[f->body_start + i]];
    /* Each #asm, as sema left it in its block or on its own. */
    const DynIrStmt *first = st;
    if (st->kind == DYN_STMT_IF) {
      if (!st->body_count) continue;
      first = &ir->statements[ir->children[st->body_start]];
    }
    if (first->kind != DYN_STMT_EXPR || first->expression >= ir->expression_count) return false;
    const DynIrExpr *e = &ir->expressions[first->expression];
    if (e->kind != DYN_EXPR_ASM || e->item_count > 32) return false;
    AsmHoleInfo infos[32];
    AsmHoleValue values[32];
    uint32_t symbols[32];
    asm_operands(ctx, ir, e, infos, symbols, values);
    const char *lines[256];
    size_t lengths[256];
    size_t line_count = asm_lines(&ir->strings[e->integer], lines, lengths, 256);
    AsmBlock block;
    if (!asm_parse((AsmArch)asm_target_arch(ctx), lines, lengths, line_count, infos, e->item_count, &block)) {
      backend_report(ctx, "#asm cannot be encoded here: %s\n", block.error);
      asm_block_free(&block);
      return false;
    }
    uint64_t written;
    uint64_t taken = asm_named_registers(ctx, &block, &written);
    int from[32], to[32];
    for (uint32_t k = 0; k < e->item_count; ++k) {
      from[k] = to[k] = -1;
      const DynIrExpr *x = &ir->expressions[ir->items[e->item_start + k].expression];
      if (infos[k].kind == ASM_HOLE_FUNCTION) continue;
      if (infos[k].kind == ASM_HOLE_CONSTANT && block.holes[k].as != ASM_OPERAND_REG) {
        values[k].as = ASM_OPERAND_IMM;
        continue;
      }
      if (infos[k].kind != ASM_HOLE_CONSTANT)
        for (uint32_t p = 0; p < f->param_count && x->kind == DYN_EXPR_NAME; ++p)
          if (ir->params[f->param_start + p].local_id == x->integer) from[k] = asm_parameter_register(ctx, p);
      if (infos[k].kind != ASM_HOLE_CONSTANT && from[k] < 0) {
        backend_report(ctx, "#asm in %s: a parameter beyond the argument registers\n", f->symbol);
        asm_block_free(&block);
        return false;
      }
      to[k] = block.holes[k].fixed >= 0 ? block.holes[k].fixed : from[k];
      if (to[k] >= 0) taken |= UINT64_C(1) << to[k];
    }
    /* A constant in a register position: any register nothing else uses. */
    for (uint32_t k = 0; k < e->item_count; ++k) {
      if (infos[k].kind != ASM_HOLE_CONSTANT || block.holes[k].as != ASM_OPERAND_REG || to[k] >= 0) continue;
      for (int r = 0; r < 16 && to[k] < 0; ++r) {
        bool parameter = false;
        for (uint32_t p = 0; p < f->param_count; ++p) if (asm_parameter_register(ctx, p) == r) parameter = true;
        if (!(taken >> r & 1) && !parameter && (asm_callee_saved(ctx) >> r & 1) == 0 && r != asm_stack_pointer((AsmArch)asm_target_arch(ctx)) &&
            !(ctx->rv64 || ctx->rv32 ? r < 5 : ctx->a64 ? r >= 29 : r == 5))
          to[k] = r;
      }
      if (to[k] < 0) { asm_block_free(&block); return false; }
      taken |= UINT64_C(1) << to[k];
    }
    /* Parameters into the registers instructions require: a parallel move. */
    bool done[32] = {false};
    for (unsigned round = 0; round < 64; ++round) {
      bool progress = false, pending = false;
      for (uint32_t k = 0; k < e->item_count; ++k) {
        if (done[k] || from[k] < 0 || from[k] == to[k]) continue;
        pending = true;
        bool blocked = false;
        for (uint32_t j = 0; j < e->item_count; ++j)
          if (j != k && !done[j] && from[j] == to[k] && from[j] != to[j]) blocked = true;
        if (blocked) continue;
        if (!asm_move(ctx, to[k], from[k], false, 0)) { asm_block_free(&block); return false; }
        done[k] = progress = true;
      }
      if (!pending) break;
      if (!progress) {
        backend_report(ctx, "#asm in %s: its parameters' registers would have to swap\n", f->symbol);
        asm_block_free(&block);
        return false;
      }
    }
    for (uint32_t k = 0; k < e->item_count; ++k) {
      if (to[k] < 0) continue;
      if (infos[k].kind == ASM_HOLE_CONSTANT && !asm_move(ctx, to[k], 0, true, infos[k].value)) {
        asm_block_free(&block);
        return false;
      }
      values[k].as = ASM_OPERAND_REG;
      values[k].reg = (int16_t)to[k];
    }
    asm_block_free(&block);
    if (!asm_place(ctx, ir, first->expression, infos, values, symbols, 0)) return false;
  }
  if (!f->asm_ends) {
    if (ctx->t32) { byte(ctx, 0x70); byte(ctx, 0x47); } /* bx lr */
    else if (ctx->rv32 || ctx->rv64) word(ctx, 0x00008067); /* ret */
    else if (ctx->a64) a64_word(ctx, 0xd65f03c0); /* ret */
    else byte(ctx, 0xc3); /* ret */
  }
  return !ctx->text.failed;
}
static bool function(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, const DynIrFunction *f) {
  if (f->generic ||
      !abi_supported(ir,f->return_type) || f->param_count > 512)
    return false;
  const char *symbol = function_name(f);
  if (!strcmp(symbol,"__dyn_backend_initialize") || !strcmp(symbol,"__dyn_backend_initialized")) return false;
  for (unsigned i = 0; i < RUNTIME_COUNT; ++i)
    if (!source->context.runtime_support && !strcmp(symbol, runtime_names[i])) return false;
  for (uint32_t i = 0; i < f->param_count; ++i)
    if (!abi_supported(ir,ir->params[f->param_start + i].type)) return false;
  if (f->foreign) return true;
  if (f->asm_only) return asm_only_function(ctx, ir, f);
  if (f->variadic && (!dyn_type_is_slice(f->variadic_type) || !abi_supported(ir,f->variadic_type))) return false;
  if (f->local_count > MAX_LOCALS || f->local_count > ctx->local_capacity ||
      (uint64_t)f->local_start + f->local_count > ir->local_count) return false;
  /* emit_object already set active_ir; SSA workers read it concurrently. */
  if (ctx->active_ir!=ir) ctx->active_ir=ir;
  ctx->local_loc_used = 0;
  ctx->local_locs_active = false;
  return ssa_function(ctx, source, ir, f) == SSA_EMITTED;
}
static size_t align8(size_t n) { return (n + 7) & ~(size_t)7; }

/* Storage preference only: array strides, record fields and source-level
   alignment still come from layout(). Sixteen-byte starts keep adjacent
   eight-byte array elements from straddling cache lines in pairs. */
static unsigned global_storage_alignment(DynType type, uint32_t size, uint32_t type_align, uint32_t explicit_align) {
  unsigned align = dyn_type_is_array(type) && size >= 16 ? 16u : 8u;
  if (type_align > align) align = type_align;
  if (explicit_align > align) align = explicit_align;
  return align;
}
static size_t align_global(size_t n, DynType type, uint32_t size, uint32_t type_align, uint32_t explicit_align) {
  size_t alignment = global_storage_alignment(type, size, type_align, explicit_align);
  return (n + alignment - 1) & ~(alignment - 1);
}
/* Static scalar initializers only. Runtime initialization is a separate contract. */
static bool static_scalar(const DynIrProgram *ir, DynExprId id, uint64_t *value, unsigned depth) {
  *value=0;
  if (id==DYN_NO_EXPR) return true;
  if (id>=ir->expression_count || depth > MAX_DEPTH) return false;
  const DynIrExpr *e=&ir->expressions[id];
  if (!scalar(ir, e->type)) return false;
  if (e->kind==DYN_EXPR_ENUM && e->integer<ir->variant_count && !payload_enum(ir,e->type)) *value=ir->variants[e->integer].tag;
  else if (e->kind==DYN_EXPR_INT) *value=e->integer;
  else if (e->kind==DYN_EXPR_BOOL) *value=e->boolean;
  else if (e->kind==DYN_EXPR_NIL && (dyn_type_is_pointer(e->type)||e->type==DYN_TYPE_RAWPTR||e->type==DYN_TYPE_CSTR)) *value=0;
  else if (e->kind==DYN_EXPR_FLOAT) {
    if (e->type==DYN_TYPE_F32) { float v=(float)e->floating; uint32_t raw; memcpy(&raw,&v,4); *value=raw; }
    else memcpy(value,&e->floating,8);
  } else if (e->kind==DYN_EXPR_GLOBAL) {
    if (e->integer>=ir->global_count || !ir->globals[e->integer].is_const ||
        !static_scalar(ir,ir->globals[e->integer].initializer,value,depth+1)) return false;
  } else if ((e->kind==DYN_EXPR_CAST || e->kind==DYN_EXPR_CONVERT) && integer_type(e->type)) {
    if (e->left>=ir->expression_count || !integer_type(ir->expressions[e->left].type) ||
        !static_scalar(ir,e->left,value,depth+1)) return false;
  } else if (e->kind==DYN_EXPR_UNARY && e->op==DYN_OP_NEG) {
    if (!static_scalar(ir,e->left,value,depth+1)) return false;
    if (float_type(e->type)) *value^=UINT64_C(1)<<(e->type==DYN_TYPE_F32?31:63);
    else {
      if (!e->wrap && !e->boolean && ((!signed_scalar(e->type) && *value) ||
          (signed_scalar(e->type) && *value==(UINT64_C(0)-(UINT64_C(1)<<(integer_bits(e->type)-1)))))) return false;
      *value=0-*value;
    }
  } else return false;
  unsigned bits=integer_bits(e->type);
  if (integer_type(e->type) && bits<64) {
    uint64_t mask=(UINT64_C(1)<<bits)-1; *value&=mask;
    if (signed_scalar(e->type) && (*value&(UINT64_C(1)<<(bits-1)))) *value|=~mask;
  }
  return true;
}
/* Static values with addresses use .data.rel.ro: relocated by the loader,
   then protected by the linker's RELRO segment. */
static bool constant_relocation(BackendContext *ctx,uint32_t at,unsigned symbol,int64_t addend) {
  if (!symbol || (ctx->constant_relocation_count==ctx->constant_relocation_capacity &&
                  !grow_relocations(&ctx->constant_relocations,&ctx->constant_relocation_capacity))) return false;
  ctx->constant_relocations[ctx->constant_relocation_count++]=(Elf64_Rela){.r_offset=at,.r_info=ELF64_R_INFO(symbol,ctx->t32?2 /* R_ARM_ABS32 */:ctx->rv32?1:ctx->rv64?2:ctx->a64?R_AARCH64_ABS64:R_X86_64_64),.r_addend=addend};
  return true;
}
static bool static_int128(const DynIrProgram *ir, DynExprId id, DynU128 *out, unsigned depth) {
  *out = (DynU128){0, 0};
  if (id == DYN_NO_EXPR) return true;
  if (id >= ir->expression_count || depth > MAX_DEPTH) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_INT) { *out = (DynU128){e->integer, 0}; return true; }
  if (e->kind == DYN_EXPR_INT128 && e->integer < ir->int128_count) { *out = ir->int128s[e->integer]; return true; }
  if (e->kind == DYN_EXPR_GLOBAL && e->integer < ir->global_count && ir->globals[e->integer].is_const)
    return static_int128(ir, ir->globals[e->integer].initializer, out, depth + 1);
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NEG) {
    if (!static_int128(ir, e->left, out, depth + 1)) return false;
    *out = dyn_u128_neg(*out);
    return true;
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_BIT_NOT) {
    if (!static_int128(ir, e->left, out, depth + 1)) return false;
    out->lo = ~out->lo; out->hi = ~out->hi;
    return true;
  }
  if ((e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_CONVERT) && e->left < ir->expression_count) {
    DynType from = ir->expressions[e->left].type;
    if (int128_type(from)) return static_int128(ir, e->left, out, depth + 1);
    uint64_t v = 0;
    if (integer_type(from) && static_scalar(ir, e->left, &v, depth + 1)) {
      *out = signed_scalar(from) ? dyn_u128_from_i64((int64_t)v) : dyn_u128_from_u64(v);
      return true;
    }
  }
  return false;
}
static bool constant_value(BackendContext *ctx,const DynIrProgram *ir,DynType type,DynExprId id,uint32_t offset,unsigned depth) {
  uint32_t size,alignment;
  if (depth > MAX_DEPTH || !layout(ir,type,&size,&alignment,0) || offset>ctx->constants_data.n || size>ctx->constants_data.n-offset) return false;
  if (id==DYN_NO_EXPR) return true;
  if (id>=ir->expression_count) return false;
  const DynIrExpr *e=&ir->expressions[id]; uint64_t value;
  if (int128_type(type)) {
    DynU128 w = {0, 0};
    if (!static_int128(ir, id, &w, depth)) return false;
    for (unsigned i = 0; i < 8; ++i) ctx->constants_data.data[offset + i] = (unsigned char)(w.lo >> (8 * i));
    for (unsigned i = 0; i < 8; ++i) ctx->constants_data.data[offset + 8 + i] = (unsigned char)(w.hi >> (8 * i));
    return true;
  }
  if (scalar(ir,type) && static_scalar(ir,id,&value,0)) {
    if (size>8) return false;
    for (unsigned i=0;i<size;++i) ctx->constants_data.data[offset+i]=(unsigned char)(value>>(8*i));
    return true;
  }
  if (e->kind==DYN_EXPR_NIL) return true;
  if (e->kind==DYN_EXPR_GLOBAL) {
    return e->integer<ir->global_count && ir->globals[e->integer].is_const &&
      constant_value(ctx,ir,type,ir->globals[e->integer].initializer,offset,depth+1);
  }
  if (e->kind==DYN_EXPR_FUNCTION)
    return size==backend_pointer_bits/8 && e->integer<ir->function_count && constant_relocation(ctx,offset,ctx->function_symbols[e->integer],0);
  if (e->kind==DYN_EXPR_UNARY && e->op==DYN_OP_ADDRESS && e->left<ir->expression_count) {
    const DynIrExpr *target=&ir->expressions[e->left];
    if (target->kind==DYN_EXPR_GLOBAL && target->integer<ir->global_count)
      return size==backend_pointer_bits/8 && constant_relocation(ctx,offset,ctx->global_symbols[target->integer],0);
    if (target->kind==DYN_EXPR_FUNCTION && target->integer<ir->function_count)
      return size==backend_pointer_bits/8 && constant_relocation(ctx,offset,ctx->function_symbols[target->integer],0);
  }
  if (e->kind==DYN_EXPR_STRING && type==DYN_TYPE_CSTR && e->integer<ir->string_count) {
    const DynIrString *string=&ir->strings[e->integer]; size_t at=literal(ctx,(const char*)string->data,string->length);
    return size==backend_pointer_bits/8 && constant_relocation(ctx,offset,1,(int64_t)at) && !ctx->rodata.failed;
  }
  if (e->kind==DYN_EXPR_STRING && descriptor(type) && e->integer<ir->string_count) {
    const DynIrString *string=&ir->strings[e->integer]; size_t at=literal(ctx,(const char*)string->data,string->length);
    if (!constant_relocation(ctx,offset,1,(int64_t)at)) return false;
    unsigned word=backend_pointer_bits/8;
    for (unsigned i=0;i<word;++i) ctx->constants_data.data[offset+word+i]=(unsigned char)(string->length>>(8*i));
    return !ctx->rodata.failed;
  }
  if ((e->kind==DYN_EXPR_CAST || e->kind==DYN_EXPR_CONVERT) && descriptor(type) && type!=DYN_TYPE_ANY &&
      e->left<ir->expression_count && descriptor(ir->expressions[e->left].type))
    return constant_value(ctx,ir,ir->expressions[e->left].type,e->left,offset,depth+1);
  if (e->kind==DYN_EXPR_SLICE && descriptor(type) && e->left<ir->expression_count) {
    bool const_slice = type==DYN_TYPE_STRING || (dyn_type_is_slice(type) &&
      type-DYN_TYPE_SLICE_BASE<ir->slice_count && ir->slices[type-DYN_TYPE_SLICE_BASE].is_const);
    if (!const_slice) return false;
    const DynIrExpr *base_expr = &ir->expressions[e->left];
    DynType base = base_expr->type;
    if (!dyn_type_is_array(base) || base-DYN_TYPE_ARRAY_BASE>=ir->array_count) return false;
    const DynIrArray *array = &ir->arrays[base-DYN_TYPE_ARRAY_BASE];
    uint64_t lo = 0, hi = array->length;
    if (e->right!=DYN_NO_EXPR && !static_scalar(ir, e->right, &lo, 0)) return false;
    if ((DynExprId)e->integer!=DYN_NO_EXPR && !static_scalar(ir, (DynExprId)e->integer, &hi, 0)) return false;
    if (lo > hi || hi > array->length) return false;
    uint32_t elem_size = 0, elem_align = 0;
    if (!layout(ir, array->element, &elem_size, &elem_align, 0)) return false;
    unsigned word = backend_pointer_bits / 8;
    if (size != 2 * word) return false;
    if (elem_size && lo > (uint64_t)LIMIT / elem_size) return false;
    unsigned target_sym = 0;
    int64_t addend = 0;
    if (base_expr->kind==DYN_EXPR_ARRAY && ctx->literal_offsets && ctx->literal_offsets[e->left] && ctx->literals_symbol) {
      target_sym = ctx->literals_symbol;
      uint64_t byte_off = (uint64_t)(ctx->literal_offsets[e->left] - 1) + lo * (uint64_t)elem_size;
      if (byte_off > (uint64_t)INT64_MAX) return false;
      addend = (int64_t)byte_off;
    } else if (base_expr->kind==DYN_EXPR_GLOBAL && base_expr->integer<ir->global_count &&
               ir->globals[base_expr->integer].is_const && ctx->global_symbols[base_expr->integer]) {
      target_sym = ctx->global_symbols[base_expr->integer];
      uint64_t byte_off = lo * (uint64_t)elem_size;
      if (byte_off > (uint64_t)INT64_MAX) return false;
      addend = (int64_t)byte_off;
    } else {
      return false;
    }
    if (!constant_relocation(ctx, offset, target_sym, addend)) return false;
    uint64_t slen = hi - lo;
    for (unsigned i=0;i<word;++i) ctx->constants_data.data[offset+word+i]=(unsigned char)(slen>>(8*i));
    return true;
  }
  if (e->kind==DYN_EXPR_ENUM && payload_enum(ir,type) && e->integer<ir->variant_count) {
    const DynIrEnum *en=&ir->enums[type-DYN_TYPE_ENUM_BASE]; const DynIrVariant *variant=&ir->variants[e->integer];
    unsigned tag_size=(memory_bits(en->tag_type)+7)/8;
    for (unsigned i=0;i<tag_size;++i) ctx->constants_data.data[offset+i]=(unsigned char)(variant->tag>>(8*i));
    if (variant->payload_type==DYN_TYPE_VOID) return true;
    unsigned a=(unsigned)en->payload_alignment;
    return e->item_count==1 && e->item_start<ir->item_count && constant_value(ctx,ir,variant->payload_type,
      ir->items[e->item_start].expression,offset+((tag_size+a-1)&~(a-1)),depth+1);
  }
  if (e->kind==DYN_EXPR_ARRAY && (dyn_type_is_array(type) || dyn_type_is_simd(type))) {
    bool simd = dyn_type_is_simd(type);
    DynType elem_type = simd ? dyn_simd_elem(type) : ir->arrays[type-DYN_TYPE_ARRAY_BASE].element;
    uint64_t arr_len = simd ? dyn_simd_lanes(type) : ir->arrays[type-DYN_TYPE_ARRAY_BASE].length;
    uint32_t element,a;
    if (e->item_count>arr_len || (uint64_t)e->item_start+e->item_count>ir->item_count || !layout(ir,elem_type,&element,&a,0)) return false;
    for (unsigned i=0;i<e->item_count;++i) if (!constant_value(ctx,ir,elem_type,ir->items[e->item_start+i].expression,offset+i*element,depth+1)) return false;
    return true;
  }
  if (e->kind==DYN_EXPR_CAST && dyn_type_is_simd(type) && e->left<ir->expression_count) {
    DynType src = ir->expressions[e->left].type;
    if (src == type) return constant_value(ctx, ir, type, e->left, offset, depth + 1);
    DynType elem_type = dyn_simd_elem(type);
    uint32_t element, a;
    if (!layout(ir, elem_type, &element, &a, 0)) return false;
    if (!constant_value(ctx, ir, elem_type, e->left, offset, depth + 1)) return false;
    unsigned lanes = dyn_simd_lanes(type);
    for (unsigned i = 1; i < lanes; ++i)
      memcpy(ctx->constants_data.data + offset + i * element, ctx->constants_data.data + offset, element);
    return true;
  }
  if (e->kind==DYN_EXPR_BITCAST && e->left<ir->expression_count &&
      (dyn_type_is_simd(type) || dyn_type_is_simd(ir->expressions[e->left].type))) {
    return constant_value(ctx, ir, ir->expressions[e->left].type, e->left, offset, depth + 1);
  }
  if (e->kind==DYN_EXPR_STRUCT && dyn_type_is_struct(type)) {
    const DynIrStruct *record=&ir->structs[type-DYN_TYPE_STRUCT_BASE];
    if ((uint64_t)e->item_start+e->item_count>ir->item_count) return false;
    for (unsigned i=0;i<e->item_count;++i) {
      unsigned field=ir->items[e->item_start+i].field_index; uint32_t at;
      if (!field_offset(ir,type,field,&at)) return false;
      const DynIrField *definition=&ir->fields[record->field_start+field];
      DynExprId value=ir->items[e->item_start+i].expression;
      if (!constant_value(ctx,ir,definition->type,value,offset+at,depth+1)) return false;
    }
    return true;
  }
  return false;
}
/* Lays out every outermost struct or array literal of 16 to 512 bytes whose
   fields are all constant and mostly nonzero, so code copies or reads it
   instead of building it field by field. An array literal that a read-only
   slice takes, such as the fields and variants of #typeof(T), is laid out
   whatever its size: the slice must outlive the expression, and building a
   large one cost a stack frame and a store per element at every use. */
enum { LITERAL_NESTED = 1, LITERAL_SLICED = 2, LITERAL_GLOBAL = 4 };
static bool constant_literals(BackendContext *ctx, const DynIrProgram *ir) {
  /* No early return for a program without expressions (an empty main): the
     debug trace header below still needs its symbol. */
  unsigned char *nested = calloc(ir->expression_count ? ir->expression_count : 1, 1);
  if (!nested) return false;
  for (size_t i = 0; i < ir->global_count; ++i) {
    const DynIrGlobal *g = &ir->globals[i];
    if (ctx->global_live[i] && !g->foreign && g->initializer < ir->expression_count)
      nested[g->initializer] |= LITERAL_GLOBAL;
  }
  uint32_t *candidates = NULL;
  size_t cand_count = 0, cand_capacity = 0;
  const unsigned char *live = ctx->expression_live;
  for (size_t id = 0; id < ir->expression_count; ++id) {
    if (live && !live[id]) continue;
    const DynIrExpr *e = &ir->expressions[id];
    if (e->kind == DYN_EXPR_SLICE) {
      if (e->left < ir->expression_count && ir->expressions[e->left].kind == DYN_EXPR_ARRAY) {
        bool const_slice = e->type == DYN_TYPE_STRING ||
          (dyn_type_is_slice(e->type) && e->type - DYN_TYPE_SLICE_BASE < ir->slice_count &&
           ir->slices[e->type - DYN_TYPE_SLICE_BASE].is_const);
        if (const_slice) nested[e->left] |= LITERAL_SLICED;
      }
      continue;
    }
    if (e->kind != DYN_EXPR_STRUCT && e->kind != DYN_EXPR_ARRAY) continue;
    if (cand_count == cand_capacity) {
      size_t ncap = cand_capacity ? cand_capacity * 2 : 256;
      uint32_t *grown = realloc(candidates, ncap * sizeof(*grown));
      if (!grown) { free(candidates); free(nested); return false; }
      candidates = grown; cand_capacity = ncap;
    }
    candidates[cand_count++] = (uint32_t)id;
    if ((uint64_t)e->item_start + e->item_count > ir->item_count) continue;
    for (uint32_t i = 0; i < e->item_count; ++i) {
      DynExprId item = ir->items[e->item_start + i].expression;
      if (item < ir->expression_count) nested[item] |= LITERAL_NESTED;
    }
  }
  bool any = false;
  /* Equal images, relocations included, share one copy: each #typeof(T) of
     the same type, and every repeat of the same literal, builds the same
     bytes. Open addressing over the images kept so far.
     Pass 0 lays out sliced constant arrays first and assigns literals_symbol,
     so pass 1 (and constant global initializers) can reference them in
     constant_value via DYN_EXPR_SLICE. */
  struct LiteralImage { uint64_t hash; uint32_t at, size, relocation, relocations; } *images = NULL;
  size_t image_count = 0, image_capacity = 0;
  for (unsigned pass = 0; pass < 2; ++pass) {
    if (pass == 1 && any && !ctx->literals_symbol) ctx->literals_symbol = (unsigned)ctx->runtime_base++;
    for (size_t ci = 0; ci < cand_count; ++ci) {
      size_t id = candidates[ci];
      const DynIrExpr *e = &ir->expressions[id];
      uint32_t size = 0, alignment = 0;
      bool sliced = nested[id] == LITERAL_SLICED;
      if (pass == 0 ? !sliced : (sliced || (nested[id] & (LITERAL_NESTED | LITERAL_GLOBAL)))) continue;
      if (!aggregate(ir, e->type) || !layout(ir, e->type, &size, &alignment, 0) ||
          (!sliced && (size < 16 || size > 512))) continue;
      size_t lit_align = alignment > 8 ? alignment : 8;
      size_t previous = ctx->constants_data.n, at = (previous + lit_align - 1) & ~(lit_align - 1), rodata = ctx->rodata.n;
      size_t relocations = ctx->constant_relocation_count;
      if (at > LIMIT || size > LIMIT - at || !reserve(&ctx->constants_data, at + size)) { free(candidates); free(nested); free(images); return false; }
      memset(ctx->constants_data.data + previous, 0, at + size - previous);
      ctx->constants_data.n = at + size;
      bool dense = false;
      if (constant_value(ctx, ir, e->type, (DynExprId)id, (uint32_t)at, 0)) {
        /* Building a literal costs a zero fill plus a store per nonzero word;
           the image costs every byte. Keep images that are mostly nonzero. */
        uint32_t words = (size + 7) / 8, used = 0;
        for (uint32_t w = 0; w < words; ++w) {
          bool nonzero = false;
          for (uint32_t i = w * 8; !nonzero && i < size && i < w * 8 + 8; ++i) nonzero = ctx->constants_data.data[at + i] != 0;
          for (size_t r = relocations; !nonzero && r < ctx->constant_relocation_count; ++r)
            nonzero = ctx->constant_relocations[r].r_offset / 8 == (at / 8) + w;
          used += nonzero;
        }
        dense = sliced || 2 * used >= words;
      }
      if (dense) {
        uint32_t relocation_count = (uint32_t)(ctx->constant_relocation_count - relocations);
        uint64_t hash = bytes_hash((const char *)ctx->constants_data.data + at, size) ^ (uint64_t)relocation_count * 0x9e3779b97f4a7c15ull;
        for (size_t r = relocations; r < ctx->constant_relocation_count; ++r) {
          const Elf64_Rela *rela = &ctx->constant_relocations[r];
          hash = (hash ^ (rela->r_offset - at) ^ ((uint64_t)rela->r_info << 17) ^ (uint64_t)rela->r_addend) * 0x100000001b3ull;
        }
        if (2 * (image_count + 1) > image_capacity) {
          size_t capacity = image_capacity ? 2 * image_capacity : 256;
          struct LiteralImage *grown = calloc(capacity, sizeof(*grown));
          if (!grown) { free(candidates); free(nested); free(images); return false; }
          for (size_t i = 0; i < image_capacity; ++i) {
            if (!images[i].size) continue;
            size_t j = images[i].hash & (capacity - 1);
            while (grown[j].size) j = (j + 1) & (capacity - 1);
            grown[j] = images[i];
          }
          free(images); images = grown; image_capacity = capacity;
        }
        size_t j = hash & (image_capacity - 1);
        uint32_t shared = UINT32_MAX;
        for (; images[j].size; j = (j + 1) & (image_capacity - 1)) {
          const struct LiteralImage *image = &images[j];
          if (image->hash != hash || image->size != size || image->relocations != relocation_count ||
              (image->at & (lit_align - 1)) != 0 ||
              memcmp(ctx->constants_data.data + image->at, ctx->constants_data.data + at, size)) continue;
          bool same = true;
          for (uint32_t r = 0; same && r < relocation_count; ++r) {
            const Elf64_Rela *mine = &ctx->constant_relocations[relocations + r];
            const Elf64_Rela *theirs = &ctx->constant_relocations[image->relocation + r];
            same = mine->r_offset - at == theirs->r_offset - image->at && mine->r_info == theirs->r_info &&
                   mine->r_addend == theirs->r_addend;
          }
          if (same) { shared = image->at; break; }
        }
        if (shared != UINT32_MAX) {
          ctx->literal_offsets[id] = shared + 1;
          dense = false;
        } else {
          /* A zero size marks a free slot: empty images are not shared. */
          if (size) {
            images[j] = (struct LiteralImage){hash, (uint32_t)at, size, (uint32_t)relocations, relocation_count};
            ++image_count;
          }
          ctx->literal_offsets[id] = (uint32_t)at + 1;
          if (lit_align > ctx->constants_align) ctx->constants_align = (uint32_t)lit_align;
        }
        any = true;
      }
      if (!dense) {
        ctx->constants_data.n = previous; ctx->rodata.n = rodata; ctx->constant_relocation_count = relocations;
      }
    }
  }
  free(candidates);
  free(nested);
  free(images);
  if (ctx->trace_table) {
    /* The trace header {text start, table}: two pointers relocated once the
       table is written after the last function. */
    size_t at = align8(ctx->constants_data.n);
    if (at > LIMIT - 16 || !reserve(&ctx->constants_data, at + 16)) return false;
    memset(ctx->constants_data.data + ctx->constants_data.n, 0, at + 16 - ctx->constants_data.n);
    ctx->constants_data.n = at + 16;
    ctx->trace_header = (uint32_t)at;
    any = true;
  }
  if (ctx->profile_generate) {
    /* The profile header, six words written once the code is: see
       profile_header_write. */
    size_t at = align8(ctx->constants_data.n);
    if (at > LIMIT - 48 || !reserve(&ctx->constants_data, at + 48)) return false;
    memset(ctx->constants_data.data + ctx->constants_data.n, 0, at + 48 - ctx->constants_data.n);
    ctx->constants_data.n = at + 48;
    ctx->profile_header = (uint32_t)at;
    any = true;
  }
  if (any && !ctx->literals_symbol) ctx->literals_symbol = (unsigned)ctx->runtime_base++;
  return true;
}
static unsigned dwarf_type_get(const BackendContext *ctx, DynType t) {
  if (!ctx->dwarf_type_cap) return 0;
  size_t mask = ctx->dwarf_type_cap - 1;
  size_t i = ((size_t)t * 2654435761u) & mask;
  for (;;) {
    if (!ctx->dwarf_types[i].value) return 0;
    if (ctx->dwarf_types[i].key == t) return ctx->dwarf_types[i].value;
    i = (i + 1) & mask;
  }
}
static void dwarf_type_set(BackendContext *ctx, DynType t, unsigned val) {
  if (!val) return;
  if ((ctx->dwarf_type_count + 1) * 2 > ctx->dwarf_type_cap) {
    size_t ncap = ctx->dwarf_type_cap ? ctx->dwarf_type_cap * 2 : 1024;
    struct DwarfTypeEntry *nt = calloc(ncap, sizeof(*nt));
    if (!nt) return;
    size_t nmask = ncap - 1;
    for (size_t j = 0; j < ctx->dwarf_type_cap; ++j) {
      if (!ctx->dwarf_types[j].value) continue;
      size_t k = ((size_t)ctx->dwarf_types[j].key * 2654435761u) & nmask;
      while (nt[k].value) k = (k + 1) & nmask;
      nt[k] = ctx->dwarf_types[j];
    }
    free(ctx->dwarf_types);
    ctx->dwarf_types = nt;
    ctx->dwarf_type_cap = ncap;
  }
  size_t mask = ctx->dwarf_type_cap - 1;
  size_t i = ((size_t)t * 2654435761u) & mask;
  for (;;) {
    if (!ctx->dwarf_types[i].value) {
      ctx->dwarf_types[i].key = t;
      ctx->dwarf_types[i].value = val;
      ++ctx->dwarf_type_count;
      return;
    }
    if (ctx->dwarf_types[i].key == t) {
      ctx->dwarf_types[i].value = val;
      return;
    }
    i = (i + 1) & mask;
  }
}
/* Mirrors codegen.c debug_type. Unknown types yield zero and omit the variable. */
static unsigned dwarf_type(BackendContext *ctx, const DynIrProgram *ir, DynType t, unsigned depth) {
  if (t >= DYN_TYPE_PARAM_BASE || depth > 64) return 0;
  unsigned cached = dwarf_type_get(ctx, t);
  if (cached) return cached - 1;
  BackendDwarf *d = ctx->dwarf;
  unsigned id = 0;
  const char *name = dyn_type_name(t);
  if (integer_type(t) || float_type(t) || int128_type(t)) {
    unsigned encoding = t == DYN_TYPE_BOOL ? 2 : float_type(t) ? 4 : (signed_scalar(t) || t == DYN_TYPE_I128) ? 5 : 7;
    unsigned bytes = int128_type(t) ? 16 : (memory_bits(t) + 7) / 8;
    id = backend_dwarf_base_type(d, name, encoding, bytes);
  } else if (t == DYN_TYPE_RAWPTR || t == DYN_TYPE_CSTR || dyn_type_is_function(t)) {
    id = backend_dwarf_pointer_type(d, 0);
  } else if (dyn_type_is_pointer(t)) {
    dwarf_type_set(ctx, t, 1 + (id = backend_dwarf_pointer_type(d, 0)));
    unsigned target = dwarf_type(ctx, ir, ir->pointers[t - DYN_TYPE_POINTER_BASE].pointee, depth + 1);
    if (target) id = backend_dwarf_pointer_type(d, target);
  } else if (t == DYN_TYPE_ANY) {
    id = backend_dwarf_struct_type(d, "any", 16, 2);
    if (id) {
      backend_dwarf_member(d, id, 0, "type", dwarf_type(ctx, ir, DYN_TYPE_U64, depth + 1), 0);
      backend_dwarf_member(d, id, 1, "data", dwarf_type(ctx, ir, DYN_TYPE_RAWPTR, depth + 1), 8);
    }
  } else if (dyn_type_is_slice(t) || t == DYN_TYPE_STRING) {
    DynType element = t == DYN_TYPE_STRING ? DYN_TYPE_U8 : ir->slices[t - DYN_TYPE_SLICE_BASE].element;
    id = backend_dwarf_struct_type(d, name, backend_pointer_bits / 4, 2);
    if (id) {
      dwarf_type_set(ctx, t, id + 1);
      unsigned data = dwarf_type(ctx, ir, element, depth + 1);
      backend_dwarf_member(d, id, 0, "data", data ? backend_dwarf_pointer_type(d, data) : dwarf_type(ctx, ir, DYN_TYPE_RAWPTR, depth + 1), 0);
      backend_dwarf_member(d, id, 1, "len", dwarf_type(ctx, ir, DYN_TYPE_USIZE, depth + 1), backend_pointer_bits / 8);
    }
  } else if (dyn_type_is_array(t) && t - DYN_TYPE_ARRAY_BASE < ir->array_count) {
    const DynIrArray *array = &ir->arrays[t - DYN_TYPE_ARRAY_BASE];
    id = backend_dwarf_array_type(d, dwarf_type(ctx, ir, array->element, depth + 1), array->length);
  } else if (dyn_type_is_simd(t)) {
    id = backend_dwarf_array_type(d, dwarf_type(ctx, ir, dyn_simd_elem(t), depth + 1), dyn_simd_lanes(t));
  } else if (dyn_type_is_struct(t) && t - DYN_TYPE_STRUCT_BASE < ir->struct_count) {
    const DynIrStruct *record = &ir->structs[t - DYN_TYPE_STRUCT_BASE];
    char readable[4096];
    const char *rec_name = record->name;
    if (record->module_owner && ctx->debug_source && ctx->debug_source->modules.count &&
        !strchr(record->name, '<') && !strchr(record->name, '[')) {
      const char *mpath = dyn_source_module_symbol_path(ctx->debug_source, dyn_source_module_at(ctx->debug_source, record->span.start_byte));
      size_t used = 0;
      if (mpath && dyn_symbol_readable_path(mpath, readable, sizeof(readable), &used) &&
          dyn_symbol_append(readable, sizeof(readable), &used, ".", 1) &&
          dyn_symbol_append(readable, sizeof(readable), &used, record->name, strlen(record->name)))
        rec_name = readable;
    } else if (dyn_symbol_readable(record->name, readable, sizeof(readable))) {
      rec_name = readable;
    }
    id = (record->is_union ? backend_dwarf_union_type : backend_dwarf_struct_type)(
        d, rec_name, record->size, record->field_count);
    if (id) {
      dwarf_type_set(ctx, t, id + 1);
      for (uint32_t i = 0; i < record->field_count; ++i) {
        const DynIrField *field = &ir->fields[record->field_start + i];
        uint32_t offset;
        if (field_offset(ir, t, i, &offset))
          backend_dwarf_member(d, id, i, field->name, dwarf_type(ctx, ir, field->type, depth + 1), offset);
      }
    }
  } else if (dyn_type_is_enum(t) && t - DYN_TYPE_ENUM_BASE < ir->enum_count) {
    const DynIrEnum *e = &ir->enums[t - DYN_TYPE_ENUM_BASE];
    char readable[4096];
    const char *enum_name = e->name;
    if (e->module_owner && ctx->debug_source && ctx->debug_source->modules.count &&
        !strchr(e->name, '<') && !strchr(e->name, '!') && !strchr(e->name, '|')) {
      const char *mpath = dyn_source_module_symbol_path(ctx->debug_source, dyn_source_module_at(ctx->debug_source, e->span.start_byte));
      size_t used = 0;
      if (mpath && dyn_symbol_readable_path(mpath, readable, sizeof(readable), &used) &&
          dyn_symbol_append(readable, sizeof(readable), &used, ".", 1) &&
          dyn_symbol_append(readable, sizeof(readable), &used, e->name, strlen(e->name)))
        enum_name = readable;
    } else if (dyn_symbol_readable(e->name, readable, sizeof(readable))) {
      enum_name = readable;
    }
    unsigned tag = backend_dwarf_enum_type(d, enum_name, dwarf_type(ctx, ir, e->tag_type, depth + 1),
                                           (memory_bits(e->tag_type) + 7) / 8, e->variant_count);
    for (uint32_t i = 0; tag && i < e->variant_count; ++i) {
      const DynIrVariant *v = &ir->variants[e->variant_start + i];
      backend_dwarf_enumerator(d, tag, i, v->name, (int64_t)v->tag);
    }
    id = tag;
    if (tag && e->has_payload) {
      /* Mirrors codegen.c: tag at zero, payload union at the payload alignment. */
      id = backend_dwarf_struct_type(d, enum_name, e->size, 2);
      unsigned payload = backend_dwarf_union_type(d, "payload", e->payload_size, e->variant_count);
      for (uint32_t i = 0; payload && i < e->variant_count; ++i) {
        const DynIrVariant *v = &ir->variants[e->variant_start + i];
        if (v->payload_type != DYN_TYPE_VOID)
          backend_dwarf_member(d, payload, i, v->name, dwarf_type(ctx, ir, v->payload_type, depth + 1), 0);
      }
      if (id) {
        backend_dwarf_member(d, id, 0, "tag", tag, 0);
        if (payload) backend_dwarf_member(d, id, 1, "payload", payload, e->payload_alignment);
      }
    }
  }
  dwarf_type_set(ctx, t, id + 1);
  return id;
}
static bool dwarf_variables(BackendContext *ctx, const DynIrProgram *ir, const DynIrFunction *f) {
  for (uint32_t i = 0; i < f->local_count; ++i) {
    const DynIrLocal *local = &ir->locals[f->local_start + i];
    bool parameter = false;
    for (uint32_t j = 0; j < f->param_count; ++j)
      parameter |= ir->params[f->param_start + j].local_id == f->local_start + i;
    if (!ctx->local_offsets[i]) {
      if (!ctx->local_locs_active || i >= ctx->local_capacity) continue;
      uint32_t count = ctx->local_loc_count[i];
      if (!count && !parameter) continue;
      unsigned type = dwarf_type(ctx, ir, local->type, 0);
      if (!backend_dwarf_variable_locs(ctx->dwarf, local->name, type, parameter, 0, 0,
                                       count ? ctx->local_locs + ctx->local_loc_first[i] : NULL, count))
        return false;
      continue;
    }
    unsigned type = dwarf_type(ctx, ir, local->type, 0);
    size_t begin = parameter ? 0 : ctx->local_scope_begin[i], end = parameter ? 0 : ctx->local_scope_end[i];
    if (!backend_dwarf_variable(ctx->dwarf, local->name, type,
                                (int32_t)ctx->local_offsets[i] - (ctx->t32 && ctx->soft_float ? 64 : 0), parameter, begin, end)) return false;
  }
  return true;
}
static int compare_names(const void *a, const void *b) {
  return strcmp(*(const char *const *)a, *(const char *const *)b);
}
/* Mirrors codegen.c function_symbol: sorted foreign names keep this linear-logarithmic. */
static bool suffix_functions(BackendContext *ctx, const DynIrProgram *ir) {
  size_t count=0;
  const char **foreign=malloc((ir->function_count?ir->function_count:1)*sizeof(*foreign));
  if (!foreign) return false;
  for (size_t i=0;i<ir->function_count;++i)
    if (ir->functions[i].foreign || ir->functions[i].exported) foreign[count++]=ir->functions[i].link_name;
  qsort(foreign,count,sizeof(*foreign),compare_names);
  for (size_t i=0;i<ir->function_count;++i) {
    const DynIrFunction *f=&ir->functions[i];
    const char *name=f->symbol ? f->symbol : f->name;
    ctx->function_suffixed[i]=!f->foreign && !f->exported && !f->is_main && name &&
      (!strcmp(name,"exit") || !strcmp(name,"_exit") ||
       bsearch(&name,foreign,count,sizeof(*foreign),compare_names));
  }
  free(foreign);
  return true;
}
#include "reachability.inc"
/* --no-float: an f32 or f64 value anywhere in the code the program reaches
   (its own and the library's, after unused functions and case arms are
   dropped) is an error naming the use. */
static bool no_float_type(DynType type) { return type == DYN_TYPE_F32 || type == DYN_TYPE_F64 || dyn_simd_is_float(type); }
static bool no_float_check(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir) {
  unsigned reported = 0;
  for (size_t i = 0; i < ir->function_count && reported < 8; ++i) {
    const DynIrFunction *f = &ir->functions[i];
    if (!ctx->function_live[i] || f->generic) continue;
    bool uses = no_float_type(f->return_type);
    for (uint32_t k = 0; !uses && k < f->param_count && f->param_start + k < ir->param_count; ++k)
      uses = no_float_type(ir->params[f->param_start + k].type);
    if (!uses) continue;
    char message[512];
    snprintf(message, sizeof(message), "--no-float: %s '%s' takes or returns a float", f->foreign ? "extern fn" : "function",
             report_name(f));
    dyn_diagnostic_source("error", source, f->source_offset, f->source_offset + 1, message);
    ++reported;
  }
  for (size_t i = 0; i < ir->expression_count && reported < 8; ++i) {
    const DynIrExpr *e = &ir->expressions[i];
    if (!ctx->expression_live || !ctx->expression_live[i] || !no_float_type(e->type)) continue;
    char message[256];
    snprintf(message, sizeof(message), "--no-float: this is a %s value; float code needs FP registers",
             dyn_type_name(e->type));
    dyn_diagnostic_source("error", source, e->span.start_byte, e->span.end_byte, message);
    ++reported;
  }
  for (size_t i = 0; i < ir->global_count && reported < 8; ++i) {
    if (!ctx->global_live[i] || !no_float_type(ir->globals[i].type)) continue;
    char message[256];
    snprintf(message, sizeof(message), "--no-float: global '%s' is a float", ir->globals[i].symbol);
    dyn_diagnostic_source("error", source, ir->globals[i].span.start_byte, ir->globals[i].span.end_byte, message);
    ++reported;
  }
  return !reported;
}
/* The weak default dyn_stack_limit word in .data. */
static bool stack_limit_word(BackendContext *ctx, uint32_t *offset) {
  unsigned word=backend_pointer_bits/8;
  size_t at=align8(ctx->data_image.n);
  if (at>LIMIT-8 || !reserve(&ctx->data_image,at+8)) return false;
  memset(ctx->data_image.data+ctx->data_image.n,0,at+8-ctx->data_image.n);
  /* An export fn entry starts on the loader's stack, which nothing describes:
     the word starts at 0 (no limit) until the program sets it. */
  bool loader_stack=ctx->entry_function!=SIZE_MAX;
  uint64_t value=!ctx->bare_stack_checks || ctx->stack_limit_relocated || loader_stack ? 0 : ctx->bare_stack_limit;
  for (unsigned k=0;k<word;++k) ctx->data_image.data[at+k]=(unsigned char)(value>>(8*k));
  ctx->data_image.n=at+word;
  *offset=(uint32_t)at;
  if (ctx->bare_stack_checks && ctx->stack_limit_relocated && !loader_stack) {
    if (!ctx->runtime_index[RUNTIME_STACK_LIMIT_VALUE])
      ctx->runtime_index[RUNTIME_STACK_LIMIT_VALUE] = (unsigned)(ctx->runtime_base + ctx->runtime_count++);
    if (ctx->data_relocation_count==ctx->data_relocation_capacity &&
        !grow_relocations(&ctx->data_relocations,&ctx->data_relocation_capacity)) return false;
    ctx->data_relocations[ctx->data_relocation_count++]=(Elf64_Rela){.r_offset=at,
      .r_info=ELF64_R_INFO(ctx->runtime_index[RUNTIME_STACK_LIMIT_VALUE],ctx->t32?2:ctx->rv32?1:ctx->rv64?2:ctx->a64?R_AARCH64_ABS64:R_X86_64_64)};
  }
  return true;
}

/* A board's name for a global: its name in the main module, else the
   module's import path, a dot and the name ("./mm.root_table"). */
static bool board_global_matches(const DynIrGlobal *g, const char *qualified) {
  if (g->foreign || !g->name) return false;
  const char *dot = strrchr(qualified, '.');
  if (!dot || dot == qualified)
    return g->module_owner == 0 && !strcmp(g->name, qualified);
  size_t path_len = (size_t)(dot - qualified);
  char path[512];
  if (path_len >= sizeof(path)) return false;
  memcpy(path, qualified, path_len);
  path[path_len] = 0;
  if (g->module_owner == dyn_module_owner_value(path) && !strcmp(g->name, dot + 1))
    return true;
  /* Legacy rewritten name fallback. */
  static const char digits[] = "0123456789abcdef";
  char legacy[1024];
  size_t used = 5;
  memcpy(legacy, "dyn_m", 5);
  for (size_t i = 0; i < path_len && used + 3 < sizeof(legacy); ++i) {
    legacy[used++] = digits[(unsigned char)qualified[i] >> 4];
    legacy[used++] = digits[(unsigned char)qualified[i] & 15];
  }
  snprintf(legacy + used, sizeof(legacy) - used, "_%s", dot + 1);
  return !strcmp(g->name, legacy);
}
/* Finds each global a board places; reports the board's position for a
   name the program does not define. */
static bool board_placement(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir) {
  const DynBoard *board = source->context.optimization ? (const DynBoard *)source->context.optimization->board : NULL;
  if (!board || source->context.runtime_support || !board->section_count) return true;
  if (board->section_count > 64) return false;
  ctx->global_placed = calloc(ir->global_count ? ir->global_count : 1, 1);
  if (!ctx->global_placed) return false;
  bool ok = true;
  for (size_t k = 0; k < board->section_count; ++k) {
    const DynBoardSection *section = &board->sections[k];
    ctx->placed[k].name = section->name;
    ctx->placed[k].align = section->align > 8 ? (uint32_t)section->align : 8;
    for (size_t n = 0; n < section->global_count; ++n) {
      size_t found = ir->global_count;
      for (size_t i = 0; i < ir->global_count && found == ir->global_count; ++i)
        if (board_global_matches(&ir->globals[i], section->globals[n].text)) found = i;
      const char *problem = found == ir->global_count ? "the program has no global named %s"
                            : ir->globals[found].is_const ? "%s is a const; only variables are placed"
                            : ctx->global_placed[found] ? "%s is placed twice" : NULL;
      if (problem) {
        char message[640];
        snprintf(message, sizeof(message), problem, section->globals[n].text);
        fprintf(stderr, "%s:%u:%u: error: sections[%zu].globals: %s\n", board->path, section->globals[n].line,
                section->globals[n].column, k, message);
        ok = false;
        continue;
      }
      ctx->global_placed[found] = (unsigned char)(k + 1);
    }
  }
  ctx->placed_count = (unsigned)board->section_count;
  return ok;
}
/* Lays the placed globals out in board order: constant initializers as
   .data does, the rest zeroed (their initializer code still runs). */
static bool placed_storage(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir) {
  const DynBoard *board = source->context.optimization ? (const DynBoard *)source->context.optimization->board : NULL;
  for (unsigned k = 0; ctx->global_placed && k < ctx->placed_count; ++k) {
    const DynBoardSection *section = &board->sections[k];
    for (size_t n = 0; n < section->global_count; ++n) {
      size_t i = 0;
      while (i < ir->global_count && !board_global_matches(&ir->globals[i], section->globals[n].text)) ++i;
      if (i == ir->global_count || !ctx->global_live[i]) continue;
      const DynIrGlobal *g = &ir->globals[i];
      uint32_t size, alignment;
      if (!layout(ir, g->type, &size, &alignment, 0)) return false;
      /* constant_value builds into constants_data: swap the section in. */
      Bytes swap_bytes = ctx->constants_data; ctx->constants_data = ctx->placed[k].image; ctx->placed[k].image = swap_bytes;
      Elf64_Rela *swap_relocations = ctx->constant_relocations; ctx->constant_relocations = ctx->placed[k].relocations; ctx->placed[k].relocations = swap_relocations;
      size_t swap_count = ctx->constant_relocation_count; ctx->constant_relocation_count = ctx->placed[k].relocation_count; ctx->placed[k].relocation_count = swap_count;
      size_t swap_capacity = ctx->constant_relocation_capacity; ctx->constant_relocation_capacity = ctx->placed[k].relocation_capacity; ctx->placed[k].relocation_capacity = swap_capacity;
      uint32_t req_align = global_storage_alignment(g->type, size, alignment, g->alignment);
      size_t previous = ctx->constants_data.n, at = align_global(previous, g->type, size, alignment, g->alignment), rodata = ctx->rodata.n;
      size_t relocations = ctx->constant_relocation_count;
      bool room = at <= LIMIT && size <= LIMIT - at && reserve(&ctx->constants_data, at + size);
      if (room) {
        memset(ctx->constants_data.data + previous, 0, at + size - previous);
        ctx->constants_data.n = at + size;
        ctx->constant_offsets[i] = (uint32_t)at;
        if (g->initializer != DYN_NO_EXPR && constant_value(ctx, ir, g->type, g->initializer, (uint32_t)at, 0)) {
          ctx->global_static[i] = ctx->global_data[i] = true;
          ctx->placed[k].data = true;
        } else {
          memset(ctx->constants_data.data + at, 0, size);
          ctx->rodata.n = rodata;
          ctx->constant_relocation_count = relocations;
        }
      }
      swap_bytes = ctx->constants_data; ctx->constants_data = ctx->placed[k].image; ctx->placed[k].image = swap_bytes;
      swap_relocations = ctx->constant_relocations; ctx->constant_relocations = ctx->placed[k].relocations; ctx->placed[k].relocations = swap_relocations;
      swap_count = ctx->constant_relocation_count; ctx->constant_relocation_count = ctx->placed[k].relocation_count; ctx->placed[k].relocation_count = swap_count;
      swap_capacity = ctx->constant_relocation_capacity; ctx->constant_relocation_capacity = ctx->placed[k].relocation_capacity; ctx->placed[k].relocation_capacity = swap_capacity;
      if (!room) return false;
      if (req_align > ctx->placed[k].align) ctx->placed[k].align = req_align;
    }
  }
  return true;
}

typedef struct {
  BackendContext *ctx;
  const DynSource *source;
  const DynIrProgram *ir;
  const DynLocationIndex *locations;
  Elf64_Sym *symbols;
  char *strings;
  size_t *names;
  size_t string_limit;
} EmitFunctionsState;
typedef struct { uint64_t weight; size_t index; } HotFunctionEntry;
static int compare_hot_functions(const void *pa, const void *pb) {
  const HotFunctionEntry *a = pa, *b = pb;
  if (a->weight != b->weight) return a->weight > b->weight ? -1 : 1;
  return a->index < b->index ? -1 : a->index > b->index ? 1 : 0;
}
static bool build_function_order(BackendContext *ctx, const DynIrProgram *ir) {
  size_t live = 0;
  bool has_weights = false;
  for (size_t i = 0; i < ir->function_count; ++i) {
    if (!ctx->function_live[i]) continue;
    ++live;
    if (!ir->functions[i].foreign && ir->functions[i].profile_weight > 0) has_weights = true;
  }
  if (!live) { ctx->function_order = NULL; ctx->function_order_count = 0; return true; }
  size_t *order = malloc(live * sizeof(*order));
  if (!order) return false;
  if (has_weights && !ctx->debug_mode) {
    HotFunctionEntry *entries = malloc(live * sizeof(*entries));
    if (!entries) { free(order); return false; }
    size_t n = 0;
    for (size_t i = 0; i < ir->function_count; ++i) {
      if (!ctx->function_live[i]) continue;
      uint64_t w = ir->functions[i].foreign ? 0 : ir->functions[i].profile_weight;
      if (i == ctx->entry_function) w = UINT64_MAX;
      entries[n++] = (HotFunctionEntry){w, i};
    }
    qsort(entries, n, sizeof(*entries), compare_hot_functions);
    for (size_t k = 0; k < n; ++k) order[k] = entries[k].index;
    free(entries);
  } else {
    size_t n = 0;
    for (size_t i = 0; i < ir->function_count; ++i)
      if (ctx->function_live[i]) order[n++] = i;
  }
  ctx->function_order = order;
  ctx->function_order_count = live;
  return true;
}
static bool emit_live_functions(void *raw) {
  EmitFunctionsState *st = raw;
  BackendContext *ctx = st->ctx;
  const DynSource *source = st->source;
  const DynIrProgram *ir = st->ir;
  const DynLocationIndex *locations = st->locations;
  Elf64_Sym *symbols = st->symbols;
  char *strings = st->strings;
  size_t names = *st->names, string_limit = st->string_limit;
  for (size_t ord = 0; ord < ctx->function_order_count; ++ord) {
    size_t i = ctx->function_order[ord];
    const DynIrFunction *f = &ir->functions[i];
    if (!ctx->function_live[i]) continue; /* checked, reachable concrete functions only */
    ssa_pipeline_wait(ctx, i);
    const char *name = function_name(f);
    if (!f->foreign && f->alignment > 1) {
      size_t mask = (size_t)f->alignment - 1;
      if (ctx->a64) {
        while (ctx->text.n & mask) a64_word(ctx, 0xd503201fu);
      } else if (ctx->rv64 || ctx->rv32) {
        while (ctx->text.n & mask) word(ctx, 0x00000013u);
      } else if (ctx->t32) {
        while (ctx->text.n & mask) { byte(ctx, 0x00); byte(ctx, 0xbf); }
      } else {
        while (ctx->text.n & mask) byte(ctx, 0x90);
      }
      if (f->alignment > ctx->text_align) ctx->text_align = f->alignment;
    }
    /* Keep recursive entries stable across changes to preceding functions.
       Padding belongs outside the function's symbol and debug ranges. */
    size_t length = strlen(name) + 1 + (ctx->function_suffixed[i] ? 4 : 0), begin = ctx->text.n;
    /* An asm-only function has no frame for DWARF to describe. */
    if (ctx->dwarf && !f->foreign && !f->asm_only) {
      const char *file; unsigned line,column;
      dyn_location_get(locations,source,f->source_offset,&file,&line,&column);
      if (!backend_dwarf_begin(ctx->dwarf,begin,name,file,line,column)) { *st->names = names; return false; }
      if (f->return_type != DYN_TYPE_VOID)
        backend_dwarf_return_type(ctx->dwarf, dwarf_type(ctx, ir, f->return_type, 0));
    }
    ctx->ssa_entry_pad = 0;
    ctx->trace_row_mark = ctx->trace_row_count;
    bool emitted = length <= string_limit - names && function(ctx, source, ir, f);
    ssa_pipeline_done(ctx, i);
    begin += ctx->ssa_entry_pad;
    if (!emitted) {
      backend_report(ctx, "unsupported by native backend function or emission limit: %s\n", name);
      *st->names = names;
      return false;
    }
    if (ctx->trace_table && !f->foreign && ctx->text.n > begin &&
        !trace_function(ctx, f, source, locations, (uint32_t)begin, ctx->function_symbols[i])) { *st->names = names; return false; }
    if (ctx->dwarf && !f->foreign && !f->asm_only &&
        (!dwarf_variables(ctx, ir, f) || !backend_dwarf_end(ctx->dwarf,ctx->text.n))) { *st->names = names; return false; }
    unsigned char bind = f->foreign||f->is_public||f->is_main||f->exported||f->linked?(imported_into_runtime(source,name)&&!f->foreign?runtime_import_binding(source):STB_GLOBAL):STB_LOCAL;
    symbols[ctx->function_symbols[i]] = (Elf64_Sym){.st_name = (Elf64_Word)names,
      .st_info = ELF64_ST_INFO(bind, STT_FUNC), .st_shndx = f->foreign ? SHN_UNDEF : 1,
      .st_value = f->foreign ? 0 : begin, .st_size = ctx->text.n - begin};
    /* Keep non-exported executable symbols hidden so they cannot interpose libc
       or shared library symbols (e.g. a root `pub fn close` with libsqlite3). */
    if (!f->foreign && (source->context.runtime_support || (bind != STB_LOCAL && !ctx->shared && !f->exported)))
      symbols[ctx->function_symbols[i]].st_other = 2; /* STV_HIDDEN */
    memcpy(strings + names, name, strlen(name));
    if (ctx->function_suffixed[i]) memcpy(strings + names + strlen(name), ".dyn", 4);
    strings[names + length - 1] = 0; names += length;
  }
  *st->names = names;
  return true;
}
static bool emit_object(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, const char *path) {
  ctx->active_ir=ir;
  if ((!ir->function_count && !ctx->shared) || ir->function_count + ir->global_count > SYMBOL_LIMIT) {
    backend_report(ctx, "unsupported by native backend: global/function count\n");
    return false;
  }
  DynLocationIndex locations = {0};
  const DynLocationIndex *active_locations = &locations;
  if (ctx->debug_mode || ctx->dwarf) {
    if (ir->locations.files) active_locations = &ir->locations;
    else if (!dyn_location_build(&locations, source)) return false;
  }
  ctx->debug_source=source; ctx->debug_locations=active_locations;
  if (!suffix_functions(ctx, ir)) { dyn_location_free(&locations); return false; }
  if (!board_placement(ctx, source, ir)) { dyn_location_free(&locations); return false; }
  ctx->entry_function = SIZE_MAX;
  const DynBoard *entry_board = source->context.optimization ? (const DynBoard *)source->context.optimization->board : NULL;
  for (size_t i = 0; entry_board && entry_board->runtime_none && !source->context.runtime_support && i < ir->function_count; ++i)
    if (ir->functions[i].exported && ir->functions[i].link_name && !strcmp(ir->functions[i].link_name, entry_board->entry))
      ctx->entry_function = i;
  if (!reachable_functions(ctx, source, ir)) { dyn_location_free(&locations); return false; }
  if (ctx->profile_generate && !profile_setup(ctx, ir)) { dyn_location_free(&locations); return false; }
  if (ctx->no_float && !no_float_check(ctx, source, ir)) { dyn_location_free(&locations); return false; }
  unsigned mapping_symbol=ctx->dwarf?3+BACKEND_DWARF_SECTION_COUNT:2;
  unsigned section_symbols=mapping_symbol+(ctx->t32?1:0);
  ctx->runtime_base=section_symbols;
  for (size_t i=0;i<ir->function_count;++i)
    ctx->function_symbols[i]=ctx->function_live[i]?(unsigned)ctx->runtime_base++:0;

  for (size_t i=0;i<ir->global_count;++i) ctx->global_symbols[i]=ctx->global_live[i]?(unsigned)ctx->runtime_base++:0;
  /* Reserve byte 0 of .rodata as NUL so empty cstr "" at offset 0 is terminated. */
  { static const char nul = 0; literal_store(ctx, &nul, 1); }
  bool literals = constant_literals(ctx, ir);
  free(ctx->expression_live); ctx->expression_live = NULL;
  if (!literals) { dyn_location_free(&locations); return false; }
  for (size_t i=0;i<ir->global_count;++i) {
    const DynIrGlobal *g=&ir->globals[i]; if (!ctx->global_live[i] || !g->is_const || g->foreign) continue;
    uint32_t size=0,a=0; if (!layout(ir,g->type,&size,&a,0)) { dyn_location_free(&locations); return false; }
    uint32_t g_align = global_storage_alignment(g->type, size, a, g->alignment);
    size_t previous=ctx->constants_data.n, at=align_global(previous,g->type,size,a,g->alignment), rodata=ctx->rodata.n, relocations=ctx->constant_relocation_count;
    if (at>LIMIT || size>LIMIT-at || !reserve(&ctx->constants_data,at+size)) { dyn_location_free(&locations); return false; }
    memset(ctx->constants_data.data+previous,0,at+size-previous); ctx->constants_data.n=at+size;
    if (constant_value(ctx,ir,g->type,g->initializer,(uint32_t)at,0)) {
      if (!source->context.runtime_support && ctx->constant_relocation_count==relocations) {
        size_t ro_prev=ctx->rodata.n, ro_at=align_global(ro_prev,g->type,size,a,g->alignment);
        if (ro_at>LIMIT || size>LIMIT-ro_at || !reserve(&ctx->rodata,ro_at+size)) { dyn_location_free(&locations); return false; }
        memset(ctx->rodata.data+ro_prev,0,ro_at-ro_prev);
        if (size) memcpy(ctx->rodata.data+ro_at,ctx->constants_data.data+at,size);
        ctx->rodata.n=ro_at+size;
        ctx->constants_data.n=previous;
        ctx->global_static[i]=true; ctx->global_rodata[i]=true; ctx->constant_offsets[i]=(uint32_t)ro_at;
        if (g_align > ctx->rodata_align) ctx->rodata_align = g_align;
      } else {
        ctx->global_static[i]=true; ctx->constant_offsets[i]=(uint32_t)at;
        if (g_align > ctx->constants_align) ctx->constants_align = g_align;
      }
    } else {
      ctx->constants_data.n=previous; ctx->rodata.n=rodata; ctx->constant_relocation_count=relocations;
    }
  }
  bool bare_target = ctx->rv32 || ctx->t32 || !strcmp(dyn_context_target(&source->context)->kernel, "none");
  /* Thread-local globals on OS targets live in .tdata (constant initializer)
     or .tbss (zero-initialized). On bare-metal targets they fall back to
     ordinary single-threaded .data/.bss globals. */
  for (size_t i=0; !bare_target && i<ir->global_count; ++i) {
    const DynIrGlobal *g=&ir->globals[i];
    if (!ctx->global_live[i] || !g->is_thread_local || g->foreign) continue;
    ctx->global_tls[i]=true;
    uint32_t size,a; if (!layout(ir,g->type,&size,&a,0)) { dyn_location_free(&locations); return false; }
    uint32_t g_align = global_storage_alignment(g->type, size, a, g->alignment);
    if (g->initializer!=DYN_NO_EXPR) {
      Bytes swap_bytes=ctx->constants_data; ctx->constants_data=ctx->tdata_image; ctx->tdata_image=swap_bytes;
      Elf64_Rela *swap_relocations=ctx->constant_relocations; ctx->constant_relocations=ctx->tdata_relocations; ctx->tdata_relocations=swap_relocations;
      size_t swap_count=ctx->constant_relocation_count; ctx->constant_relocation_count=ctx->tdata_relocation_count; ctx->tdata_relocation_count=swap_count;
      size_t swap_capacity=ctx->constant_relocation_capacity; ctx->constant_relocation_capacity=ctx->tdata_relocation_capacity; ctx->tdata_relocation_capacity=swap_capacity;
      size_t previous=ctx->constants_data.n, at=align_global(previous,g->type,size,a,g->alignment), rodata=ctx->rodata.n, relocations=ctx->constant_relocation_count;
      bool room=at<=LIMIT && size<=LIMIT-at && reserve(&ctx->constants_data,at+size);
      bool ok_init=false;
      if (room) {
        memset(ctx->constants_data.data+previous,0,at+size-previous); ctx->constants_data.n=at+size;
        ok_init=constant_value(ctx,ir,g->type,g->initializer,(uint32_t)at,0);
        if (ok_init) {
          ctx->global_static[i]=ctx->global_tdata[i]=true; ctx->constant_offsets[i]=(uint32_t)at;
          if (g_align > ctx->tdata_align) ctx->tdata_align = g_align;
        } else {
          ctx->constants_data.n=previous; ctx->rodata.n=rodata; ctx->constant_relocation_count=relocations;
        }
      }
      swap_bytes=ctx->constants_data; ctx->constants_data=ctx->tdata_image; ctx->tdata_image=swap_bytes;
      swap_relocations=ctx->constant_relocations; ctx->constant_relocations=ctx->tdata_relocations; ctx->tdata_relocations=swap_relocations;
      swap_count=ctx->constant_relocation_count; ctx->constant_relocation_count=ctx->tdata_relocation_count; ctx->tdata_relocation_count=swap_count;
      swap_capacity=ctx->constant_relocation_capacity; ctx->constant_relocation_capacity=ctx->tdata_relocation_capacity; ctx->tdata_relocation_capacity=swap_capacity;
      if (!room || !ok_init) { backend_report(ctx,"unsupported thread_local initializer: %s\n",g->symbol); dyn_location_free(&locations); return false; }
    } else {
      size_t at=align_global(ctx->tbss_size,g->type,size,a,g->alignment);
      if (at>LIMIT || size>LIMIT-at) { dyn_location_free(&locations); return false; }
      ctx->tbss_size=at+size;
      ctx->global_static[i]=true;
      ctx->constant_offsets[i]=(uint32_t)at;
      if (g_align > ctx->tbss_align) ctx->tbss_align = g_align;
    }
  }
  /* Mutable globals with constant initializers start in .data, as a C
     compiler places them: no initializer code, and the value is there for a
     loader or the CPU before main (a boot protocol's request structures).
     constant_value builds into constants_data, so the image is swapped in. */
  for (size_t i=0;i<ir->global_count;++i) {
    const DynIrGlobal *g=&ir->globals[i];
    if (!ctx->global_live[i] || g->is_const || g->foreign || ctx->global_tls[i] || g->initializer==DYN_NO_EXPR) continue;
    if (ctx->global_placed && ctx->global_placed[i]) continue;
    uint32_t size,a; if (!layout(ir,g->type,&size,&a,0)) { dyn_location_free(&locations); return false; }
    Bytes swap_bytes=ctx->constants_data; ctx->constants_data=ctx->data_image; ctx->data_image=swap_bytes;
    Elf64_Rela *swap_relocations=ctx->constant_relocations; ctx->constant_relocations=ctx->data_relocations; ctx->data_relocations=swap_relocations;
    size_t swap_count=ctx->constant_relocation_count; ctx->constant_relocation_count=ctx->data_relocation_count; ctx->data_relocation_count=swap_count;
    size_t swap_capacity=ctx->constant_relocation_capacity; ctx->constant_relocation_capacity=ctx->data_relocation_capacity; ctx->data_relocation_capacity=swap_capacity;
    uint32_t g_align = global_storage_alignment(g->type, size, a, g->alignment);
    size_t previous=ctx->constants_data.n, at=align_global(previous,g->type,size,a,g->alignment), rodata=ctx->rodata.n, relocations=ctx->constant_relocation_count;
    bool room=at<=LIMIT && size<=LIMIT-at && reserve(&ctx->constants_data,at+size);
    if (room) {
      memset(ctx->constants_data.data+previous,0,at+size-previous); ctx->constants_data.n=at+size;
      if (constant_value(ctx,ir,g->type,g->initializer,(uint32_t)at,0)) {
        ctx->global_static[i]=ctx->global_data[i]=true; ctx->constant_offsets[i]=(uint32_t)at;
        if (g_align > ctx->data_align) ctx->data_align = g_align;
      } else {
        ctx->constants_data.n=previous; ctx->rodata.n=rodata; ctx->constant_relocation_count=relocations;
      }
    }
    swap_bytes=ctx->constants_data; ctx->constants_data=ctx->data_image; ctx->data_image=swap_bytes;
    swap_relocations=ctx->constant_relocations; ctx->constant_relocations=ctx->data_relocations; ctx->data_relocations=swap_relocations;
    swap_count=ctx->constant_relocation_count; ctx->constant_relocation_count=ctx->data_relocation_count; ctx->data_relocation_count=swap_count;
    swap_capacity=ctx->constant_relocation_capacity; ctx->constant_relocation_capacity=ctx->data_relocation_capacity; ctx->data_relocation_capacity=swap_capacity;
    if (!room) { dyn_location_free(&locations); return false; }
  }
  if (!placed_storage(ctx, source, ir)) { dyn_location_free(&locations); return false; }
  for (size_t i=0;i<ir->global_count;++i) if (ctx->global_live[i] && !ir->globals[i].foreign && !ctx->global_static[i] && ir->globals[i].initializer!=DYN_NO_EXPR) {
    ctx->initializer_symbol=(unsigned)ctx->runtime_base++;
    ctx->initializer_flag_symbol=(unsigned)ctx->runtime_base++; break;
  }
  if (ctx->profile_generate) ctx->profile_symbol = (unsigned)ctx->runtime_base++;
  /* Runtime "none": main or an export fn entry runs initialization; with
     neither, globals that need it would silently stay zero. */
  if (ctx->initializer_symbol && entry_board && entry_board->runtime_none && ctx->entry_function == SIZE_MAX &&
      !source->context.runtime_support) {
    bool has_main = false;
    for (size_t i=0;i<ir->function_count;++i) has_main |= ir->functions[i].is_main && ctx->function_live[i];
    if (!has_main) {
      fprintf(stderr, "%s: error: runtime \"none\": globals need initialization at run time, but the board's entry %s is not "
              "an export fn and the program has no main; enter at an export fn, or call main from the entry\n",
              entry_board->path, entry_board->entry);
      dyn_location_free(&locations); return false;
    }
  }
  if (ctx->shared && (ctx->win64 || ctx->winarm64) && !source->context.runtime_support) {
    for (size_t i=0;i<ir->function_count;++i) {
      if (!strcmp(function_name(&ir->functions[i]), "DllMainCRTStartup")) {
        backend_report(ctx, "error: shared Windows modules reserve DllMainCRTStartup\n");
        dyn_location_free(&locations); return false;
      }
    }
    ctx->dll_entry_symbol=(unsigned)ctx->runtime_base++;
  }
  /* ELF requires every local before sh_info. Reindex once before code emission,
     including address relocations already recorded for constant initializers. */
  unsigned *remap=ctx->symbol_remap, next=section_symbols;
  memset(ctx->symbol_remap,0,(2*ctx->symbol_capacity+RUNTIME_COUNT)*sizeof(*ctx->symbol_remap));
  for (unsigned i=1;i<section_symbols;++i) remap[i]=i;
  if (ctx->runtime_base>2*ctx->symbol_capacity+RUNTIME_COUNT) { dyn_location_free(&locations); return false; }
  for (unsigned pass=0;pass<2;++pass) {
    if (pass) ctx->first_global=next;
    for (size_t i=0;i<ir->function_count;++i) {
      const DynIrFunction *f=&ir->functions[i];
      if (!ctx->function_live[i] || (unsigned)(f->foreign||f->is_public||f->is_main||f->exported||f->linked)!=pass) continue;
      unsigned old=ctx->function_symbols[i]; ctx->function_symbols[i]=next; remap[old]=next++;
    }
    for (size_t i=0;i<ir->global_count;++i) {
      const DynIrGlobal *g=&ir->globals[i];
      if (!ctx->global_live[i] || (unsigned)(g->foreign||g->is_public)!=pass) continue;
      unsigned old=ctx->global_symbols[i]; ctx->global_symbols[i]=next; remap[old]=next++;
    }
    if (pass && ctx->dll_entry_symbol) {
      remap[ctx->dll_entry_symbol]=next; ctx->dll_entry_symbol=next++;
    }
    if (!pass && ctx->literals_symbol) {
      remap[ctx->literals_symbol]=next; ctx->literals_symbol=next++;
    }
    if (!pass && ctx->initializer_symbol) {
      remap[ctx->initializer_symbol]=next; ctx->initializer_symbol=next++;
      remap[ctx->initializer_flag_symbol]=next; ctx->initializer_flag_symbol=next++;
    }
    if (!pass && ctx->profile_generate) {
      remap[ctx->profile_symbol]=next; ctx->profile_symbol=next++;
    }
  }
  if (next!=ctx->runtime_base) { dyn_location_free(&locations); return false; }
  for (size_t i=0;i<ctx->constant_relocation_count+ctx->data_relocation_count+ctx->tdata_relocation_count;++i) {
    Elf64_Rela *r=i<ctx->constant_relocation_count?&ctx->constant_relocations[i]
      :i<ctx->constant_relocation_count+ctx->data_relocation_count?&ctx->data_relocations[i-ctx->constant_relocation_count]
      :&ctx->tdata_relocations[i-ctx->constant_relocation_count-ctx->data_relocation_count];
    unsigned symbol=(unsigned)ELF64_R_SYM(r->r_info);
    if (symbol>=next || !remap[symbol]) { dyn_location_free(&locations); return false; }
    r->r_info=ELF64_R_INFO(remap[symbol],ELF64_R_TYPE(r->r_info));
  }
  for (unsigned k=0;k<ctx->placed_count;++k) for (size_t i=0;i<ctx->placed[k].relocation_count;++i) {
    Elf64_Rela *r=&ctx->placed[k].relocations[i];
    unsigned symbol=(unsigned)ELF64_R_SYM(r->r_info);
    if (symbol>=next || !remap[symbol]) { dyn_location_free(&locations); return false; }
    r->r_info=ELF64_R_INFO(remap[symbol],ELF64_R_TYPE(r->r_info));
  }
  Elf64_Sym *symbols = calloc(ctx->runtime_base + RUNTIME_COUNT, sizeof(*symbols));
  /* Every symbol name plus a ".dyn" suffix, initializer names and the null entry. */
  size_t string_limit = 4096;
  for (size_t i = 0; i < ir->function_count; ++i) string_limit += strlen(function_name(&ir->functions[i])) + 5;
  for (size_t i = 0; i < ir->global_count; ++i)
    string_limit += strlen(ir->globals[i].symbol) + 1;
  for (unsigned i = 0; i < RUNTIME_COUNT; ++i) string_limit += strlen(runtime_names[i]) + 1;
  if (string_limit > LIMIT) string_limit = LIMIT;
  char *strings = calloc(string_limit, 1);
  if (!symbols || !strings) { free(symbols); free(strings); dyn_location_free(&locations); return false; }
  /* Local section symbol precedes every global symbol. All string references
     use this symbol plus an addend, so linked code stays position independent. */
  symbols[1] = (Elf64_Sym){.st_info = ELF64_ST_INFO(STB_LOCAL, STT_SECTION), .st_shndx = 2};
  if (ctx->dwarf) {
    symbols[2]=(Elf64_Sym){.st_info=ELF64_ST_INFO(STB_LOCAL,STT_SECTION),.st_shndx=1};
    for (unsigned i=0;i<BACKEND_DWARF_SECTION_COUNT;++i) symbols[3+i]=(Elf64_Sym){.st_info=ELF64_ST_INFO(STB_LOCAL,STT_SECTION),.st_shndx=(Elf64_Half)(15+2*i)};
  }
  BackendDwarfOutput debug={0};
  struct timespec serialization = {0};
  bool serializing = false;
  size_t names = 1;
  /* t32.inc materializes constants with instructions (MOVW/MOVT), never
     inline pools; generated .text is entirely Thumb code. Reserve this local
     before indexing functions/relocations, leaving DWARF section IDs intact. */
  if (ctx->t32) {
    symbols[mapping_symbol]=(Elf64_Sym){.st_name=(Elf64_Word)names,
      .st_info=ELF64_ST_INFO(STB_LOCAL,STT_NOTYPE),.st_shndx=1};
    memcpy(strings+names,"$t",3); names+=3;
  }
  bool ok = false;
  size_t fn_set_cap = 16;
  while (fn_set_cap < 2 * ir->function_count) fn_set_cap *= 2;
  const char **fn_names = NULL;
  if (ir->global_count && ir->function_count) {
    fn_names = calloc(fn_set_cap, sizeof(*fn_names));
    if (!fn_names) goto done;
    size_t fn_mask = fn_set_cap - 1;
    for (size_t j = 0; j < ir->function_count; ++j) {
      if (ctx->function_suffixed[j]) continue;
      const char *fn = function_name(&ir->functions[j]);
      size_t slot = bytes_hash(fn, strlen(fn)) & fn_mask;
      while (fn_names[slot] && strcmp(fn_names[slot], fn)) slot = (slot + 1) & fn_mask;
      fn_names[slot] = fn;
    }
  }
  for (size_t i=0;i<ir->global_count;++i) {
    if (!ctx->global_live[i]) continue;
    const DynIrGlobal *g=&ir->globals[i]; const char *name=g->symbol;
    uint32_t size,alignment;
    if (!layout(ir,g->type,&size,&alignment,0)) {
      free(fn_names);
      backend_report(ctx,"unsupported by native backend global initializer: %s\n",name); goto done;
    }
    if (fn_names) {
      size_t fn_mask = fn_set_cap - 1;
      size_t slot = bytes_hash(name, strlen(name)) & fn_mask;
      while (fn_names[slot]) {
        if (!strcmp(fn_names[slot], name)) {
          free(fn_names);
          backend_report(ctx,"unsupported by native backend: global/function symbol collision\n"); goto done;
        }
        slot = (slot + 1) & fn_mask;
      }
    } else {
      for (size_t j=0;j<ir->function_count;++j) if (!ctx->function_suffixed[j] && !strcmp(name,function_name(&ir->functions[j]))) {
        backend_report(ctx,"unsupported by native backend: global/function symbol collision\n"); goto done;
      }
    }
    if (!strcmp(name,"__dyn_backend_initialize") || !strcmp(name,"__dyn_backend_initialized")) { free(fn_names); goto done; }
    bool limit_word=g->foreign && ctx->bare_stack_limit && (uint32_t)i+1==ctx->stack_limit_global;
    for (unsigned j=0;j<RUNTIME_COUNT && !limit_word && !source->context.runtime_support;++j) if (!strcmp(name,runtime_names[j])) {
      free(fn_names);
      backend_report(ctx,"unsupported by native backend: reserved global symbol\n"); goto done;
    }
    size_t length=strlen(name)+1; if (length>string_limit-names) { free(fn_names); goto done; }
    size_t at=0;
    unsigned placed=ctx->global_placed && !g->foreign ? ctx->global_placed[i] : 0;
    if (placed) at=ctx->constant_offsets[i];
    else if (ctx->global_static[i]) at=ctx->constant_offsets[i];
    else if (!g->foreign) {
      uint32_t g_align = global_storage_alignment(g->type, size, alignment, g->alignment);
      at=align_global(ctx->globals_data.n,g->type,size,alignment,g->alignment); if (at>LIMIT || size>LIMIT-at) { free(fn_names); goto done; }
      /* Mutable globals begin zeroed; initializer code supplies their values. */
      ctx->globals_data.n=at+size;
      if (g_align > ctx->bss_align) ctx->bss_align = g_align;
    }
    unsigned sym_type = ctx->global_tls[i] ? STT_TLS : STT_OBJECT;
    Elf64_Half sym_shndx = g->foreign ? SHN_UNDEF
      : ctx->global_tls[i] ? (Elf64_Half)(ctx->global_tdata[i] ? SHNDX_TDATA : SHNDX_TBSS)
      : placed ? (Elf64_Half)(ctx->dwarf ? (15 + 2 * BACKEND_DWARF_SECTION_COUNT) + 2 * (placed - 1) : 15 + 2 * (placed - 1))
      : ctx->global_data[i] ? 13 : ctx->global_rodata[i] ? 2 : ctx->global_static[i] ? 11 : 8;
    unsigned char bind = g->foreign||g->is_public?(imported_into_runtime(source,name)?runtime_import_binding(source):STB_GLOBAL):STB_LOCAL;
    symbols[ctx->global_symbols[i]]=(Elf64_Sym){.st_name=(Elf64_Word)names,
      .st_info=ELF64_ST_INFO(bind,sym_type),.st_shndx=sym_shndx,.st_value=at,.st_size=size};
    if (!g->foreign && (source->context.runtime_support || (bind != STB_LOCAL && !ctx->shared)))
      symbols[ctx->global_symbols[i]].st_other = 2; /* STV_HIDDEN */
    if (limit_word && !source->context.runtime_support) {
      uint32_t offset;
      if (!stack_limit_word(ctx,&offset)) { free(fn_names); goto done; }
      symbols[ctx->global_symbols[i]].st_info=ELF64_ST_INFO(STB_WEAK,STT_OBJECT);
      symbols[ctx->global_symbols[i]].st_shndx=13; symbols[ctx->global_symbols[i]].st_value=offset;
      symbols[ctx->global_symbols[i]].st_size=backend_pointer_bits/8;
    }
    memcpy(strings+names,name,length); names+=length;
  }
  free(fn_names);
  if (ctx->literals_symbol) {
    const char *label="__dyn_backend_literals"; size_t length=strlen(label)+1;
    if (length>string_limit-names) goto done;
    symbols[ctx->literals_symbol]=(Elf64_Sym){.st_name=(Elf64_Word)names,.st_info=ELF64_ST_INFO(STB_LOCAL,STT_OBJECT),.st_shndx=11};
    memcpy(strings+names,label,length); names+=length;
  }
  if (ctx->initializer_symbol) {
    const char *flag="__dyn_backend_initialized"; size_t length=strlen(flag)+1,at=align8(ctx->globals_data.n);
    if (at>LIMIT-8 || length>string_limit-names) goto done;
    ctx->globals_data.n=at+8;
    symbols[ctx->initializer_flag_symbol]=(Elf64_Sym){.st_name=(Elf64_Word)names,.st_info=ELF64_ST_INFO(STB_LOCAL,STT_OBJECT),.st_shndx=8,.st_value=at,.st_size=1};
    memcpy(strings+names,flag,length); names+=length;
  }
  if (ctx->profile_generate) {
    const char *label="__dyn_profile_counters"; size_t length=strlen(label)+1,at=align8(ctx->globals_data.n);
    size_t size=8*(size_t)(ctx->profile_counters?ctx->profile_counters:1);
    if (at>LIMIT-size || length>string_limit-names) goto done;
    ctx->globals_data.n=at+size;
    symbols[ctx->profile_symbol]=(Elf64_Sym){.st_name=(Elf64_Word)names,.st_info=ELF64_ST_INFO(STB_LOCAL,STT_OBJECT),.st_shndx=8,.st_value=at,.st_size=size};
    memcpy(strings+names,label,length); names+=length;
  }
  if (ir->function_count >= 64) {
    size_t live_fns = 0;
    for (size_t i = 0; i < ir->function_count; ++i)
      if (ctx->function_live[i] && !ir->functions[i].foreign && !ir->functions[i].generic) ++live_fns;
    if (live_fns >= 64) {
      size_t stmts = ir->statement_count ? ir->statement_count : live_fns * 8;
      size_t text_hint = stmts * (ctx->debug_mode ? 64u : 28u);
      if (text_hint > (16u << 20)) text_hint = 16u << 20;
      if (text_hint > ctx->text.capacity && text_hint <= LIMIT) {
        unsigned char *p = realloc(ctx->text.data, text_hint);
        if (p) { ctx->text.data = p; ctx->text.capacity = text_hint; }
      }
      size_t rel_hint = stmts * (ctx->debug_mode ? 3u : 1u);
      if (rel_hint > 524288u) rel_hint = 524288u;
      if (rel_hint > ctx->relocation_capacity) {
        Elf64_Rela *p = realloc(ctx->relocations, rel_hint * sizeof(*p));
        if (p) { ctx->relocations = p; ctx->relocation_capacity = rel_hint; }
      }
      size_t ro_hint = ir->string_count * 128u;
      if (ro_hint > (8u << 20)) ro_hint = 8u << 20;
      if (ro_hint > ctx->rodata.capacity && ro_hint <= LIMIT) {
        unsigned char *p = realloc(ctx->rodata.data, ro_hint);
        if (p) { ctx->rodata.data = p; ctx->rodata.capacity = ro_hint; }
      }
      size_t str_need = (ctx->debug_mode ? stmts * 2u : ir->string_count * 2u) + ctx->string_count;
      size_t str_hint = 1024;
      while (str_hint < 262144u && str_hint < str_need * 2u) str_hint *= 2;
      if (str_hint > ctx->string_capacity) literal_rehash(ctx, str_hint);
      if (ctx->dwarf) {
        size_t row_hint = stmts * 3u;
        if (row_hint > 524288u) row_hint = 524288u;
        size_t var_hint = ir->local_count < 524288u ? ir->local_count : 524288u;
        backend_dwarf_reserve(ctx->dwarf, row_hint, live_fns + 8, var_hint);
      }
    }
  }
  if (!build_function_order(ctx, ir)) goto done;
  EmitFunctionsState emit_state = {ctx, source, ir, active_locations, symbols, strings, &names, string_limit};
  if (!ssa_pipeline_run(ctx, source, ir, emit_live_functions, &emit_state)) goto done;
  ssa_pipeline_stop(ctx);
  if (!trace_table_write(ctx) || !profile_header_write(ctx, source)) goto done;
  if (ctx->initializer_symbol) {
    const char *name="__dyn_backend_initialize"; size_t length=strlen(name)+1,begin=ctx->text.n;
    if (ctx->dwarf) {
      const char *file; unsigned line,column; dyn_location_get(active_locations,source,0,&file,&line,&column);
      if (!backend_dwarf_begin(ctx->dwarf,begin,name,file,line,column)) goto done;
    }
    if (length>string_limit-names || !ssa_global_initializer(ctx,source,ir)) { backend_report(ctx,"unsupported by native backend global initialization\n"); goto done; }
    if (ctx->dwarf && !backend_dwarf_end(ctx->dwarf,ctx->text.n)) goto done;
    symbols[ctx->initializer_symbol]=(Elf64_Sym){.st_name=(Elf64_Word)names,.st_info=ELF64_ST_INFO(STB_LOCAL,STT_FUNC),.st_shndx=1,.st_value=begin,.st_size=ctx->text.n-begin};
    memcpy(strings+names,name,length); names+=length;
  }
  if (ctx->dll_entry_symbol) {
    const char *name="DllMainCRTStartup"; size_t length=strlen(name)+1, begin=ctx->text.n;
    if (length>string_limit-names) goto done;
    BackendDwarf *dwarf=ctx->dwarf; ctx->dwarf=NULL;
    ctx->frame_bytes=0; ctx->stack_slots=0;
    isa_enter(ctx);
    if (ctx->initializer_symbol) {
      if (ctx->a64) a64_word(ctx,0xf100043f); /* cmp x1, DLL_PROCESS_ATTACH */
      else CODE(0x83,0xfa,1); /* cmp edx, DLL_PROCESS_ATTACH */
      size_t done_attach=isa_branch(ctx,CC_NE);
      isa_call_symbol(ctx,ctx->initializer_symbol);
      isa_patch(ctx,done_attach,ctx->text.n);
    }
    isa_immediate(ctx,R_A,1); isa_return(ctx);
    ctx->dwarf=dwarf;
    if (ctx->text.failed || ctx->relocation_failed) goto done;
    symbols[ctx->dll_entry_symbol]=(Elf64_Sym){.st_name=(Elf64_Word)names,
      .st_info=ELF64_ST_INFO(STB_GLOBAL,STT_FUNC),.st_shndx=1,.st_value=begin,.st_size=ctx->text.n-begin};
    memcpy(strings+names,name,length); names+=length;
  }
  if (ctx->cold_text.n && !ssa_finalize_cold_text(ctx)) goto done;
  /* The runtime support object's checks read the word too, so a program
     whose own code has none (stack.check = "off") still defines it. */
  if (ctx->bare_stack_limit && !source->context.runtime_support && !ctx->runtime_index[RUNTIME_STACK_LIMIT] &&
      !(ctx->stack_limit_global && ctx->global_symbols[ctx->stack_limit_global - 1]))
    ctx->runtime_index[RUNTIME_STACK_LIMIT] = (unsigned)(ctx->runtime_base + ctx->runtime_count++);
  if (ctx->darwin && (ctx->tdata_image.n || ctx->tbss_size))
    (void)runtime_symbol(ctx, RUNTIME_TLV_BOOTSTRAP);
  for (unsigned i = 0; i < RUNTIME_COUNT; ++i) if (ctx->runtime_index[i]) {
    const char *runtime_name = ctx->t32 && i >= RUNTIME_RV32_DIVIDE && i <= RUNTIME_RV32_FLOAT_TO_INT ? t32_runtime_names[i-RUNTIME_RV32_DIVIDE] : runtime_names[i];
    size_t length = strlen(runtime_name) + 1;
    if (length > string_limit - names) goto done;
    symbols[ctx->runtime_index[i]] = (Elf64_Sym){.st_name = (Elf64_Word)names,
      .st_info = ELF64_ST_INFO(STB_GLOBAL, i == RUNTIME_TLS_INDEX || i == RUNTIME_STACK_CHK_GUARD ? STT_OBJECT : STT_FUNC), .st_shndx = SHN_UNDEF};
    if (i == RUNTIME_STACK_LIMIT) {
      symbols[ctx->runtime_index[i]].st_info = ELF64_ST_INFO(source->context.runtime_support ? STB_GLOBAL : STB_WEAK, STT_OBJECT);
      uint32_t offset;
      if (!source->context.runtime_support) {
        if (!stack_limit_word(ctx, &offset)) goto done;
        symbols[ctx->runtime_index[i]].st_shndx = 13; symbols[ctx->runtime_index[i]].st_value = offset;
        symbols[ctx->runtime_index[i]].st_size = backend_pointer_bits / 8;
      }
    }
    memcpy(strings + names, runtime_name, length); names += length;
  }
  if (ctx->dwarf && !backend_dwarf_finish(ctx->dwarf,&debug)) goto done;
  serialization = dyn_timing_start(&source->context);
  serializing = true;
  if ((ctx->rv64 || ctx->rv32) && ctx->rv_anchor_count) {
    unsigned count=(unsigned)(ctx->runtime_base+ctx->runtime_count),n=ctx->rv_anchor_count,first=ctx->first_global;
    Elf64_Sym *grown=calloc(count+n,sizeof(*grown));if(!grown)goto done;
    memcpy(grown,symbols,first*sizeof(*symbols));
    for(unsigned i=0;i<n;++i)grown[first+i]=(Elf64_Sym){.st_info=ELF64_ST_INFO(STB_LOCAL,STT_NOTYPE),.st_shndx=1,.st_value=ctx->rv_anchors[i]};
    memcpy(grown+first+n,symbols+first,(count-first)*sizeof(*symbols));free(symbols);symbols=grown;
    for(unsigned group=0;group<4+ctx->placed_count;++group) {
      Elf64_Rela *items=group>=4?ctx->placed[group-4].relocations:group==3?ctx->tdata_relocations:group==2?ctx->data_relocations:group?ctx->constant_relocations:ctx->relocations;
      size_t total=group>=4?ctx->placed[group-4].relocation_count:group==3?ctx->tdata_relocation_count:group==2?ctx->data_relocation_count:group?ctx->constant_relocation_count:ctx->relocation_count;
      for(size_t i=0;i<total;++i) {unsigned symbol=(unsigned)ELF64_R_SYM(items[i].r_info);
        symbol=symbol&0x80000000u?first+(symbol&0x7fffffffu):symbol>=first?symbol+n:symbol;
        items[i].r_info=ELF64_R_INFO(symbol,ELF64_R_TYPE(items[i].r_info));
      }
    }
    if(ctx->initializer_symbol>=first)ctx->initializer_symbol+=n;
    ctx->runtime_base+=n;ctx->first_global+=n;
  }

  if (ctx->win64 || ctx->winarm64 || ctx->darwin) {
    unsigned symbol_count=(unsigned)(ctx->runtime_base+ctx->runtime_count);
    ok = (ctx->win64 || ctx->winarm64) ? write_coff(ctx,path,symbols,symbol_count,strings,&debug)
                    : write_macho(ctx,path,symbols,symbol_count,strings,&debug);
    if (!ok) backend_report(ctx, "native backend: failed to write object\n");
    goto done;
  }
  /* Split runtime_support ELF objects into per-function .text sections so
     linkers can garbage-collect unused helpers (race_access, fmod, trace_*). */
  struct { size_t begin, size; unsigned sym; } split_funcs[256];
  size_t split_count = 0;
  bool split_text = source->context.runtime_support && !ctx->dwarf && !ctx->t32 && !ctx->rv32 && !ctx->rv64 &&
                    !ctx->initializer_symbol && !ctx->dll_entry_symbol;
  if (split_text) {
    for (size_t i = 0; i < ir->function_count; ++i) {
      if (!ctx->function_live[i] || ir->functions[i].foreign) continue;
      unsigned sym = ctx->function_symbols[i];
      if (!sym || symbols[sym].st_shndx != 1 || !symbols[sym].st_size) continue;
      if (split_count >= 256) { split_text = false; break; }
      split_funcs[split_count].begin = (size_t)symbols[sym].st_value;
      split_funcs[split_count].size = (size_t)symbols[sym].st_size;
      split_funcs[split_count].sym = sym;
      ++split_count;
    }
    if (split_count < 2) split_text = false;
    for (size_t r = 0; split_text && r < ctx->relocation_count; ++r) {
      size_t off = (size_t)ctx->relocations[r].r_offset;
      bool found = false;
      for (size_t f = 0; f < split_count; ++f)
        if (off >= split_funcs[f].begin && off < split_funcs[f].begin + split_funcs[f].size) { found = true; break; }
      if (!found) split_text = false;
    }
  }
  /* Keep the extra terminator after .bss so later section-name offsets stay fixed. */
  size_t debug_name=sizeof("\0.text\0.rodata\0.rela.text\0.symtab\0.strtab\0.shstrtab\0.note.GNU-stack\0.bss\0\0.init_array\0.rela.init_array\0.data.rel.ro\0.rela.data.rel.ro\0.data\0.rela.data\0")-1;
  const char section_names[] = "\0.text\0.rodata\0.rela.text\0.symtab\0.strtab\0.shstrtab\0.note.GNU-stack\0.bss\0\0.init_array\0.rela.init_array\0.data.rel.ro\0.rela.data.rel.ro\0.data\0.rela.data\0" ".debug_info\0.rela.debug_info\0.debug_abbrev\0.rela.debug_abbrev\0.debug_line\0.rela.debug_line\0.debug_frame\0.rela.debug_frame\0.debug_loc\0.rela.debug_loc\0";
  bool has_tls = ctx->tdata_image.n > 0 || ctx->tbss_size > 0;
  uint16_t tls_sec_base = split_text ? (uint16_t)(15 + 2 * split_count) : (uint16_t)((ctx->dwarf ? 15 + 2 * BACKEND_DWARF_SECTION_COUNT : 15) + 2 * ctx->placed_count);
  uint16_t shnum = (uint16_t)(tls_sec_base + (has_tls ? 3 : 0));
  /* Section names: the fixed ones, then each placed section and its .rela, then TLS sections. */
  size_t names_size = sizeof(section_names) + (has_tls ? sizeof(".tdata\0.rela.tdata\0.tbss") : 0);
  for (unsigned k = 0; k < ctx->placed_count; ++k) names_size += 2 * strlen(ctx->placed[k].name) + 7;
  char *shstr = malloc(names_size);
  if (!shstr) goto done;
  memcpy(shstr, section_names, sizeof(section_names));
  unsigned shstr_at = sizeof(section_names);
  for (unsigned k = 0; k < ctx->placed_count; ++k) {
    size_t length = strlen(ctx->placed[k].name);
    ctx->placed[k].name_offset = shstr_at;
    memcpy(shstr + shstr_at, ctx->placed[k].name, length + 1);
    memcpy(shstr + shstr_at + length + 1, ".rela", 5);
    memcpy(shstr + shstr_at + length + 6, ctx->placed[k].name, length + 1);
    shstr_at += (unsigned)(2 * length + 7);
  }
  unsigned tls_name_tdata = 0, tls_name_rela = 0, tls_name_tbss = 0;
  if (has_tls) {
    tls_name_tdata = shstr_at; memcpy(shstr + shstr_at, ".tdata", 7); shstr_at += 7;
    tls_name_rela = shstr_at; memcpy(shstr + shstr_at, ".rela.tdata", 12); shstr_at += 12;
    tls_name_tbss = shstr_at; memcpy(shstr + shstr_at, ".tbss", 6); shstr_at += 6;
    for (size_t s_i = 0; s_i < ctx->runtime_base + ctx->runtime_count; ++s_i) {
      if (symbols[s_i].st_shndx == SHNDX_TDATA) symbols[s_i].st_shndx = tls_sec_base;
      else if (symbols[s_i].st_shndx == SHNDX_TBSS) symbols[s_i].st_shndx = (Elf64_Half)(tls_sec_base + 2);
    }
  }
  Elf64_Ehdr h = {.e_ident = {0x7f,'E','L','F',ELFCLASS64,ELFDATA2LSB,EV_CURRENT},
    .e_type = ET_REL, .e_machine = ctx->t32 ? 40 /* EM_ARM */ : ctx->rv64 || ctx->rv32 ? 243 : ctx->a64 ? EM_AARCH64 : EM_X86_64,
    .e_flags=ctx->t32 ? 0x05000400 /* EABI 5, hard float */ : ctx->rv64 || ctx->rv32?4:0, .e_version = EV_CURRENT,
    .e_ehsize = sizeof(h), .e_shentsize = sizeof(Elf64_Shdr), .e_shnum = shnum,
    .e_shstrndx = 6};
  if (ctx->t32 && ctx->soft_float_abi) h.e_flags = (h.e_flags & ~0x400u) | 0x200u; /* ARM soft-float PCS; retain EABI version. */
  if (ctx->rv32 && ctx->soft_float) h.e_flags &= ~6u; /* Clear only EF_RISCV_FLOAT_ABI. */
  Elf64_Shdr *sh = calloc(shnum, sizeof(*sh));
  if (!sh) { free(shstr); goto done; }
  size_t symbytes = (ctx->runtime_base + ctx->runtime_count) * sizeof(*symbols);
  size_t relbytes = split_text ? 0 : ctx->relocation_count * sizeof(*ctx->relocations);
  size_t main_text_size = split_text ? 0 : ctx->text.n;
  size_t text_section_align = (ctx->a64||ctx->rv64||ctx->rv32||ctx->t32)?4:ctx->text_aligned_64?64:16;
  if (ctx->text_align > text_section_align) text_section_align = ctx->text_align;
  size_t rodata_section_align = ctx->rodata_align > 16 ? ctx->rodata_align : 16;
  size_t bss_section_align = ctx->bss_align > 16 ? ctx->bss_align : 16;
  size_t constants_section_align = ctx->constants_align > 16 ? ctx->constants_align : 16;
  size_t data_section_align = ctx->data_align > 16 ? ctx->data_align : 16;
  sh[1] = (Elf64_Shdr){.sh_name=1, .sh_type=SHT_PROGBITS,
    /* SSA pads x86 release functions with loops to 64 bytes and inner loop
       headers to 32 bytes relative to this section's start. When any function
       used that alignment, the linker must preserve it after runtime code;
       loop-free objects keep 16-byte alignment. */
    .sh_flags=SHF_ALLOC|SHF_EXECINSTR, .sh_offset=sizeof(h), .sh_size=main_text_size,
    .sh_addralign=text_section_align};
  sh[2] = (Elf64_Shdr){.sh_name=7, .sh_type=SHT_PROGBITS, .sh_flags=SHF_ALLOC,
    .sh_offset=(sizeof(h)+main_text_size+15)&~(size_t)15, .sh_size=ctx->rodata.n, .sh_addralign=rodata_section_align};
  sh[3] = (Elf64_Shdr){.sh_name=15, .sh_type=SHT_RELA,
    .sh_offset=align8(sh[2].sh_offset+ctx->rodata.n), .sh_size=relbytes,
    .sh_link=4, .sh_info=1, .sh_addralign=8, .sh_entsize=sizeof(*ctx->relocations)};
  sh[4] = (Elf64_Shdr){.sh_name=26, .sh_type=SHT_SYMTAB,
    .sh_offset=sh[3].sh_offset+relbytes, .sh_size=symbytes,
    .sh_link=5, .sh_info=ctx->first_global, .sh_addralign=8, .sh_entsize=sizeof(*symbols)};
  sh[5] = (Elf64_Shdr){.sh_name=34, .sh_type=SHT_STRTAB,
    .sh_offset=sh[4].sh_offset+symbytes, .sh_size=names, .sh_addralign=1};
  sh[6] = (Elf64_Shdr){.sh_name=42, .sh_type=SHT_STRTAB,
    .sh_offset=sh[5].sh_offset+names, .sh_size=names_size, .sh_addralign=1};
  sh[7] = (Elf64_Shdr){.sh_name=52, .sh_type=SHT_PROGBITS, .sh_addralign=1};
  /* The linker must preserve preferred global storage alignment, including
     after ELF32 conversion. Object offsets alone do not align section bases. */
  sh[8]=(Elf64_Shdr){.sh_name=68,.sh_type=SHT_NOBITS,.sh_flags=SHF_ALLOC|SHF_WRITE,
    .sh_offset=(sh[6].sh_offset+names_size+15)&~(size_t)15,.sh_size=ctx->globals_data.n,.sh_addralign=bss_section_align};
  unsigned init_word=backend_pointer_bits/8;
  sh[9]=(Elf64_Shdr){.sh_name=74,.sh_type=SHT_INIT_ARRAY,.sh_flags=SHF_ALLOC|SHF_WRITE,
    .sh_offset=sh[8].sh_offset,.sh_size=ctx->initializer_symbol?init_word:0,.sh_addralign=init_word,.sh_entsize=init_word};
  sh[10]=(Elf64_Shdr){.sh_name=86,.sh_type=SHT_RELA,.sh_offset=sh[9].sh_offset+sh[9].sh_size,
    .sh_size=ctx->initializer_symbol?sizeof(Elf64_Rela):0,.sh_link=4,.sh_info=9,.sh_addralign=8,.sh_entsize=sizeof(Elf64_Rela)};
  sh[11]=(Elf64_Shdr){.sh_name=103,.sh_type=SHT_PROGBITS,.sh_flags=SHF_ALLOC|SHF_WRITE,
    .sh_offset=(sh[10].sh_offset+sh[10].sh_size+15)&~(size_t)15,.sh_size=ctx->constants_data.n,.sh_addralign=constants_section_align};
  sh[12]=(Elf64_Shdr){.sh_name=116,.sh_type=SHT_RELA,.sh_offset=align8(sh[11].sh_offset+sh[11].sh_size),
    .sh_size=ctx->constant_relocation_count*sizeof(*ctx->constant_relocations),.sh_link=4,.sh_info=11,.sh_addralign=8,.sh_entsize=sizeof(Elf64_Rela)};
  /* Names follow ".rela.data.rel.ro" (at 116): ".data" at 134, ".rela.data" at 140. */
  sh[13]=(Elf64_Shdr){.sh_name=134,.sh_type=SHT_PROGBITS,.sh_flags=SHF_ALLOC|SHF_WRITE,
    .sh_offset=(align8(sh[12].sh_offset+sh[12].sh_size)+15)&~(size_t)15,.sh_size=ctx->data_image.n,.sh_addralign=data_section_align};
  sh[14]=(Elf64_Shdr){.sh_name=140,.sh_type=SHT_RELA,.sh_offset=align8(sh[13].sh_offset+sh[13].sh_size),
    .sh_size=ctx->data_relocation_count*sizeof(*ctx->data_relocations),.sh_link=4,.sh_info=13,.sh_addralign=8,.sh_entsize=sizeof(Elf64_Rela)};
  size_t cursor=align8(sh[14].sh_offset+sh[14].sh_size);
  if (split_text) {
    size_t align = (ctx->a64||ctx->rv64||ctx->rv32||ctx->t32)?4:ctx->text_aligned_64?64:16;
    for (size_t f = 0; f < split_count; ++f) {
      unsigned sec = (unsigned)(15 + 2 * f);
      cursor = (cursor + align - 1) & ~(align - 1);
      sh[sec] = (Elf64_Shdr){.sh_name=1, .sh_type=SHT_PROGBITS, .sh_flags=SHF_ALLOC|SHF_EXECINSTR,
        .sh_offset=cursor, .sh_size=split_funcs[f].size, .sh_addralign=align};
      symbols[split_funcs[f].sym].st_shndx = (Elf64_Half)sec;
      symbols[split_funcs[f].sym].st_value = 0;
      cursor = align8(cursor + split_funcs[f].size);
      size_t rc = 0;
      for (size_t r = 0; r < ctx->relocation_count; ++r) {
        size_t off = (size_t)ctx->relocations[r].r_offset;
        if (off >= split_funcs[f].begin && off < split_funcs[f].begin + split_funcs[f].size) ++rc;
      }
      sh[sec + 1] = (Elf64_Shdr){.sh_name=15, .sh_type=SHT_RELA, .sh_offset=cursor,
        .sh_size=rc * sizeof(Elf64_Rela), .sh_link=4, .sh_info=sec, .sh_addralign=8, .sh_entsize=sizeof(Elf64_Rela)};
      cursor += sh[sec + 1].sh_size;
    }
  }
  for (unsigned i=0;ctx->dwarf && i<BACKEND_DWARF_SECTION_COUNT;++i) {
    unsigned section=15+2*i; size_t count=0;
    for (size_t j=0;j<debug.relocation_count;++j) count+=debug.relocations[j].section==i;
    sh[section]=(Elf64_Shdr){.sh_name=(Elf64_Word)debug_name,.sh_type=SHT_PROGBITS,
      .sh_offset=cursor,.sh_size=debug.sections[i].size,.sh_addralign=i==BACKEND_DWARF_FRAME?8:1};
    debug_name+=strlen(section_names+debug_name)+1; cursor=align8(cursor+sh[section].sh_size);
    sh[section+1]=(Elf64_Shdr){.sh_name=(Elf64_Word)debug_name,.sh_type=SHT_RELA,
      .sh_offset=cursor,.sh_size=count*sizeof(Elf64_Rela),.sh_link=4,.sh_info=section,.sh_addralign=8,.sh_entsize=sizeof(Elf64_Rela)};
    debug_name+=strlen(section_names+debug_name)+1; cursor+=sh[section+1].sh_size;
  }
  for (unsigned k=0;k<ctx->placed_count;++k) {
    unsigned section=(ctx->dwarf?15+2*BACKEND_DWARF_SECTION_COUNT:15)+2*k;
    cursor=(cursor+15)&~(size_t)15;
    sh[section]=(Elf64_Shdr){.sh_name=ctx->placed[k].name_offset,.sh_type=ctx->placed[k].data?SHT_PROGBITS:SHT_NOBITS,
      .sh_flags=SHF_ALLOC|SHF_WRITE,.sh_offset=cursor,.sh_size=ctx->placed[k].image.n,.sh_addralign=ctx->placed[k].align};
    if (ctx->placed[k].data) cursor=align8(cursor+ctx->placed[k].image.n);
    sh[section+1]=(Elf64_Shdr){.sh_name=ctx->placed[k].name_offset+(Elf64_Word)strlen(ctx->placed[k].name)+1,.sh_type=SHT_RELA,
      .sh_offset=cursor,.sh_size=ctx->placed[k].relocation_count*sizeof(Elf64_Rela),.sh_link=4,.sh_info=section,
      .sh_addralign=8,.sh_entsize=sizeof(Elf64_Rela)};
    cursor+=sh[section+1].sh_size;
  }
  if (has_tls) {
    size_t tdata_align = ctx->tdata_align > 16 ? ctx->tdata_align : 16;
    size_t tbss_align = ctx->tbss_align > 16 ? ctx->tbss_align : 16;
    cursor = (cursor + 15) & ~(size_t)15;
    sh[tls_sec_base] = (Elf64_Shdr){.sh_name=tls_name_tdata, .sh_type=SHT_PROGBITS,
      .sh_flags=SHF_ALLOC|SHF_WRITE|SHF_TLS, .sh_offset=cursor, .sh_size=ctx->tdata_image.n, .sh_addralign=tdata_align};
    cursor = align8(cursor + ctx->tdata_image.n);
    sh[tls_sec_base + 1] = (Elf64_Shdr){.sh_name=tls_name_rela, .sh_type=SHT_RELA,
      .sh_offset=cursor, .sh_size=ctx->tdata_relocation_count*sizeof(Elf64_Rela), .sh_link=4, .sh_info=tls_sec_base,
      .sh_addralign=8, .sh_entsize=sizeof(Elf64_Rela)};
    cursor += sh[tls_sec_base + 1].sh_size;
    sh[tls_sec_base + 2] = (Elf64_Shdr){.sh_name=tls_name_tbss, .sh_type=SHT_NOBITS,
      .sh_flags=SHF_ALLOC|SHF_WRITE|SHF_TLS, .sh_offset=cursor, .sh_size=ctx->tbss_size, .sh_addralign=tbss_align};
  }
  h.e_shoff=align8(cursor);
  size_t shbytes=h.e_shnum*sizeof(*sh),total=h.e_shoff+shbytes;
#ifndef _WIN32
  if (!ctx->rv32 && !ctx->t32 && !split_text && ctx->placed_count <= 16) {
    static const unsigned char elf_zeros[64] = {0};
    struct iovec iov[128];
    int iov_count = 0;
    size_t pos = 0;
    Elf64_Rela init_rel = {.r_info=ELF64_R_INFO(ctx->initializer_symbol,ctx->rv64?2:ctx->a64?R_AARCH64_ABS64:R_X86_64_64)};
    Elf64_Rela *dw_rels = NULL;
    size_t dw_off[BACKEND_DWARF_SECTION_COUNT] = {0}, dw_cnt[BACKEND_DWARF_SECTION_COUNT] = {0};
    if (ctx->dwarf && debug.relocation_count) {
      dw_rels = malloc(debug.relocation_count * sizeof(*dw_rels));
      if (!dw_rels) { free(sh); free(shstr); goto done; }
      for (size_t j = 0; j < debug.relocation_count; ++j) ++dw_cnt[debug.relocations[j].section];
      for (unsigned i = 1; i < BACKEND_DWARF_SECTION_COUNT; ++i) dw_off[i] = dw_off[i - 1] + dw_cnt[i - 1];
      size_t dw_cur[BACKEND_DWARF_SECTION_COUNT];
      memcpy(dw_cur, dw_off, sizeof(dw_cur));
      for (size_t j = 0; j < debug.relocation_count; ++j) {
        const BackendDwarfRelocation *r = &debug.relocations[j];
        unsigned symbol = r->target == BACKEND_DWARF_TEXT ? 2 : 3 + r->target;
        unsigned type = ctx->rv64 ? (r->type == R_X86_64_64 ? 2 : 1)
                      : !ctx->a64 ? r->type : r->type == R_X86_64_64 ? R_AARCH64_ABS64 : R_AARCH64_ABS32;
        dw_rels[dw_cur[r->section]++] = (Elf64_Rela){.r_offset = r->offset, .r_info = ELF64_R_INFO(symbol, type), .r_addend = r->addend};
      }
    }
#define ELF_PUT(off, ptr, len) do { size_t _to = (off), _len = (len); if (_len) { while (pos < _to) { size_t _g = _to - pos; if (_g > sizeof(elf_zeros)) _g = sizeof(elf_zeros); iov[iov_count++] = (struct iovec){(void *)elf_zeros, _g}; pos += _g; } iov[iov_count++] = (struct iovec){(void *)(ptr), _len}; pos += _len; } } while (0)
    ELF_PUT(0, &h, sizeof(h));
    ELF_PUT(sh[1].sh_offset, ctx->text.data, main_text_size);
    ELF_PUT(sh[2].sh_offset, ctx->rodata.data, ctx->rodata.n);
    ELF_PUT(sh[3].sh_offset, ctx->relocations, relbytes);
    ELF_PUT(sh[4].sh_offset, symbols, symbytes);
    ELF_PUT(sh[5].sh_offset, strings, names);
    ELF_PUT(sh[6].sh_offset, shstr, names_size);
    if (ctx->initializer_symbol) {
      ELF_PUT(sh[9].sh_offset, elf_zeros, sh[9].sh_size);
      ELF_PUT(sh[10].sh_offset, &init_rel, sizeof(init_rel));
    }
    ELF_PUT(sh[11].sh_offset, ctx->constants_data.data, ctx->constants_data.n);
    ELF_PUT(sh[12].sh_offset, ctx->constant_relocations, sh[12].sh_size);
    ELF_PUT(sh[13].sh_offset, ctx->data_image.data, ctx->data_image.n);
    ELF_PUT(sh[14].sh_offset, ctx->data_relocations, sh[14].sh_size);
    for (unsigned i = 0; ctx->dwarf && i < BACKEND_DWARF_SECTION_COUNT; ++i) {
      unsigned section = 15 + 2 * i;
      ELF_PUT(sh[section].sh_offset, debug.sections[i].data, debug.sections[i].size);
      if (dw_cnt[i]) ELF_PUT(sh[section + 1].sh_offset, dw_rels + dw_off[i], dw_cnt[i] * sizeof(*dw_rels));
    }
    for (unsigned k = 0; k < ctx->placed_count; ++k) {
      unsigned section = (ctx->dwarf ? 15 + 2 * BACKEND_DWARF_SECTION_COUNT : 15) + 2 * k;
      if (ctx->placed[k].data) ELF_PUT(sh[section].sh_offset, ctx->placed[k].image.data, ctx->placed[k].image.n);
      ELF_PUT(sh[section + 1].sh_offset, ctx->placed[k].relocations, sh[section + 1].sh_size);
    }
    if (has_tls) {
      ELF_PUT(sh[tls_sec_base].sh_offset, ctx->tdata_image.data, ctx->tdata_image.n);
      ELF_PUT(sh[tls_sec_base + 1].sh_offset, ctx->tdata_relocations, sh[tls_sec_base + 1].sh_size);
    }
    ELF_PUT(h.e_shoff, sh, shbytes);
#undef ELF_PUT
    ok = pos == total && backend_write_object_iov(path, iov, iov_count);
    free(dw_rels); free(shstr); free(sh);
    if (!ok) backend_report(ctx, "native backend: failed to write object\n");
    goto done;
  }
#endif
  unsigned char *data = calloc(total, 1);
  if (!data) { free(sh); free(shstr); goto done; }
  memcpy(data, &h, sizeof(h));
  if (main_text_size) memcpy(data+sh[1].sh_offset, ctx->text.data, main_text_size);
  if (ctx->rodata.n) memcpy(data+sh[2].sh_offset, ctx->rodata.data, ctx->rodata.n);
  if (relbytes) memcpy(data+sh[3].sh_offset, ctx->relocations, relbytes);
  memcpy(data+sh[4].sh_offset, symbols, symbytes); memcpy(data+sh[5].sh_offset, strings, names);
  memcpy(data+sh[6].sh_offset, shstr, names_size);
  free(shstr);
  for (unsigned k=0;k<ctx->placed_count;++k) {
    unsigned section=(ctx->dwarf?15+2*BACKEND_DWARF_SECTION_COUNT:15)+2*k;
    if (ctx->placed[k].data && ctx->placed[k].image.n) memcpy(data+sh[section].sh_offset,ctx->placed[k].image.data,ctx->placed[k].image.n);
    if (sh[section+1].sh_size) memcpy(data+sh[section+1].sh_offset,ctx->placed[k].relocations,sh[section+1].sh_size);
  }
  if (has_tls) {
    if (ctx->tdata_image.n) memcpy(data+sh[tls_sec_base].sh_offset, ctx->tdata_image.data, ctx->tdata_image.n);
    if (sh[tls_sec_base+1].sh_size) memcpy(data+sh[tls_sec_base+1].sh_offset, ctx->tdata_relocations, sh[tls_sec_base+1].sh_size);
  }
  if (ctx->initializer_symbol) {
    Elf64_Rela init={.r_info=ELF64_R_INFO(ctx->initializer_symbol,ctx->t32?2:ctx->rv32?1:ctx->rv64?2:ctx->a64?R_AARCH64_ABS64:R_X86_64_64)};
    memcpy(data+sh[10].sh_offset,&init,sizeof(init));
  }
  if (ctx->constants_data.n) memcpy(data+sh[11].sh_offset,ctx->constants_data.data,ctx->constants_data.n);
  if (sh[12].sh_size) memcpy(data+sh[12].sh_offset,ctx->constant_relocations,sh[12].sh_size);
  if (ctx->data_image.n) memcpy(data+sh[13].sh_offset,ctx->data_image.data,ctx->data_image.n);
  if (sh[14].sh_size) memcpy(data+sh[14].sh_offset,ctx->data_relocations,sh[14].sh_size);
  if (split_text) {
    for (size_t f = 0; f < split_count; ++f) {
      unsigned sec = (unsigned)(15 + 2 * f);
      memcpy(data + sh[sec].sh_offset, ctx->text.data + split_funcs[f].begin, split_funcs[f].size);
      size_t out = 0;
      for (size_t r = 0; r < ctx->relocation_count; ++r) {
        Elf64_Rela rel = ctx->relocations[r];
        if ((size_t)rel.r_offset >= split_funcs[f].begin &&
            (size_t)rel.r_offset < split_funcs[f].begin + split_funcs[f].size) {
          rel.r_offset -= split_funcs[f].begin;
          memcpy(data + sh[sec + 1].sh_offset + out++ * sizeof(rel), &rel, sizeof(rel));
        }
      }
    }
  }
  for (unsigned i=0;ctx->dwarf && i<BACKEND_DWARF_SECTION_COUNT;++i) {
    unsigned section=15+2*i; size_t count=0;
    if (debug.sections[i].size) memcpy(data+sh[section].sh_offset,debug.sections[i].data,debug.sections[i].size);
    for (size_t j=0;j<debug.relocation_count;++j) {
      const BackendDwarfRelocation *r=&debug.relocations[j]; if (r->section!=i) continue;
      unsigned symbol=r->target==BACKEND_DWARF_TEXT?2:3+r->target;
      unsigned type=(ctx->rv64 || ctx->rv32)?(r->type==R_X86_64_64?2:1):ctx->t32?2 /* R_ARM_ABS32 */:!ctx->a64?r->type:r->type==R_X86_64_64?R_AARCH64_ABS64:R_AARCH64_ABS32;
      Elf64_Rela relocation={.r_offset=r->offset,.r_info=ELF64_R_INFO(symbol,type),.r_addend=r->addend};
      memcpy(data+sh[section+1].sh_offset+count++*sizeof(relocation),&relocation,sizeof(relocation));
    }
  }
  memcpy(data+h.e_shoff, sh, shbytes);
  free(sh);
  /* No output is opened until every function has passed the whitelist. */
  if (ctx->rv32 || ctx->t32) {
    uint8_t *narrow=NULL; size_t narrow_size=0;
    ok = dyn_elf_narrow(data,total,&narrow,&narrow_size) && backend_write_object(path,narrow,narrow_size);
    free(narrow);
  } else ok = backend_write_object(path,data,total);
  if (!ok) backend_report(ctx, "native backend: failed to write object\n");
  free(data);
done:
  ssa_pipeline_stop(ctx);
  free(ctx->expression_live); ctx->expression_live = NULL;
  free(ctx->case_arm_live); ctx->case_arm_live = NULL;
  if (serializing) ctx->serialization_ms += backend_timing(&source->context, &serialization);
  backend_dwarf_output_free(&debug);
  dyn_location_free(&locations);
  free(symbols); free(strings); return ok;
}
typedef enum { TARGET_X64_ELF, TARGET_A64_ELF, TARGET_X64_COFF, TARGET_A64_MACHO, TARGET_X64_MACHO, TARGET_A64_COFF, TARGET_RV64_ELF, TARGET_RV32_ELF, TARGET_T32_ELF } ObjectTarget;
/* Per-symbol and per-node arrays for a program; false without memory. */
static bool symbol_arrays(BackendContext *ctx, const DynIrProgram *ir) {
  size_t functions = ir->function_count, globals = ir->global_count;
  size_t nodes = (ir->expression_count > ir->statement_count ? ir->expression_count : ir->statement_count) + 1;
  ctx->node_capacity = nodes;
  ctx->literal_offsets = calloc(nodes, sizeof(uint32_t));
  if (!ctx->literal_offsets) return false;
  size_t locals = 1;
  for (size_t i = 0; i < functions; ++i)
    if (ir->functions[i].local_count > locals) locals = ir->functions[i].local_count;
  if (locals > MAX_LOCALS) locals = MAX_LOCALS;
  ctx->local_capacity = locals;
  ctx->local_offsets = calloc(locals, sizeof(*ctx->local_offsets));
  ctx->local_scope_begin = calloc(locals, sizeof(*ctx->local_scope_begin));
  ctx->local_scope_end = calloc(locals, sizeof(*ctx->local_scope_end));
  ctx->local_loc_first = calloc(locals, sizeof(*ctx->local_loc_first));
  ctx->local_loc_count = calloc(locals, sizeof(*ctx->local_loc_count));
  if (!ctx->local_offsets || !ctx->local_scope_begin || !ctx->local_scope_end ||
      !ctx->local_loc_first || !ctx->local_loc_count) return false;
  if (ctx->rv64 || ctx->rv32) {
    ctx->rv_anchors = calloc(MAX_NODES, sizeof(*ctx->rv_anchors));
    if (!ctx->rv_anchors) return false;
  }
  size_t n = (functions > globals ? functions : globals) + 2;
  ctx->symbol_capacity = n;
  ctx->global_static = calloc(n, sizeof(bool)); ctx->function_live = calloc(n, sizeof(bool));
  ctx->global_live = calloc(n, sizeof(bool)); ctx->function_suffixed = calloc(n, sizeof(bool));
  ctx->constant_offsets = calloc(n, sizeof(uint32_t));
  ctx->global_data = calloc(n, sizeof(bool));
  ctx->global_rodata = calloc(n, sizeof(bool));
  ctx->global_tls = calloc(n, sizeof(bool));
  ctx->global_tdata = calloc(n, sizeof(bool));
  ctx->function_symbols = calloc(n, sizeof(unsigned)); ctx->global_symbols = calloc(n, sizeof(unsigned));
  ctx->symbol_remap = calloc(2 * n + RUNTIME_COUNT, sizeof(unsigned));
  if (ctx->win64 || ctx->winarm64) ctx->unwind_frames = calloc(n, sizeof(*ctx->unwind_frames));
  if (ctx->winarm64) ctx->arm_epilogues = calloc(8 * n, sizeof(*ctx->arm_epilogues));
  return ctx->global_static && ctx->global_data && ctx->global_rodata && ctx->global_tls && ctx->global_tdata && ctx->function_live && ctx->global_live && ctx->function_suffixed && ctx->constant_offsets &&
         ctx->function_symbols && ctx->global_symbols && ctx->symbol_remap &&
         (!(ctx->win64 || ctx->winarm64) || ctx->unwind_frames) && (!ctx->winarm64 || ctx->arm_epilogues);
}
static void symbol_arrays_free(BackendContext *ctx) {
  free(ctx->literal_offsets);
  free(ctx->local_offsets); free(ctx->local_scope_begin); free(ctx->local_scope_end);
  free(ctx->local_loc_first); free(ctx->local_loc_count); free(ctx->local_locs);
  free(ctx->rv_anchors);
  free(ctx->global_static); free(ctx->function_live); free(ctx->global_live); free(ctx->function_suffixed);
  free(ctx->constant_offsets); free(ctx->function_symbols); free(ctx->global_symbols); free(ctx->symbol_remap);
  free(ctx->unwind_frames); free(ctx->arm_epilogues); free(ctx->global_data); free(ctx->global_rodata);
  free(ctx->global_tls); free(ctx->global_tdata);
}
static bool object_target_mode(const DynSource *source, const DynIrProgram *ir,
                          const char *path, bool debug, bool debug_info, bool report, ObjectTarget target, bool shared) {
  BackendContext *ctx = calloc(1, sizeof(*ctx));
  if (!ctx) return false;
  ctx->rv64 = target == TARGET_RV64_ELF;
  ctx->rv32 = target == TARGET_RV32_ELF;
  ctx->t32 = target == TARGET_T32_ELF;
  ctx->winarm64 = target == TARGET_A64_COFF;
  ctx->win64 = target == TARGET_X64_COFF;
  if (ir->function_count + ir->global_count > SYMBOL_LIMIT || !symbol_arrays(ctx, ir)) {
    symbol_arrays_free(ctx); free(ctx); return false;
  }
  bool a64 = target == TARGET_A64_ELF || target == TARGET_A64_MACHO || target == TARGET_A64_COFF;
  ctx->soft_float=(ctx->rv32 && !strcmp(dyn_context_target(&source->context)->abi,"ilp32")) ||
                  (ctx->t32 && !strcmp(dyn_context_target(&source->context)->abi,"aapcs-soft"));
  backend_pointer_bits=ctx->rv32 || ctx->t32?32:64;
  backend_rv_variadic=false;
  backend_winarm_variadic=false;
  if (!strcmp(dyn_context_target(&source->context)->kernel, "none")) {
    /* The board's stack bottom plus the headroom; the NUCLEO profile has no
       board and keeps its fixed DTCM stack. */
    const DynBoard *board = source->context.optimization ? (const DynBoard *)source->context.optimization->board : NULL;
    uint64_t bottom = 0, top = 0;
    ctx->bare_stack_limit = 0x20001000u;
    ctx->bare_stack_checks = true;
    if (board) {
      ctx->bare_stack_checks = board->stack_check;
      if (dyn_board_stack_range(board, &bottom, &top)) ctx->bare_stack_limit = bottom + DYN_BOARD_STACK_HEADROOM;
      else ctx->stack_limit_relocated = true;
    }
  }
  ctx->no_float = source->context.optimization && source->context.optimization->no_float;
  /* --no-float on Thumb: the integer model's high words and comparison
     slots move from VFP registers to the soft target's frame bank. Code
     without floats calls the same way under both PCS variants, so the
     object keeps its target's float ABI flag. */
  ctx->soft_float_abi = ctx->soft_float;
  if (ctx->t32 && ctx->no_float) ctx->soft_float = true;
  ctx->stack_limit_global = 0;
  for (size_t i = 0; ctx->bare_stack_limit && i < ir->global_count; ++i)
    if (ir->globals[i].foreign && ir->globals[i].link_name && !strcmp(ir->globals[i].link_name, "dyn_stack_limit"))
      ctx->stack_limit_global = (uint32_t)i + 1;
  ctx->debug_mode = debug; ctx->report = report; ctx->a64 = a64; ctx->shared = shared;
  ctx->runtime_support = source->context.runtime_support;
  ctx->trace_table = (debug || debug_info) && !source->context.runtime_support;
  ctx->profile_generate = !debug && !source->context.runtime_support && source->context.optimization &&
                          source->context.optimization->profile_generate;
  const char *features = source->context.optimization ? source->context.optimization->features : NULL;
  bool x86 = !a64 && !ctx->rv64 && !ctx->rv32 && !ctx->t32;
  ctx->bmi2 = x86 && dyn_cpu_has_feature(features, "+bmi2");
  ctx->sse41 = x86 && dyn_cpu_has_feature(features, "+sse4.1");
  ctx->fma = x86 && dyn_cpu_has_feature(features, "+fma");
  ctx->avx2 = x86 && dyn_cpu_has_feature(features, "+avx2");
  if (source->context.optimization && source->context.optimization->remarks &&
      source->context.optimization->native_cpu) {
    fprintf(stderr, "remark: independent CPU selection: ");
    const char *separator = "";
    if (ctx->bmi2) { fprintf(stderr, "+bmi2 variable shifts"); separator = ", "; }
    if (ctx->sse41) { fprintf(stderr, "%s+sse4.1 scalar rounding", separator); separator = ", "; }
    if (ctx->fma) fprintf(stderr, "%s+fma fused multiply-add", separator);
    if (!ctx->bmi2 && !ctx->sse41 && !ctx->fma)
      fprintf(stderr, "baseline ISA (no additional implemented host features)");
    fprintf(stderr, "\n");
  }
  /* Plain --release (level 0, meaning 2) vectorizes, as LLVM and GCC do at -O2. */
  ctx->vectorize = !ctx->no_float && !ctx->rv64 && !ctx->rv32 && !ctx->t32 && !debug && !debug_info && source->context.optimization &&
                   (source->context.optimization->level ? source->context.optimization->level : 2) >= 2;
  ctx->byte_fill = !ctx->rv64 && !ctx->rv32 && !ctx->t32 && !debug && !debug_info && source->context.optimization &&
                   (source->context.optimization->level ? source->context.optimization->level : 2) >= 2;
  ctx->optimization_remarks = source->context.optimization && source->context.optimization->remarks;
  ctx->winarm64 = target == TARGET_A64_COFF;
  ctx->win64 = target == TARGET_X64_COFF; ctx->darwin = target == TARGET_A64_MACHO || target == TARGET_X64_MACHO;
  ctx->asm_kernel = (uint8_t)asm_kernel_for(dyn_context_target(&source->context)->kernel);
  if (debug_info && !(ctx->dwarf=ctx->rv32?backend_dwarf_create_rv32():ctx->t32?backend_dwarf_create_t32():ctx->rv64?backend_dwarf_create_rv64():a64?backend_dwarf_create_a64():backend_dwarf_create())) {
    backend_dwarf_free(ctx->dwarf); symbol_arrays_free(ctx); free(ctx); return false;
  }
  layout_cache_begin(ir);
  bool ok = emit_object(ctx, source, ir, path);
  layout_cache_end();
  backend_pointer_bits=64;
  if (source->context.timings) {
    fprintf(stderr, "timing detail ssa build %.3f ms\n", ctx->ssa_build_ms);
    fprintf(stderr, "timing detail ssa optimize %.3f ms\n", ctx->ssa_optimize_ms);
    fprintf(stderr, "timing detail register allocation %.3f ms\n", ctx->ssa_allocate_ms);
    fprintf(stderr, "timing detail machine emission %.3f ms\n", ctx->ssa_emit_ms);
    fprintf(stderr, "timing detail object serialization %.3f ms\n", ctx->serialization_ms);
  }
  backend_dwarf_free(ctx->dwarf);
  free(ctx->dwarf_types);
  free(ctx->text.data); free(ctx->rodata.data); free(ctx->globals_data.data); free(ctx->constants_data.data);
  free(ctx->cold_text.data); free(ctx->cold_relocations); free(ctx->cold_patches); free(ctx->function_order);
  free(ctx->data_image.data); free(ctx->data_relocations);
  free(ctx->tdata_image.data); free(ctx->tdata_relocations);
  for (unsigned k=0;k<ctx->placed_count;++k) { free(ctx->placed[k].image.data); free(ctx->placed[k].relocations); }
  free(ctx->global_placed);
  free(ctx->strings);
  free(ctx->relocations); free(ctx->constant_relocations);
  free(ctx->trace_rows); free(ctx->trace_functions); free(ctx->trace_names);
  free(ctx->profile_point); free(ctx->profile_entry); free(ctx->profile_arm); free(ctx->profile_layout);
  
  free(ctx->expression_live); free(ctx->case_arm_live); symbol_arrays_free(ctx); free(ctx);
  return ok;
}
static bool object_target(const DynSource *source, const DynIrProgram *ir,
                          const char *path, bool debug, bool debug_info, bool report, ObjectTarget target) {
  return object_target_mode(source, ir, path, debug, debug_info, report, target, false);
}
static bool object_report(const DynSource *source, const DynIrProgram *ir,
                          const char *path, bool debug, bool debug_info, bool report) {
  return object_target(source, ir, path, debug, debug_info, report, TARGET_X64_ELF);
}
static bool object_options(const DynSource *source, const DynIrProgram *ir,
                           const char *path, bool debug, bool debug_info) {
  return object_report(source, ir, path, debug, debug_info, true);
}
static bool object_mode(const DynSource *source,const DynIrProgram *ir,const char *path,bool debug) {
  return object_options(source,ir,path,debug,false);
}
#ifndef DYN_BACKEND_EMBEDDED
/* Retain the benchmark's release-mode entry point. */
static bool object(const DynSource *source, const DynIrProgram *ir, const char *path) {
  return object_mode(source, ir, path, false);
}
int main(int argc, char **argv) {
  bool debug_mode=false,debug_info=false,shared=false;
  while (argc>3 && (!strcmp(argv[1],"--debug") || !strcmp(argv[1],"--debug-info") || !strcmp(argv[1],"--shared"))) {
    if (!strcmp(argv[1],"--debug")) debug_mode=true;
    else if (!strcmp(argv[1],"--debug-info")) debug_info=true;
    else shared=true;
    --argc; ++argv;
  }
  if (argc != 3) { fprintf(stderr, "usage: scalar-backend [--debug] [--debug-info] [--shared] input.dyn output.o\n"); return 2; }
  /* This standalone command only writes x86-64 Linux ELF objects. */
#if !defined(__x86_64__) || !defined(__linux__)
  fprintf(stderr, "native backend requires x86-64 Linux host\n"); return 2;
#endif
  DynSource source = {.path = strdup(argv[1])};
  if (!source.path) return 2;
  source.context.target = dyn_target_find("x86_64-linux");
  if (!source.context.target) { fprintf(stderr, "missing x86_64-linux target\n"); return 2; }
  FILE *in = fopen(argv[1], "rb");
  if (!in) { perror(argv[1]); dyn_source_free(&source); return 2; }
  const size_t source_limit = 16u * 1024u * 1024u;
  source.text = calloc(source_limit + 1, 1);
  if (!source.text) { fclose(in); dyn_source_free(&source); return 2; }
  source.length = fread(source.text, 1, source_limit + 1, in);
  bool input_ok = !ferror(in) && source.length <= source_limit;
  fclose(in);
  if (!input_ok) fprintf(stderr, "native backend: unreadable source or source exceeds 16 MiB\n");
  DynAstProgram ast = {0}; DynIrProgram ir = {0}; DynSource merged={0};
  DynSources inputs={.items=&source,.count=1};
  bool ok = input_ok && dyn_sources_merge(&inputs,source.path,&merged)==0;
  if (ok) ok=dyn_analyze(&merged,&ast,(DynAnalysisOptions){0}).checked;
  if (ok) ok = dyn_ir_lower(&ast, &merged, &ir);
  if (ok) ok = shared ? object_target_mode(&merged, &ir, argv[2], debug_mode, debug_info, true, TARGET_X64_ELF, true)
               : debug_info ? object_options(&merged, &ir, argv[2], debug_mode, true)
               : debug_mode ? object_mode(&merged, &ir, argv[2], true) : object(&merged, &ir, argv[2]);
  dyn_ir_free(&ir); dyn_ast_program_free(&ast); dyn_source_free(&merged); dyn_source_free(&source);
  return ok ? 0 : 1;
}

#endif /* DYN_BACKEND_EMBEDDED */
