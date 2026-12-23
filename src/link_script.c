#include "link_elf_internal.h"

/* Bare-metal linker scripts (DynLinkOptions.script, --linker-script): the
   subset kernels use, laid out by this linker. ENTRY, MEMORY, SECTIONS with
   output sections (an address, AT(), ALIGN(), > REGION, AT> REGION), input
   section patterns with * and ?, KEEP, /DISCARD/, symbol assignments,
   PROVIDE and the location counter; expressions with ORIGIN, LENGTH,
   ALIGN, ADDR, SIZEOF, LOADADDR, MIN, MAX and C operators. Input sections
   no pattern takes (orphans) follow the output section with the same
   flags, as lld places them. Anything else is an error naming the line. */

enum { SCRIPT_INPUT, SCRIPT_ASSIGN, SCRIPT_OUTPUT };
static bool script_evaluate(Linker *linker, LinkScript *script, const char *text, uint64_t dot, bool dot_known,
                            uint64_t *value, unsigned line);
typedef struct {
  char *name;
  uint64_t origin, length, cursor;
} ScriptRegion;
typedef struct ScriptItem {
  int kind;
  unsigned line;
  /* SCRIPT_INPUT: file pattern and section patterns. */
  char *file;
  char **patterns;
  size_t pattern_count;
  bool keep;
  LinkSection **sections;
  size_t section_count, section_capacity;
  /* SCRIPT_ASSIGN: symbol ("." for the location counter), operator ('='
     or the arithmetic of "+=") and expression text. */
  char *symbol, *expression;
  char op;
  bool provide;
  /* SCRIPT_OUTPUT */
  char *name, *address, *lma, *align;
  int region, lma_region;
  bool discard, orphan;
  struct ScriptItem *items;
  size_t item_count, item_capacity;
  int output; /* index in linker->extra, or -1 */
  uint64_t start, size, load;
  bool placed;
} ScriptItem;
struct LinkScript {
  char *path, *text;
  char *entry;
  ScriptRegion regions[16];
  size_t region_count;
  ScriptItem *statements;
  size_t count, capacity;
};

typedef struct {
  Linker *linker;
  LinkScript *script;
  const char *at, *end;
  unsigned line;
} ScriptParser;

static bool script_fail(ScriptParser *p, const char *message, const char *detail) {
  char text[400];
  snprintf(text, sizeof(text), "%s:%u: %s%s", p->script->path, p->line, message, detail);
  return link_elf_fail(p->linker, "%s%s", text, "");
}
static void script_space(ScriptParser *p) {
  for (;;) {
    while (p->at < p->end && isspace((unsigned char)*p->at)) {
      if (*p->at == '\n') ++p->line;
      ++p->at;
    }
    if (p->at + 1 < p->end && p->at[0] == '/' && p->at[1] == '*') {
      p->at += 2;
      while (p->at + 1 < p->end && !(p->at[0] == '*' && p->at[1] == '/')) {
        if (*p->at == '\n') ++p->line;
        ++p->at;
      }
      p->at = p->at + 2 <= p->end ? p->at + 2 : p->end;
      continue;
    }
    return;
  }
}
static bool script_peek(ScriptParser *p, char c) {
  script_space(p);
  return p->at < p->end && *p->at == c;
}
static bool script_take(ScriptParser *p, char c) {
  if (!script_peek(p, c)) return false;
  ++p->at;
  return true;
}
static bool script_expect(ScriptParser *p, char c) {
  if (script_take(p, c)) return true;
  char want[4] = {'\'', c, '\'', 0};
  return script_fail(p, "expected ", want);
}
/* A name or pattern: section names, symbols and globs share one spelling. */
static bool name_char(char c) {
  return isalnum((unsigned char)c) || c == '_' || c == '.' || c == '$' || c == '*' || c == '?' || c == '-' ||
         c == '[' || c == ']' || c == '/' || c == '~' || c == '!' || c == '@';
}
static char *script_word(ScriptParser *p) {
  script_space(p);
  const char *start = p->at;
  if (p->at < p->end && *p->at == '"') {
    ++p->at;
    start = p->at;
    while (p->at < p->end && *p->at != '"') ++p->at;
    char *word = link_elf_keep_string(p->linker, start, (size_t)(p->at - start));
    if (p->at < p->end) ++p->at;
    return word;
  }
  /* "/DISCARD/" and patterns may contain '/', but a comment starts one. */
  while (p->at < p->end && name_char(*p->at) && !(p->at[0] == '/' && p->at + 1 < p->end && p->at[1] == '*'))
    ++p->at;
  if (p->at == start) return NULL;
  return link_elf_keep_string(p->linker, start, (size_t)(p->at - start));
}
/* Expression text up to a top-level terminator, kept for evaluation. */
static char *script_expression(ScriptParser *p, const char *stops) {
  script_space(p);
  const char *start = p->at;
  int depth = 0;
  while (p->at < p->end) {
    char c = *p->at;
    if (!depth && strchr(stops, c)) break;
    if (c == '(') ++depth;
    else if (c == ')') {
      if (!depth) break;
      --depth;
    } else if (c == '\n') ++p->line;
    ++p->at;
  }
  const char *end = p->at;
  while (end > start && isspace((unsigned char)end[-1])) --end;
  if (end == start) {
    script_fail(p, "expected an expression", "");
    return NULL;
  }
  return link_elf_keep_string(p->linker, start, (size_t)(end - start));
}
static bool script_grow(ScriptParser *p, void **items, size_t *capacity, size_t count, size_t size) {
  if (link_elf_grow(items, capacity, count, size)) return true;
  return script_fail(p, "out of memory", "");
}
/* symbol = expr; symbol += expr; PROVIDE(symbol = expr); with the name read. */
static bool script_assignment(ScriptParser *p, char *name, ScriptItem *item) {
  memset(item, 0, sizeof(*item));
  item->kind = SCRIPT_ASSIGN;
  item->line = p->line;
  bool provide = !strcmp(name, "PROVIDE") || !strcmp(name, "PROVIDE_HIDDEN");
  if (provide) {
    if (!script_expect(p, '(')) return false;
    name = script_word(p);
    if (!name) return script_fail(p, "PROVIDE needs a symbol", "");
  }
  item->symbol = name;
  item->provide = provide;
  script_space(p);
  item->op = '=';
  if (p->at + 1 < p->end && strchr("+-*/&|", p->at[0]) && p->at[1] == '=') {
    item->op = p->at[0];
    p->at += 2;
  } else if (!script_expect(p, '=')) return false;
  item->expression = script_expression(p, provide ? ")" : ";");
  if (!item->expression) return false;
  if (provide && !script_expect(p, ')')) return false;
  script_take(p, ';');
  if (provide && !strcmp(name, ".")) return script_fail(p, "PROVIDE cannot assign '.'", "");
  return true;
}
static bool script_patterns(ScriptParser *p, ScriptItem *item) {
  if (!script_expect(p, '(')) return false;
  while (!script_peek(p, ')')) {
    char *word = script_word(p);
    if (!word) return script_fail(p, "expected a section pattern", "");
    if (!strcmp(word, "EXCLUDE_FILE") || !strncmp(word, "SORT", 4))
      return script_fail(p, word, " is not supported in Dyn's linker scripts");
    if (!script_grow(p, (void **)&item->patterns, &item->section_capacity, item->pattern_count, sizeof(char *)))
      return false;
    item->patterns[item->pattern_count++] = word;
    script_take(p, ',');
  }
  item->section_capacity = 0;
  return script_expect(p, ')');
}
static int script_region(ScriptParser *p, const char *name) {
  for (size_t i = 0; i < p->script->region_count; ++i)
    if (!strcmp(p->script->regions[i].name, name)) return (int)i;
  script_fail(p, "no MEMORY region is named ", name);
  return -1;
}
static bool script_output(ScriptParser *p, char *name, ScriptItem *out) {
  memset(out, 0, sizeof(*out));
  out->kind = SCRIPT_OUTPUT;
  out->line = p->line;
  out->name = name;
  out->region = out->lma_region = -1;
  out->output = -1;
  out->discard = !strcmp(name, "/DISCARD/");
  if (!script_peek(p, ':')) {
    out->address = script_expression(p, ":");
    if (!out->address) return false;
  }
  if (!script_expect(p, ':')) return false;
  for (;;) {
    script_space(p);
    const char *save = p->at;
    unsigned line = p->line;
    char *word = script_word(p);
    if (!word) break;
    if (!strcmp(word, "AT") || !strcmp(word, "ALIGN") || !strcmp(word, "SUBALIGN")) {
      if (!script_expect(p, '(')) return false;
      char *expression = script_expression(p, ")");
      if (!expression || !script_expect(p, ')')) return false;
      if (!strcmp(word, "AT")) out->lma = expression;
      else if (!strcmp(word, "ALIGN")) out->align = expression;
      else return script_fail(p, "SUBALIGN is not supported", "");
      continue;
    }
    if (!strcmp(word, "NOLOAD") || !strcmp(word, "(NOLOAD)")) return script_fail(p, "(NOLOAD) is not supported", "");
    p->at = save;
    p->line = line;
    break;
  }
  if (!script_expect(p, '{')) return false;
  while (!script_take(p, '}')) {
    if (p->at >= p->end) return script_fail(p, "missing '}' of output section ", name);
    if (script_take(p, ';')) continue;
    unsigned line = p->line;
    char *word = script_word(p);
    if (!word) return script_fail(p, "unexpected text in output section ", name);
    if (!script_grow(p, (void **)&out->items, &out->item_capacity, out->item_count, sizeof(*out->items))) return false;
    ScriptItem *item = &out->items[out->item_count];
    script_space(p);
    bool assign = !strcmp(word, "PROVIDE") || !strcmp(word, "PROVIDE_HIDDEN") ||
                  (p->at < p->end && (*p->at == '=' || (p->at + 1 < p->end && p->at[1] == '=' && strchr("+-*/&|", *p->at))));
    if (assign) {
      if (!script_assignment(p, word, item)) return false;
      ++out->item_count;
      continue;
    }
    memset(item, 0, sizeof(*item));
    item->kind = SCRIPT_INPUT;
    item->line = line;
    if (!strcmp(word, "KEEP")) {
      item->keep = true;
      if (!script_expect(p, '(')) return false;
      word = script_word(p);
      if (!word) return script_fail(p, "KEEP needs input sections", "");
    }
    if (!strcmp(word, "BYTE") || !strcmp(word, "SHORT") || !strcmp(word, "LONG") || !strcmp(word, "QUAD") ||
        !strcmp(word, "FILL") || !strncmp(word, "SORT", 4) || !strcmp(word, "CREATE_OBJECT_SYMBOLS") ||
        !strcmp(word, "INCLUDE") || !strcmp(word, "EXCLUDE_FILE"))
      return script_fail(p, word, " is not supported in Dyn's linker scripts");
    item->file = word;
    if (!script_peek(p, '(')) {
      /* A bare section name: GNU reads it as a file name; say what it is. */
      return script_fail(p, "expected a file pattern and (sections), as in *(", word);
    }
    if (!script_patterns(p, item)) return false;
    if (item->keep && !script_expect(p, ')')) return false;
    ++out->item_count;
  }
  /* > REGION, AT > REGION, :phdr, =fill */
  for (;;) {
    if (script_take(p, '>')) {
      char *region = script_word(p);
      if (!region) return script_fail(p, "expected a region after '>'", "");
      if ((out->region = script_region(p, region)) < 0) return false;
      continue;
    }
    script_space(p);
    if (p->at + 1 < p->end && p->at[0] == 'A' && p->at[1] == 'T') {
      const char *save = p->at;
      p->at += 2;
      if (script_take(p, '>')) {
        char *region = script_word(p);
        if (!region) return script_fail(p, "expected a region after 'AT>'", "");
        if ((out->lma_region = script_region(p, region)) < 0) return false;
        continue;
      }
      p->at = save;
    }
    if (script_peek(p, ':') || script_peek(p, '=')) return script_fail(p, "program headers and fills are not supported", "");
    break;
  }
  script_take(p, ';');
  return true;
}
/* GNU keywords outside the subset: an error rather than a misreading. */
static bool script_unsupported(const char *word) {
  static const char *const words[] = {"INCLUDE", "INSERT", "OVERLAY", "PHDRS", "ASSERT", "VERSION", "NOCROSSREFS",
                                      "OUTPUT", "INPUT", "GROUP", "SEARCH_DIR", "STARTUP", "TARGET", "REGION_ALIAS",
                                      "FORCE_COMMON_ALLOCATION", "HIDDEN", "CONSTRUCTORS", "CREATE_OBJECT_SYMBOLS",
                                      "AS_NEEDED", "EXTERN", "SECTIONS_ALIAS"};
  for (size_t i = 0; i < sizeof(words) / sizeof(*words); ++i)
    if (!strcmp(word, words[i])) return true;
  return false;
}
static bool script_parse(ScriptParser *p) {
  LinkScript *script = p->script;
  while (script_space(p), p->at < p->end) {
    if (script_take(p, ';')) continue;
    char *word = script_word(p);
    if (!word) return script_fail(p, "unexpected text", "");
    if (!strcmp(word, "ENTRY")) {
      if (!script_expect(p, '(')) return false;
      script->entry = script_word(p);
      if (!script->entry || !script_expect(p, ')')) return script_fail(p, "ENTRY needs a symbol", "");
      continue;
    }
    if (!strcmp(word, "OUTPUT_ARCH") || !strcmp(word, "OUTPUT_FORMAT")) {
      /* Accepted and checked by nothing: the inputs decide. */
      if (!script_expect(p, '(')) return false;
      if (!script_expression(p, ")") || !script_expect(p, ')')) return false;
      continue;
    }
    if (!strcmp(word, "MEMORY")) {
      if (!script_expect(p, '{')) return false;
      while (!script_take(p, '}')) {
        if (p->at >= p->end) return script_fail(p, "missing '}' of MEMORY", "");
        char *name = script_word(p);
        if (!name) return script_fail(p, "expected a region name", "");
        if (script_take(p, '(')) {
          while (p->at < p->end && *p->at != ')') ++p->at;
          if (!script_expect(p, ')')) return false;
        }
        if (!script_expect(p, ':')) return false;
        if (script->region_count == 16) return script_fail(p, "more than 16 MEMORY regions", "");
        ScriptRegion *region = &script->regions[script->region_count];
        region->name = name;
        for (int field = 0; field < 2; ++field) {
          char *key = script_word(p);
          bool origin = key && (!strcmp(key, "ORIGIN") || !strcmp(key, "org") || !strcmp(key, "o"));
          bool length = key && (!strcmp(key, "LENGTH") || !strcmp(key, "len") || !strcmp(key, "l"));
          if (field == 0 ? !origin : !length) return script_fail(p, field ? "expected LENGTH" : "expected ORIGIN", "");
          if (!script_expect(p, '=')) return false;
          char *text = script_expression(p, field ? "\n}" : ",");
          if (!text) return false;
          uint64_t value;
          if (!script_evaluate(p->linker, script, text, 0, false, &value, p->line)) return false;
          if (field) region->length = value;
          else {
            region->origin = value;
            if (!script_expect(p, ',')) return false;
          }
        }
        region->cursor = region->origin;
        ++script->region_count;
      }
      continue;
    }
    if (!strcmp(word, "SECTIONS")) {
      if (!script_expect(p, '{')) return false;
      while (!script_take(p, '}')) {
        if (p->at >= p->end) return script_fail(p, "missing '}' of SECTIONS", "");
        if (script_take(p, ';')) continue;
        char *name = script_word(p);
        if (!name) return script_fail(p, "expected an output section or an assignment", "");
        if (script_unsupported(name)) return script_fail(p, name, " is not supported in Dyn's linker scripts");
        if (!script_grow(p, (void **)&script->statements, &script->capacity, script->count, sizeof(*script->statements)))
          return false;
        ScriptItem *statement = &script->statements[script->count];
        script_space(p);
        bool assign = !strcmp(name, "PROVIDE") || !strcmp(name, "PROVIDE_HIDDEN") ||
                      (p->at < p->end && (*p->at == '=' || (p->at + 1 < p->end && p->at[1] == '=' && strchr("+-*/&|", *p->at))));
        if (!(assign ? script_assignment(p, name, statement) : script_output(p, name, statement))) return false;
        ++script->count;
      }
      continue;
    }
    script_space(p);
    if (p->at < p->end && (*p->at == '=' || !strcmp(word, "PROVIDE"))) {
      if (!script_grow(p, (void **)&script->statements, &script->capacity, script->count, sizeof(*script->statements)))
        return false;
      if (!script_assignment(p, word, &script->statements[script->count])) return false;
      ++script->count;
      continue;
    }
    return script_fail(p, word, " is not supported in Dyn's linker scripts");
  }
  return true;
}

/* --- expressions -------------------------------------------------------- */
typedef struct {
  Linker *linker;
  LinkScript *script;
  const char *at, *end;
  uint64_t dot;
  bool dot_known;
  unsigned line;
  bool failed;
} ScriptEval;
static bool eval_fail(ScriptEval *e, const char *message, const char *detail) {
  if (e->failed) return false;
  e->failed = true;
  char text[400];
  snprintf(text, sizeof(text), "%s:%u: %s%s", e->script->path, e->line, message, detail);
  return link_elf_fail(e->linker, "%s%s", text, "");
}
static void eval_space(ScriptEval *e) {
  while (e->at < e->end && isspace((unsigned char)*e->at)) ++e->at;
}
static bool eval_expr(ScriptEval *e, uint64_t *value, int level);
static ScriptItem *script_find_output(LinkScript *script, const char *name) {
  for (size_t i = 0; i < script->count; ++i)
    if (script->statements[i].kind == SCRIPT_OUTPUT && !strcmp(script->statements[i].name, name))
      return &script->statements[i];
  return NULL;
}
static bool eval_arguments(ScriptEval *e, uint64_t *values, int count) {
  eval_space(e);
  if (e->at >= e->end || *e->at != '(') return eval_fail(e, "expected '('", "");
  ++e->at;
  for (int i = 0; i < count; ++i) {
    if (!eval_expr(e, &values[i], 0)) return false;
    eval_space(e);
    if (i + 1 < count) {
      if (e->at >= e->end || *e->at != ',') return eval_fail(e, "expected ','", "");
      ++e->at;
    }
  }
  eval_space(e);
  if (e->at >= e->end || *e->at != ')') return eval_fail(e, "expected ')'", "");
  ++e->at;
  return true;
}
static bool eval_primary(ScriptEval *e, uint64_t *value) {
  eval_space(e);
  if (e->at >= e->end) return eval_fail(e, "expression ends early", "");
  char c = *e->at;
  if (c == '(') {
    ++e->at;
    if (!eval_expr(e, value, 0)) return false;
    eval_space(e);
    if (e->at >= e->end || *e->at != ')') return eval_fail(e, "expected ')'", "");
    ++e->at;
    return true;
  }
  if (c == '-' || c == '~' || c == '!') {
    ++e->at;
    if (!eval_primary(e, value)) return false;
    *value = c == '-' ? 0 - *value : c == '~' ? ~*value : !*value;
    return true;
  }
  if (isdigit((unsigned char)c)) {
    char *stop;
    unsigned long long n = strtoull(e->at, &stop, 0);
    e->at = stop;
    if (e->at < e->end && (*e->at == 'K' || *e->at == 'k')) { n <<= 10; ++e->at; }
    else if (e->at < e->end && (*e->at == 'M' || *e->at == 'm')) { n <<= 20; ++e->at; }
    else if (e->at < e->end && (*e->at == 'G' || *e->at == 'g')) { n <<= 30; ++e->at; }
    *value = n;
    return true;
  }
  const char *start = e->at;
  while (e->at < e->end && (isalnum((unsigned char)*e->at) || *e->at == '_' || *e->at == '.' || *e->at == '$')) ++e->at;
  size_t n = (size_t)(e->at - start);
  if (!n) return eval_fail(e, "cannot read expression at ", start);
  char name[256];
  if (n >= sizeof(name)) return eval_fail(e, "name too long", "");
  memcpy(name, start, n);
  name[n] = 0;
  if (!strcmp(name, ".")) {
    if (!e->dot_known) return eval_fail(e, "'.' has no value here", "");
    *value = e->dot;
    return true;
  }
  if (!strcmp(name, "ORIGIN") || !strcmp(name, "LENGTH")) {
    eval_space(e);
    if (e->at >= e->end || *e->at != '(') return eval_fail(e, "expected '('", "");
    ++e->at;
    eval_space(e);
    const char *r = e->at;
    while (e->at < e->end && *e->at != ')' && !isspace((unsigned char)*e->at)) ++e->at;
    char region[64];
    snprintf(region, sizeof(region), "%.*s", (int)(e->at - r), r);
    eval_space(e);
    if (e->at >= e->end || *e->at != ')') return eval_fail(e, "expected ')'", "");
    ++e->at;
    for (size_t i = 0; i < e->script->region_count; ++i)
      if (!strcmp(e->script->regions[i].name, region)) {
        *value = name[0] == 'O' ? e->script->regions[i].origin : e->script->regions[i].length;
        return true;
      }
    return eval_fail(e, "no MEMORY region is named ", region);
  }
  if (!strcmp(name, "ALIGN")) {
    /* ALIGN(n) aligns '.', ALIGN(e, n) aligns e. */
    const char *save = e->at;
    uint64_t args[2];
    if (eval_arguments(e, args, 2)) {
      if (!args[1] || (args[1] & (args[1] - 1)))
        return eval_fail(e, "ALIGN alignment must be a power of two", "");
      *value = link_elf_align_up(args[0], args[1]);
      return true;
    }
    e->failed = false;
    e->linker->error[0] = 0;
    e->at = save;
    if (!eval_arguments(e, args, 1)) return false;
    if (!e->dot_known) return eval_fail(e, "ALIGN(n) needs '.', which has no value here", "");
    if (!args[0] || (args[0] & (args[0] - 1)))
      return eval_fail(e, "ALIGN alignment must be a power of two", "");
    *value = link_elf_align_up(e->dot, args[0]);
    return true;
  }
  if (!strcmp(name, "MIN") || !strcmp(name, "MAX")) {
    uint64_t args[2];
    if (!eval_arguments(e, args, 2)) return false;
    *value = (name[1] == 'I') == (args[0] < args[1]) ? args[0] : args[1];
    return true;
  }
  if (!strcmp(name, "ADDR") || !strcmp(name, "SIZEOF") || !strcmp(name, "LOADADDR")) {
    eval_space(e);
    if (e->at >= e->end || *e->at != '(') return eval_fail(e, "expected '('", "");
    ++e->at;
    eval_space(e);
    const char *s = e->at;
    while (e->at < e->end && *e->at != ')' && !isspace((unsigned char)*e->at)) ++e->at;
    char section[128];
    snprintf(section, sizeof(section), "%.*s", (int)(e->at - s), s);
    eval_space(e);
    if (e->at >= e->end || *e->at != ')') return eval_fail(e, "expected ')'", "");
    ++e->at;
    ScriptItem *output = script_find_output(e->script, section);
    if (!output) return eval_fail(e, "no output section is named ", section);
    if (!output->placed) return eval_fail(e, section, " is not placed yet");
    *value = name[0] == 'A' ? output->start : name[0] == 'S' ? output->size : output->load;
    return true;
  }
  if (!strcmp(name, "DEFINED") || !strcmp(name, "ABSOLUTE")) {
    if (name[0] == 'A') {
      uint64_t args[1];
      if (!eval_arguments(e, args, 1)) return false;
      *value = args[0];
      return true;
    }
    eval_space(e);
    if (e->at >= e->end || *e->at != '(') return eval_fail(e, "expected '('", "");
    ++e->at;
    eval_space(e);
    const char *s = e->at;
    while (e->at < e->end && *e->at != ')' && !isspace((unsigned char)*e->at)) ++e->at;
    char symbol[256];
    snprintf(symbol, sizeof(symbol), "%.*s", (int)(e->at - s), s);
    eval_space(e);
    if (e->at >= e->end || *e->at != ')') return eval_fail(e, "expected ')'", "");
    ++e->at;
    LinkSymbol *found = link_elf_symbol_find(e->linker, symbol);
    *value = found && found->defined;
    return true;
  }
  /* A symbol: one the script defined, or an input's in a placed section. */
  LinkSymbol *symbol = link_elf_symbol_find(e->linker, name);
  if (!symbol || !symbol->defined) return eval_fail(e, "the expression uses undefined symbol ", name);
  if (!symbol->absolute && symbol->section && symbol->section->output < 0)
    return eval_fail(e, "the expression uses a symbol that is not placed yet: ", name);
  *value = link_elf_symbol_address(symbol);
  return true;
}
static int eval_operator(ScriptEval *e, int *level, size_t *width) {
  eval_space(e);
  if (e->at >= e->end) return 0;
  char c = e->at[0], d = e->at + 1 < e->end ? e->at[1] : 0;
  *width = 1;
  if (c == '|' && d == '|') { *level = 0; *width = 2; return 'o'; }
  if (c == '&' && d == '&') { *level = 1; *width = 2; return 'a'; }
  if (c == '|') { *level = 2; return '|'; }
  if (c == '^') { *level = 3; return '^'; }
  if (c == '&') { *level = 4; return '&'; }
  if ((c == '=' || c == '!') && d == '=') { *level = 5; *width = 2; return c; }
  if (c == '<' && d == '<') { *level = 7; *width = 2; return 'l'; }
  if (c == '>' && d == '>') { *level = 7; *width = 2; return 'r'; }
  if (c == '<' || c == '>') {
    *level = 6;
    if (d == '=') { *width = 2; return c == '<' ? 'L' : 'G'; }
    return c;
  }
  if (c == '+' || c == '-') { *level = 8; return c; }
  if (c == '*' || c == '/' || c == '%') { *level = 9; return c; }
  return 0;
}
static bool eval_expr(ScriptEval *e, uint64_t *value, int level) {
  if (!eval_primary(e, value)) return false;
  for (;;) {
    const char *before = e->at;
    int op_level;
    size_t width;
    int op = eval_operator(e, &op_level, &width);
    if (!op || op_level < level) {
      e->at = before;
      break;
    }
    e->at += width;
    uint64_t right;
    if (!eval_expr(e, &right, op_level + 1)) return false;
    uint64_t a = *value;
    switch (op) {
    case 'o': a = a || right; break;
    case 'a': a = a && right; break;
    case '|': a |= right; break;
    case '^': a ^= right; break;
    case '&': a &= right; break;
    case '=': a = a == right; break;
    case '!': a = a != right; break;
    case '<': a = a < right; break;
    case '>': a = a > right; break;
    case 'L': a = a <= right; break;
    case 'G': a = a >= right; break;
    case 'l': a = right < 64 ? a << right : 0; break;
    case 'r': a = right < 64 ? a >> right : 0; break;
    case '+': a += right; break;
    case '-': a -= right; break;
    case '*': a *= right; break;
    case '/': case '%':
      if (!right) return eval_fail(e, "division by zero", "");
      a = op == '/' ? a / right : a % right;
      break;
    default: break;
    }
    *value = a;
  }
  /* cond ? a : b */
  eval_space(e);
  if (level == 0 && e->at < e->end && *e->at == '?') {
    ++e->at;
    uint64_t yes, no;
    if (!eval_expr(e, &yes, 0)) return false;
    eval_space(e);
    if (e->at >= e->end || *e->at != ':') return eval_fail(e, "expected ':'", "");
    ++e->at;
    if (!eval_expr(e, &no, 0)) return false;
    *value = *value ? yes : no;
  }
  return true;
}
static bool script_evaluate(Linker *linker, LinkScript *script, const char *text, uint64_t dot, bool dot_known,
                            uint64_t *value, unsigned line) {
  ScriptEval e = {linker, script, text, text + strlen(text), dot, dot_known, line, false};
  if (!eval_expr(&e, value, 0)) return false;
  eval_space(&e);
  if (e.at != e.end) return eval_fail(&e, "unexpected text in expression: ", e.at);
  return true;
}

/* --- loading ------------------------------------------------------------ */
bool link_script_load(Linker *linker, const char *path) {
  LinkScript *script = calloc(1, sizeof(*script));
  if (!script) return link_elf_fail(linker, "out of memory%s%s", "", "");
  linker->script = script;
  script->path = link_elf_keep_string(linker, path, strlen(path));
  size_t size;
  uint8_t *data = link_elf_read_file(linker, path, &size);
  if (!data) return link_elf_fail(linker, "cannot read linker script '%s'%s", path, "");
  script->text = (char *)data;
  ScriptParser p = {linker, script, (const char *)data, (const char *)data + size, 1};
  return script_parse(&p);
}
const char *link_script_entry(const LinkScript *script) {
  return script ? script->entry : NULL;
}

void link_script_free(LinkScript *script) {
  if (!script) return;
  for (size_t i = 0; i < script->count; ++i) {
    ScriptItem *s = &script->statements[i];
    free(s->patterns);
    for (size_t k = 0; k < s->item_count; ++k) {
      free(s->items[k].patterns);
      free(s->items[k].sections);
    }
    free(s->items);
    free(s->sections);
  }
  free(script->statements);
  free(script);
}

/* --- matching ----------------------------------------------------------- */
static bool glob(const char *pattern, const char *text) {
  if (!*pattern) return !*text;
  if (*pattern == '*') {
    for (const char *t = text;; ++t) {
      if (glob(pattern + 1, t)) return true;
      if (!*t) return false;
    }
  }
  if (!*text) return false;
  if (*pattern == '?' || *pattern == *text) return glob(pattern + 1, text + 1);
  return false;
}
static bool is_common(const Linker *linker, const LinkSection *section) {
  for (size_t i = 0; i < linker->common_count; ++i)
    if (linker->commons[i] == section) return true;
  return false;
}
static bool item_matches(const Linker *linker, const ScriptItem *item, const LinkSection *section) {
  const char *file = section->object ? section->object->path : "";
  const char *base = strrchr(file, '/');
  base = base ? base + 1 : file;
  if (strcmp(item->file, "*") && !glob(item->file, base) && !glob(item->file, file)) return false;
  bool common = is_common(linker, section);
  for (size_t i = 0; i < item->pattern_count; ++i) {
    if (common) {
      if (!strcmp(item->patterns[i], "COMMON")) return true;
      continue;
    }
    if (glob(item->patterns[i], section->name)) return true;
  }
  return false;
}
/* KEEP'd input sections are roots of the garbage collection. */
bool link_script_kept(const Linker *linker, const LinkSection *section) {
  const LinkScript *script = linker->script;
  for (size_t i = 0; script && i < script->count; ++i) {
    const ScriptItem *s = &script->statements[i];
    for (size_t k = 0; s->kind == SCRIPT_OUTPUT && k < s->item_count; ++k)
      if (s->items[k].kind == SCRIPT_INPUT && s->items[k].keep && item_matches(linker, &s->items[k], section))
        return true;
  }
  return false;
}
static bool item_add(Linker *linker, ScriptItem *item, LinkSection *section) {
  if (!link_elf_grow((void **)&item->sections, &item->section_capacity, item->section_count, sizeof(*item->sections)))
    return link_elf_fail(linker, "out of memory%s%s", "", "");
  item->sections[item->section_count++] = section;
  return true;
}
/* Kinds of output for orphans: code, read-only, writable, zero-filled. */
static int flag_class(uint64_t flags, uint32_t type) {
  if (flags & SHF_EXEC) return 0;
  if (type == SHT_NOBITS) return 3;
  return flags & SHF_WRITE ? 2 : 1;
}

/* Every allocated section the link keeps, in input order: object sections,
   then the linker's own (GOT, commons, the board's stack and heap). */
static bool script_candidates(Linker *linker, LinkSection ***out, size_t *count) {
  size_t capacity = 0;
  *out = NULL;
  *count = 0;
  for (size_t o = 0; o < linker->object_count; ++o) {
    LinkObject *object = linker->objects[o];
    for (size_t i = 1; i < object->section_count; ++i) {
      LinkSection *section = &object->sections[i];
      if (!section->live || section->output < 0 || !(section->flags & SHF_ALLOC)) continue;
      if (!link_elf_grow((void **)out, &capacity, *count, sizeof(**out))) return link_elf_fail(linker, "out of memory%s%s", "", "");
      (*out)[(*count)++] = section;
    }
  }
  for (int k = 0; k < OUT_ALLOC_COUNT; ++k)
    for (size_t i = 0; i < linker->outputs[k].count; ++i) {
      LinkSection *section = linker->outputs[k].sections[i];
      if (section->object) continue;
      if (!link_elf_grow((void **)out, &capacity, *count, sizeof(**out))) return link_elf_fail(linker, "out of memory%s%s", "", "");
      (*out)[(*count)++] = section;
    }
  return true;
}

/* After assign_outputs: input sections move to the script's outputs (and
   orphans to outputs of their own), all in linker->extra and placed. */
bool link_script_assign(Linker *linker) {
  LinkScript *script = linker->script;
  if (linker->dynamic) return link_elf_fail(linker, "linker scripts are for static bare-metal images%s%s", "", "");
  LinkSection **candidates;
  size_t candidate_count;
  if (!script_candidates(linker, &candidates, &candidate_count)) return false;
  bool *taken = calloc(candidate_count ? candidate_count : 1, sizeof(*taken));
  if (!taken) {
    free(candidates);
    return link_elf_fail(linker, "out of memory%s%s", "", "");
  }
  bool ok = true;
  /* First match in script order; within an input description, input order. */
  for (size_t i = 0; ok && i < script->count; ++i) {
    ScriptItem *s = &script->statements[i];
    for (size_t k = 0; ok && s->kind == SCRIPT_OUTPUT && k < s->item_count; ++k) {
      ScriptItem *item = &s->items[k];
      if (item->kind != SCRIPT_INPUT) continue;
      for (size_t c = 0; ok && c < candidate_count; ++c)
        if (!taken[c] && item_matches(linker, item, candidates[c])) {
          taken[c] = true;
          if (s->discard) candidates[c]->discarded = true;
          else ok = item_add(linker, item, candidates[c]);
        }
    }
  }
  /* Orphans: each name its own output, after the last script output of the
     same kind (or at the end). */
  for (size_t c = 0; ok && c < candidate_count; ++c) {
    if (taken[c]) continue;
    LinkSection *section = candidates[c];
    const char *name = is_common(linker, section) ? ".bss" : section->name;
    ScriptItem *existing = NULL;
    for (size_t i = 0; i < script->count && !existing; ++i)
      if (script->statements[i].kind == SCRIPT_OUTPUT && script->statements[i].orphan &&
          !strcmp(script->statements[i].name, name))
        existing = &script->statements[i];
    if (!existing) {
      /* After the last output of the same kind, else of the nearest kind
         before it (code, read-only, writable, zero-filled), else first. */
      int kind = flag_class(section->flags, section->type);
      size_t after = 0;
      int best = -1;
      for (size_t i = 0; i < script->count; ++i) {
        ScriptItem *s = &script->statements[i];
        if (s->kind != SCRIPT_OUTPUT || s->discard) continue;
        int output_kind = -1;
        for (size_t k = 0; k < s->item_count && output_kind < 0; ++k)
          if (s->items[k].section_count)
            output_kind = flag_class(s->items[k].sections[0]->flags, s->items[k].sections[0]->type);
        if (output_kind < 0 || output_kind > kind || output_kind < best) continue;
        best = output_kind;
        after = i + 1;
      }
      if (best < 0) {
        /* Nothing of an earlier kind: before the first output of a later one. */
        after = script->count;
        for (size_t i = 0; i < script->count; ++i)
          if (script->statements[i].kind == SCRIPT_OUTPUT && !script->statements[i].discard) { after = i; break; }
      }
      if (!link_elf_grow((void **)&script->statements, &script->capacity, script->count, sizeof(*script->statements))) {
        ok = link_elf_fail(linker, "out of memory%s%s", "", "");
        break;
      }
      memmove(&script->statements[after + 1], &script->statements[after],
              (script->count - after) * sizeof(*script->statements));
      ++script->count;
      existing = &script->statements[after];
      memset(existing, 0, sizeof(*existing));
      existing->kind = SCRIPT_OUTPUT;
      existing->name = (char *)name;
      existing->orphan = true;
      existing->output = -1;
      existing->lma_region = -1;
      /* An orphan stays in the region of the output it follows. */
      existing->region = after > 0 && script->statements[after - 1].kind == SCRIPT_OUTPUT
                             ? script->statements[after - 1].region : -1;
      existing->items = calloc(1, sizeof(*existing->items));
      if (!existing->items) {
        ok = link_elf_fail(linker, "out of memory%s%s", "", "");
        break;
      }
      existing->item_count = existing->item_capacity = 1;
      existing->items[0].kind = SCRIPT_INPUT;
    }
    ok = item_add(linker, &existing->items[0], section);
  }
  free(taken);
  free(candidates);
  if (!ok) return false;
  /* The image's own outputs are empty now; script outputs go first in
     linker->extra, the non-allocated ones (debug sections) after them. */
  for (int k = 0; k < OUT_ALLOC_COUNT; ++k) linker->outputs[k].count = 0;
  size_t kept = 0;
  LinkOutput *extras = calloc(linker->extra_count + script->count + 1, sizeof(*extras));
  if (!extras) return link_elf_fail(linker, "out of memory%s%s", "", "");
  for (size_t i = 0; i < script->count; ++i) {
    ScriptItem *s = &script->statements[i];
    if (s->kind != SCRIPT_OUTPUT || s->discard) continue;
    size_t sections = 0;
    for (size_t k = 0; k < s->item_count; ++k) sections += s->items[k].section_count;
    LinkOutput *output = &extras[kept];
    *output = (LinkOutput){.name = s->name, .type = SHT_NOBITS, .flags = SHF_ALLOC, .align = 1, .placed = true,
                           .link = -1};
    for (size_t k = 0; k < s->item_count; ++k)
      for (size_t m = 0; m < s->items[k].section_count; ++m) {
        LinkSection *section = s->items[k].sections[m];
        section->output = OUT_ALLOC_COUNT + (int)kept;
        if (section->type != SHT_NOBITS) output->type = SHT_PROGBITS;
        output->flags |= section->flags & (SHF_WRITE | SHF_EXEC | SHF_TLS);
        if (!link_elf_add_to_output(linker, output, section)) {
          free(extras);
          return false;
        }
      }
    (void)sections;
    s->output = (int)kept++;
  }
  for (size_t e = 0; e < linker->extra_count; ++e) {
    LinkOutput *old = &linker->extra[e];
    if (old->placed) {
      free(old->sections);
      continue;
    }
    extras[kept] = *old;
    for (size_t i = 0; i < old->count; ++i) old->sections[i]->output = OUT_ALLOC_COUNT + (int)kept;
    ++kept;
  }
  free(linker->extra);
  linker->extra = extras;
  linker->extra_count = kept;
  linker->extra_capacity = kept + 1;
  return true;
}

/* Assigns a symbol from the script: PROVIDE only defines what an input
   uses and nothing defines; a plain assignment must not clash with an
   input's definition. */
static bool script_define(Linker *linker, const ScriptItem *item, uint64_t value) {
  LinkSymbol *symbol = item->provide ? link_elf_symbol_find(linker, item->symbol) : link_elf_symbol_intern(linker, item->symbol);
  if (!symbol) return item->provide ? true : link_elf_fail(linker, "out of memory%s%s", "", "");
  if (item->provide && (symbol->defined || !symbol->referenced)) return true;
  if (symbol->defined && !symbol->absolute)
    return link_elf_fail(linker, "%s: the linker script defines '%s', which an input defines too", linker->script->path,
                item->symbol);
  symbol->binding = STB_GLOBAL;
  symbol->defined = symbol->absolute = true;
  symbol->value = value;
  return true;
}
static bool script_assign_item(Linker *linker, const ScriptItem *item, uint64_t *dot, bool dot_known) {
  uint64_t value;
  if (!script_evaluate(linker, linker->script, item->expression, *dot, dot_known, &value, item->line)) return false;
  if (item->op != '=') {
    uint64_t old;
    if (!strcmp(item->symbol, ".")) old = *dot;
    else {
      LinkSymbol *symbol = link_elf_symbol_find(linker, item->symbol);
      if (!symbol || !symbol->defined) return link_elf_fail(linker, "%s: '%s' has no value to change", linker->script->path, item->symbol);
      old = link_elf_symbol_address(symbol);
    }
    switch (item->op) {
    case '+': value = old + value; break;
    case '-': value = old - value; break;
    case '*': value = old * value; break;
    case '/': value = value ? old / value : 0; break;
    case '&': value = old & value; break;
    case '|': value = old | value; break;
    default: break;
    }
  }
  if (!strcmp(item->symbol, ".")) {
    if (dot_known && value < *dot) {
      char where[64];
      snprintf(where, sizeof(where), "%u", item->line);
      return link_elf_fail(linker, "%s:%s: '.' cannot move backwards", linker->script->path, where);
    }
    *dot = value;
    return true;
  }
  return script_define(linker, item, value);
}

/* Addresses, file offsets and one load segment per allocated output. */
size_t link_script_layout(Linker *linker, Segment *segments, uint64_t header_size) {
  LinkScript *script = linker->script;
  uint64_t dot = linker->base, offset = header_size, page = linker->page, top = 0;
  bool dot_known = true;
  size_t count = 0;
  for (size_t i = 0; i < script->region_count; ++i) script->regions[i].cursor = script->regions[i].origin;
  for (size_t i = 0; i < script->count; ++i) {
    ScriptItem *s = &script->statements[i];
    if (s->kind == SCRIPT_ASSIGN) {
      if (!script_assign_item(linker, s, &dot, dot_known)) return 0;
      continue;
    }
    if (s->discard) continue;
    LinkOutput *output = s->output >= 0 ? &linker->extra[s->output] : NULL;
    ScriptRegion *region = s->region >= 0 ? &script->regions[s->region] : NULL;
    uint64_t start = region ? region->cursor : dot;
    if (s->address && !script_evaluate(linker, script, s->address, dot, dot_known, &start, s->line)) return 0;
    uint64_t align = output ? output->align : 1;
    if (s->align) {
      uint64_t value;
      if (!script_evaluate(linker, script, s->align, dot, dot_known, &value, s->line)) return 0;
      if (!value || (value & (value - 1))) {
        char text[400];
        snprintf(text, sizeof(text), "%s:%u: ALIGN alignment must be a power of two", script->path, s->line);
        link_elf_fail(linker, "%s%s", text, "");
        return 0;
      }
      if (value > align) align = value;
    }
    if (!s->address) start = link_elf_align_up(start, align);
    if (output) output->align = align;
    /* Inside: input sections at their alignment, assignments at '.'. */
    uint64_t inner = start;
    for (size_t k = 0; k < s->item_count; ++k) {
      ScriptItem *item = &s->items[k];
      if (item->kind == SCRIPT_ASSIGN) {
        if (!script_assign_item(linker, item, &inner, true)) return 0;
        continue;
      }
      for (size_t m = 0; m < item->section_count; ++m) {
        LinkSection *section = item->sections[m];
        inner = link_elf_align_up(inner, section->align);
        section->address = inner;
        section->offset = inner - start;
        inner += section->size;
      }
    }
    uint64_t size = inner - start;
    uint64_t load = start;
    if (s->lma) {
      if (!script_evaluate(linker, script, s->lma, dot, dot_known, &load, s->line)) return 0;
    } else if (s->lma_region >= 0) {
      ScriptRegion *lma = &script->regions[s->lma_region];
      load = link_elf_align_up(lma->cursor, align);
      if (load + (output && output->type == SHT_NOBITS ? 0 : size) > lma->origin + lma->length) {
        char what[256];
        snprintf(what, sizeof(what), "%s: section %s does not fit region %s", script->path, s->name, lma->name);
        link_elf_fail(linker, "%s%s", what, "");
        return 0;
      }
      if (!output || output->type != SHT_NOBITS) lma->cursor = load + size;
    }
    s->start = start;
    s->size = size;
    s->load = load;
    s->placed = true;
    if (region) {
      if (start < region->origin || start + size > region->origin + region->length) {
        char what[256];
        snprintf(what, sizeof(what), "%s: section %s does not fit region %s", script->path, s->name, region->name);
        link_elf_fail(linker, "%s%s", what, "");
        return 0;
      }
      region->cursor = start + size;
    }
    dot = start + size;
    if (!output || !output->count) continue;
    output->address = start;
    output->size = size;
    if (start + size > top) top = start + size;
    /* File offset congruent to the address modulo the page, as lld does. */
    uint64_t at = offset, want = start & (page - 1);
    if ((at & (page - 1)) != want) at = (at & ~(page - 1)) + want + ((at & (page - 1)) > want ? page : 0);
    if (output->type != SHT_NOBITS) offset = at;
    output->file_offset = at;
    uint32_t flags = 4 | (output->flags & SHF_WRITE ? 2 : 0) | (output->flags & SHF_EXEC ? 1 : 0);
    segments[count++] = (Segment){at, start, output->type == SHT_NOBITS ? 0 : size, size, load, flags};
    if (output->type != SHT_NOBITS) offset += size;
  }
  linker->image_top = top;
  for (size_t e = 0; e < linker->extra_count; ++e)
    if (!linker->extra[e].placed) link_elf_place(&linker->extra[e], &offset, 0, false);
  if (!count) link_elf_fail(linker, "%s: the script places no sections%s", script->path, "");
  return count;
}
/* The symbols an image normally gets (define_linker_symbols), from the
   script's outputs, unless the script or an input defines them. */
void link_script_linker_symbols(Linker *linker) {
  uint64_t bss = 0, end = 0, text_end = 0, data = 0;
  for (size_t e = 0; e < linker->extra_count; ++e) {
    const LinkOutput *output = &linker->extra[e];
    if (!output->placed || !output->count) continue;
    if (output->type == SHT_NOBITS && !bss) bss = output->address;
    if (output->flags & SHF_EXEC) text_end = output->address + output->size;
    if ((output->flags & SHF_WRITE) && !data) data = output->address;
    if (output->address + output->size > end) end = output->address + output->size;
  }
  struct { const char *name; uint64_t value; } defined[] = {
    {"__bss_start", bss ? bss : end}, {"_end", linker->reserve_start ? linker->reserve_start : end},
    {"end", end}, {"_etext", text_end}, {"etext", text_end}, {"__data_start", data},
    {"__ehdr_start", linker->base}, {"__executable_start", linker->base}
  };
  for (size_t i = 0; i < sizeof(defined) / sizeof(*defined); ++i) {
    LinkSymbol *symbol = link_elf_symbol_find(linker, defined[i].name);
    if (!symbol || symbol->defined) continue;
    symbol->defined = symbol->absolute = true;
    symbol->value = defined[i].value;
  }
}
