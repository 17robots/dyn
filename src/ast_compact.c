#include "ast_internal.h"

/* Direct compact body lowering. This is deliberately not a Tree-sitter node
   adapter: references identify immutable snapshot nodes and an original-file
   offset; lowering dispatches on the compact grammar's own kinds and flags. */
/* A type name from another language: the message names Dyn's family of
   types and the closest one. */
static bool foreign_type_message(const char *name, size_t length, char *message, size_t capacity,
                                 const char **replacement, bool *certain) {
  static const char *const integers[][2] = {
      {"int", "i32"}, {"Int", "i32"}, {"integer", "i32"}, {"Integer", "i32"}, {"long", "i64"},
      {"short", "i16"}, {"uint", "u32"}, {"UInt", "u32"}, {"byte", "u8"}, {"Byte", "u8"},
      {"char", "u8"}, {"size_t", "usize"}, {"ssize_t", "isize"}, {"int8", "i8"}, {"int16", "i16"},
      {"int32", "i32"}, {"int64", "i64"}, {"uint8", "u8"}, {"uint16", "u16"}, {"uint32", "u32"},
      {"uint64", "u64"}, {"Int8", "i8"}, {"Int16", "i16"}, {"Int32", "i32"}, {"Int64", "i64"},
      {"UInt8", "u8"}, {"UInt16", "u16"}, {"UInt32", "u32"}, {"UInt64", "u64"}, {"int8_t", "i8"},
      {"int16_t", "i16"}, {"int32_t", "i32"}, {"int64_t", "i64"}, {"uint8_t", "u8"}, {"uint16_t", "u16"},
      {"uint32_t", "u32"}, {"uint64_t", "u64"}, {"usize_t", "usize"}, {"uintptr", "usize"},
      {"uintptr_t", "usize"}, {"rune", "u32"}};
  static const char *const floats[][2] = {
      {"float", "f32"}, {"Float", "f32"}, {"double", "f64"}, {"Double", "f64"}, {"float32", "f32"},
      {"float64", "f64"}, {"Float32", "f32"}, {"Float64", "f64"}, {"number", "f64"}};
  static const char *const strings[] = {"string", "String", "Str"};
  static const char *const booleans[] = {"boolean", "Boolean", "Bool", "BOOL", "bool_t", "_Bool"};
  char word[40];
  if (!length || length >= sizeof(word)) return false;
  memcpy(word, name, length);
  word[length] = 0;
  for (size_t i = 0; i < sizeof(integers) / sizeof(integers[0]); ++i)
    if (!strcmp(word, integers[i][0])) {
      snprintf(message, capacity, "unknown type '%s'; Dyn integers are i8..i64, u8..u64, isize and usize "
                                  "(did you mean %s?)", word, integers[i][1]);
      *replacement = integers[i][1];
      return true;
    }
  for (size_t i = 0; i < sizeof(floats) / sizeof(floats[0]); ++i)
    if (!strcmp(word, floats[i][0])) {
      snprintf(message, capacity, "unknown type '%s'; Dyn floats are f32 and f64 (did you mean %s?)", word,
               floats[i][1]);
      *replacement = floats[i][1];
      return true;
    }
  for (size_t i = 0; i < sizeof(strings) / sizeof(strings[0]); ++i)
    if (!strcmp(word, strings[i])) {
      snprintf(message, capacity, "unknown type '%s'; Dyn strings are []const u8 (or str)", word);
      *replacement = "[]const u8";
      return true;
    }
  for (size_t i = 0; i < sizeof(booleans) / sizeof(booleans[0]); ++i)
    if (!strcmp(word, booleans[i])) {
      snprintf(message, capacity, "unknown type '%s'; did you mean bool?", word);
      *replacement = "bool";
      *certain = true;
      return true;
    }
  if (!strcmp(word, "void")) {
    snprintf(message, capacity, "unknown type 'void'; a function that returns nothing leaves out its return type");
    return true;
  }
  /* A primitive in the wrong case, such as I32 or Usize. */
  static const char *const primitives[] = {"i8", "i16", "i32", "i64", "i128", "isize", "u8", "u16", "u32",
                                           "u64", "u128", "usize", "f32", "f64", "bool", "str", "cstr", "rawptr"};
  for (size_t i = 0; i < sizeof(primitives) / sizeof(primitives[0]); ++i) {
    if (strlen(primitives[i]) != length) continue;
    size_t k = 0;
    while (k < length && tolower((unsigned char)word[k]) == primitives[i][k]) ++k;
    if (k == length) {
      snprintf(message, capacity, "unknown type '%s'; did you mean %s?", word, primitives[i]);
      *replacement = primitives[i];
      *certain = true;
      return true;
    }
  }
  return false;
}
void ast_compact_report_unknown_type(CompactNode n, const DynSource *s, unsigned *errors, const char *fallback) {
  DynSpan sp = compact_span(n);
  if (sp.start_byte < sp.end_byte && sp.end_byte <= s->length) {
    size_t length = sp.end_byte - sp.start_byte, k = 0;
    const char *text = s->text + sp.start_byte;
    while (k < length && (isalnum((unsigned char)text[k]) || text[k] == '_')) ++k;
    char message[256];
    const char *replacement = NULL;
    bool certain = false;
    if (k == length && foreign_type_message(text, length, message, sizeof(message), &replacement, &certain)) {
      /* A primitive in the wrong case is certain; another language's type is a guess. */
      if (replacement) dyn_diagnostic_fix(s, sp.start_byte, sp.start_byte, sp.end_byte, replacement, certain);
      ast_diagnostic_span(sp, s, errors, message);
      return;
    }
  }
  if (sp.start_byte < sp.end_byte && sp.end_byte <= s->length) {
    const char *p = s->text + sp.start_byte, *end = s->text + sp.end_byte;
    for (const char *dot = p; dot < end; ++dot) {
      if (*dot != '.') continue;
      const char *ms = dot;
      while (ms > p && (isalnum((unsigned char)ms[-1]) || ms[-1] == '_')) --ms;
      const char *te = dot + 1;
      while (te < end && (isalnum((unsigned char)*te) || *te == '_')) ++te;
      size_t mlen = (size_t)(dot - ms), tlen = (size_t)(te - (dot + 1));
      if (mlen > 0 && mlen < 64 && tlen > 0 && tlen < 64) {
        char mod[64], typ[64];
        memcpy(mod, ms, mlen); mod[mlen] = 0;
        memcpy(typ, dot + 1, tlen); typ[tlen] = 0;
        DynModuleSuggestions sug;
        if (dyn_sdk_suggest_modules(mod, typ, &sug) > 0) {
          char msg[1024];
          if (sug.count == 1) {
            snprintf(msg, sizeof(msg), "unknown type '%s.%s'; add use \"%s\"", mod, typ, sug.paths[0]);
            dyn_diagnostic_fix_insert_use(s, sp.start_byte, sug.paths[0], true);
          } else if (sug.count == 2) {
            snprintf(msg, sizeof(msg), "unknown type '%s.%s'; did you mean use \"%s\" or use \"%s\"?",
                     mod, typ, sug.paths[0], sug.paths[1]);
          } else {
            snprintf(msg, sizeof(msg), "unknown type '%s.%s'; did you mean use \"%s\", use \"%s\", or use \"%s\"?",
                     mod, typ, sug.paths[0], sug.paths[1], sug.paths[2]);
          }
          ast_diagnostic_span(sp, s, errors, msg);
          return;
        }
      }
    }
  }
  ast_diagnostic_span(sp, s, errors, fallback);
}
static DynOperator compact_operator(CompactNode n, const DynSource *s) {
  const ExpNode *node = compact_data(n);
  char op[8];
  if (node->operator_length >= sizeof(op)) return DYN_OP_NONE;
  memcpy(op, s->text + n.offset + node->operator_start, node->operator_length);
  op[node->operator_length] = 0;
  return ast_op_from(op);
}
bool ast_compact_flag(CompactNode n, unsigned flag) {
  return !compact_null(n) && (compact_data(n)->flags & flag) != 0;
}
static bool compact_comparison(DynOperator op) {
  return op == DYN_OP_EQ || op == DYN_OP_NE || op == DYN_OP_LT || op == DYN_OP_LE ||
      op == DYN_OP_GT || op == DYN_OP_GE;
}
static bool compact_bitwise(DynOperator op) {
  return op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR;
}
static bool compact_is_underscore(CompactNode n, const DynSource *s) {
  n = compact_unwrap(n);
  if (compact_kind(n) != EXP_NAME) return false;
  DynSpan sp = compact_span(n);
  return sp.end_byte == sp.start_byte + 1 && s->text[sp.start_byte] == '_';
}
DynType ast_compact_type_for_init(CompactNode type_node, CompactNode init_node, bool has_init,
                                     const DynSource *s, DynAstProgram *a, unsigned *errors, bool *reported) {
  CompactNode n = compact_unwrap(type_node);
  while (compact_kind(n) == EXP_TYPE || compact_kind(n) == EXP_TYPE_ARGUMENT) n = compact_first(n);
  if (compact_kind(n) == EXP_ARRAY_TYPE && compact_count(n) > 1 && compact_is_underscore(compact_first(n), s)) {
    if (!has_init || compact_kind(compact_unwrap(init_node)) != EXP_ARRAY) {
      compact_diagnostic(type_node, s, errors,
                         "inferred array length '[_]' requires an array literal initializer");
      if (reported) *reported = true;
      return DYN_TYPE_ERROR;
    }
    DynType element = ast_compact_type(compact_last(n), s, a);
    if (element == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
    uint64_t length = compact_count(compact_unwrap(init_node));
    return ast_intern_array(a, element, length);
  }
  return ast_compact_type(type_node, s, a);
}
static DynType compact_instance(CompactNode, CompactNode, const DynSource *, DynAstProgram *);
static uint32_t compact_stmt(CompactNode, const DynSource *, DynAstProgram *, unsigned *, uint32_t);
static CompactNode compact_parent(CompactNode n) {
  if (!compact_null(n)) n.id = compact_data(n)->parent;
  return n;
}
static bool compact_same_name(CompactNode n, CompactNode name, const DynSource *s) {
  return compact_kind(n) == EXP_NAME && dyn_span_text_equal(compact_span(n), compact_span(name), s);
}
static bool compact_local_name(CompactNode use, const DynSource *s) {
  CompactNode child = use;
  for (CompactNode scope = compact_parent(child); !compact_null(scope); child = scope, scope = compact_parent(scope)) {
    if (!dyn_work_step(&s->context, 1)) return true;
    uint16_t kind = compact_kind(scope);
    if (kind == SRC_BLOCK) {
      for (CompactNode d = compact_first(scope); !compact_null(d); d = compact_next(d)) {
        if (!dyn_work_step(&s->context, 1)) return true;
        if (compact_span(d).end_byte > compact_span(child).start_byte) break;
        CompactNode v = compact_kind(d) == SRC_CONST ? compact_first(d) : d;
        if (compact_kind(v) == SRC_VARIABLE && compact_same_name(compact_first(v), use, s)) return true;
      }
    } else if (kind == SRC_FN || kind == EXP_FN_LITERAL) {
      for (CompactNode p = compact_first(scope); !compact_null(p); p = compact_next(p)) {
        if (!dyn_work_step(&s->context, 1)) return true;
        if (compact_kind(p) != SRC_FN_PARAM && compact_kind(p) != SRC_VARIADIC_PARAM) continue;
        for (CompactNode name = compact_first(p); !compact_null(name); name = compact_next(name))
          if (compact_same_name(name, use, s)) return true;
      }
      break;
    } else if (kind == SRC_FOR && compact_kind(child) == SRC_BLOCK) {
      for (CompactNode c = compact_first(scope); !compact_null(c); c = compact_next(c))
        if (compact_kind(c) == SRC_FOR_CONDITION && ast_compact_flag(c, EXP_ITERATION) &&
            (compact_same_name(compact_first(c), use, s) ||
             (ast_compact_flag(c, EXP_INDEXED) && compact_same_name(compact_child(c, 1), use, s)))) return true;
    } else if (kind == SRC_CASE_ARM && compact_kind(child) == SRC_BLOCK) {
      for (CompactNode name = compact_first(scope); !compact_null(name); name = compact_next(name)) {
        CompactNode binding = compact_kind(name) == SRC_TYPE_PATTERN ? compact_last(name) : name;
        if (compact_same_name(binding, use, s)) return true;
      }
    } else if (kind == EXP_CATCH && compact_kind(child) == SRC_BLOCK) {
      CompactNode err_name = compact_child(scope, 1);
      if (compact_kind(err_name) == EXP_NAME && compact_same_name(err_name, use, s)) return true;
    }
  }
  return false;
}
bool ast_compact_integer_constant(CompactNode declaration, const DynSource *s, DynAstProgram *a) {
  CompactNode variable = compact_first(declaration);
  for (CompactNode c = compact_child(variable, 1); !compact_null(c); c = compact_next(c)) {
    uint16_t kind = compact_kind(c);
    if (kind != SRC_QUALIFIER && kind != EXP_TYPE) continue;
    DynType type = ast_compact_type(kind == SRC_QUALIFIER ? compact_first(c) : c, s, a);
    return type >= DYN_TYPE_I8 && type <= DYN_TYPE_USIZE;
  }
  return true;
}
static bool compact_is_module_field(CompactNode n, const DynSource *s) {
  if (!s->modules.count || compact_kind(n) != EXP_FIELD || ast_compact_flag(n, EXP_COMPTIME)) return false;
  CompactNode base = compact_unwrap(compact_child(n, 0));
  if (compact_kind(base) != EXP_NAME) return false;
  DynSpan bsp = compact_span(base);
  uint32_t mod = dyn_source_module_at(s, bsp.start_byte);
  return dyn_source_module_alias(s, mod, s->text + bsp.start_byte, bsp.end_byte - bsp.start_byte) != UINT32_MAX;
}
static bool compact_global_extent(CompactNode, const DynSource *, DynAstProgram *, uint64_t *, unsigned, unsigned *);
static bool compact_type_layout_known(const DynSource *s, const DynAstProgram *a, DynType t,
                                      bool alignment, uint64_t *out, unsigned depth) {
  if (depth > 32 || t == DYN_TYPE_ERROR || t == DYN_TYPE_INFER || dyn_type_is_param(t)) return false;
  uint64_t ptr_sz = dyn_target_pointer_bytes(dyn_context_target(&s->context));
  switch (t) {
  case DYN_TYPE_VOID: *out = alignment ? 1 : 0; return true;
  case DYN_TYPE_BOOL: case DYN_TYPE_I8: case DYN_TYPE_U8: *out = 1; return true;
  case DYN_TYPE_I16: case DYN_TYPE_U16: *out = 2; return true;
  case DYN_TYPE_I32: case DYN_TYPE_U32: case DYN_TYPE_F32: *out = 4; return true;
  case DYN_TYPE_I64: case DYN_TYPE_U64: case DYN_TYPE_F64: *out = 8; return true;
  case DYN_TYPE_I128: case DYN_TYPE_U128: *out = 16; return true;
  case DYN_TYPE_ISIZE: case DYN_TYPE_USIZE: case DYN_TYPE_RAWPTR: case DYN_TYPE_CSTR:
    *out = ptr_sz; return true;
  case DYN_TYPE_STRING: *out = alignment ? ptr_sz : ptr_sz * 2; return true;
  case DYN_TYPE_ANY: *out = alignment ? 8 : 16; return true;
  default: break;
  }
  if (dyn_type_is_simd(t)) { *out = alignment ? dyn_simd_align(t) : dyn_simd_bytes(t); return true; }
  if (dyn_type_is_pointer(t) || dyn_type_is_function(t)) { *out = ptr_sz; return true; }
  if (dyn_type_is_slice(t)) { *out = alignment ? ptr_sz : ptr_sz * 2; return true; }
  if (dyn_type_is_array(t)) {
    const DynAstArray *ar = &a->arrays[t - DYN_TYPE_ARRAY_BASE];
    uint64_t el = 0;
    if (!compact_type_layout_known(s, a, ar->element, alignment, &el, depth + 1)) return false;
    *out = alignment ? el : el * ar->length;
    return true;
  }
  if (dyn_type_is_struct(t)) {
    uint32_t sid = t - DYN_TYPE_STRUCT_BASE;
    if (sid < a->structs_laid_out && a->structs[sid].alignment > 0) {
      *out = alignment ? a->structs[sid].alignment : a->structs[sid].size;
      return true;
    }
    return false;
  }
  if (dyn_type_is_enum(t)) {
    uint32_t eid = t - DYN_TYPE_ENUM_BASE;
    if (eid < a->enums_laid_out && a->enums[eid].alignment > 0) {
      *out = alignment ? a->enums[eid].alignment : a->enums[eid].size;
      return true;
    }
    return false;
  }
  return false;
}
static DynType compact_typeof_subject(CompactNode base, const DynSource *s, DynAstProgram *a) {
  base = compact_unwrap(base);
  if (compact_kind(base) == EXP_TYPEOF)
    return ast_compact_type(compact_first(base), s, a);
  if (compact_kind(base) == EXP_NAME) {
    DynSpan bnm = compact_span(base);
    for (uint32_t i = a->local_typeof_count; i > 0; --i) {
      if (dyn_span_text_equal(a->local_typeof_names[i - 1], bnm, s))
        return a->local_typeof_types[i - 1];
    }
  }
  return DYN_TYPE_ERROR;
}
static bool compact_typeof_extent(CompactNode n, const DynSource *s, DynAstProgram *a, uint64_t *value) {
  if (compact_kind(n) != EXP_FIELD) return false;
  CompactNode base = compact_unwrap(compact_child(n, 0));
  DynSpan field = compact_span(compact_child(n, 1));
  size_t flen = field.end_byte - field.start_byte;
  const char *ftxt = s->text + field.start_byte;
  /* #typeof(T).variants.len / #typeof(T).fields.len */
  if (flen == 3 && !memcmp(ftxt, "len", 3) && compact_kind(base) == EXP_FIELD) {
    CompactNode inner_base = compact_unwrap(compact_child(base, 0));
    DynSpan inner_f = compact_span(compact_child(base, 1));
    size_t ilen = inner_f.end_byte - inner_f.start_byte;
    const char *itxt = s->text + inner_f.start_byte;
    DynType subj = compact_typeof_subject(inner_base, s, a);
    if (subj == DYN_TYPE_ERROR || dyn_type_is_param(subj)) return false;
    if (ilen == 8 && !memcmp(itxt, "variants", 8)) {
      *value = dyn_type_is_enum(subj) ? a->enums[subj - DYN_TYPE_ENUM_BASE].variant_count : 0;
      return true;
    }
    if (ilen == 6 && !memcmp(itxt, "fields", 6)) {
      if (dyn_type_is_struct(subj) && !a->structs[subj - DYN_TYPE_STRUCT_BASE].is_dyn_array &&
          !a->structs[subj - DYN_TYPE_STRUCT_BASE].is_map) {
        *value = a->structs[subj - DYN_TYPE_STRUCT_BASE].field_count;
      } else {
        *value = 0;
      }
      return true;
    }
    return false;
  }
  DynType subj = compact_typeof_subject(base, s, a);
  if (subj == DYN_TYPE_ERROR || dyn_type_is_param(subj)) return false;
  if (flen == 4 && !memcmp(ftxt, "size", 4))
    return compact_type_layout_known(s, a, subj, false, value, 0);
  if (flen == 9 && !memcmp(ftxt, "alignment", 9))
    return compact_type_layout_known(s, a, subj, true, value, 0);
  if (flen == 6 && !memcmp(ftxt, "length", 6)) {
    if (dyn_type_is_array(subj)) { *value = a->arrays[subj - DYN_TYPE_ARRAY_BASE].length; return true; }
    if (dyn_type_is_simd(subj)) { *value = dyn_simd_lanes(subj); return true; }
    *value = 0;
    return true;
  }
  return false;
}
bool ast_compact_extent(CompactNode n, const DynSource *s, DynAstProgram *a, uint64_t *value, unsigned depth, unsigned *remaining) {
  if (depth > 64 || !*remaining || !dyn_work_step(&s->context, 1)) return false;
  --*remaining;
  n = compact_unwrap(n);
  if (compact_kind(n) == EXP_NUMBER) {
    DynSpan p = compact_span(n);
    bool hex = p.end_byte - p.start_byte > 2 && s->text[p.start_byte] == '0' && s->text[p.start_byte + 1] == 'x';
    for (uint32_t i = p.start_byte; i < p.end_byte; ++i)
      if (s->text[i] == '.' || (!hex && (s->text[i] == 'e' || s->text[i] == 'E'))) return false;
    bool ok; *value = ast_parse_uint(p, s, &ok); return ok;
  }
  if (compact_kind(n) == EXP_CHAR) {
    return ast_parse_char(compact_span(n), s, value);
  }
  if (compact_kind(n) == EXP_FIELD) {
    if (compact_is_module_field(n, s))
      return compact_global_extent(n, s, a, value, depth, remaining);
    return compact_typeof_extent(n, s, a, value);
  }
  if (compact_kind(n) == EXP_NAME) {
    for (CompactNode scope = compact_parent(n); !compact_null(scope); scope = compact_parent(scope)) {
      if (!dyn_work_step(&s->context, 1)) return false;
      if (compact_kind(scope) != SRC_BLOCK) continue;
      for (CompactNode d = compact_first(scope); !compact_null(d); d = compact_next(d)) {
        if (!dyn_work_step(&s->context, 1)) return false;
        if (compact_span(d).end_byte > compact_span(n).start_byte) break;
        CompactNode v = compact_kind(d) == SRC_CONST ? compact_first(d) : d;
        if (!compact_same_name(compact_first(v), n, s)) continue;
        if (compact_kind(d) != SRC_CONST || !ast_compact_integer_constant(d, s, a)) return false;
        return ast_compact_extent(compact_last(v), s, a, value, depth + 1, remaining);
      }
    }
    if (compact_local_name(n, s)) return false;
    return compact_global_extent(n, s, a, value, depth, remaining);
  }
  if (compact_kind(n) != EXP_BINARY) return false;
  uint64_t left, right;
  if (!ast_compact_extent(compact_child(n, 0), s, a, &left, depth + 1, remaining) ||
      !ast_compact_extent(compact_child(n, 1), s, a, &right, depth + 1, remaining)) return false;
  switch (compact_operator(n, s)) {
  case DYN_OP_ADD: if (left > UINT64_MAX - right) return false; *value = left + right; return true;
  case DYN_OP_SUB: if (left < right) return false; *value = left - right; return true;
  case DYN_OP_MUL: if (right && left > UINT64_MAX / right) return false; *value = left * right; return true;
  case DYN_OP_DIV: if (!right) return false; *value = left / right; return true;
  case DYN_OP_REM: if (!right) return false; *value = left % right; return true;
  case DYN_OP_SHL: if (right >= 64 || left > (UINT64_MAX >> right)) return false; *value = left << right; return true;
  case DYN_OP_SHR: if (right >= 64) return false; *value = left >> right; return true;
  case DYN_OP_BIT_AND: *value = left & right; return true;
  case DYN_OP_BIT_OR: *value = left | right; return true;
  case DYN_OP_BIT_XOR: *value = left ^ right; return true;
  default: return false;
  }
}
/* The generic struct or enum with this name. */
static bool compact_template(DynAstProgram *a, DynSpan name, const DynSource *s,
                             uint32_t *id, bool *is_enum) {
  uint32_t found = ast_find_struct(a, name, s), first_enum = DYN_TYPE_ENUM_BASE - DYN_TYPE_STRUCT_BASE;
  if (found == UINT32_MAX) return false;
  bool enumeration = found >= first_enum;
  if (enumeration) found -= first_enum;
  if (id) *id = found;
  if (is_enum) *is_enum = enumeration;
  return enumeration ? a->enums[found].is_template : a->structs[found].is_template;
}
static bool compact_is_type_placeholder(CompactNode n, const DynSource *s) {
  n = compact_unwrap(n);
  while (compact_kind(n) == EXP_TYPE || compact_kind(n) == EXP_TYPE_ARGUMENT)
    n = compact_first(n);
  if (compact_kind(n) == EXP_FIELD_TYPE && compact_count(n) == 1)
    n = compact_first(n);
  return compact_kind(n) == EXP_NAME && compact_is_underscore(n, s);
}
DynType ast_compact_fill_template_defaults(DynAstProgram *a, uint32_t id, bool enumeration,
                                              const DynSource *s, DynType *args) {
  ast_compact_resolve_template_defaults(a, id, enumeration, s, NULL);
  uint32_t expected = enumeration ? a->enums[id].type_param_count : a->structs[id].type_param_count;
  for (uint32_t i = 0; i < expected; ++i) {
    if (args[i] != DYN_TYPE_INFER) continue;
    DynType def = enumeration ? a->enums[id].type_defaults[i] : a->structs[id].type_defaults[i];
    if (def == DYN_TYPE_INFER || def == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
    DynType resolved = dyn_ast_substitute(a, def, args);
    if (resolved == DYN_TYPE_INFER || resolved == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
    args[i] = resolved;
  }
  return enumeration ? dyn_ast_enum_instance(a, id, args) : dyn_ast_struct_instance(a, id, args);
}
static DynType compact_instance(CompactNode path, CompactNode argument, const DynSource *s, DynAstProgram *a) {
  uint32_t id;
  bool enumeration;
  if (!compact_template(a, compact_span(path), s, &id, &enumeration)) return DYN_TYPE_ERROR;
  uint32_t expected = enumeration ? a->enums[id].type_param_count : a->structs[id].type_param_count;
  DynType args[DYN_MAX_TYPE_PARAMS];
  for (uint32_t i = 0; i < DYN_MAX_TYPE_PARAMS; ++i) args[i] = DYN_TYPE_INFER;
  uint32_t count = 0;
  bool has_placeholder = false;
  for (; !compact_null(argument); argument = compact_next(argument)) {
    if (count == expected) return DYN_TYPE_ERROR;
    if (compact_is_type_placeholder(argument, s)) {
      args[count++] = DYN_TYPE_INFER;
      has_placeholder = true;
      continue;
    }
    DynType type = ast_compact_type(argument, s, a);
    if (type == DYN_TYPE_ERROR) return type;
    args[count++] = type;
  }
  if (count < expected || has_placeholder)
    return ast_compact_fill_template_defaults(a, id, enumeration, s, args);
  return enumeration ? dyn_ast_enum_instance(a, id, args) : dyn_ast_struct_instance(a, id, args);
}
static void record_type_arg_alias(DynAstProgram *a, uint8_t target_kind, uint32_t target_id,
                                  uint8_t arg_idx, uint32_t alias_id_plus1) {
  for (size_t i = a->type_arg_alias_count; i > 0; --i) {
    const struct DynAstTypeArgAlias *e = &a->type_arg_aliases[i - 1];
    if (e->target_kind != target_kind || e->target_id != target_id) break;
    if (e->arg_idx == arg_idx && e->alias_id == alias_id_plus1) return;
  }
  if (a->type_arg_alias_count == a->type_arg_alias_capacity) {
    size_t ncap = a->type_arg_alias_capacity ? a->type_arg_alias_capacity * 2 : 16;
    struct DynAstTypeArgAlias *grown = realloc(a->type_arg_aliases, ncap * sizeof(*grown));
    if (!grown) return;
    a->type_arg_aliases = grown;
    a->type_arg_alias_capacity = ncap;
  }
  a->type_arg_aliases[a->type_arg_alias_count++] = (struct DynAstTypeArgAlias){
      .target_kind = target_kind,
      .arg_idx = arg_idx,
      .target_id = target_id,
      .alias_id = alias_id_plus1,
  };
  if (target_kind == 4) a->has_local_type_arg_alias = true;
}
static uint32_t compact_node_meta_alias(CompactNode n, const DynSource *s, DynAstProgram *a) {
  if (compact_null(n)) return 0;
  n = compact_unwrap(n);
  while (compact_kind(n) == EXP_TYPE || compact_kind(n) == EXP_TYPE_ARGUMENT)
    n = compact_first(n);
  uint16_t k = compact_kind(n);
  if (k == EXP_NAME || k == EXP_FIELD || k == EXP_FIELD_TYPE) {
    uint32_t aid = ast_find_alias(a, compact_span(n), s);
    if (aid != UINT32_MAX && a->aliases[aid].meta_count > 0)
      return aid + 1;
  }
  return 0;
}
static void record_nested_meta_aliases(CompactNode n, const DynSource *s, DynAstProgram *a,
                                       uint8_t target_kind, uint32_t target_id,
                                       uint8_t slot_idx, unsigned depth) {
  if (compact_null(n) || depth > 16) return;
  n = compact_unwrap(n);
  while (compact_kind(n) == EXP_TYPE || compact_kind(n) == EXP_TYPE_ARGUMENT)
    n = compact_first(n);
  if (depth > 0) {
    uint32_t aid = compact_node_meta_alias(n, s, a);
    if (aid) record_type_arg_alias(a, target_kind, target_id, slot_idx, aid);
  }
  uint16_t k = compact_kind(n);
  if (k == EXP_POINTER_TYPE) {
    record_nested_meta_aliases(compact_first(n), s, a, target_kind, target_id,
                               depth == 0 ? 0 : slot_idx, depth + 1);
  } else if (k == EXP_ARRAY_TYPE) {
    record_nested_meta_aliases(compact_last(n), s, a, target_kind, target_id,
                               depth == 0 ? 0 : slot_idx, depth + 1);
  } else if (k == EXP_MAP_TYPE) {
    record_nested_meta_aliases(compact_first(n), s, a, target_kind, target_id,
                               depth == 0 ? 0 : slot_idx, depth + 1);
    record_nested_meta_aliases(compact_last(n), s, a, target_kind, target_id,
                               depth == 0 ? 1 : slot_idx, depth + 1);
  } else if (k == EXP_GENERIC_TYPE) {
    CompactNode path = compact_first(n);
    uint8_t idx = 0;
    for (CompactNode arg = compact_next(path); !compact_null(arg) && idx < DYN_MAX_TYPE_PARAMS;
         arg = compact_next(arg), ++idx) {
      record_nested_meta_aliases(arg, s, a, target_kind, target_id,
                                 depth == 0 ? idx : slot_idx, depth + 1);
    }
  } else if (k == EXP_FALLIBLE_TYPE) {
    record_nested_meta_aliases(compact_first(n), s, a, target_kind, target_id,
                               depth == 0 ? 0 : slot_idx, depth + 1);
    if (compact_count(n) > 1) {
      record_nested_meta_aliases(compact_last(n), s, a, target_kind, target_id,
                                 depth == 0 ? 1 : slot_idx, depth + 1);
    }
  }
}
void ast_compact_record_type_arg_aliases(CompactNode n, const DynSource *s, DynAstProgram *a,
                                         uint8_t target_kind, uint32_t target_id) {
  if (!a || !a->has_meta_alias || compact_null(n)) return;
  record_nested_meta_aliases(n, s, a, target_kind, target_id, 0, 0);
}
DynType ast_compact_type(CompactNode n, const DynSource *s, DynAstProgram *a) {
  if (!dyn_work_step(&s->context, 1)) return DYN_TYPE_ERROR;
  n = compact_unwrap(n);
  while (compact_kind(n) == EXP_TYPE || compact_kind(n) == EXP_TYPE_ARGUMENT) n = compact_first(n);
  uint16_t kind = compact_kind(n);
  if (kind == EXP_FN_TYPE) {
    uint32_t named = compact_count(n), count = 0;
    DynType *params = calloc(named, sizeof(*params));
    if (named && !params) { a->allocation_failed = true; return DYN_TYPE_ERROR; }
    DynType result = DYN_TYPE_VOID;
    for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c)) {
      DynType type = ast_compact_type(c, s, a);
      if (type == DYN_TYPE_ERROR) { free(params); return type; }
      if (compact_data(c)->field == EXP_ROLE_RETURN) result = type;
      else params[count++] = type;
    }
    DynType type = ast_intern_fn_type_ex(a, params, count, result, ast_compact_flag(n, EXP_IN_REGION)); free(params); return type;
  }
  if (kind == EXP_POINTER_TYPE) {
    DynType child = ast_compact_type(compact_first(n), s, a);
    return child == DYN_TYPE_ERROR ? child : ast_intern_pointer(a, child, ast_compact_flag(n, EXP_CONST));
  }
  if (kind == EXP_ARRAY_TYPE) {
    DynType element = ast_compact_type(compact_last(n), s, a);
    if (element == DYN_TYPE_ERROR) return element;
    if (ast_compact_flag(n, EXP_DYN_ARRAY)) return dyn_ast_intern_dyn_array(a, element);
    if (compact_count(n) > 1) {
      CompactNode extent = compact_first(n); uint64_t length;
      if (compact_is_underscore(extent, s)) {
        a->type_param_error =
            "inferred array length '[_]' is only allowed in a variable or constant declaration with an array literal initializer";
        return DYN_TYPE_ERROR;
      }
      unsigned remaining = 4096;
      if (ast_compact_extent(extent, s, a, &length, 0, &remaining)) return ast_intern_array(a, element, length);
      if (!a->invalid_array_extent.end_byte) a->invalid_array_extent = compact_span(extent);
      return DYN_TYPE_ERROR;
    }
    return ast_intern_slice(a, element, ast_compact_flag(n, EXP_CONST));
  }
  if (kind == EXP_TYPE_FROM_ID) {
    CompactNode arg = compact_first(n);
    if (compact_null(arg)) return DYN_TYPE_ERROR;
    if (a->eval_type_id) {
      unsigned errs = 0;
      DynExprId id_expr = ast_compact_expr(arg, s, a, &errs);
      if (errs || id_expr == DYN_NO_EXPR) {
        a->instance_errors += errs;
        return DYN_TYPE_ERROR;
      }
      DynType resolved = a->eval_type_id(a->eval_type_id_ctx, a, id_expr, s, &errs);
      if (errs) a->instance_errors += errs;
      return resolved;
    }
    /* Initial compaction outside deferred comptime blocks: resolve
       #typeof(T).element_id / .key_id / .id and local `const info := #typeof(T)`. */
    CompactNode u = compact_unwrap(arg);
    if (compact_kind(u) == EXP_FIELD) {
      CompactNode base = compact_unwrap(compact_child(u, 0));
      DynSpan field = compact_span(compact_child(u, 1));
      DynType subj = DYN_TYPE_ERROR;
      if (compact_kind(base) == EXP_TYPEOF) {
        subj = ast_compact_type(compact_first(base), s, a);
      } else if (compact_kind(base) == EXP_NAME) {
        DynSpan bnm = compact_span(base);
        for (uint32_t i = a->local_typeof_count; i > 0; --i) {
          if (dyn_span_text_equal(a->local_typeof_names[i - 1], bnm, s)) {
            subj = a->local_typeof_types[i - 1];
            break;
          }
        }
      }
      if (subj != DYN_TYPE_ERROR && !dyn_type_is_param(subj)) {
        size_t flen = field.end_byte - field.start_byte;
        const char *ftxt = s->text + field.start_byte;
        if (flen == 2 && !memcmp(ftxt, "id", 2)) return subj;
        if (flen == 6 && !memcmp(ftxt, "key_id", 6)) {
          if (dyn_type_is_struct(subj) && a->structs[subj - DYN_TYPE_STRUCT_BASE].is_map)
            return a->structs[subj - DYN_TYPE_STRUCT_BASE].key_type;
          a->type_param_error = "#type(...) received invalid or absent type_id (key_id is 0 for non-map types)";
          return DYN_TYPE_ERROR;
        }
        if (flen == 10 && !memcmp(ftxt, "element_id", 10)) {
          if (dyn_type_is_pointer(subj)) {
            DynType pt = a->pointers[subj - DYN_TYPE_POINTER_BASE].pointee;
            if (dyn_type_is_function(pt)) return a->fn_types[pt - DYN_TYPE_FN_BASE].return_type;
            return pt;
          }
          if (dyn_type_is_slice(subj)) return a->slices[subj - DYN_TYPE_SLICE_BASE].element;
          if (dyn_type_is_array(subj)) return a->arrays[subj - DYN_TYPE_ARRAY_BASE].element;
          if (dyn_type_is_simd(subj)) return dyn_simd_elem(subj);
          if (subj == DYN_TYPE_STRING) return DYN_TYPE_U8;
          if (dyn_type_is_function(subj)) return a->fn_types[subj - DYN_TYPE_FN_BASE].return_type;
          if (dyn_type_is_enum(subj) && subj - DYN_TYPE_ENUM_BASE < a->enum_count)
            return a->enums[subj - DYN_TYPE_ENUM_BASE].tag_type;
          if (dyn_type_is_struct(subj)) {
            const DynAstStruct *st = &a->structs[subj - DYN_TYPE_STRUCT_BASE];
            if (st->is_dyn_array) return st->elem_type;
            if (st->is_map) return st->val_type;
          }
          a->type_param_error = "#type(...) received invalid or absent type_id (element_id is 0)";
          return DYN_TYPE_ERROR;
        }
      }
    }
    a->type_param_error = "#type(...) requires a compile-time constant type_id";
    return DYN_TYPE_ERROR;
  }
  if (kind == EXP_MAP_TYPE) {
    uint32_t cnt = compact_count(n);
    DynType kt = ast_compact_type(compact_first(n), s, a);
    DynType vt = ast_compact_type(compact_last(n), s, a);
    if (kt == DYN_TYPE_ERROR || vt == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
    DynSpan hsp = {0}, esp = {0};
    uint32_t hfn_id = UINT32_MAX, efn_id = UINT32_MAX;
    if (cnt == 4) {
      CompactNode hn = compact_child(n, 1), en = compact_child(n, 2);
      hsp = compact_span(hn);
      esp = compact_span(en);
      unsigned errs = 0;
      if (compact_kind(hn) == EXP_FN_LITERAL) {
        DynExprId he = ast_compact_expr(hn, s, a, &errs);
        if (he != DYN_NO_EXPR && a->expressions[he].kind == DYN_EXPR_FUNCTION)
          hfn_id = (uint32_t)a->expressions[he].integer;
      }
      if (compact_kind(en) == EXP_FN_LITERAL) {
        DynExprId ee = ast_compact_expr(en, s, a, &errs);
        if (ee != DYN_NO_EXPR && a->expressions[ee].kind == DYN_EXPR_FUNCTION)
          efn_id = (uint32_t)a->expressions[ee].integer;
      }
      if (errs) a->instance_errors += errs;
    }
    DynType mt = dyn_ast_intern_map(a, kt, vt, hsp, esp, s);
    if (mt != DYN_TYPE_ERROR && dyn_type_is_struct(mt)) {
      DynAstStruct *ms = &a->structs[mt - DYN_TYPE_STRUCT_BASE];
      if (hfn_id != UINT32_MAX && ms->map_hash_fn == UINT32_MAX) { ms->map_hash_fn = hfn_id; a->has_custom_maps = true; }
      if (efn_id != UINT32_MAX && ms->map_eq_fn == UINT32_MAX) { ms->map_eq_fn = efn_id; a->has_custom_maps = true; }
    }
    return mt;
  }
  if (kind == EXP_GENERIC_TYPE) {
    CompactNode path = compact_first(n);
    return compact_instance(path, compact_next(path), s, a);
  }
  if (kind == EXP_UNION_TYPE) {
    DynType members[64];
    uint32_t mcount = 0;
    for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c)) {
      if (mcount >= 64) { a->type_param_error = "error union has too many member enums"; return DYN_TYPE_ERROR; }
      DynType mt = ast_compact_type(c, s, a);
      if (mt == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
      members[mcount++] = mt;
    }
    return dyn_ast_intern_error_union(a, members, mcount);
  }
  if (kind == EXP_FALLIBLE_TYPE) {
    DynType ok_t = DYN_TYPE_VOID, err_t = DYN_TYPE_VOID;
    if (ast_compact_flag(n, EXP_FALLIBLE_VOID)) {
      CompactNode ec = compact_first(n);
      if (!compact_null(ec)) {
        err_t = ast_compact_type(ec, s, a);
        if (err_t == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
      }
    } else {
      CompactNode oc = compact_first(n);
      ok_t = ast_compact_type(oc, s, a);
      if (ok_t == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
      CompactNode ec = compact_next(oc);
      if (!compact_null(ec)) {
        err_t = ast_compact_type(ec, s, a);
        if (err_t == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
      }
    }
    return dyn_ast_intern_fallible(a, ok_t, err_t);
  }
  DynType named = ast_parse_type_name(compact_span(n), s, a);
  /* A template names no type until it has arguments, unless all parameters have defaults. */
  if (dyn_type_is_struct(named) && a->structs[named - DYN_TYPE_STRUCT_BASE].is_template) {
    uint32_t sid = named - DYN_TYPE_STRUCT_BASE;
    DynType args[DYN_MAX_TYPE_PARAMS];
    for (uint32_t i = 0; i < DYN_MAX_TYPE_PARAMS; ++i) args[i] = DYN_TYPE_INFER;
    return ast_compact_fill_template_defaults(a, sid, false, s, args);
  }
  if (dyn_type_is_enum(named) && a->enums[named - DYN_TYPE_ENUM_BASE].is_template) {
    uint32_t eid = named - DYN_TYPE_ENUM_BASE;
    DynType args[DYN_MAX_TYPE_PARAMS];
    for (uint32_t i = 0; i < DYN_MAX_TYPE_PARAMS; ++i) args[i] = DYN_TYPE_INFER;
    return ast_compact_fill_template_defaults(a, eid, true, s, args);
  }
  return named;
}
/* Slot<i32> before a variant name is the enum instance, not a call. */
static DynExprId compact_enum_owner(CompactNode n, const DynSource *s, DynAstProgram *a, unsigned *errors) {
  CompactNode owner = compact_unwrap(n);
  if (compact_kind(owner) == EXP_TYPE || compact_kind(owner) == EXP_TYPE_FROM_ID) {
    DynType type = ast_compact_type(owner, s, a);
    if (type != DYN_TYPE_ERROR) {
      if (!ast_reserve_expr(a)) { compact_diagnostic(n, s, errors, "out of memory"); return DYN_NO_EXPR; }
      a->expressions[a->expression_count] = (DynAstExpr){.kind = DYN_EXPR_TYPE, .type = type,
        .span = compact_span(n), .left = DYN_NO_EXPR, .right = DYN_NO_EXPR};
      return (DynExprId)a->expression_count++;
    }
  }
  bool enumeration = false;
  if (compact_kind(owner) == EXP_GENERIC_TYPE &&
      compact_template(a, compact_span(compact_first(owner)), s, NULL, &enumeration) && enumeration) {
    DynType type = compact_instance(compact_first(owner), compact_next(compact_first(owner)), s, a);
    if (type != DYN_TYPE_ERROR) {
      if (!ast_reserve_expr(a)) { compact_diagnostic(n, s, errors, "out of memory"); return DYN_NO_EXPR; }
      a->expressions[a->expression_count] = (DynAstExpr){.kind = DYN_EXPR_TYPE, .type = type,
        .span = compact_span(n), .left = DYN_NO_EXPR, .right = DYN_NO_EXPR};
      return (DynExprId)a->expression_count++;
    }
  }
  if (compact_kind(owner) == EXP_NAME) {
    DynType bound = ast_scope_type(a, compact_span(owner), s, false);
    if (dyn_type_is_enum(bound)) {
      if (!ast_reserve_expr(a)) { compact_diagnostic(n, s, errors, "out of memory"); return DYN_NO_EXPR; }
      a->expressions[a->expression_count] = (DynAstExpr){.kind = DYN_EXPR_TYPE, .type = bound,
        .span = compact_span(n), .left = DYN_NO_EXPR, .right = DYN_NO_EXPR};
      return (DynExprId)a->expression_count++;
    }
  }
  return ast_compact_expr(n, s, a, errors);
}
/* A case pattern spelled as a name or Box<i32> is a type when it resolves to one. */
static DynType compact_case_type(CompactNode n, const DynSource *s, DynAstProgram *a) {
  uint16_t kind = compact_kind(n);
  if (kind == EXP_TYPE_FROM_ID)
    return ast_compact_type(n, s, a);
  if (kind == EXP_MAP_TYPE) {
    uint32_t cnt = compact_count(n);
    DynType kt = ast_compact_type(compact_first(n), s, a);
    DynType vt = ast_compact_type(compact_last(n), s, a);
    if (kt == DYN_TYPE_ERROR || vt == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
    DynSpan hsp = {0}, esp = {0};
    uint32_t hfn_id = UINT32_MAX, efn_id = UINT32_MAX;
    if (cnt == 4) {
      CompactNode hn = compact_child(n, 1), en = compact_child(n, 2);
      hsp = compact_span(hn);
      esp = compact_span(en);
      unsigned errs = 0;
      if (compact_kind(hn) == EXP_FN_LITERAL) {
        DynExprId he = ast_compact_expr(hn, s, a, &errs);
        if (he != DYN_NO_EXPR && a->expressions[he].kind == DYN_EXPR_FUNCTION)
          hfn_id = (uint32_t)a->expressions[he].integer;
      }
      if (compact_kind(en) == EXP_FN_LITERAL) {
        DynExprId ee = ast_compact_expr(en, s, a, &errs);
        if (ee != DYN_NO_EXPR && a->expressions[ee].kind == DYN_EXPR_FUNCTION)
          efn_id = (uint32_t)a->expressions[ee].integer;
      }
      if (errs) a->instance_errors += errs;
    }
    DynType mt = dyn_ast_intern_map(a, kt, vt, hsp, esp, s);
    if (mt != DYN_TYPE_ERROR && dyn_type_is_struct(mt)) {
      DynAstStruct *ms = &a->structs[mt - DYN_TYPE_STRUCT_BASE];
      if (hfn_id != UINT32_MAX && ms->map_hash_fn == UINT32_MAX) { ms->map_hash_fn = hfn_id; a->has_custom_maps = true; }
      if (efn_id != UINT32_MAX && ms->map_eq_fn == UINT32_MAX) { ms->map_eq_fn = efn_id; a->has_custom_maps = true; }
    }
    return mt;
  }
  if (kind == EXP_GENERIC_TYPE) {
    if (!compact_template(a, compact_span(compact_first(n)), s, NULL, NULL)) return DYN_TYPE_ERROR;
    return compact_instance(compact_first(n), compact_next(compact_first(n)), s, a);
  }
  /* Kind.Duration names a member of the type Kind, such as a variant, even
     when a type Duration exists; only a module qualifies a type name. */
  if (kind == EXP_FIELD && !compact_is_module_field(n, s)) {
    CompactNode owner = compact_unwrap(compact_child(n, 0));
    uint16_t owner_kind = compact_kind(owner);
    if ((owner_kind == EXP_NAME || owner_kind == EXP_GENERIC_TYPE || owner_kind == EXP_FIELD) &&
        compact_case_type(owner, s, a) != DYN_TYPE_ERROR)
      return DYN_TYPE_ERROR;
  }
  return ast_parse_type_name(compact_span(n), s, a);
}
static DynExprId compact_type_expr(CompactNode n, const DynSource *s, DynAstProgram *a, unsigned *errors) {
  DynType parsed = compact_is_type_placeholder(n, s) ? DYN_TYPE_INFER : ast_compact_type(n, s, a);
  if (parsed == DYN_TYPE_ERROR) { ast_compact_report_unknown_type(n, s, errors, "unknown type"); return DYN_NO_EXPR; }
  if (!ast_reserve_expr(a)) { compact_diagnostic(n, s, errors, "out of memory"); return DYN_NO_EXPR; }
  a->expressions[a->expression_count] = (DynAstExpr){.kind = DYN_EXPR_TYPE, .type = parsed,
    .span = compact_span(n), .left = DYN_NO_EXPR, .right = DYN_NO_EXPR};
  return (DynExprId)a->expression_count++;
}
static DynExprId compact_expr_node(CompactNode node, const DynSource *s, DynAstProgram *a,
                                 unsigned *errors);
/* Marks the integer arithmetic of a #wrapping(...) operand to wrap. Calls
   inside it keep their own rules. */
static void compact_mark_wrapping(DynAstProgram *a, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= a->expression_count || depth > 4096) return;
  DynAstExpr *e = &a->expressions[id];
  if (e->kind == DYN_EXPR_CALL || e->kind == DYN_EXPR_INDIRECT_CALL) return;
  if (e->kind == DYN_EXPR_BINARY || e->kind == DYN_EXPR_UNARY) e->wrap = true;
  DynExprId left = e->left, right = e->right;
  compact_mark_wrapping(a, left, depth + 1);
  compact_mark_wrapping(a, right, depth + 1);
}
DynExprId ast_compact_expr(CompactNode node, const DynSource *s, DynAstProgram *a,
                            unsigned *errors) {
  bool wrapping = false;
  for (CompactNode n = node; compact_kind(n) == EXP_GROUP; n = compact_first(n))
    wrapping = wrapping || ast_compact_flag(n, EXP_WRAPPING);
  DynExprId id = compact_expr_node(node, s, a, errors);
  if (wrapping) compact_mark_wrapping(a, id, 0);
  return id;
}
static DynExprId compact_expr_node(CompactNode node, const DynSource *s, DynAstProgram *a,
                                 unsigned *errors) {
  if (!dyn_work_step(&s->context, 1)) return DYN_NO_EXPR;
  node = compact_unwrap(node);
  if (!ast_reserve_expr(a)) {
    compact_diagnostic(node, s, errors, "out of memory");
    return DYN_NO_EXPR;
  }
  DynAstExpr e = {0};
  e.span = compact_span(node);
  e.left = e.right = DYN_NO_EXPR;
  uint16_t k = compact_kind(node);
  if (!(k != EXP_NUMBER)) {
    bool fl = false;
    /* e and E are hex digits in 0x literals, not exponents. */
    bool hex = e.span.end_byte - e.span.start_byte > 1 &&
               s->text[e.span.start_byte] == '0' &&
               (s->text[e.span.start_byte + 1] == 'x' ||
                s->text[e.span.start_byte + 1] == 'X');
    for (uint32_t i = e.span.start_byte; i < e.span.end_byte; ++i)
      if (s->text[i] == '.' ||
          (!hex && (s->text[i] == 'e' || s->text[i] == 'E'))) {
        fl = true;
      }
    if (fl) {
      e.kind = DYN_EXPR_FLOAT;
      e.type = DYN_TYPE_F64;
      char buf[128];
      size_t out = 0;
      for (uint32_t i = e.span.start_byte;
           i < e.span.end_byte && out + 1 < sizeof(buf); ++i)
        if (s->text[i] != '_') {
          buf[out++] = s->text[i];
        }
      buf[out] = 0;
      e.floating = strtod(buf, NULL);
    } else {
      bool ok;
      e.kind = DYN_EXPR_INT;
      e.type = DYN_TYPE_I32;
      e.integer = ast_parse_uint(compact_span(node), s, &ok);
      if (!ok) {
        DynU128 wide = {0, 0};
        DynSpan sp = compact_span(node);
        if (dyn_u128_parse(s->text + sp.start_byte, sp.end_byte - sp.start_byte, &wide)) {
          if (a->int128_count == a->int128_capacity) {
            size_t cap = a->int128_capacity ? a->int128_capacity * 2 : 16;
            DynU128 *grown = realloc(a->int128s, cap * sizeof(*grown));
            if (!grown) {
              a->allocation_failed = true;
              compact_diagnostic(node, s, errors, "out of memory");
              return DYN_NO_EXPR;
            }
            a->int128s = grown;
            a->int128_capacity = cap;
          }
          e.kind = DYN_EXPR_INT128;
          e.type = DYN_TYPE_U128;
          e.integer = a->int128_count;
          a->int128s[a->int128_count++] = wide;
        } else {
          compact_diagnostic(node, s, errors, "integer literal exceeds u128");
        }
      }
    }
  } else if (!(k != EXP_BOOL)) {
    e.kind = DYN_EXPR_BOOL;
    e.type = DYN_TYPE_BOOL;
    e.boolean = s->text[e.span.start_byte] == 't';
  } else if (!(k != EXP_CHAR)) {
    e.kind = DYN_EXPR_CHAR;
    if (!ast_parse_char(compact_span(node), s, &e.integer)) {
      compact_diagnostic(node, s, errors, "invalid Unicode scalar literal");
      return DYN_NO_EXPR;
    }
    e.type = e.integer <= 255 ? DYN_TYPE_U8 : DYN_TYPE_U32;
  } else if (!(k != EXP_STRING)) {
    e.kind = DYN_EXPR_STRING;
    e.type = DYN_TYPE_STRING;
    e.integer = ast_parse_string(compact_span(node), s, a, errors);
  } else if (!(k != EXP_NIL)) {
    e.kind = DYN_EXPR_NIL;
    e.type = DYN_TYPE_INFER;
  } else if (!(k != EXP_NAME)) {
    e.kind = DYN_EXPR_NAME;
    e.type = DYN_TYPE_INFER;
  } else if (k == EXP_DOT_NAME) {
    if (ast_compact_flag(node, EXP_COMPTIME)) {
      e.kind = DYN_EXPR_COMPTIME_MEMBER;
      e.type = DYN_TYPE_INFER;
      e.boolean = false;
      e.left = DYN_NO_EXPR;
      e.right = DYN_NO_EXPR;
      e.span = compact_span(compact_child(node, 0));
    } else {
      e.kind = DYN_EXPR_ENUM;
      e.type = DYN_TYPE_INFER;
      e.boolean = false;
      e.left = DYN_NO_EXPR;
      e.right = DYN_NO_EXPR;
      e.span = compact_span(compact_child(node, 0));
    }
  } else if (!(k != EXP_FIELD)) {
    if (ast_compact_flag(node, EXP_COMPTIME)) {
      e.kind = DYN_EXPR_COMPTIME_MEMBER;
      e.type = DYN_TYPE_INFER;
      e.boolean = false;
      e.left = compact_enum_owner(compact_child(node, 0), s, a, errors);
      e.span = compact_span(compact_child(node, 1));
    } else if (compact_is_module_field(node, s)) {
      e.kind = DYN_EXPR_NAME;
      e.type = DYN_TYPE_INFER;
    } else {
      e.kind = DYN_EXPR_FIELD;
      e.type = DYN_TYPE_INFER;
      e.left = compact_enum_owner(compact_child(node, 0), s, a, errors);
      e.span = compact_span(compact_child(node, 1));
    }
  } else if (k == EXP_FIELD_TYPE) {
    /* Dotted value path parsed speculatively as a type (e.g. `#typeof(x.val)`, `#has_meta(x.val, Tag)`). */
    CompactNode c = compact_first(node);
    if (compact_null(c)) return DYN_NO_EXPR;
    DynExprId cur = ast_compact_expr(c, s, a, errors);
    for (c = compact_next(c); !compact_null(c); c = compact_next(c)) {
      if (!ast_reserve_expr(a)) {
        compact_diagnostic(node, s, errors, "out of memory");
        return DYN_NO_EXPR;
      }
      DynExprId fid = (DynExprId)a->expression_count++;
      a->expressions[fid] = (DynAstExpr){
          .kind = DYN_EXPR_FIELD,
          .type = DYN_TYPE_INFER,
          .left = cur,
          .right = DYN_NO_EXPR,
          .span = compact_span(c),
      };
      cur = fid;
    }
    return cur;
  } else if (k == EXP_GENERIC_TYPE) {
    /* Standalone `key_hash<u32>` or `mem.push<Node>`: names a generic function value. */
    CompactNode target = compact_first(node);
    e.kind = DYN_EXPR_CALL;
    e.type = DYN_TYPE_INFER;
    e.instance = true;
    e.span = compact_span(target);
    uint32_t total = compact_count(node);
    uint32_t type_count = total ? total - 1 : 0;
    e.item_start = (uint32_t)a->item_count;
    if (!ast_reserve_items(a, type_count)) {
      compact_diagnostic(node, s, errors, "out of memory");
      return DYN_NO_EXPR;
    }
    a->item_count += type_count;
    e.item_count = type_count;
    e.type_arg_count = type_count;
    uint32_t idx = 0;
    for (CompactNode ta = compact_next(target); !compact_null(ta); ta = compact_next(ta)) {
      DynExprId te = compact_type_expr(ta, s, a, errors);
      a->items[e.item_start + idx++] = (DynAstItem){.expression = te, .field_index = UINT32_MAX};
    }
  } else if (!(k != EXP_CALL)) {
    CompactNode callee = compact_unwrap(compact_child(node, 0));
    CompactNode type_args_first = compact_none();
    uint32_t type_arg_count = 0;
    if (compact_kind(callee) == EXP_GENERIC_TYPE) {
      CompactNode base = compact_unwrap(compact_first(callee));
      type_args_first = compact_next(compact_first(callee));
      for (CompactNode ta = type_args_first; !compact_null(ta); ta = compact_next(ta)) ++type_arg_count;
      callee = base;
    }
    if (compact_kind(callee) == EXP_FIELD && ast_compact_flag(callee, EXP_COMPTIME)) {
      e.kind = DYN_EXPR_COMPTIME_MEMBER;
      e.type = DYN_TYPE_INFER;
      e.boolean = true;
      e.left = compact_enum_owner(compact_child(callee, 0), s, a, errors);
      e.right = DYN_NO_EXPR;
      e.span = compact_span(compact_child(callee, 1));
    } else if (compact_kind(callee) == EXP_DOT_NAME && ast_compact_flag(callee, EXP_COMPTIME)) {
      e.kind = DYN_EXPR_COMPTIME_MEMBER;
      e.type = DYN_TYPE_INFER;
      e.boolean = true;
      e.left = DYN_NO_EXPR;
      e.right = DYN_NO_EXPR;
      e.span = compact_span(compact_child(callee, 0));
    } else if (!(compact_kind(callee) != EXP_FIELD) && !compact_is_module_field(callee, s)) {
      e.kind = DYN_EXPR_ENUM;
      e.type = DYN_TYPE_INFER;
      e.boolean = true;
      e.left = compact_enum_owner(compact_child(callee, 0), s, a, errors);
      e.right = ast_compact_expr(callee, s, a, errors);
      e.span = compact_span(compact_child(callee, 1));
    } else if (compact_kind(callee) == EXP_DOT_NAME) {
      e.kind = DYN_EXPR_ENUM;
      e.type = DYN_TYPE_INFER;
      e.boolean = true;
      e.left = DYN_NO_EXPR;
      e.right = DYN_NO_EXPR;
      e.span = compact_span(compact_child(callee, 0));
    } else if (!(compact_kind(callee) != EXP_NAME) || compact_is_module_field(callee, s)) {
      e.kind = DYN_EXPR_CALL;
      e.type = DYN_TYPE_INFER;
      e.span = compact_span(callee);
    } else {
      e.kind = DYN_EXPR_INDIRECT_CALL;
      e.type = DYN_TYPE_INFER;
      e.left = ast_compact_expr(callee, s, a, errors);
      e.span = compact_span(callee);
    }
    uint32_t operand_count = compact_count(node);
    uint32_t argument_count = operand_count ? operand_count - 1 : 0;
    uint32_t total_items = type_arg_count + argument_count;
    e.item_start = total_items ? (uint32_t)a->item_count : 0;
    if (!ast_reserve_items(a, total_items)) {
      compact_diagnostic(node, s, errors, "out of memory");
      return DYN_NO_EXPR;
    }
    a->item_count += total_items;
    e.item_count = total_items;
    e.type_arg_count = type_arg_count;
    uint32_t item_index = 0;
    for (CompactNode ta = type_args_first; !compact_null(ta); ta = compact_next(ta)) {
      DynExprId te = compact_type_expr(ta, s, a, errors);
      a->items[e.item_start + item_index++] =
          (DynAstItem){.expression = te, .field_index = UINT32_MAX};
    }
    bool seen_callee = false;
    for (CompactNode arg = compact_first(node); !compact_null(arg); arg = compact_next(arg)) {
      if (!seen_callee) {
        seen_callee = true;
        continue;
      }
      DynExprId expression = ast_compact_expr(arg, s, a, errors);
      a->items[e.item_start + item_index++] =
          (DynAstItem){.expression = expression, .field_index = UINT32_MAX};
    }
  } else if (!(k != EXP_STRUCT)) {
    e.kind = DYN_EXPR_STRUCT;
    e.type = DYN_TYPE_INFER;
    uint32_t first = 0, count = compact_count(node);
    if (count && compact_kind(compact_child(node, 0)) == EXP_GENERIC_TYPE) {
      /* Box(i32){...} names its instance directly. */
      e.type = ast_compact_type(compact_child(node, 0), s, a);
      if (e.type == DYN_TYPE_ERROR) ast_compact_report_unknown_type(compact_child(node, 0), s, errors, "unknown type");
      first = 1;
    } else
    while (
        first < count &&
        !(compact_kind(compact_child(node, first)) != EXP_NAME))
      ++first;
    if (first == 1 && e.type == DYN_TYPE_INFER && compact_kind(compact_child(node, 0)) == EXP_NAME) {
      /* T{} in a generic body: T is the instance's concrete type. */
      DynType bound = ast_scope_type(a, compact_span(compact_child(node, 0)), s, false);
      if (bound != DYN_TYPE_ERROR) e.type = bound;
    }
    if (first) {
      CompactNode begin = compact_child(node, 0),
             end = compact_child(node, first - 1);
      e.span = (DynSpan){compact_span(begin).start_byte, compact_span(end).end_byte};
      if (e.type == DYN_TYPE_INFER) {
        DynType resolved = ast_parse_type_name(e.span, s, a);
        if (dyn_type_is_struct(resolved) && a->structs[resolved - DYN_TYPE_STRUCT_BASE].is_template) {
          DynType args[DYN_MAX_TYPE_PARAMS];
          for (uint32_t i = 0; i < DYN_MAX_TYPE_PARAMS; ++i) args[i] = DYN_TYPE_INFER;
          DynType inst = ast_compact_fill_template_defaults(a, resolved - DYN_TYPE_STRUCT_BASE, false, s, args);
          if (inst != DYN_TYPE_ERROR) e.type = inst;
        }
      }
    } else {
      e.span = compact_span(node);
      e.boolean = true;
    }
    e.item_start = (uint32_t)a->item_count;
    for (CompactNode m = compact_child(node, first); !compact_null(m); m = compact_next(m)) {
      if ((compact_kind(m) != EXP_MEMBER))
        continue;
      if (!ast_reserve_item(a)) {
        compact_diagnostic(m, s, errors, "out of memory");
        return DYN_NO_EXPR;
      }
      a->items[a->item_count++] = (DynAstItem){.field_index = UINT32_MAX};
      ++e.item_count;
    }
    uint32_t member_index = 0;
    for (CompactNode m = compact_child(node, first); !compact_null(m); m = compact_next(m)) {
      if ((compact_kind(m) != EXP_MEMBER)) {
        continue;
      }
      DynSpan name = compact_span(compact_child(m, 0));
      DynExprId expression = ast_compact_expr(compact_child(m, 1), s, a, errors);
      DynAstItem *item = &a->items[e.item_start + member_index++];
      item->name = name;
      item->expression = expression;
    }
  } else if (!(k != EXP_ARRAY)) {
    e.kind = DYN_EXPR_ARRAY;
    e.type = DYN_TYPE_INFER;
    e.item_start = (uint32_t)a->item_count;
    e.item_count = compact_count(node);
    if (!ast_reserve_items(a, e.item_count)) {
      compact_diagnostic(node, s, errors, "out of memory"); return DYN_NO_EXPR;
    }
    a->item_count += e.item_count;
    uint32_t item_index = 0;
    for (CompactNode child = compact_first(node); !compact_null(child); child = compact_next(child)) {
      DynExprId expression = ast_compact_expr(child, s, a, errors);
      a->items[e.item_start + item_index++] = (DynAstItem){.expression = expression, .field_index = UINT32_MAX};
    }
  } else if (k == EXP_INDEX || k == EXP_SLICE) {
    e.left = ast_compact_expr(compact_first(node), s, a, errors);
    if (k == EXP_INDEX) {
      e.kind = DYN_EXPR_INDEX;
      e.right = ast_compact_expr(compact_child(node, 1), s, a, errors);
    } else {
      e.kind = DYN_EXPR_SLICE;
      e.integer = DYN_NO_EXPR;
      CompactNode low = compact_child(node, 1), high = compact_child(node, 2);
      if (!compact_null(compact_unwrap(low))) e.right = ast_compact_expr(low, s, a, errors);
      if (!compact_null(compact_unwrap(high))) e.integer = ast_compact_expr(high, s, a, errors);
    }
  } else if (k == EXP_POINTER_OP) {
    /* #slice(p, n) is a pointer slice. */
    e.kind = DYN_EXPR_SLICE;
    e.boolean = true;
    e.op = DYN_OP_NONE;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
    e.right = DYN_NO_EXPR;
    e.integer = ast_compact_expr(compact_child(node, 1), s, a, errors);
  } else if (!(k != EXP_LEN)) {
    e.kind = DYN_EXPR_LEN;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
  } else if (!(k != EXP_TYPEOF)) {
    e.kind = DYN_EXPR_TYPEOF;
    CompactNode operand = compact_child(node, 0);
    if (!(compact_kind(operand) != EXP_TYPE)) {
      DynType parsed = ast_compact_type(operand, s, a);
      if (parsed != DYN_TYPE_ERROR) {
        e.boolean = true;
        e.integer = parsed;
      } else {
        while (compact_count(operand) == 1)
          operand = compact_child(operand, 0);
        e.left = ast_compact_expr(operand, s, a, errors);
      }
    } else
      e.left = ast_compact_expr(operand, s, a, errors);
  } else if (!(k != EXP_LOAD)) {
    /* Failures still yield an empty string so one bad path reports once. */
    CompactNode literal = compact_child(node, 0);
    uint32_t begin = compact_span(literal).start_byte + 1, end = compact_span(literal).end_byte - 1;
    const char *source_path = NULL;
    unsigned line = 0, column = 0;
    dyn_source_location(s, e.span.start_byte, &source_path, &line, &column);
    char *path = end > begin && source_path
                     ? dyn_load_path(source_path, s->text + begin, end - begin)
                     : NULL;
    size_t length = 0;
    unsigned char *data = path ? dyn_load_read(path, &length) : NULL;
    if (!path)
      compact_diagnostic(node, s, errors, "#load path must be relative without '..' or '\\'");
    else if (!data)
      compact_diagnostic(node, s, errors, "#load cannot read file");
    free(path);
    if (!data)
      length = 0;
    unsigned char *stored = NULL;
    if (!ast_reserve_string(a) || !(stored = dyn_ast_string_alloc(a, length))) {
      free(data);
      compact_diagnostic(node, s, errors, "out of memory");
      return DYN_NO_EXPR;
    }
    if (length && data) memcpy(stored, data, length);
    free(data);
    e.kind = DYN_EXPR_STRING;
    e.type = ast_intern_slice(a, DYN_TYPE_U8, true);
    e.boolean = true;
    e.integer = (uint32_t)a->string_count;
    a->strings[a->string_count++] = (DynAstString){stored, length};
  } else if (!(k != EXP_CAST)) {
    e.kind = ast_compact_flag(node, EXP_BITCAST) ? DYN_EXPR_BITCAST
                                                   : DYN_EXPR_CAST;
    e.integer = ast_compact_type(compact_child(node, 0), s, a);
    e.left = ast_compact_expr(compact_child(node, 1), s, a, errors);
  } else if (k == EXP_ASM) {
    e.kind = DYN_EXPR_ASM;
    e.type = DYN_TYPE_VOID;
    CompactNode text = compact_first(node);
    if (compact_kind(text) == EXP_STRING) e.integer = ast_parse_string(compact_span(text), s, a, errors);
    else {
      /* { "line" "line" }: one string, the lines joined by newlines. */
      size_t total = 0;
      uint32_t first_line = (uint32_t)a->string_count;
      for (CompactNode line = compact_first(text); !compact_null(line); line = compact_next(line))
        ast_parse_string(compact_span(line), s, a, errors);
      uint32_t lines = (uint32_t)a->string_count - first_line;
      for (uint32_t i = 0; i < lines; ++i) total += a->strings[first_line + i].length + 1;
      unsigned char *joined = ast_reserve_string(a) ? dyn_ast_string_alloc(a, total ? total : 1) : NULL;
      if (!joined) {
        compact_diagnostic(node, s, errors, "out of memory");
        return DYN_NO_EXPR;
      }
      size_t at = 0;
      for (uint32_t i = 0; i < lines; ++i) {
        memcpy(joined + at, a->strings[first_line + i].data, a->strings[first_line + i].length);
        at += a->strings[first_line + i].length;
        if (i + 1 < lines) joined[at++] = '\n';
      }
      a->strings[a->string_count] = (DynAstString){joined, at};
      e.integer = a->string_count++;
    }
    e.item_start = (uint32_t)a->item_count;
    e.item_count = compact_count(node) - 1;
    if (!ast_reserve_items(a, e.item_count)) {
      compact_diagnostic(node, s, errors, "out of memory");
      return DYN_NO_EXPR;
    }
    a->item_count += e.item_count;
    uint32_t item_index = 0;
    for (CompactNode arg = compact_next(text); !compact_null(arg); arg = compact_next(arg)) {
      DynExprId expression = ast_compact_expr(arg, s, a, errors);
      a->items[e.item_start + item_index++] = (DynAstItem){.expression = expression, .field_index = UINT32_MAX};
    }
  } else if (!(k != EXP_PREFIX)) {
    e.kind = DYN_EXPR_UNARY;
    e.op = compact_operator(node, s);
    if (compact_operator(node, s) == DYN_OP_BIT_AND) {
      e.op = DYN_OP_ADDRESS;
    }
    if (e.op == DYN_OP_SUB) {
      e.op = DYN_OP_NEG;
    }
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
  } else if (!(k != EXP_DEREF)) {
    e.kind = DYN_EXPR_UNARY;
    e.op = DYN_OP_DEREF;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
  } else if (!(k != EXP_BINARY)) {
    e.kind = DYN_EXPR_BINARY;
    e.op = compact_operator(node, s);
    CompactNode lhs = compact_child(node, 0), rhs = compact_child(node, 1);
    if (compact_comparison(e.op)) {
      CompactNode sides[2] = {lhs, rhs};
      for (int i = 0; i < 2; ++i)
        if (compact_kind(sides[i]) == EXP_BINARY && compact_bitwise(compact_operator(sides[i], s))) {
          compact_diagnostic(sides[i], s, errors,
              "mixing a bitwise operator with a comparison needs parentheses: write (a & b) == c");
          break;
        }
    }
    DynOperator inner_op = compact_kind(lhs) == EXP_BINARY ? compact_operator(lhs, s) : DYN_OP_NONE;
    if (compact_comparison(e.op) && compact_comparison(inner_op)) {
      compact_diagnostic(node, s, errors,
          "comparisons do not chain: write a < b && b < c, or (a == b) == c");
      /* Check the last comparison alone so the error does not cascade. */
      lhs = compact_child(lhs, 1);
    }
    e.left = ast_compact_expr(lhs, s, a, errors);
    e.right = ast_compact_expr(rhs, s, a, errors);
  } else if (k == EXP_TAKE) {
    e.kind = DYN_EXPR_TAKE;
    e.type = DYN_TYPE_INFER;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
  } else if (k == EXP_CLEAR) {
    e.kind = DYN_EXPR_CLEAR;
    e.type = DYN_TYPE_VOID;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
  } else if (k == EXP_PUSH) {
    e.kind = DYN_EXPR_PUSH;
    e.type = DYN_TYPE_VOID;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
    e.right = ast_compact_expr(compact_child(node, 1), s, a, errors);
  } else if (k == EXP_POP) {
    e.kind = DYN_EXPR_POP;
    e.type = DYN_TYPE_INFER;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
  } else if (k == EXP_DELETE || k == EXP_REMOVE) {
    e.kind = k == EXP_DELETE ? DYN_EXPR_DELETE : DYN_EXPR_REMOVE;
    e.type = k == EXP_DELETE ? DYN_TYPE_BOOL : DYN_TYPE_VOID;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
    e.right = ast_compact_expr(compact_child(node, 1), s, a, errors);
  } else if (k == EXP_METAOF || k == EXP_HAS_META) {
    e.kind = k == EXP_HAS_META ? DYN_EXPR_HAS_META : DYN_EXPR_METAOF;
    e.type = k == EXP_HAS_META ? DYN_TYPE_BOOL : DYN_TYPE_INFER;
    CompactNode subject = compact_child(node, 0);
    CompactNode meta_t = compact_child(node, 1);
    DynType want = ast_compact_type(meta_t, s, a);
    if (want == DYN_TYPE_ERROR) {
      DynSpan ms = compact_span(meta_t);
      char msg[256];
      snprintf(msg, sizeof(msg), "unknown metadata type '%.*s' in %s",
               (int)(ms.end_byte - ms.start_byte), s->text + ms.start_byte,
               k == EXP_HAS_META ? "#has_meta" : "#metaof");
      compact_diagnostic(meta_t, s, errors, msg);
    }
    e.type_arg_count = want;
    if (compact_kind(subject) == EXP_TYPE) {
      CompactNode inner = subject;
      while (compact_kind(inner) == EXP_TYPE) inner = compact_first(inner);
      uint32_t aid = UINT32_MAX;
      if (!compact_null(inner) &&
          (compact_kind(inner) == EXP_NAME || compact_kind(inner) == EXP_FIELD ||
           compact_kind(inner) == EXP_FIELD_TYPE))
        aid = ast_find_alias(a, compact_span(inner), s);
      DynType parsed = ast_compact_type(subject, s, a);
      if (parsed != DYN_TYPE_ERROR) {
        e.boolean = true;
        e.integer = parsed;
        if (aid != UINT32_MAX) e.item_start = aid + 1;
      } else {
        while (compact_count(subject) == 1) subject = compact_child(subject, 0);
        e.left = ast_compact_expr(subject, s, a, errors);
      }
    } else {
      e.left = ast_compact_expr(subject, s, a, errors);
    }
  } else if (k == SRC_TARGET) {
    const DynTarget *t = dyn_context_target(&s->context);
    bool matched = true;
    for (CompactNode c = compact_first(node); !compact_null(c); c = compact_next(c)) {
      if (compact_kind(c) != SRC_TARGET_CONDITION) continue;
      DynSpan ksp = compact_span(compact_child(c, 0));
      DynSpan vsp = compact_span(compact_child(c, 1));
      char kbuf[64], vbuf[64];
      size_t kl = ksp.end_byte - ksp.start_byte;
      size_t vl = vsp.end_byte - vsp.start_byte;
      if (kl >= sizeof(kbuf)) kl = sizeof(kbuf) - 1;
      if (vl >= sizeof(vbuf)) vl = sizeof(vbuf) - 1;
      memcpy(kbuf, s->text + ksp.start_byte, kl); kbuf[kl] = '\0';
      memcpy(vbuf, s->text + vsp.start_byte, vl); vbuf[vl] = '\0';
      const char *actual = t ? dyn_target_property(t, kbuf) : NULL;
      if (!actual) {
        compact_diagnostic(compact_child(c, 0), s, errors, "unknown #target key");
        matched = false;
      } else if (strcmp(actual, vbuf) != 0) {
        matched = false;
      }
    }
    e.kind = DYN_EXPR_BOOL;
    e.type = DYN_TYPE_BOOL;
    e.boolean = matched;
    e.boolean_reflection = true;
  } else if (k == EXP_RESERVE || k == EXP_TRY_RESERVE) {
    e.kind = DYN_EXPR_RESERVE;
    e.fallible = (k == EXP_TRY_RESERVE);
    e.type = e.fallible ? DYN_TYPE_INFER : DYN_TYPE_VOID;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
    e.right = ast_compact_expr(compact_child(node, 1), s, a, errors);
  } else if (k == EXP_GET) {
    e.kind = DYN_EXPR_GET;
    e.type = DYN_TYPE_INFER;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
    e.right = ast_compact_expr(compact_child(node, 1), s, a, errors);
  } else if (k == EXP_SET) {
    e.kind = DYN_EXPR_SET;
    e.type = DYN_TYPE_VOID;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
    e.right = ast_compact_expr(compact_child(node, 1), s, a, errors);
    DynExprId val_e = ast_compact_expr(compact_child(node, 2), s, a, errors);
    if (!ast_reserve_items(a, 1)) {
      compact_diagnostic(node, s, errors, "out of memory");
      return DYN_NO_EXPR;
    }
    e.item_start = (uint32_t)a->item_count;
    e.item_count = 1;
    a->items[a->item_count++] = (DynAstItem){.expression = val_e, .field_index = UINT32_MAX};
  } else if (k == EXP_ALLOC || k == EXP_TRY_ALLOC) {
    e.kind = DYN_EXPR_ALLOC;
    e.fallible = (k == EXP_TRY_ALLOC);
    e.type = DYN_TYPE_INFER;
    CompactNode operand = compact_child(node, 0);
    if (compact_kind(operand) == EXP_TYPE) {
      DynType parsed = ast_compact_type(operand, s, a);
      if (parsed != DYN_TYPE_ERROR) {
        e.boolean = true;
        e.integer = parsed;
      } else {
        while (compact_count(operand) == 1) operand = compact_child(operand, 0);
        e.left = ast_compact_expr(operand, s, a, errors);
      }
    } else {
      e.left = ast_compact_expr(operand, s, a, errors);
    }
  } else if (k == EXP_ALLOC_MANY || k == EXP_TRY_ALLOC_MANY) {
    e.kind = DYN_EXPR_ALLOC_MANY;
    e.fallible = (k == EXP_TRY_ALLOC_MANY);
    e.type = DYN_TYPE_INFER;
    CompactNode elem = compact_child(node, 0);
    CompactNode count = compact_child(node, 1);
    DynType parsed = ast_compact_type(elem, s, a);
    e.boolean = true;
    e.integer = parsed;
    e.right = ast_compact_expr(count, s, a, errors);
  } else if (k == EXP_REGION_CONFIG) {
    e.kind = DYN_EXPR_REGION_CONFIG;
    e.type = DYN_TYPE_REGION;
    uint32_t mc = compact_count(node);
    DynAstItem *tmp = mc ? calloc(mc, sizeof(*tmp)) : NULL;
    if (mc && !tmp) { a->allocation_failed = true; return DYN_NO_EXPR; }
    uint32_t got = 0;
    for (CompactNode c = compact_first(node); !compact_null(c); c = compact_next(c)) {
      if (compact_kind(c) != EXP_MEMBER) continue;
      CompactNode fn = compact_child(c, 0), fv = compact_child(c, 1);
      tmp[got++] = (DynAstItem){.name = compact_span(fn), .expression = ast_compact_expr(fv, s, a, errors)};
    }
    e.item_start = (uint32_t)a->item_count;
    e.item_count = got;
    for (uint32_t i = 0; i < got; ++i)
      if (ast_reserve_item(a)) a->items[a->item_count++] = tmp[i];
    free(tmp);
  } else if (k == EXP_TRY) {
    e.kind = DYN_EXPR_TRY;
    e.type = DYN_TYPE_INFER;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
  } else if (k == EXP_CATCH) {
    e.kind = DYN_EXPR_CATCH;
    e.type = DYN_TYPE_INFER;
    e.catch_local = UINT32_MAX;
    e.left = ast_compact_expr(compact_child(node, 0), s, a, errors);
    CompactNode c1 = compact_child(node, 1);
    CompactNode c2 = compact_child(node, 2);
    if (compact_kind(c1) == SRC_BLOCK) {
      e.boolean = true;
      uint32_t start = 0, count = 0;
      ast_compact_block(c1, s, a, errors, a->current_loop_depth, &start, &count);
      e.item_start = start;
      e.item_count = count;
    } else if (!compact_null(c2) && compact_kind(c2) == SRC_BLOCK) {
      e.boolean = true;
      e.catch_name = compact_span(c1);
      uint32_t start = 0, count = 0;
      ast_compact_block(c2, s, a, errors, a->current_loop_depth, &start, &count);
      e.item_start = start;
      e.item_count = count;
    } else {
      e.boolean = false;
      if (s->context.fix_pass && compact_kind(c1) == EXP_GROUP && !ast_compact_flag(c1, EXP_WRAPPING)) {
        CompactNode inner = compact_child(c1, 0);
        if (!compact_null(inner) && compact_kind(inner) == EXP_STRUCT) {
          bool in_cond = false;
          for (CompactNode p = compact_parent(node); !compact_null(p); p = compact_parent(p)) {
            uint16_t pk = compact_kind(p);
            if (pk == SRC_BLOCK || pk == SRC_VARIABLE || pk == SRC_ASSIGNMENT ||
                pk == SRC_RETURN || pk == SRC_FAIL || pk == EXP_GROUP ||
                pk == EXP_CALL || pk == EXP_ARRAY || pk == EXP_STRUCT) break;
            if (pk == SRC_IF || pk == SRC_FOR_CONDITION || pk == SRC_CASE) { in_cond = true; break; }
          }
          if (!in_cond) {
            DynSpan gs = compact_span(c1), is = compact_span(inner);
            if (gs.start_byte < is.start_byte && is.end_byte < gs.end_byte &&
                s->text[gs.start_byte] == '(' && s->text[gs.end_byte - 1] == ')') {
              size_t wlen = 0;
              const char *written = dyn_source_written(s, gs.start_byte, gs.end_byte, &wlen);
              if (wlen == gs.end_byte - gs.start_byte &&
                  !memcmp(written, s->text + gs.start_byte, wlen)) {
                dyn_diagnostic_fix(s, gs.start_byte, gs.start_byte, is.start_byte, "", true);
                dyn_diagnostic_fix_also(s, is.end_byte, gs.end_byte, "");
                dyn_diagnostic_source("note", s, gs.start_byte, gs.end_byte,
                                      "redundant parentheses around catch struct literal");
              }
            }
          }
        }
      }
      e.right = ast_compact_expr(c1, s, a, errors);
    }
  } else if (k == EXP_IF || k == EXP_CASE) {
    e.kind = k == EXP_IF ? DYN_EXPR_IF : DYN_EXPR_CASE;
    e.type = DYN_TYPE_INFER;
    uint32_t sid = compact_stmt(node, s, a, errors, a->current_loop_depth);
    e.item_start = (uint32_t)a->child_count;
    if (ast_reserve_child(a)) {
      a->children[a->child_count++] = sid;
      e.item_count = 1;
    }
  } else if (k == EXP_FN_LITERAL) {
    DynSpan span = compact_span(node);
    uint32_t fn_id = UINT32_MAX;
    if (a->scope_count == 0 && a->anon_fn_count > 0) {
      for (size_t ai = 0; ai < a->anon_fn_count; ++ai) {
        uint32_t cand = a->anon_fn_ids[ai];
        if (cand < a->function_count &&
            a->functions[cand].span.start_byte == span.start_byte &&
            a->functions[cand].span.end_byte == span.end_byte) {
          fn_id = cand;
          break;
        }
      }
    }
    if (fn_id == UINT32_MAX) {
      CompactNode block = compact_none();
      fn_id = ast_compact_register_fn_literal(node, s, a, errors, a->current_lowering_fn_plus1, &block);
      if (fn_id == UINT32_MAX) return DYN_NO_EXPR;
      uint32_t prev_loop = a->current_loop_depth;
      uint32_t prev_fn = a->current_lowering_fn_plus1;
      a->current_loop_depth = 0;
      a->current_lowering_fn_plus1 = fn_id + 1;
      uint32_t bstart = 0, bcount = 0;
      if (!compact_null(block))
        ast_compact_block(block, s, a, errors, 0, &bstart, &bcount);
      a->functions[fn_id].body_start = bstart;
      a->functions[fn_id].body_count = bcount;
      a->current_loop_depth = prev_loop;
      a->current_lowering_fn_plus1 = prev_fn;
    }
    e.kind = DYN_EXPR_FUNCTION;
    e.type = DYN_TYPE_VOID;
    e.integer = fn_id;
  } else {
    compact_diagnostic(node, s, errors,
               "expression is not implemented in bootstrap compiler");
    return DYN_NO_EXPR;
  }
  if (!ast_reserve_expr(a)) {
    compact_diagnostic(node, s, errors, "out of memory");
    return DYN_NO_EXPR;
  }
  DynExprId id = (DynExprId)a->expression_count;
  a->expressions[a->expression_count++] = e;
  return id;
}

static void compact_type_label(const DynAstProgram *a, DynType t, const DynSource *s,
                               char *out, size_t cap) {
  static const char *const prims[] = {
    [DYN_TYPE_VOID] = "void", [DYN_TYPE_BOOL] = "bool",
    [DYN_TYPE_I8] = "i8", [DYN_TYPE_I16] = "i16", [DYN_TYPE_I32] = "i32", [DYN_TYPE_I64] = "i64",
    [DYN_TYPE_U8] = "u8", [DYN_TYPE_U16] = "u16", [DYN_TYPE_U32] = "u32", [DYN_TYPE_U64] = "u64",
    [DYN_TYPE_ISIZE] = "isize", [DYN_TYPE_USIZE] = "usize",
    [DYN_TYPE_F32] = "f32", [DYN_TYPE_F64] = "f64",
    [DYN_TYPE_STRING] = "str", [DYN_TYPE_CSTR] = "cstr", [DYN_TYPE_RAWPTR] = "rawptr",
    [DYN_TYPE_ANY] = "any", [DYN_TYPE_REGION] = "region",
    [DYN_TYPE_I128] = "i128", [DYN_TYPE_U128] = "u128",
  };
  if (t < sizeof(prims) / sizeof(prims[0]) && prims[t]) {
    snprintf(out, cap, "%s", prims[t]);
    return;
  }
  if (dyn_type_is_struct(t) && t - DYN_TYPE_STRUCT_BASE < a->struct_count) {
    DynSpan nm = a->structs[t - DYN_TYPE_STRUCT_BASE].name;
    snprintf(out, cap, "%.*s", (int)(nm.end_byte - nm.start_byte), s->text + nm.start_byte);
    return;
  }
  if (dyn_type_is_enum(t) && t - DYN_TYPE_ENUM_BASE < a->enum_count) {
    DynSpan nm = a->enums[t - DYN_TYPE_ENUM_BASE].name;
    snprintf(out, cap, "%.*s", (int)(nm.end_byte - nm.start_byte), s->text + nm.start_byte);
    return;
  }
  snprintf(out, cap, "type#%u", (unsigned)t);
}

static void compact_case(CompactNode n, const DynSource *s, DynAstProgram *a,
                            unsigned *errors, uint32_t loop_depth,
                            DynAstStmt *st) {
  /* Compile-time `#case T` inside a generic function: evaluate which arm matches
     the concrete type T and lower ONLY that arm as a bare block. */
  CompactNode subject = compact_unwrap(compact_child(n, 0));
  if ((a->scope_count || a->local_alias_count) && compact_kind(subject) == EXP_NAME && !compact_local_name(subject, s)) {
    DynType actual = ast_scope_type(a, compact_span(subject), s, false);
    if (actual != DYN_TYPE_ERROR) {
      if (!ast_compact_flag(n, EXP_COMPTIME)) {
        compact_diagnostic(subject, s, errors,
                           "compile-time case on a type parameter requires '#case': write '#case T { ... }'");
        return;
      }
      uint32_t pidx = DYN_MAX_TYPE_PARAMS;
      for (uint32_t pi = 0; pi < a->scope_count; ++pi) {
        if (dyn_span_text_equal(a->scope_names[pi], compact_span(subject), s)) {
          pidx = pi;
          break;
        }
      }
      CompactNode matched_block = compact_none();
      bool saw_wildcard = false;
      DynType covered[128];
      uint32_t covered_count = 0;
      for (CompactNode an = compact_child(n, 1); !compact_null(an); an = compact_next(an)) {
        if (compact_kind(an) != SRC_CASE_ARM) continue;
        bool arm_matches = ast_compact_flag(an, EXP_WILDCARD);
        if (arm_matches) saw_wildcard = true;
        CompactNode block = compact_none();
        for (CompactNode c = compact_first(an); !compact_null(c); c = compact_next(c)) {
          uint16_t ck = compact_kind(c);
          if (ck == SRC_BLOCK) {
            block = c;
          } else if (ck == EXP_NAME) {
            compact_diagnostic(c, s, errors, "compile-time case on a type cannot bind a value");
          } else if (ck == SRC_TYPE_PATTERN) {
            CompactNode tn = compact_none();
            for (CompactNode x = compact_first(c); !compact_null(x); x = compact_next(x)) {
              if (compact_kind(x) == EXP_TYPE) tn = x;
              else if (compact_kind(x) == EXP_NAME)
                compact_diagnostic(x, s, errors, "compile-time case on a type cannot bind a value");
            }
            DynType pat_type = ast_compact_type(tn, s, a);
            if (pat_type == DYN_TYPE_ERROR)
              compact_diagnostic(c, s, errors, "unknown type in compile-time case pattern");
            else {
              if (covered_count < 128) covered[covered_count++] = pat_type;
              if (pat_type == actual) arm_matches = true;
            }
          } else if (ck == SRC_CASE_PATTERN) {
            CompactNode p = compact_unwrap(compact_child(c, 0));
            DynType pat_type = ast_compact_type(p, s, a);
            if (pat_type == DYN_TYPE_ERROR)
              compact_diagnostic(p, s, errors, "compile-time case on a type requires type patterns or '_'");
            else {
              if (covered_count < 128) covered[covered_count++] = pat_type;
              if (pat_type == actual) arm_matches = true;
            }
          }
        }
        if (arm_matches && compact_null(matched_block)) matched_block = block;
      }
      if (!saw_wildcard && pidx < DYN_MAX_TYPE_PARAMS && a->scope_constraints[pidx].type_count > 0) {
        DynAstTypeConstraint sc = a->scope_constraints[pidx];
        for (uint32_t ci = 0; ci < sc.type_count; ++ci) {
          DynType req = a->constraint_types[sc.type_start + ci];
          bool found = false;
          for (uint32_t k = 0; k < covered_count; ++k)
            if (covered[k] == req) { found = true; break; }
          if (!found) {
            char req_name[128], msg[384];
            compact_type_label(a, req, s, req_name, sizeof(req_name));
            snprintf(msg, sizeof(msg),
                     "compile-time case on constrained type parameter is not exhaustive (missing '%s'); handle every type in the constraint or add '_'",
                     req_name);
            compact_diagnostic(subject, s, errors, msg);
            break;
          }
        }
      }
      st->kind = DYN_STMT_IF;
      st->bare_block = true;
      st->is_comptime = false;
      if (!ast_reserve_expr(a)) {
        compact_diagnostic(n, s, errors, "out of memory");
        return;
      }
      DynSpan open = st->span;
      open.end_byte = open.start_byte + 5;
      a->expressions[a->expression_count] = (DynAstExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL,
        .boolean = true, .span = open, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR};
      st->expression = (DynExprId)a->expression_count++;
      if (compact_null(matched_block)) {
        char act_name[128], msg[384];
        compact_type_label(a, actual, s, act_name, sizeof(act_name));
        snprintf(msg, sizeof(msg),
                 "compile-time case does not match type '%s'; add a '_' arm or handle '%s'",
                 act_name, act_name);
        compact_diagnostic(subject, s, errors, msg);
        return;
      }
      ast_compact_block(matched_block, s, a, errors, loop_depth, &st->body_start, &st->body_count);
      return;
    }
  }
  st->kind = DYN_STMT_CASE;
  st->expression = ast_compact_expr(compact_child(n, 0), s, a, errors);
  st->case_arm_start = (uint32_t)a->case_arm_count;
  uint32_t count = 0;
  for (CompactNode child = compact_child(n, 1); !compact_null(child); child = compact_next(child))
    if (compact_kind(child) == SRC_CASE_ARM) {
      ++count;
    }
  if (!count)
    return;
  CompactNode *blocks = calloc(count, sizeof(*blocks));
  if (!blocks) {
    compact_diagnostic(n, s, errors, "out of memory");
    return;
  }
  uint32_t arm_index = 0;
  for (CompactNode an = compact_child(n, 1); !compact_null(an); an = compact_next(an)) {
    if ((compact_kind(an) != SRC_CASE_ARM)) {
      continue;
    }
    if (!ast_reserve_case_arm(a)) {
      compact_diagnostic(an, s, errors, "out of memory");
      break;
    }
    DynAstCaseArm arm = {.span = compact_span(an),
                         .pattern_start = (uint32_t)a->pattern_count,
                         .local_id = UINT32_MAX,
                         .comptime_variant = UINT32_MAX};
    arm.wildcard = ast_compact_flag(an, EXP_WILDCARD);
    arm.pointer_binding = ast_compact_flag(an, EXP_POINTER_BINDING);
    for (CompactNode c = compact_first(an); !compact_null(c); c = compact_next(c)) {
      if (!(compact_kind(c) != SRC_CASE_PATTERN)) {
        CompactNode p = compact_unwrap(compact_child(c, 0));
        if (!ast_reserve_pattern(a)) {
          compact_diagnostic(p, s, errors, "out of memory");
          continue;
        }
        DynAstPattern pat = {
            .span = compact_span(p), .first = DYN_NO_EXPR, .last = DYN_NO_EXPR};
        uint16_t pk = compact_kind(p);
        DynType named = DYN_TYPE_ERROR;
        if (pk == EXP_NAME || pk == EXP_GENERIC_TYPE || pk == EXP_FIELD)
          named = compact_case_type(p, s, a);
        if (named != DYN_TYPE_ERROR) {
          /* A named type is a type pattern: Point(p) => on any, or FsErr(e) => on A | B. */
          pat.type = named;
          pat.is_type = true;
          a->patterns[a->pattern_count++] = pat;
          ++arm.pattern_count;
          continue;
        }
        if (!(pk != SRC_RANGE)) {
          pat.range = true;
          pat.first = ast_compact_expr(compact_child(p, 0), s, a, errors);
          pat.last = ast_compact_expr(compact_child(p, 1), s, a, errors);
          pat.inclusive = ast_compact_flag(p, EXP_INCLUSIVE);
        } else
          pat.first = ast_compact_expr(p, s, a, errors);
        a->patterns[a->pattern_count++] = pat;
        ++arm.pattern_count;
      } else if (!(compact_kind(c) != SRC_TYPE_PATTERN)) {
        if (!ast_reserve_pattern(a)) {
          compact_diagnostic(c, s, errors, "out of memory");
          continue;
        }
        CompactNode tn = {0};
        for (CompactNode x = compact_child(c, 0); !compact_null(x); x = compact_next(x)) {
          if (!(compact_kind(x) != EXP_TYPE))
            tn = x;
          else if (!(compact_kind(x) != EXP_NAME))
            arm.binding = compact_span(x);
        }
        a->patterns[a->pattern_count++] =
            (DynAstPattern){.span = compact_span(c),
                            .first = DYN_NO_EXPR,
                            .last = DYN_NO_EXPR,
                            .type = ast_compact_type(tn, s, a),
                            .is_type = true};
        ++arm.pattern_count;
      } else if (!(compact_kind(c) != EXP_NAME)) {
        if (compact_data(c)->field == EXP_ROLE_VARIANT)
          arm.variant_binding = compact_span(c);
        else
          arm.binding = compact_span(c);
      } else if (!(compact_kind(c) != SRC_BLOCK)) {
        blocks[arm_index] = c;
      }
    }
    bool has_bind = arm.binding.end_byte > arm.binding.start_byte;
    bool has_vbind = arm.variant_binding.end_byte > arm.variant_binding.start_byte;
    if (st->is_comptime) {
      arm.deferred_body = true;
      arm.comptime_expand =
          has_vbind || (has_bind && (arm.wildcard || arm.pattern_count > 1));
      arm.body_start = ast_add_comptime_node(a, blocks[arm_index]);
      arm.body_count = 0;
      blocks[arm_index] = compact_none();
    }
    a->case_arms[a->case_arm_count++] = arm;
    ++arm_index;
  }
  st->case_arm_count = arm_index;
  for (uint32_t i = 0; i < arm_index; ++i)
    if (!compact_null(blocks[i])) {
      uint32_t start = 0, count = 0;
      ast_compact_block(blocks[i], s, a, errors, loop_depth, &start, &count);
      a->case_arms[st->case_arm_start + i].body_start = start;
      a->case_arms[st->case_arm_start + i].body_count = count;
    }
  free(blocks);
}
static uint32_t compact_stmt(CompactNode n, const DynSource *s, DynAstProgram *a,
                           unsigned *errors, uint32_t loop_depth) {
  if (!ast_reserve_stmt(a)) {
    compact_diagnostic(n, s, errors, "out of memory");
    return UINT32_MAX;
  }
  uint32_t id = (uint32_t)a->statement_count++;
  DynAstStmt st = {0};
  st.span = compact_span(n);
  st.expression = st.target = DYN_NO_EXPR;
  st.local_id = UINT32_MAX;
  st.loop_depth = loop_depth;
  uint16_t k = compact_kind(n);
  if (!(k != SRC_CONST)) {
    st.is_const = true;
    n = compact_child(n, 0);
    k = compact_kind(n);
    st.span = compact_span(n);
  }
  st.target_loop_id = UINT32_MAX;
  if (!(k != SRC_RETURN)) {
    st.kind = DYN_STMT_RETURN;
    if (compact_count(n)) {
      st.expression = ast_compact_expr(compact_child(n, 0), s, a, errors);
    }
  } else if (!(k != SRC_VARIABLE)) {
    st.kind = DYN_STMT_LOCAL;
    st.name = compact_span(compact_child(n, 0));
    st.declared_type = DYN_TYPE_INFER;
    CompactNode written = n, init_node = {0};
    bool has_type = false, has_init = false;
    for (CompactNode c = compact_child(n, 1); !compact_null(c); c = compact_next(c)) {
      if (!(compact_kind(c) != SRC_QUALIFIER)) {
        written = compact_child(c, 0);
        has_type = true;
      } else if (!(compact_kind(c) != EXP_TYPE)) {
        written = c;
        has_type = true;
      } else {
        if (!st.is_const && compact_kind(compact_unwrap(c)) == EXP_ARRAY &&
            compact_count(compact_unwrap(c)) == 0)
          compact_diagnostic(c, s, errors,
              "a declaration without an initializer is already zero; drop '= []'");
        init_node = c;
        has_init = true;
        st.expression = ast_compact_expr(c, s, a, errors);
      }
    }
    bool reported = false;
    if (has_type) {
      if (a->has_meta_alias) {
        CompactNode inner_lt = written;
        while (compact_kind(inner_lt) == EXP_TYPE) inner_lt = compact_first(inner_lt);
        uint16_t ilk = compact_kind(inner_lt);
        if (ilk == EXP_NAME || ilk == EXP_FIELD || ilk == EXP_FIELD_TYPE) {
          uint32_t aid = ast_find_alias(a, compact_span(inner_lt), s);
          if (aid != UINT32_MAX && a->aliases[aid].meta_count > 0) {
            if (a->stmt_alias_count == a->stmt_alias_capacity) {
              size_t ncap = a->stmt_alias_capacity ? a->stmt_alias_capacity * 2 : 16;
              struct DynAstStmtAlias *grown = realloc(a->stmt_aliases, ncap * sizeof(*grown));
              if (grown) { a->stmt_aliases = grown; a->stmt_alias_capacity = ncap; }
            }
            if (a->stmt_alias_count < a->stmt_alias_capacity)
              a->stmt_aliases[a->stmt_alias_count++] = (struct DynAstStmtAlias){id, aid + 1};
          }
        }
        ast_compact_record_type_arg_aliases(written, s, a, 4, id);
      }
      a->type_param_error = NULL;
      st.declared_type = ast_compact_type_for_init(written, init_node, has_init, s, a, errors, &reported);
    }
    if (st.declared_type == DYN_TYPE_ERROR && !reported) {
      if (a->type_param_error)
        compact_diagnostic(written, s, errors, a->type_param_error);
      else
        ast_compact_report_unknown_type(written, s, errors, "unknown or invalid local type");
    }
    if (st.is_const && st.expression == DYN_NO_EXPR)
      compact_diagnostic(n, s, errors, "local constant requires initializer");
    if (st.is_const && has_init && a->local_typeof_count < 16) {
      CompactNode iu = compact_unwrap(init_node);
      if (compact_kind(iu) == EXP_TYPEOF) {
        DynType tt = ast_compact_type(compact_first(iu), s, a);
        if (tt != DYN_TYPE_ERROR) {
          a->local_typeof_names[a->local_typeof_count] = st.name;
          a->local_typeof_types[a->local_typeof_count] = tt;
          ++a->local_typeof_count;
        }
      }
    }
  } else if (!(k != SRC_ASSIGNMENT)) {
    st.kind = DYN_STMT_ASSIGN;
    CompactNode target = compact_unwrap(compact_child(n, 0));
    if (!(compact_kind(target) != EXP_NAME) || compact_is_module_field(target, s))
      st.name = compact_span(target);
    else if (!(compact_kind(target) != EXP_FIELD) ||
             !(compact_kind(target) != EXP_DEREF) ||
             !(compact_kind(target) != EXP_INDEX) || compact_kind(target) == EXP_SLICE)
      st.target = ast_compact_expr(target, s, a, errors);
    else {
      compact_diagnostic(
          target, s, errors,
          "assignment target must be local, field, dereference, or index");
      a->statements[id] = st;
      return id;
    }
    st.expression = ast_compact_expr(compact_last(n), s, a, errors);
    st.assignment_op = compact_operator(n, s);
  } else if (k == SRC_IF || k == EXP_IF) {
    st.kind = DYN_STMT_IF;
    st.expression = ast_compact_expr(compact_child(n, 0), s, a, errors);
    if (ast_compact_flag(n, EXP_COMPTIME)) {
      st.is_comptime = true;
      st.body_start = ast_add_comptime_node(a, n);
      st.body_count = 0;
    } else {
      CompactNode b = compact_child(n, 1);
      ast_compact_block(b, s, a, errors, loop_depth, &st.body_start, &st.body_count);
      if (compact_count(n) > 2) {
        CompactNode e = compact_child(n, 2), branch = compact_child(e, 0);
        if (!(compact_kind(branch) != SRC_BLOCK))
          ast_compact_block(branch, s, a, errors, loop_depth, &st.else_start,
                      &st.else_count);
        else {
          uint32_t nested = compact_stmt(branch, s, a, errors, loop_depth);
          st.else_start = (uint32_t)a->child_count;
          if (ast_reserve_child(a))
            a->children[a->child_count++] = nested;
          st.else_count = 1;
        }
      }
    }
  } else if (k == SRC_BLOCK) {
    /* A bare block is `if true`: it scopes its locals and runs its defers at
       the closing brace, and sema folds the constant condition away. */
    st.kind = DYN_STMT_IF;
    st.bare_block = true;
    if (!ast_reserve_expr(a)) {
      compact_diagnostic(n, s, errors, "out of memory");
      a->statements[id] = st;
      return id;
    }
    DynSpan open = st.span;
    open.end_byte = open.start_byte + 1;
    a->expressions[a->expression_count] = (DynAstExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL,
      .boolean = true, .span = open, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR};
    st.expression = (DynExprId)a->expression_count++;
    ast_compact_block(n, s, a, errors, loop_depth, &st.body_start, &st.body_count);
  } else if (k == SRC_CASE || k == EXP_CASE) {
    st.is_comptime = ast_compact_flag(n, EXP_COMPTIME);
    compact_case(n, s, a, errors, loop_depth, &st);
  } else if (!(k != SRC_FOR)) {
    st.kind = DYN_STMT_FOR;
    st.is_comptime = ast_compact_flag(n, EXP_COMPTIME);
    st.declared_type = DYN_TYPE_INFER;
    st.loop_id = a->loop_count++;
    uint32_t count = compact_count(n);
    CompactNode last = compact_last(n);
    for (uint32_t z = 0; z + 1 < count; ++z) {
      CompactNode c = compact_child(n, z);
      if (compact_kind(c) == EXP_NAME) {
        st.label = compact_span(c);
        continue;
      }
      if (!(compact_kind(c) != SRC_FOR_CONDITION)) {
        uint32_t cc = compact_count(c);
        if (cc == 1)
          st.expression = ast_compact_expr(compact_child(c, 0), s, a, errors);
        else {
          CompactNode binder = compact_child(c, 0);
          st.for_pointer = ast_compact_flag(c, EXP_POINTER_BINDING);
          st.name = compact_span(binder);
          st.for_index = ast_compact_flag(c, EXP_INDEXED);
          if (st.for_index)
            st.index_name = compact_span(compact_child(c, 1));
          else if (cc == 3)
            st.declared_type = ast_compact_type(compact_child(c, 1), s, a);
          CompactNode iterable = compact_last(c);
          if (st.for_index && compact_kind(compact_unwrap(iterable)) == SRC_RANGE)
            compact_diagnostic(c, s, errors,
                "a range loop's variable is already its index; drop ', index'");
          if (!(compact_kind(iterable) != SRC_RANGE)) {
            st.for_range = true;
            st.for_inclusive = ast_compact_flag(iterable, EXP_INCLUSIVE);
            st.target = ast_compact_expr(compact_child(iterable, 0), s, a, errors);
            st.expression =
                ast_compact_expr(compact_child(iterable, 1), s, a, errors);
          } else
            st.target = ast_compact_expr(iterable, s, a, errors);
        }
      }
    }
    if (st.is_comptime) {
      st.body_start = ast_add_comptime_node(a, last);
      st.body_count = 0;
    } else {
      ast_compact_block(last, s, a, errors, loop_depth + 1, &st.body_start,
                  &st.body_count);
    }
  } else if (!(k != SRC_BREAK)) {
    st.kind = DYN_STMT_BREAK;
    if (compact_count(n))
      st.control_label = compact_span(compact_child(n, 0));
  } else if (!(k != SRC_CONTINUE)) {
    st.kind = DYN_STMT_CONTINUE;
    if (compact_count(n))
      st.control_label = compact_span(compact_child(n, 0));
  } else if (k == SRC_REGION) {
    st.kind = DYN_STMT_REGION;
    CompactNode block = compact_last(n);
    uint32_t opt_count = 0;
    for (CompactNode c = compact_first(n); !compact_null(c) && compact_kind(c) != SRC_BLOCK; c = compact_next(c)) {
      if (compact_kind(c) == EXP_MEMBER) ++opt_count;
      else if (compact_data(c)->field == EXP_ROLE_NAME) st.name = compact_span(c);
      else st.expression = ast_compact_expr(c, s, a, errors); /* positional buffer expr */
    }
    if (opt_count > 0) {
      DynAstItem *tmp = calloc(opt_count, sizeof(*tmp));
      if (!tmp) { a->allocation_failed = true; return 0; }
      uint32_t got = 0;
      for (CompactNode c = compact_first(n); !compact_null(c) && compact_kind(c) != SRC_BLOCK; c = compact_next(c)) {
        if (compact_kind(c) != EXP_MEMBER) continue;
        CompactNode fn = compact_child(c, 0), fv = compact_child(c, 1);
        tmp[got++] = (DynAstItem){.name = compact_span(fn), .expression = ast_compact_expr(fv, s, a, errors)};
      }
      DynAstExpr cfg = {.kind = DYN_EXPR_REGION_CONFIG, .type = DYN_TYPE_REGION, .span = st.span,
                        .left = st.expression, .right = DYN_NO_EXPR,
                        .item_start = (uint32_t)a->item_count, .item_count = got};
      for (uint32_t i = 0; i < got; ++i)
        if (ast_reserve_item(a)) a->items[a->item_count++] = tmp[i];
      free(tmp);
      if (ast_reserve_expr(a)) {
        st.expression = (uint32_t)a->expression_count;
        a->expressions[a->expression_count++] = cfg;
      }
    }
    ast_compact_block(block, s, a, errors, loop_depth, &st.body_start, &st.body_count);
  } else if (k == SRC_IN) {
    st.kind = DYN_STMT_IN;
    st.expression = ast_compact_expr(compact_child(n, 0), s, a, errors);
    ast_compact_block(compact_child(n, 1), s, a, errors, loop_depth, &st.body_start, &st.body_count);
  } else if (!(k != SRC_DEFER) || k == SRC_ERRDEFER) {
    st.kind = k == SRC_ERRDEFER ? DYN_STMT_ERRDEFER : DYN_STMT_DEFER;
    CompactNode action = compact_child(n, 0);
    if (!(compact_kind(action) != SRC_BLOCK)) {
      st.defer_block = true;
      ast_compact_block(action, s, a, errors, loop_depth, &st.body_start,
                  &st.body_count);
    } else {
      uint32_t deferred = compact_stmt(action, s, a, errors, loop_depth);
      st.body_start = (uint32_t)a->child_count;
      if (ast_reserve_child(a))
        a->children[a->child_count++] = deferred;
      st.body_count = 1;
    }
  } else if (k == SRC_FAIL) {
    st.kind = DYN_STMT_FAIL;
    if (compact_count(n))
      st.expression = ast_compact_expr(compact_child(n, 0), s, a, errors);
  } else if (k == SRC_YIELD) {
    st.kind = DYN_STMT_YIELD;
    if (compact_count(n))
      st.expression = ast_compact_expr(compact_child(n, 0), s, a, errors);
  } else if (k == SRC_ASSERT) {
    st.kind = DYN_STMT_ASSERT;
    if (compact_count(n))
      st.expression = ast_compact_expr(compact_child(n, 0), s, a, errors);
    if (compact_count(n) > 1)
      st.label = compact_span(compact_child(n, 1));
  } else if (!(k != SRC_PANIC)) {
    st.kind = DYN_STMT_PANIC;
    if (compact_count(n))
      st.expression = ast_compact_expr(compact_child(n, 0), s, a, errors);
  } else if (k == EXP_ASM) {
    /* A bare block: the #asm, then for each operand that is a place an
       assignment of its value after the #asm. Sema keeps the assignments of
       the operands the instructions write and empties the rest. */
    st.kind = DYN_STMT_IF;
    st.bare_block = true;
    if (!ast_reserve_expr(a)) {
      compact_diagnostic(n, s, errors, "out of memory");
      a->statements[id] = st;
      return id;
    }
    a->expressions[a->expression_count] = (DynAstExpr){.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL,
      .boolean = true, .span = st.span, .left = DYN_NO_EXPR, .right = DYN_NO_EXPR};
    st.expression = (DynExprId)a->expression_count++;
    uint32_t ids[33];
    uint32_t count = 0;
    if (!ast_reserve_stmt(a)) {
      compact_diagnostic(n, s, errors, "out of memory");
      a->statements[id] = st;
      return id;
    }
    uint32_t asm_id = (uint32_t)a->statement_count++;
    DynAstStmt asm_statement = {.kind = DYN_STMT_EXPR, .span = st.span, .target = DYN_NO_EXPR,
                                .local_id = UINT32_MAX, .loop_depth = loop_depth, .target_loop_id = UINT32_MAX};
    asm_statement.expression = ast_compact_expr(n, s, a, errors);
    a->statements[asm_id] = asm_statement;
    ids[count++] = asm_id;
    uint32_t operand = 0;
    for (CompactNode arg = compact_next(compact_first(n)); !compact_null(arg) && count < 33;
         arg = compact_next(arg), ++operand) {
      CompactNode target = compact_unwrap(arg);
      uint16_t kind = compact_kind(target);
      if (kind != EXP_NAME && kind != EXP_FIELD && kind != EXP_DEREF) continue;
      if (!ast_reserve_stmt(a) || !ast_reserve_expr(a)) {
        compact_diagnostic(n, s, errors, "out of memory");
        break;
      }
      uint32_t assign = (uint32_t)a->statement_count++;
      DynAstStmt out = {.kind = DYN_STMT_ASSIGN, .span = compact_span(target), .target = DYN_NO_EXPR,
                        .local_id = UINT32_MAX, .loop_depth = loop_depth, .target_loop_id = UINT32_MAX};
      if (kind == EXP_NAME || compact_is_module_field(target, s)) out.name = compact_span(target);
      else out.target = ast_compact_expr(target, s, a, errors);
      if (!ast_reserve_expr(a)) break;
      a->expressions[a->expression_count] = (DynAstExpr){.kind = DYN_EXPR_ASM_RESULT, .type = DYN_TYPE_INFER,
        .integer = operand, .span = compact_span(target), .left = DYN_NO_EXPR, .right = DYN_NO_EXPR};
      out.expression = (DynExprId)a->expression_count++;
      a->statements[assign] = out;
      ids[count++] = assign;
    }
    st.body_start = (uint32_t)a->child_count;
    for (uint32_t i = 0; i < count; ++i) {
      if (!ast_reserve_child(a)) break;
      a->children[a->child_count++] = ids[i];
    }
    st.body_count = count;
  } else if (!(k != EXP_CALL) || k == EXP_LEN || k == EXP_TRY || k == EXP_CATCH ||
             k == EXP_CLEAR || k == EXP_PUSH || k == EXP_DELETE || k == EXP_REMOVE || k == EXP_RESERVE || k == EXP_TRY_RESERVE || k == EXP_SET) {
    /* A call or try/catch expression, which the parser admits as a statement. */
    st.kind = DYN_STMT_EXPR;
    st.expression = ast_compact_expr(n, s, a, errors);
  } else if (!(k != SRC_ALIAS)) {
    CompactNode name_node = compact_child(n, 0);
    CompactNode type_node = compact_child(n, 1);
    CompactNode third = compact_child(n, 2);
    DynSpan alias_name = compact_span(name_node);
    if (!compact_null(third) && compact_kind(third) == EXP_META)
      compact_diagnostic(third, s, errors, "#meta is only allowed on module-level declarations");
    a->type_param_error = NULL;
    DynType resolved = ast_compact_type(type_node, s, a);
    if (resolved == DYN_TYPE_ERROR) {
      if (a->type_param_error) compact_diagnostic(type_node, s, errors, a->type_param_error);
      else ast_compact_report_unknown_type(type_node, s, errors, "unknown type in local type alias");
    }
    bool shadows_param_or_builtin = false;
    {
      uint32_t saved_la = a->local_alias_count;
      uint32_t saved_sc = a->scope_count;
      a->local_alias_count = 0;
      a->scope_count = 0;
      /* Check built-in primitive type names without matching module structs/aliases (sema checks those). */
      static const char *const prims[] = {
          "void", "bool", "str", "cstr", "rawptr", "any", "region",
          "i8", "i16", "i32", "i64", "i128", "isize",
          "u8", "u16", "u32", "u64", "u128", "usize",
          "f32", "f64", "u8x16", "i8x16", "u16x8", "i16x8",
          "u32x4", "i32x4", "u64x2", "i64x2", "f32x4", "f64x2"};
      size_t nlen = alias_name.end_byte - alias_name.start_byte;
      for (size_t pi = 0; pi < sizeof(prims) / sizeof(prims[0]); ++pi)
        if (nlen == strlen(prims[pi]) && !memcmp(s->text + alias_name.start_byte, prims[pi], nlen))
          shadows_param_or_builtin = true;
      a->local_alias_count = saved_la;
      a->scope_count = saved_sc;
      for (uint32_t pi = 0; pi < a->scope_count; ++pi)
        if (dyn_span_text_equal(a->scope_names[pi], alias_name, s))
          shadows_param_or_builtin = true;
    }
    if (shadows_param_or_builtin) {
      compact_diagnostic(name_node, s, errors, "local type alias cannot shadow a built-in type or type parameter");
    } else if (resolved != DYN_TYPE_ERROR) {
      bool dup_local = false;
      for (uint32_t li = 0; li < a->local_alias_count; ++li)
        if (dyn_span_text_equal(a->local_alias_names[li], alias_name, s)) dup_local = true;
      if (!dup_local) {
        if (a->local_alias_count < 32) {
          a->local_alias_names[a->local_alias_count] = alias_name;
          a->local_alias_types[a->local_alias_count] = resolved;
          ++a->local_alias_count;
        } else {
          compact_diagnostic(name_node, s, errors, "too many local type aliases in scope (limit 32)");
        }
      }
    }
    st.kind = DYN_STMT_TYPE_ALIAS;
    st.name = alias_name;
    st.declared_type = resolved;
  } else {
    compact_diagnostic(
        n, s, errors,
        "unsupported statement");
  }
  a->statements[id] = st;
  return id;
}
bool ast_compact_block(CompactNode block, const DynSource *s, DynAstProgram *a,
                        unsigned *errors, uint32_t loop_depth, uint32_t *start,
                        uint32_t *count) {
  *count = 0;
  if (compact_null(block)) {
    *start = (uint32_t)a->child_count;
    return true;
  }
  uint32_t n = compact_count(block);
  /* Most blocks are short; their statement ids fit on the stack. */
  uint32_t local[32];
  uint32_t *ids = n <= 32 ? local : malloc(n * sizeof(*ids));
  if (n && !ids) {
    a->allocation_failed = true;
    compact_diagnostic(block, s, errors, "out of memory");
    return false;
  }
  uint32_t prev_loop_depth = a->current_loop_depth;
  uint32_t prev_local_typeof = a->local_typeof_count;
  uint32_t prev_local_alias = a->local_alias_count;
  a->current_loop_depth = loop_depth;
  for (CompactNode c = compact_first(block); !compact_null(c); c = compact_next(c)) {
    if (!dyn_work_step(&s->context, 1)) { a->current_loop_depth = prev_loop_depth; a->local_typeof_count = prev_local_typeof; a->local_alias_count = prev_local_alias; if (ids != local) free(ids); *count = 0; return false; }
    uint32_t id = compact_stmt(c, s, a, errors, loop_depth);
    if (id == UINT32_MAX) { a->current_loop_depth = prev_loop_depth; a->local_typeof_count = prev_local_typeof; a->local_alias_count = prev_local_alias; if (ids != local) free(ids); *count = 0; return false; }
    ids[(*count)++] = id;
  }
  a->current_loop_depth = prev_loop_depth;
  a->local_typeof_count = prev_local_typeof;
  a->local_alias_count = prev_local_alias;
  *start = (uint32_t)a->child_count;
  for (uint32_t i = 0; i < *count; ++i) {
    if (!ast_reserve_child(a)) {
      if (ids != local) free(ids);
      *count = 0;
      compact_diagnostic(block, s, errors, "out of memory");
      return false;
    }
    a->children[a->child_count++] = ids[i];
  }
  if (ids != local) free(ids);
  return true;
}
uint32_t ast_add_comptime_node(DynAstProgram *a, CompactNode n) {
  if (a->comptime_node_count == a->comptime_node_capacity) {
    size_t cap = a->comptime_node_capacity ? a->comptime_node_capacity * 2 : 32;
    DynAstCompactRef *p = realloc(a->comptime_nodes, cap * sizeof(*p));
    if (!p) { a->allocation_failed = true; return UINT32_MAX; }
    a->comptime_nodes = p;
    a->comptime_node_capacity = cap;
  }
  uint32_t idx = (uint32_t)a->comptime_node_count++;
  a->comptime_nodes[idx] = compact_reference(n);
  return idx;
}
void ast_record_comptime_vet(DynAstProgram *a, DynAstComptimeVet entry) {
  for (size_t i = 0; i < a->comptime_vet_count; ++i) {
    DynAstComptimeVet *cur = &a->comptime_vets[i];
    if (cur->kind != entry.kind || cur->span.start_byte != entry.span.start_byte) continue;
    if (entry.kind == DYN_COMPTIME_VET_EXPANSION) {
      if (cur->fn_id != entry.fn_id) continue;
      if (entry.expanded_stmts > cur->expanded_stmts) cur->expanded_stmts = entry.expanded_stmts;
    }
    return;
  }
  if (a->comptime_vet_count == a->comptime_vet_capacity) {
    size_t cap = a->comptime_vet_capacity ? a->comptime_vet_capacity * 2 : 32;
    DynAstComptimeVet *p = realloc(a->comptime_vets, cap * sizeof(*p));
    if (!p) { a->allocation_failed = true; return; }
    a->comptime_vets = p;
    a->comptime_vet_capacity = cap;
  }
  a->comptime_vets[a->comptime_vet_count++] = entry;
}
static void ast_enter_fn_scope(DynAstProgram *a, uint32_t fn_id) {
  if (fn_id < a->function_count && a->functions[fn_id].is_instance) {
    DynAstInstance inst = a->instances[a->functions[fn_id].instance];
    DynAstGeneric g = a->generics[inst.generic];
    memcpy(a->scope_names, g.type_names, sizeof(a->scope_names));
    memcpy(a->scope_types, inst.args, sizeof(a->scope_types));
    memcpy(a->scope_constraints, g.type_constraints, sizeof(a->scope_constraints));
    a->scope_count = g.type_param_count;
  } else {
    a->scope_count = 0;
  }
}
bool ast_lower_comptime_block(DynAstProgram *a, const DynSource *s, uint32_t fn_id,
                              uint32_t ref_idx, uint32_t loop_depth, bool from_unroll,
                              unsigned *errors, uint32_t *out_start, uint32_t *out_count) {
  *out_start = (uint32_t)a->child_count;
  *out_count = 0;
  if (ref_idx >= a->comptime_node_count) return false;
  CompactNode block = compact_node(a->comptime_nodes[ref_idx]);
  if (compact_null(block)) return true;
  size_t st_before = a->statement_count;
  ast_enter_fn_scope(a, fn_id);
  bool ok = ast_compact_block(block, s, a, errors, loop_depth, out_start, out_count);
  a->scope_count = 0;
  if (from_unroll) {
    for (size_t i = st_before; i < a->statement_count; ++i)
      a->statements[i].from_unroll = true;
  }
  return ok;
}
uint32_t ast_lower_comptime_if_branch(DynAstProgram *a, const DynSource *s, uint32_t fn_id,
                                      uint32_t ref_idx, bool take_then, uint32_t loop_depth,
                                      bool from_unroll, unsigned *errors,
                                      uint32_t *out_start, uint32_t *out_count) {
  *out_start = (uint32_t)a->child_count;
  *out_count = 0;
  if (ref_idx >= a->comptime_node_count) return 0;
  CompactNode if_node = compact_node(a->comptime_nodes[ref_idx]);
  if (compact_null(if_node)) return 0;
  size_t st_before = a->statement_count;
  ast_enter_fn_scope(a, fn_id);
  if (take_then) {
    CompactNode b = compact_child(if_node, 1);
    ast_compact_block(b, s, a, errors, loop_depth, out_start, out_count);
  } else if (compact_count(if_node) > 2) {
    CompactNode e = compact_child(if_node, 2), branch = compact_child(e, 0);
    if (compact_kind(branch) == SRC_BLOCK) {
      ast_compact_block(branch, s, a, errors, loop_depth, out_start, out_count);
    } else {
      uint32_t nested = compact_stmt(branch, s, a, errors, loop_depth);
      *out_start = (uint32_t)a->child_count;
      if (nested != UINT32_MAX && ast_reserve_child(a)) {
        a->children[a->child_count++] = nested;
        *out_count = 1;
      }
    }
  }
  a->scope_count = 0;
  if (from_unroll) {
    for (size_t i = st_before; i < a->statement_count; ++i)
      a->statements[i].from_unroll = true;
  }
  return (uint32_t)(a->statement_count - st_before);
}
DynType ast_compact_alias_type(DynAstCompactRef ref, const DynSource *s, DynAstProgram *a) {
  return ast_compact_type(compact_node(ref), s, a);
}
static bool span_eq_lit(DynSpan sp, const DynSource *s, const char *lit) {
  size_t n = strlen(lit);
  return sp.end_byte - sp.start_byte == n && !memcmp(s->text + sp.start_byte, lit, n);
}
static bool collect_alias_union_members(CompactNode n, const DynSource *s, DynAstProgram *a,
                                        DynType *out, uint32_t *count, bool *all_enums, unsigned depth) {
  if (depth > 32 || compact_null(n)) return false;
  while (compact_kind(n) == EXP_TYPE) n = compact_first(n);
  uint16_t k = compact_kind(n);
  if (k == EXP_UNION_TYPE) {
    for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c))
      if (!collect_alias_union_members(c, s, a, out, count, all_enums, depth + 1)) return false;
    return true;
  }
  if (k == EXP_NAME || k == EXP_FIELD || k == EXP_FIELD_TYPE) {
    uint32_t aid = ast_find_alias(a, compact_span(n), s);
    if (aid != UINT32_MAX) {
      DynType r = ast_resolve_alias(a, aid, s);
      if (a->aliases[aid].is_type_set) {
        *all_enums = false;
        uint32_t ss = a->aliases[aid].set_start, sc = a->aliases[aid].set_count;
        for (uint32_t i = 0; i < sc; ++i) {
          DynType mt = a->type_set_members[ss + i];
          bool dup = false;
          for (uint32_t j = 0; j < *count; ++j) if (out[j] == mt) { dup = true; break; }
          if (!dup) {
            if (*count >= 128) return false;
            out[(*count)++] = mt;
          }
        }
        return true;
      }
      if (r == DYN_TYPE_ERROR) return false;
    }
  }
  DynType mt = ast_compact_type(n, s, a);
  if (mt == DYN_TYPE_ERROR) return false;
  if (!dyn_type_is_enum(mt)) *all_enums = false;
  for (uint32_t j = 0; j < *count; ++j) if (out[j] == mt) return true;
  if (*count >= 128) return false;
  out[(*count)++] = mt;
  return true;
}
bool ast_compact_resolve_alias_set(DynAstProgram *a, uint32_t alias_id, const DynSource *s, bool *is_set) {
  *is_set = false;
  CompactNode n = compact_node(a->aliases[alias_id].compact_type);
  while (compact_kind(n) == EXP_TYPE) n = compact_first(n);
  uint16_t k = compact_kind(n);
  if (k == EXP_NAME || k == EXP_FIELD || k == EXP_FIELD_TYPE) {
    uint32_t aid = ast_find_alias(a, compact_span(n), s);
    if (aid != UINT32_MAX && aid != alias_id) {
      (void)ast_resolve_alias(a, aid, s);
      if (a->aliases[aid].is_type_set) {
        a->aliases[alias_id].set_start = a->aliases[aid].set_start;
        a->aliases[alias_id].set_count = a->aliases[aid].set_count;
        *is_set = true;
        return true;
      }
    }
    return true;
  }
  if (k != EXP_UNION_TYPE) return true;
  DynType members[128];
  uint32_t mcount = 0;
  bool all_enums = true;
  if (!collect_alias_union_members(n, s, a, members, &mcount, &all_enums, 0))
    return false;
  if (all_enums) return true; /* ordinary error union of enums */
  uint32_t start = (uint32_t)a->type_set_member_count;
  for (uint32_t i = 0; i < mcount; ++i)
    if (!ast_push_type_set_member(a, members[i])) return false;
  a->aliases[alias_id].set_start = start;
  a->aliases[alias_id].set_count = mcount;
  *is_set = true;
  return true;
}
static void collect_constraint_node(CompactNode n, const DynSource *s, DynAstProgram *a, unsigned *errors,
                                    uint16_t *kind_mask, DynType *types, uint32_t *tcount,
                                    DynType *metas, uint32_t *mcount, unsigned depth) {
  if (depth > 32 || compact_null(n)) return;
  uint16_t k = compact_kind(n);
  if (k == EXP_TYPE_CONSTRAINT || k == EXP_UNION_TYPE || k == EXP_CONSTRAINT_AND) {
    for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c))
      collect_constraint_node(c, s, a, errors, kind_mask, types, tcount, metas, mcount, depth + 1);
    return;
  }
  if (k == EXP_META) {
    for (CompactNode tn = compact_first(n); !compact_null(tn); tn = compact_next(tn)) {
      a->type_param_error = NULL;
      DynType mt = ast_compact_type(tn, s, a);
      if (mt == DYN_TYPE_ERROR) {
        if (errors) compact_diagnostic(tn, s, errors, a->type_param_error ? a->type_param_error : "unknown metadata type in generic constraint");
        continue;
      }
      bool dup = false;
      for (uint32_t i = 0; i < *mcount; ++i) if (metas[i] == mt) { dup = true; break; }
      if (!dup && *mcount < 16) metas[(*mcount)++] = mt;
    }
    return;
  }
  CompactNode inner = n;
  while (compact_kind(inner) == EXP_TYPE) inner = compact_first(inner);
  uint16_t ik = compact_kind(inner);
  if (ik == EXP_NAME) {
    DynSpan sp = compact_span(inner);
    if (span_eq_lit(sp, s, "struct")) { *kind_mask |= DYN_CONSTRAINT_STRUCT; return; }
    if (span_eq_lit(sp, s, "enum"))   { *kind_mask |= DYN_CONSTRAINT_ENUM; return; }
  }
  if (ik == EXP_NAME || ik == EXP_FIELD || ik == EXP_FIELD_TYPE) {
    uint32_t aid = ast_find_alias(a, compact_span(inner), s);
    if (aid != UINT32_MAX) {
      (void)ast_resolve_alias(a, aid, s);
      if (a->aliases[aid].is_type_set) {
        uint32_t ss = a->aliases[aid].set_start, sc = a->aliases[aid].set_count;
        for (uint32_t i = 0; i < sc; ++i) {
          DynType mt = a->type_set_members[ss + i];
          bool dup = false;
          for (uint32_t j = 0; j < *tcount; ++j) if (types[j] == mt) { dup = true; break; }
          if (!dup && *tcount < 128) types[(*tcount)++] = mt;
        }
        return;
      }
    }
  }
  a->type_param_error = NULL;
  DynType concrete = ast_compact_type(n, s, a);
  if (concrete == DYN_TYPE_ERROR) {
    if (errors) compact_diagnostic(n, s, errors, a->type_param_error ? a->type_param_error : "unknown type in generic constraint");
    return;
  }
  for (uint32_t j = 0; j < *tcount; ++j) if (types[j] == concrete) return;
  if (*tcount < 128) types[(*tcount)++] = concrete;
}
void ast_compact_type_constraint(CompactNode node, const DynSource *s, DynAstProgram *a,
                                 unsigned *errors, DynAstTypeConstraint *out) {
  memset(out, 0, sizeof(*out));
  out->span = compact_span(node);
  uint16_t mask = 0;
  DynType types[128];
  DynType metas[16];
  uint32_t tcount = 0, mcount = 0;
  collect_constraint_node(node, s, a, errors, &mask, types, &tcount, metas, &mcount, 0);
  out->kind_mask = mask;
  if (tcount) {
    out->type_start = (uint32_t)a->constraint_type_count;
    for (uint32_t i = 0; i < tcount; ++i)
      if (!ast_push_constraint_type(a, types[i])) break;
    out->type_count = (uint32_t)a->constraint_type_count - out->type_start;
  }
  if (mcount) {
    out->meta_start = (uint32_t)a->constraint_meta_count;
    for (uint32_t i = 0; i < mcount; ++i)
      if (!ast_push_constraint_meta(a, metas[i])) break;
    out->meta_count = (uint32_t)a->constraint_meta_count - out->meta_start;
  }
}
void ast_compact_meta_list(CompactNode node, const DynSource *s, DynAstProgram *a,
                           unsigned *errors, uint32_t *out_start, uint32_t *out_count) {
  *out_start = 0;
  *out_count = 0;
  if (compact_null(node)) return;
  DynAstMeta local[16];
  uint32_t cap = 16, count = 0;
  DynAstMeta *buf = local;
  for (CompactNode c = compact_first(node); !compact_null(c); c = compact_next(c)) {
    if (count == cap) {
      uint32_t ncap = cap * 2;
      DynAstMeta *nb = malloc(ncap * sizeof(*nb));
      if (!nb) { a->allocation_failed = true; break; }
      memcpy(nb, buf, count * sizeof(*nb));
      if (buf != local) free(buf);
      buf = nb;
      cap = ncap;
    }
    CompactNode u = compact_unwrap(c);
    uint16_t uk = compact_kind(u);
    DynExprId val = DYN_NO_EXPR;
    bool bare_tag = false;
    if (uk == EXP_NAME || uk == EXP_FIELD) {
      DynType maybe = ast_compact_type(u, s, a);
      if (dyn_type_is_struct(maybe)) {
        if (!ast_reserve_expr(a)) { a->allocation_failed = true; break; }
        uint32_t sid = maybe - DYN_TYPE_STRUCT_BASE;
        a->expressions[a->expression_count] = (DynAstExpr){
            .kind = DYN_EXPR_STRUCT, .type = maybe, .integer = sid,
            .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = compact_span(u)};
        val = (DynExprId)a->expression_count++;
        bare_tag = true;
      }
    }
    if (val == DYN_NO_EXPR)
      val = ast_compact_expr(c, s, a, errors);
    buf[count++] = (DynAstMeta){.span = compact_span(c), .type = DYN_TYPE_ERROR, .value = val, .bare_tag = bare_tag};
  }
  uint32_t start = (uint32_t)a->meta_count;
  for (uint32_t i = 0; i < count; ++i) {
    if (!ast_reserve_meta(a)) break;
    a->metas[a->meta_count++] = buf[i];
  }
  *out_start = start;
  *out_count = (uint32_t)a->meta_count - start;
  if (buf != local) free(buf);
}
struct DynCompactConstEntry {
  uint32_t decl_index;
  uint32_t hash;
  uint32_t next;
};
static uint32_t compact_name_hash(const char *p, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; ++i) {
    h ^= (uint8_t)p[i];
    h *= 16777619u;
  }
  return h;
}
void ast_compact_build_const_index(DynAstProgram *a, const DynSource *s) {
  free(a->compact_const_entries);
  free(a->compact_const_buckets);
  a->compact_const_entries = NULL;
  a->compact_const_buckets = NULL;
  a->compact_const_count = 0;
  a->compact_const_mask = 0;
  a->compact_const_indexed = false;
  size_t consts = 0;
  for (size_t i = 0; i < a->compact_declaration_count; ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    if (compact_kind(compact_first(wrapper)) == SRC_CONST) ++consts;
  }
  if (!consts) {
    a->compact_const_indexed = true;
    return;
  }
  size_t cap = 16;
  while (cap < consts * 2) cap *= 2;
  struct DynCompactConstEntry *entries = malloc(consts * sizeof(*entries));
  uint32_t *buckets = calloc(cap, sizeof(*buckets));
  if (!entries || !buckets) {
    free(entries);
    free(buckets);
    a->allocation_failed = true;
    return;
  }
  size_t mask = cap - 1;
  size_t used = 0;
  /* Iterate backwards so bucket chains visit declarations in source order. */
  for (size_t i = a->compact_declaration_count; i-- > 0;) {
    CompactNode wrapper = compact_declaration(a, i);
    if (compact_kind(compact_first(wrapper)) != SRC_CONST) continue;
    CompactNode name = wrapper;
    name.id = dyn_compact_name(wrapper.tree, wrapper.id);
    if (compact_null(name)) continue;
    DynSpan sp = compact_span(name);
    uint32_t h = compact_name_hash(s->text + sp.start_byte, sp.end_byte - sp.start_byte);
    size_t b = h & mask;
    entries[used] = (struct DynCompactConstEntry){(uint32_t)i, h, buckets[b]};
    buckets[b] = (uint32_t)(used + 1);
    ++used;
  }
  a->compact_const_entries = entries;
  a->compact_const_buckets = buckets;
  a->compact_const_count = used;
  a->compact_const_mask = mask;
  a->compact_const_indexed = true;
}
static bool compact_global_extent(CompactNode n, const DynSource *s, DynAstProgram *a, uint64_t *value, unsigned depth, unsigned *remaining) {
  if (a->compact_const_indexed) {
    if (!a->compact_const_buckets) return false;
    DynSpan use = compact_span(n);
    const char *un = s->text + use.start_byte;
    size_t ul = use.end_byte - use.start_byte;
    if (s->modules.count) {
      uint32_t use_mod;
      if (!dyn_source_resolve_name(s, use.start_byte, use.end_byte, &use_mod, &un, &ul))
        return false;
    }
    uint32_t h = compact_name_hash(un, ul);
    for (uint32_t idx = a->compact_const_buckets[h & a->compact_const_mask]; idx; idx = a->compact_const_entries[idx - 1].next) {
      if (!dyn_work_step(&s->context, 1)) return false;
      const struct DynCompactConstEntry *e = &a->compact_const_entries[idx - 1];
      if (e->hash != h) continue;
      CompactNode wrapper = compact_declaration(a, e->decl_index), name = wrapper;
      name.id = dyn_compact_name(wrapper.tree, wrapper.id);
      if (compact_null(name) || !dyn_module_name_equal(use, compact_span(name), s)) continue;
      CompactNode declaration = compact_first(wrapper);
      CompactNode v = compact_first(declaration);
      if (!ast_compact_integer_constant(declaration, s, a)) return false;
      return ast_compact_extent(compact_last(v), s, a, value, depth + 1, remaining);
    }
    return false;
  }
  for (size_t i = 0; i < a->compact_declaration_count; ++i) {
    if (!dyn_work_step(&s->context, 1)) return false;
    CompactNode wrapper = compact_declaration(a, i), name = wrapper;
    name.id = dyn_compact_name(wrapper.tree, wrapper.id);
    if (compact_null(name) || !dyn_module_name_equal(compact_span(n), compact_span(name), s)) continue;
    CompactNode declaration = compact_first(wrapper);
    CompactNode v = compact_kind(declaration) == SRC_CONST ? compact_first(declaration) : declaration;
    if (compact_kind(declaration) != SRC_CONST || !ast_compact_integer_constant(declaration, s, a)) return false;
    return ast_compact_extent(compact_last(v), s, a, value, depth + 1, remaining);
  }
  return false;
}
bool ast_compact_prepare_bodies(DynAstProgram *a, const DynSource *s) {
  if (!s->compact && !s->compact_parts) return true;
  size_t partitions = s->syntax_part_count ? s->syntax_part_count : 1;
  if (s->syntax_part_count && (!s->compact_parts || !s->map_count ||
      partitions < s->map_count || partitions > s->map_count + 1)) return true;
  a->compact_declarations = calloc(a->decl_count ? a->decl_count : 1, sizeof(*a->compact_declarations));
  if (!a->compact_declarations) { a->allocation_failed = true; return false; }
  a->compact_complete = true;
  for (size_t i = 0; i < partitions; ++i) {
    ExpSnapshot *snapshot = s->syntax_part_count ? s->compact_parts[i] : s->compact;
    const ExpSnapshotTree *tree = exp_snapshot_tree(snapshot);
    if (!tree) { a->compact_complete = false; continue; }
    size_t prelude = s->syntax_part_count ? partitions - s->map_count : 0;
    uint32_t offset = s->syntax_part_count && i >= prelude ? (uint32_t)s->maps[i - prelude].start : 0;
    CompactNode root = {tree, tree->root, offset, snapshot};
    for (CompactNode declaration = compact_first(root); !compact_null(declaration); declaration = compact_next(declaration)) {
      if (!dyn_work_step(&s->context, 1)) return false;
      if (!exp_snapshot_retain(snapshot)) { a->allocation_failed = true; return false; }
      a->compact_declarations[a->compact_declaration_count++].ref = compact_reference(declaration);
    }
  }
  ast_compact_build_const_index(a, s);
  if (a->allocation_failed) return false;
  return dyn_work_step(&s->context, 0);
}
