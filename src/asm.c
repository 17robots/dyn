/* The built-in assembler (see asm.h). The generic part splits lines into a
   mnemonic and operands, parses holes, numbers, local labels and memory
   operands, matches each instruction against its architecture's table and
   lays out local labels; asm_x86.inc, asm_a64.inc, asm_rv.inc and
   asm_t32.inc hold the tables, register names, operand matching, encoders
   and decoders. */
#include "asm.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const char *text;
  size_t length, at;
} Cursor;

static bool fail(AsmBlock *b, uint32_t line, const char *format, ...) {
  if (b->error[0]) return false;
  va_list ap;
  va_start(ap, format);
  vsnprintf(b->error, sizeof(b->error), format, ap);
  va_end(ap);
  b->error_line = line;
  return false;
}
static bool emit_byte(AsmOutput *o, unsigned value) {
  if (o->count == o->capacity) {
    size_t capacity = o->capacity ? o->capacity * 2 : 256;
    unsigned char *bytes;
    if (o->borrowed) {
      bytes = malloc(capacity);
      if (!bytes) return !(o->failed = true);
      if (o->count) memcpy(bytes, o->bytes, o->count);
      o->borrowed = false;
    } else {
      bytes = realloc(o->bytes, capacity);
      if (!bytes) return !(o->failed = true);
    }
    o->bytes = bytes;
    o->capacity = capacity;
  }
  o->bytes[o->count++] = (unsigned char)value;
  return true;
}
static void emit16(AsmOutput *o, uint32_t value) {
  emit_byte(o, value & 255);
  emit_byte(o, (value >> 8) & 255);
}
static void emit32(AsmOutput *o, uint32_t value) {
  for (unsigned i = 0; i < 4; ++i) emit_byte(o, (value >> (8 * i)) & 255);
}
static bool fixup(AsmOutput *o, uint32_t offset, uint8_t kind, const char *symbol, int64_t addend) {
  if (o->fixup_count == o->fixup_capacity) {
    size_t capacity = o->fixup_capacity ? o->fixup_capacity * 2 : 8;
    AsmFixup *items = realloc(o->fixups, capacity * sizeof(*items));
    if (!items) return !(o->failed = true);
    o->fixups = items;
    o->fixup_capacity = capacity;
  }
  AsmFixup *f = &o->fixups[o->fixup_count++];
  memset(f, 0, sizeof(*f));
  f->offset = offset;
  f->kind = kind;
  f->addend = addend;
  snprintf(f->symbol, sizeof(f->symbol), "%s", symbol);
  return true;
}
void asm_output_free(AsmOutput *o) {
  if (!o->borrowed) free(o->bytes);
  free(o->fixups);
  memset(o, 0, sizeof(*o));
}
void asm_block_free(AsmBlock *b) {
  free(b->instructions);
  b->instructions = NULL;
  b->count = b->capacity = 0;
}

/* Lowercases a word into out; returns its length. */
static size_t lower_word(const char *text, size_t length, char *out, size_t capacity) {
  size_t n = length < capacity - 1 ? length : capacity - 1;
  for (size_t i = 0; i < n; ++i) out[i] = (char)tolower((unsigned char)text[i]);
  out[n] = 0;
  return n;
}
static bool word_is(const char *text, size_t length, const char *word) {
  size_t n = strlen(word);
  if (n != length) return false;
  for (size_t i = 0; i < n; ++i)
    if (tolower((unsigned char)text[i]) != word[i]) return false;
  return true;
}
static void trim(const char **text, size_t *length) {
  while (*length && isspace((unsigned char)**text)) { ++*text; --*length; }
  while (*length && isspace((unsigned char)(*text)[*length - 1])) --*length;
}
/* An integer literal: decimal, 0x hex, 0b binary, optional sign; true when
   the whole text is one. */
static bool parse_integer(const char *text, size_t length, int64_t *value) {
  trim(&text, &length);
  if (!length) return false;
  bool negative = false;
  if (*text == '-' || *text == '+') {
    negative = *text == '-';
    ++text;
    --length;
    trim(&text, &length);
  }
  if (!length) return false;
  unsigned base = 10;
  if (length > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) { base = 16; text += 2; length -= 2; }
  else if (length > 2 && text[0] == '0' && (text[1] == 'b' || text[1] == 'B')) { base = 2; text += 2; length -= 2; }
  uint64_t n = 0;
  bool any = false;
  for (size_t i = 0; i < length; ++i) {
    char c = (char)tolower((unsigned char)text[i]);
    if (c == '_') continue;
    unsigned digit = c >= '0' && c <= '9' ? (unsigned)(c - '0') : c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) : 99;
    if (digit >= base) return false;
    if (n > (UINT64_MAX - digit) / base) return false;
    n = n * base + digit;
    any = true;
  }
  if (!any) return false;
  *value = negative ? (int64_t)(0 - n) : (int64_t)n;
  return true;
}
/* A GNU local label reference: 1f, 23b. */
static bool parse_local_label(const char *text, size_t length, int32_t *label, char *direction) {
  trim(&text, &length);
  if (length < 2) return false;
  char d = (char)tolower((unsigned char)text[length - 1]);
  if (d != 'f' && d != 'b') return false;
  int32_t n = 0;
  for (size_t i = 0; i + 1 < length; ++i) {
    if (!isdigit((unsigned char)text[i])) return false;
    n = n * 10 + (text[i] - '0');
    if (n > 1000000) return false;
  }
  *label = n;
  *direction = d;
  return true;
}
static bool symbol_char(char c, bool first) {
  return isalpha((unsigned char)c) || c == '_' || c == '.' || c == '$' || (!first && isdigit((unsigned char)c));
}
/* A symbol: an identifier with dots, or a quoted name ("heap.io.println"). */
static bool parse_symbol(const char *text, size_t length, char *out, size_t capacity, int64_t *addend) {
  trim(&text, &length);
  *addend = 0;
  if (!length) return false;
  size_t end = 0;
  if (text[0] == '"') {
    end = 1;
    while (end < length && text[end] != '"') ++end;
    if (end >= length || end - 1 >= capacity) return false;
    memcpy(out, text + 1, end - 1);
    out[end - 1] = 0;
    ++end;
  } else {
    if (!symbol_char(text[0], true)) return false;
    while (end < length && symbol_char(text[end], end == 0)) ++end;
    if (end >= capacity) return false;
    memcpy(out, text, end);
    out[end] = 0;
  }
  if (end == length) return true;
  const char *rest = text + end;
  size_t rest_length = length - end;
  trim(&rest, &rest_length);
  return (rest[0] == '+' || rest[0] == '-') && parse_integer(rest, rest_length, addend);
}

/* Splits operands at top-level commas (not inside [], () or quotes). */
static size_t split_operands(const char *text, size_t length, const char **starts, size_t *lengths, size_t max) {
  size_t count = 0, depth = 0, begin = 0;
  bool quoted = false;
  for (size_t i = 0; i <= length; ++i) {
    char c = i < length ? text[i] : ',';
    if (c == '"') quoted = !quoted;
    if (quoted) continue;
    if (c == '[' || c == '(' || c == '{') ++depth;
    else if ((c == ']' || c == ')' || c == '}') && depth) --depth;
    else if (c == ',' && !depth) {
      if (count == max) return max + 1;
      const char *s = text + begin;
      size_t n = i - begin;
      trim(&s, &n);
      starts[count] = s;
      lengths[count] = n;
      ++count;
      begin = i + 1;
    }
  }
  if (count == 1 && !lengths[0]) return 0;
  return count;
}

typedef struct ArchOps {
  bool (*operand)(AsmBlock *, uint32_t line, const char *text, size_t length, AsmOperand *out, int *next_hole);
  bool (*match)(const AsmEntry *, AsmInstruction *, const AsmHoleInfo *, size_t, AsmHoleUse *);
  /* Size of the instruction when its local branch reaches `distance`
     bytes; fixed-size architectures ignore it. */
  size_t (*size)(const AsmInstruction *, const AsmHoleValue *, int64_t distance, bool known);
  bool (*encode)(const AsmInstruction *, const AsmHoleValue *, int64_t label_offset, bool label_known, AsmOutput *,
                 char *error, size_t capacity);
  const AsmEntry *table;
  size_t table_size;
  const char comment;
  int stack_pointer;
} ArchOps;

/* Shared operand pieces the architectures use. */
static bool parse_hole(const char *text, size_t length, int *next_hole, int16_t *hole) {
  trim(&text, &length);
  if (length != 2 || text[0] != '{' || text[1] != '}') return false;
  *hole = (int16_t)(*next_hole)++;
  return true;
}

typedef struct {
  /* A .S file's label of the current section: its number and direction. */
  bool (*find)(void *context, const char *name, int32_t *number, char *direction);
  void *context;
} AsmFileLabels;

#include "asm_rv.inc"
#include "asm_a64.inc"
#include "asm_x86.inc"
#include "asm_t32.inc"

static const ArchOps *ops_for(AsmArch arch) {
  switch (arch) {
  case ASM_RISCV64: return &rv64_ops;
  case ASM_RISCV32: return &rv32_ops;
  case ASM_AARCH64: return &a64_ops;
  case ASM_X86_64: return &x86_ops;
  case ASM_THUMB: return &t32_ops;
  default: return NULL;
  }
}
AsmArch asm_arch_for(const char *arch) {
  if (!arch) return ASM_ARCH_COUNT;
  if (!strcmp(arch, "x86_64")) return ASM_X86_64;
  if (!strcmp(arch, "aarch64")) return ASM_AARCH64;
  if (!strcmp(arch, "riscv64")) return ASM_RISCV64;
  if (!strcmp(arch, "riscv32")) return ASM_RISCV32;
  if (!strcmp(arch, "thumbv7em")) return ASM_THUMB;
  return ASM_ARCH_COUNT;
}
AsmKernel asm_kernel_for(const char *kernel) {
  if (kernel && !strcmp(kernel, "linux")) return ASM_KERNEL_LINUX;
  if (kernel && !strcmp(kernel, "darwin")) return ASM_KERNEL_DARWIN;
  if (kernel && !strcmp(kernel, "windows")) return ASM_KERNEL_WINDOWS;
  return ASM_KERNEL_NONE;
}
uint64_t asm_kernel_writes(const AsmBlock *b, AsmKernel kernel) {
  if (kernel == ASM_KERNEL_LINUX) return 0;
  const char *call = b->arch == ASM_X86_64 ? "syscall" : b->arch == ASM_AARCH64 ? "svc" :
                     b->arch == ASM_RISCV64 || b->arch == ASM_RISCV32 ? "ecall" : NULL;
  bool calls = false;
  for (size_t i = 0; call && !calls && i < b->count; ++i)
    calls = b->instructions[i].entry && !strcmp(b->instructions[i].entry->mnemonic, call);
  if (!calls) return 0;
  switch (b->arch) {
  case ASM_X86_64:
    /* rdx; Windows: rdx and r8-r10 too. */
    return kernel == ASM_KERNEL_WINDOWS ? UINT64_C(0x704) : UINT64_C(0x4);
  case ASM_AARCH64:
    /* x1; Windows: x1-x17. */
    return kernel == ASM_KERNEL_WINDOWS ? UINT64_C(0x3fffe) : UINT64_C(0x2);
  default:
    /* a1 (SBI's value); no other kernel is a target. */
    return UINT64_C(0x800);
  }
}
const char *asm_arch_name(AsmArch arch) {
  static const char *names[] = {"x86_64", "aarch64", "riscv64", "riscv32", "thumbv7em"};
  return arch < ASM_ARCH_COUNT ? names[arch] : "unknown";
}
size_t asm_table_size(AsmArch arch) {
  const ArchOps *o = ops_for(arch);
  return o ? o->table_size : 0;
}
const AsmEntry *asm_table_entry(AsmArch arch, size_t index) {
  const ArchOps *o = ops_for(arch);
  return o && index < o->table_size ? &o->table[index] : NULL;
}
int asm_stack_pointer(AsmArch arch) {
  const ArchOps *o = ops_for(arch);
  return o ? o->stack_pointer : -1;
}
static bool table_has(const ArchOps *o, const char *mnemonic) {
  for (size_t i = 0; i < o->table_size; ++i)
    if (!strcmp(o->table[i].mnemonic, mnemonic)) return true;
  return false;
}
AsmArch asm_mnemonic_arch(const char *mnemonic, AsmArch except) {
  for (int a = 0; a < ASM_ARCH_COUNT; ++a) {
    if ((AsmArch)a == except) continue;
    if (except == ASM_RISCV64 && a == ASM_RISCV32) continue;
    if (except == ASM_RISCV32 && a == ASM_RISCV64) continue;
    if (table_has(ops_for((AsmArch)a), mnemonic)) return (AsmArch)a;
  }
  return ASM_ARCH_COUNT;
}

static bool add_instruction(AsmBlock *b, AsmInstruction *in) {
  if (b->count == b->capacity) {
    size_t capacity = b->capacity ? b->capacity * 2 : 16;
    AsmInstruction *items = realloc(b->instructions, capacity * sizeof(*items));
    if (!items) return false;
    b->instructions = items;
    b->capacity = capacity;
  }
  b->instructions[b->count++] = *in;
  return true;
}
/* Local labels in a block are kept as zero-operand pseudo instructions
   whose entry is NULL and whose operands[0].label is the number. */
static bool add_label(AsmBlock *b, int32_t number, uint32_t line) {
  AsmInstruction label;
  memset(&label, 0, sizeof(label));
  label.operands[0].kind = ASM_OPERAND_LABEL;
  label.operands[0].label = number;
  label.line = line;
  return add_instruction(b, &label);
}

static void merge_use(AsmHoleUse *into, const AsmHoleUse *use) {
  into->access |= use->access;
  if (use->as) into->as = use->as;
  if (use->width) into->width = use->width;
  if (use->fixed >= 0) into->fixed = use->fixed;
  if (use->cls) into->cls = use->cls;
}

/* System instructions order memory like a barrier even where they read or
   write none: masking interrupts (cli, cpsid, csrrci mstatus), control and
   system registers (mov cr3, csrw satp, msr), port I/O, waits and traps. A
   critical section between two of them keeps its loads and stores inside. */
static bool asm_system(const AsmInstruction *in) {
  static const char *const names[] = {
    "cli", "sti", "hlt", "in", "out", "rdmsr", "wrmsr", "ltr", "swapgs", "int3", "wfi", "wfe", "sev", "cpsid", "cpsie",
    "isb", "dsb", "dmb", "svc", "hvc", "smc", "ecall", "ebreak", "brk", "bkpt"};
  static const char *const prefixes[] = {"csr", "msr", "mrs", "tlbi", "sfence", "eret", "sret", "mret", "iret"};
  const char *mnemonic = in->entry->mnemonic;
  for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i)
    if (!strcmp(mnemonic, names[i])) return true;
  for (size_t i = 0; i < sizeof(prefixes) / sizeof(*prefixes); ++i)
    if (!strncmp(mnemonic, prefixes[i], strlen(prefixes[i]))) return true;
  for (size_t k = 0; k < in->count; ++k)
    if (in->operands[k].cls == ASM_CLASS_CONTROL || in->operands[k].cls == ASM_CLASS_SYSTEM) return true;
  return false;
}
/* A label pseudo instruction with this number (labels, data and alignment
   are kept as instructions whose entry is NULL). */
static bool is_label(const AsmInstruction *in, int32_t number) {
  return !in->entry && in->operands[0].kind == ASM_OPERAND_LABEL && in->operands[0].label == number;
}
/* The label an instruction's operand refers to, searched from index i. */
static int64_t label_target(const AsmBlock *b, size_t i, const AsmOperand *op) {
  if (op->direction == 'b') {
    for (size_t j = i; j-- > 0;)
      if (is_label(&b->instructions[j], op->label)) return (int64_t)j;
  } else {
    for (size_t j = i + 1; j < b->count; ++j)
      if (is_label(&b->instructions[j], op->label)) return (int64_t)j;
  }
  return -1;
}
/* One instruction (with any leading GNU local labels) into the block. In a
   .S file (labels != NULL) a symbol naming a label of the same section
   becomes a label operand when the instruction takes only labels there. */
static bool parse_piece(AsmBlock *b, const ArchOps *o, const char *piece, size_t n, uint32_t line,
                        const AsmHoleInfo *infos, size_t hole_count, int *next_hole, const AsmFileLabels *labels) {
  AsmArch arch = b->arch;
  trim(&piece, &n);
  /* Leading local labels: "1:" */
  for (;;) {
    size_t k = 0;
    while (k < n && isdigit((unsigned char)piece[k])) ++k;
    if (k && k < n && piece[k] == ':') {
      int64_t number;
      parse_integer(piece, k, &number);
      if (!add_label(b, (int32_t)number, line)) return fail(b, line, "out of memory");
      piece += k + 1;
      n -= k + 1;
      trim(&piece, &n);
      continue;
    }
    break;
  }
  if (!n) return true;
  int first_hole = *next_hole;
  size_t m = 0;
  while (m < n && !isspace((unsigned char)piece[m])) ++m;
  char mnemonic[32];
  if (m >= sizeof(mnemonic)) return fail(b, line, "unknown instruction '%.*s'", (int)m, piece);
  if (m && piece[m - 1] == ':') return fail(b, line, "named labels are not allowed here; use a GNU local label (1:, 1b, 1f)");
  lower_word(piece, m, mnemonic, sizeof(mnemonic));
  AsmInstruction in;
  memset(&in, 0, sizeof(in));
  in.line = line;
  in.file = labels != NULL;
  const char *rest = piece + m;
  size_t rest_length = n - m;
  trim(&rest, &rest_length);
  /* x86 lock prefix. */
  if (arch == ASM_X86_64 && !strcmp(mnemonic, "lock")) {
    in.lock = true;
    size_t k = 0;
    while (k < rest_length && !isspace((unsigned char)rest[k])) ++k;
    if (!k || k >= sizeof(mnemonic)) return fail(b, line, "lock needs an instruction");
    lower_word(rest, k, mnemonic, sizeof(mnemonic));
    rest += k;
    rest_length -= k;
    trim(&rest, &rest_length);
  }
  /* Thumb width suffixes: .w asks for the 32-bit encoding, .n is the default choice. */
  size_t ml = strlen(mnemonic);
  if (arch == ASM_THUMB && ml > 2 && (!strcmp(mnemonic + ml - 2, ".w") || !strcmp(mnemonic + ml - 2, ".n"))) {
    in.wide = mnemonic[ml - 1] == 'w';
    mnemonic[ml - 2] = 0;
  }
  if (!table_has(o, mnemonic)) {
    AsmArch other = asm_mnemonic_arch(mnemonic, arch);
    if (other != ASM_ARCH_COUNT)
      return fail(b, line, "%s is a %s instruction; this build targets %s", mnemonic, asm_arch_name(other),
                  asm_arch_name(arch));
    return fail(b, line, "unknown instruction '%s' for %s", mnemonic, asm_arch_name(arch));
  }
  const char *starts[6];
  size_t sizes[6];
  size_t count = split_operands(rest, rest_length, starts, sizes, 6);
  if (count > 6) return fail(b, line, "too many operands for '%s'", mnemonic);
  for (size_t k = 0; k < count; ++k)
    if (!o->operand(b, line, starts[k], sizes[k], &in.operands[k], next_hole)) {
      if (!b->error[0]) fail(b, line, "cannot read operand '%.*s' of '%s'", (int)sizes[k], starts[k], mnemonic);
      return false;
    }
  in.count = (uint8_t)count;
  if (*next_hole > (int)hole_count)
    return fail(b, line, "{} has no operand: %zu operands for at least %d {}", hole_count, *next_hole);
  /* Table lookup: the first entry with this mnemonic whose operands match.
     In a file a symbol naming a label of the same section is tried as that
     label first (a branch resolved here), then as the symbol (a call or an
     address, relocated). */
  AsmHoleUse uses[32];
  AsmInstruction original = in;
  bool converted = false;
  for (size_t k = 0; labels && k < in.count; ++k) {
    AsmOperand *op = &in.operands[k];
    char direction;
    int32_t number;
    if (op->kind != ASM_OPERAND_SYMBOL || op->addend || !labels->find(labels->context, op->symbol, &number, &direction))
      continue;
    op->kind = ASM_OPERAND_LABEL;
    op->label = number;
    op->direction = direction;
    converted = true;
  }
  /* A constant is an immediate where the instruction has such a form
     (`mov rax, {}` is one instruction, not a register loaded and moved);
     else it goes into a register of its own type's width (`mul {}` with a
     u64 constant is the 64-bit mul, not the first form in the table,
     `mul r8`); else into any register the instruction takes. */
  AsmHoleInfo modes[2][32];
  bool constants = false;
  for (size_t h = 0; h < hole_count && h < 32; ++h) {
    modes[0][h] = modes[1][h] = infos[h];
    if (infos[h].kind != ASM_HOLE_CONSTANT) continue;
    modes[0][h].constant = ASM_CONSTANT_IMMEDIATE;
    modes[1][h].constant = infos[h].width ? ASM_CONSTANT_EXACT : 0;
    constants = true;
  }
  for (int attempt = constants ? 0 : 2; attempt < 6 && !in.entry; ++attempt) {
    if (attempt == 3) {
      if (!converted) break;
      in = original;
    }
    if (attempt % 3 < 2 && !constants) continue;
    const AsmHoleInfo *tried = attempt % 3 == 2 ? infos : modes[attempt % 3];
    for (size_t e = 0; e < o->table_size && !in.entry; ++e) {
      if (strcmp(o->table[e].mnemonic, mnemonic)) continue;
      for (size_t h = 0; h < hole_count; ++h) {
        memset(&uses[h], 0, sizeof(uses[h]));
        uses[h].fixed = -1;
      }
      AsmInstruction trial = in;
      if (o->match(&o->table[e], &trial, tried, hole_count, uses)) {
        in = trial;
        in.entry = &o->table[e];
        for (size_t h = 0; h < hole_count; ++h) merge_use(&b->holes[h], &uses[h]);
      }
    }
  }
  if (!in.entry) {
    /* Say why when a hole's width is what does not fit. */
    for (size_t e = 0; e < o->table_size; ++e) {
      if (strcmp(o->table[e].mnemonic, mnemonic)) continue;
      for (size_t h = 0; h < hole_count; ++h) {
        memset(&uses[h], 0, sizeof(uses[h]));
        uses[h].fixed = -1;
      }
      AsmHoleInfo relaxed[32];
      if (hole_count) memcpy(relaxed, infos, hole_count * sizeof(*infos));
      for (size_t h = 0; h < hole_count; ++h) relaxed[h].width = 0;
      AsmInstruction trial = in;
      if (o->match(&o->table[e], &trial, relaxed, hole_count, uses)) {
        for (size_t k = 0; k < trial.count; ++k) {
          int16_t h = trial.operands[k].kind == ASM_OPERAND_HOLE ? trial.operands[k].hole : -1;
          if (h >= 0 && uses[h].width && infos[h].width && uses[h].width != infos[h].width &&
              infos[h].kind == ASM_HOLE_VALUE) {
            b->error_hole = h;
            b->error_width = uses[h].width;
            snprintf(b->error_mnemonic, sizeof(b->error_mnemonic), "%s", mnemonic);
            return fail(b, line, "%s needs a %u-bit value for operand %zu; it is %u-bit", mnemonic,
                        (unsigned)uses[h].width, k + 1, (unsigned)infos[h].width);
          }
        }
      }
    }
    return fail(b, line, "%s does not take these operands", mnemonic);
  }
  b->reads |= in.entry->reads;
  b->writes |= in.entry->writes;
  b->memory |= in.entry->memory;
  if (asm_system(&in)) b->memory = ASM_MEMORY_READ_WRITE;
  if (in.entry->flow == ASM_FLOW_CALL) b->has_call = true;
  if (in.entry->sets_sp) b->writes_sp = true;
  if (!add_instruction(b, &in)) return fail(b, line, "out of memory");
  for (int h = first_hole; h < *next_hole; ++h) b->holes[h].instruction = (uint32_t)(b->count - 1);
  return true;
}
bool asm_old_value_needed(const AsmBlock *b, uint32_t holes) {
  bool writes = false;
  for (size_t h = 0; h < b->hole_count && h < 32; ++h)
    if (holes >> h & 1 && b->holes[h].access & ASM_ACCESS_WRITE) writes = true;
  /* Walk the instructions from the first; index count is the block's end. */
  size_t n = b->count;
  uint32_t stack_buf[128];
  bool seen_buf[64];
  bool on_heap = n >= 64;
  uint32_t *stack = on_heap ? malloc((n + 1) * 2 * sizeof(*stack)) : stack_buf;
  bool *seen = on_heap ? calloc(n + 1, 1) : seen_buf;
  if (!on_heap) memset(seen_buf, 0, n + 1);
  if (!stack || !seen) {
    if (on_heap) {
      free(stack);
      free(seen);
    }
    return true;
  }
  size_t top = 0;
  bool found = false;
  stack[top++] = 0;
  seen[0] = true;
  while (top && !found) {
    uint32_t at = stack[--top];
    if (at == n) {
      found = writes;
      continue;
    }
    bool reads = false, written = false;
    for (size_t h = 0; h < b->hole_count && h < 32; ++h) {
      if (!(holes >> h & 1) || b->holes[h].instruction != at) continue;
      if (b->holes[h].access & ASM_ACCESS_READ) reads = true;
      if (b->holes[h].access & ASM_ACCESS_WRITE) written = true;
    }
    /* An instruction reads its operands before it writes them. */
    if (reads) {
      found = true;
      break;
    }
    if (written) continue;
    const AsmInstruction *in = &b->instructions[at];
    uint8_t flow = in->entry ? in->entry->flow : ASM_FLOW_NEXT;
    uint32_t next[7];
    size_t count = 0;
    if (flow != ASM_FLOW_END && flow != ASM_FLOW_JUMP) next[count++] = at + 1;
    if (flow == ASM_FLOW_BRANCH || flow == ASM_FLOW_JUMP)
      for (size_t k = 0; k < in->count; ++k) {
        int64_t target = in->operands[k].kind == ASM_OPERAND_LABEL ? label_target(b, at, &in->operands[k]) : -1;
        if (target >= 0) next[count++] = (uint32_t)target;
      }
    for (size_t k = 0; k < count; ++k)
      if (next[k] <= n && !seen[next[k]]) {
        seen[next[k]] = true;
        stack[top++] = next[k];
      }
  }
  if (on_heap) {
    free(stack);
    free(seen);
  }
  return found;
}
/* Strips // comments and the architecture's comment character outside
   quotes; returns the remaining length. */
static size_t strip_comment(const ArchOps *o, const char *text, size_t length) {
  bool quoted = false;
  for (size_t i = 0; i < length; ++i) {
    if (text[i] == '"' && (!i || text[i - 1] != '\\')) quoted = !quoted;
    if (quoted) continue;
    if ((text[i] == '/' && i + 1 < length && text[i + 1] == '/') || text[i] == o->comment) return i;
  }
  return length;
}
/* Jumps resolve to labels in the block (GNU local numbers, or a .S file's
   labels of the same section). */
static bool check_jumps(AsmBlock *b, const char *where) {
  for (size_t i = 0; i < b->count; ++i) {
    const AsmInstruction *in = &b->instructions[i];
    if (!in->entry) continue;
    for (size_t k = 0; k < in->count; ++k) {
      const AsmOperand *op = &in->operands[k];
      if (op->kind != ASM_OPERAND_LABEL || label_target(b, i, op) >= 0) continue;
      b->jumps_out = true;
      return fail(b, in->line, "%s jumps to %d%c, which is not a label in this %s", in->entry->mnemonic, op->label,
                  op->direction, where);
    }
  }
  return true;
}
bool asm_parse(AsmArch arch, const char *const *lines, const size_t *lengths, size_t line_count,
               const AsmHoleInfo *infos, size_t hole_count, AsmBlock *b) {
  memset(b, 0, sizeof(*b));
  b->arch = arch;
  b->error_hole = -1;
  const ArchOps *o = ops_for(arch);
  if (!o) return fail(b, 0, "no assembler for this target");
  if (hole_count > sizeof(b->holes) / sizeof(*b->holes)) return fail(b, 0, "too many operands (32 at most)");
  for (size_t i = 0; i < hole_count; ++i) {
    b->holes[i].fixed = -1;
  }
  b->hole_count = hole_count;
  if (line_count > 0 && line_count <= SIZE_MAX / sizeof(*b->instructions)) {
    AsmInstruction *pre = malloc(line_count * sizeof(*pre));
    if (pre) {
      b->instructions = pre;
      b->capacity = line_count;
    }
  }
  int next_hole = 0;
  for (size_t li = 0; li < line_count; ++li) {
    const char *text = lines[li];
    size_t length = strip_comment(o, text, lengths ? lengths[li] : strlen(text));
    uint32_t line = (uint32_t)li + 1;
    /* Several instructions on one line: a;b. */
    size_t start = 0;
    bool quoted = false;
    for (size_t semi = 0; semi <= length; ++semi) {
      if (semi < length) {
        if (text[semi] == '"' && (semi == 0 || text[semi - 1] != '\\')) quoted = !quoted;
        if (quoted || text[semi] != ';') continue;
      }
      if (!parse_piece(b, o, text + start, semi - start, line, infos, hole_count, &next_hole, NULL)) return false;
      start = semi + 1;
    }
  }
  if ((size_t)next_hole != hole_count)
    return fail(b, 0, "%zu operands for %d {}: each {} takes the next operand", hole_count, next_hole);
  /* Every hole written as a register: does it name the stack pointer? (only
     fixed registers can; a free register choice never picks sp). */
  for (size_t i = 0; i < b->count; ++i) {
    const AsmInstruction *in = &b->instructions[i];
    if (!in->entry) continue;
    for (size_t k = 0; k < in->count; ++k) {
      const AsmOperand *op = &in->operands[k];
      char access = in->entry->access[k] ? in->entry->access[k] : '-';
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_GPR && op->reg == o->stack_pointer &&
          (access == 'w' || access == 'x'))
        b->writes_sp = true;
      if (op->kind == ASM_OPERAND_MEM && op->writeback && op->reg == o->stack_pointer) b->writes_sp = true;
    }
  }
  if (!check_jumps(b, "block")) return false;
  for (size_t i = b->count; i-- > 0;)
    if (b->instructions[i].entry) {
      b->ends_flow = b->instructions[i].entry->flow == ASM_FLOW_END || b->instructions[i].entry->flow == ASM_FLOW_JUMP;
      break;
    }
  return true;
}

/* Bytes of an alignment pseudo instruction at offset `at`. */
static size_t align_padding(const AsmInstruction *in, int64_t at) {
  uint64_t align = (uint64_t)in->operands[0].imm;
  if (align <= 1) return 0;
  return (size_t)((align - (uint64_t)at % align) % align);
}
/* Size of a data or alignment pseudo instruction (labels have none). */
static size_t pseudo_size(const AsmInstruction *in, int64_t at) {
  switch (in->operands[0].kind) {
  case ASM_OPERAND_DATA: case ASM_OPERAND_FILL: return (size_t)in->operands[0].addend;
  case ASM_OPERAND_ALIGN: return align_padding(in, at);
  default: return 0;
  }
}
/* The absolute data relocation for a width in bytes, or NONE. */
static uint8_t data_relocation(AsmArch arch, unsigned bytes) {
  switch (arch) {
  case ASM_X86_64: return bytes == 8 ? ASM_RELOC_X86_64 : bytes == 4 ? ASM_RELOC_X86_32 : ASM_RELOC_NONE;
  case ASM_AARCH64: return bytes == 8 ? ASM_RELOC_A64_ABS64 : bytes == 4 ? ASM_RELOC_A64_ABS32 : ASM_RELOC_NONE;
  case ASM_RISCV64: case ASM_RISCV32: return bytes == 8 ? ASM_RELOC_RV_64 : bytes == 4 ? ASM_RELOC_RV_32 : ASM_RELOC_NONE;
  case ASM_THUMB: return bytes == 4 ? ASM_RELOC_ARM_ABS32 : ASM_RELOC_NONE;
  default: return ASM_RELOC_NONE;
  }
}
/* Writes a data or alignment pseudo instruction: bytes from the block's
   pool, a fill, a symbol's address (a fixup) or padding (no-ops in code). */
static bool emit_pseudo(const AsmBlock *b, const AsmInstruction *in, size_t size, AsmOutput *out, char *error,
                        size_t capacity) {
  const AsmOperand *op = &in->operands[0];
  if (op->kind == ASM_OPERAND_DATA && op->symbol[0]) {
    uint8_t kind = data_relocation(b->arch, (unsigned)size);
    if (!kind) {
      snprintf(error, capacity, "line %u: a %zu-byte value cannot hold an address", in->line, size);
      return false;
    }
    if (!fixup(out, (uint32_t)out->count, kind, op->symbol, in->operands[1].imm)) return false;
    for (size_t i = 0; i < size; ++i) emit_byte(out, 0);
    return true;
  }
  if (op->kind == ASM_OPERAND_DATA) {
    for (size_t i = 0; i < size; ++i) emit_byte(out, b->data[op->imm + (int64_t)i]);
    return true;
  }
  if (op->kind == ASM_OPERAND_FILL) {
    for (size_t i = 0; i < size; ++i) emit_byte(out, (unsigned)op->imm & 255);
    return true;
  }
  if (op->kind == ASM_OPERAND_ALIGN) {
    /* Code is padded with no-ops of the architecture, when they fit. */
    static const unsigned char x86[] = {0x90}, rv[] = {0x13, 0, 0, 0}, a64[] = {0x1f, 0x20, 0x03, 0xd5},
                               t32[] = {0x00, 0xbf};
    const unsigned char *nop = NULL;
    size_t nop_size = 0;
    if (op->reg == 1) {
      switch (b->arch) {
      case ASM_X86_64: nop = x86; nop_size = 1; break;
      case ASM_RISCV64: case ASM_RISCV32: nop = rv; nop_size = 4; break;
      case ASM_AARCH64: nop = a64; nop_size = 4; break;
      case ASM_THUMB: nop = t32; nop_size = 2; break;
      default: break;
      }
    }
    size_t i = 0;
    if (nop) {
      for (; i < size % nop_size; ++i) emit_byte(out, 0);
      for (; i < size; ++i) emit_byte(out, nop[(i - size % nop_size) % nop_size]);
    }
    for (; i < size; ++i) emit_byte(out, (unsigned)op->addend & 255);
    return true;
  }
  (void)error;
  (void)capacity;
  return true;
}
/* Lays out labels (x86 branches shrink to rel8 when in range) and encodes;
   offsets_out, when given, receives each instruction's offset. */
static bool encode_layout(const AsmBlock *b, const AsmHoleValue *values, AsmOutput *out, char *error, size_t capacity,
                          int64_t **offsets_out) {
  const ArchOps *o = ops_for(b->arch);
  if (!o) {
    snprintf(error, capacity, "no assembler for this target");
    return false;
  }
  size_t n = b->count;
  int64_t stack_offsets[64], stack_targets[64];
  size_t stack_sizes[64];
  bool on_heap = offsets_out != NULL || n >= 64;
  int64_t *offsets = on_heap ? calloc(n + 1, sizeof(*offsets)) : stack_offsets;
  size_t *sizes = on_heap ? calloc(n + 1, sizeof(*sizes)) : stack_sizes;
  int64_t *targets = on_heap ? calloc(n + 1, sizeof(*targets)) : stack_targets;
  if (!on_heap) {
    memset(stack_offsets, 0, (n + 1) * sizeof(*stack_offsets));
    memset(stack_sizes, 0, (n + 1) * sizeof(*stack_sizes));
  }
  if (!offsets || !sizes || !targets) {
    if (on_heap) { free(offsets); free(sizes); free(targets); }
    snprintf(error, capacity, "out of memory");
    return false;
  }
  /* The label each instruction branches to, as an index, or -1. */
  for (size_t i = 0; i < n; ++i) {
    targets[i] = -1;
    const AsmInstruction *in = &b->instructions[i];
    if (!in->entry) continue;
    for (size_t k = 0; k < in->count; ++k)
      if (in->operands[k].kind == ASM_OPERAND_LABEL) targets[i] = label_target(b, i, &in->operands[k]);
  }
  /* Start with every branch at its smallest form; grow until stable. */
  for (size_t i = 0; i < n; ++i)
    sizes[i] = b->instructions[i].entry ? o->size(&b->instructions[i], values, 0, true) : 0;
  bool changed = false;
  for (int round = 0; round < 16; ++round) {
    int64_t at = 0;
    for (size_t i = 0; i < n; ++i) {
      offsets[i] = at;
      if (!b->instructions[i].entry) sizes[i] = pseudo_size(&b->instructions[i], at);
      at += (int64_t)sizes[i];
    }
    offsets[n] = at;
    changed = false;
    for (size_t i = 0; i < n; ++i) {
      if (targets[i] < 0) continue;
      int64_t distance = offsets[targets[i]] - offsets[i];
      size_t size = o->size(&b->instructions[i], values, distance, true);
      if (size > sizes[i]) { sizes[i] = size; changed = true; }
    }
    if (!changed) break;
  }
  if (changed) {
    int64_t at = 0;
    for (size_t i = 0; i < n; ++i) {
      offsets[i] = at;
      if (!b->instructions[i].entry) sizes[i] = pseudo_size(&b->instructions[i], at);
      at += (int64_t)sizes[i];
    }
    offsets[n] = at;
  }
  bool ok = true;
  size_t base = out->count;
  for (size_t i = 0; i < n && ok; ++i) {
    const AsmInstruction *in = &b->instructions[i];
    size_t before = out->count;
    if (!in->entry) {
      ok = emit_pseudo(b, in, sizes[i], out, error, capacity);
      continue;
    }
    int64_t label_offset = targets[i] >= 0 ? offsets[targets[i]] - offsets[i] : 0;
    ok = o->encode(in, values, label_offset, targets[i] >= 0, out, error, capacity);
    if (ok && (out->count - before != sizes[i] || (int64_t)(before - base) != offsets[i]) && !out->failed) {
      snprintf(error, capacity, "line %u: %s: encoded size changed (%zu, expected %zu)", in->line, in->entry->mnemonic,
               out->count - before, sizes[i]);
      ok = false;
    }
  }
  if (on_heap) {
    free(sizes); free(targets);
    if (ok && offsets_out) *offsets_out = offsets;
    else free(offsets);
  }
  if (out->failed) {
    snprintf(error, capacity, "out of memory");
    return false;
  }
  return ok;
}
bool asm_encode(const AsmBlock *b, const AsmHoleValue *values, AsmOutput *out, char *error, size_t capacity) {
  return encode_layout(b, values, out, error, capacity, NULL);
}

size_t asm_disassemble(AsmArch arch, const unsigned char *bytes, size_t size, uint64_t address, char *text,
                       size_t capacity) {
  switch (arch) {
  case ASM_RISCV64: case ASM_RISCV32: return rv_disassemble(arch == ASM_RISCV32, bytes, size, address, text, capacity);
  case ASM_AARCH64: return a64_disassemble(bytes, size, address, text, capacity);
  case ASM_X86_64: return x86_disassemble(bytes, size, address, text, capacity);
  case ASM_THUMB: return t32_disassemble(bytes, size, address, text, capacity);
  default: return 0;
  }
}
const char *asm_register_name(AsmArch arch, int reg, unsigned width) {
  switch (arch) {
  case ASM_RISCV64: case ASM_RISCV32: return reg >= 0 && reg < 32 ? rv_names[reg] : NULL;
  case ASM_AARCH64: return a64_register_name(reg, width);
  case ASM_X86_64: return x86_register_name(reg, width);
  case ASM_THUMB: return reg >= 0 && reg < 16 ? t32_names[reg] : NULL;
  default: return NULL;
  }
}

#include "asm_file.inc"
