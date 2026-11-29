#include "ir.h"
#include "dyn_location.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The compiler prelude's math builtins, which #sqrt(x) and the others call,
   carry their instruction's identity: the code generator emits the
   instruction where the target has one and calls the body elsewhere. */
static bool volatile_width(DynType type) {
  return type == DYN_TYPE_U8 || type == DYN_TYPE_I8 || type == DYN_TYPE_U16 || type == DYN_TYPE_I16 ||
         type == DYN_TYPE_U32 || type == DYN_TYPE_I32 || type == DYN_TYPE_U64 || type == DYN_TYPE_I64 ||
         type == DYN_TYPE_USIZE || type == DYN_TYPE_ISIZE;
}
static DynMathIntrinsic math_identity(const DynSource *source, const DynIrProgram *ir, const DynIrFunction *fn) {
  if (!source->map_count || fn->source_offset >= source->maps[0].start || fn->foreign || fn->variadic)
    return DYN_MATH_INTRINSIC_NONE;
  const char *original, *ignored_path;
  size_t length, offset;
  dyn_source_position(source, fn->source_offset, &ignored_path, &original, &length, &offset);
  size_t end = offset;
  while (end < length && ((original[end] >= 'a' && original[end] <= 'z') || original[end] == '_')) ++end;
  /* The volatile access instances: (usize) T and (usize, T) void. */
  bool load = end - offset == 25 && !memcmp(original + offset, "dyn_builtin_volatile_load", 25);
  bool store = end - offset == 26 && !memcmp(original + offset, "dyn_builtin_volatile_store", 26);
  if (load || store) {
    if (!fn->instance || fn->param_count != (load ? 1u : 2u) || fn->param_start > ir->param_count ||
        fn->param_count > ir->param_count - fn->param_start ||
        ir->params[fn->param_start].type != DYN_TYPE_USIZE)
      return DYN_MATH_INTRINSIC_NONE;
    if (load) return volatile_width(fn->return_type) ? DYN_MATH_INTRINSIC_VOLATILE_LOAD : DYN_MATH_INTRINSIC_NONE;
    return fn->return_type == DYN_TYPE_VOID && volatile_width(ir->params[fn->param_start + 1].type)
               ? DYN_MATH_INTRINSIC_VOLATILE_STORE : DYN_MATH_INTRINSIC_NONE;
  }
  if (fn->return_type != DYN_TYPE_F32 && fn->return_type != DYN_TYPE_F64)
    return DYN_MATH_INTRINSIC_NONE;
  static const struct { const char *name; DynMathIntrinsic kind; uint32_t count; } builtins[] = {
    {"dyn_builtin_sqrt", DYN_MATH_INTRINSIC_SQRT, 1}, {"dyn_builtin_floor", DYN_MATH_INTRINSIC_FLOOR, 1},
    {"dyn_builtin_ceil", DYN_MATH_INTRINSIC_CEIL, 1}, {"dyn_builtin_trunc", DYN_MATH_INTRINSIC_TRUNC, 1},
    {"dyn_builtin_round", DYN_MATH_INTRINSIC_ROUND, 1}, {"dyn_builtin_fma", DYN_MATH_INTRINSIC_FMA, 3},
  };
  for (size_t i = 0; i < sizeof(builtins) / sizeof(*builtins); ++i) {
    if (end - offset != strlen(builtins[i].name) || memcmp(original + offset, builtins[i].name, end - offset)) continue;
    /* fma is generic over f32 and f64; the others take f64. */
    bool generic = builtins[i].kind == DYN_MATH_INTRINSIC_FMA;
    if (fn->instance != generic || (!generic && fn->return_type != DYN_TYPE_F64)) break;
    uint32_t count = builtins[i].count;
    if (fn->param_count != count || fn->param_start > ir->param_count || count > ir->param_count - fn->param_start) break;
    for (uint32_t j = 0; j < count; ++j)
      if (ir->params[fn->param_start + j].type != fn->return_type) return DYN_MATH_INTRINSIC_NONE;
    return builtins[i].kind;
  }
  return DYN_MATH_INTRINSIC_NONE;
}


DynAtomicCall dyn_atomic_call(const DynIrProgram *ir, const DynIrFunction *callee) {
  static const struct { const char *name; DynAtomicOp op; uint32_t operands; } ops[] = {
    {"load", DYN_ATOMIC_LOAD, 0}, {"store", DYN_ATOMIC_STORE, 1}, {"exchange", DYN_ATOMIC_EXCHANGE, 1},
    {"fetch_add", DYN_ATOMIC_FETCH_ADD, 1}, {"compare_exchange", DYN_ATOMIC_COMPARE_EXCHANGE, 2},
  };
  DynAtomicCall none = {DYN_ATOMIC_NONE, 0};
  if (!callee->foreign || callee->variadic || !callee->link_name || strncmp(callee->link_name, "dyn_atomic_", 11)) return none;
  const char *name = callee->link_name + 11;
  for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); ++i) {
    size_t n = strlen(ops[i].name);
    if (strncmp(name, ops[i].name, n) || name[n] != '_' || name[n + 1] != 'u') continue;
    unsigned bits = !strcmp(name + n + 2, "32") ? 32 : !strcmp(name + n + 2, "64") ? 64 : 0;
    DynType cell = bits == 32 ? DYN_TYPE_U32 : DYN_TYPE_U64;
    uint32_t count = ops[i].operands + 2;
    if (!bits || callee->param_count != count || callee->param_start > ir->param_count ||
        count > ir->param_count - callee->param_start || !dyn_type_is_pointer(ir->params[callee->param_start].type))
      return none;
    for (uint32_t k = 1; k + 1 < count; ++k)
      if (ir->params[callee->param_start + k].type != cell) return none;
    DynType order = ir->params[callee->param_start + count - 1].type;
    if (order != DYN_TYPE_U32) return none;
    DynType returned = ops[i].op == DYN_ATOMIC_STORE ? DYN_TYPE_VOID : ops[i].op == DYN_ATOMIC_COMPARE_EXCHANGE ? DYN_TYPE_BOOL : cell;
    if (callee->return_type != returned) return none;
    return (DynAtomicCall){ops[i].op, bits};
  }
  return none;
}
/* The ordering an operation gets: a load is Relaxed, Acquire or SeqCst, a
   store Relaxed, Release or SeqCst; an ordering that does not apply, or one
   not known at compile time, is SeqCst. */
unsigned dyn_atomic_order(DynAtomicOp op, bool known, uint64_t value) {
  if (!known || value > DYN_ORDER_SEQ_CST) return DYN_ORDER_SEQ_CST;
  if (op == DYN_ATOMIC_LOAD) return value == DYN_ORDER_RELAXED || value == DYN_ORDER_ACQUIRE ? (unsigned)value : DYN_ORDER_SEQ_CST;
  if (op == DYN_ATOMIC_STORE) return value == DYN_ORDER_RELAXED || value == DYN_ORDER_RELEASE ? (unsigned)value : DYN_ORDER_SEQ_CST;
  return (unsigned)value;
}

DynInsn dyn_insn_named(const char *link_name, const char *arch) {
  static const struct { const char *name; unsigned number; bool writable; } csrs[] = {
    {"sstatus", 0x100, true}, {"sie", 0x104, true}, {"stvec", 0x105, true}, {"scounteren", 0x106, true},
    {"sscratch", 0x140, true}, {"sepc", 0x141, true}, {"scause", 0x142, true}, {"stval", 0x143, true},
    {"sip", 0x144, true}, {"satp", 0x180, true}, {"mstatus", 0x300, true}, {"misa", 0x301, true},
    {"medeleg", 0x302, true}, {"mideleg", 0x303, true}, {"mie", 0x304, true}, {"mtvec", 0x305, true},
    {"mcounteren", 0x306, true}, {"mscratch", 0x340, true}, {"mepc", 0x341, true}, {"mcause", 0x342, true},
    {"mtval", 0x343, true}, {"mip", 0x344, true}, {"pmpcfg0", 0x3a0, true}, {"pmpaddr0", 0x3b0, true},
    {"cycle", 0xc00, false}, {"time", 0xc01, false}, {"instret", 0xc02, false}, {"mhartid", 0xf14, false},
  };
  static const struct { const char *name; DynInsnKind kind; unsigned number, arguments; bool result; } fixed[] = {
    {"riscv64_sfence_vma", DYN_INSN_RV_SFENCE_VMA, 0, 0, false},
    {"riscv64_sfence_vma_address", DYN_INSN_RV_SFENCE_VMA_ADDRESS, 0, 1, false},
    {"riscv64_sfence_vma_asid", DYN_INSN_RV_SFENCE_VMA_ASID, 0, 1, false},
    {"riscv64_sfence_vma_address_asid", DYN_INSN_RV_SFENCE_VMA_BOTH, 0, 2, false},
    {"riscv64_fence", DYN_INSN_RV_FENCE, 0, 0, false}, {"riscv64_fence_i", DYN_INSN_RV_FENCE_I, 0, 0, false},
    {"riscv64_wfi", DYN_INSN_RV_WFI, 0, 0, false}, {"riscv64_ecall", DYN_INSN_RV_ECALL, 0, 8, true},
    {"riscv64_ebreak", DYN_INSN_RV_EBREAK, 0, 0, false}, {"riscv64_switch_stack", DYN_INSN_RV_SWITCH_STACK, 0, 2, false},
    {"x86_64_inb", DYN_INSN_X86_IN8, 0, 1, true}, {"x86_64_inw", DYN_INSN_X86_IN16, 0, 1, true},
    {"x86_64_inl", DYN_INSN_X86_IN32, 0, 1, true}, {"x86_64_outb", DYN_INSN_X86_OUT8, 0, 2, false},
    {"x86_64_outw", DYN_INSN_X86_OUT16, 0, 2, false}, {"x86_64_outl", DYN_INSN_X86_OUT32, 0, 2, false},
    {"x86_64_read_cr0", DYN_INSN_X86_READ_CR, 0, 0, true}, {"x86_64_read_cr2", DYN_INSN_X86_READ_CR, 2, 0, true},
    {"x86_64_read_cr3", DYN_INSN_X86_READ_CR, 3, 0, true}, {"x86_64_read_cr4", DYN_INSN_X86_READ_CR, 4, 0, true},
    {"x86_64_write_cr0", DYN_INSN_X86_WRITE_CR, 0, 1, false}, {"x86_64_write_cr2", DYN_INSN_X86_WRITE_CR, 2, 1, false},
    {"x86_64_write_cr3", DYN_INSN_X86_WRITE_CR, 3, 1, false}, {"x86_64_write_cr4", DYN_INSN_X86_WRITE_CR, 4, 1, false},
    {"x86_64_rdmsr", DYN_INSN_X86_RDMSR, 0, 1, true}, {"x86_64_wrmsr", DYN_INSN_X86_WRMSR, 0, 2, false},
    {"x86_64_lgdt", DYN_INSN_X86_LGDT, 0, 1, false}, {"x86_64_lidt", DYN_INSN_X86_LIDT, 0, 1, false},
    {"x86_64_ltr", DYN_INSN_X86_LTR, 0, 1, false}, {"x86_64_cli", DYN_INSN_X86_CLI, 0, 0, false},
    {"x86_64_sti", DYN_INSN_X86_STI, 0, 0, false}, {"x86_64_hlt", DYN_INSN_X86_HLT, 0, 0, false},
    {"x86_64_sti_hlt", DYN_INSN_X86_STI_HLT, 0, 0, false}, {"x86_64_invlpg", DYN_INSN_X86_INVLPG, 0, 1, false},
    {"x86_64_rdtsc", DYN_INSN_X86_RDTSC, 0, 0, true}, {"x86_64_cpuid", DYN_INSN_X86_CPUID, 0, 3, false},
    {"x86_64_pause", DYN_INSN_X86_PAUSE, 0, 0, false}, {"x86_64_swapgs", DYN_INSN_X86_SWAPGS, 0, 0, false},
    {"x86_64_flags", DYN_INSN_X86_FLAGS, 0, 0, true}, {"x86_64_read_cs", DYN_INSN_X86_READ_CS, 0, 0, true},
    {"x86_64_int3", DYN_INSN_X86_INT3, 0, 0, false}, {"x86_64_switch_stack", DYN_INSN_X86_SWITCH_STACK, 0, 2, false},
  };
  DynInsn none = {DYN_INSN_NONE, 0, 0, false};
  if (!link_name || strncmp(link_name, "dyn_insn_", 9) || !arch) return none;
  const char *name = link_name + 9;
  size_t arch_length = strlen(arch);
  if (strncmp(name, arch, arch_length) || name[arch_length] != '_') return none;
  for (size_t i = 0; i < sizeof(fixed) / sizeof(*fixed); ++i)
    if (!strcmp(name, fixed[i].name)) return (DynInsn){fixed[i].kind, fixed[i].number, fixed[i].arguments, fixed[i].result};
  /* riscv64_csr_<read|write|set|clear|swap>_<csr> */
  if (strcmp(arch, "riscv64") || strncmp(name, "riscv64_csr_", 12)) return none;
  static const struct { const char *name; DynInsnKind kind; unsigned arguments; bool result; } ops[] = {
    {"read_", DYN_INSN_RV_CSR_READ, 0, true}, {"write_", DYN_INSN_RV_CSR_WRITE, 1, false},
    {"set_", DYN_INSN_RV_CSR_SET, 1, false}, {"clear_", DYN_INSN_RV_CSR_CLEAR, 1, false},
    {"swap_", DYN_INSN_RV_CSR_SWAP, 1, true},
  };
  const char *rest = name + 12;
  for (size_t i = 0; i < sizeof(ops) / sizeof(*ops); ++i) {
    size_t n = strlen(ops[i].name);
    if (strncmp(rest, ops[i].name, n)) continue;
    for (size_t c = 0; c < sizeof(csrs) / sizeof(*csrs); ++c)
      if (!strcmp(rest + n, csrs[c].name) && (csrs[c].writable || ops[i].kind == DYN_INSN_RV_CSR_READ))
        return (DynInsn){ops[i].kind, csrs[c].number, ops[i].arguments, ops[i].result};
  }
  return none;
}
DynInsn dyn_insn_call(const DynIrProgram *ir, const DynIrFunction *callee, const char *arch) {
  DynInsn none = {DYN_INSN_NONE, 0, 0, false};
  if (!callee->foreign || callee->variadic || !callee->link_name) return none;
  DynInsn insn = dyn_insn_named(callee->link_name, arch);
  if (insn.kind == DYN_INSN_NONE || callee->param_count != insn.arguments ||
      (callee->return_type != DYN_TYPE_VOID) != insn.result)
    return none;
  (void)ir;
  return insn;
}

static bool allocate(void **out, size_t count, size_t size) {
  if (!count) {
    *out = NULL;
    return true;
  }
  *out = calloc(count, size);
  return *out != NULL;
}

/* The object-file name: the link name of an extern or export, else the
   readable module path form (heap.io.println, math.min.u32). */
static char *ir_symbol(const char *name, const char *link_name, bool linked) {
  if (linked) return strdup(link_name);
  char readable[4096];
  return strdup(dyn_symbol_readable(name, readable, sizeof(readable)) ? readable : name);
}
/* One type argument of an instance's name: ".u32" for a name, else its
   Dyn spelling in parentheses, ".([]const u8)", ".(heap.io.Writer)", with
   module names readable. Returns the bytes written. */
static size_t instance_type_suffix(const char *type, char *out, size_t capacity) {
  char readable[1024];
  size_t used = 0;
  for (const char *c = type; *c && used + 1 < sizeof(readable);) {
    size_t prefix = dyn_module_prefix_length(c, strlen(c));
    bool boundary = c == type || !(isalnum((unsigned char)c[-1]) || c[-1] == '_');
    if (prefix && boundary) {
      size_t end = prefix;
      while (isalnum((unsigned char)c[end]) || c[end] == '_') ++end;
      char name[1024], symbol[1024];
      snprintf(name, sizeof(name), "%.*s", (int)end, c);
      size_t n = dyn_symbol_readable(name, symbol, sizeof(symbol));
      if (n && n < sizeof(readable) - used) {
        memcpy(readable + used, symbol, n);
        used += n;
      }
      c += end;
      continue;
    }
    readable[used++] = *c;
    ++c;
  }
  readable[used] = 0;
  bool plain = used > 0 && !isdigit((unsigned char)readable[0]);
  for (size_t i = 0; i < used; ++i)
    if (!isalnum((unsigned char)readable[i]) && readable[i] != '_') plain = false;
  int n = snprintf(out, capacity, plain ? ".%s" : ".(%s)", readable);
  return n > 0 && (size_t)n < capacity ? (size_t)n : 0;
}
/* Copies a name into the program's name pool at *cursor. */
enum { IR_INSTANCE_NAME = 256 };
/* An instance has no source name, so reflection reports its full spelling. */
static char *copy_instance_name(const DynAstProgram *a, DynType type, const DynSource *source, char **cursor) {
  char *text = *cursor;
  dyn_type_format((DynAstProgram *)a, type, source, text, IR_INSTANCE_NAME);
  *cursor += strlen(text) + 1;
  return text;
}
static char *copy_span(DynSpan span, const DynSource *source, char **cursor) {
  size_t n = span.end_byte - span.start_byte;
  char *text = *cursor;
  memcpy(text, source->text + span.start_byte, n);
  text[n] = 0;
  *cursor += n + 1;
  return text;
}
static size_t span_bytes(DynSpan span) { return span.end_byte - span.start_byte + 1; }

static bool valid_expr_id(const DynIrProgram *ir, DynExprId id) {
  return id == DYN_NO_EXPR || id < ir->expression_count;
}

static DynType lower_type(const DynAstProgram *a, DynType t) {
  size_t guard = 0;
  while (dyn_type_is_distinct(t) && guard++ <= a->alias_count) {
    uint32_t id = t - DYN_TYPE_DISTINCT_BASE;
    if (id >= a->alias_count)
      return DYN_TYPE_ERROR;
    t = a->aliases[id].target;
  }
  return t;
}

typedef struct {
  bool valid, exact;
  uint64_t max, value;
} UIntRange;
typedef struct {
  UIntRange *values;
  size_t start, count;
} RangeLocals;
static bool range_has_local(RangeLocals locals, uint64_t id) {
  return id >= locals.start && id - locals.start < locals.count;
}
static bool unsigned_type(DynType t) {
  return (t >= DYN_TYPE_U8 && t <= DYN_TYPE_U64) || t == DYN_TYPE_USIZE;
}
static uint64_t unsigned_max(DynType t, unsigned pointer_bytes) {
  if (t == DYN_TYPE_U8) return UINT8_MAX;
  if (t == DYN_TYPE_U16) return UINT16_MAX;
  if (t == DYN_TYPE_U32 || (t == DYN_TYPE_USIZE && pointer_bytes == 4)) return UINT32_MAX;
  return UINT64_MAX;
}
static UIntRange uint_range(const DynIrProgram *ir, DynExprId id, RangeLocals locals, unsigned pointer_bytes, size_t depth) {
  if (id == DYN_NO_EXPR || id >= ir->expression_count || depth > ir->expression_count) return (UIntRange){0};
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_BOOL) return (UIntRange){true, true, e->boolean, e->boolean};
  if (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_CHAR) return (UIntRange){true, true, e->integer, e->integer};
  if (e->kind == DYN_EXPR_NAME && range_has_local(locals, e->integer)) return locals.values[e->integer - locals.start];
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST) {
    if (!unsigned_type(e->type)) return (UIntRange){0};
    UIntRange source = uint_range(ir, e->left, locals, pointer_bytes, depth + 1);
    uint64_t limit = unsigned_max(e->type, pointer_bytes);
    if (!source.valid || source.max > limit) return (UIntRange){true, false, limit, 0};
    source.max = source.max < limit ? source.max : limit;
    if (source.exact && source.value > limit) source.exact = false;
    return source;
  }
  if (e->kind == DYN_EXPR_INDEX && unsigned_type(e->type)) return (UIntRange){true, false, unsigned_max(e->type, pointer_bytes), 0};
  if (e->kind != DYN_EXPR_BINARY || e->wrap) return (UIntRange){0};
  UIntRange left = uint_range(ir, e->left, locals, pointer_bytes, depth + 1), right = uint_range(ir, e->right, locals, pointer_bytes, depth + 1);
  if (!left.valid || !right.valid) return (UIntRange){0};
  if (e->op == DYN_OP_BIT_AND) {
    uint64_t max = left.max < right.max ? left.max : right.max;
    if (right.exact && right.value < max) max = right.value;
    if (left.exact && left.value < max) max = left.value;
    return (UIntRange){true, left.exact && right.exact, max, left.value & right.value};
  }
  if (e->op == DYN_OP_ADD && UINT64_MAX - left.max >= right.max) {
    uint64_t max = left.max + right.max;
    return (UIntRange){true, left.exact && right.exact, max, left.value + right.value};
  }
  if (e->op == DYN_OP_MUL && (left.max == 0 || right.max <= UINT64_MAX / left.max)) {
    uint64_t max = left.max * right.max;
    return (UIntRange){true, left.exact && right.exact, max, left.value * right.value};
  }
  return (UIntRange){0};
}
static bool range_pure(const DynIrProgram *ir, DynExprId id, size_t depth) {
  if (id == DYN_NO_EXPR || id >= ir->expression_count || depth > ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_CHAR || e->kind == DYN_EXPR_BOOL || e->kind == DYN_EXPR_NAME || e->kind == DYN_EXPR_GLOBAL) return true;
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST) return range_pure(ir, e->left, depth + 1);
  if (e->kind == DYN_EXPR_INDEX || e->kind == DYN_EXPR_BINARY) return range_pure(ir, e->left, depth + 1) && range_pure(ir, e->right, depth + 1);
  return false;
}
static bool simple_loop_body(const DynIrProgram *ir, const DynIrStmt *loop) {
  for (uint32_t i = 0; i < loop->body_count; ++i) {
    const DynIrStmt *st = &ir->statements[ir->children[loop->body_start + i]];
    if (st->kind == DYN_STMT_LOCAL) {
      if (!range_pure(ir, st->expression, 0)) return false;
      continue;
    }
    if (st->kind == DYN_STMT_ASSIGN) {
      if (st->target != DYN_NO_EXPR || !range_pure(ir, st->expression, 0)) return false;
      continue;
    }
    return false;
  }
  return true;
}
static void prove_array_bounds(DynIrProgram *ir, DynExprId id, RangeLocals locals, unsigned pointer_bytes, size_t depth) {
  if (id == DYN_NO_EXPR || id >= ir->expression_count || depth > ir->expression_count) return;
  DynIrExpr *e = &ir->expressions[id];
  prove_array_bounds(ir, e->left, locals, pointer_bytes, depth + 1);
  prove_array_bounds(ir, e->right, locals, pointer_bytes, depth + 1);
  for (uint32_t i = 0; i < e->item_count; ++i) prove_array_bounds(ir, ir->items[e->item_start + i].expression, locals, pointer_bytes, depth + 1);
  if (e->kind != DYN_EXPR_INDEX || !dyn_type_is_array(ir->expressions[e->left].type)) return;
  UIntRange index = uint_range(ir, e->right, locals, pointer_bytes, 0);
  DynIrArray *array = &ir->arrays[ir->expressions[e->left].type - DYN_TYPE_ARRAY_BASE];
  if (index.valid && index.max < array->length) e->boolean = true;
}
static void prove_unsigned_loop(DynIrProgram *ir, DynIrStmt *loop, RangeLocals outer, unsigned pointer_bytes) {
  if (loop->for_range || loop->expression == DYN_NO_EXPR || !simple_loop_body(ir, loop)) return;
  DynIrExpr *condition = &ir->expressions[loop->expression];
  if (condition->kind != DYN_EXPR_BINARY || (condition->op != DYN_OP_LT && condition->op != DYN_OP_LE)) return;
  DynIrExpr *induction = &ir->expressions[condition->left];
  if (induction->kind != DYN_EXPR_NAME || !range_has_local(outer, induction->integer) || !unsigned_type(induction->type)) return;
  uint32_t induction_id = (uint32_t)induction->integer;
  /* A loop-carried assignment invalidates the incoming value on subsequent iterations. Only the induction range and freshly initialized locals may be used to bound expressions within the body. */
  RangeLocals inside = {calloc(outer.count, sizeof(*inside.values)), outer.start, outer.count};
  unsigned *writes = calloc(outer.count, sizeof(*writes));
  if (!inside.values || !writes) {
    free(inside.values);
    free(writes);
    return;
  }
  memcpy(inside.values, outer.values, outer.count * sizeof(*inside.values));
  for (uint32_t i = 0; i < loop->body_count; ++i) {
    DynIrStmt *st = &ir->statements[ir->children[loop->body_start + i]];
    if (range_has_local(inside, st->local_id)) {
      inside.values[st->local_id - inside.start] = (UIntRange){0};
      if (st->kind == DYN_STMT_ASSIGN) ++writes[st->local_id - inside.start];
    }
    if (st->kind == DYN_STMT_FOR && st->for_index && range_has_local(inside, st->local_id + 1))
      inside.values[st->local_id + 1 - inside.start] = (UIntRange){0};
  }
  UIntRange bound = uint_range(ir, condition->right, inside, pointer_bytes, 0), start = outer.values[induction_id - outer.start];
  if (!bound.exact || !start.exact || bound.value < start.value) goto done;
  bool inclusive = condition->op == DYN_OP_LE;
  /* A closed loop still executes its final increment. At the maximum bound that increment must panic, so neither iteration counts nor guards may be inferred using an unrepresentable one-past-the-end value. */
  if (inclusive && bound.value >= unsigned_max(induction->type, pointer_bytes)) goto done;
  uint64_t iterations = bound.value - start.value + inclusive;
  if (writes[induction_id - inside.start] != 1 || !loop->body_count) goto done;
  DynIrStmt *last = &ir->statements[ ir->children[loop->body_start + loop->body_count - 1]];
  if (last->kind != DYN_STMT_ASSIGN || last->local_id != induction_id) goto done;
  DynIrExpr *increment = &ir->expressions[last->expression];
  if (increment->kind != DYN_EXPR_BINARY || increment->op != DYN_OP_ADD || ir->expressions[increment->left].kind != DYN_EXPR_NAME || ir->expressions[increment->left].integer != induction_id) goto done;
  UIntRange one = uint_range(ir, increment->right, inside, pointer_bytes, 0);
  if (!one.exact || one.value != 1) goto done;
  inside.values[induction_id - inside.start] = (UIntRange){true, false, inclusive ? bound.value : bound.value ? bound.value - 1 : 0, 0};
  for (uint32_t i = 0; i < loop->body_count; ++i) {
    DynIrStmt *st = &ir->statements[ir->children[loop->body_start + i]];
    prove_array_bounds(ir, st->expression, inside, pointer_bytes, 0);
    if (st->kind == DYN_STMT_LOCAL && range_has_local(inside, st->local_id)) {
      inside.values[st->local_id - inside.start] = uint_range(ir, st->expression, inside, pointer_bytes, 0);
      continue;
    }
    if (st->kind != DYN_STMT_ASSIGN || !range_has_local(inside, st->local_id)) continue;
    DynIrExpr *e = &ir->expressions[st->expression];
    inside.values[st->local_id - inside.start] = (UIntRange){0};
    if (writes[st->local_id - inside.start] != 1 || e->kind != DYN_EXPR_BINARY || e->op != DYN_OP_ADD || ir->expressions[e->left].kind != DYN_EXPR_NAME || ir->expressions[e->left].integer != st->local_id) continue;
    UIntRange initial = outer.values[st->local_id - outer.start], step = uint_range(ir, e->right, inside, pointer_bytes, 0);
    uint64_t limit = unsigned_max(e->type, pointer_bytes), growth;
    if (!unsigned_type(e->type) || !initial.valid || !step.valid || (iterations != 0 && step.max > UINT64_MAX / iterations)) continue;
    growth = step.max * iterations;
    if (initial.max <= limit && growth <= limit - initial.max) e->boolean = true;
  }
done:
  free(writes);
  free(inside.values);
}
static void prove_unsigned_ranges(DynIrProgram *ir, unsigned pointer_bytes) {
  for (size_t f = 0; f < ir->function_count; ++f) {
    DynIrFunction *fn = &ir->functions[f];
    if (!fn->local_count)
      continue;
    RangeLocals locals = {calloc(fn->local_count, sizeof(*locals.values)), fn->local_start, fn->local_count};
    if (!locals.values) continue;
    for (uint32_t i = 0; i < fn->body_count; ++i) {
      DynIrStmt *st = &ir->statements[ir->children[fn->body_start + i]];
      if ((st->kind == DYN_STMT_LOCAL || st->kind == DYN_STMT_ASSIGN) && st->target == DYN_NO_EXPR && range_has_local(locals, st->local_id) && range_pure(ir, st->expression, 0))
        locals.values[st->local_id - locals.start] = uint_range(ir, st->expression, locals, pointer_bytes, 0);
      else {
        if (st->kind == DYN_STMT_FOR)
          prove_unsigned_loop(ir, st, locals, pointer_bytes);
        /* Branches, loops, calls, and indirect writes may change any local through control flow or aliases. Do not carry their incoming facts. */
        memset(locals.values, 0, locals.count * sizeof(*locals.values));
      }
    }
    free(locals.values);
  }
}
static bool validate_ir(const DynIrProgram *ir) {
  for (size_t i = 0; i < ir->expression_count; ++i) {
    const DynIrExpr *e = &ir->expressions[i];
    /* A block catch keeps its body as a children range in item_start/count. */
    size_t range_limit = e->kind == DYN_EXPR_CATCH && e->boolean ? ir->child_count : ir->item_count;
    if (e->type == DYN_TYPE_INFER || e->type == DYN_TYPE_ERROR || !valid_expr_id(ir, e->left) || !valid_expr_id(ir, e->right) || (size_t)e->item_start + e->item_count > range_limit) return false;
    if (e->kind == DYN_EXPR_NAME && e->integer >= ir->local_count) return false;
    if (e->kind == DYN_EXPR_GLOBAL && e->integer >= ir->global_count) return false;
    if (e->kind == DYN_EXPR_CALL && e->integer >= ir->function_count) return false;
    if (e->kind == DYN_EXPR_FUNCTION && e->integer >= ir->function_count) return false;
    if (e->kind == DYN_EXPR_INDIRECT_CALL && e->integer >= ir->fn_type_count) return false;
    if (e->kind == DYN_EXPR_STRUCT && e->integer >= ir->struct_count) return false;
  }
  for (size_t i = 0; i < ir->item_count; ++i)
    if (!valid_expr_id(ir, ir->items[i].expression)) return false;
  for (size_t i = 0; i < ir->child_count; ++i)
    if (ir->children[i] >= ir->statement_count) return false;
  for (size_t i = 0; i < ir->statement_count; ++i) {
    const DynIrStmt *st = &ir->statements[i];
    if (!valid_expr_id(ir, st->expression) || !valid_expr_id(ir, st->target) || (st->assignment_op != DYN_OP_NONE && st->target == DYN_NO_EXPR) || (size_t)st->case_arm_start + st->case_arm_count > ir->case_arm_count) return false;
    if ((st->kind == DYN_STMT_BREAK || st->kind == DYN_STMT_CONTINUE) && st->target_loop_id >= ir->statement_count) return false;
    if (st->kind == DYN_STMT_FOR && st->loop_id >= ir->statement_count) return false;
  }
  for (size_t i = 0; i < ir->case_arm_count; ++i)
    if ((size_t)ir->case_arms[i].pattern_start + ir->case_arms[i].pattern_count > ir->pattern_count || (size_t)ir->case_arms[i].body_start + ir->case_arms[i].body_count > ir->child_count) return false;
  return true;
}
/* Whether integer arithmetic wraps: always, except under --check-overflow,
   which checks every module alike. #wrapping(...) marks arithmetic that
   wraps on purpose, such as hashes. */
static bool ir_wraps(const DynSource *source, DynSpan span) {
  /* The prelude implements builtins such as #sqrt in software; like the
     instructions it stands in for, its arithmetic wraps. */
  if (source && dyn_reflection_prelude_span(span, source)) return true;
  const DynOptimization *o = source ? source->context.optimization : NULL;
  return !o || !o->check_overflow;
}

/* A case on text: `case name { "a" => {...} _ => {...} }`. Sema left the
   subject's hidden local in the statement's local_id. Lowering rewrites it in
   place into `if true { hidden := subject; ... }`.

   Up to DYN_TEXT_CASE_CHAIN_PATTERNS patterns stay a chain, the smallest code
   for a few: `if len == 1 && hidden[0] == 'a' {...} else {...}`.

   More dispatch instead, so a lookup costs the same for any number of arms:
   an integer case on the length, then on the byte that splits the remaining
   patterns most, until one candidate is left; its other bytes are compared
   once. An arm with one pattern whose body ends in a jump (return, break,
   continue, #panic) runs its body right there: control never comes back.
   Any other arm stores its number in sema's second hidden local, which, and
   a last integer case on which runs its body, or `_` when nothing matched.
   Every path still runs exactly one body, as the chain does:

     hidden := subject
     which: u32 = 0
     case #len(hidden) { 4 => { case hidden[0] { 'o' => { if ... { return 1 } } ... } } ... }
     case which { 1 => { "go", "run" } ... _ => { _ } }

   Patterns are distinct, so dispatch order cannot change which arm runs.
   Every index here is in bounds once the length is known: the chain tests
   the length first and && short-circuits, and dispatch has switched on it,
   so the indexes are marked proven and skip their bounds checks. */
typedef struct { size_t expressions, statements, children, patterns, arms; } TextCaseSpace;
static bool text_case(const DynAstProgram *a, const DynAstStmt *st) {
  return st->kind == DYN_STMT_CASE && st->local_id != UINT32_MAX && st->local_id < a->local_count;
}
static const DynAstString *text_pattern(const DynAstProgram *a, const DynAstPattern *p) {
  return p->first < a->expression_count && a->expressions[p->first].kind == DYN_EXPR_STRING
             ? &a->strings[a->expressions[p->first].integer] : NULL;
}
static uint32_t text_case_patterns(const DynAstProgram *a, const DynAstStmt *st) {
  uint32_t patterns = 0;
  for (uint32_t j = 0; j < st->case_arm_count; ++j) {
    const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + j];
    if (!arm->wildcard) patterns += arm->pattern_count;
  }
  return patterns;
}
static TextCaseSpace text_case_space(const DynAstProgram *a) {
  TextCaseSpace space = {0};
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *st = &a->statements[i];
    if (!text_case(a, st)) continue;
    size_t arms = 0, patterns = 0, bytes = 0;
    for (uint32_t j = 0; j < st->case_arm_count; ++j) {
      const DynAstCaseArm *arm = &a->case_arms[st->case_arm_start + j];
      if (arm->wildcard) continue;
      ++arms;
      for (uint32_t k = 0; k < arm->pattern_count; ++k) {
        const DynAstString *text = text_pattern(a, &a->patterns[arm->pattern_start + k]);
        bytes += text ? text->length : 0;
        ++patterns;
      }
    }
    if (patterns > DYN_TEXT_CASE_CHAIN_PATTERNS) {
      /* At most one byte dispatch per pattern, whose arms lead to at most two
         nodes per pattern; one leaf per pattern; one dispatch on the length
         and one on the arm number. */
      size_t bodies = 0;
      for (uint32_t j = 0; j < st->case_arm_count; ++j) bodies += a->case_arms[st->case_arm_start + j].body_count;
      space.expressions += 6 * bytes + 5 * patterns + 8;
      space.statements += 3 * patterns + 8;
      space.children += 5 * patterns + bodies + 8;
      space.patterns += 3 * patterns + arms + 2;
      space.arms += 5 * patterns + arms + 4;
    } else {
      space.expressions += 2 + 5 * patterns + 6 * bytes;
      space.statements += 2 + arms;
      space.children += 2 + arms;
    }
  }
  return space;
}
static DynExprId text_expr(DynIrProgram *ir, DynIrExpr e) {
  DynExprId id = (DynExprId)ir->expression_count;
  if (e.left == 0 && e.kind != DYN_EXPR_LEN && e.kind != DYN_EXPR_INDEX && e.kind != DYN_EXPR_BINARY) e.left = DYN_NO_EXPR;
  if (e.right == 0 && e.kind != DYN_EXPR_INDEX && e.kind != DYN_EXPR_BINARY) e.right = DYN_NO_EXPR;
  ir->expressions[ir->expression_count++] = e;
  return id;
}
static uint32_t text_stmt(DynIrProgram *ir, DynIrStmt st) {
  uint32_t id = (uint32_t)ir->statement_count;
  ir->statements[ir->statement_count++] = st;
  return id;
}
static uint32_t text_child(DynIrProgram *ir, uint32_t statement) {
  uint32_t at = (uint32_t)ir->child_count;
  ir->children[ir->child_count++] = statement;
  return at;
}
static DynIrStmt text_if(DynExprId condition, DynSpan span) {
  return (DynIrStmt){.kind = DYN_STMT_IF, .expression = condition, .target = DYN_NO_EXPR,
                     .local_id = UINT32_MAX, .target_loop_id = UINT32_MAX, .span = span};
}
static DynExprId text_int(DynIrProgram *ir, DynType type, uint64_t value, DynSpan span) {
  return text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_INT, .type = type, .integer = value, .span = span});
}
static DynExprId text_name(DynIrProgram *ir, DynType type, uint32_t local, DynSpan span) {
  return text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_NAME, .type = type, .integer = local, .span = span});
}
/* hidden[at]; callers have already tested or dispatched on the length. */
static DynExprId text_byte(DynIrProgram *ir, DynType subject, uint32_t hidden, size_t at, DynSpan span) {
  DynExprId name = text_name(ir, subject, hidden, span);
  DynExprId index = text_int(ir, DYN_TYPE_USIZE, at, span);
  return text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_INDEX, .type = DYN_TYPE_U8, .left = name, .right = index,
                                   .boolean = true, .span = span});
}
static DynExprId text_and(DynIrProgram *ir, DynExprId left, DynExprId right, DynSpan span) {
  if (left == DYN_NO_EXPR) return right;
  return text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_BINARY, .type = DYN_TYPE_BOOL, .op = DYN_OP_LOGICAL_AND, .left = left, .right = right, .span = span});
}
static DynExprId text_byte_equal(DynIrProgram *ir, DynType subject, uint32_t hidden, size_t at, uint8_t want, DynSpan span) {
  DynExprId byte = text_byte(ir, subject, hidden, at, span);
  DynExprId value = text_int(ir, DYN_TYPE_U8, want, span);
  return text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_BINARY, .type = DYN_TYPE_BOOL, .op = DYN_OP_EQ, .left = byte, .right = value, .span = span});
}
/* An integer case on subject: arm k matches values[k] and runs the children
   at starts[k], counts[k]; `_` runs the children at rest_start, rest_count. */
static uint32_t text_dispatch(DynIrProgram *ir, DynExprId subject, DynType type, const uint64_t *values, const uint32_t *starts,
                              const uint32_t *counts, uint32_t count, uint32_t rest_start, uint32_t rest_count, DynSpan span) {
  uint32_t first_arm = (uint32_t)ir->case_arm_count;
  for (uint32_t k = 0; k < count; ++k) {
    uint32_t pattern = (uint32_t)ir->pattern_count++;
    ir->patterns[pattern] = (DynIrPattern){.first = values[k], .last = values[k], .type = type};
    ir->case_arms[ir->case_arm_count++] = (DynIrCaseArm){.pattern_start = pattern, .pattern_count = 1, .body_start = starts[k],
                                                         .body_count = counts[k], .local_id = UINT32_MAX};
  }
  ir->case_arms[ir->case_arm_count++] = (DynIrCaseArm){.pattern_start = (uint32_t)ir->pattern_count, .body_start = rest_start,
                                                       .body_count = rest_count, .local_id = UINT32_MAX, .wildcard = true};
  return text_stmt(ir, (DynIrStmt){.kind = DYN_STMT_CASE, .expression = subject, .target = DYN_NO_EXPR, .local_id = UINT32_MAX,
                                   .target_loop_id = UINT32_MAX, .case_arm_start = first_arm, .case_arm_count = count + 1, .span = span});
}
typedef struct {
  const DynAstString *text;
  /* The pattern's place in source, for sorting; the arm's number in the
     final dispatch, from 1, or 0 when its body runs at the leaf. */
  uint32_t order, arm, body_start, body_count;
} TextPattern;
typedef struct {
  DynIrProgram *ir;
  DynType subject;
  uint32_t hidden, which;
  DynSpan span;
  bool *fixed; /* Byte positions already dispatched on along this path. */
} TextTree;
/* The last candidate: compare the bytes no dispatch has checked and, when
   they match, run the arm's body or store its number. */
static uint32_t text_leaf(TextTree *t, const TextPattern *p) {
  DynIrProgram *ir = t->ir;
  DynExprId match = DYN_NO_EXPR;
  for (size_t b = 0; b < p->text->length; ++b)
    if (!t->fixed[b])
      match = text_and(ir, match, text_byte_equal(ir, t->subject, t->hidden, b, (uint8_t)p->text->data[b], t->span), t->span);
  if (match == DYN_NO_EXPR)
    match = text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true, .span = t->span});
  DynIrStmt test = text_if(match, t->span);
  if (p->arm) {
    uint32_t store = text_stmt(ir, (DynIrStmt){.kind = DYN_STMT_ASSIGN, .expression = text_int(ir, DYN_TYPE_U32, p->arm, t->span),
                                               .target = DYN_NO_EXPR, .local_id = t->which, .target_loop_id = UINT32_MAX, .span = t->span});
    test.body_start = text_child(ir, store);
    test.body_count = 1;
  } else {
    /* The final dispatch never reaches this arm, so its body runs here. */
    test.body_start = p->body_start;
    test.body_count = p->body_count;
  }
  return text_stmt(ir, test);
}
/* Patterns of one length that agree on every fixed byte. Distinct patterns
   of equal length differ somewhere, so a split always exists. */
static uint32_t text_node(TextTree *t, TextPattern *p, uint32_t count, size_t length, bool *failed) {
  if (count == 1) return text_leaf(t, p);
  size_t best = SIZE_MAX;
  unsigned best_values = 1;
  for (size_t at = 0; at < length; ++at) {
    if (t->fixed[at]) continue;
    bool seen[256] = {0};
    unsigned values = 0;
    for (uint32_t k = 0; k < count; ++k) {
      uint8_t byte = (uint8_t)p[k].text->data[at];
      values += !seen[byte];
      seen[byte] = true;
    }
    if (values > best_values) best = at, best_values = values;
  }
  if (best == SIZE_MAX) { *failed = true; return 0; }
  /* Stable insertion sort by the chosen byte keeps output deterministic. */
  for (uint32_t k = 1; k < count; ++k) {
    TextPattern moving = p[k];
    uint32_t j = k;
    for (; j > 0 && (uint8_t)p[j - 1].text->data[best] > (uint8_t)moving.text->data[best]; --j) p[j] = p[j - 1];
    p[j] = moving;
  }
  uint64_t values[256];
  uint32_t starts[256], counts[256], groups = 0;
  t->fixed[best] = true;
  for (uint32_t k = 0; k < count && !*failed;) {
    uint32_t end = k + 1;
    while (end < count && p[end].text->data[best] == p[k].text->data[best]) ++end;
    uint32_t root = text_node(t, p + k, end - k, length, failed);
    values[groups] = (uint8_t)p[k].text->data[best];
    starts[groups] = text_child(t->ir, root);
    counts[groups++] = 1;
    k = end;
  }
  t->fixed[best] = false;
  if (*failed) return 0;
  return text_dispatch(t->ir, text_byte(t->ir, t->subject, t->hidden, best, t->span), DYN_TYPE_U8, values, starts, counts, groups,
                       (uint32_t)t->ir->child_count, 0, t->span);
}
/* Whether a body always leaves through its last statement, so running it at
   a leaf cannot fall through into the final dispatch. */
static bool text_body_jumps(const DynIrProgram *ir, uint32_t start, uint32_t count) {
  if (!count) return false;
  DynStmtKind last = ir->statements[ir->children[start + count - 1]].kind;
  return last == DYN_STMT_RETURN || last == DYN_STMT_BREAK || last == DYN_STMT_CONTINUE || last == DYN_STMT_PANIC;
}
static int text_pattern_order(const void *left, const void *right) {
  const TextPattern *a = left, *b = right;
  if (a->text->length != b->text->length) return a->text->length < b->text->length ? -1 : 1;
  return a->order < b->order ? -1 : a->order > b->order;
}
/* Returns the statement replacing a dispatching text case, or UINT32_MAX. */
static uint32_t text_case_tree(const DynAstProgram *a, DynIrProgram *ir, const DynIrStmt *original, uint32_t local_id) {
  DynSpan span = original->span;
  uint32_t hidden = original->local_id, which = hidden + 1, wildcard = UINT32_MAX, shared = 0, patterns = 0;
  DynType subject = ir->locals[hidden].type;
  if (which >= ir->local_count || ir->locals[which].type != DYN_TYPE_U32) return UINT32_MAX;
  DynIrCaseArm *arms = &ir->case_arms[original->case_arm_start];
  uint32_t arm_count = original->case_arm_count;
  for (uint32_t j = 0; j < arm_count; ++j) {
    if (arms[j].wildcard) wildcard = j;
    else patterns += arms[j].pattern_count;
  }
  TextPattern *list = calloc(patterns ? patterns : 1, sizeof(*list));
  uint64_t *values = calloc(arm_count + patterns + 1, sizeof(*values));
  uint32_t *starts = calloc(arm_count + patterns + 1, sizeof(*starts)), *counts = calloc(arm_count + patterns + 1, sizeof(*counts));
  size_t longest = 0;
  bool failed = !list || !values || !starts || !counts;
  uint32_t n = 0;
  for (uint32_t j = 0; j < arm_count && !failed; ++j) {
    if (arms[j].wildcard) continue;
    bool here = arms[j].pattern_count == 1 && text_body_jumps(ir, arms[j].body_start, arms[j].body_count);
    uint32_t number = here ? 0 : ++shared;
    for (uint32_t k = 0; k < arms[j].pattern_count; ++k) {
      const DynAstString *text = text_pattern(a, &a->patterns[arms[j].pattern_start + k]);
      if (!text) { failed = true; break; }
      list[n] = (TextPattern){text, n, number, arms[j].body_start, arms[j].body_count};
      ++n;
      if (text->length > longest) longest = text->length;
    }
  }
  bool *fixed = failed ? NULL : calloc(longest ? longest : 1, sizeof(bool));
  if (!fixed) failed = true;
  uint32_t outer = UINT32_MAX;
  if (!failed) {
    qsort(list, n, sizeof(*list), text_pattern_order);
    TextTree t = {ir, subject, hidden, which, span, fixed};
    uint32_t groups = 0;
    for (uint32_t k = 0; k < n && !failed;) {
      uint32_t end = k + 1;
      while (end < n && list[end].text->length == list[k].text->length) ++end;
      uint32_t root = text_node(&t, list + k, end - k, list[k].text->length, &failed);
      values[groups] = list[k].text->length;
      starts[groups] = text_child(ir, root);
      counts[groups++] = 1;
      k = end;
    }
    if (!failed) {
      DynExprId length = text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_LEN, .type = DYN_TYPE_USIZE, .left = text_name(ir, subject, hidden, span),
                                                   .right = DYN_NO_EXPR, .span = span});
      uint32_t by_length = text_dispatch(ir, length, DYN_TYPE_USIZE, values, starts, counts, groups, (uint32_t)ir->child_count, 0, span);
      DynIrStmt none = {.kind = DYN_STMT_LOCAL, .expression = text_int(ir, DYN_TYPE_U32, 0, span), .target = DYN_NO_EXPR,
                        .local_id = which, .target_loop_id = UINT32_MAX, .span = span};
      uint32_t which_local = text_stmt(ir, none);
      /* Arms that store a number run here; no match leaves which at 0. */
      uint32_t number = 0;
      for (uint32_t j = 0; j < arm_count; ++j) {
        if (arms[j].wildcard || (arms[j].pattern_count == 1 && text_body_jumps(ir, arms[j].body_start, arms[j].body_count))) continue;
        values[number] = number + 1;
        starts[number] = arms[j].body_start;
        counts[number++] = arms[j].body_count;
      }
      uint32_t rest_start = wildcard == UINT32_MAX ? (uint32_t)ir->child_count : arms[wildcard].body_start;
      uint32_t rest_count = wildcard == UINT32_MAX ? 0 : arms[wildcard].body_count;
      uint32_t run;
      if (number) run = text_dispatch(ir, text_name(ir, DYN_TYPE_U32, which, span), DYN_TYPE_U32, values, starts, counts, number,
                                      rest_start, rest_count, span);
      else {
        /* Every arm ran at a leaf and left; reaching here means no match. */
        DynIrStmt rest = text_if(text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true, .span = span}), span);
        rest.body_start = rest_start;
        rest.body_count = rest_count;
        run = text_stmt(ir, rest);
      }
      DynIrStmt block = text_if(text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true, .span = span}), span);
      block.body_start = text_child(ir, local_id);
      (void)text_child(ir, which_local);
      (void)text_child(ir, by_length);
      (void)text_child(ir, run);
      block.body_count = 4;
      outer = text_stmt(ir, block);
    }
  }
  free(fixed);
  free(list);
  free(values);
  free(starts);
  free(counts);
  return failed ? UINT32_MAX : outer;
}
static bool lower_text_cases(const DynAstProgram *a, DynIrProgram *ir) {
  size_t statements = a->statement_count;
  for (size_t i = 0; i < statements; ++i) {
    if (!text_case(a, &a->statements[i])) continue;
    DynIrStmt *original = &ir->statements[i];
    DynSpan span = original->span;
    uint32_t hidden = original->local_id;
    DynType subject = ir->locals[hidden].type;
    DynIrStmt local = {.kind = DYN_STMT_LOCAL, .expression = original->expression, .target = DYN_NO_EXPR,
                       .local_id = hidden, .target_loop_id = UINT32_MAX, .span = span};
    uint32_t local_id = text_stmt(ir, local);
    if (text_case_patterns(a, &a->statements[i]) > DYN_TEXT_CASE_CHAIN_PATTERNS) {
      uint32_t outer = text_case_tree(a, ir, original, local_id);
      if (outer == UINT32_MAX) return false;
      ir->statements[i] = ir->statements[outer];
      continue;
    }
    DynIrCaseArm *arms = &ir->case_arms[original->case_arm_start];
    uint32_t arm_count = original->case_arm_count, wildcard = UINT32_MAX;
    for (uint32_t j = 0; j < arm_count; ++j)
      if (arms[j].wildcard) wildcard = j;
    /* Build the chain from the last arm back: each if's else is the next. */
    uint32_t else_start = wildcard == UINT32_MAX ? 0 : arms[wildcard].body_start;
    uint32_t else_count = wildcard == UINT32_MAX ? 0 : arms[wildcard].body_count;
    uint32_t chain = UINT32_MAX;
    for (uint32_t j = arm_count; j-- > 0;) {
      if (arms[j].wildcard) continue;
      DynExprId any = DYN_NO_EXPR;
      /* IR arms share the AST's pattern indexes; lowering moved `_` last. */
      for (uint32_t k = 0; k < arms[j].pattern_count; ++k) {
        const DynAstString *text = text_pattern(a, &a->patterns[arms[j].pattern_start + k]);
        if (!text) return false;
        DynExprId length = text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_LEN, .type = DYN_TYPE_USIZE, .left = text_name(ir, subject, hidden, span),
                                                     .right = DYN_NO_EXPR, .span = span});
        DynExprId count = text_int(ir, DYN_TYPE_USIZE, text->length, span);
        DynExprId match = text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_BINARY, .type = DYN_TYPE_BOOL, .op = DYN_OP_EQ, .left = length, .right = count, .span = span});
        for (size_t b = 0; b < text->length; ++b)
          match = text_and(ir, match, text_byte_equal(ir, subject, hidden, b, (uint8_t)text->data[b], span), span);
        any = any == DYN_NO_EXPR ? match
            : text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_BINARY, .type = DYN_TYPE_BOOL, .op = DYN_OP_LOGICAL_OR, .left = any, .right = match, .span = span});
      }
      DynIrStmt test = text_if(any, span);
      test.body_start = arms[j].body_start;
      test.body_count = arms[j].body_count;
      test.else_start = else_start;
      test.else_count = else_count;
      chain = text_stmt(ir, test);
      else_start = (uint32_t)ir->child_count;
      else_count = 1;
      ir->children[ir->child_count++] = chain;
    }
    if (chain == UINT32_MAX) {
      /* Only `_`: run its body unconditionally. */
      DynExprId yes = text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true, .span = span});
      DynIrStmt always = text_if(yes, span);
      always.body_start = else_start;
      always.body_count = else_count;
      chain = text_stmt(ir, always);
    } else --ir->child_count; /* The first if goes in the outer body instead. */
    DynExprId yes = text_expr(ir, (DynIrExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = true, .span = span});
    DynIrStmt outer = text_if(yes, span);
    outer.body_start = (uint32_t)ir->child_count;
    outer.body_count = 2;
    ir->children[ir->child_count++] = local_id;
    ir->children[ir->child_count++] = chain;
    ir->statements[i] = outer;
  }
  return true;
}
static bool lower_ir(const DynAstProgram *a, const DynSource *source, DynIrProgram *ir, bool proofs) {
  memset(ir, 0, sizeof(*ir));
  size_t extra = 0;
  for (size_t i = 0; i < a->statement_count; ++i)
    if (a->statements[i].assignment_op != DYN_OP_NONE) extra += a->statements[i].target == DYN_NO_EXPR ? 2 : 1;
  TextCaseSpace text = text_case_space(a);
  extra += text.expressions;
  ir->expression_count = a->expression_count;
  ir->expression_capacity = a->expression_count + extra;
  ir->item_count = a->item_count;
  ir->field_count = a->field_count;
  ir->struct_count = a->struct_count;
  ir->enum_count = a->enum_count;
  ir->variant_count = a->variant_count;
  ir->param_count = a->param_count;
  ir->string_count = a->string_count;
  ir->function_count = a->function_count;
  ir->global_count = a->global_count;
  ir->global_init_count = a->global_init_count;
  ir->pointer_count = a->pointer_count;
  ir->array_count = a->array_count;
  ir->slice_count = a->slice_count;
  ir->fn_type_count = a->fn_type_count;
  ir->fn_type_param_count = a->fn_type_param_count;
  ir->statement_count = a->statement_count;
  ir->pattern_count = a->pattern_count;
  ir->case_arm_count = a->case_arm_count;
  ir->child_count = a->child_count;
  ir->local_count = a->local_count;
  if (!allocate((void **)&ir->expressions, ir->expression_capacity, sizeof(*ir->expressions)) ||
      !allocate((void **)&ir->items, ir->item_count, sizeof(*ir->items)) || !allocate((void **)&ir->fields, ir->field_count, sizeof(*ir->fields)) ||
      !allocate((void **)&ir->structs, ir->struct_count, sizeof(*ir->structs)) || !allocate((void **)&ir->enums, ir->enum_count, sizeof(*ir->enums)) ||
      !allocate((void **)&ir->variants, ir->variant_count, sizeof(*ir->variants)) || !allocate((void **)&ir->params, ir->param_count, sizeof(*ir->params)) ||
      !allocate((void **)&ir->functions, ir->function_count, sizeof(*ir->functions)) || !allocate((void **)&ir->globals, ir->global_count, sizeof(*ir->globals)) ||
      !allocate((void **)&ir->global_init_order, ir->global_init_count, sizeof(*ir->global_init_order)) || !allocate((void **)&ir->pointers, ir->pointer_count, sizeof(*ir->pointers)) ||
      !allocate((void **)&ir->arrays, ir->array_count, sizeof(*ir->arrays)) || !allocate((void **)&ir->slices, ir->slice_count, sizeof(*ir->slices)) ||
      !allocate((void **)&ir->fn_types, ir->fn_type_count, sizeof(*ir->fn_types)) || !allocate((void **)&ir->fn_type_params, ir->fn_type_param_count, sizeof(*ir->fn_type_params)) ||
      !allocate((void **)&ir->strings, ir->string_count, sizeof(*ir->strings)) || !allocate((void **)&ir->statements, ir->statement_count + text.statements, sizeof(*ir->statements)) ||
      !allocate((void **)&ir->patterns, ir->pattern_count + text.patterns, sizeof(*ir->patterns)) || !allocate((void **)&ir->case_arms, ir->case_arm_count + text.arms, sizeof(*ir->case_arms)) ||
      !allocate((void **)&ir->children, ir->child_count + text.children, sizeof(*ir->children)) || !allocate((void **)&ir->locals, ir->local_count, sizeof(*ir->locals))) {
    dyn_ir_free(ir);
    return false;
  }
  /* One pool holds every declaration and local name. */
  size_t name_bytes = 1;
  for (size_t i = 0; i < a->field_count; ++i) name_bytes += span_bytes(a->fields[i].name);
  for (size_t i = 0; i < a->struct_count; ++i)
    name_bytes += a->structs[i].template_of ? IR_INSTANCE_NAME : span_bytes(a->structs[i].name);
  for (size_t i = 0; i < a->enum_count; ++i)
    name_bytes += (a->enums[i].template_of || a->enums[i].is_fallible || a->enums[i].is_error_union)
                      ? IR_INSTANCE_NAME : span_bytes(a->enums[i].name);
  for (size_t i = 0; i < a->variant_count; ++i) name_bytes += span_bytes(a->variants[i].name);
  for (size_t i = 0; i < a->param_count; ++i) name_bytes += span_bytes(a->params[i].name);
  for (size_t i = 0; i < a->local_count; ++i) name_bytes += span_bytes(a->locals[i].name);
  ir->names = malloc(name_bytes);
  if (!ir->names) {
    dyn_ir_free(ir);
    return false;
  }
  char *cursor = ir->names;
  for (size_t i = 0; i < a->expression_count; ++i) {
    ir->expressions[i] = (DynIrExpr){
        .kind = a->expressions[i].kind,             .type = lower_type(a, a->expressions[i].type),
        .op = a->expressions[i].op,                 .left = a->expressions[i].left,
        .right = a->expressions[i].right,           .boolean = a->expressions[i].boolean,
        .item_start = a->expressions[i].item_start, .item_count = a->expressions[i].item_count,
        .span = a->expressions[i].span,             .wrap = a->expressions[i].wrap};
    if (a->expressions[i].kind == DYN_EXPR_FLOAT)
      ir->expressions[i].floating = a->expressions[i].floating;
    else
      ir->expressions[i].integer = a->expressions[i].integer;
  }
  /* Runtime integer arithmetic wraps. Sema has already rejected constant
     overflow. Division and shift counts have their own rules. */
  for (size_t i = 0; i < ir->expression_count; ++i) {
    DynIrExpr *e = &ir->expressions[i];
    if ((e->kind == DYN_EXPR_BINARY && dyn_op_wraps(e->op)) ||
        (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NEG))
      e->wrap = e->wrap || ir_wraps(source, e->span);
  }
  for (size_t i = 0; i < ir->expression_count; ++i)
    if (ir->expressions[i].type == DYN_TYPE_INFER) {
      ir->expressions[i].kind = DYN_EXPR_NIL;
      ir->expressions[i].type = DYN_TYPE_VOID;
      ir->expressions[i].left = ir->expressions[i].right = DYN_NO_EXPR;
    }
  for (size_t i = 0; i < a->item_count; ++i) ir->items[i] = (DynIrItem){a->items[i].expression, a->items[i].field_index};
  for (size_t i = 0; i < a->field_count; ++i) {
    ir->fields[i] = (DynIrField){.name = copy_span(a->fields[i].name, source, &cursor), .type = lower_type(a, a->fields[i].type)};
  }
  for (size_t i = 0; i < a->struct_count; ++i) {
    ir->structs[i] =
        (DynIrStruct){.name = a->structs[i].template_of ? copy_instance_name(a, DYN_TYPE_STRUCT_BASE + (DynType)i, source, &cursor)
                                                        : copy_span(a->structs[i].name, source, &cursor),
                      .span = a->structs[i].span,
                      .packed = a->structs[i].packed,
                      .is_public = a->structs[i].is_public,
                      .module_owner = a->structs[i].module_owner,
                      .field_start = a->structs[i].field_start,
                      .field_count = a->structs[i].field_count,
                      .size = a->structs[i].size,
                      .alignment = a->structs[i].alignment};
  }
  for (size_t i = 0; i < a->enum_count; ++i) {
    ir->enums[i] =
        (DynIrEnum){.name = (a->enums[i].template_of || a->enums[i].is_fallible || a->enums[i].is_error_union)
                                ? copy_instance_name(a, DYN_TYPE_ENUM_BASE + (DynType)i, source, &cursor)
                                : copy_span(a->enums[i].name, source, &cursor),
                    .span = a->enums[i].span,
                    .tag_type = a->enums[i].tag_type,
                    .variant_start = a->enums[i].variant_start,
                    .variant_count = a->enums[i].variant_count,
                    .size = a->enums[i].size,
                    .alignment = a->enums[i].alignment,
                    .payload_size = a->enums[i].payload_size,
                    .payload_alignment = a->enums[i].payload_alignment,
                    .has_payload = a->enums[i].has_payload,
                    .is_public = a->enums[i].is_public,
                    .module_owner = a->enums[i].module_owner};
  }
  for (size_t i = 0; i < a->variant_count; ++i) {
    ir->variants[i] = (DynIrVariant){ .name = copy_span(a->variants[i].name, source, &cursor), .payload_type = lower_type(a, a->variants[i].payload_type), .tag = a->variants[i].tag};
  }
  for (size_t i = 0; i < a->param_count; ++i) {
    ir->params[i] = (DynIrParam){.name = copy_span(a->params[i].name, source, &cursor), .type = lower_type(a, a->params[i].type), .local_id = a->params[i].local_id};
  }
  /* Function locations share line tables instead of rescanning every prefix.
     The index stays with the program for later passes. If indexing runs out
     of memory, lookup retains its unindexed fallback. */
  (void)dyn_location_build(&ir->locations, source);
  DynLocationIndex locations = ir->locations;
  for (size_t i = 0; i < a->function_count; ++i) {
    size_t n = a->functions[i].name.end_byte - a->functions[i].name.start_byte;
    /* An instance is the generic's name plus its type arguments, so it reads
       well in symbols and traces and stays stable when other code changes. */
    char suffix[1024] = "";
    if (a->functions[i].is_instance) {
      const DynAstInstance *instance = &a->instances[a->functions[i].instance];
      uint32_t count = a->generics[instance->generic].type_param_count;
      size_t used = 0;
      for (uint32_t k = 0; k < count && used + 1 < sizeof(suffix); ++k) {
        char type[512];
        dyn_type_format_qualified((DynAstProgram *)a, instance->args[k], source, type, sizeof(type));
        used += instance_type_suffix(type, suffix + used, sizeof(suffix) - used);
      }
    }
    size_t suffix_length = strlen(suffix);
    ir->functions[i].name = malloc(n + suffix_length + 20);
    if (!ir->functions[i].name) {
      dyn_ir_free(ir);
      return false;
    }
    memcpy(ir->functions[i].name, source->text + a->functions[i].name.start_byte, n);
    memcpy(ir->functions[i].name + n, suffix, suffix_length + 1);
    /* Two instances whose arguments spell alike (it should not happen) keep
       distinct names through their argument hash. */
    for (size_t k = 0; a->functions[i].is_instance && k < i; ++k)
      if (ir->functions[k].instance && !strcmp(ir->functions[k].name, ir->functions[i].name)) {
        snprintf(ir->functions[i].name + n + suffix_length, 20, "#%016llx",
                 (unsigned long long)a->instances[a->functions[i].instance].hash);
        break;
      }
    ir->functions[i].generic = a->functions[i].is_generic;
    ir->functions[i].instance = a->functions[i].is_instance;
    size_t link_length = a->functions[i].link_name.end_byte - a->functions[i].link_name.start_byte;
    ir->functions[i].link_name = malloc(link_length + 1);
    if (!ir->functions[i].link_name) {
      dyn_ir_free(ir);
      return false;
    }
    memcpy(ir->functions[i].link_name, source->text + a->functions[i].link_name.start_byte, link_length);
    ir->functions[i].link_name[link_length] = 0;
    ir->functions[i].return_type = a->functions[i].return_type;
    ir->functions[i].param_start = a->functions[i].param_start;
    ir->functions[i].param_count = a->functions[i].param_count;
    ir->functions[i].body_start = a->functions[i].body_start;
    ir->functions[i].body_count = a->functions[i].body_count;
    ir->functions[i].local_start = a->functions[i].local_start;
    ir->functions[i].local_count = a->functions[i].local_count;
    ir->functions[i].variadic_local_id = a->functions[i].variadic_local_id;
    ir->functions[i].source_offset = a->functions[i].name.start_byte;
    const char *source_path;
    unsigned source_column;
    dyn_location_get(&locations, source, ir->functions[i].source_offset, &source_path, &ir->functions[i].source_line, &source_column);
    ir->functions[i].is_main = a->functions[i].is_main;
    ir->functions[i].foreign = a->functions[i].foreign;
    ir->functions[i].variadic = a->functions[i].variadic;
    ir->functions[i].is_public = a->functions[i].is_public;
    ir->functions[i].exported = a->functions[i].exported;
    ir->functions[i].asm_only = a->functions[i].asm_only;
    ir->functions[i].asm_ends = a->functions[i].asm_ends;
    ir->functions[i].asm_kept = a->functions[i].asm_kept;
    ir->functions[i].module_owner = a->functions[i].module_owner;
    ir->functions[i].variadic_type = lower_type(a, a->functions[i].variadic_type);
    ir->functions[i].math_intrinsic = proofs ? math_identity(source, ir, &ir->functions[i]) : DYN_MATH_INTRINSIC_NONE;
    if (!(ir->functions[i].symbol = ir_symbol(ir->functions[i].name, ir->functions[i].link_name,
                                              ir->functions[i].foreign || ir->functions[i].exported))) {
      dyn_ir_free(ir);
      return false;
    }
    const DynOptimization *optimization = source->context.optimization;
    for (size_t k = 0; optimization && !ir->functions[i].foreign && k < optimization->linked_symbol_count; ++k)
      if (!strcmp(optimization->linked_symbols[k], ir->functions[i].symbol)) ir->functions[i].linked = true;
  }
  for (size_t i = 0; i < a->global_count; ++i) {
    size_t n = a->globals[i].name.end_byte - a->globals[i].name.start_byte;
    ir->globals[i].name = malloc(n + 1);
    if (!ir->globals[i].name) {
      dyn_ir_free(ir);
      return false;
    }
    memcpy(ir->globals[i].name, source->text + a->globals[i].name.start_byte, n);
    ir->globals[i].name[n] = 0;
    ir->globals[i].span = a->globals[i].name;
    DynSpan link = a->globals[i].link_name;
    size_t ln = link.end_byte - link.start_byte;
    ir->globals[i].link_name = malloc(ln + 1);
    if (!ir->globals[i].link_name) {
      dyn_ir_free(ir);
      return false;
    }
    memcpy(ir->globals[i].link_name, source->text + link.start_byte, ln);
    ir->globals[i].link_name[ln] = 0;
    ir->globals[i].type = a->globals[i].type;
    ir->globals[i].initializer = a->globals[i].initializer;
    ir->globals[i].is_const = a->globals[i].is_const;
    ir->globals[i].foreign = a->globals[i].foreign;
    ir->globals[i].is_public = a->globals[i].is_public;
    ir->globals[i].module_owner = a->globals[i].module_owner;
    if (!(ir->globals[i].symbol = ir_symbol(ir->globals[i].name, ir->globals[i].link_name, ir->globals[i].foreign))) {
      dyn_ir_free(ir);
      return false;
    }
  }
  if (a->global_init_count) memcpy(ir->global_init_order, a->global_init_order, a->global_init_count * sizeof(*ir->global_init_order));
  for (size_t i = 0; i < a->pointer_count; ++i) ir->pointers[i] = (DynIrPointer){lower_type(a, a->pointers[i].pointee), a->pointers[i].is_const};
  for (size_t i = 0; i < a->array_count; ++i) ir->arrays[i] = (DynIrArray){lower_type(a, a->arrays[i].element), a->arrays[i].length};
  for (size_t i = 0; i < a->slice_count; ++i) ir->slices[i] = (DynIrSlice){lower_type(a, a->slices[i].element), a->slices[i].is_const};
  for (size_t i = 0; i < a->fn_type_count; ++i) ir->fn_types[i] = (DynIrFnType){ lower_type(a, a->fn_types[i].return_type), a->fn_types[i].param_start, a->fn_types[i].param_count, a->fn_types[i].variadic};
  for (size_t i = 0; i < a->fn_type_param_count; ++i) ir->fn_type_params[i] = lower_type(a, a->fn_type_params[i]);
  for (size_t i = 0; i < a->string_count; ++i) {
    ir->strings[i].length = a->strings[i].length;
    ir->strings[i].data = malloc(a->strings[i].length);
    if (a->strings[i].length && !ir->strings[i].data) {
      dyn_ir_free(ir);
      return false;
    }
    if (a->strings[i].length) memcpy(ir->strings[i].data, a->strings[i].data, a->strings[i].length);
  }
  for (size_t i = 0; i < a->local_count; ++i) {
    ir->locals[i] = (DynIrLocal){.name = copy_span(a->locals[i].name, source, &cursor), .type = lower_type(a, a->locals[i].type)};
  }
  for (size_t i = 0; i < a->statement_count; ++i) {
    const DynAstStmt *from = &a->statements[i];
    ir->statements[i] = (DynIrStmt){.kind = from->kind, .expression = from->expression, .target = from->target, .assignment_op = from->assignment_op,
                                    .local_id = from->local_id, .body_start = from->body_start, .body_count = from->body_count, .else_start = from->else_start, .else_count = from->else_count,
                                    .loop_id = from->loop_id, .target_loop_id = from->target_loop_id, .case_arm_start = from->case_arm_start, .case_arm_count = from->case_arm_count,
                                    .defer_block = from->defer_block, .for_pointer = from->for_pointer, .for_range = from->for_range, .for_inclusive = from->for_inclusive, .for_reverse = from->for_reverse, .for_index = from->for_index, .span = from->span};
  }
  for (size_t i = 0; i < a->pattern_count; ++i)
    ir->patterns[i] = (DynIrPattern){a->patterns[i].first_value, a->patterns[i].last_value, lower_type(a, a->patterns[i].type), a->patterns[i].variant, a->patterns[i].is_enum, a->patterns[i].is_signed, a->patterns[i].is_type};
  for (size_t i = 0; i < a->case_arm_count; ++i)
    ir->case_arms[i] = (DynIrCaseArm){
        a->case_arms[i].pattern_start,  a->case_arms[i].pattern_count,
        a->case_arms[i].body_start,     a->case_arms[i].body_count,
        a->case_arms[i].local_id,       a->case_arms[i].wildcard,
        a->case_arms[i].pointer_binding};
  for (size_t i = 0; i < ir->statement_count; ++i)
    if (ir->statements[i].kind == DYN_STMT_CASE) {
      DynIrStmt *st = &ir->statements[i];
      for (uint32_t j = 0; j + 1 < st->case_arm_count; ++j) {
        uint32_t at = st->case_arm_start + j;
        if (ir->case_arms[at].wildcard) {
          DynIrCaseArm tmp = ir->case_arms[at];
          ir->case_arms[at] =
              ir->case_arms[st->case_arm_start + st->case_arm_count - 1];
          ir->case_arms[st->case_arm_start + st->case_arm_count - 1] = tmp;
          break;
        }
      }
    }
  for (size_t i = 0; i < ir->statement_count; ++i) {
    DynIrStmt *st = &ir->statements[i];
    if (st->assignment_op == DYN_OP_NONE || st->target != DYN_NO_EXPR) continue;
    DynExprId left;
    if (st->target != DYN_NO_EXPR) left = st->target;
    else {
      left = (DynExprId)ir->expression_count;
      ir->expressions[ir->expression_count++] = (DynIrExpr){.kind = DYN_EXPR_NAME, .type = ir->locals[st->local_id].type, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .integer = st->local_id, .span = st->span};
    }
    DynType type = ir->expressions[left].type;
    DynExprId binary = (DynExprId)ir->expression_count;
    ir->expressions[ir->expression_count++] = (DynIrExpr){.kind = DYN_EXPR_BINARY, .type = type, .op = st->assignment_op, .wrap = dyn_op_wraps(st->assignment_op) && ir_wraps(source, st->span), .left = left, .right = st->expression, .span = st->span};
    st->expression = binary;
    st->assignment_op = DYN_OP_NONE;
  }
  for (size_t i = 0; i < ir->function_count; ++i) ir->functions[i].return_type = lower_type(a, ir->functions[i].return_type);
  for (size_t i = 0; i < ir->global_count; ++i) ir->globals[i].type = lower_type(a, ir->globals[i].type);
  for (size_t i = 0; i < ir->enum_count; ++i) ir->enums[i].tag_type = lower_type(a, ir->enums[i].tag_type);
  if (a->child_count) memcpy(ir->children, a->children, a->child_count * sizeof(*ir->children));
  if (text.statements && !lower_text_cases(a, ir)) {
    dyn_ir_free(ir);
    return false;
  }
  if (proofs) prove_unsigned_ranges(ir, dyn_target_pointer_bytes(dyn_context_target(&source->context)));
  for (size_t i = 0; i < ir->function_count; ++i) {
    if ((size_t)ir->functions[i].body_start + ir->functions[i].body_count > ir->child_count) {
      dyn_ir_free(ir);
      return false;
    }
  }
  if (!validate_ir(ir)) {
    dyn_ir_free(ir);
    return false;
  }
  return true;
}

#include "ir_reachability.inc"

bool dyn_ir_lower(const DynAstProgram *a, const DynSource *source, DynIrProgram *ir) {
  return lower_ir(a, source, ir, true);
}

bool dyn_ir_lower_structural(const DynAstProgram *a, const DynSource *source, DynIrProgram *ir) {
  return lower_ir(a, source, ir, false);
}

bool dyn_ir_prune_functions(DynIrProgram *ir) {
  Reachability p = {.ir = ir};
  p.live = calloc(ir->function_count ? ir->function_count : 1, sizeof(*p.live));
  p.expressions = calloc(ir->expression_count ? ir->expression_count : 1, 1);
  p.statements = calloc(ir->statement_count ? ir->statement_count : 1, 1);
  p.queue = calloc(ir->function_count ? ir->function_count : 1, sizeof(*p.queue));
  bool ok = p.live && reachable_collect(&p, false, false);
  free(p.queue);
  if (!ok) {
    free(p.live); free(p.expressions); free(p.statements);
    return false;
  }
  free(ir->live.functions); free(ir->live.expressions); free(ir->live.statements);
  ir->live = (DynIrLiveness){p.live, p.expressions, p.statements};
  return true;
}

void dyn_ir_free(DynIrProgram *ir) {
  dyn_location_free(&ir->locations);
  free(ir->live.functions);
  free(ir->live.expressions);
  free(ir->live.statements);
  free(ir->unstable_locals);
  free(ir->local_statements);
  for (size_t i = 0; ir->strings && i < ir->string_count; ++i) free(ir->strings[i].data);
  for (size_t i = 0; ir->functions && i < ir->function_count; ++i) free(ir->functions[i].name);
  for (size_t i = 0; ir->functions && i < ir->function_count; ++i) free(ir->functions[i].symbol);
  for (size_t i = 0; ir->globals && i < ir->global_count; ++i) free(ir->globals[i].symbol);
  for (size_t i = 0; ir->functions && i < ir->function_count; ++i) free(ir->functions[i].link_name);
  for (size_t i = 0; ir->globals && i < ir->global_count; ++i) free(ir->globals[i].name);
  for (size_t i = 0; ir->globals && i < ir->global_count; ++i) free(ir->globals[i].link_name);
  free(ir->names);
  free(ir->expressions);
  free(ir->items);
  free(ir->fields);
  free(ir->structs);
  free(ir->enums);
  free(ir->variants);
  free(ir->params);
  free(ir->functions);
  free(ir->globals);
  free(ir->global_init_order);
  free(ir->statements);
  free(ir->patterns);
  free(ir->case_arms);
  free(ir->children);
  free(ir->strings);
  free(ir->pointers);
  free(ir->arrays);
  free(ir->slices);
  free(ir->fn_types);
  free(ir->fn_type_params);
  free(ir->locals);
  memset(ir, 0, sizeof(*ir));
}
