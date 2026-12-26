#include "asm_internal.h"

/* .S files (asm.h asm_assemble_file): statements, labels and directives
   over the same instruction tables, written as an ELF relocatable object.
   There is no C preprocessor and no macros. Each section is one block: its
   labels, instructions, data and alignment are laid out together, so a
   branch to a label of the same section is resolved here (x86 picks the
   short form when it reaches) and everything else is a relocation. */
#include "elf_class.h"

typedef struct {
  char *name;
  int section;          /* defining section, -1 undefined */
  int32_t number;       /* label number in the section's block */
  size_t index;         /* the label's instruction index in the block */
  uint8_t binding;      /* ELF STB_* */
  uint8_t type;         /* ELF STT_* */
  uint8_t visibility;
  bool defined, equ, label_seen, hidden_label, emitted;
  int64_t value;        /* equ: the constant; label: offset after layout */
  int size_plus, size_minus; /* .size as a difference of symbols, or -1 */
  int64_t size;
  bool sized;
  uint32_t elf_index;   /* in .symtab */
} FileSymbol;

typedef struct {
  char *name;
  uint32_t type;        /* SHT_PROGBITS or SHT_NOBITS */
  uint64_t flags, align;
  AsmBlock block;
  unsigned char *data;
  size_t data_count, data_capacity;
  AsmOutput out;
  int64_t *offsets;
  uint32_t elf_index, rela_index, symbol;
} FileSection;

/* A data value that is the difference of two labels of one section,
   written after layout. */
typedef struct {
  int section;
  size_t item;
  unsigned width;
  int plus, minus;
  int64_t constant;
  uint32_t line;
} FilePatch;

typedef struct {
  AsmArch arch;
  const ArchOps *ops;
  const char *path;
  FileSymbol *symbols;
  size_t symbol_count, symbol_capacity;
  FileSection *sections;
  size_t section_count, section_capacity;
  FilePatch *patches;
  size_t patch_count, patch_capacity;
  int current, previous;
  int stack[16];
  size_t depth;
  int pass;
  uint32_t line;
  int32_t next_number;
  bool thumb_func;
  char *error;
  size_t error_capacity;
  bool failed;
} AsmFile;

static bool file_fail(AsmFile *f, const char *format, ...) {
  if (f->failed) return false;
  f->failed = true;
  char message[384];
  va_list ap;
  va_start(ap, format);
  vsnprintf(message, sizeof(message), format, ap);
  va_end(ap);
  snprintf(f->error, f->error_capacity, "%s:%u: error: %s", f->path, f->line, message);
  return false;
}
static bool file_grow(void **items, size_t *capacity, size_t count, size_t size) {
  if (count < *capacity) return true;
  size_t next = *capacity ? *capacity * 2 : 16;
  void *grown = realloc(*items, next * size);
  if (!grown) return false;
  *items = grown;
  *capacity = next;
  return true;
}
static int file_symbol(AsmFile *f, const char *name, size_t length, bool create) {
  for (size_t i = 0; i < f->symbol_count; ++i)
    if (strlen(f->symbols[i].name) == length && !memcmp(f->symbols[i].name, name, length)) return (int)i;
  if (!create) return -1;
  if (!file_grow((void **)&f->symbols, &f->symbol_capacity, f->symbol_count, sizeof(*f->symbols))) return -1;
  FileSymbol *s = &f->symbols[f->symbol_count];
  memset(s, 0, sizeof(*s));
  s->name = malloc(length + 1);
  if (!s->name) return -1;
  memcpy(s->name, name, length);
  s->name[length] = 0;
  s->section = -1;
  s->number = -1;
  s->size_plus = s->size_minus = -1;
  return (int)f->symbol_count++;
}

/* --- sections ----------------------------------------------------------- */
enum { FILE_SHT_PROGBITS = 1, FILE_SHT_NOBITS = 8, FILE_SHF_WRITE = 1, FILE_SHF_ALLOC = 2, FILE_SHF_EXEC = 4 };
static bool prefix_of(const char *name, const char *prefix) {
  size_t n = strlen(prefix);
  return !strncmp(name, prefix, n) && (name[n] == 0 || name[n] == '.');
}
/* The flags and type GNU as gives a section by its name. */
static void default_flags(const char *name, uint64_t *flags, uint32_t *type) {
  *type = FILE_SHT_PROGBITS;
  if (prefix_of(name, ".text") || prefix_of(name, ".init") || prefix_of(name, ".fini")) *flags = FILE_SHF_ALLOC | FILE_SHF_EXEC;
  else if (prefix_of(name, ".bss") || prefix_of(name, ".sbss") || prefix_of(name, ".tbss")) {
    *flags = FILE_SHF_ALLOC | FILE_SHF_WRITE;
    *type = FILE_SHT_NOBITS;
  } else if (prefix_of(name, ".data") || prefix_of(name, ".sdata") || prefix_of(name, ".init_array") ||
             prefix_of(name, ".fini_array"))
    *flags = FILE_SHF_ALLOC | FILE_SHF_WRITE;
  else *flags = FILE_SHF_ALLOC;
}
static int file_section(AsmFile *f, const char *name, size_t length) {
  for (size_t i = 0; i < f->section_count; ++i)
    if (strlen(f->sections[i].name) == length && !memcmp(f->sections[i].name, name, length)) return (int)i;
  if (!file_grow((void **)&f->sections, &f->section_capacity, f->section_count, sizeof(*f->sections))) return -1;
  FileSection *s = &f->sections[f->section_count];
  memset(s, 0, sizeof(*s));
  s->name = malloc(length + 1);
  if (!s->name) return -1;
  memcpy(s->name, name, length);
  s->name[length] = 0;
  default_flags(s->name, &s->flags, &s->type);
  s->align = 1;
  s->block.arch = f->arch;
  s->block.error_hole = -1;
  return (int)f->section_count++;
}
static bool switch_section(AsmFile *f, const char *name, size_t length) {
  int index = file_section(f, name, length);
  if (index < 0) return file_fail(f, "out of memory");
  if (index != f->current) {
    f->previous = f->current;
    f->current = index;
  }
  return true;
}
static FileSection *section_now(AsmFile *f) {
  if (f->current < 0 && !switch_section(f, ".text", 5)) return NULL;
  return &f->sections[f->current];
}

/* --- text helpers ------------------------------------------------------- */
static bool ident_char(char c, bool first) {
  return isalpha((unsigned char)c) || c == '_' || c == '.' || c == '$' || (!first && isdigit((unsigned char)c));
}
static void skip_space(const char **p, const char *end) {
  while (*p < end && isspace((unsigned char)**p)) ++*p;
}
/* Splits a directive's arguments at top-level commas. */
static size_t split_arguments(const char *text, size_t length, const char **starts, size_t *lengths, size_t max) {
  size_t count = 0, begin = 0, depth = 0;
  bool quoted = false;
  if (!length) return 0;
  for (size_t i = 0; i <= length; ++i) {
    char c = i < length ? text[i] : ',';
    if (quoted) {
      if (c == '\\' && i + 1 < length) ++i;
      else if (c == '"') quoted = false;
      continue;
    }
    if (c == '"') quoted = true;
    else if (c == '(') ++depth;
    else if (c == ')' && depth) --depth;
    else if (c == ',' && !depth) {
      if (count == max) return max + 1;
      const char *s = text + begin;
      size_t n = i - begin;
      asm_trim(&s, &n);
      starts[count] = s;
      lengths[count++] = n;
      begin = i + 1;
    }
  }
  return count;
}

/* --- expressions -------------------------------------------------------- */
/* A value: constant + plus - minus, where plus and minus are symbols. */
typedef struct {
  int64_t constant;
  int plus, minus;
} FileValue;
typedef struct {
  AsmFile *f;
  const char *at, *end;
  bool constant_only; /* inside an instruction: symbols other than .equ stop the parse */
  bool failed;
} Expr;
static bool expr_value(Expr *e, FileValue *out, int level);
static bool expr_primary(Expr *e, FileValue *out) {
  skip_space(&e->at, e->end);
  *out = (FileValue){0, -1, -1};
  if (e->at >= e->end) return false;
  char c = *e->at;
  if (c == '(') {
    ++e->at;
    if (!expr_value(e, out, 0)) return false;
    skip_space(&e->at, e->end);
    if (e->at >= e->end || *e->at != ')') return false;
    ++e->at;
    return true;
  }
  if (c == '-' || c == '~' || c == '!' || c == '+') {
    ++e->at;
    if (!expr_primary(e, out)) return false;
    if (c == '+') return true;
    if (out->plus >= 0 || out->minus >= 0) return false;
    out->constant = c == '-' ? (int64_t)(0 - (uint64_t)out->constant) : c == '~' ? ~out->constant : !out->constant;
    return true;
  }
  if (c == '\'' && e->at + 2 < e->end + 1 && e->at + 1 < e->end) {
    /* A character: 'a' or '\n'. */
    const char *p = e->at + 1;
    int64_t value = (unsigned char)*p;
    if (*p == '\\' && p + 1 < e->end) {
      ++p;
      value = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p == 'r' ? '\r' : *p == '0' ? 0 : (unsigned char)*p;
    }
    ++p;
    if (p < e->end && *p == '\'') ++p;
    e->at = p;
    out->constant = value;
    return true;
  }
  if (isdigit((unsigned char)c)) {
    const char *start = e->at;
    while (e->at < e->end && (isalnum((unsigned char)*e->at) || *e->at == '_')) ++e->at;
    /* GNU local label references (1f, 2b) are not values here. */
    if (!asm_parse_integer(start, (size_t)(e->at - start), &out->constant)) {
      e->at = start;
      return false;
    }
    return true;
  }
  if (c == '.' && (e->at + 1 >= e->end || !ident_char(e->at[1], false))) {
    if (e->constant_only) return false;
    /* The current position: a fresh label here. */
    AsmFile *f = e->f;
    FileSection *s = section_now(f);
    if (!s) return false;
    char name[32];
    snprintf(name, sizeof(name), ".Ldot%d", (int)f->next_number);
    int index = file_symbol(f, name, strlen(name), true);
    if (index < 0) return false;
    FileSymbol *symbol = &f->symbols[index];
    symbol->defined = true;
    symbol->section = f->current;
    symbol->number = f->next_number++;
    symbol->index = s->block.count;
    if (f->pass == 2 && !asm_add_label(&s->block, symbol->number, f->line)) return false;
    ++e->at;
    out->plus = index;
    return true;
  }
  if (ident_char(c, true) || c == '"') {
    const char *start = e->at;
    size_t length;
    if (c == '"') {
      ++e->at;
      start = e->at;
      while (e->at < e->end && *e->at != '"') ++e->at;
      length = (size_t)(e->at - start);
      if (e->at < e->end) ++e->at;
    } else {
      while (e->at < e->end && ident_char(*e->at, e->at == start)) ++e->at;
      length = (size_t)(e->at - start);
    }
    int index = file_symbol(e->f, start, length, !e->constant_only);
    if (index >= 0 && e->f->symbols[index].equ) {
      out->constant = e->f->symbols[index].value;
      return true;
    }
    if (e->constant_only || index < 0) {
      e->at = start;
      return false;
    }
    out->plus = index;
    return true;
  }
  return false;
}
/* Binary operators by precedence: | ^ & (0-2), << >> (3), + - (4), * / % (5). */
static int expr_operator(Expr *e, int *level, size_t *width) {
  skip_space(&e->at, e->end);
  if (e->at >= e->end) return 0;
  char c = e->at[0], d = e->at + 1 < e->end ? e->at[1] : 0;
  *width = 1;
  if (c == '|' && d != '|') { *level = 0; return '|'; }
  if (c == '^') { *level = 1; return '^'; }
  if (c == '&' && d != '&') { *level = 2; return '&'; }
  if (c == '<' && d == '<') { *level = 3; *width = 2; return 'l'; }
  if (c == '>' && d == '>') { *level = 3; *width = 2; return 'r'; }
  if (c == '+' || c == '-') { *level = 4; return c; }
  if (c == '*' || c == '/' || c == '%') { *level = 5; return c; }
  return 0;
}
static bool expr_value(Expr *e, FileValue *out, int level) {
  if (!expr_primary(e, out)) return false;
  for (;;) {
    const char *before = e->at;
    int op_level;
    size_t width;
    int op = expr_operator(e, &op_level, &width);
    if (!op || op_level < level) {
      e->at = before;
      return true;
    }
    e->at += width;
    FileValue right;
    if (!expr_value(e, &right, op_level + 1)) return false;
    if (op == '+' || op == '-') {
      if (op == '-') {
        if (right.minus >= 0 && right.plus >= 0) return false;
        int flip = right.plus;
        right.plus = right.minus;
        right.minus = flip;
        right.constant = (int64_t)(0 - (uint64_t)right.constant);
      }
      out->constant = (int64_t)((uint64_t)out->constant + (uint64_t)right.constant);
      if (right.plus >= 0) {
        if (out->plus >= 0) return false;
        out->plus = right.plus;
      }
      if (right.minus >= 0) {
        if (out->minus >= 0) return false;
        out->minus = right.minus;
      }
      continue;
    }
    if (out->plus >= 0 || out->minus >= 0 || right.plus >= 0 || right.minus >= 0) return false;
    uint64_t a = (uint64_t)out->constant, b = (uint64_t)right.constant;
    switch (op) {
    case '|': a |= b; break;
    case '^': a ^= b; break;
    case '&': a &= b; break;
    case 'l': a = b < 64 ? a << b : 0; break;
    case 'r': a = b < 64 ? a >> b : 0; break;
    case '*': a *= b; break;
    case '/': case '%':
      if (!b) return false;
      a = op == '/' ? (uint64_t)(out->constant / right.constant) : (uint64_t)(out->constant % right.constant);
      break;
    default: return false;
    }
    out->constant = (int64_t)a;
  }
}
static bool file_expression(AsmFile *f, const char *text, size_t length, FileValue *out) {
  Expr e = {f, text, text + length, false, false};
  if (!expr_value(&e, out, 0)) return false;
  skip_space(&e.at, e.end);
  return e.at == e.end;
}
static bool file_constant(AsmFile *f, const char *text, size_t length, int64_t *value) {
  FileValue v;
  if (!file_expression(f, text, length, &v) || v.plus >= 0 || v.minus >= 0)
    return file_fail(f, "'%.*s' is not a constant", (int)length, text);
  *value = v.constant;
  return true;
}

/* Instruction operands: .equ names become their values and constant
   arithmetic is folded ("8*2(sp)" is "16(sp)"), so the instruction parser
   sees plain numbers. After a + or - only a product is folded, which keeps
   "[rbp - 8 + 4]" what it says. */
static bool fold_operands(AsmFile *f, const char *text, size_t length, char *out, size_t capacity) {
  size_t used = 0;
  const char *p = text, *end = text + length;
  char last = ',';
  bool quoted = false;
  while (p < end) {
    char c = *p;
    if (quoted || c == '"') {
      if (c == '"' && (p == text || p[-1] != '\\')) quoted = !quoted;
      if (used + 1 >= capacity) return file_fail(f, "line too long");
      out[used++] = c;
      ++p;
      continue;
    }
    bool start = last == ',' || last == '[' || last == '(' || last == '+' || last == '-' || last == '#' ||
                 last == '{' || last == '*';
    if (start && (isdigit((unsigned char)c) || ident_char(c, true) || c == '(' || c == '~' ||
                  ((c == '-') && last != '+' && last != '-'))) {
      Expr e = {f, p, end, true, false};
      FileValue v;
      const char *before = p;
      if (expr_value(&e, &v, last == '+' || last == '-' || last == '*' ? 5 : 0) && e.at > before) {
        /* Keep the text when it is one plain number (hex stays hex). */
        size_t n = (size_t)(e.at - before);
        bool plain = true;
        for (size_t i = 0; i < n; ++i)
          if (!isalnum((unsigned char)before[i]) && before[i] != '_') plain = false;
        if (plain && isdigit((unsigned char)before[0])) {
          if (used + n >= capacity) return file_fail(f, "line too long");
          memcpy(out + used, before, n);
          used += n;
        } else {
          int written = snprintf(out + used, capacity - used, "%lld", (long long)v.constant);
          if (written < 0 || (size_t)written >= capacity - used) return file_fail(f, "line too long");
          used += (size_t)written;
        }
        p = e.at;
        last = '0';
        continue;
      }
    }
    if (ident_char(c, true)) {
      /* A name that is not a constant (a register, a symbol) stays. */
      const char *s = p;
      while (p < end && ident_char(*p, p == s)) ++p;
      size_t n = (size_t)(p - s);
      if (used + n >= capacity) return file_fail(f, "line too long");
      memcpy(out + used, s, n);
      used += n;
      last = 'a';
      continue;
    }
    if (!isspace((unsigned char)c)) last = c;
    if (used + 1 >= capacity) return file_fail(f, "line too long");
    out[used++] = c;
    ++p;
  }
  out[used] = 0;
  return true;
}

/* --- data --------------------------------------------------------------- */
static bool pool_append(AsmFile *f, FileSection *s, const void *bytes, size_t n) {
  while (s->data_count + n > s->data_capacity) {
    size_t capacity = s->data_capacity ? s->data_capacity * 2 : 256;
    unsigned char *grown = realloc(s->data, capacity);
    if (!grown) return file_fail(f, "out of memory");
    s->data = grown;
    s->data_capacity = capacity;
  }
  memcpy(s->data + s->data_count, bytes, n);
  s->data_count += n;
  return true;
}
static bool add_pseudo(AsmFile *f, FileSection *s, AsmInstruction *item) {
  item->line = f->line;
  if (!asm_add_instruction(&s->block, item)) return file_fail(f, "out of memory");
  return true;
}
/* Bytes from the pool: a DATA item, merged into the previous one when
   they are adjacent. */
static bool data_bytes(AsmFile *f, const void *bytes, size_t n) {
  FileSection *s = section_now(f);
  if (!s) return false;
  if (!n) return true;
  if (s->type == FILE_SHT_NOBITS) {
    for (size_t i = 0; i < n; ++i)
      if (((const unsigned char *)bytes)[i]) return file_fail(f, "%s holds no data; use .zero or .space", s->name);
    AsmInstruction fill;
    memset(&fill, 0, sizeof(fill));
    fill.operands[0].kind = ASM_OPERAND_FILL;
    fill.operands[0].addend = (int64_t)n;
    return add_pseudo(f, s, &fill);
  }
  AsmInstruction *last = s->block.count ? &s->block.instructions[s->block.count - 1] : NULL;
  if (last && !last->entry && last->operands[0].kind == ASM_OPERAND_DATA && !last->operands[0].symbol[0] &&
      (size_t)(last->operands[0].imm + last->operands[0].addend) == s->data_count) {
    last->operands[0].addend += (int64_t)n;
    return pool_append(f, s, bytes, n);
  }
  AsmInstruction data;
  memset(&data, 0, sizeof(data));
  data.operands[0].kind = ASM_OPERAND_DATA;
  data.operands[0].imm = (int64_t)s->data_count;
  data.operands[0].addend = (int64_t)n;
  if (!pool_append(f, s, bytes, n)) return false;
  return add_pseudo(f, s, &data);
}
static bool data_fill(AsmFile *f, uint64_t count, unsigned value) {
  FileSection *s = section_now(f);
  if (!s) return false;
  if (!count) return true;
  if (value && s->type == FILE_SHT_NOBITS) return file_fail(f, "%s holds no data; fill it with zeros", s->name);
  AsmInstruction fill;
  memset(&fill, 0, sizeof(fill));
  fill.operands[0].kind = ASM_OPERAND_FILL;
  fill.operands[0].imm = value & 255;
  fill.operands[0].addend = (int64_t)count;
  return add_pseudo(f, s, &fill);
}
/* One value of a .byte/.word/.quad list. */
static bool data_value(AsmFile *f, const char *text, size_t length, unsigned width) {
  FileValue v;
  if (!file_expression(f, text, length, &v)) return file_fail(f, "cannot read value '%.*s'", (int)length, text);
  FileSection *s = section_now(f);
  if (!s) return false;
  if (v.plus < 0 && v.minus < 0) {
    unsigned char bytes[8];
    for (unsigned i = 0; i < width; ++i) bytes[i] = (unsigned char)((uint64_t)v.constant >> (8 * i));
    return data_bytes(f, bytes, width);
  }
  if (s->type == FILE_SHT_NOBITS) return file_fail(f, "%s holds no data", s->name);
  if (v.minus >= 0) {
    /* plus - minus: both labels of one section, written after layout. */
    if (v.plus < 0) return file_fail(f, "'%.*s' subtracts a symbol from a constant", (int)length, text);
    if (!file_grow((void **)&f->patches, &f->patch_capacity, f->patch_count, sizeof(*f->patches)))
      return file_fail(f, "out of memory");
    unsigned char zero[8] = {0};
    AsmInstruction data;
    memset(&data, 0, sizeof(data));
    data.operands[0].kind = ASM_OPERAND_DATA;
    data.operands[0].imm = (int64_t)s->data_count;
    data.operands[0].addend = width;
    if (!pool_append(f, s, zero, width)) return false;
    f->patches[f->patch_count++] = (FilePatch){f->current, s->block.count, width, v.plus, v.minus, v.constant, f->line};
    return add_pseudo(f, s, &data);
  }
  if (!asm_data_relocation(f->arch, width))
    return file_fail(f, "a %u-byte value cannot hold the address of %s", width, f->symbols[v.plus].name);
  AsmInstruction data;
  memset(&data, 0, sizeof(data));
  data.operands[0].kind = ASM_OPERAND_DATA;
  data.operands[0].addend = width;
  snprintf(data.operands[0].symbol, sizeof(data.operands[0].symbol), "%s", f->symbols[v.plus].name);
  data.operands[1].imm = v.constant;
  return add_pseudo(f, s, &data);
}
/* A string literal's bytes; returns false on a malformed literal. */
static bool string_bytes(AsmFile *f, const char *text, size_t length, bool zero) {
  asm_trim(&text, &length);
  if (length < 2 || text[0] != '"' || text[length - 1] != '"')
    return file_fail(f, "expected a string, not '%.*s'", (int)length, text);
  unsigned char buffer[512];
  size_t n = 0;
  for (size_t i = 1; i + 1 < length; ++i) {
    unsigned value = (unsigned char)text[i];
    if (value == '\\' && i + 2 < length) {
      char c = text[++i];
      if (c >= '0' && c <= '7') {
        value = 0;
        for (int k = 0; k < 3 && i + 1 < length && text[i] >= '0' && text[i] <= '7'; ++k) value = value * 8 + (unsigned)(text[i++] - '0');
        --i;
      } else if (c == 'x') {
        value = 0;
        while (i + 2 < length && isxdigit((unsigned char)text[i + 1])) {
          char h = (char)tolower((unsigned char)text[++i]);
          value = value * 16 + (unsigned)(h <= '9' ? h - '0' : h - 'a' + 10);
        }
      } else
        value = c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' :
                c == 'a' ? 7 : (unsigned char)c;
    }
    buffer[n++] = (unsigned char)value;
    if (n == sizeof(buffer)) {
      if (!data_bytes(f, buffer, n)) return false;
      n = 0;
    }
  }
  if (zero) buffer[n++] = 0;
  return data_bytes(f, buffer, n);
}
static bool data_align(AsmFile *f, uint64_t align, bool has_fill, int64_t fill) {
  if (align & (align - 1)) return file_fail(f, "alignment %llu is not a power of two", (unsigned long long)align);
  if (align > 65536) return file_fail(f, "alignment %llu is too large", (unsigned long long)align);
  FileSection *s = section_now(f);
  if (!s) return false;
  if (align > s->align) s->align = align;
  AsmInstruction item;
  memset(&item, 0, sizeof(item));
  item.operands[0].kind = ASM_OPERAND_ALIGN;
  item.operands[0].imm = (int64_t)align;
  item.operands[0].reg = (int16_t)(!has_fill && (s->flags & FILE_SHF_EXEC) ? 1 : 0);
  item.operands[0].addend = fill & 255;
  return add_pseudo(f, s, &item);
}
/* .incbin "file"[, skip[, count]], relative to the .S file's directory. */
static bool data_incbin(AsmFile *f, const char *const *args, const size_t *lengths, size_t count) {
  const char *name = args[0];
  size_t n = lengths[0];
  if (n < 2 || name[0] != '"' || name[n - 1] != '"') return file_fail(f, ".incbin needs a quoted file name");
  char path[4096];
  const char *slash = strrchr(f->path, '/');
  if (name[1] == '/' || !slash)
    snprintf(path, sizeof(path), "%.*s", (int)(n - 2), name + 1);
  else
    snprintf(path, sizeof(path), "%.*s/%.*s", (int)(slash - f->path), f->path, (int)(n - 2), name + 1);
  int64_t skip = 0, take = -1;
  if (count > 1 && !file_constant(f, args[1], lengths[1], &skip)) return false;
  if (count > 2 && !file_constant(f, args[2], lengths[2], &take)) return false;
  FILE *in = fopen(path, "rb");
  if (!in) return file_fail(f, "cannot read '%s' for .incbin", path);
  unsigned char buffer[65536];
  if (skip > 0 && fseek(in, (long)skip, SEEK_SET)) {
    fclose(in);
    return file_fail(f, "cannot skip %lld bytes of '%s'", (long long)skip, path);
  }
  bool ok = true;
  for (;;) {
    size_t want = sizeof(buffer);
    if (take >= 0 && (uint64_t)take < want) want = (size_t)take;
    if (!want) break;
    size_t got = fread(buffer, 1, want, in);
    if (!got) break;
    if (!(ok = data_bytes(f, buffer, got))) break;
    if (take >= 0) take -= (int64_t)got;
  }
  if (ok && take > 0) ok = file_fail(f, "'%s' has fewer bytes than .incbin asks for", path);
  fclose(in);
  return ok;
}

/* --- labels and symbols ------------------------------------------------- */
static bool define_label(AsmFile *f, const char *name, size_t length) {
  FileSection *s = section_now(f);
  if (!s) return false;
  if (isdigit((unsigned char)name[0])) {
    int64_t number;
    if (!asm_parse_integer(name, length, &number) || number < 0 || number > 999999)
      return file_fail(f, "bad local label '%.*s'", (int)length, name);
    if (f->pass == 2 && !asm_add_label(&s->block, (int32_t)number, f->line)) return file_fail(f, "out of memory");
    return true;
  }
  int index = file_symbol(f, name, length, true);
  if (index < 0) return file_fail(f, "out of memory");
  FileSymbol *symbol = &f->symbols[index];
  if (f->pass == 1) {
    if (symbol->label_seen || symbol->equ) return file_fail(f, "'%s' is already defined", symbol->name);
    symbol->label_seen = true;
    symbol->section = f->current;
    symbol->number = 2000000 + index;
    return true;
  }
  symbol->defined = true;
  symbol->index = s->block.count;
  if (f->thumb_func) {
    symbol->type = 2; /* STT_FUNC */
    f->thumb_func = false;
  }
  if (!asm_add_label(&s->block, symbol->number, f->line)) return file_fail(f, "out of memory");
  return true;
}
/* parse_piece's question: is `name` a label of the current section? */
static bool find_label(void *context, const char *name, int32_t *number, char *direction) {
  AsmFile *f = context;
  int index = file_symbol(f, name, strlen(name), false);
  if (index < 0) return false;
  FileSymbol *symbol = &f->symbols[index];
  if (!symbol->label_seen || symbol->section != f->current) return false;
  *number = symbol->number;
  *direction = symbol->defined ? 'b' : 'f';
  return true;
}
static bool symbol_list(AsmFile *f, const char *text, size_t length, int binding, int visibility) {
  const char *args[64];
  size_t lengths[64];
  size_t count = split_arguments(text, length, args, lengths, 64);
  if (!count || count > 64) return file_fail(f, "expected symbol names");
  for (size_t i = 0; i < count; ++i) {
    const char *name = args[i];
    size_t n = lengths[i];
    if (n >= 2 && name[0] == '"' && name[n - 1] == '"') { ++name; n -= 2; }
    int index = file_symbol(f, name, n, true);
    if (index < 0) return file_fail(f, "out of memory");
    if (binding >= 0) f->symbols[index].binding = (uint8_t)binding;
    if (visibility >= 0) f->symbols[index].visibility = (uint8_t)visibility;
  }
  return true;
}

/* --- statements --------------------------------------------------------- */
static bool word_at(const char *text, size_t length, const char *word) {
  size_t n = strlen(word);
  return length >= n && !strncmp(text, word, n) && (length == n || isspace((unsigned char)text[n]));
}
static bool directive(AsmFile *f, const char *name, size_t name_length, const char *rest, size_t rest_length) {
  char d[32];
  asm_lower_word(name, name_length, d, sizeof(d));
  const char *args[64];
  size_t lengths[64];
  /* Pass 1 follows sections only (to know each label's section). */
  bool sectioning = !strcmp(d, ".text") || !strcmp(d, ".data") || !strcmp(d, ".bss") || !strcmp(d, ".rodata") ||
                    !strcmp(d, ".section") || !strcmp(d, ".pushsection") || !strcmp(d, ".popsection") ||
                    !strcmp(d, ".previous");
  if (f->pass == 1 && !sectioning) return true;
  if (!strcmp(d, ".text") || !strcmp(d, ".data") || !strcmp(d, ".bss") || !strcmp(d, ".rodata"))
    return switch_section(f, d, strlen(d));
  if (!strcmp(d, ".section") || !strcmp(d, ".pushsection")) {
    size_t count = split_arguments(rest, rest_length, args, lengths, 64);
    if (!count || count > 64) return file_fail(f, "%s needs a name", d);
    const char *section = args[0];
    size_t n = lengths[0];
    if (n >= 2 && section[0] == '"' && section[n - 1] == '"') { ++section; n -= 2; }
    if (!strcmp(d, ".pushsection")) {
      if (f->depth == sizeof(f->stack) / sizeof(*f->stack)) return file_fail(f, ".pushsection nests too deeply");
      f->stack[f->depth++] = f->current;
    }
    int before = f->current;
    if (!switch_section(f, section, n)) return false;
    FileSection *s = &f->sections[f->current];
    if (count > 1) {
      const char *flags = args[1];
      size_t m = lengths[1];
      if (m < 2 || flags[0] != '"' || flags[m - 1] != '"') return file_fail(f, "section flags must be a string");
      uint64_t value = 0;
      for (size_t i = 1; i + 1 < m; ++i) {
        switch (flags[i]) {
        case 'a': value |= FILE_SHF_ALLOC; break;
        case 'w': value |= FILE_SHF_WRITE; break;
        case 'x': value |= FILE_SHF_EXEC; break;
        case 'M': case 'S': case 'G': case 'T': case 'o': case 'R': break;
        default: return file_fail(f, "unknown section flag '%c'", flags[i]);
        }
      }
      s->flags = value;
      if (count > 2) {
        const char *type = args[2];
        size_t t = lengths[2];
        if (t && (type[0] == '@' || type[0] == '%')) { ++type; --t; }
        if (t == 6 && !strncmp(type, "nobits", 6)) s->type = FILE_SHT_NOBITS;
        else if (t == 8 && !strncmp(type, "progbits", 8)) s->type = FILE_SHT_PROGBITS;
        else if (!(t == 4 && !strncmp(type, "note", 4))) return file_fail(f, "unknown section type '%.*s'", (int)lengths[2], args[2]);
      }
    }
    (void)before;
    return true;
  }
  if (!strcmp(d, ".popsection")) {
    if (!f->depth) return file_fail(f, ".popsection without .pushsection");
    f->previous = f->current;
    f->current = f->stack[--f->depth];
    return true;
  }
  if (!strcmp(d, ".previous")) {
    int swap = f->current;
    f->current = f->previous;
    f->previous = swap;
    return true;
  }
  if (!strcmp(d, ".globl") || !strcmp(d, ".global")) return symbol_list(f, rest, rest_length, 1, -1);
  if (!strcmp(d, ".weak")) return symbol_list(f, rest, rest_length, 2, -1);
  if (!strcmp(d, ".local")) return symbol_list(f, rest, rest_length, 0, -1);
  if (!strcmp(d, ".hidden") || !strcmp(d, ".internal")) return symbol_list(f, rest, rest_length, -1, 2);
  if (!strcmp(d, ".protected")) return symbol_list(f, rest, rest_length, -1, 3);
  if (!strcmp(d, ".extern")) return true;
  if (!strcmp(d, ".type")) {
    size_t count = split_arguments(rest, rest_length, args, lengths, 64);
    if (count != 2) return file_fail(f, ".type needs a symbol and a type");
    int index = file_symbol(f, args[0], lengths[0], true);
    if (index < 0) return file_fail(f, "out of memory");
    const char *type = args[1];
    size_t t = lengths[1];
    if (t && (type[0] == '@' || type[0] == '%' || type[0] == '#')) { ++type; --t; }
    if ((t == 8 && !strncmp(type, "function", 8)) || (t == 8 && !strncmp(type, "STT_FUNC", 8))) f->symbols[index].type = 2;
    else if ((t == 6 && !strncmp(type, "object", 6)) || (t == 10 && !strncmp(type, "STT_OBJECT", 10))) f->symbols[index].type = 1;
    else if (t == 6 && !strncmp(type, "notype", 6)) f->symbols[index].type = 0;
    else return file_fail(f, "unknown symbol type '%.*s'", (int)lengths[1], args[1]);
    return true;
  }
  if (!strcmp(d, ".size")) {
    size_t count = split_arguments(rest, rest_length, args, lengths, 64);
    if (count != 2) return file_fail(f, ".size needs a symbol and a size");
    int index = file_symbol(f, args[0], lengths[0], true);
    if (index < 0) return file_fail(f, "out of memory");
    FileValue v;
    if (!file_expression(f, args[1], lengths[1], &v) || (v.plus >= 0) != (v.minus >= 0))
      return file_fail(f, "cannot read size '%.*s'", (int)lengths[1], args[1]);
    FileSymbol *symbol = &f->symbols[index];
    symbol->sized = true;
    symbol->size = v.constant;
    symbol->size_plus = v.plus;
    symbol->size_minus = v.minus;
    return true;
  }
  if (!strcmp(d, ".equ") || !strcmp(d, ".set")) {
    size_t count = split_arguments(rest, rest_length, args, lengths, 64);
    if (count != 2) return file_fail(f, "%s needs a name and a value", d);
    int64_t value;
    if (!file_constant(f, args[1], lengths[1], &value)) return false;
    int index = file_symbol(f, args[0], lengths[0], true);
    if (index < 0) return file_fail(f, "out of memory");
    FileSymbol *symbol = &f->symbols[index];
    if (symbol->label_seen) return file_fail(f, "'%s' is a label", symbol->name);
    if (symbol->equ && !strcmp(d, ".equ") && symbol->value != value)
      return file_fail(f, "'%s' is already defined; use .set to change it", symbol->name);
    symbol->equ = true;
    symbol->value = value;
    return true;
  }
  unsigned width = 0;
  bool x86 = f->arch == ASM_X86_64;
  if (!strcmp(d, ".byte")) width = 1;
  else if (!strcmp(d, ".2byte") || !strcmp(d, ".short") || !strcmp(d, ".half") || !strcmp(d, ".hword") ||
           !strcmp(d, ".value") || (x86 && !strcmp(d, ".word")))
    width = 2;
  else if (!strcmp(d, ".4byte") || !strcmp(d, ".long") || !strcmp(d, ".int") || (!x86 && !strcmp(d, ".word")))
    width = 4;
  else if (!strcmp(d, ".8byte") || !strcmp(d, ".quad") || !strcmp(d, ".dword") || !strcmp(d, ".xword"))
    width = 8;
  if (width) {
    size_t count = split_arguments(rest, rest_length, args, lengths, 64);
    if (!count || count > 64) return file_fail(f, "%s needs 1 to 64 values", d);
    for (size_t i = 0; i < count; ++i)
      if (!data_value(f, args[i], lengths[i], width)) return false;
    return true;
  }
  if (!strcmp(d, ".ascii") || !strcmp(d, ".asciz") || !strcmp(d, ".string")) {
    size_t count = split_arguments(rest, rest_length, args, lengths, 64);
    if (!count || count > 64) return file_fail(f, "%s needs strings", d);
    for (size_t i = 0; i < count; ++i)
      if (!string_bytes(f, args[i], lengths[i], strcmp(d, ".ascii") != 0)) return false;
    return true;
  }
  if (!strcmp(d, ".zero") || !strcmp(d, ".space") || !strcmp(d, ".skip")) {
    size_t count = split_arguments(rest, rest_length, args, lengths, 64);
    int64_t size, fill = 0;
    if (count < 1 || count > 2) return file_fail(f, "%s needs a size", d);
    if (!file_constant(f, args[0], lengths[0], &size)) return false;
    if (count > 1 && !file_constant(f, args[1], lengths[1], &fill)) return false;
    if (size < 0) return file_fail(f, "%s size is negative", d);
    return data_fill(f, (uint64_t)size, (unsigned)fill);
  }
  if (!strcmp(d, ".fill")) {
    size_t count = split_arguments(rest, rest_length, args, lengths, 64);
    int64_t repeat, size = 1, value = 0;
    if (count < 1 || count > 3) return file_fail(f, ".fill needs a count");
    if (!file_constant(f, args[0], lengths[0], &repeat)) return false;
    if (count > 1 && !file_constant(f, args[1], lengths[1], &size)) return false;
    if (count > 2 && !file_constant(f, args[2], lengths[2], &value)) return false;
    if (repeat < 0 || size < 0 || size > 8) return file_fail(f, ".fill takes a count and a size of 0 to 8");
    if (!value) return data_fill(f, (uint64_t)(repeat * size), 0);
    for (int64_t r = 0; r < repeat; ++r) {
      unsigned char bytes[8] = {0};
      for (int64_t i = 0; i < size && i < 4; ++i) bytes[i] = (unsigned char)((uint64_t)value >> (8 * i));
      if (!data_bytes(f, bytes, (size_t)size)) return false;
    }
    return true;
  }
  if (!strcmp(d, ".align") || !strcmp(d, ".p2align") || !strcmp(d, ".balign")) {
    size_t count = split_arguments(rest, rest_length, args, lengths, 64);
    int64_t value, fill = 0;
    if (count < 1 || count > 3) return file_fail(f, "%s needs an alignment", d);
    if (!file_constant(f, args[0], lengths[0], &value)) return false;
    bool has_fill = count > 1 && lengths[1];
    if (has_fill && !file_constant(f, args[1], lengths[1], &fill)) return false;
    /* .align is in bytes on x86 and a power of two elsewhere (GNU). */
    bool power = !strcmp(d, ".p2align") || (!strcmp(d, ".align") && !x86);
    if (power && (value < 0 || value > 16)) return file_fail(f, "%s %lld is out of range", d, (long long)value);
    return data_align(f, power ? (uint64_t)1 << value : (uint64_t)value, has_fill, fill);
  }
  if (!strcmp(d, ".incbin")) {
    size_t count = split_arguments(rest, rest_length, args, lengths, 64);
    if (count < 1 || count > 3) return file_fail(f, ".incbin needs a file name");
    return data_incbin(f, args, lengths, count);
  }
  /* Accepted and without effect: debug and unwind notes, assembler options. */
  static const char *const ignored[] = {".file", ".ident", ".loc", ".addrsig", ".addrsig_sym", ".option",
                                        ".attribute", ".eabi_attribute", ".syntax", ".thumb", ".arch", ".cpu",
                                        ".fpu", ".code64", ".end_data_region", ".data_region", ".arch_extension"};
  for (size_t i = 0; i < sizeof(ignored) / sizeof(*ignored); ++i)
    if (!strcmp(d, ignored[i])) {
      if (!strcmp(d, ".syntax") && !(rest_length >= 7 && !strncmp(rest, "unified", 7)))
        return file_fail(f, ".syntax %.*s is not supported; use .syntax unified", (int)rest_length, rest);
      return true;
    }
  if (!strncmp(d, ".cfi_", 5)) return true;
  if (!strcmp(d, ".intel_syntax")) {
    if (!x86) return file_fail(f, ".intel_syntax is for x86_64");
    if (rest_length && !(rest_length == 8 && !strncmp(rest, "noprefix", 8)))
      return file_fail(f, ".intel_syntax %.*s is not supported; use noprefix", (int)rest_length, rest);
    return true;
  }
  if (!strcmp(d, ".att_syntax")) return file_fail(f, "AT&T syntax is not supported; x86_64 .S files use Intel syntax");
  if (!strcmp(d, ".thumb_func")) {
    f->thumb_func = true;
    return true;
  }
  if (!strcmp(d, ".code32") || !strcmp(d, ".code16") || !strcmp(d, ".arm") || !strcmp(d, ".code"))
    return file_fail(f, "%s is not supported: the assembler emits %s code only", d, asm_arch_name(f->arch));
  if (!strcmp(d, ".macro") || !strcmp(d, ".rept") || !strcmp(d, ".irp") || !strcmp(d, ".if") ||
      !strcmp(d, ".ifdef") || !strcmp(d, ".include"))
    return file_fail(f, "%s is not supported: .S files have no macros, conditions or includes", d);
  return file_fail(f, "unknown directive '%s'", d);
}

static bool statement(AsmFile *f, const char *text, size_t length) {
  asm_trim(&text, &length);
  /* Labels: "name:" or "1:", several allowed. */
  for (;;) {
    if (!length) return true;
    size_t n = 0;
    if (text[0] == '"') {
      n = 1;
      while (n < length && text[n] != '"') ++n;
      if (n < length) ++n;
    } else if (isdigit((unsigned char)text[0])) {
      while (n < length && isdigit((unsigned char)text[n])) ++n;
    } else {
      while (n < length && ident_char(text[n], n == 0)) ++n;
    }
    size_t colon = n;
    while (colon < length && (text[colon] == ' ' || text[colon] == '\t')) ++colon;
    if (!n || colon >= length || text[colon] != ':' || (colon + 1 < length && text[colon + 1] == ':')) break;
    const char *name = text;
    size_t name_length = n;
    if (name[0] == '"') { ++name; name_length -= name_length >= 2 ? 2 : name_length; }
    if (!define_label(f, name, name_length)) return false;
    text += colon + 1;
    length -= colon + 1;
    asm_trim(&text, &length);
  }
  size_t m = 0;
  while (m < length && !isspace((unsigned char)text[m]) && text[m] != '=') ++m;
  const char *rest = text + m;
  size_t rest_length = length - m;
  asm_trim(&rest, &rest_length);
  /* name = value */
  if (rest_length && rest[0] == '=' && (rest_length < 2 || rest[1] != '=')) {
    if (f->pass == 1) return true;
    char buffer[512];
    int written = snprintf(buffer, sizeof(buffer), "%.*s, %.*s", (int)m, text, (int)(rest_length - 1), rest + 1);
    if (written < 0 || (size_t)written >= sizeof(buffer)) return file_fail(f, "line too long");
    return directive(f, ".set", 4, buffer, (size_t)written);
  }
  if (text[0] == '.' && m > 1 && isalnum((unsigned char)text[1])) return directive(f, text, m, rest, rest_length);
  if (f->pass == 1) return true;
  FileSection *s = section_now(f);
  if (!s) return false;
  if (!(s->flags & FILE_SHF_EXEC)) return file_fail(f, "instruction in %s, which is not code; put it in .text", s->name);
  /* The instruction: constants folded, then the table. */
  char folded[1024];
  size_t mnemonic = 0;
  while (mnemonic < length && !isspace((unsigned char)text[mnemonic])) ++mnemonic;
  /* "lock cmpxchg ..." and "rep stosb": the prefix and the mnemonic stay. */
  if (word_at(text, length, "lock") || word_at(text, length, "rep")) {
    mnemonic += 1;
    while (mnemonic < length && isspace((unsigned char)text[mnemonic])) ++mnemonic;
    while (mnemonic < length && !isspace((unsigned char)text[mnemonic])) ++mnemonic;
  }
  if (mnemonic >= sizeof(folded)) return file_fail(f, "line too long");
  memcpy(folded, text, mnemonic);
  if (!fold_operands(f, text + mnemonic, length - mnemonic, folded + mnemonic, sizeof(folded) - mnemonic)) return false;
  AsmFileLabels labels = {find_label, f};
  int next_hole = 0;
  size_t align = f->arch == ASM_X86_64 ? 1 : f->arch == ASM_THUMB ? 2 : 4;
  if (s->align < align) s->align = align;
  if (!asm_parse_piece(&s->block, f->ops, folded, strlen(folded), f->line, NULL, 0, &next_hole, &labels)) {
    file_fail(f, "%s", s->block.error);
    return false;
  }
  return true;
}

/* Runs one pass over the text: comments removed, statements split at ';'
   (and '\n'), cpp lines refused. */
static bool file_pass(AsmFile *f, const char *text, size_t length) {
  f->current = f->previous = -1;
  f->depth = 0;
  f->line = 1;
  f->thumb_func = false;
  char buffer[4096];
  size_t used = 0;
  bool block_comment = false, quoted = false;
  for (size_t i = 0; i <= length; ++i) {
    char c = i < length ? text[i] : '\n';
    if (block_comment) {
      if (c == '*' && i + 1 < length && text[i + 1] == '/') { block_comment = false; ++i; }
      else if (c == '\n') ++f->line;
      continue;
    }
    if (!quoted && c == '/' && i + 1 < length && text[i + 1] == '*') { block_comment = true; ++i; continue; }
    if (quoted && c == '\\' && i + 1 < length) {
      if (used + 2 >= sizeof(buffer)) return file_fail(f, "line too long");
      buffer[used++] = c;
      buffer[used++] = text[++i];
      continue;
    }
    if (c == '"' && !(f->ops->comment == '"')) quoted = !quoted;
    bool comment = !quoted && ((c == '/' && i + 1 < length && text[i + 1] == '/') || (f->ops->comment && c == f->ops->comment) ||
                               (c == '#' && used == 0));
    if (comment) {
      /* "#include" and friends are cpp, which .S files do not run. */
      if (c == '#') {
        size_t k = i + 1;
        while (k < length && (text[k] == ' ' || text[k] == '\t')) ++k;
        static const char *const cpp[] = {"include", "define", "if", "ifdef", "ifndef", "else", "elif", "endif",
                                          "undef", "error", "pragma"};
        for (size_t w = 0; w < sizeof(cpp) / sizeof(*cpp); ++w) {
          size_t n = strlen(cpp[w]);
          if (k + n <= length && !strncmp(text + k, cpp[w], n) && (k + n == length || !isalnum((unsigned char)text[k + n])))
            return file_fail(f, "#%s: .S files are not run through the C preprocessor", cpp[w]);
        }
      }
      while (i < length && text[i] != '\n') ++i;
      c = '\n';
    }
    if (c == '\n' || (c == ';' && !quoted)) {
      buffer[used] = 0;
      bool ok = statement(f, buffer, used);
      used = 0;
      if (!ok) return false;
      if (c == '\n') {
        ++f->line;
        quoted = false;
      }
      /* .end stops the file. */
      continue;
    }
    if (used + 1 >= sizeof(buffer)) return file_fail(f, "line too long");
    buffer[used++] = c;
  }
  return true;
}

/* --- the object --------------------------------------------------------- */
typedef struct {
  unsigned char *bytes;
  size_t count, capacity;
  bool failed;
} FileBytes;
static void put(FileBytes *b, const void *data, size_t n) {
  if (b->failed) return;
  while (b->count + n > b->capacity) {
    size_t capacity = b->capacity ? b->capacity * 2 : 4096;
    unsigned char *grown = realloc(b->bytes, capacity);
    if (!grown) { b->failed = true; return; }
    b->bytes = grown;
    b->capacity = capacity;
  }
  if (data) memcpy(b->bytes + b->count, data, n);
  else memset(b->bytes + b->count, 0, n);
  b->count += n;
}
static void put_align(FileBytes *b, size_t align) {
  while (b->count % align) put(b, NULL, 1);
}
static void le(unsigned char *at, uint64_t value, unsigned n) {
  for (unsigned i = 0; i < n; ++i) at[i] = (unsigned char)(value >> (8 * i));
}
static uint32_t elf_relocation(AsmArch arch, uint8_t kind) {
  (void)arch;
  switch (kind) {
  case ASM_RELOC_X86_PC32: return 2;
  case ASM_RELOC_X86_PLT32: return 4;
  case ASM_RELOC_X86_64: return 1;
  case ASM_RELOC_X86_32: return 10;
  case ASM_RELOC_A64_CALL26: return 283;
  case ASM_RELOC_A64_JUMP26: return 282;
  case ASM_RELOC_A64_ADR_PAGE21: return 275;
  case ASM_RELOC_A64_ADD_LO12: return 277;
  case ASM_RELOC_A64_ABS64: return 257;
  case ASM_RELOC_A64_ABS32: return 258;
  case ASM_RELOC_RV_CALL: return 19;
  case ASM_RELOC_RV_JAL: return 17;
  case ASM_RELOC_RV_BRANCH: return 16;
  case ASM_RELOC_RV_PCREL_HI20: return 23;
  case ASM_RELOC_RV_PCREL_LO12_I: return 24;
  case ASM_RELOC_RV_PCREL_LO12_S: return 25;
  case ASM_RELOC_RV_HI20: return 26;
  case ASM_RELOC_RV_LO12_I: return 27;
  case ASM_RELOC_RV_64: return 2;
  case ASM_RELOC_RV_32: return 1;
  case ASM_RELOC_ARM_THM_CALL: return 10;
  case ASM_RELOC_ARM_THM_JUMP24: return 30;
  case ASM_RELOC_ARM_ABS32: return 2;
  case ASM_RELOC_ARM_THM_MOVW: return 47;
  case ASM_RELOC_ARM_THM_MOVT: return 48;
  default: return 0;
  }
}
typedef struct {
  uint64_t offset;
  uint32_t type, symbol;
  int64_t addend;
} FileRela;
typedef struct {
  char *name;
  int section;
  uint64_t value, size;
  uint8_t info, other;
} FileElfSymbol;

static bool write_object(AsmFile *f, uint16_t machine, uint32_t flags, unsigned char **object, size_t *object_size) {
  /* The symbol table: null, section symbols, locals (named labels, the
     auipc places PC-relative low parts refer to), then globals. */
  size_t fixups = 0;
  for (size_t i = 0; i < f->section_count; ++i) {
    fixups += f->sections[i].out.fixup_count;
    /* Names only instructions use are undefined symbols. */
    for (size_t r = 0; r < f->sections[i].out.fixup_count; ++r) {
      const char *name = f->sections[i].out.fixups[r].symbol;
      if (name[0] && file_symbol(f, name, strlen(name), true) < 0) return false;
    }
  }
  size_t table_capacity = 1 + 2 * f->section_count + f->symbol_count + fixups;
  FileElfSymbol *table = calloc(table_capacity, sizeof(*table));
  size_t table_count = 1, first_global = 1;
  FileRela **relas = calloc(f->section_count ? f->section_count : 1, sizeof(*relas));
  size_t *rela_counts = calloc(f->section_count ? f->section_count : 1, sizeof(*rela_counts));
  bool ok = table && relas && rela_counts;
  for (size_t i = 0; ok && i < f->section_count; ++i) {
    f->sections[i].symbol = (uint32_t)table_count;
    table[table_count++] = (FileElfSymbol){NULL, (int)i, 0, 0, 3 /* STB_LOCAL, STT_SECTION */, 0};
  }
  for (int pass = 0; ok && pass < 3; ++pass) {
    if (pass == 1) {
      /* A PC-relative low part names the place of its auipc. */
      for (size_t si = 0; ok && si < f->section_count; ++si)
        for (size_t r = 0; ok && r < f->sections[si].out.fixup_count; ++r) {
          const AsmFixup *x = &f->sections[si].out.fixups[r];
          if (x->symbol[0]) continue;
          char *name = malloc(40);
          if (!name) { ok = false; break; }
          snprintf(name, 40, ".Lpcrel_hi%zu_%lld", si, (long long)x->addend);
          table[table_count++] = (FileElfSymbol){name, (int)si, (uint64_t)x->addend, 0, 0, 0};
        }
      /* Arm mapping symbols: each code section is Thumb from its start. */
      for (size_t si = 0; ok && f->arch == ASM_THUMB && si < f->section_count; ++si)
        if (f->sections[si].flags & FILE_SHF_EXEC) {
          char *name = malloc(40);
          if (!name) { ok = false; break; }
          strcpy(name, ".Lpcrel_hi$t");
          table[table_count++] = (FileElfSymbol){name, (int)si, 0, 0, 0, 0};
        }
      first_global = table_count;
      continue;
    }
    for (size_t i = 0; i < f->symbol_count; ++i) {
      FileSymbol *s = &f->symbols[i];
      if (s->equ) continue;
      bool global = s->binding != 0;
      if (!s->defined && !global) {
        /* Referenced only: an undefined global. */
        bool used = false;
        for (size_t k = 0; k < f->section_count && !used; ++k)
          for (size_t r = 0; r < f->sections[k].out.fixup_count && !used; ++r)
            used = !strcmp(f->sections[k].out.fixups[r].symbol, s->name);
        if (!used) continue;
        global = true;
      }
      if (global != (pass == 2)) continue;
      if (!global && !strncmp(s->name, ".L", 2)) continue;
      uint64_t size = s->sized ? (uint64_t)s->size : 0;
      if (s->sized && s->size_plus >= 0)
        size = (uint64_t)(f->symbols[s->size_plus].value - f->symbols[s->size_minus].value + s->size);
      uint8_t binding = global ? (s->binding == 2 ? 2 : 1) : 0;
      s->elf_index = (uint32_t)table_count;
      s->emitted = true;
      uint64_t value = s->defined ? (uint64_t)s->value : 0;
      if (f->arch == ASM_THUMB && s->type == 2 && s->defined) value |= 1;
      table[table_count++] = (FileElfSymbol){s->name, s->defined ? s->section : -1, value, size,
                                             (uint8_t)(binding << 4 | s->type), s->visibility};
    }
  }
  for (size_t si = 0; ok && si < f->section_count; ++si) {
    FileSection *s = &f->sections[si];
    if (!s->out.fixup_count) continue;
    relas[si] = calloc(s->out.fixup_count, sizeof(**relas));
    if (!relas[si]) { ok = false; break; }
    for (size_t r = 0; ok && r < s->out.fixup_count; ++r) {
      const AsmFixup *x = &s->out.fixups[r];
      FileRela *rela = &relas[si][rela_counts[si]++];
      rela->offset = x->offset;
      rela->type = elf_relocation(f->arch, x->kind);
      rela->addend = x->addend;
      if (!rela->type) {
        snprintf(f->error, f->error_capacity, "%s: error: relocation kind %u has no ELF type", f->path, x->kind);
        ok = false;
        break;
      }
      if (!x->symbol[0]) {
        char name[40];
        snprintf(name, sizeof(name), ".Lpcrel_hi%zu_%lld", si, (long long)x->addend);
        for (size_t k = 1; k < first_global; ++k)
          if (table[k].name && !strcmp(table[k].name, name)) rela->symbol = (uint32_t)k;
        rela->addend = 0;
        continue;
      }
      int index = file_symbol(f, x->symbol, strlen(x->symbol), false);
      if (index < 0 || f->symbols[index].equ) {
        snprintf(f->error, f->error_capacity, "%s: error: '%s' cannot be relocated against", f->path, x->symbol);
        ok = false;
        break;
      }
      FileSymbol *target = &f->symbols[index];
      if (target->emitted && (target->binding || !target->defined || f->arch == ASM_THUMB)) {
        rela->symbol = target->elf_index;
      } else {
        rela->symbol = f->sections[target->section].symbol;
        rela->addend += target->value;
      }
    }
  }
  if (!ok) {
    if (!f->error[0]) snprintf(f->error, f->error_capacity, "%s: error: out of memory", f->path);
    goto done;
  }
  /* Section numbers: null, each section, its .rela, then .symtab, .strtab, .shstrtab. */
  uint32_t next = 1;
  for (size_t i = 0; i < f->section_count; ++i) {
    f->sections[i].elf_index = next++;
    f->sections[i].rela_index = rela_counts[i] ? next++ : 0;
  }
  uint32_t symtab = next++, strtab = next++, shstrtab = next++;
  FileBytes strings = {0}, names = {0}, out = {0};
  put(&strings, NULL, 1);
  put(&names, NULL, 1);
  uint32_t *name_at = calloc(next, sizeof(*name_at));
  if (!name_at) { ok = false; goto done; }
  for (size_t i = 0; i < f->section_count; ++i) {
    FileSection *s = &f->sections[i];
    name_at[s->elf_index] = (uint32_t)names.count;
    put(&names, s->name, strlen(s->name) + 1);
    if (s->rela_index) {
      name_at[s->rela_index] = (uint32_t)names.count;
      put(&names, ".rela", 5);
      put(&names, s->name, strlen(s->name) + 1);
    }
  }
  name_at[symtab] = (uint32_t)names.count;
  put(&names, ".symtab", 8);
  name_at[strtab] = (uint32_t)names.count;
  put(&names, ".strtab", 8);
  name_at[shstrtab] = (uint32_t)names.count;
  put(&names, ".shstrtab", 10);
  /* Header, then each section's bytes. */
  put(&out, NULL, 64);
  uint64_t *offsets = calloc(next, sizeof(*offsets)), *sizes = calloc(next, sizeof(*sizes));
  if (!offsets || !sizes) { free(offsets); free(sizes); free(name_at); ok = false; goto done; }
  for (size_t i = 0; i < f->section_count; ++i) {
    FileSection *s = &f->sections[i];
    size_t align = s->align > 16 ? 16 : (size_t)s->align;
    put_align(&out, align ? align : 1);
    offsets[s->elf_index] = out.count;
    sizes[s->elf_index] = s->out.count;
    if (s->type != FILE_SHT_NOBITS) put(&out, s->out.bytes, s->out.count);
    if (s->rela_index) {
      put_align(&out, 8);
      offsets[s->rela_index] = out.count;
      sizes[s->rela_index] = rela_counts[i] * 24;
      for (size_t r = 0; r < rela_counts[i]; ++r) {
        unsigned char entry[24];
        le(entry, relas[i][r].offset, 8);
        le(entry + 8, (uint64_t)relas[i][r].symbol << 32 | relas[i][r].type, 8);
        le(entry + 16, (uint64_t)relas[i][r].addend, 8);
        put(&out, entry, 24);
      }
    }
  }
  put_align(&out, 8);
  offsets[symtab] = out.count;
  for (size_t i = 0; i < table_count; ++i) {
    unsigned char entry[24] = {0};
    if (table[i].name) {
      /* ".Lpcrel_hi$t" is the mapping symbol "$t" (the prefix marks names this function owns). */
      const char *name = !strcmp(table[i].name, ".Lpcrel_hi$t") ? "$t" : table[i].name;
      le(entry, strings.count, 4);
      put(&strings, name, strlen(name) + 1);
    }
    entry[4] = table[i].info;
    entry[5] = table[i].other;
    uint16_t shndx = i == 0 ? 0 : table[i].section >= 0 ? (uint16_t)f->sections[table[i].section].elf_index : 0;
    le(entry + 6, shndx, 2);
    le(entry + 8, table[i].value, 8);
    le(entry + 16, table[i].size, 8);
    put(&out, entry, 24);
  }
  sizes[symtab] = table_count * 24;
  offsets[strtab] = out.count;
  sizes[strtab] = strings.count;
  put(&out, strings.bytes, strings.count);
  offsets[shstrtab] = out.count;
  sizes[shstrtab] = names.count;
  put(&out, names.bytes, names.count);
  put_align(&out, 8);
  uint64_t headers = out.count;
  put(&out, NULL, (size_t)next * 64);
  if (out.failed || strings.failed || names.failed) {
    ok = false;
  } else {
    unsigned char *h = out.bytes;
    memcpy(h, "\x7f" "ELF", 4);
    h[4] = 2;
    h[5] = 1;
    h[6] = 1;
    le(h + 16, 1, 2);           /* ET_REL */
    le(h + 18, machine, 2);
    le(h + 20, 1, 4);
    le(h + 40, headers, 8);
    le(h + 48, flags, 4);
    le(h + 52, 64, 2);
    le(h + 58, 64, 2);
    le(h + 60, next, 2);
    le(h + 62, shstrtab, 2);
    for (uint32_t i = 1; i < next; ++i) {
      unsigned char *s = out.bytes + headers + (size_t)i * 64;
      le(s, name_at[i], 4);
      le(s + 24, offsets[i], 8);
      le(s + 32, sizes[i], 8);
    }
    for (size_t i = 0; i < f->section_count; ++i) {
      FileSection *s = &f->sections[i];
      unsigned char *e = out.bytes + headers + (size_t)s->elf_index * 64;
      le(e + 4, s->type, 4);
      le(e + 8, s->flags, 8);
      le(e + 48, s->align, 8);
      if (s->rela_index) {
        unsigned char *r = out.bytes + headers + (size_t)s->rela_index * 64;
        le(r + 4, 4, 4);        /* SHT_RELA */
        le(r + 8, 0x40, 8);     /* SHF_INFO_LINK */
        le(r + 40, symtab, 4);
        le(r + 44, s->elf_index, 4);
        le(r + 48, 8, 8);
        le(r + 56, 24, 8);
      }
    }
    unsigned char *e = out.bytes + headers + (size_t)symtab * 64;
    le(e + 4, 2, 4);
    le(e + 40, strtab, 4);
    le(e + 44, first_global, 4);
    le(e + 48, 8, 8);
    le(e + 56, 24, 8);
    le(out.bytes + headers + (size_t)strtab * 64 + 4, 3, 4);
    le(out.bytes + headers + (size_t)strtab * 64 + 48, 1, 8);
    le(out.bytes + headers + (size_t)shstrtab * 64 + 4, 3, 4);
    le(out.bytes + headers + (size_t)shstrtab * 64 + 48, 1, 8);
  }
  free(offsets);
  free(sizes);
  free(name_at);
  free(strings.bytes);
  free(names.bytes);
  if (ok) {
    *object = out.bytes;
    *object_size = out.count;
  } else {
    free(out.bytes);
    if (!f->error[0]) snprintf(f->error, f->error_capacity, "%s: error: out of memory", f->path);
  }
done:
  if (table)
    for (size_t i = 0; i < table_count; ++i)
      if (table[i].name && !strncmp(table[i].name, ".Lpcrel_hi", 10)) free(table[i].name);
  free(table);
  for (size_t i = 0; relas && i < f->section_count; ++i) free(relas[i]);
  free(relas);
  free(rela_counts);
  return ok;
}

bool asm_assemble_file(AsmArch arch, uint32_t elf_flags, const char *path, const char *text, size_t length,
                       unsigned char **object, size_t *object_size, char *error, size_t capacity) {
  *object = NULL;
  *object_size = 0;
  error[0] = 0;
  AsmFile f;
  memset(&f, 0, sizeof(f));
  f.arch = arch;
  f.ops = asm_ops_for(arch);
  f.path = path;
  f.error = error;
  f.error_capacity = capacity;
  f.next_number = 1000000;
  if (!f.ops) {
    snprintf(error, capacity, "%s: error: no assembler for this target", path);
    return false;
  }
  bool ok = true;
  for (f.pass = 1; ok && f.pass <= 2; ++f.pass) {
    f.next_number = 1000000;
    ok = file_pass(&f, text, length);
  }
  /* Every symbol a jump or value names must exist somewhere: labels are
     in this file, the rest are undefined (resolved by the link). */
  for (size_t i = 0; ok && i < f.section_count; ++i) {
    FileSection *s = &f.sections[i];
    s->block.data = s->data;
    if (!asm_check_jumps(&s->block, "section")) {
      f.line = s->block.error_line;
      file_fail(&f, "%s", s->block.error);
      ok = false;
      break;
    }
    char message[256];
    if (!asm_encode_layout(&s->block, NULL, &s->out, message, sizeof(message), &s->offsets)) {
      snprintf(error, capacity, "%s: error: %s", path, message);
      ok = false;
    }
  }
  /* Label offsets, then differences of labels. */
  for (size_t i = 0; ok && i < f.symbol_count; ++i) {
    FileSymbol *s = &f.symbols[i];
    if (!s->defined || s->equ || s->section < 0) continue;
    s->value = f.sections[s->section].offsets[s->index];
  }
  for (size_t i = 0; ok && i < f.patch_count; ++i) {
    FilePatch *p = &f.patches[i];
    FileSymbol *plus = &f.symbols[p->plus], *minus = &f.symbols[p->minus];
    f.line = p->line;
    if (!plus->defined || !minus->defined || plus->section != minus->section)
      ok = file_fail(&f, "%s - %s: both must be labels of one section in this file", plus->name, minus->name);
    else {
      FileSection *s = &f.sections[p->section];
      int64_t value = plus->value - minus->value + p->constant;
      le(s->out.bytes + s->offsets[p->item], (uint64_t)value, p->width);
    }
  }
  for (size_t i = 0; ok && i < f.symbol_count; ++i) {
    FileSymbol *s = &f.symbols[i];
    if (s->sized && s->size_plus >= 0 &&
        (!f.symbols[s->size_plus].defined || !f.symbols[s->size_minus].defined ||
         f.symbols[s->size_plus].section != f.symbols[s->size_minus].section))
      ok = file_fail(&f, ".size of %s is not a difference of labels in one section", s->name);
    if (s->binding && !s->defined && s->label_seen) ok = file_fail(&f, "'%s' is not defined", s->name);
  }
  static const uint16_t machines[] = {62, 183, 243, 243, 40};
  if (ok) {
    unsigned char *wide = NULL;
    size_t wide_size = 0;
    ok = write_object(&f, machines[arch], elf_flags, &wide, &wide_size);
    if (ok && (arch == ASM_RISCV32 || arch == ASM_THUMB)) {
      uint8_t *narrow = NULL;
      size_t narrow_size = 0;
      ok = dyn_elf_narrow(wide, wide_size, &narrow, &narrow_size);
      free(wide);
      wide = narrow;
      wide_size = narrow_size;
      if (!ok) snprintf(error, capacity, "%s: error: the object does not fit ELF32", path);
    }
    *object = wide;
    *object_size = wide_size;
  }
  for (size_t i = 0; i < f.symbol_count; ++i) free(f.symbols[i].name);
  free(f.symbols);
  for (size_t i = 0; i < f.section_count; ++i) {
    free(f.sections[i].name);
    free(f.sections[i].data);
    free(f.sections[i].offsets);
    asm_block_free(&f.sections[i].block);
    asm_output_free(&f.sections[i].out);
  }
  free(f.sections);
  free(f.patches);
  return ok;
}
