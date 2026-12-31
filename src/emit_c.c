#include "emit_c.h"
#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  FILE *out;
  const DynIrProgram *ir;
  uint32_t tmp_id;
  uint32_t current_fn;
  uint32_t defer_stack[128];
  uint32_t defer_depth;
  uint32_t loop_defer_base[64];
  uint32_t loop_ids[64];
  uint32_t loop_depth;
} CEmit;

static void c_indent(CEmit *c, unsigned depth) {
  for (unsigned i = 0; i < depth; ++i) fputs("  ", c->out);
}

static bool is_valid_c_ident(const char *s) {
  if (!s || !*s) return false;
  if (!(isalpha((unsigned char)s[0]) || s[0] == '_')) return false;
  for (size_t i = 1; s[i]; ++i)
    if (!(isalnum((unsigned char)s[i]) || s[i] == '_')) return false;
  return true;
}

static void emit_c_string_bytes(FILE *out, const unsigned char *data, size_t len) {
  fputc('"', out);
  for (size_t i = 0; i < len; ++i) {
    unsigned char ch = data[i];
    if (ch == '\\') fputs("\\\\", out);
    else if (ch == '"') fputs("\\\"", out);
    else if (ch == '\n') fputs("\\n", out);
    else if (ch == '\r') fputs("\\r", out);
    else if (ch == '\t') fputs("\\t", out);
    else if (ch >= 32 && ch < 127) fputc(ch, out);
    else fprintf(out, "\\x%02x\"\"", (unsigned)ch);
  }
  fputc('"', out);
}

static void emit_type_name(FILE *out, const DynIrProgram *ir, DynType t) {
  switch (t) {
  case DYN_TYPE_VOID: fputs("void", out); return;
  case DYN_TYPE_BOOL: fputs("bool", out); return;
  case DYN_TYPE_I8: fputs("int8_t", out); return;
  case DYN_TYPE_I16: fputs("int16_t", out); return;
  case DYN_TYPE_I32: fputs("int32_t", out); return;
  case DYN_TYPE_I64: fputs("int64_t", out); return;
  case DYN_TYPE_U8: fputs("uint8_t", out); return;
  case DYN_TYPE_U16: fputs("uint16_t", out); return;
  case DYN_TYPE_U32: fputs("uint32_t", out); return;
  case DYN_TYPE_U64: fputs("uint64_t", out); return;
  case DYN_TYPE_ISIZE: fputs("intptr_t", out); return;
  case DYN_TYPE_USIZE: fputs("uintptr_t", out); return;
  case DYN_TYPE_F32: fputs("float", out); return;
  case DYN_TYPE_F64: fputs("double", out); return;
  case DYN_TYPE_I128: fputs("dyn_i128", out); return;
  case DYN_TYPE_U128: fputs("dyn_u128", out); return;
  case DYN_TYPE_RAWPTR: fputs("void*", out); return;
  case DYN_TYPE_CSTR: fputs("const char*", out); return;
  case DYN_TYPE_STRING: fputs("dyn_str", out); return;
  case DYN_TYPE_ANY: fputs("dyn_any", out); return;
  case DYN_TYPE_REGION: fputs("dyn_region", out); return;
  case DYN_TYPE_U8X16: fputs("dyn_u8x16", out); return;
  case DYN_TYPE_I8X16: fputs("dyn_i8x16", out); return;
  case DYN_TYPE_U16X8: fputs("dyn_u16x8", out); return;
  case DYN_TYPE_I16X8: fputs("dyn_i16x8", out); return;
  case DYN_TYPE_U32X4: fputs("dyn_u32x4", out); return;
  case DYN_TYPE_I32X4: fputs("dyn_i32x4", out); return;
  case DYN_TYPE_U64X2: fputs("dyn_u64x2", out); return;
  case DYN_TYPE_I64X2: fputs("dyn_i64x2", out); return;
  case DYN_TYPE_F32X4: fputs("dyn_f32x4", out); return;
  case DYN_TYPE_F64X2: fputs("dyn_f64x2", out); return;
  default: break;
  }
  if (dyn_type_is_struct(t)) {
    fprintf(out, "dyn_st_%u", (unsigned)(t - DYN_TYPE_STRUCT_BASE));
  } else if (dyn_type_is_enum(t)) {
    fprintf(out, "dyn_en_%u", (unsigned)(t - DYN_TYPE_ENUM_BASE));
  } else if (dyn_type_is_pointer(t)) {
    const DynIrPointer *p = &ir->pointers[t - DYN_TYPE_POINTER_BASE];
    if (dyn_type_is_function(p->pointee)) {
      fprintf(out, "dyn_fn_%u", (unsigned)(p->pointee - DYN_TYPE_FN_BASE));
    } else {
      if (p->is_const) fputs("const ", out);
      emit_type_name(out, ir, p->pointee);
      fputc('*', out);
    }
  } else if (dyn_type_is_array(t)) {
    fprintf(out, "dyn_arr_%u", (unsigned)(t - DYN_TYPE_ARRAY_BASE));
  } else if (dyn_type_is_slice(t)) {
    fprintf(out, "dyn_sl_%u", (unsigned)(t - DYN_TYPE_SLICE_BASE));
  } else if (dyn_type_is_function(t)) {
    fprintf(out, "dyn_fn_%u", (unsigned)(t - DYN_TYPE_FN_BASE));
  } else {
    fputs("int", out);
  }
}

static void emit_fn_symbol(FILE *out, const DynIrProgram *ir, uint32_t fi) {
  const DynIrFunction *f = &ir->functions[fi];
  if ((f->foreign || f->exported) && f->link_name && is_valid_c_ident(f->link_name))
    fputs(f->link_name, out);
  else
    fprintf(out, "dyn_f_%u", fi);
}

static void emit_global_symbol(FILE *out, const DynIrProgram *ir, uint32_t gi) {
  const DynIrGlobal *g = &ir->globals[gi];
  if (g->foreign && g->link_name && is_valid_c_ident(g->link_name))
    fputs(g->link_name, out);
  else
    fprintf(out, "dyn_g_%u", gi);
}

/* Topological emission of aggregate/array/slice/enum definitions. */
static void emit_type_def_recursive(FILE *out, const DynIrProgram *ir, DynType t,
                                    uint8_t *st_state, uint8_t *en_state,
                                    uint8_t *arr_state, uint8_t *sl_state) {
  if (dyn_type_is_struct(t)) {
    uint32_t id = t - DYN_TYPE_STRUCT_BASE;
    if (id >= ir->struct_count || st_state[id] != 0) return;
    st_state[id] = 1;
    const DynIrStruct *st = &ir->structs[id];
    for (uint32_t i = 0; i < st->field_count; ++i)
      emit_type_def_recursive(out, ir, ir->fields[st->field_start + i].type, st_state, en_state, arr_state, sl_state);
    if (st->packed) fputs("#if defined(__GNUC__) || defined(__clang__)\n__attribute__((packed))\n#endif\n", out);
    fprintf(out, "%s dyn_st_%u_s {\n", st->is_union ? "union" : "struct", id);
    if (st->field_count == 0) {
      fputs("  uint8_t _empty;\n", out);
    } else {
      for (uint32_t i = 0; i < st->field_count; ++i) {
        fputs("  ", out);
        emit_type_name(out, ir, ir->fields[st->field_start + i].type);
        fprintf(out, " f_%u;\n", i);
      }
    }
    fputs("};\n", out);
    st_state[id] = 2;
  } else if (dyn_type_is_enum(t)) {
    uint32_t id = t - DYN_TYPE_ENUM_BASE;
    if (id >= ir->enum_count || en_state[id] != 0) return;
    en_state[id] = 1;
    const DynIrEnum *en = &ir->enums[id];
    if (en->has_payload) {
      for (uint32_t i = 0; i < en->variant_count; ++i) {
        DynType pt = ir->variants[en->variant_start + i].payload_type;
        if (pt != DYN_TYPE_VOID)
          emit_type_def_recursive(out, ir, pt, st_state, en_state, arr_state, sl_state);
      }
      fprintf(out, "struct dyn_en_%u_s {\n  ", id);
      emit_type_name(out, ir, en->tag_type);
      fputs(" tag;\n  union {\n    uint8_t _empty;\n", out);
      for (uint32_t i = 0; i < en->variant_count; ++i) {
        DynType pt = ir->variants[en->variant_start + i].payload_type;
        if (pt == DYN_TYPE_VOID) continue;
        fputs("    ", out);
        emit_type_name(out, ir, pt);
        fprintf(out, " v_%u;\n", i);
      }
      fputs("  } u;\n};\n", out);
    }
    en_state[id] = 2;
  } else if (dyn_type_is_array(t)) {
    uint32_t id = t - DYN_TYPE_ARRAY_BASE;
    if (id >= ir->array_count || arr_state[id] != 0) return;
    arr_state[id] = 1;
    const DynIrArray *ar = &ir->arrays[id];
    emit_type_def_recursive(out, ir, ar->element, st_state, en_state, arr_state, sl_state);
    fprintf(out, "struct dyn_arr_%u_s { ", id);
    emit_type_name(out, ir, ar->element);
    fprintf(out, " v[%" PRIu64 "]; };\n", ar->length ? ar->length : 1);
    arr_state[id] = 2;
  } else if (dyn_type_is_slice(t)) {
    uint32_t id = t - DYN_TYPE_SLICE_BASE;
    if (id >= ir->slice_count || sl_state[id] != 0) return;
    sl_state[id] = 1;
    const DynIrSlice *sl = &ir->slices[id];
    fprintf(out, "struct dyn_sl_%u_s { ", id);
    if (sl->is_const) fputs("const ", out);
    emit_type_name(out, ir, sl->element);
    fputs("* ptr; uintptr_t len; };\n", out);
    sl_state[id] = 2;
  }
}

static const char *c_binop(DynOperator op) {
  switch (op) {
  case DYN_OP_ADD: return "+";
  case DYN_OP_SUB: return "-";
  case DYN_OP_MUL: return "*";
  case DYN_OP_DIV: return "/";
  case DYN_OP_REM: return "%";
  case DYN_OP_EQ: return "==";
  case DYN_OP_NE: return "!=";
  case DYN_OP_LT: return "<";
  case DYN_OP_LE: return "<=";
  case DYN_OP_GT: return ">";
  case DYN_OP_GE: return ">=";
  case DYN_OP_LOGICAL_AND: return "&&";
  case DYN_OP_LOGICAL_OR: return "||";
  case DYN_OP_BIT_AND: return "&";
  case DYN_OP_BIT_OR: return "|";
  case DYN_OP_BIT_XOR: return "^";
  case DYN_OP_SHL: return "<<";
  case DYN_OP_SHR: return ">>";
  default: return "+";
  }
}

static void emit_expr(CEmit *c, DynExprId id, bool is_static);

static void emit_zero_value(FILE *out, const DynIrProgram *ir, DynType t) {
  if (t == DYN_TYPE_BOOL) { fputs("false", out); return; }
  if (t >= DYN_TYPE_I8 && t <= DYN_TYPE_F64) { fputs("0", out); return; }
  if (t == DYN_TYPE_RAWPTR || t == DYN_TYPE_CSTR || dyn_type_is_pointer(t) || dyn_type_is_function(t)) {
    fputs("NULL", out);
    return;
  }
  fputc('(', out);
  emit_type_name(out, ir, t);
  fputs("){0}", out);
}

static void emit_expr(CEmit *c, DynExprId id, bool is_static) {
  const DynIrProgram *ir = c->ir;
  FILE *out = c->out;
  if (id == DYN_NO_EXPR || id >= ir->expression_count) {
    fputs("0", out);
    return;
  }
  const DynIrExpr *e = &ir->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_INT:
    if (e->type == DYN_TYPE_I64 || e->type == DYN_TYPE_ISIZE)
      fprintf(out, "((int64_t)UINT64_C(%" PRIu64 "))", e->integer);
    else if (e->type == DYN_TYPE_U64 || e->type == DYN_TYPE_USIZE)
      fprintf(out, "UINT64_C(%" PRIu64 ")", e->integer);
    else {
      fputc('(', out);
      emit_type_name(out, ir, e->type);
      fprintf(out, ")UINT64_C(%" PRIu64 ")", e->integer);
    }
    break;
  case DYN_EXPR_INT128:
    if (e->integer < ir->int128_count) {
      DynU128 v = ir->int128s[e->integer];
      fprintf(out, "((dyn_u128)UINT64_C(%" PRIu64 ") << 64 | (dyn_u128)UINT64_C(%" PRIu64 "))", v.hi, v.lo);
    } else fputs("0", out);
    break;
  case DYN_EXPR_FLOAT:
    if (isnan(e->floating)) fputs("(0.0/0.0)", out);
    else if (isinf(e->floating)) fputs(e->floating < 0 ? "(-1.0/0.0)" : "(1.0/0.0)", out);
    else if (e->type == DYN_TYPE_F32) fprintf(out, "((float)%.17g)", e->floating);
    else fprintf(out, "(%.17g)", e->floating);
    break;
  case DYN_EXPR_BOOL:
    fputs(e->boolean ? "true" : "false", out);
    break;
  case DYN_EXPR_CHAR:
    fprintf(out, "((uint32_t)%" PRIu64 "u)", e->integer);
    break;
  case DYN_EXPR_NIL:
    emit_zero_value(out, ir, e->type);
    break;
  case DYN_EXPR_STRING:
    if (e->integer < ir->string_count) {
      const DynIrString *str = &ir->strings[e->integer];
      if (e->type == DYN_TYPE_CSTR) {
        emit_c_string_bytes(out, str->data, str->length);
      } else {
        if (!is_static) { fputc('(', out); emit_type_name(out, ir, e->type); fputc(')', out); }
        fputs("{(const uint8_t*)", out);
        emit_c_string_bytes(out, str->data, str->length);
        fprintf(out, ", %zuu}", str->length);
      }
    } else emit_zero_value(out, ir, e->type);
    break;
  case DYN_EXPR_NAME:
    fprintf(out, "l_%u", (unsigned)e->integer);
    break;
  case DYN_EXPR_GLOBAL:
    emit_global_symbol(out, ir, (uint32_t)e->integer);
    break;
  case DYN_EXPR_FUNCTION:
    emit_fn_symbol(out, ir, (uint32_t)e->integer);
    break;
  case DYN_EXPR_UNARY:
    if (e->op == DYN_OP_ADDRESS) {
      fputs("(&(", out); emit_expr(c, e->left, is_static); fputs("))", out);
    } else if (e->op == DYN_OP_DEREF) {
      fputs("(*(", out); emit_expr(c, e->left, is_static); fputs("))", out);
    } else if (e->op == DYN_OP_NEG) {
      if (dyn_type_is_simd(e->type)) {
        unsigned lanes = dyn_simd_lanes(e->type);
        fputc('(', out); emit_type_name(out, ir, e->type); fputs("){{", out);
        for (unsigned i = 0; i < lanes; ++i) {
          if (i) fputs(", ", out);
          fputs("-((", out); emit_expr(c, e->left, is_static); fprintf(out, ").v[%u])", i);
        }
        fputs("}}", out);
      } else {
        fputs("(-(", out); emit_expr(c, e->left, is_static); fputs("))", out);
      }
    } else if (e->op == DYN_OP_NOT) {
      fputs("(!(", out); emit_expr(c, e->left, is_static); fputs("))", out);
    } else if (e->op == DYN_OP_BIT_NOT) {
      if (dyn_type_is_simd(e->type)) {
        unsigned lanes = dyn_simd_lanes(e->type);
        fputc('(', out); emit_type_name(out, ir, e->type); fputs("){{", out);
        for (unsigned i = 0; i < lanes; ++i) {
          if (i) fputs(", ", out);
          fputs("~((", out); emit_expr(c, e->left, is_static); fprintf(out, ").v[%u])", i);
        }
        fputs("}}", out);
      } else {
        fputs("(~(", out); emit_expr(c, e->left, is_static); fputs("))", out);
      }
    }
    break;
  case DYN_EXPR_BINARY:
    if (e->left < ir->expression_count && dyn_type_is_simd(ir->expressions[e->left].type)) {
      DynType vt = ir->expressions[e->left].type;
      unsigned lanes = dyn_simd_lanes(vt);
      if (e->op == DYN_OP_EQ || e->op == DYN_OP_NE) {
        fputs("(", out);
        if (e->op == DYN_OP_NE) fputc('!', out);
        fputc('(', out);
        for (unsigned i = 0; i < lanes; ++i) {
          if (i) fputs(" && ", out);
          fputs("((", out); emit_expr(c, e->left, is_static); fprintf(out, ").v[%u] == (", i);
          emit_expr(c, e->right, is_static); fprintf(out, ").v[%u])", i);
        }
        fputs("))", out);
      } else if (e->op == DYN_OP_SHL || e->op == DYN_OP_SHR) {
        fputc('(', out); emit_type_name(out, ir, vt); fputs("){{", out);
        for (unsigned i = 0; i < lanes; ++i) {
          if (i) fputs(", ", out);
          fputs("((", out); emit_expr(c, e->left, is_static); fprintf(out, ").v[%u] %s (", i, c_binop((DynOperator)e->op));
          emit_expr(c, e->right, is_static); fputs("))", out);
        }
        fputs("}}", out);
      } else {
        fputc('(', out); emit_type_name(out, ir, vt); fputs("){{", out);
        for (unsigned i = 0; i < lanes; ++i) {
          if (i) fputs(", ", out);
          fputs("((", out); emit_expr(c, e->left, is_static); fprintf(out, ").v[%u] %s (", i, c_binop((DynOperator)e->op));
          emit_expr(c, e->right, is_static); fprintf(out, ").v[%u])", i);
        }
        fputs("}}", out);
      }
    } else if ((e->op == DYN_OP_EQ || e->op == DYN_OP_NE) &&
               e->left < ir->expression_count && ir->expressions[e->left].type == DYN_TYPE_STRING) {
      fputs(e->op == DYN_OP_NE ? "(!dyn_str_eq(" : "dyn_str_eq(", out);
      emit_expr(c, e->left, is_static); fputs(", ", out); emit_expr(c, e->right, is_static);
      fputs(e->op == DYN_OP_NE ? "))" : ")", out);
    } else {
      fputs("((", out);
      emit_expr(c, e->left, is_static);
      fprintf(out, ") %s (", c_binop((DynOperator)e->op));
      emit_expr(c, e->right, is_static);
      fputs("))", out);
    }
    break;
  case DYN_EXPR_CONVERT:
  case DYN_EXPR_CAST:
    if (e->left < ir->expression_count && ir->expressions[e->left].type == e->type) {
      emit_expr(c, e->left, is_static);
    } else if (e->type == DYN_TYPE_STRING && e->left < ir->expression_count &&
               dyn_type_is_slice(ir->expressions[e->left].type)) {
      fputs("((dyn_str){(const uint8_t*)(", out); emit_expr(c, e->left, is_static);
      fputs(").ptr, (", out); emit_expr(c, e->left, is_static); fputs(").len})", out);
    } else if (dyn_type_is_slice(e->type) && e->left < ir->expression_count &&
               ir->expressions[e->left].type == DYN_TYPE_STRING) {
      fputc('(', out); emit_type_name(out, ir, e->type); fputs("){(const uint8_t*)(", out);
      emit_expr(c, e->left, is_static); fputs(").ptr, (", out); emit_expr(c, e->left, is_static); fputs(").len}", out);
    } else {
      fputs("((", out);
      emit_type_name(out, ir, e->type);
      fputs(")(", out);
      emit_expr(c, e->left, is_static);
      fputs("))", out);
    }
    break;
  case DYN_EXPR_BITCAST: {
    fputs("({ ", out);
    emit_type_name(out, ir, ir->expressions[e->left].type);
    fputs(" _bc_s = (", out); emit_expr(c, e->left, false); fputs("); ", out);
    emit_type_name(out, ir, e->type);
    fputs(" _bc_d; memcpy(&_bc_d, &_bc_s, sizeof(_bc_d)); _bc_d; })", out);
    break;
  }
  case DYN_EXPR_STRUCT:
    if (!is_static) { fputc('(', out); emit_type_name(out, ir, e->type); fputc(')', out); }
    fputc('{', out);
    if (e->item_count == 0) {
      fputc('0', out);
    } else {
      for (uint32_t i = 0; i < e->item_count; ++i) {
        if (i) fputs(", ", out);
        DynIrItem it = ir->items[e->item_start + i];
        fprintf(out, ".f_%u = ", it.field_index);
        emit_expr(c, it.expression, is_static);
      }
    }
    fputc('}', out);
    break;
  case DYN_EXPR_ARRAY:
    if (!is_static) { fputc('(', out); emit_type_name(out, ir, e->type); fputc(')', out); }
    fputs("{{", out);
    if (e->item_count == 0) fputc('0', out);
    for (uint32_t i = 0; i < e->item_count; ++i) {
      if (i) fputs(", ", out);
      emit_expr(c, ir->items[e->item_start + i].expression, is_static);
    }
    fputs("}}", out);
    break;
  case DYN_EXPR_FIELD: {
    DynType bt = e->left < ir->expression_count ? ir->expressions[e->left].type : DYN_TYPE_ERROR;
    if (bt == DYN_TYPE_STRING || dyn_type_is_slice(bt)) {
      fputc('(', out); emit_expr(c, e->left, is_static); fputs(").len", out);
    } else if (dyn_type_is_pointer(bt)) {
      fputc('(', out); emit_expr(c, e->left, is_static); fprintf(out, ")->f_%u", (unsigned)e->integer);
    } else {
      fputc('(', out); emit_expr(c, e->left, is_static); fprintf(out, ").f_%u", (unsigned)e->integer);
    }
    break;
  }
  case DYN_EXPR_INDEX: {
    DynType bt = e->left < ir->expression_count ? ir->expressions[e->left].type : DYN_TYPE_ERROR;
    if (dyn_type_is_pointer(bt)) {
      DynType pt = ir->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
      if (dyn_type_is_array(pt) || dyn_type_is_simd(pt)) {
        fputc('(', out); emit_expr(c, e->left, is_static); fputs(")->v[", out);
        emit_expr(c, e->right, is_static); fputc(']', out);
      } else {
        fputc('(', out); emit_expr(c, e->left, is_static); fputs(")[", out);
        emit_expr(c, e->right, is_static); fputc(']', out);
      }
    } else if (dyn_type_is_array(bt) || dyn_type_is_simd(bt)) {
      fputc('(', out); emit_expr(c, e->left, is_static); fputs(").v[", out);
      emit_expr(c, e->right, is_static); fputc(']', out);
    } else {
      fputc('(', out); emit_expr(c, e->left, is_static); fputs(").ptr[", out);
      emit_expr(c, e->right, is_static); fputc(']', out);
    }
    break;
  }
  case DYN_EXPR_LEN: {
    DynType bt = e->left < ir->expression_count ? ir->expressions[e->left].type : DYN_TYPE_ERROR;
    if (dyn_type_is_array(bt))
      fprintf(out, "UINT64_C(%" PRIu64 ")", ir->arrays[bt - DYN_TYPE_ARRAY_BASE].length);
    else if (dyn_type_is_simd(bt))
      fprintf(out, "UINT64_C(%u)", dyn_simd_lanes(bt));
    else {
      fputc('(', out); emit_expr(c, e->left, is_static); fputs(").len", out);
    }
    break;
  }
  case DYN_EXPR_SLICE: {
    DynType bt = e->left < ir->expression_count ? ir->expressions[e->left].type : DYN_TYPE_ERROR;
    if (!is_static) { fputc('(', out); emit_type_name(out, ir, e->type); fputc(')', out); }
    fputc('{', out);
    if (e->boolean) {
      /* #slice(ptr, count) */
      emit_expr(c, e->left, is_static);
      fputs(", ", out);
      emit_expr(c, (DynExprId)e->integer, is_static);
    } else if (dyn_type_is_array(bt)) {
      uint64_t alen = ir->arrays[bt - DYN_TYPE_ARRAY_BASE].length;
      fputs("(", out); emit_expr(c, e->left, is_static); fputs(").v + (", out);
      if (e->right != DYN_NO_EXPR) emit_expr(c, e->right, is_static); else fputc('0', out);
      fputs("), (", out);
      if ((DynExprId)e->integer != DYN_NO_EXPR) emit_expr(c, (DynExprId)e->integer, is_static);
      else fprintf(out, "UINT64_C(%" PRIu64 ")", alen);
      fputs(") - (", out);
      if (e->right != DYN_NO_EXPR) emit_expr(c, e->right, is_static); else fputc('0', out);
      fputc(')', out);
    } else {
      fputs("(", out); emit_expr(c, e->left, is_static); fputs(").ptr + (", out);
      if (e->right != DYN_NO_EXPR) emit_expr(c, e->right, is_static); else fputc('0', out);
      fputs("), (", out);
      if ((DynExprId)e->integer != DYN_NO_EXPR) emit_expr(c, (DynExprId)e->integer, is_static);
      else { fputc('(', out); emit_expr(c, e->left, is_static); fputs(").len", out); }
      fputs(") - (", out);
      if (e->right != DYN_NO_EXPR) emit_expr(c, e->right, is_static); else fputc('0', out);
      fputc(')', out);
    }
    fputc('}', out);
    break;
  }
  case DYN_EXPR_ENUM: {
    const DynIrEnum *en = &ir->enums[e->type - DYN_TYPE_ENUM_BASE];
    uint32_t vi = (uint32_t)e->integer - en->variant_start;
    uint64_t tag = ir->variants[e->integer].tag;
    if (!en->has_payload) {
      fputc('(', out); emit_type_name(out, ir, e->type); fprintf(out, ")UINT64_C(%" PRIu64 ")", tag);
    } else {
      if (!is_static) { fputc('(', out); emit_type_name(out, ir, e->type); fputc(')', out); }
      fprintf(out, "{.tag = UINT64_C(%" PRIu64 ")", tag);
      if (e->left != DYN_NO_EXPR) {
        fprintf(out, ", .u = {.v_%u = ", vi);
        emit_expr(c, e->left, is_static);
        fputc('}', out);
      }
      fputc('}', out);
    }
    break;
  }
  case DYN_EXPR_CALL: {
    uint32_t fi = (uint32_t)e->integer;
    emit_fn_symbol(out, ir, fi);
    fputc('(', out);
    for (uint32_t i = 0; i < e->item_count; ++i) {
      if (i) fputs(", ", out);
      emit_expr(c, ir->items[e->item_start + i].expression, false);
    }
    fputc(')', out);
    break;
  }
  case DYN_EXPR_INDIRECT_CALL:
    fputc('(', out);
    emit_expr(c, e->left, false);
    fputs(")(", out);
    for (uint32_t i = 0; i < e->item_count; ++i) {
      if (i) fputs(", ", out);
      emit_expr(c, ir->items[e->item_start + i].expression, false);
    }
    fputc(')', out);
    break;
  default:
    emit_zero_value(out, ir, e->type);
    break;
  }
}

static void emit_stmt(CEmit *c, uint32_t sid, unsigned depth);

static void emit_defers_down_to(CEmit *c, uint32_t target_depth, unsigned indent) {
  for (uint32_t d = c->defer_depth; d > target_depth; --d) {
    const DynIrStmt *ds = &c->ir->statements[c->defer_stack[d - 1]];
    for (uint32_t i = 0; i < ds->body_count; ++i)
      emit_stmt(c, c->ir->children[ds->body_start + i], indent);
  }
}

static void emit_block(CEmit *c, uint32_t start, uint32_t count, unsigned depth) {
  uint32_t base_defers = c->defer_depth;
  for (uint32_t i = 0; i < count; ++i)
    emit_stmt(c, c->ir->children[start + i], depth);
  emit_defers_down_to(c, base_defers, depth);
  c->defer_depth = base_defers;
}

static void emit_stmt(CEmit *c, uint32_t sid, unsigned depth) {
  const DynIrProgram *ir = c->ir;
  FILE *out = c->out;
  if (sid >= ir->statement_count) return;
  const DynIrStmt *st = &ir->statements[sid];
  switch (st->kind) {
  case DYN_STMT_LOCAL: {
    c_indent(c, depth);
    DynType lt = ir->locals[st->local_id].type;
    emit_type_name(out, ir, lt);
    fprintf(out, " l_%u = ", st->local_id);
    if (st->expression != DYN_NO_EXPR) emit_expr(c, st->expression, false);
    else emit_zero_value(out, ir, lt);
    fputs(";\n", out);
    break;
  }
  case DYN_STMT_ASSIGN:
    c_indent(c, depth);
    if (st->target == DYN_NO_EXPR && st->local_id == UINT32_MAX) {
      fputs("(void)(", out);
      emit_expr(c, st->expression, false);
      fputs(");\n", out);
      break;
    }
    if (st->target == DYN_NO_EXPR) fprintf(out, "l_%u", st->local_id);
    else emit_expr(c, st->target, false);
    if (st->assignment_op == DYN_OP_NONE) {
      fputs(" = ", out);
      emit_expr(c, st->expression, false);
    } else {
      fprintf(out, " %s= ", c_binop((DynOperator)st->assignment_op));
      emit_expr(c, st->expression, false);
    }
    fputs(";\n", out);
    break;
  case DYN_STMT_RETURN: {
    DynType rt = ir->functions[c->current_fn].return_type;
    if (c->defer_depth > 0 && st->expression != DYN_NO_EXPR && rt != DYN_TYPE_VOID) {
      uint32_t tid = c->tmp_id++;
      c_indent(c, depth);
      emit_type_name(out, ir, rt);
      fprintf(out, " _ret_%u = ", tid);
      emit_expr(c, st->expression, false);
      fputs(";\n", out);
      emit_defers_down_to(c, 0, depth);
      c_indent(c, depth);
      fprintf(out, "return _ret_%u;\n", tid);
    } else {
      emit_defers_down_to(c, 0, depth);
      c_indent(c, depth);
      if (st->expression != DYN_NO_EXPR && rt != DYN_TYPE_VOID) {
        fputs("return ", out);
        emit_expr(c, st->expression, false);
        fputs(";\n", out);
      } else {
        fputs("return;\n", out);
      }
    }
    break;
  }
  case DYN_STMT_EXPR:
    if (st->expression != DYN_NO_EXPR) {
      c_indent(c, depth);
      emit_expr(c, st->expression, false);
      fputs(";\n", out);
    }
    break;
  case DYN_STMT_IF:
    c_indent(c, depth);
    fputs("if (", out);
    emit_expr(c, st->expression, false);
    fputs(") {\n", out);
    emit_block(c, st->body_start, st->body_count, depth + 1);
    c_indent(c, depth);
    if (st->else_count > 0) {
      fputs("} else {\n", out);
      emit_block(c, st->else_start, st->else_count, depth + 1);
      c_indent(c, depth);
    }
    fputs("}\n", out);
    break;
  case DYN_STMT_FOR: {
    uint32_t ldepth = c->loop_depth;
    if (ldepth < 64) {
      c->loop_defer_base[ldepth] = c->defer_depth;
      c->loop_ids[ldepth] = st->loop_id;
      c->loop_depth++;
    }
    if (st->for_range) {
      uint32_t tid = c->tmp_id++;
      DynType lt = ir->locals[st->local_id].type;
      c_indent(c, depth);
      fputs("{\n", out);
      c_indent(c, depth + 1);
      emit_type_name(out, ir, lt);
      fprintf(out, " _end_%u = ", tid);
      emit_expr(c, st->expression, false);
      fputs(";\n", out);
      c_indent(c, depth + 1);
      fputs("for (", out);
      emit_type_name(out, ir, lt);
      fprintf(out, " l_%u = ", st->local_id);
      emit_expr(c, st->target, false);
      fprintf(out, "; l_%u %s _end_%u; ++l_%u) {\n",
              st->local_id, st->for_inclusive ? "<=" : "<", tid, st->local_id);
      emit_block(c, st->body_start, st->body_count, depth + 2);
      c_indent(c, depth + 1);
      fprintf(out, "dyn_cont_%u: ;\n", st->loop_id);
      c_indent(c, depth + 1);
      fputs("}\n", out);
      c_indent(c, depth);
      fprintf(out, "dyn_brk_%u: ;\n", st->loop_id);
      c_indent(c, depth);
      fputs("}\n", out);
    } else if (st->target != DYN_NO_EXPR) {
      /* Collection for-in loop */
      uint32_t tid = c->tmp_id++;
      DynType ct = ir->expressions[st->target].type;
      c_indent(c, depth);
      fputs("{\n", out);
      c_indent(c, depth + 1);
      emit_type_name(out, ir, ct);
      fprintf(out, " _col_%u = ", tid);
      emit_expr(c, st->target, false);
      fputs(";\n", out);
      c_indent(c, depth + 1);
      fprintf(out, "uintptr_t _n_%u = ", tid);
      if (dyn_type_is_array(ct)) fprintf(out, "UINT64_C(%" PRIu64 ")", ir->arrays[ct - DYN_TYPE_ARRAY_BASE].length);
      else fprintf(out, "_col_%u.len", tid);
      fputs(";\n", out);
      c_indent(c, depth + 1);
      fprintf(out, "for (uintptr_t _i_%u = 0; _i_%u < _n_%u; ++_i_%u) {\n", tid, tid, tid, tid);
      c_indent(c, depth + 2);
      emit_type_name(out, ir, ir->locals[st->local_id].type);
      fprintf(out, " l_%u = ", st->local_id);
      if (st->for_pointer) fputc('&', out);
      if (dyn_type_is_array(ct)) fprintf(out, "_col_%u.v[_i_%u];\n", tid, tid);
      else fprintf(out, "_col_%u.ptr[_i_%u];\n", tid, tid);
      if (st->for_index) {
        c_indent(c, depth + 2);
        fprintf(out, "uintptr_t l_%u = _i_%u;\n", st->local_id + 1, tid);
      }
      emit_block(c, st->body_start, st->body_count, depth + 2);
      c_indent(c, depth + 1);
      fprintf(out, "dyn_cont_%u: ;\n", st->loop_id);
      c_indent(c, depth + 1);
      fputs("}\n", out);
      c_indent(c, depth);
      fprintf(out, "dyn_brk_%u: ;\n", st->loop_id);
      c_indent(c, depth);
      fputs("}\n", out);
    } else {
      c_indent(c, depth);
      fputs("while (", out);
      if (st->expression != DYN_NO_EXPR) emit_expr(c, st->expression, false);
      else fputs("true", out);
      fputs(") {\n", out);
      emit_block(c, st->body_start, st->body_count, depth + 1);
      c_indent(c, depth);
      fprintf(out, "dyn_cont_%u: ;\n", st->loop_id);
      c_indent(c, depth);
      fputs("}\n", out);
      c_indent(c, depth);
      fprintf(out, "dyn_brk_%u: ;\n", st->loop_id);
    }
    if (ldepth < 64) c->loop_depth = ldepth;
    break;
  }
  case DYN_STMT_BREAK:
  case DYN_STMT_CONTINUE: {
    uint32_t target = st->target_loop_id;
    uint32_t dbase = c->defer_depth;
    for (uint32_t k = c->loop_depth; k > 0; --k) {
      if (c->loop_ids[k - 1] == target || target == UINT32_MAX) {
        target = c->loop_ids[k - 1];
        dbase = c->loop_defer_base[k - 1];
        break;
      }
    }
    emit_defers_down_to(c, dbase, depth);
    c_indent(c, depth);
    fprintf(out, "goto %s_%u;\n", st->kind == DYN_STMT_BREAK ? "dyn_brk" : "dyn_cont", target);
    break;
  }
  case DYN_STMT_CASE: {
    uint32_t tid = c->tmp_id++;
    DynType st_t = ir->expressions[st->expression].type;
    bool is_payload_enum = dyn_type_is_enum(st_t) && ir->enums[st_t - DYN_TYPE_ENUM_BASE].has_payload;
    c_indent(c, depth);
    fputs("{\n", out);
    c_indent(c, depth + 1);
    emit_type_name(out, ir, st_t);
    fprintf(out, " _cs_%u = ", tid);
    emit_expr(c, st->expression, false);
    fputs(";\n", out);
    bool first_arm = true;
    for (uint32_t a = 0; a < st->case_arm_count; ++a) {
      const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + a];
      c_indent(c, depth + 1);
      if (arm->wildcard) {
        fputs(first_arm ? "if (true) {\n" : "else {\n", out);
      } else {
        fputs(first_arm ? "if (" : "else if (", out);
        for (uint32_t p = 0; p < arm->pattern_count; ++p) {
          if (p) fputs(" || ", out);
          const DynIrPattern *pat = &ir->patterns[arm->pattern_start + p];
          if (pat->is_enum && pat->variant < ir->variant_count) {
            uint64_t tag = ir->variants[pat->variant].tag;
            if (is_payload_enum)
              fprintf(out, "(_cs_%u.tag == UINT64_C(%" PRIu64 "))", tid, tag);
            else
              fprintf(out, "((uint64_t)_cs_%u == UINT64_C(%" PRIu64 "))", tid, tag);
          } else if (is_payload_enum) {
            fprintf(out, "(_cs_%u.tag == UINT64_C(%" PRIu64 "))", tid, pat->first);
          } else if (pat->is_signed) {
            fprintf(out, "((int64_t)_cs_%u >= (int64_t)UINT64_C(%" PRIu64 ") && (int64_t)_cs_%u <= (int64_t)UINT64_C(%" PRIu64 "))",
                    tid, pat->first, tid, pat->last);
          } else {
            fprintf(out, "((uint64_t)_cs_%u >= UINT64_C(%" PRIu64 ") && (uint64_t)_cs_%u <= UINT64_C(%" PRIu64 "))",
                    tid, pat->first, tid, pat->last);
          }
        }
        fputs(") {\n", out);
      }
      if (arm->local_id != UINT32_MAX && is_payload_enum && arm->pattern_count == 1) {
        const DynIrEnum *en = &ir->enums[st_t - DYN_TYPE_ENUM_BASE];
        uint32_t vi = ir->patterns[arm->pattern_start].variant - en->variant_start;
        c_indent(c, depth + 2);
        emit_type_name(out, ir, ir->locals[arm->local_id].type);
        fprintf(out, " l_%u = %s_cs_%u.u.v_%u;\n", arm->local_id, arm->pointer_binding ? "&" : "", tid, vi);
      }
      emit_block(c, arm->body_start, arm->body_count, depth + 2);
      c_indent(c, depth + 1);
      fputs("}\n", out);
      first_arm = false;
    }
    c_indent(c, depth);
    fputs("}\n", out);
    break;
  }
  case DYN_STMT_DEFER:
    if (c->defer_depth < 128) c->defer_stack[c->defer_depth++] = sid;
    break;
  case DYN_STMT_PANIC:
    c_indent(c, depth);
    fputs("dyn_c_panic(", out);
    emit_expr(c, st->expression, false);
    fputs(");\n", out);
    break;
  default:
    break;
  }
}

int dyn_emit_c(FILE *out, const DynIrProgram *ir) {
  fputs("/* Generated by Dyn (--emit-c, portable C11 backend) */\n"
        "#include <stdint.h>\n"
        "#include <stdbool.h>\n"
        "#include <stddef.h>\n"
        "#include <stdio.h>\n"
        "#include <stdlib.h>\n"
        "#include <string.h>\n"
        "#include <math.h>\n\n"
        "typedef struct { const uint8_t *ptr; uintptr_t len; } dyn_str;\n"
        "typedef struct { uint64_t type_id; void *ptr; } dyn_any;\n"
        "typedef struct { void *impl; } dyn_region;\n"
        "#if defined(__SIZEOF_INT128__)\n"
        "typedef __int128 dyn_i128;\n"
        "typedef unsigned __int128 dyn_u128;\n"
        "#else\n"
        "typedef int64_t dyn_i128;\n"
        "typedef uint64_t dyn_u128;\n"
        "#endif\n"
        "typedef struct { _Alignas(16) uint8_t  v[16]; } dyn_u8x16;\n"
        "typedef struct { _Alignas(16) int8_t   v[16]; } dyn_i8x16;\n"
        "typedef struct { _Alignas(16) uint16_t v[8];  } dyn_u16x8;\n"
        "typedef struct { _Alignas(16) int16_t  v[8];  } dyn_i16x8;\n"
        "typedef struct { _Alignas(16) uint32_t v[4];  } dyn_u32x4;\n"
        "typedef struct { _Alignas(16) int32_t  v[4];  } dyn_i32x4;\n"
        "typedef struct { _Alignas(16) uint64_t v[2];  } dyn_u64x2;\n"
        "typedef struct { _Alignas(16) int64_t  v[2];  } dyn_i64x2;\n"
        "typedef struct { _Alignas(16) float    v[4];  } dyn_f32x4;\n"
        "typedef struct { _Alignas(16) double   v[2];  } dyn_f64x2;\n\n"
        "static inline bool dyn_str_eq(dyn_str a, dyn_str b) {\n"
        "  return a.len == b.len && (a.len == 0 || memcmp(a.ptr, b.ptr, a.len) == 0);\n"
        "}\n"
        "static inline void dyn_c_panic(dyn_str msg) {\n"
        "  fprintf(stderr, \"panic: %.*s\\n\", (int)msg.len, (const char*)msg.ptr);\n"
        "  abort();\n"
        "}\n\n", out);

  /* Forward typedefs for all structs, enums, arrays, slices, and function pointer types. */
  for (uint32_t i = 0; i < ir->struct_count; ++i)
    fprintf(out, "typedef %s dyn_st_%u_s dyn_st_%u;\n",
            ir->structs[i].is_union ? "union" : "struct", i, i);
  for (uint32_t i = 0; i < ir->enum_count; ++i) {
    if (ir->enums[i].has_payload)
      fprintf(out, "typedef struct dyn_en_%u_s dyn_en_%u;\n", i, i);
    else {
      fputs("typedef ", out);
      emit_type_name(out, ir, ir->enums[i].tag_type);
      fprintf(out, " dyn_en_%u;\n", i);
    }
  }
  for (uint32_t i = 0; i < ir->array_count; ++i)
    fprintf(out, "typedef struct dyn_arr_%u_s dyn_arr_%u;\n", i, i);
  for (uint32_t i = 0; i < ir->slice_count; ++i)
    fprintf(out, "typedef struct dyn_sl_%u_s dyn_sl_%u;\n", i, i);
  for (uint32_t i = 0; i < ir->fn_type_count; ++i) {
    const DynIrFnType *ft = &ir->fn_types[i];
    fputs("typedef ", out);
    emit_type_name(out, ir, ft->return_type);
    fprintf(out, " (*dyn_fn_%u)(", i);
    if (ft->param_count == 0) fputs("void", out);
    for (uint32_t p = 0; p < ft->param_count; ++p) {
      if (p) fputs(", ", out);
      emit_type_name(out, ir, ir->fn_type_params[ft->param_start + p]);
    }
    fputs(");\n", out);
  }
  fputc('\n', out);

  /* Topological type definitions. */
  uint8_t *st_state = calloc(ir->struct_count ? ir->struct_count : 1, 1);
  uint8_t *en_state = calloc(ir->enum_count ? ir->enum_count : 1, 1);
  uint8_t *arr_state = calloc(ir->array_count ? ir->array_count : 1, 1);
  uint8_t *sl_state = calloc(ir->slice_count ? ir->slice_count : 1, 1);
  if (!st_state || !en_state || !arr_state || !sl_state) {
    free(st_state); free(en_state); free(arr_state); free(sl_state);
    return 2;
  }
  for (uint32_t i = 0; i < ir->slice_count; ++i)
    emit_type_def_recursive(out, ir, DYN_TYPE_SLICE_BASE + i, st_state, en_state, arr_state, sl_state);
  for (uint32_t i = 0; i < ir->enum_count; ++i)
    emit_type_def_recursive(out, ir, DYN_TYPE_ENUM_BASE + i, st_state, en_state, arr_state, sl_state);
  for (uint32_t i = 0; i < ir->struct_count; ++i)
    emit_type_def_recursive(out, ir, DYN_TYPE_STRUCT_BASE + i, st_state, en_state, arr_state, sl_state);
  for (uint32_t i = 0; i < ir->array_count; ++i)
    emit_type_def_recursive(out, ir, DYN_TYPE_ARRAY_BASE + i, st_state, en_state, arr_state, sl_state);
  free(st_state); free(en_state); free(arr_state); free(sl_state);
  fputc('\n', out);

  CEmit c = {.out = out, .ir = ir};

  /* Function forward declarations. */
  for (uint32_t i = 0; i < ir->function_count; ++i) {
    const DynIrFunction *f = &ir->functions[i];
    if (f->generic && !f->instance) continue;
    if (f->foreign) fputs("extern ", out);
    else if (!f->exported) fputs("static ", out);
    emit_type_name(out, ir, f->return_type);
    fputc(' ', out);
    emit_fn_symbol(out, ir, i);
    fputc('(', out);
    if (f->param_count == 0 && !f->variadic) fputs("void", out);
    for (uint32_t p = 0; p < f->param_count; ++p) {
      if (p) fputs(", ", out);
      emit_type_name(out, ir, ir->params[f->param_start + p].type);
      fprintf(out, " l_%u", ir->params[f->param_start + p].local_id);
    }
    if (f->variadic) fputs(f->param_count ? ", ..." : "...", out);
    fputs(");\n", out);
  }
  fputc('\n', out);

  /* Global declarations. */
  for (uint32_t i = 0; i < ir->global_count; ++i) {
    const DynIrGlobal *g = &ir->globals[i];
    if (g->foreign) fputs("extern ", out);
    else fputs("static ", out);
    if (g->is_thread_local) fputs("_Thread_local ", out);
    if (g->is_const) fputs("const ", out);
    emit_type_name(out, ir, g->type);
    fputc(' ', out);
    emit_global_symbol(out, ir, i);
    if (!g->foreign) {
      fputs(" = ", out);
      if (g->initializer != DYN_NO_EXPR) emit_expr(&c, g->initializer, true);
      else fputs("{0}", out);
    }
    fputs(";\n", out);
  }
  fputc('\n', out);

  /* Function definitions. */
  uint32_t main_fn = UINT32_MAX;
  for (uint32_t i = 0; i < ir->function_count; ++i) {
    const DynIrFunction *f = &ir->functions[i];
    if (f->foreign || (f->generic && !f->instance)) continue;
    if (f->is_main) main_fn = i;
    if (!f->exported) fputs("static ", out);
    emit_type_name(out, ir, f->return_type);
    fputc(' ', out);
    emit_fn_symbol(out, ir, i);
    fputc('(', out);
    if (f->param_count == 0 && !f->variadic) fputs("void", out);
    for (uint32_t p = 0; p < f->param_count; ++p) {
      if (p) fputs(", ", out);
      emit_type_name(out, ir, ir->params[f->param_start + p].type);
      fprintf(out, " l_%u", ir->params[f->param_start + p].local_id);
    }
    if (f->variadic) fputs(f->param_count ? ", ..." : "...", out);
    fputs(") {\n", out);
    c.current_fn = i;
    c.defer_depth = 0;
    c.loop_depth = 0;
    emit_block(&c, f->body_start, f->body_count, 1);
    fputs("}\n\n", out);
  }

  if (main_fn != UINT32_MAX) {
    const DynIrFunction *mf = &ir->functions[main_fn];
    fputs("int main(void) {\n", out);
    if (mf->return_type == DYN_TYPE_I32) {
      fputs("  return (int)", out);
      emit_fn_symbol(out, ir, main_fn);
      fputs("();\n", out);
    } else {
      fputs("  ", out);
      emit_fn_symbol(out, ir, main_fn);
      fputs("();\n  return 0;\n", out);
    }
    fputs("}\n", out);
  }
  return ferror(out) ? 2 : 0;
}

static void emit_header_type_name(FILE *out, const DynIrProgram *ir, DynType t) {
  if (dyn_type_is_struct(t)) {
    const DynIrStruct *st = &ir->structs[t - DYN_TYPE_STRUCT_BASE];
    if (st->name && is_valid_c_ident(st->name)) { fputs(st->name, out); return; }
  } else if (dyn_type_is_enum(t)) {
    const DynIrEnum *en = &ir->enums[t - DYN_TYPE_ENUM_BASE];
    if (en->name && is_valid_c_ident(en->name)) { fputs(en->name, out); return; }
  } else if (dyn_type_is_pointer(t)) {
    const DynIrPointer *p = &ir->pointers[t - DYN_TYPE_POINTER_BASE];
    if (!dyn_type_is_function(p->pointee)) {
      if (p->is_const) fputs("const ", out);
      emit_header_type_name(out, ir, p->pointee);
      fputc('*', out);
      return;
    }
  }
  emit_type_name(out, ir, t);
}

static void mark_header_type(const DynIrProgram *ir, DynType t, bool *used_st, bool *used_en, unsigned depth) {
  if (depth > 32) return;
  if (dyn_type_is_pointer(t)) {
    mark_header_type(ir, ir->pointers[t - DYN_TYPE_POINTER_BASE].pointee, used_st, used_en, depth + 1);
  } else if (dyn_type_is_array(t)) {
    mark_header_type(ir, ir->arrays[t - DYN_TYPE_ARRAY_BASE].element, used_st, used_en, depth + 1);
  } else if (dyn_type_is_struct(t)) {
    uint32_t id = t - DYN_TYPE_STRUCT_BASE;
    if (id < ir->struct_count && !used_st[id]) {
      used_st[id] = true;
      for (uint32_t i = 0; i < ir->structs[id].field_count; ++i)
        mark_header_type(ir, ir->fields[ir->structs[id].field_start + i].type, used_st, used_en, depth + 1);
    }
  } else if (dyn_type_is_enum(t)) {
    uint32_t id = t - DYN_TYPE_ENUM_BASE;
    if (id < ir->enum_count && !used_en[id]) {
      used_en[id] = true;
      for (uint32_t i = 0; i < ir->enums[id].variant_count; ++i) {
        DynType pt = ir->variants[ir->enums[id].variant_start + i].payload_type;
        if (pt != DYN_TYPE_VOID) mark_header_type(ir, pt, used_st, used_en, depth + 1);
      }
    }
  }
}

int dyn_emit_header(FILE *out, const DynIrProgram *ir) {
  bool *used_st = calloc(ir->struct_count ? ir->struct_count : 1, sizeof(bool));
  bool *used_en = calloc(ir->enum_count ? ir->enum_count : 1, sizeof(bool));
  if (!used_st || !used_en) { free(used_st); free(used_en); return 2; }

  for (uint32_t i = 0; i < ir->function_count; ++i) {
    const DynIrFunction *f = &ir->functions[i];
    if (!f->exported) continue;
    mark_header_type(ir, f->return_type, used_st, used_en, 0);
    for (uint32_t p = 0; p < f->param_count; ++p)
      mark_header_type(ir, ir->params[f->param_start + p].type, used_st, used_en, 0);
  }

  fputs("/* Generated by Dyn (--emit-header) */\n"
        "#ifndef DYN_GENERATED_HEADER_H\n"
        "#define DYN_GENERATED_HEADER_H\n\n"
        "#include <stdint.h>\n"
        "#include <stdbool.h>\n"
        "#include <stddef.h>\n\n"
        "#ifdef __cplusplus\n"
        "extern \"C\" {\n"
        "#endif\n\n", out);

  for (uint32_t i = 0; i < ir->enum_count; ++i) {
    if (!used_en[i] || ir->enums[i].has_payload) continue;
    const DynIrEnum *en = &ir->enums[i];
    fputs("typedef ", out);
    emit_type_name(out, ir, en->tag_type);
    fputc(' ', out);
    emit_header_type_name(out, ir, DYN_TYPE_ENUM_BASE + i);
    fputs(";\n", out);
    for (uint32_t v = 0; v < en->variant_count; ++v) {
      const DynIrVariant *var = &ir->variants[en->variant_start + v];
      if (en->name && is_valid_c_ident(en->name) && var->name && is_valid_c_ident(var->name))
        fprintf(out, "#define %s_%s UINT64_C(%" PRIu64 ")\n", en->name, var->name, var->tag);
    }
    fputc('\n', out);
  }

  for (uint32_t i = 0; i < ir->struct_count; ++i) {
    if (!used_st[i]) continue;
    const DynIrStruct *st = &ir->structs[i];
    fputs("typedef ", out);
    fputs(st->is_union ? "union " : "struct ", out);
    emit_header_type_name(out, ir, DYN_TYPE_STRUCT_BASE + i);
    fputs(" {\n", out);
    for (uint32_t f = 0; f < st->field_count; ++f) {
      const DynIrField *fld = &ir->fields[st->field_start + f];
      fputs("  ", out);
      emit_header_type_name(out, ir, fld->type);
      fputc(' ', out);
      if (fld->name && is_valid_c_ident(fld->name)) fputs(fld->name, out);
      else fprintf(out, "field_%u", f);
      fputs(";\n", out);
    }
    fputs("} ", out);
    emit_header_type_name(out, ir, DYN_TYPE_STRUCT_BASE + i);
    fputs(";\n\n", out);
  }

  for (uint32_t i = 0; i < ir->function_count; ++i) {
    const DynIrFunction *f = &ir->functions[i];
    if (!f->exported) continue;
    emit_header_type_name(out, ir, f->return_type);
    fputc(' ', out);
    fputs(f->link_name && *f->link_name ? f->link_name : f->name, out);
    fputc('(', out);
    if (f->param_count == 0) fputs("void", out);
    for (uint32_t p = 0; p < f->param_count; ++p) {
      if (p) fputs(", ", out);
      const DynIrParam *pm = &ir->params[f->param_start + p];
      emit_header_type_name(out, ir, pm->type);
      if (pm->name && is_valid_c_ident(pm->name)) fprintf(out, " %s", pm->name);
    }
    fputs(");\n", out);
  }

  fputs("\n#ifdef __cplusplus\n"
        "}\n"
        "#endif\n\n"
        "#endif /* DYN_GENERATED_HEADER_H */\n", out);

  free(used_st);
  free(used_en);
  return ferror(out) ? 2 : 0;
}
