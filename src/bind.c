#define _XOPEN_SOURCE 700
#include "bind_internal.h"
#include "dyn.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <process.h>
#endif

/* ---- Integer type mapping table ---- */

static const char *lookup_integer_type(const char *key) {
  static const struct {
    const char *c_name;
    const char *dyn_name;
  } table[] = {
      {"char", "c.char"},
      {"signed char", "i8"},
      {"unsigned char", "u8"},
      {"bool", "bool"},
      {"_Bool", "bool"},
      {"int8_t", "i8"},
      {"uint8_t", "u8"},
      {"int16_t", "i16"},
      {"uint16_t", "u16"},
      {"int32_t", "i32"},
      {"uint32_t", "u32"},
      {"int64_t", "i64"},
      {"uint64_t", "u64"},
      {"__int128", "i128"},
      {"__int128_t", "i128"},
      {"signed __int128", "i128"},
      {"unsigned __int128", "u128"},
      {"__uint128_t", "u128"},
      {"int128_t", "i128"},
      {"uint128_t", "u128"},
      {"short", "i16"},
      {"short int", "i16"},
      {"signed short", "i16"},
      {"signed short int", "i16"},
      {"unsigned short", "u16"},
      {"unsigned short int", "u16"},
      {"int", "i32"},
      {"signed", "i32"},
      {"signed int", "i32"},
      {"unsigned", "u32"},
      {"unsigned int", "u32"},
      {"long", "c.long"},
      {"long int", "c.long"},
      {"signed long", "c.long"},
      {"signed long int", "c.long"},
      {"unsigned long", "c.unsigned_long"},
      {"unsigned long int", "c.unsigned_long"},
      {"long long", "i64"},
      {"long long int", "i64"},
      {"signed long long", "i64"},
      {"signed long long int", "i64"},
      {"unsigned long long", "u64"},
      {"unsigned long long int", "u64"},
      {"size_t", "usize"},
      {"ssize_t", "isize"},
      {"ptrdiff_t", "isize"},
      {"intptr_t", "isize"},
      {"uintptr_t", "usize"},
      {"_Float16", "u16"},
      {"__fp16", "u16"},
      {"float", "f32"},
      {"double", "f64"},
      {"void", "void"},
  };
  for (size_t i = 0; i < sizeof(table) / sizeof(*table); ++i)
    if (!strcmp(key, table[i].c_name)) return table[i].dyn_name;
  return NULL;
}

/* ---- C11 Recursive-Descent Parser ---- */

typedef enum {
  BT_STR,
  BT_CHAR,
  BT_INT,
  BT_ID,
  BT_SYM
} BindTokKind;

typedef struct {
  BindTokKind kind;
  char *text;
} BindTok;

typedef struct {
  char *name;
  char *dyn_type;
} BindField;

typedef struct {
  char *kind; /* "struct" or "union" */
  char *name;
  BindField *fields;
  size_t field_count, field_cap;
  bool packed;
  int64_t alignment;
} BindRecord;

typedef struct {
  char *name;
  int64_t val;
} BindEnumItem;

typedef struct {
  char *name;
  BindEnumItem *items;
  size_t item_count, item_cap;
} BindEnum;

typedef struct {
  char *name;
  BindStrPair *params; /* name, dyn_type */
  size_t param_count;
  bool variadic;
  char *ret_type;
} BindFn;

typedef struct {
  BindTok *toks;
  size_t tok_count, tok_cap, at;
  BindConstEnv const_env;
  int current_pack;
  BindRecord **records;
  size_t record_count, record_cap;
  BindStrList record_names;
  BindEnum *enums;
  size_t enum_count, enum_cap;
  BindStrPair *typedefs;
  size_t typedef_count, typedef_cap;
  BindFn *functions;
  size_t fn_count, fn_cap;
  BindStrList unsupported;
  size_t anon_counter;
} BindParser;

static bool is_id_start(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static bool is_id_cont(char c) {
  return is_id_start(c) || (c >= '0' && c <= '9');
}

static bool is_hex_digit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static bool parser_push_tok(BindParser *p, BindTokKind kind, const char *s, size_t len) {
  if (p->tok_count == p->tok_cap) {
    size_t ncap = p->tok_cap ? p->tok_cap * 2 : 256;
    BindTok *nt = realloc(p->toks, ncap * sizeof(*nt));
    if (!nt) return false;
    p->toks = nt;
    p->tok_cap = ncap;
  }
  p->toks[p->tok_count].kind = kind;
  p->toks[p->tok_count].text = bind_strndup(s, len);
  p->tok_count++;
  return true;
}

static void parser_tokenize(BindParser *p, const char *src) {
  size_t i = 0, n = strlen(src);
  while (i < n) {
    if (isspace((unsigned char)src[i])) {
      i++;
      continue;
    }
    char c = src[i];
    if (c == '"' || c == '\'') {
      char q = c;
      size_t start = i++;
      while (i < n) {
        if (src[i] == '\\' && i + 1 < n) {
          i += 2;
          continue;
        }
        if (src[i] == q) {
          i++;
          break;
        }
        i++;
      }
      if (i > start + 1 && src[i - 1] == q) {
        parser_push_tok(p, q == '"' ? BT_STR : BT_CHAR, src + start, i - start);
      }
      continue;
    }
    if (c >= '0' && c <= '9') {
      size_t start = i;
      if (c == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X') && i + 2 < n && is_hex_digit(src[i + 2])) {
        i += 2;
        while (i < n && is_hex_digit(src[i])) i++;
      } else if (c == '0' && i + 1 < n && (src[i + 1] == 'b' || src[i + 1] == 'B') && i + 2 < n && (src[i + 2] == '0' || src[i + 2] == '1')) {
        i += 2;
        while (i < n && (src[i] == '0' || src[i] == '1')) i++;
      } else {
        while (i < n && src[i] >= '0' && src[i] <= '9') i++;
      }
      while (i < n && (src[i] == 'u' || src[i] == 'U' || src[i] == 'l' || src[i] == 'L')) i++;
      parser_push_tok(p, BT_INT, src + start, i - start);
      continue;
    }
    if (is_id_start(c)) {
      size_t start = i++;
      while (i < n && is_id_cont(src[i])) i++;
      parser_push_tok(p, BT_ID, src + start, i - start);
      continue;
    }
    if (c == '.' && i + 2 < n && src[i + 1] == '.' && src[i + 2] == '.') {
      parser_push_tok(p, BT_SYM, src + i, 3);
      i += 3;
      continue;
    }
    if (i + 1 < n) {
      char c2 = src[i + 1];
      if ((c == '<' && c2 == '<') || (c == '>' && c2 == '>') ||
          (c == '<' && c2 == '=') || (c == '>' && c2 == '=') ||
          (c == '=' && c2 == '=') || (c == '!' && c2 == '=') ||
          (c == '&' && c2 == '&') || (c == '|' && c2 == '|') ||
          (c == '-' && c2 == '>')) {
        parser_push_tok(p, BT_SYM, src + i, 2);
        i += 2;
        continue;
      }
    }
    if (strchr("{}()[];,:*=+-/%&|^~<>!?", c)) {
      parser_push_tok(p, BT_SYM, src + i, 1);
      i++;
      continue;
    }
    i++;
  }
}

static void record_free(BindRecord *r) {
  if (!r) return;
  free(r->kind);
  free(r->name);
  for (size_t i = 0; i < r->field_count; ++i) {
    free(r->fields[i].name);
    free(r->fields[i].dyn_type);
  }
  free(r->fields);
  free(r);
}

static void parser_init(BindParser *p, const char *src, const BindConstEnv *env) {
  memset(p, 0, sizeof(*p));
  parser_tokenize(p, src);
  if (env) {
    for (size_t i = 0; i < env->count; ++i)
      bind_const_env_set(&p->const_env, env->items[i].name, env->items[i].val);
  }
}

static void parser_free(BindParser *p) {
  for (size_t i = 0; i < p->tok_count; ++i) free(p->toks[i].text);
  free(p->toks);
  bind_const_env_free(&p->const_env);
  for (size_t i = 0; i < p->record_count; ++i) record_free(p->records[i]);
  free(p->records);
  bind_strlist_free(&p->record_names);
  for (size_t i = 0; i < p->enum_count; ++i) {
    free(p->enums[i].name);
    for (size_t j = 0; j < p->enums[i].item_count; ++j) free(p->enums[i].items[j].name);
    free(p->enums[i].items);
  }
  free(p->enums);
  for (size_t i = 0; i < p->typedef_count; ++i) {
    free(p->typedefs[i].name);
    free(p->typedefs[i].body);
  }
  free(p->typedefs);
  for (size_t i = 0; i < p->fn_count; ++i) {
    free(p->functions[i].name);
    for (size_t j = 0; j < p->functions[i].param_count; ++j) {
      free(p->functions[i].params[j].name);
      free(p->functions[i].params[j].body);
    }
    free(p->functions[i].params);
    free(p->functions[i].ret_type);
  }
  free(p->functions);
  bind_strlist_free(&p->unsupported);
}

static const BindTok *p_peek(const BindParser *p, size_t off) {
  if (p->at + off >= p->tok_count) return NULL;
  return &p->toks[p->at + off];
}

static const BindTok *p_take(BindParser *p) {
  if (p->at >= p->tok_count) return NULL;
  return &p->toks[p->at++];
}

static bool p_at_sym(const BindParser *p, const char *sym) {
  const BindTok *t = p_peek(p, 0);
  return t && !strcmp(t->text, sym);
}

static bool p_match(BindParser *p, const char *sym) {
  if (p_at_sym(p, sym)) {
    p->at++;
    return true;
  }
  return false;
}

static void p_skip_balanced(BindParser *p, const char *open_s, const char *close_s) {
  if (!p_match(p, open_s)) return;
  int depth = 1;
  while (p_peek(p, 0) && depth > 0) {
    const BindTok *t = p_take(p);
    if (!strcmp(t->text, open_s)) depth++;
    else if (!strcmp(t->text, close_s)) depth--;
  }
}

static bool p_has_typedef(const BindParser *p, const char *name) {
  for (size_t i = 0; i < p->typedef_count; ++i)
    if (!strcmp(p->typedefs[i].name, name)) return true;
  return false;
}

static bool p_has_enum(const BindParser *p, const char *name) {
  for (size_t i = 0; i < p->enum_count; ++i)
    if (!strcmp(p->enums[i].name, name)) return true;
  return false;
}

static void p_add_unsupported(BindParser *p, const char *kind, const char *name, const char *reason) {
  BindBuf b;
  bind_buf_init(&b);
  bind_buf_printf(&b, "%s %s: %s", kind, name, reason);
  bind_strlist_push_owned(&p->unsupported, bind_buf_take(&b));
}

static bool p_register_record(BindParser *p, BindRecord *rec) {
  if (!rec->name || !rec->name[0]) return false;
  if (bind_strlist_contains(&p->record_names, rec->name)) return false;
  bind_strlist_push(&p->record_names, rec->name);
  if (p->record_count == p->record_cap) {
    size_t ncap = p->record_cap ? p->record_cap * 2 : 16;
    BindRecord **nr = realloc(p->records, ncap * sizeof(*nr));
    if (!nr) return false;
    p->records = nr;
    p->record_cap = ncap;
  }
  p->records[p->record_count++] = rec;
  return true;
}

static bool p_parse_const_until(BindParser *p, const char *const *stops, size_t nstops, BindI128 *out) {
  BindBuf expr;
  bind_buf_init(&expr);
  int depth = 0;
  while (p_peek(p, 0)) {
    const BindTok *t = p_peek(p, 0);
    if (depth == 0) {
      bool stop = false;
      for (size_t i = 0; i < nstops; ++i)
        if (!strcmp(t->text, stops[i])) { stop = true; break; }
      if (stop) break;
    }
    if (!strcmp(t->text, "(") || !strcmp(t->text, "[")) depth++;
    else if (!strcmp(t->text, ")") || !strcmp(t->text, "]")) {
      if (depth == 0) break;
      depth--;
    }
    if (expr.len > 0) bind_buf_push(&expr, ' ');
    bind_buf_puts(&expr, p_take(p)->text);
  }
  bool ok = expr.len > 0 && bind_eval_const_expr(expr.data, &p->const_env, false, out);
  bind_buf_free(&expr);
  return ok;
}

static void p_parse_attributes(BindParser *p, bool *out_packed, int64_t *out_align) {
  bool packed = false;
  int64_t align = 0;
  for (;;) {
    const BindTok *tok = p_peek(p, 0);
    if (!tok) break;
    if (!strcmp(tok->text, "__attribute__") || !strcmp(tok->text, "__attribute")) {
      p_take(p);
      if (p_match(p, "(")) {
        if (p_match(p, "(")) {
          int depth = 2;
          while (p_peek(p, 0) && depth > 0) {
            const BindTok *t = p_take(p);
            if (!strcmp(t->text, "(")) depth++;
            else if (!strcmp(t->text, ")")) depth--;
            else if (!strcmp(t->text, "packed") || !strcmp(t->text, "__packed__")) {
              packed = true;
            } else if (!strcmp(t->text, "aligned") || !strcmp(t->text, "__aligned__")) {
              if (p_match(p, "(")) {
                depth++;
                BindBuf expr;
                bind_buf_init(&expr);
                int sub = 1;
                while (p_peek(p, 0) && sub > 0) {
                  const BindTok *st = p_take(p);
                  if (!strcmp(st->text, "(")) {
                    sub++;
                    depth++;
                    if (expr.len) bind_buf_push(&expr, ' ');
                    bind_buf_push(&expr, '(');
                  } else if (!strcmp(st->text, ")")) {
                    sub--;
                    depth--;
                    if (sub > 0) {
                      if (expr.len) bind_buf_push(&expr, ' ');
                      bind_buf_push(&expr, ')');
                    }
                  } else {
                    if (expr.len) bind_buf_push(&expr, ' ');
                    bind_buf_puts(&expr, st->text);
                  }
                }
                BindI128 val;
                if (expr.len && bind_eval_const_expr(expr.data, &p->const_env, false, &val) &&
                    bind_i128_fits_i64(val) && (int64_t)val.lo > align) {
                  align = (int64_t)val.lo;
                }
                bind_buf_free(&expr);
              }
            }
          }
        } else {
          int depth = 1;
          while (p_peek(p, 0) && depth > 0) {
            const BindTok *t = p_take(p);
            if (!strcmp(t->text, "(")) depth++;
            else if (!strcmp(t->text, ")")) depth--;
          }
        }
      }
      continue;
    }
    if (!strcmp(tok->text, "_Alignas") || !strcmp(tok->text, "alignas")) {
      p_take(p);
      if (p_match(p, "(")) {
        BindBuf expr;
        bind_buf_init(&expr);
        int depth = 1;
        while (p_peek(p, 0) && depth > 0) {
          const BindTok *t = p_take(p);
          if (!strcmp(t->text, "(")) {
            depth++;
            if (expr.len) bind_buf_push(&expr, ' ');
            bind_buf_push(&expr, '(');
          } else if (!strcmp(t->text, ")")) {
            depth--;
            if (depth > 0) {
              if (expr.len) bind_buf_push(&expr, ' ');
              bind_buf_push(&expr, ')');
            }
          } else {
            if (expr.len) bind_buf_push(&expr, ' ');
            bind_buf_puts(&expr, t->text);
          }
        }
        BindI128 val;
        if (expr.len && bind_eval_const_expr(expr.data, &p->const_env, false, &val) &&
            bind_i128_fits_i64(val) && (int64_t)val.lo > align) {
          align = (int64_t)val.lo;
        }
        bind_buf_free(&expr);
      }
      continue;
    }
    if (!strcmp(tok->text, "__declspec") || !strcmp(tok->text, "__extension__") ||
        !strcmp(tok->text, "__inline") || !strcmp(tok->text, "__inline__") ||
        !strcmp(tok->text, "inline") || !strcmp(tok->text, "register") ||
        !strcmp(tok->text, "__restrict") || !strcmp(tok->text, "restrict")) {
      const char *w = p_take(p)->text;
      if (!strcmp(w, "__declspec")) p_skip_balanced(p, "(", ")");
      continue;
    }
    break;
  }
  if (out_packed) *out_packed = packed;
  if (out_align) *out_align = align;
}

static char *p_parse_type_specifiers(BindParser *p, bool *out_ro, BindRecord **out_anon_rec);
static bool p_parse_declarator(BindParser *p, const char *base_type, bool base_ro, char **out_name, char **out_type);
static bool p_parse_param_list(BindParser *p, BindStrPair **out_params, size_t *out_count, bool *out_variadic);

static char *p_parse_enum_body(BindParser *p, const char *name) {
  p_match(p, "{");
  BindEnum en = {0};
  en.name = name ? bind_strdup(name) : NULL;
  BindI128 current = bind_i128_from_i64(-1);
  bool ok = true;
  const char *stops[] = {",", "}"};
  while (p_peek(p, 0) && !p_at_sym(p, "}")) {
    const BindTok *t = p_take(p);
    if (t->kind != BT_ID) {
      ok = false;
      break;
    }
    const char *ename = t->text;
    if (p_match(p, "=")) {
      if (!p_parse_const_until(p, stops, 2, &current)) {
        ok = false;
        while (p_peek(p, 0) && !p_at_sym(p, ",") && !p_at_sym(p, "}")) p_take(p);
      }
    } else {
      current = bind_i128_add(current, bind_i128_from_i64(1));
    }
    if (!bind_i128_fits_i32(current)) ok = false;
    if (en.item_count == en.item_cap) {
      size_t ncap = en.item_cap ? en.item_cap * 2 : 16;
      BindEnumItem *ni = realloc(en.items, ncap * sizeof(*ni));
      if (!ni) { ok = false; break; }
      en.items = ni;
      en.item_cap = ncap;
    }
    en.items[en.item_count].name = bind_strdup(ename);
    en.items[en.item_count].val = (int64_t)current.lo;
    en.item_count++;
    bind_const_env_set(&p->const_env, ename, current);
    p_match(p, ",");
  }
  p_match(p, "}");
  if (name && ok) {
    if (p->enum_count == p->enum_cap) {
      size_t ncap = p->enum_cap ? p->enum_cap * 2 : 16;
      BindEnum *ne = realloc(p->enums, ncap * sizeof(*ne));
      if (ne) { p->enums = ne; p->enum_cap = ncap; }
    }
    if (p->enum_count < p->enum_cap) {
      p->enums[p->enum_count++] = en;
      return bind_strdup(name);
    }
  } else if (name) {
    p_add_unsupported(p, "enum", name, "requires 32-bit constant enumerators");
  }
  free(en.name);
  for (size_t i = 0; i < en.item_count; ++i) free(en.items[i].name);
  free(en.items);
  return bind_strdup("i32");
}

static char *p_parse_record_body(BindParser *p, const char *kind, const char *name,
                                 bool packed, int64_t align, BindRecord **out_rec) {
  *out_rec = NULL;
  p_match(p, "{");
  if (p->current_pack == 1) packed = true;
  BindRecord *rec = calloc(1, sizeof(*rec));
  if (!rec) return NULL;
  rec->kind = bind_strdup(kind);
  rec->name = bind_strdup(name ? name : "");
  bool ok = true;
  const char *bf_stops[] = {",", ";", "}"};

  while (p_peek(p, 0) && !p_at_sym(p, "}")) {
    bool f_packed = false;
    int64_t f_align = 0;
    p_parse_attributes(p, &f_packed, &f_align);
    bool base_ro = false;
    BindRecord *nested_anon = NULL;
    char *base_type = p_parse_type_specifiers(p, &base_ro, &nested_anon);
    size_t anon_id = 0;
    bool had_nested_anon = false;
    if (nested_anon) {
      anon_id = p->anon_counter++;
      had_nested_anon = true;
      BindBuf ab;
      bind_buf_init(&ab);
      if (name && name[0])
        bind_buf_printf(&ab, "%s_Anon%zu", name, anon_id);
      else
        bind_buf_printf(&ab, "Anon%zu", anon_id);
      char *aname = bind_buf_take(&ab);
      free(nested_anon->name);
      nested_anon->name = bind_strdup(aname);
      if (!p_register_record(p, nested_anon)) {
        record_free(nested_anon);
        free(aname);
        free(base_type);
        base_type = NULL;
      } else {
        free(base_type);
        base_type = aname;
      }
    }
    if (!base_type) {
      ok = false;
      while (p_peek(p, 0) && !p_at_sym(p, ";") && !p_at_sym(p, "}")) p_take(p);
      p_match(p, ";");
      continue;
    }
    if (p_match(p, ";")) {
      if (had_nested_anon) {
        /* C11 unnamed anonymous nested struct/union member: synthesize explicit field
           preserving exact C ABI size, alignment, and member access. */
        BindBuf fn_b;
        bind_buf_init(&fn_b);
        bind_buf_printf(&fn_b, "anon_%zu", anon_id);
        char *afname = bind_buf_take(&fn_b);
        if (rec->field_count == rec->field_cap) {
          size_t ncap = rec->field_cap ? rec->field_cap * 2 : 8;
          BindField *nf = realloc(rec->fields, ncap * sizeof(*nf));
          if (!nf) {
            free(afname);
            free(base_type);
            ok = false;
            continue;
          }
          rec->fields = nf;
          rec->field_cap = ncap;
        }
        rec->fields[rec->field_count].name = afname;
        rec->fields[rec->field_count].dyn_type = base_type;
        rec->field_count++;
        continue;
      }
      free(base_type);
      ok = false;
      continue;
    }
    for (;;) {
      char *fname = NULL, *ftype = NULL;
      p_parse_declarator(p, base_type, base_ro, &fname, &ftype);
      if (p_match(p, ":")) {
        BindI128 dummy;
        (void)p_parse_const_until(p, bf_stops, 3, &dummy);
        ok = false;
      }
      bool f_packed2 = false;
      int64_t f_align2 = 0;
      p_parse_attributes(p, &f_packed2, &f_align2);
      if (f_packed || f_packed2) packed = true;
      if (f_align > align) align = f_align;
      if (f_align2 > align) align = f_align2;
      if (!fname || !ftype) {
        free(fname);
        free(ftype);
        ok = false;
      } else {
        if (rec->field_count == rec->field_cap) {
          size_t ncap = rec->field_cap ? rec->field_cap * 2 : 8;
          BindField *nf = realloc(rec->fields, ncap * sizeof(*nf));
          if (!nf) {
            free(fname);
            free(ftype);
            ok = false;
          } else {
            rec->fields = nf;
            rec->field_cap = ncap;
          }
        }
        if (rec->field_count < rec->field_cap) {
          rec->fields[rec->field_count].name = fname;
          rec->fields[rec->field_count].dyn_type = ftype;
          rec->field_count++;
        }
      }
      if (!p_match(p, ",")) break;
    }
    free(base_type);
    p_match(p, ";");
  }
  p_match(p, "}");
  bool p2 = false;
  int64_t a2 = 0;
  p_parse_attributes(p, &p2, &a2);
  if (p2) packed = true;
  if (a2 > align) align = a2;
  rec->packed = packed;
  rec->alignment = align;
  if (!ok) {
    if (name) p_add_unsupported(p, kind, name, "contains unsupported field declaration");
    record_free(rec);
    return NULL;
  }
  if (name) {
    if (!p_register_record(p, rec)) record_free(rec);
    return bind_strdup(name);
  }
  *out_rec = rec;
  return NULL;
}

static char *p_parse_type_specifiers(BindParser *p, bool *out_ro, BindRecord **out_anon_rec) {
  *out_ro = false;
  if (out_anon_rec) *out_anon_rec = NULL;
  bool readonly = false;
  bool packed = false;
  int64_t align = 0;
  BindBuf words;
  bind_buf_init(&words);

  for (;;) {
    bool ap = false;
    int64_t aa = 0;
    p_parse_attributes(p, &ap, &aa);
    if (ap) packed = true;
    if (aa > align) align = aa;
    const BindTok *tok = p_peek(p, 0);
    if (!tok || tok->kind != BT_ID) break;
    const char *w = tok->text;
    if (!strcmp(w, "const") || !strcmp(w, "__const") || !strcmp(w, "__const__")) {
      p_take(p);
      readonly = true;
      continue;
    }
    if (!strcmp(w, "volatile") || !strcmp(w, "__volatile__") || !strcmp(w, "_Atomic")) {
      p_take(p);
      bind_buf_free(&words);
      *out_ro = readonly;
      return NULL;
    }
    if (!strcmp(w, "extern") || !strcmp(w, "static") || !strcmp(w, "auto") || !strcmp(w, "typedef"))
      break;
    if (!strcmp(w, "struct") || !strcmp(w, "union")) {
      const char *kw = p_take(p)->text;
      bool p2 = false;
      int64_t a2 = 0;
      p_parse_attributes(p, &p2, &a2);
      if (p2) packed = true;
      if (a2 > align) align = a2;
      const char *tag = NULL;
      if (p_peek(p, 0) && p_peek(p, 0)->kind == BT_ID)
        tag = p_take(p)->text;
      if (p_at_sym(p, "{")) {
        BindRecord *anon = NULL;
        char *rname = p_parse_record_body(p, kw, tag, packed, align, &anon);
        bind_buf_free(&words);
        *out_ro = readonly;
        if (out_anon_rec) *out_anon_rec = anon;
        else record_free(anon);
        return rname;
      }
      bind_buf_free(&words);
      *out_ro = readonly;
      return tag ? bind_strdup(tag) : NULL;
    }
    if (!strcmp(w, "enum")) {
      p_take(p);
      const char *tag = NULL;
      if (p_peek(p, 0) && p_peek(p, 0)->kind == BT_ID)
        tag = p_take(p)->text;
      if (p_at_sym(p, "{")) {
        char *ename = p_parse_enum_body(p, tag);
        bind_buf_free(&words);
        *out_ro = readonly;
        return ename;
      }
      bind_buf_free(&words);
      *out_ro = readonly;
      return bind_strdup(tag ? tag : "i32");
    }
    if (!strcmp(w, "signed") || !strcmp(w, "unsigned") || !strcmp(w, "short") || !strcmp(w, "long") ||
        !strcmp(w, "int") || !strcmp(w, "char") || !strcmp(w, "float") || !strcmp(w, "double") ||
        !strcmp(w, "void") || !strcmp(w, "bool") || !strcmp(w, "_Bool") || !strcmp(w, "__int128") ||
        !strcmp(w, "_Float16") || !strcmp(w, "__fp16")) {
      p_take(p);
      if (words.len > 0) bind_buf_push(&words, ' ');
      bind_buf_puts(&words, w);
      continue;
    }
    if (words.len == 0) {
      const char *mapped = lookup_integer_type(w);
      if (mapped) {
        p_take(p);
        bind_buf_free(&words);
        *out_ro = readonly;
        return bind_strdup(mapped);
      }
      if (p_has_typedef(p, w) || bind_strlist_contains(&p->record_names, w) || p_has_enum(p, w)) {
        p_take(p);
        bind_buf_free(&words);
        *out_ro = readonly;
        return bind_strdup(w);
      }
      const BindTok *nxt = p_peek(p, 1);
      if (nxt && (nxt->kind == BT_ID || !strcmp(nxt->text, "*") || !strcmp(nxt->text, "const") ||
                  !strcmp(nxt->text, ")") || !strcmp(nxt->text, ",") || !strcmp(nxt->text, ";") ||
                  !strcmp(nxt->text, "["))) {
        p_take(p);
        bind_buf_free(&words);
        *out_ro = readonly;
        return bind_strdup(w);
      }
    }
    break;
  }

  *out_ro = readonly;
  if (words.len == 0) {
    bind_buf_free(&words);
    return NULL;
  }
  const char *mapped = lookup_integer_type(words.data);
  bind_buf_free(&words);
  return mapped ? bind_strdup(mapped) : NULL;
}

static char *prepend_str(const char *prefix, char *owned) {
  BindBuf b;
  bind_buf_init(&b);
  bind_buf_puts(&b, prefix);
  bind_buf_puts(&b, owned);
  free(owned);
  return bind_buf_take(&b);
}

static bool p_parse_declarator(BindParser *p, const char *base_type, bool base_ro,
                               char **out_name, char **out_type) {
  *out_name = NULL;
  *out_type = NULL;
  if (!base_type) return false;
  char *cur_type = bind_strdup(base_type);
  bool cur_ro = base_ro;

  while (p_match(p, "*")) {
    bool ptr_const = false;
    while (p_peek(p, 0) && p_peek(p, 0)->kind == BT_ID) {
      const char *w = p_peek(p, 0)->text;
      if (!strcmp(w, "const") || !strcmp(w, "__const") || !strcmp(w, "__const__")) {
        p_take(p);
        ptr_const = true;
      } else if (!strcmp(w, "restrict") || !strcmp(w, "__restrict") || !strcmp(w, "__restrict__")) {
        p_take(p);
      } else {
        break;
      }
    }
    if (!strcmp(cur_type, "void")) {
      free(cur_type);
      cur_type = bind_strdup("rawptr");
    } else {
      cur_type = prepend_str(cur_ro ? "*const " : "*", cur_type);
    }
    cur_ro = ptr_const;
  }

  char *name = NULL;
  if (p_at_sym(p, "(") && p_peek(p, 1) && !strcmp(p_peek(p, 1)->text, "*")) {
    p_take(p); /* ( */
    p_take(p); /* * */
    if (p_at_sym(p, "(")) {
      /* Nested function-pointer-returning-function-pointer (e.g. sqlite3_vfs.xDlSym) */
      int depth = 1;
      while (p_peek(p, 0) && depth > 0) {
        const BindTok *t = p_take(p);
        if (!strcmp(t->text, "(")) depth++;
        else if (!strcmp(t->text, ")")) depth--;
        else if (!name && t->kind == BT_ID && strcmp(t->text, "const") &&
                 strcmp(t->text, "volatile") && strcmp(t->text, "restrict")) {
          name = bind_strdup(t->text);
        }
      }
      while (p_at_sym(p, "(")) p_skip_balanced(p, "(", ")");
      free(cur_type);
      *out_name = name;
      *out_type = bind_strdup("rawptr");
      return true;
    }
    if (p_peek(p, 0) && p_peek(p, 0)->kind == BT_ID)
      name = bind_strdup(p_take(p)->text);
    if (!p_match(p, ")")) {
      /* Finish closing the outer '(' we already opened, then any trailing (...) */
      int depth = 1;
      while (p_peek(p, 0) && depth > 0) {
        const BindTok *t = p_take(p);
        if (!strcmp(t->text, "(")) depth++;
        else if (!strcmp(t->text, ")")) depth--;
      }
      while (p_at_sym(p, "(")) p_skip_balanced(p, "(", ")");
      free(cur_type);
      *out_name = name;
      *out_type = bind_strdup("rawptr");
      return true;
    }
    BindStrPair *params = NULL;
    size_t pcount = 0;
    bool variadic = false;
    if (!p_parse_param_list(p, &params, &pcount, &variadic)) {
      free(cur_type);
      *out_name = name;
      *out_type = NULL;
      return false;
    }
    BindBuf ft;
    bind_buf_init(&ft);
    bind_buf_puts(&ft, "fn(");
    for (size_t i = 0; i < pcount; ++i) {
      if (i > 0) bind_buf_puts(&ft, ", ");
      bind_buf_puts(&ft, params[i].body);
      free(params[i].name);
      free(params[i].body);
    }
    free(params);
    if (variadic) {
      if (pcount > 0) bind_buf_puts(&ft, ", ");
      bind_buf_puts(&ft, "...");
    }
    bind_buf_push(&ft, ')');
    if (strcmp(cur_type, "void")) {
      bind_buf_push(&ft, ' ');
      bind_buf_puts(&ft, cur_type);
    }
    free(cur_type);
    cur_type = bind_buf_take(&ft);
  } else if (p_peek(p, 0) && p_peek(p, 0)->kind == BT_ID) {
    name = bind_strdup(p_take(p)->text);
  }

  /* Array suffixes [N] */
  int64_t *dims = NULL;
  size_t dim_count = 0, dim_cap = 0;
  const char *rbrack[] = {"]"};
  while (p_match(p, "[")) {
    if (p_match(p, "]")) {
      cur_type = prepend_str(cur_ro ? "*const " : "*", cur_type);
      dim_count = 0;
      break;
    }
    BindI128 nval;
    if (!p_parse_const_until(p, rbrack, 1, &nval) || !bind_i128_fits_i64(nval)) {
      while (p_peek(p, 0) && !p_at_sym(p, "]")) p_take(p);
      p_match(p, "]");
      free(dims);
      free(cur_type);
      *out_name = name;
      *out_type = NULL;
      return false;
    }
    p_match(p, "]");
    if (dim_count == dim_cap) {
      size_t ncap = dim_cap ? dim_cap * 2 : 4;
      int64_t *nd = realloc(dims, ncap * sizeof(*nd));
      if (!nd) break;
      dims = nd;
      dim_cap = ncap;
    }
    dims[dim_count++] = (int64_t)nval.lo;
  }
  for (size_t i = dim_count; i > 0; --i) {
    BindBuf b;
    bind_buf_init(&b);
    bind_buf_printf(&b, "[%" PRId64 "]%s", dims[i - 1], cur_type);
    free(cur_type);
    cur_type = bind_buf_take(&b);
  }
  free(dims);
  *out_name = name;
  *out_type = cur_type;
  return true;
}

static bool p_parse_param_list(BindParser *p, BindStrPair **out_params, size_t *out_count, bool *out_variadic) {
  *out_params = NULL;
  *out_count = 0;
  *out_variadic = false;
  if (!p_match(p, "(")) return false;
  if (p_match(p, ")")) return false; /* Non-prototype () in C */
  if (p_peek(p, 0) && p_peek(p, 0)->kind == BT_ID && !strcmp(p_peek(p, 0)->text, "void") &&
      p_peek(p, 1) && !strcmp(p_peek(p, 1)->text, ")")) {
    p_take(p);
    p_take(p);
    return true;
  }
  BindStrPair *params = NULL;
  size_t count = 0, cap = 0;
  bool variadic = false;
  while (p_peek(p, 0) && !p_at_sym(p, ")")) {
    if (p_match(p, "...")) {
      variadic = true;
      break;
    }
    bool base_ro = false;
    BindRecord *anon = NULL;
    char *base_t = p_parse_type_specifiers(p, &base_ro, &anon);
    if (anon) record_free(anon);
    char *pname = NULL, *ptype = NULL;
    p_parse_declarator(p, base_t, base_ro, &pname, &ptype);
    free(base_t);
    p_parse_attributes(p, NULL, NULL);
    if (!ptype) {
      free(pname);
      while (p_peek(p, 0) && !p_at_sym(p, ")")) p_take(p);
      p_match(p, ")");
      for (size_t i = 0; i < count; ++i) {
        free(params[i].name);
        free(params[i].body);
      }
      free(params);
      return false;
    }
    if (!pname) {
      BindBuf nb;
      bind_buf_init(&nb);
      bind_buf_printf(&nb, "arg%zu", count);
      pname = bind_buf_take(&nb);
    }
    if (count == cap) {
      size_t ncap = cap ? cap * 2 : 8;
      BindStrPair *np = realloc(params, ncap * sizeof(*np));
      if (!np) {
        free(pname);
        free(ptype);
        for (size_t i = 0; i < count; ++i) {
          free(params[i].name);
          free(params[i].body);
        }
        free(params);
        return false;
      }
      params = np;
      cap = ncap;
    }
    params[count].name = pname;
    params[count].body = ptype;
    count++;
    if (!p_match(p, ",")) break;
  }
  if (!p_match(p, ")")) {
    for (size_t i = 0; i < count; ++i) {
      free(params[i].name);
      free(params[i].body);
    }
    free(params);
    return false;
  }
  *out_params = params;
  *out_count = count;
  *out_variadic = variadic;
  return true;
}

static void p_add_typedef(BindParser *p, const char *alias, const char *target) {
  if (p->typedef_count == p->typedef_cap) {
    size_t ncap = p->typedef_cap ? p->typedef_cap * 2 : 32;
    BindStrPair *nt = realloc(p->typedefs, ncap * sizeof(*nt));
    if (!nt) return;
    p->typedefs = nt;
    p->typedef_cap = ncap;
  }
  p->typedefs[p->typedef_count].name = bind_strdup(alias);
  p->typedefs[p->typedef_count].body = bind_strdup(target);
  p->typedef_count++;
}

static void p_parse_all(BindParser *p) {
  while (p_peek(p, 0)) {
    const BindTok *tok = p_peek(p, 0);
    if (!strcmp(tok->text, ";")) {
      p_take(p);
      continue;
    }
    if (!strcmp(tok->text, "__DYN_PACK_SET__")) {
      p_take(p);
      p_match(p, "(");
      if (p_peek(p, 0) && p_peek(p, 0)->kind == BT_INT)
        p->current_pack = atoi(p_take(p)->text);
      p_match(p, ")");
      p_match(p, ";");
      continue;
    }
    bool is_typedef = false;
    bool is_static = false;
    while (p_peek(p, 0)) {
      const char *w = p_peek(p, 0)->text;
      if (!strcmp(w, "extern") || !strcmp(w, "static") || !strcmp(w, "typedef") ||
          !strcmp(w, "inline") || !strcmp(w, "__inline") || !strcmp(w, "__inline__") ||
          !strcmp(w, "__extension__")) {
        p_take(p);
        if (!strcmp(w, "typedef")) is_typedef = true;
        else if (!strcmp(w, "static")) is_static = true;
        else if (!strcmp(w, "extern") && p_peek(p, 0) && p_peek(p, 0)->kind == BT_STR) {
          p_take(p);
          p_match(p, "{");
        }
      } else {
        break;
      }
    }
    if (p_at_sym(p, "}")) {
      p_take(p);
      continue;
    }
    bool base_ro = false;
    BindRecord *anon_rec = NULL;
    char *base_t = p_parse_type_specifiers(p, &base_ro, &anon_rec);
    if (p_match(p, ";")) {
      free(base_t);
      record_free(anon_rec);
      continue;
    }
    if (is_typedef) {
      bool anon_consumed = false;
      for (;;) {
        if (anon_rec && !anon_consumed) {
          char *tname = NULL, *dummy = NULL;
          p_parse_declarator(p, "void", false, &tname, &dummy);
          free(dummy);
          if (tname) {
            free(anon_rec->name);
            anon_rec->name = tname;
            if (p_register_record(p, anon_rec)) {
              anon_rec = NULL;
              anon_consumed = true;
            }
          }
        } else {
          char *tname = NULL, *ttype = NULL;
          p_parse_declarator(p, base_t, base_ro, &tname, &ttype);
          if (tname && ttype && strcmp(tname, ttype))
            p_add_typedef(p, tname, ttype);
          free(tname);
          free(ttype);
        }
        p_parse_attributes(p, NULL, NULL);
        if (!p_match(p, ",")) break;
      }
      p_match(p, ";");
      free(base_t);
      record_free(anon_rec);
      continue;
    }
    record_free(anon_rec);
    char *name = NULL, *decl_type = NULL;
    p_parse_declarator(p, base_t, base_ro, &name, &decl_type);
    free(base_t);
    if (p_at_sym(p, "(")) {
      BindStrPair *params = NULL;
      size_t pcount = 0;
      bool variadic = false;
      bool params_ok = p_parse_param_list(p, &params, &pcount, &variadic);
      p_parse_attributes(p, NULL, NULL);
      if (p_at_sym(p, "{")) {
        p_skip_balanced(p, "{", "}");
        for (size_t i = 0; i < pcount; ++i) {
          free(params[i].name);
          free(params[i].body);
        }
        free(params);
        free(name);
        free(decl_type);
        continue;
      }
      p_match(p, ";");
      if (is_static || !name) {
        for (size_t i = 0; i < pcount; ++i) {
          free(params[i].name);
          free(params[i].body);
        }
        free(params);
        free(name);
        free(decl_type);
        continue;
      }
      if (!params_ok || !decl_type) {
        p_add_unsupported(p, "function", name, "parameter or return type is not representable");
        for (size_t i = 0; i < pcount; ++i) {
          free(params[i].name);
          free(params[i].body);
        }
        free(params);
        free(name);
        free(decl_type);
      } else {
        if (p->fn_count == p->fn_cap) {
          size_t ncap = p->fn_cap ? p->fn_cap * 2 : 32;
          BindFn *nf = realloc(p->functions, ncap * sizeof(*nf));
          if (nf) { p->functions = nf; p->fn_cap = ncap; }
        }
        if (p->fn_count < p->fn_cap) {
          p->functions[p->fn_count].name = name;
          p->functions[p->fn_count].params = params;
          p->functions[p->fn_count].param_count = pcount;
          p->functions[p->fn_count].variadic = variadic;
          p->functions[p->fn_count].ret_type = decl_type;
          p->fn_count++;
        } else {
          for (size_t i = 0; i < pcount; ++i) {
            free(params[i].name);
            free(params[i].body);
          }
          free(params);
          free(name);
          free(decl_type);
        }
      }
      continue;
    }
    free(name);
    free(decl_type);
    while (p_peek(p, 0) && !p_at_sym(p, ";") && !p_at_sym(p, "{")) p_take(p);
    if (p_at_sym(p, "{")) p_skip_balanced(p, "{", "}");
    else p_match(p, ";");
  }
}

/* ---- Dyn Binding Generator ---- */

static void collect_opaque_from_type(const char *ty, BindStrList *known_types,
                                     const BindStrList *all_declared_aliases,
                                     BindStrList *defined_names, BindStrList *opaque_types) {
  const char *p = ty;
  while ((p = strchr(p, '*')) != NULL) {
    p++;
    if (!strncmp(p, "const", 5) && isspace((unsigned char)p[5])) {
      p += 5;
      while (*p && isspace((unsigned char)*p)) p++;
    }
    if (is_id_start(*p)) {
      const char *start = p++;
      while (is_id_cont(*p)) p++;
      if ((p - start) == 1 && *start == 'c' && *p == '.' && is_id_start(p[1])) {
        p++;
        while (is_id_cont(*p)) p++;
      }
      char *cand = bind_strndup(start, (size_t)(p - start));
      char *sc = bind_safe_name(cand);
      if (!bind_strlist_contains(known_types, cand) &&
          !bind_strlist_contains(all_declared_aliases, sc) &&
          strcmp(cand, "const") && strcmp(cand, "fn") &&
          strcmp(cand, "va_list") && strcmp(cand, "__builtin_va_list")) {
        if (!bind_strlist_contains(defined_names, sc)) {
          bind_strlist_push(defined_names, sc);
          bind_strlist_push(known_types, sc);
          bind_strlist_add_unique(known_types, cand);
          bind_strlist_push(opaque_types, sc);
        }
      }
      free(cand);
      free(sc);
    }
  }
}

static bool type_is_known(const char *ty, const BindStrList *known_types) {
  if (strstr(ty, "va_list") || strstr(ty, "__builtin_va_list")) return false;
  size_t i = 0, n = strlen(ty);
  while (i < n) {
    if (ty[i] == '[') {
      size_t j = i + 1;
      while (j < n && ty[j] >= '0' && ty[j] <= '9') j++;
      if (j < n && ty[j] == ']') {
        i = j + 1;
        continue;
      }
    }
    if (is_id_start(ty[i])) {
      size_t start = i++;
      while (i < n && is_id_cont(ty[i])) i++;
      if (i - start == 1 && ty[start] == 'c' && i < n && ty[i] == '.' && i + 1 < n && is_id_start(ty[i + 1])) {
        i++;
        while (i < n && is_id_cont(ty[i])) i++;
      }
      char *tok = bind_strndup(ty + start, i - start);
      bool ok = !strcmp(tok, "const") || !strcmp(tok, "fn") || bind_strlist_contains(known_types, tok);
      free(tok);
      if (!ok) return false;
      continue;
    }
    i++;
  }
  return true;
}

typedef struct {
  char *kind;
  char *name;
  BindStrList field_names;
} BindLayoutRec;

typedef struct {
  char *generated;
  BindLayoutRec *layout_recs;
  size_t layout_rec_count;
  char *error;
} BindGenResult;

static void gen_result_free(BindGenResult *r) {
  free(r->generated);
  for (size_t i = 0; i < r->layout_rec_count; ++i) {
    free(r->layout_recs[i].kind);
    free(r->layout_recs[i].name);
    bind_strlist_free(&r->layout_recs[i].field_names);
  }
  free(r->layout_recs);
  free(r->error);
  memset(r, 0, sizeof(*r));
}

static bool is_single_c_string_literal(const char *s, size_t len) {
  if (len < 2 || s[0] != '"' || s[len - 1] != '"') return false;
  for (size_t i = 1; i + 1 < len; ++i) {
    if (s[i] == '\\') {
      if (i + 1 >= len - 1) return false;
      i++;
      continue;
    }
    if (s[i] == '"' || s[i] == '\n') return false;
  }
  return true;
}

static bool parse_c_float_macro(const char *s, size_t len, bool *is_f32, char **out_lit) {
  /* Strip matching outer parentheses and whitespace, e.g. (-1.5f). */
  size_t a = 0, b = len;
  for (;;) {
    while (a < b && isspace((unsigned char)s[a])) a++;
    while (b > a && isspace((unsigned char)s[b - 1])) b--;
    if (b - a >= 2 && s[a] == '(' && s[b - 1] == ')') {
      int depth = 0;
      bool wraps = true;
      for (size_t i = a; i < b; ++i) {
        if (s[i] == '(') depth++;
        else if (s[i] == ')') {
          depth--;
          if (depth == 0 && i + 1 < b) { wraps = false; break; }
        }
      }
      if (wraps && depth == 0) { a++; b--; continue; }
    }
    break;
  }
  if (a >= b) return false;
  bool neg = false;
  if (s[a] == '-' || s[a] == '+') {
    neg = (s[a] == '-');
    a++;
    while (a < b && isspace((unsigned char)s[a])) a++;
  }
  if (a >= b) return false;
  if (b - a >= 2 && s[a] == '0' && (s[a + 1] == 'x' || s[a + 1] == 'X')) return false;
  bool f32_suffix = false;
  if (s[b - 1] == 'f' || s[b - 1] == 'F') { f32_suffix = true; b--; }
  else if (s[b - 1] == 'l' || s[b - 1] == 'L') { b--; }
  if (a >= b) return false;
  bool saw_digit = false, saw_dot = false, saw_exp = false;
  size_t i = a;
  while (i < b && isdigit((unsigned char)s[i])) { saw_digit = true; i++; }
  if (i < b && s[i] == '.') {
    saw_dot = true;
    i++;
    while (i < b && isdigit((unsigned char)s[i])) { saw_digit = true; i++; }
  }
  if (!saw_digit) return false;
  if (i < b && (s[i] == 'e' || s[i] == 'E')) {
    saw_exp = true;
    i++;
    if (i < b && (s[i] == '+' || s[i] == '-')) i++;
    size_t ed = i;
    while (i < b && isdigit((unsigned char)s[i])) i++;
    if (i == ed) return false;
  }
  if (i != b || (!saw_dot && !saw_exp && !f32_suffix)) return false;
  BindBuf lit;
  bind_buf_init(&lit);
  if (neg) bind_buf_push(&lit, '-');
  if (s[a] == '.') bind_buf_push(&lit, '0');
  bind_buf_append(&lit, s + a, b - a);
  if (s[b - 1] == '.') bind_buf_push(&lit, '0');
  else if (!saw_dot && !saw_exp) bind_buf_puts(&lit, ".0");
  *is_f32 = f32_suffix;
  *out_lit = bind_buf_take(&lit);
  return true;
}

static bool bind_generate(const char *source, const char *header_path,
                          const BindStrList *include_dirs,
                          const BindStrPair *defines, size_t define_count,
                          BindGenResult *out) {
  memset(out, 0, sizeof(*out));
  BindPP pp;
  bind_pp_init(&pp);
  for (size_t i = 0; i < include_dirs->count; ++i)
    bind_strlist_push(&pp.include_dirs, include_dirs->items[i]);
  for (size_t i = 0; i < define_count; ++i)
    bind_pp_define_obj(&pp, defines[i].name, defines[i].body);

  char *preprocessed = bind_pp_preprocess(&pp, source, header_path, 0);
  if (!preprocessed) {
    out->error = bind_strdup(pp.error ? pp.error : "preprocessing failed");
    bind_pp_free(&pp);
    return false;
  }

  /* Evaluate top-level constant macros */
  BindConstEnv const_env = {0};
  BindStrList macro_names = {0};
  BindStrList macro_lines = {0};
  BindStrList seen_macros = {0};
  BindStrList unsupported_macros = {0};
  for (size_t i = 0; i < pp.unsupported_macros.count; ++i)
    bind_strlist_push(&unsupported_macros, pp.unsupported_macros.items[i]);

  for (size_t i = 0; i < pp.const_macro_count; ++i) {
    const char *mname = pp.const_macros[i].name;
    const char *raw_body = pp.const_macros[i].body;
    if (bind_strlist_contains(&seen_macros, mname)) continue;
    bind_strlist_push(&seen_macros, mname);
    char *exp_raw = bind_pp_expand(&pp, raw_body);
    if (!exp_raw) {
      out->error = bind_strdup(pp.error ? pp.error : "macro expansion failed");
      free(preprocessed);
      bind_const_env_free(&const_env);
      bind_strlist_free(&macro_names);
      bind_strlist_free(&macro_lines);
      bind_strlist_free(&seen_macros);
      bind_strlist_free(&unsupported_macros);
      bind_pp_free(&pp);
      return false;
    }
    /* Trim whitespace */
    size_t a = 0, b = strlen(exp_raw);
    while (a < b && isspace((unsigned char)exp_raw[a])) a++;
    while (b > a && isspace((unsigned char)exp_raw[b - 1])) b--;
    char *expanded = bind_strndup(exp_raw + a, b - a);
    free(exp_raw);

    size_t elen = strlen(expanded);
    if (is_single_c_string_literal(expanded, elen)) {
      char *lit = NULL, *err = NULL;
      if (!bind_translate_string_literal(expanded, elen, &lit, &err)) {
        BindBuf u;
        bind_buf_init(&u);
        bind_buf_printf(&u, "macro %s: %s", mname, err ? err : "invalid string literal");
        bind_strlist_push_owned(&unsupported_macros, bind_buf_take(&u));
        free(err);
      } else {
        char *sname = bind_safe_name(mname);
        BindBuf line;
        bind_buf_init(&line);
        bind_buf_printf(&line, "pub const %s: []const u8 = %s", sname, lit);
        bind_strlist_push_owned(&macro_names, sname);
        bind_strlist_push_owned(&macro_lines, bind_buf_take(&line));
        free(lit);
      }
      free(expanded);
      continue;
    }
    BindI128 val;
    if (!bind_eval_const_expr(expanded, &const_env, false, &val)) {
      bool is_f32 = false;
      char *flit = NULL;
      if (parse_c_float_macro(expanded, elen, &is_f32, &flit)) {
        char *sname = bind_safe_name(mname);
        BindBuf line;
        bind_buf_init(&line);
        bind_buf_printf(&line, "pub const %s: %s = %s", sname, is_f32 ? "f32" : "f64", flit);
        bind_strlist_push_owned(&macro_names, sname);
        bind_strlist_push_owned(&macro_lines, bind_buf_take(&line));
        free(flit);
        free(expanded);
        continue;
      }
      BindBuf u;
      bind_buf_init(&u);
      bind_buf_printf(&u, "macro %s: expression is not a standalone constant or string", mname);
      bind_strlist_push_owned(&unsupported_macros, bind_buf_take(&u));
      free(expanded);
      continue;
    }
    free(expanded);
    bind_const_env_set(&const_env, mname, val);
    if (bind_i128_fits_u64(val)) {
      char *sname = bind_safe_name(mname);
      BindBuf line;
      bind_buf_init(&line);
      bind_buf_printf(&line, "pub const %s: u64 = %" PRIu64, sname, val.lo);
      bind_strlist_push_owned(&macro_names, sname);
      bind_strlist_push_owned(&macro_lines, bind_buf_take(&line));
    } else if (bind_i128_fits_i64(val)) {
      char *sname = bind_safe_name(mname);
      BindBuf line;
      bind_buf_init(&line);
      bind_buf_printf(&line, "pub const %s: i64 = %" PRId64, sname, (int64_t)val.lo);
      bind_strlist_push_owned(&macro_names, sname);
      bind_strlist_push_owned(&macro_lines, bind_buf_take(&line));
    }
  }
  bind_strlist_free(&seen_macros);
  bind_pp_free(&pp);

  BindParser parser;
  parser_init(&parser, preprocessed, &const_env);
  free(preprocessed);
  bind_const_env_free(&const_env);
  p_parse_all(&parser);

  BindBuf output;
  bind_buf_init(&output);
  bind_buf_puts(&output, "#file(raw)\nuse \"core/c\"\n\n");

  BindStrList defined_names = {0};
  BindStrList known_types = {0};
  static const char *const builtin_types[] = {
      "void", "bool", "i8", "i16", "i32", "i64", "i128", "u8", "u16", "u32", "u64", "u128",
      "isize", "usize", "f32", "f64", "rawptr", "any", "str",
      "c.char", "c.schar", "c.uchar", "c.short", "c.ushort", "c.int", "c.uint",
      "c.long", "c.unsigned_long", "c.ulong", "c.longlong", "c.ulonglong", "c.size", "c.ssize",
  };
  for (size_t i = 0; i < sizeof(builtin_types) / sizeof(*builtin_types); ++i)
    bind_strlist_push(&known_types, builtin_types[i]);

  /* 1. Enums */
  for (size_t i = 0; i < parser.enum_count; ++i) {
    BindEnum *en = &parser.enums[i];
    char *ename = bind_safe_name(en->name);
    if (bind_strlist_contains(&defined_names, ename)) {
      free(ename);
      continue;
    }
    bind_strlist_push(&defined_names, ename);
    bind_strlist_add_unique(&known_types, ename);
    bind_buf_printf(&output, "pub type %s = i32\n", ename);
    for (size_t j = 0; j < en->item_count; ++j) {
      char *iname = bind_safe_name(en->items[j].name);
      if (!bind_strlist_contains(&defined_names, iname)) {
        bind_strlist_push(&defined_names, iname);
        bind_buf_printf(&output, "pub const %s: %s = %" PRId64 "\n", iname, ename, en->items[j].val);
      }
      free(iname);
    }
    bind_buf_push(&output, '\n');
    free(ename);
  }

  /* 2. Collect deduplicated records */
  BindRecord **emitted_records = malloc((parser.record_count + 1) * sizeof(*emitted_records));
  size_t emitted_rec_count = 0;
  for (size_t i = 0; i < parser.record_count; ++i) {
    BindRecord *rec = parser.records[i];
    char *rname = bind_safe_name(rec->name);
    if (bind_strlist_contains(&defined_names, rname)) {
      free(rname);
      continue;
    }
    bind_strlist_push(&defined_names, rname);
    bind_strlist_add_unique(&known_types, rname);
    bind_strlist_add_unique(&known_types, rec->name);
    emitted_records[emitted_rec_count++] = rec;
    free(rname);
  }

  /* 3. Collect pending typedef aliases */
  BindStrPair *pending = malloc((parser.typedef_count + 1) * sizeof(*pending));
  size_t pending_count = 0;
  BindStrList seen_aliases = {0};
  for (size_t i = 0; i < parser.typedef_count; ++i) {
    char *aname = bind_safe_name(parser.typedefs[i].name);
    const char *target = parser.typedefs[i].body;
    if (bind_strlist_contains(&defined_names, aname) ||
        bind_strlist_contains(&seen_aliases, aname) ||
        !strcmp(aname, target) || strstr(target, "va_list")) {
      free(aname);
      continue;
    }
    bind_strlist_push(&seen_aliases, aname);
    pending[pending_count].name = aname;
    pending[pending_count].body = bind_strdup(target);
    pending_count++;
  }

  /* 4. Synthesize opaque forward-declared structs behind pointers */
  BindStrList opaque_types = {0};
  for (size_t i = 0; i < emitted_rec_count; ++i)
    for (size_t j = 0; j < emitted_records[i]->field_count; ++j)
      collect_opaque_from_type(emitted_records[i]->fields[j].dyn_type, &known_types,
                               &seen_aliases, &defined_names, &opaque_types);
  for (size_t i = 0; i < pending_count; ++i)
    collect_opaque_from_type(pending[i].body, &known_types, &seen_aliases, &defined_names, &opaque_types);
  for (size_t i = 0; i < parser.fn_count; ++i) {
    collect_opaque_from_type(parser.functions[i].ret_type, &known_types, &seen_aliases, &defined_names, &opaque_types);
    for (size_t j = 0; j < parser.functions[i].param_count; ++j)
      collect_opaque_from_type(parser.functions[i].params[j].body, &known_types,
                               &seen_aliases, &defined_names, &opaque_types);
  }
  bind_strlist_free(&seen_aliases);

  /* 5. Iteratively resolve typedef chains */
  BindStrPair *emitted_aliases = malloc((pending_count + 1) * sizeof(*emitted_aliases));
  size_t emitted_alias_count = 0;
  bool changed = true;
  while (changed) {
    changed = false;
    size_t keep = 0;
    for (size_t i = 0; i < pending_count; ++i) {
      if (type_is_known(pending[i].body, &known_types)) {
        bind_strlist_push(&defined_names, pending[i].name);
        bind_strlist_add_unique(&known_types, pending[i].name);
        emitted_aliases[emitted_alias_count++] = pending[i];
        changed = true;
      } else {
        pending[keep++] = pending[i];
      }
    }
    pending_count = keep;
  }
  for (size_t i = 0; i < pending_count; ++i) {
    BindBuf r;
    bind_buf_init(&r);
    bind_buf_printf(&r, "references unresolved foreign type %s", pending[i].body);
    p_add_unsupported(&parser, "typedef", pending[i].name, r.data);
    bind_buf_free(&r);
    free(pending[i].name);
    free(pending[i].body);
  }
  free(pending);

  /* Emit macro constants */
  bool wrote_macro = false;
  for (size_t i = 0; i < macro_lines.count; ++i) {
    if (bind_strlist_contains(&defined_names, macro_names.items[i])) continue;
    bind_strlist_push(&defined_names, macro_names.items[i]);
    bind_buf_puts(&output, macro_lines.items[i]);
    bind_buf_push(&output, '\n');
    wrote_macro = true;
  }
  if (wrote_macro) bind_buf_push(&output, '\n');

  /* Emit opaque structs */
  for (size_t i = 0; i < opaque_types.count; ++i)
    bind_buf_printf(&output, "pub struct %s { _opaque: u8 }\n", opaque_types.items[i]);
  if (opaque_types.count > 0) bind_buf_push(&output, '\n');

  /* Emit full records */
  out->layout_recs = calloc(emitted_rec_count + 1, sizeof(*out->layout_recs));
  for (size_t i = 0; i < emitted_rec_count; ++i) {
    BindRecord *rec = emitted_records[i];
    bool all_ok = true;
    for (size_t j = 0; j < rec->field_count; ++j) {
      if (!type_is_known(rec->fields[j].dyn_type, &known_types)) {
        all_ok = false;
        break;
      }
    }
    char *rname = bind_safe_name(rec->name);
    if (!all_ok) {
      p_add_unsupported(&parser, "record", rec->name, "references unresolved foreign type");
      bind_buf_printf(&output, "pub struct %s { _opaque: u8 }\n\n", rname);
      free(rname);
      continue;
    }
    BindLayoutRec *lr = &out->layout_recs[out->layout_rec_count++];
    lr->kind = bind_strdup(rec->kind);
    lr->name = bind_strdup(rname);
    bind_buf_puts(&output, "pub ");
    if (rec->alignment > 0) bind_buf_printf(&output, "align(%" PRId64 ") ", rec->alignment);
    if (rec->packed) bind_buf_puts(&output, "packed ");
    bind_buf_printf(&output, "%s %s {\n", rec->kind, rname);
    for (size_t j = 0; j < rec->field_count; ++j) {
      char *fname = bind_safe_name(rec->fields[j].name);
      bind_buf_printf(&output, "  %s: %s,\n", fname, rec->fields[j].dyn_type);
      bind_strlist_push_owned(&lr->field_names, fname);
    }
    bind_buf_puts(&output, "}\n\n");
    free(rname);
  }
  free(emitted_records);

  /* Emit typedef aliases */
  bool wrote_alias = false;
  for (size_t i = 0; i < emitted_alias_count; ++i) {
    if (!type_is_known(emitted_aliases[i].body, &known_types)) {
      BindBuf r;
      bind_buf_init(&r);
      bind_buf_printf(&r, "references unresolved foreign type %s", emitted_aliases[i].body);
      p_add_unsupported(&parser, "typedef", emitted_aliases[i].name, r.data);
      bind_buf_free(&r);
    } else {
      bind_buf_printf(&output, "pub type %s = %s\n", emitted_aliases[i].name, emitted_aliases[i].body);
      wrote_alias = true;
    }
    free(emitted_aliases[i].name);
    free(emitted_aliases[i].body);
  }
  free(emitted_aliases);
  if (wrote_alias) bind_buf_push(&output, '\n');

  /* Emit extern functions */
  bool wrote_fn = false;
  for (size_t i = 0; i < parser.fn_count; ++i) {
    BindFn *fn = &parser.functions[i];
    char *fname = bind_safe_name(fn->name);
    if (bind_strlist_contains(&defined_names, fname)) {
      free(fname);
      continue;
    }
    bool ok = !strcmp(fn->ret_type, "void") || type_is_known(fn->ret_type, &known_types);
    for (size_t j = 0; ok && j < fn->param_count; ++j)
      if (!type_is_known(fn->params[j].body, &known_types)) ok = false;
    if (!ok) {
      p_add_unsupported(&parser, "function", fn->name, "uses ABI-opaque or unresolved parameter/return type");
      free(fname);
      continue;
    }
    bind_strlist_push(&defined_names, fname);
    bind_buf_printf(&output, "pub extern fn %s \"%s\"(", fname, fn->name);
    for (size_t j = 0; j < fn->param_count; ++j) {
      if (j > 0) bind_buf_puts(&output, ", ");
      char *pname = bind_safe_name(fn->params[j].name);
      bind_buf_printf(&output, "%s: %s", pname, fn->params[j].body);
      free(pname);
    }
    if (fn->variadic) {
      if (fn->param_count > 0) bind_buf_puts(&output, ", ");
      bind_buf_puts(&output, "...");
    }
    bind_buf_push(&output, ')');
    if (strcmp(fn->ret_type, "void")) {
      bind_buf_push(&output, ' ');
      bind_buf_puts(&output, fn->ret_type);
    }
    bind_buf_push(&output, '\n');
    wrote_fn = true;
    free(fname);
  }
  if (wrote_fn) bind_buf_push(&output, '\n');

  /* Unsupported declarations block */
  if (parser.unsupported.count > 0 || unsupported_macros.count > 0) {
    bind_buf_puts(&output, "// Unsupported declarations (write explicit bindings or a C adapter):\n");
    for (size_t i = 0; i < parser.unsupported.count; ++i)
      bind_buf_printf(&output, "// %s\n", parser.unsupported.items[i]);
    for (size_t i = 0; i < unsupported_macros.count; ++i)
      bind_buf_printf(&output, "// %s\n", unsupported_macros.items[i]);
  }

  /* Trim trailing whitespace and append single newline */
  while (output.len > 0 && isspace((unsigned char)output.data[output.len - 1]))
    output.len--;
  bind_buf_push(&output, '\n');
  out->generated = bind_buf_take(&output);

  bind_strlist_free(&macro_names);
  bind_strlist_free(&macro_lines);
  bind_strlist_free(&unsupported_macros);
  bind_strlist_free(&defined_names);
  bind_strlist_free(&known_types);
  bind_strlist_free(&opaque_types);
  parser_free(&parser);
  return true;
}

/* ---- Shell-like word splitting (for --cc) ---- */

static bool split_shell_words(const char *cmd, BindStrList *out) {
  size_t i = 0, n = strlen(cmd);
  while (i < n) {
    while (i < n && isspace((unsigned char)cmd[i])) i++;
    if (i >= n) break;
    BindBuf w;
    bind_buf_init(&w);
    char quote = 0;
    while (i < n) {
      char c = cmd[i];
      if (quote) {
        if (c == quote) {
          quote = 0;
          i++;
        } else if (quote == '"' && c == '\\' && i + 1 < n) {
          bind_buf_push(&w, cmd[i + 1]);
          i += 2;
        } else {
          bind_buf_push(&w, c);
          i++;
        }
      } else {
        if (isspace((unsigned char)c)) break;
        if (c == '\'' || c == '"') {
          quote = c;
          i++;
        } else if (c == '\\' && i + 1 < n) {
          bind_buf_push(&w, cmd[i + 1]);
          i += 2;
        } else {
          bind_buf_push(&w, c);
          i++;
        }
      }
    }
    bind_strlist_push_owned(out, bind_buf_take(&w));
  }
  return out->count > 0;
}

/* ---- Temp directory & cleanup ---- */

static char *make_temp_dir(void) {
#ifdef _WIN32
  char base[MAX_PATH];
  DWORD n = GetTempPathA(MAX_PATH, base);
  if (!n || n >= MAX_PATH) return NULL;
  for (unsigned attempt = 0; attempt < 256; ++attempt) {
    char path[MAX_PATH + 64];
    snprintf(path, sizeof(path), "%sdyn-bind-layout-%u-%u", base, (unsigned)_getpid(), attempt);
    if (mkdir(path, 0700) == 0) return bind_strdup(path);
  }
  return NULL;
#else
  const char *tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = "/tmp";
  BindBuf tmpl;
  bind_buf_init(&tmpl);
  bind_buf_printf(&tmpl, "%s/dyn-bind-layout-XXXXXX", tmp);
  char *res = mkdtemp(tmpl.data);
  if (!res) {
    bind_buf_free(&tmpl);
    return NULL;
  }
  return bind_buf_take(&tmpl);
#endif
}

static void remove_tree(const char *path) {
  DIR *d = opendir(path);
  if (d) {
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
      if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
      BindBuf child;
      bind_buf_init(&child);
      bind_buf_printf(&child, "%s/%s", path, e->d_name);
      struct stat st;
      if (lstat(child.data, &st) == 0 && S_ISDIR(st.st_mode))
        remove_tree(child.data);
      else
        unlink(child.data);
      bind_buf_free(&child);
    }
    closedir(d);
    rmdir(path);
  } else {
    unlink(path);
  }
}

/* ---- Layout verification ---- */

static bool source_has_tagged_record(const char *source, const char *kind, const char *name) {
  size_t klen = strlen(kind), nlen = strlen(name);
  const char *p = source;
  while ((p = strstr(p, kind)) != NULL) {
    bool left_ok = (p == source) || !is_id_cont(p[-1]);
    bool right_ok = !is_id_cont(p[klen]);
    if (left_ok && right_ok) {
      const char *q = p + klen;
      while (*q && *q != '{' && *q != ';') {
        if (is_id_start(*q)) {
          const char *s = q;
          while (is_id_cont(*q)) q++;
          if ((size_t)(q - s) == nlen && memcmp(s, name, nlen) == 0) {
            const char *r = q;
            while (*r && isspace((unsigned char)*r)) r++;
            if (*r == '{') return true;
          }
        } else {
          q++;
        }
      }
    }
    p += klen;
  }
  return false;
}

typedef struct {
  bool requested;
  bool failed;
  char *target;
  BindStrList compiler;
  size_t records;
  size_t checks;
  char *status;
  char *reason;
} BindLayoutReport;

static void layout_report_free(BindLayoutReport *lr) {
  free(lr->target);
  bind_strlist_free(&lr->compiler);
  free(lr->status);
  free(lr->reason);
  memset(lr, 0, sizeof(*lr));
}

static bool bind_verify_layout(const char *header_path, const char *source,
                               const BindGenResult *gen, const char *target,
                               const char *cc_cmd, const char *dyn_exe,
                               bool execute, const BindStrList *include_dirs,
                               BindLayoutReport *rep) {
  memset(rep, 0, sizeof(*rep));
  rep->requested = true;
  if (gen->layout_rec_count == 0) {
    rep->failed = true;
    rep->status = bind_strdup("failed");
    rep->reason = bind_strdup("no generated records to verify");
    return false;
  }
  BindStrList cc_words = {0};
  if (!split_shell_words(cc_cmd, &cc_words)) {
    rep->failed = true;
    rep->status = bind_strdup("failed");
    rep->reason = bind_strdup("empty --cc command");
    return false;
  }
  char *resolved_hdr = realpath(header_path, NULL);
  if (!resolved_hdr) resolved_hdr = bind_strdup(header_path);
  char *tmpdir = make_temp_dir();
  if (!tmpdir) {
    free(resolved_hdr);
    bind_strlist_free(&cc_words);
    rep->failed = true;
    rep->status = bind_strdup("failed");
    rep->reason = bind_strdup("could not create temporary directory");
    return false;
  }

  BindBuf c_src, decls, checks;
  bind_buf_init(&c_src);
  bind_buf_init(&decls);
  bind_buf_init(&checks);
  bind_buf_puts(&c_src, "#include <stddef.h>\n#include ");
  bind_json_escape(&c_src, resolved_hdr);
  bind_buf_push(&c_src, '\n');
  free(resolved_hdr);

  size_t check_count = 0;
  for (size_t i = 0; i < gen->layout_rec_count; ++i) {
    const BindLayoutRec *lr = &gen->layout_recs[i];
    bool tagged = source_has_tagged_record(source, lr->kind, lr->name);
    BindBuf ctype_b;
    bind_buf_init(&ctype_b);
    if (tagged) bind_buf_printf(&ctype_b, "%s %s", lr->kind, lr->name);
    else bind_buf_puts(&ctype_b, lr->name);
    char *ctype = bind_buf_take(&ctype_b);

    bind_buf_printf(&checks, "layout_%s: %s = %s{}\n", lr->name, lr->name, lr->name);

    /* sizeof and _Alignof */
    for (int k = 0; k < 2; ++k) {
      BindBuf cexpr, dexpr;
      bind_buf_init(&cexpr);
      bind_buf_init(&dexpr);
      if (k == 0) {
        bind_buf_printf(&cexpr, "sizeof(%s)", ctype);
        bind_buf_printf(&dexpr, "#typeof(%s).size", lr->name);
      } else {
        bind_buf_printf(&cexpr, "_Alignof(%s)", ctype);
        bind_buf_printf(&dexpr, "#typeof(%s).alignment", lr->name);
      }
      bind_buf_printf(&c_src, "size_t dyn_binding_layout_%zu(void) { return %s; }\n", check_count, cexpr.data);
      bind_buf_printf(&decls, "extern fn dyn_binding_layout_%zu \"dyn_binding_layout_%zu\"() usize\n", check_count, check_count);
      bind_buf_printf(&checks, "if dyn_binding_layout_%zu() != %s { #panic(\"layout: %s %s\") }\n",
                      check_count, dexpr.data, lr->name, cexpr.data);
      bind_buf_free(&cexpr);
      bind_buf_free(&dexpr);
      check_count++;
    }

    if (!strcmp(lr->kind, "struct")) {
      for (size_t j = 0; j < lr->field_names.count; ++j) {
        const char *fname = lr->field_names.items[j];
        const char *c_field = fname;
        if (!strncmp(fname, "c_", 2) && bind_is_keyword(fname + 2)) c_field = fname + 2;
        BindBuf cexpr, dexpr;
        bind_buf_init(&cexpr);
        bind_buf_init(&dexpr);
        bind_buf_printf(&cexpr, "offsetof(%s,%s)", ctype, c_field);
        bind_buf_printf(&dexpr, "(#cast(usize, &layout_%s.%s) - #cast(usize, &layout_%s))",
                        lr->name, fname, lr->name);
        bind_buf_printf(&c_src, "size_t dyn_binding_layout_%zu(void) { return %s; }\n", check_count, cexpr.data);
        bind_buf_printf(&decls, "extern fn dyn_binding_layout_%zu \"dyn_binding_layout_%zu\"() usize\n", check_count, check_count);
        bind_buf_printf(&checks, "if dyn_binding_layout_%zu() != %s { #panic(\"layout: %s %s\") }\n",
                        check_count, dexpr.data, lr->name, cexpr.data);
        bind_buf_free(&cexpr);
        bind_buf_free(&dexpr);
        check_count++;
      }
    }
    free(ctype);
  }

  BindBuf main_dyn;
  bind_buf_init(&main_dyn);
  bind_buf_puts(&main_dyn, "#file(raw)\n");
  if (decls.data) bind_buf_puts(&main_dyn, decls.data);
  bind_buf_puts(&main_dyn, "fn main() {\n");
  if (checks.data) bind_buf_puts(&main_dyn, checks.data);
  bind_buf_puts(&main_dyn, "}\n");

  BindBuf p_bind, p_c, p_main, p_obj, p_probe;
  bind_buf_init(&p_bind); bind_buf_printf(&p_bind, "%s/bindings.dyn", tmpdir);
  bind_buf_init(&p_c); bind_buf_printf(&p_c, "%s/layout.c", tmpdir);
  bind_buf_init(&p_main); bind_buf_printf(&p_main, "%s/main.dyn", tmpdir);
  bind_buf_init(&p_obj); bind_buf_printf(&p_obj, "%s/layout.o", tmpdir);
  bind_buf_init(&p_probe); bind_buf_printf(&p_probe, "%s/probe", tmpdir);

  bool ok = bind_write_file(p_bind.data, gen->generated, strlen(gen->generated)) &&
            bind_write_file(p_c.data, c_src.data, c_src.len) &&
            bind_write_file(p_main.data, main_dyn.data, main_dyn.len);
  bind_buf_free(&c_src);
  bind_buf_free(&decls);
  bind_buf_free(&checks);
  bind_buf_free(&main_dyn);

  if (!ok) {
    rep->failed = true;
    rep->status = bind_strdup("failed");
    rep->reason = bind_strdup("failed writing layout probe sources");
    goto cleanup;
  }

  /* Compile layout.c -> layout.o */
  {
    BindStrList argv_s = {0};
    for (size_t i = 0; i < cc_words.count; ++i) bind_strlist_push(&argv_s, cc_words.items[i]);
    bind_strlist_push(&argv_s, "-std=c11");
    bind_strlist_push(&argv_s, "-fno-stack-protector");
    bind_strlist_push(&argv_s, "-fno-sanitize=all");
    for (size_t i = 0; i < include_dirs->count; ++i) {
      BindBuf inc;
      bind_buf_init(&inc);
      bind_buf_printf(&inc, "-I%s", include_dirs->items[i]);
      bind_strlist_push_owned(&argv_s, bind_buf_take(&inc));
    }
    bind_strlist_push(&argv_s, "-c");
    bind_strlist_push(&argv_s, p_c.data);
    bind_strlist_push(&argv_s, "-o");
    bind_strlist_push(&argv_s, p_obj.data);
    char **argv = calloc(argv_s.count + 1, sizeof(*argv));
    for (size_t i = 0; i < argv_s.count; ++i) argv[i] = argv_s.items[i];
    int rc = dyn_host_spawn(argv);
    free(argv);
    bind_strlist_free(&argv_s);
    if (rc != 0) {
      BindBuf r;
      bind_buf_init(&r);
      bind_buf_printf(&r, "C layout compiler exited with status %d", rc);
      rep->failed = true;
      rep->status = bind_strdup("failed");
      rep->reason = bind_buf_take(&r);
      ok = false;
      goto cleanup;
    }
  }

  /* Build Dyn layout probe */
  {
    char *argv[] = {
        (char *)dyn_exe, "build", tmpdir, "--target", (char *)target,
        "--no-cache", "--quiet", "--link", p_obj.data, "--output", p_probe.data, NULL
    };
    int rc = dyn_host_spawn(argv);
    if (rc != 0) {
      BindBuf r;
      bind_buf_init(&r);
      bind_buf_printf(&r, "dyn build layout probe exited with status %d", rc);
      rep->failed = true;
      rep->status = bind_strdup("failed");
      rep->reason = bind_buf_take(&r);
      ok = false;
      goto cleanup;
    }
  }

  if (execute) {
    char *argv[] = {p_probe.data, NULL};
    int rc = dyn_host_spawn(argv);
    if (rc != 0) {
      BindBuf r;
      bind_buf_init(&r);
      bind_buf_printf(&r, "layout probe execution exited with status %d", rc);
      rep->failed = true;
      rep->status = bind_strdup("failed");
      rep->reason = bind_buf_take(&r);
      ok = false;
      goto cleanup;
    }
  }

  rep->target = bind_strdup(target);
  rep->compiler = cc_words;
  cc_words.items = NULL;
  cc_words.count = cc_words.cap = 0;
  rep->records = gen->layout_rec_count;
  rep->checks = check_count;
  rep->status = bind_strdup(execute ? "executed" : "cross-linked-only");

cleanup:
  remove_tree(tmpdir);
  free(tmpdir);
  bind_strlist_free(&cc_words);
  bind_buf_free(&p_bind);
  bind_buf_free(&p_c);
  bind_buf_free(&p_main);
  bind_buf_free(&p_obj);
  bind_buf_free(&p_probe);
  return ok;
}

/* ---- JSON Report Generation ---- */

static int find_identifier_line(const char *source, const char *name) {
  size_t nlen = strlen(name);
  if (!nlen) return -1;
  const char *p = source;
  while ((p = strstr(p, name)) != NULL) {
    bool left_ok = (p == source) || !is_id_cont(p[-1]);
    bool right_ok = !is_id_cont(p[nlen]);
    if (left_ok && right_ok) {
      int line = 1;
      for (const char *q = source; q < p; ++q)
        if (*q == '\n') line++;
      return line;
    }
    p += 1;
  }
  return -1;
}

static char *bind_build_report_json(const char *header_path, const char *source,
                                    const char *generated, const BindLayoutReport *lv) {
  static const char *const kinds[] = {"function", "macro", "enum", "struct", "union", "typedef", "record"};
  BindBuf b;
  bind_buf_init(&b);
  bind_buf_puts(&b, "{\n");
  bind_buf_puts(&b, "  \"schema\": 1,\n");
  bind_buf_puts(&b, "  \"source\": ");
  bind_json_escape(&b, header_path);
  bind_buf_puts(&b, ",\n");
  bind_buf_puts(&b, "  \"frontend\": \"c11-preprocessor-parser\",\n");
  bind_buf_puts(&b, "  \"completeness\": \"C11 preprocessor + recursive-descent parser (structs, packed, align, unions, enums, typedefs, callbacks)\",\n");
  bind_buf_puts(&b, "  \"unsupported\": [");

  bool first_om = true;
  const char *p = generated;
  while (*p) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    if (len > 3 && !strncmp(p, "// ", 3)) {
      const char *rest = p + 3;
      size_t rlen = len - 3;
      for (size_t k = 0; k < sizeof(kinds) / sizeof(*kinds); ++k) {
        size_t klen = strlen(kinds[k]);
        if (rlen > klen + 1 && !strncmp(rest, kinds[k], klen) && rest[klen] == ' ') {
          const char *name_s = rest + klen + 1;
          const char *colon = memchr(name_s, ':', rlen - (klen + 1));
          if (colon && colon > name_s && (size_t)(colon - rest) + 2 <= rlen && colon[1] == ' ') {
            char *name = bind_strndup(name_s, (size_t)(colon - name_s));
            char *reason = bind_strndup(colon + 2, (size_t)((rest + rlen) - (colon + 2)));
            int line = find_identifier_line(source, name);
            if (!first_om) bind_buf_puts(&b, ",");
            first_om = false;
            bind_buf_puts(&b, "\n    {\n      \"kind\": ");
            bind_json_escape(&b, kinds[k]);
            bind_buf_puts(&b, ",\n      \"name\": ");
            bind_json_escape(&b, name);
            bind_buf_puts(&b, ",\n      \"reason\": ");
            bind_json_escape(&b, reason);
            if (line > 0) bind_buf_printf(&b, ",\n      \"line\": %d\n    }", line);
            else bind_buf_puts(&b, ",\n      \"line\": null\n    }");
            free(name);
            free(reason);
          }
          break;
        }
      }
    }
    p = nl ? nl + 1 : p + len;
  }
  if (!first_om) bind_buf_puts(&b, "\n  ");
  bind_buf_puts(&b, "],\n");

  bind_buf_puts(&b, "  \"layout_verification\": ");
  if (!lv || !lv->requested) {
    bind_buf_puts(&b, "\"not requested\"");
  } else if (lv->failed) {
    bind_buf_puts(&b, "{\n    \"status\": \"failed\",\n    \"reason\": ");
    bind_json_escape(&b, lv->reason ? lv->reason : "layout verification failed");
    bind_buf_puts(&b, "\n  }");
  } else {
    bind_buf_puts(&b, "{\n    \"target\": ");
    bind_json_escape(&b, lv->target ? lv->target : "");
    bind_buf_puts(&b, ",\n    \"compiler\": [");
    for (size_t i = 0; i < lv->compiler.count; ++i) {
      if (i > 0) bind_buf_puts(&b, ", ");
      bind_json_escape(&b, lv->compiler.items[i]);
    }
    bind_buf_printf(&b, "],\n    \"records\": %zu,\n    \"checks\": %zu,\n    \"status\": ",
                    lv->records, lv->checks);
    bind_json_escape(&b, lv->status ? lv->status : "");
    bind_buf_puts(&b, "\n  }");
  }
  bind_buf_puts(&b, "\n}\n");
  return bind_buf_take(&b);
}

/* ---- CLI entry point: `dyn bind` ---- */

static char *trim_cstr(const char *s, size_t n) {
  size_t a = 0, b = n;
  while (a < b && isspace((unsigned char)s[a])) a++;
  while (b > a && isspace((unsigned char)s[b - 1])) b--;
  return bind_strndup(s + a, b - a);
}

int dyn_bind_command(int argc, char **argv) {
  const char *header = NULL;
  const char *output_path = NULL;
  const char *report_path = NULL;
  const char *verify_target = NULL;
  const char *cc_cmd = getenv("CC");
  if (!cc_cmd || !*cc_cmd) cc_cmd = "cc";
  const char *dyn_exe_arg = NULL;
  bool run_layout = false;

  BindStrList include_dirs = {0};
  BindStrPair *defines = NULL;
  size_t define_count = 0, define_cap = 0;
  int exit_code = 0;

  for (int i = 2; i < argc; ++i) {
    const char *a = argv[i];
    if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      dyn_cli_help("bind");
      goto cleanup;
    }
    if (!strcmp(a, "-o") || !strcmp(a, "--output")) {
      if (++i >= argc) { fprintf(stderr, "dyn bind: %s requires a value\n", a); exit_code = 2; goto cleanup; }
      output_path = argv[i];
    } else if (!strcmp(a, "-I") || !strcmp(a, "--include")) {
      if (++i >= argc) { fprintf(stderr, "dyn bind: %s requires a value\n", a); exit_code = 2; goto cleanup; }
      bind_strlist_push(&include_dirs, argv[i]);
    } else if (!strncmp(a, "-I", 2) && a[2]) {
      bind_strlist_push(&include_dirs, a + 2);
    } else if (!strcmp(a, "-D") || !strcmp(a, "--define") || (!strncmp(a, "-D", 2) && a[2])) {
      const char *val_str = (!strncmp(a, "-D", 2) && a[2]) ? a + 2 : (++i < argc ? argv[i] : NULL);
      if (!val_str) { fprintf(stderr, "dyn bind: %s requires a value\n", a); exit_code = 2; goto cleanup; }
      if (define_count == define_cap) {
        size_t ncap = define_cap ? define_cap * 2 : 16;
        BindStrPair *nd = realloc(defines, ncap * sizeof(*nd));
        if (!nd) { exit_code = 1; goto cleanup; }
        defines = nd;
        define_cap = ncap;
      }
      const char *eq = strchr(val_str, '=');
      if (eq) {
        defines[define_count].name = trim_cstr(val_str, (size_t)(eq - val_str));
        defines[define_count].body = trim_cstr(eq + 1, strlen(eq + 1));
      } else {
        defines[define_count].name = trim_cstr(val_str, strlen(val_str));
        defines[define_count].body = bind_strdup("1");
      }
      define_count++;
    } else if (!strcmp(a, "--report")) {
      if (++i >= argc) { fprintf(stderr, "dyn bind: --report requires a value\n"); exit_code = 2; goto cleanup; }
      report_path = argv[i];
    } else if (!strcmp(a, "--verify-layout")) {
      if (++i >= argc) { fprintf(stderr, "dyn bind: --verify-layout requires a target\n"); exit_code = 2; goto cleanup; }
      verify_target = argv[i];
    } else if (!strcmp(a, "--cc")) {
      if (++i >= argc) { fprintf(stderr, "dyn bind: --cc requires a value\n"); exit_code = 2; goto cleanup; }
      cc_cmd = argv[i];
    } else if (!strcmp(a, "--dyn")) {
      if (++i >= argc) { fprintf(stderr, "dyn bind: --dyn requires a value\n"); exit_code = 2; goto cleanup; }
      dyn_exe_arg = argv[i];
    } else if (!strcmp(a, "--run-layout")) {
      run_layout = true;
    } else if (a[0] == '-') {
      fprintf(stderr, "dyn bind: unknown option '%s'\n", a);
      exit_code = 2;
      goto cleanup;
    } else if (!header) {
      header = a;
    } else {
      fprintf(stderr, "dyn bind: unexpected argument '%s'\n", a);
      exit_code = 2;
      goto cleanup;
    }
  }

  if (!header) {
    fprintf(stderr, "dyn bind: missing C header input\n");
    dyn_cli_help("bind");
    exit_code = 2;
    goto cleanup;
  }
  if (run_layout && !verify_target) {
    fprintf(stderr, "dyn bind: --run-layout requires --verify-layout\n");
    exit_code = 2;
    goto cleanup;
  }

  char *source = bind_read_file(header, NULL);
  if (!source) {
    fprintf(stderr, "dyn bind: cannot read '%s': %s\n", header, strerror(errno));
    exit_code = 1;
    goto cleanup;
  }

  BindGenResult gen = {0};
  if (!bind_generate(source, header, &include_dirs, defines, define_count, &gen)) {
    fprintf(stderr, "dyn bind: %s\n", gen.error ? gen.error : "generation failed");
    free(source);
    gen_result_free(&gen);
    exit_code = 1;
    goto cleanup;
  }

  BindLayoutReport lv = {0};
  if (verify_target) {
    char self_exe[4096];
    const char *dyn_exe = dyn_exe_arg;
    if (!dyn_exe) {
      const char *env_dyn = getenv("DYN");
      if (env_dyn && *env_dyn) dyn_exe = env_dyn;
      else {
        ssize_t n = dyn_host_executable(self_exe, sizeof(self_exe) - 1);
        if (n > 0 && n < (ssize_t)sizeof(self_exe) - 1) {
          self_exe[n] = '\0';
          dyn_exe = self_exe;
        } else {
          dyn_exe = argv[0];
        }
      }
    }
    if (!bind_verify_layout(header, source, &gen, verify_target, cc_cmd, dyn_exe,
                            run_layout, &include_dirs, &lv)) {
      if (report_path) {
        char *rjson = bind_build_report_json(header, source, gen.generated, &lv);
        if (rjson) {
          (void)bind_write_file(report_path, rjson, strlen(rjson));
          free(rjson);
        }
      }
      fprintf(stderr, "dyn bind: layout verification failed: %s\n",
              lv.reason ? lv.reason : "unknown error");
      layout_report_free(&lv);
      free(source);
      gen_result_free(&gen);
      exit_code = 1;
      goto cleanup;
    }
  }

  if (report_path) {
    char *rjson = bind_build_report_json(header, source, gen.generated, &lv);
    if (!rjson || !bind_write_file(report_path, rjson, strlen(rjson))) {
      fprintf(stderr, "dyn bind: cannot write report '%s': %s\n", report_path, strerror(errno));
      free(rjson);
      layout_report_free(&lv);
      free(source);
      gen_result_free(&gen);
      exit_code = 1;
      goto cleanup;
    }
    free(rjson);
  }

  if (output_path) {
    if (!bind_write_file(output_path, gen.generated, strlen(gen.generated))) {
      fprintf(stderr, "dyn bind: cannot write '%s': %s\n", output_path, strerror(errno));
      exit_code = 1;
    }
  } else {
    size_t glen = strlen(gen.generated);
    if (glen > 0 && fwrite(gen.generated, 1, glen, stdout) != glen) {
      fprintf(stderr, "dyn bind: write to stdout failed\n");
      exit_code = 1;
    }
  }

  layout_report_free(&lv);
  free(source);
  gen_result_free(&gen);

cleanup:
  bind_strlist_free(&include_dirs);
  for (size_t i = 0; i < define_count; ++i) {
    free(defines[i].name);
    free(defines[i].body);
  }
  free(defines);
  return exit_code;
}
