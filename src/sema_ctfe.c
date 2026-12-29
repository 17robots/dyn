#include "sema_internal.h"
#include "ast_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Bounded, deterministic compile-time function evaluator (CTFE) for `const`
   initializers and lookup tables. Evaluates pure Dyn AST directly and
   materializes the result into standard AST literal nodes so native `.rodata`,
   `--emit-c`, WASM, `#for`, and `#assert` consume it with zero backend changes. */

enum {
  CTFE_MAX_STEPS = 4000000,
  CTFE_MAX_DEPTH = 64,
  CTFE_MAX_MEM = 8 * 1024 * 1024,
  CTFE_MAX_DEFER = 64
};

typedef enum {
  CTFE_FLOW_NONE = 0,
  CTFE_FLOW_RETURN,
  CTFE_FLOW_BREAK,
  CTFE_FLOW_CONTINUE,
  CTFE_FLOW_ERROR
} CtfeFlow;

typedef struct {
  Sema *sema;
  DynAstProgram *a;
  const DynSource *s;
  unsigned *errors;
  uint8_t *mem;
  size_t mem_used;
  size_t mem_cap;
  uint64_t steps;
  uint32_t depth;
  uint32_t global_stack[CTFE_MAX_DEPTH];
  uint32_t global_depth;
  uint32_t ptr_size;
  bool ptr_is_64;
  CtfeFlow flow;
  uint32_t target_loop;
  bool has_error;
  DynSpan err_span;
  char err_msg[256];
} Ctfe;

typedef struct {
  uint32_t fn_id;
  uint32_t local_start;
  uint32_t local_count;
  uint32_t *local_offs; /* mem offset for each local in [local_start, local_start + local_count) */
  uint32_t ret_off;
  DynType ret_type;
  uint32_t defers[CTFE_MAX_DEFER];
  uint32_t defer_count;
} CtfeFrame;

static void ctfe_fail(Ctfe *c, DynSpan span, const char *msg) {
  if (!c->has_error) {
    c->has_error = true;
    c->flow = CTFE_FLOW_ERROR;
    c->err_span = span;
    snprintf(c->err_msg, sizeof(c->err_msg), "%s", msg);
  }
}

static bool ctfe_step(Ctfe *c, DynSpan span) {
  if (c->has_error) return false;
  if (++c->steps > CTFE_MAX_STEPS) {
    ctfe_fail(c, span, "compile-time evaluation exceeded step limit");
    return false;
  }
  return true;
}

static uint32_t ctfe_alloc(Ctfe *c, uint64_t size, uint64_t align, DynSpan span) {
  if (align == 0) align = 1;
  size_t off = (c->mem_used + (size_t)align - 1) & ~((size_t)align - 1);
  if (off == 0) off = (size_t)align; /* Reserve offset 0 as nil pointer */
  size_t end = off + (size_t)(size ? size : 1);
  if (end > CTFE_MAX_MEM) {
    ctfe_fail(c, span, "compile-time evaluation exceeded memory limit");
    return 0;
  }
  if (end > c->mem_cap) {
    size_t nc = c->mem_cap ? c->mem_cap * 2 : 65536;
    while (nc < end) nc *= 2;
    if (nc > CTFE_MAX_MEM) nc = CTFE_MAX_MEM;
    uint8_t *p = realloc(c->mem, nc);
    if (!p) {
      ctfe_fail(c, span, "out of memory during compile-time evaluation");
      return 0;
    }
    c->mem = p;
    c->mem_cap = nc;
  }
  memset(c->mem + off, 0, end - off);
  c->mem_used = end;
  return (uint32_t)off;
}

static uint64_t ctfe_type_size(Ctfe *c, DynType t) {
  t = sema_underlying_type(c->a, t);
  if (t == DYN_TYPE_VOID || t == DYN_TYPE_ERROR) return 0;
  return sema_type_layout(c->sema, c->a, t, false);
}

static uint64_t ctfe_type_align(Ctfe *c, DynType t) {
  t = sema_underlying_type(c->a, t);
  if (t == DYN_TYPE_VOID || t == DYN_TYPE_ERROR) return 1;
  uint64_t al = sema_type_layout(c->sema, c->a, t, true);
  return al ? al : 1;
}

static bool ctfe_is_signed_int(DynType t) {
  return t == DYN_TYPE_I8 || t == DYN_TYPE_I16 || t == DYN_TYPE_I32 ||
         t == DYN_TYPE_I64 || t == DYN_TYPE_ISIZE || t == DYN_TYPE_I128;
}

static bool ctfe_is_unsigned_int(DynType t) {
  return t == DYN_TYPE_U8 || t == DYN_TYPE_U16 || t == DYN_TYPE_U32 ||
         t == DYN_TYPE_U64 || t == DYN_TYPE_USIZE || t == DYN_TYPE_U128;
}

static unsigned ctfe_int_bits(Ctfe *c, DynType t) {
  switch (t) {
  case DYN_TYPE_I8: case DYN_TYPE_U8: return 8;
  case DYN_TYPE_I16: case DYN_TYPE_U16: return 16;
  case DYN_TYPE_I32: case DYN_TYPE_U32: return 32;
  case DYN_TYPE_I64: case DYN_TYPE_U64: return 64;
  case DYN_TYPE_ISIZE: case DYN_TYPE_USIZE: return c->ptr_size * 8;
  case DYN_TYPE_I128: case DYN_TYPE_U128: return 128;
  default: return 0;
  }
}

static uint64_t ctfe_mask_u64(unsigned bits) {
  return bits >= 64 ? UINT64_MAX : ((UINT64_C(1) << bits) - 1);
}

static int64_t ctfe_sext_i64(uint64_t v, unsigned bits) {
  if (bits >= 64) return (int64_t)v;
  uint64_t sign = UINT64_C(1) << (bits - 1);
  v &= ctfe_mask_u64(bits);
  if (v & sign) v |= ~ctfe_mask_u64(bits);
  return (int64_t)v;
}

static uint64_t ctfe_read_u64(Ctfe *c, uint32_t off, DynType t) {
  t = sema_underlying_type(c->a, t);
  uint64_t sz = ctfe_type_size(c, t);
  if (!off || off + sz > c->mem_used) return 0;
  uint64_t v = 0;
  if (sz == 1) { uint8_t x; memcpy(&x, c->mem + off, 1); v = x; }
  else if (sz == 2) { uint16_t x; memcpy(&x, c->mem + off, 2); v = x; }
  else if (sz == 4) { uint32_t x; memcpy(&x, c->mem + off, 4); v = x; }
  else if (sz == 8) { memcpy(&v, c->mem + off, 8); }
  if (ctfe_is_signed_int(t)) return (uint64_t)ctfe_sext_i64(v, ctfe_int_bits(c, t));
  return v;
}

static void ctfe_write_u64(Ctfe *c, uint32_t off, DynType t, uint64_t v) {
  t = sema_underlying_type(c->a, t);
  uint64_t sz = ctfe_type_size(c, t);
  if (!off || off + sz > c->mem_used) return;
  if (sz == 1) { uint8_t x = (uint8_t)v; memcpy(c->mem + off, &x, 1); }
  else if (sz == 2) { uint16_t x = (uint16_t)v; memcpy(c->mem + off, &x, 2); }
  else if (sz == 4) { uint32_t x = (uint32_t)v; memcpy(c->mem + off, &x, 4); }
  else if (sz == 8) { memcpy(c->mem + off, &v, 8); }
  else if (sz == 16) {
    uint64_t hi = (t == DYN_TYPE_I128 && (int64_t)v < 0) ? ~UINT64_C(0) : 0;
    memcpy(c->mem + off, &v, 8);
    memcpy(c->mem + off + 8, &hi, 8);
  }
}

static DynU128 ctfe_read_u128(Ctfe *c, uint32_t off) {
  DynU128 v = {0, 0};
  if (off && off + 16 <= c->mem_used) {
    memcpy(&v.lo, c->mem + off, 8);
    memcpy(&v.hi, c->mem + off + 8, 8);
  }
  return v;
}

static void ctfe_write_u128(Ctfe *c, uint32_t off, DynU128 v) {
  if (off && off + 16 <= c->mem_used) {
    memcpy(c->mem + off, &v.lo, 8);
    memcpy(c->mem + off + 8, &v.hi, 8);
  }
}

static double ctfe_read_f64(Ctfe *c, uint32_t off, DynType t) {
  t = sema_underlying_type(c->a, t);
  if (t == DYN_TYPE_F32) {
    float f = 0.0f;
    if (off && off + 4 <= c->mem_used) memcpy(&f, c->mem + off, 4);
    return (double)f;
  }
  double d = 0.0;
  if (off && off + 8 <= c->mem_used) memcpy(&d, c->mem + off, 8);
  return d;
}

static void ctfe_write_f64(Ctfe *c, uint32_t off, DynType t, double v) {
  t = sema_underlying_type(c->a, t);
  if (t == DYN_TYPE_F32) {
    float f = (float)v;
    if (off && off + 4 <= c->mem_used) memcpy(c->mem + off, &f, 4);
  } else {
    if (off && off + 8 <= c->mem_used) memcpy(c->mem + off, &v, 8);
  }
}

static void ctfe_read_slice(Ctfe *c, uint32_t off, uint32_t *ptr_off, uint64_t *len) {
  if (c->ptr_is_64) {
    uint64_t p = 0, l = 0;
    if (off && off + 16 <= c->mem_used) {
      memcpy(&p, c->mem + off, 8);
      memcpy(&l, c->mem + off + 8, 8);
    }
    *ptr_off = (uint32_t)p;
    *len = l;
  } else {
    uint32_t p = 0, l = 0;
    if (off && off + 8 <= c->mem_used) {
      memcpy(&p, c->mem + off, 4);
      memcpy(&l, c->mem + off + 4, 4);
    }
    *ptr_off = p;
    *len = l;
  }
}

static void ctfe_write_slice(Ctfe *c, uint32_t off, uint32_t ptr_off, uint64_t len) {
  if (c->ptr_is_64) {
    uint64_t p = ptr_off, l = len;
    if (off && off + 16 <= c->mem_used) {
      memcpy(c->mem + off, &p, 8);
      memcpy(c->mem + off + 8, &l, 8);
    }
  } else {
    uint32_t p = ptr_off, l = (uint32_t)len;
    if (off && off + 8 <= c->mem_used) {
      memcpy(c->mem + off, &p, 4);
      memcpy(c->mem + off + 4, &l, 4);
    }
  }
}

static uint32_t ctfe_read_ptr(Ctfe *c, uint32_t off) {
  if (c->ptr_is_64) {
    uint64_t p = 0;
    if (off && off + 8 <= c->mem_used) memcpy(&p, c->mem + off, 8);
    return (uint32_t)p;
  }
  uint32_t p = 0;
  if (off && off + 4 <= c->mem_used) memcpy(&p, c->mem + off, 4);
  return p;
}

static void ctfe_write_ptr(Ctfe *c, uint32_t off, uint32_t ptr_off) {
  if (c->ptr_is_64) {
    uint64_t p = ptr_off;
    if (off && off + 8 <= c->mem_used) memcpy(c->mem + off, &p, 8);
  } else {
    if (off && off + 4 <= c->mem_used) memcpy(c->mem + off, &ptr_off, 4);
  }
}

static uint64_t ctfe_enum_payload_offset(Ctfe *c, const DynAstEnum *en) {
  uint64_t tsz = ctfe_type_size(c, en->tag_type);
  uint64_t pa = en->payload_alignment ? en->payload_alignment : 1;
  return (tsz + pa - 1) & ~(pa - 1);
}

static bool ctfe_eval_expr(Ctfe *c, CtfeFrame *fr, DynExprId id, uint32_t dst_off);
static bool ctfe_eval_lvalue(Ctfe *c, CtfeFrame *fr, DynExprId id, uint32_t *out_off);
static bool ctfe_eval_block(Ctfe *c, CtfeFrame *fr, uint32_t start, uint32_t count);
static bool ctfe_call_fn(Ctfe *c, uint32_t fn_id, const uint32_t *arg_offs, uint32_t argc,
                         uint32_t dst_off, DynSpan call_span);

static bool ctfe_eval_lvalue(Ctfe *c, CtfeFrame *fr, DynExprId id, uint32_t *out_off) {
  if (id == DYN_NO_EXPR || id >= c->a->expression_count) {
    ctfe_fail(c, (DynSpan){0}, "invalid lvalue in compile-time evaluation");
    return false;
  }
  const DynAstExpr *e = &c->a->expressions[id];
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t lid = (uint32_t)e->integer;
    if (!fr || lid < fr->local_start || lid >= fr->local_start + fr->local_count) {
      ctfe_fail(c, e->span, "local variable out of scope in compile-time evaluation");
      return false;
    }
    *out_off = fr->local_offs[lid - fr->local_start];
    return *out_off != 0;
  }
  if (e->kind == DYN_EXPR_GLOBAL) {
    uint32_t gid = (uint32_t)e->integer;
    if (gid >= c->a->global_count || !c->a->globals[gid].is_const) {
      ctfe_fail(c, e->span, "cannot access mutable global during compile-time evaluation");
      return false;
    }
    for (uint32_t gi = 0; gi < c->global_depth; ++gi) {
      if (c->global_stack[gi] == gid) return false; /* cycle: let sema report standard error */
    }
    if (c->global_depth >= CTFE_MAX_DEPTH) return false;
    c->global_stack[c->global_depth++] = gid;
    DynAstGlobal *g = &c->a->globals[gid];
    uint32_t tmp = ctfe_alloc(c, ctfe_type_size(c, g->type), ctfe_type_align(c, g->type), e->span);
    if (!tmp) { --c->global_depth; return false; }
    bool ok = g->initializer == DYN_NO_EXPR || ctfe_eval_expr(c, NULL, g->initializer, tmp);
    --c->global_depth;
    if (!ok) return false;
    *out_off = tmp;
    return true;
  }
  if (e->kind == DYN_EXPR_FIELD) {
    uint32_t base_off = 0;
    DynType bt = sema_underlying_type(c->a, c->a->expressions[e->left].type);
    if (dyn_type_is_pointer(bt)) {
      uint32_t ptr_slot = ctfe_alloc(c, c->ptr_size, c->ptr_size, e->span);
      if (!ptr_slot || !ctfe_eval_expr(c, fr, e->left, ptr_slot)) return false;
      base_off = ctfe_read_ptr(c, ptr_slot);
      if (!base_off) { ctfe_fail(c, e->span, "nil pointer dereference in compile-time evaluation"); return false; }
      bt = sema_underlying_type(c->a, c->a->pointers[bt - DYN_TYPE_POINTER_BASE].pointee);
    } else {
      if (!ctfe_eval_lvalue(c, fr, e->left, &base_off)) return false;
    }
    if (!dyn_type_is_struct(bt)) {
      ctfe_fail(c, e->span, "field access on non-struct in compile-time evaluation");
      return false;
    }
    DynAstStruct *st = &c->a->structs[bt - DYN_TYPE_STRUCT_BASE];
    if (e->integer >= st->field_count) {
      ctfe_fail(c, e->span, "field index out of range in compile-time evaluation");
      return false;
    }
    *out_off = base_off + (uint32_t)c->a->fields[st->field_start + (uint32_t)e->integer].offset;
    return true;
  }
  if (e->kind == DYN_EXPR_INDEX) {
    DynType bt = sema_underlying_type(c->a, c->a->expressions[e->left].type);
    uint32_t base_ptr = 0;
    uint64_t len = 0;
    DynType elem_t = DYN_TYPE_ERROR;
    if (dyn_type_is_array(bt)) {
      if (!ctfe_eval_lvalue(c, fr, e->left, &base_ptr)) return false;
      DynAstArray ar = c->a->arrays[bt - DYN_TYPE_ARRAY_BASE];
      len = ar.length;
      elem_t = ar.element;
    } else if (dyn_type_is_slice(bt) || bt == DYN_TYPE_STRING) {
      uint32_t sl_off = ctfe_alloc(c, c->ptr_size * 2, c->ptr_size, e->span);
      if (!sl_off || !ctfe_eval_expr(c, fr, e->left, sl_off)) return false;
      ctfe_read_slice(c, sl_off, &base_ptr, &len);
      elem_t = bt == DYN_TYPE_STRING ? DYN_TYPE_U8 : c->a->slices[bt - DYN_TYPE_SLICE_BASE].element;
    } else {
      ctfe_fail(c, e->span, "unsupported index base in compile-time evaluation");
      return false;
    }
    DynType it = sema_underlying_type(c->a, c->a->expressions[e->right].type);
    uint32_t idx_off = ctfe_alloc(c, ctfe_type_size(c, it), ctfe_type_align(c, it), e->span);
    if (!idx_off || !ctfe_eval_expr(c, fr, e->right, idx_off)) return false;
    uint64_t idx = ctfe_read_u64(c, idx_off, it);
    if (ctfe_is_signed_int(it) && (int64_t)idx < 0) {
      ctfe_fail(c, e->span, "negative index in compile-time evaluation");
      return false;
    }
    if (idx >= len || !base_ptr) {
      ctfe_fail(c, e->span, "index out of bounds in compile-time evaluation");
      return false;
    }
    *out_off = base_ptr + (uint32_t)(idx * ctfe_type_size(c, elem_t));
    return true;
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF) {
    uint32_t ptr_slot = ctfe_alloc(c, c->ptr_size, c->ptr_size, e->span);
    if (!ptr_slot || !ctfe_eval_expr(c, fr, e->left, ptr_slot)) return false;
    uint32_t target = ctfe_read_ptr(c, ptr_slot);
    if (!target) {
      ctfe_fail(c, e->span, "nil pointer dereference in compile-time evaluation");
      return false;
    }
    *out_off = target;
    return true;
  }
  /* Materialize temporary rvalue into arena (e.g., field/index of struct/array literal). */
  uint32_t tmp = ctfe_alloc(c, ctfe_type_size(c, e->type), ctfe_type_align(c, e->type), e->span);
  if (!tmp || !ctfe_eval_expr(c, fr, id, tmp)) return false;
  *out_off = tmp;
  return true;
}

static bool ctfe_values_equal(Ctfe *c, DynType t, uint32_t lo, uint32_t ro, unsigned depth) {
  if (depth > 64) return false;
  t = sema_underlying_type(c->a, t);
  if (t == DYN_TYPE_STRING) {
    uint32_t lp = 0, rp = 0; uint64_t ll = 0, rl = 0;
    ctfe_read_slice(c, lo, &lp, &ll);
    ctfe_read_slice(c, ro, &rp, &rl);
    return (ll == rl) && (ll == 0 || (lp && rp && memcmp(c->mem + lp, c->mem + rp, (size_t)ll) == 0));
  }
  if (t == DYN_TYPE_F32 || t == DYN_TYPE_F64)
    return ctfe_read_f64(c, lo, t) == ctfe_read_f64(c, ro, t);
  if (t == DYN_TYPE_BOOL)
    return (c->mem[lo] != 0) == (c->mem[ro] != 0);
  if (dyn_type_is_pointer(t) || t == DYN_TYPE_RAWPTR || t == DYN_TYPE_CSTR)
    return ctfe_read_ptr(c, lo) == ctfe_read_ptr(c, ro);
  if (dyn_type_is_enum(t)) {
    DynType tt = c->a->enums[t - DYN_TYPE_ENUM_BASE].tag_type;
    return ctfe_read_u64(c, lo, tt) == ctfe_read_u64(c, ro, tt);
  }
  if (t == DYN_TYPE_I128 || t == DYN_TYPE_U128) {
    DynU128 a = ctfe_read_u128(c, lo), b = ctfe_read_u128(c, ro);
    return a.lo == b.lo && a.hi == b.hi;
  }
  if (dyn_type_is_struct(t)) {
    const DynAstStruct *st = &c->a->structs[t - DYN_TYPE_STRUCT_BASE];
    for (uint32_t i = 0; i < st->field_count; ++i) {
      DynAstField f = c->a->fields[st->field_start + i];
      if (!ctfe_values_equal(c, f.type, lo + (uint32_t)f.offset, ro + (uint32_t)f.offset, depth + 1))
        return false;
    }
    return true;
  }
  return ctfe_read_u64(c, lo, t) == ctfe_read_u64(c, ro, t);
}

static bool ctfe_check_int_op(Ctfe *c, DynType t, DynOperator op, bool wrap,
                              uint64_t lu, uint64_t ru, uint64_t *res, DynSpan span) {
  unsigned bits = ctfe_int_bits(c, t);
  bool is_signed = ctfe_is_signed_int(t);
  uint64_t mask = ctfe_mask_u64(bits);
  if (op == DYN_OP_DIV || op == DYN_OP_REM) {
    if (ru == 0) { ctfe_fail(c, span, "division by zero in compile-time evaluation"); return false; }
    if (is_signed) {
      int64_t a = ctfe_sext_i64(lu, bits), b = ctfe_sext_i64(ru, bits);
      int64_t min_v = bits == 64 ? INT64_MIN : -(INT64_C(1) << (bits - 1));
      if (a == min_v && b == -1) {
        if (!wrap) { ctfe_fail(c, span, "signed integer overflow in compile-time evaluation"); return false; }
        *res = op == DYN_OP_DIV ? (uint64_t)min_v : 0;
        return true;
      }
      *res = (uint64_t)(op == DYN_OP_DIV ? a / b : a % b) & mask;
      return true;
    }
    uint64_t a = lu & mask, b = ru & mask;
    *res = (op == DYN_OP_DIV ? a / b : a % b) & mask;
    return true;
  }
  if (op == DYN_OP_SHL || op == DYN_OP_SHR) {
    if (ru >= bits) {
      ctfe_fail(c, span, "shift count out of range in compile-time evaluation");
      return false;
    }
    if (op == DYN_OP_SHL) {
      if (!wrap) {
        if (is_signed) {
          int64_t a = ctfe_sext_i64(lu, bits);
          int64_t shifted = ctfe_sext_i64((uint64_t)a << ru, bits);
          if ((shifted >> ru) != a) {
            ctfe_fail(c, span, "shift overflow in compile-time evaluation");
            return false;
          }
        } else {
          uint64_t a = lu & mask;
          if (((a << ru) & mask) >> ru != a) {
            ctfe_fail(c, span, "shift overflow in compile-time evaluation");
            return false;
          }
        }
      }
      *res = (lu << ru) & mask;
      return true;
    }
    if (is_signed) {
      int64_t a = ctfe_sext_i64(lu, bits);
      *res = (uint64_t)(a >> ru) & mask;
    } else {
      *res = ((lu & mask) >> ru) & mask;
    }
    return true;
  }
  if (op == DYN_OP_BIT_AND) { *res = (lu & ru) & mask; return true; }
  if (op == DYN_OP_BIT_OR)  { *res = (lu | ru) & mask; return true; }
  if (op == DYN_OP_BIT_XOR) { *res = (lu ^ ru) & mask; return true; }
  if (is_signed) {
    int64_t a = ctfe_sext_i64(lu, bits), b = ctfe_sext_i64(ru, bits);
    int64_t min_v = bits == 64 ? INT64_MIN : -(INT64_C(1) << (bits - 1));
    int64_t max_v = bits == 64 ? INT64_MAX : (INT64_C(1) << (bits - 1)) - 1;
    bool ovf = false;
    uint64_t ur = 0;
    if (op == DYN_OP_ADD) {
      ur = (uint64_t)a + (uint64_t)b;
      int64_t sr = (int64_t)ur;
      ovf = (b > 0 && a > max_v - b) || (b < 0 && a < min_v - b);
      if (bits < 64 && !ovf) ovf = sr < min_v || sr > max_v;
    } else if (op == DYN_OP_SUB) {
      ur = (uint64_t)a - (uint64_t)b;
      int64_t sr = (int64_t)ur;
      ovf = (b < 0 && a > max_v + b) || (b > 0 && a < min_v + b);
      if (bits < 64 && !ovf) ovf = sr < min_v || sr > max_v;
    } else if (op == DYN_OP_MUL) {
      ur = (uint64_t)a * (uint64_t)b;
      if (a != 0 && b != 0) {
        if ((a == INT64_MIN && b == -1) || (b == INT64_MIN && a == -1)) ovf = true;
        else {
          int64_t sr = (int64_t)ur;
          ovf = (sr / a != b) || sr < min_v || sr > max_v;
        }
      }
    }
    if (!wrap && ovf) {
      ctfe_fail(c, span, "integer overflow in compile-time evaluation");
      return false;
    }
    *res = ur & mask;
    return true;
  } else {
    uint64_t a = lu & mask, b = ru & mask;
    bool ovf = false;
    uint64_t ur = 0;
    if (op == DYN_OP_ADD) {
      ur = a + b;
      ovf = (ur < a) || (ur > mask);
    } else if (op == DYN_OP_SUB) {
      if (!wrap && a < b) { ctfe_fail(c, span, "unsigned underflow in compile-time evaluation"); return false; }
      *res = (a - b) & mask;
      return true;
    } else if (op == DYN_OP_MUL) {
      ur = a * b;
      ovf = (a != 0 && ur / a != b) || (ur > mask);
    }
    if (!wrap && ovf) {
      ctfe_fail(c, span, "unsigned overflow in compile-time evaluation");
      return false;
    }
    *res = ur & mask;
    return true;
  }
}

static bool ctfe_eval_expr(Ctfe *c, CtfeFrame *fr, DynExprId id, uint32_t dst_off) {
  if (!ctfe_step(c, id < c->a->expression_count ? c->a->expressions[id].span : (DynSpan){0}))
    return false;
  if (id == DYN_NO_EXPR || id >= c->a->expression_count) {
    ctfe_fail(c, (DynSpan){0}, "missing expression in compile-time evaluation");
    return false;
  }
  const DynAstExpr e = c->a->expressions[id];
  DynType t = sema_underlying_type(c->a, e.type);

  switch (e.kind) {
  case DYN_EXPR_INT:
  case DYN_EXPR_CHAR:
    if (t == DYN_TYPE_F32 || t == DYN_TYPE_F64) ctfe_write_f64(c, dst_off, t, (double)e.integer);
    else ctfe_write_u64(c, dst_off, t, e.integer);
    return true;
  case DYN_EXPR_INT128: {
    if (e.integer < c->a->int128_count && dst_off && dst_off + 16 <= c->mem_used) {
      DynU128 v = c->a->int128s[e.integer];
      memcpy(c->mem + dst_off, &v.lo, 8);
      memcpy(c->mem + dst_off + 8, &v.hi, 8);
    }
    return true;
  }
  case DYN_EXPR_FLOAT:
    ctfe_write_f64(c, dst_off, t, e.floating);
    return true;
  case DYN_EXPR_BOOL:
    if (dst_off && dst_off < c->mem_used) c->mem[dst_off] = e.boolean ? 1 : 0;
    return true;
  case DYN_EXPR_NIL:
    if (dst_off) {
      if (dyn_type_is_slice(t) || t == DYN_TYPE_STRING) ctfe_write_slice(c, dst_off, 0, 0);
      else ctfe_write_ptr(c, dst_off, 0);
    }
    return true;
  case DYN_EXPR_STRING: {
    if (e.integer >= c->a->string_count) return false;
    DynAstString st = c->a->strings[e.integer];
    uint32_t data_off = ctfe_alloc(c, st.length + 1, 1, e.span);
    if (!data_off) return false;
    if (st.length) memcpy(c->mem + data_off, st.data, st.length);
    c->mem[data_off + st.length] = 0;
    if (t == DYN_TYPE_CSTR) ctfe_write_ptr(c, dst_off, data_off);
    else ctfe_write_slice(c, dst_off, data_off, st.length);
    return true;
  }
  case DYN_EXPR_FUNCTION:
    ctfe_write_ptr(c, dst_off, (uint32_t)e.integer + 1);
    return true;
  case DYN_EXPR_NAME:
  case DYN_EXPR_GLOBAL:
  case DYN_EXPR_FIELD:
  case DYN_EXPR_INDEX: {
    uint32_t src_off = 0;
    if (!ctfe_eval_lvalue(c, fr, id, &src_off)) return false;
    uint64_t sz = ctfe_type_size(c, t);
    if (dst_off && sz && src_off + sz <= c->mem_used && dst_off + sz <= c->mem_used)
      memmove(c->mem + dst_off, c->mem + src_off, (size_t)sz);
    return true;
  }
  case DYN_EXPR_ENUM: {
    if (!dyn_type_is_enum(t)) return false;
    const DynAstEnum *en = &c->a->enums[t - DYN_TYPE_ENUM_BASE];
    if (e.integer >= c->a->variant_count) return false;
    uint64_t tag = c->a->variants[e.integer].tag;
    ctfe_write_u64(c, dst_off, en->tag_type, tag);
    if (en->has_payload && e.left != DYN_NO_EXPR) {
      uint64_t poff = ctfe_enum_payload_offset(c, en);
      if (!ctfe_eval_expr(c, fr, e.left, dst_off + (uint32_t)poff)) return false;
    }
    return true;
  }
  case DYN_EXPR_STRUCT: {
    if (!dyn_type_is_struct(t)) return false;
    uint32_t sid = t - DYN_TYPE_STRUCT_BASE;
    uint64_t sz = ctfe_type_size(c, t);
    if (dst_off && sz && dst_off + sz <= c->mem_used) memset(c->mem + dst_off, 0, (size_t)sz);
    for (uint32_t i = 0; i < e.item_count; ++i) {
      DynAstItem it = c->a->items[e.item_start + i];
      uint32_t fidx = it.field_index;
      if (fidx >= c->a->structs[sid].field_count) continue;
      uint64_t foff = c->a->fields[c->a->structs[sid].field_start + fidx].offset;
      if (!ctfe_eval_expr(c, fr, it.expression, dst_off + (uint32_t)foff)) return false;
    }
    return true;
  }
  case DYN_EXPR_ARRAY: {
    if (!dyn_type_is_array(t)) return false;
    DynAstArray ar = c->a->arrays[t - DYN_TYPE_ARRAY_BASE];
    uint64_t esz = ctfe_type_size(c, ar.element);
    for (uint32_t i = 0; i < e.item_count && i < ar.length; ++i) {
      DynExprId elem_e = c->a->items[e.item_start + i].expression;
      if (!ctfe_eval_expr(c, fr, elem_e, dst_off + (uint32_t)(i * esz))) return false;
    }
    return true;
  }
  case DYN_EXPR_LEN: {
    DynType bt = sema_underlying_type(c->a, c->a->expressions[e.left].type);
    if (dyn_type_is_array(bt)) {
      ctfe_write_u64(c, dst_off, t, c->a->arrays[bt - DYN_TYPE_ARRAY_BASE].length);
      return true;
    }
    if (dyn_type_is_slice(bt) || bt == DYN_TYPE_STRING) {
      uint32_t sl_off = ctfe_alloc(c, c->ptr_size * 2, c->ptr_size, e.span);
      if (!sl_off || !ctfe_eval_expr(c, fr, e.left, sl_off)) return false;
      uint32_t p = 0; uint64_t len = 0;
      ctfe_read_slice(c, sl_off, &p, &len);
      ctfe_write_u64(c, dst_off, t, len);
      return true;
    }
    ctfe_fail(c, e.span, "unsupported .len in compile-time evaluation");
    return false;
  }
  case DYN_EXPR_SLICE: {
    DynType bt = sema_underlying_type(c->a, c->a->expressions[e.left].type);
    uint32_t base_ptr = 0;
    uint64_t base_len = 0;
    DynType elem_t = DYN_TYPE_U8;
    if (dyn_type_is_array(bt)) {
      if (!ctfe_eval_lvalue(c, fr, e.left, &base_ptr)) return false;
      DynAstArray ar = c->a->arrays[bt - DYN_TYPE_ARRAY_BASE];
      base_len = ar.length;
      elem_t = ar.element;
    } else if (dyn_type_is_slice(bt) || bt == DYN_TYPE_STRING) {
      uint32_t sl_off = ctfe_alloc(c, c->ptr_size * 2, c->ptr_size, e.span);
      if (!sl_off || !ctfe_eval_expr(c, fr, e.left, sl_off)) return false;
      ctfe_read_slice(c, sl_off, &base_ptr, &base_len);
      elem_t = bt == DYN_TYPE_STRING ? DYN_TYPE_U8 : c->a->slices[bt - DYN_TYPE_SLICE_BASE].element;
    } else {
      ctfe_fail(c, e.span, "unsupported slice base in compile-time evaluation");
      return false;
    }
    uint64_t lo = 0, hi = base_len;
    if (e.right != DYN_NO_EXPR) {
      DynType lt = sema_underlying_type(c->a, c->a->expressions[e.right].type);
      uint32_t o = ctfe_alloc(c, ctfe_type_size(c, lt), ctfe_type_align(c, lt), e.span);
      if (!o || !ctfe_eval_expr(c, fr, e.right, o)) return false;
      lo = ctfe_read_u64(c, o, lt);
      if (ctfe_is_signed_int(lt) && (int64_t)lo < 0) { ctfe_fail(c, e.span, "negative slice start in compile-time evaluation"); return false; }
    }
    DynExprId hi_e = (DynExprId)e.integer;
    if (hi_e != DYN_NO_EXPR && hi_e < c->a->expression_count) {
      DynType ht = sema_underlying_type(c->a, c->a->expressions[hi_e].type);
      uint32_t o = ctfe_alloc(c, ctfe_type_size(c, ht), ctfe_type_align(c, ht), e.span);
      if (!o || !ctfe_eval_expr(c, fr, hi_e, o)) return false;
      hi = ctfe_read_u64(c, o, ht);
      if (ctfe_is_signed_int(ht) && (int64_t)hi < 0) { ctfe_fail(c, e.span, "negative slice end in compile-time evaluation"); return false; }
    }
    if (lo > hi || hi > base_len) {
      ctfe_fail(c, e.span, "slice bounds out of range in compile-time evaluation");
      return false;
    }
    uint64_t esz = ctfe_type_size(c, elem_t);
    ctfe_write_slice(c, dst_off, base_ptr + (uint32_t)(lo * esz), hi - lo);
    return true;
  }
  case DYN_EXPR_UNARY: {
    if (e.op == DYN_OP_ADDRESS) {
      uint32_t loff = 0;
      if (!ctfe_eval_lvalue(c, fr, e.left, &loff)) return false;
      ctfe_write_ptr(c, dst_off, loff);
      return true;
    }
    if (e.op == DYN_OP_DEREF) {
      uint32_t loff = 0;
      if (!ctfe_eval_lvalue(c, fr, id, &loff)) return false;
      uint64_t sz = ctfe_type_size(c, t);
      if (dst_off && sz && loff + sz <= c->mem_used && dst_off + sz <= c->mem_used)
        memmove(c->mem + dst_off, c->mem + loff, (size_t)sz);
      return true;
    }
    DynType lt = sema_underlying_type(c->a, c->a->expressions[e.left].type);
    uint32_t lo = ctfe_alloc(c, ctfe_type_size(c, lt), ctfe_type_align(c, lt), e.span);
    if (!lo || !ctfe_eval_expr(c, fr, e.left, lo)) return false;
    if (e.op == DYN_OP_NOT) {
      c->mem[dst_off] = c->mem[lo] ? 0 : 1;
      return true;
    }
    if (e.op == DYN_OP_BIT_NOT) {
      if (t == DYN_TYPE_I128 || t == DYN_TYPE_U128) {
        DynU128 v = ctfe_read_u128(c, lo);
        ctfe_write_u128(c, dst_off, (DynU128){~v.lo, ~v.hi});
        return true;
      }
      uint64_t v = ctfe_read_u64(c, lo, lt);
      ctfe_write_u64(c, dst_off, t, (~v) & ctfe_mask_u64(ctfe_int_bits(c, t)));
      return true;
    }
    if (e.op == DYN_OP_NEG) {
      if (t == DYN_TYPE_F32 || t == DYN_TYPE_F64) {
        ctfe_write_f64(c, dst_off, t, -ctfe_read_f64(c, lo, lt));
        return true;
      }
      if (t == DYN_TYPE_I128 || t == DYN_TYPE_U128) {
        DynU128 v = ctfe_read_u128(c, lo);
        if (!e.wrap && t == DYN_TYPE_I128 && v.lo == 0 && v.hi == (UINT64_C(1) << 63)) {
          ctfe_fail(c, e.span, "integer negation overflow in compile-time evaluation");
          return false;
        }
        uint64_t lo_neg = 0 - v.lo;
        uint64_t hi_neg = 0 - v.hi - (v.lo != 0 ? 1 : 0);
        ctfe_write_u128(c, dst_off, (DynU128){lo_neg, hi_neg});
        return true;
      }
      uint64_t v = ctfe_read_u64(c, lo, lt);
      unsigned bits = ctfe_int_bits(c, t);
      int64_t sv = ctfe_sext_i64(v, bits);
      int64_t min_v = bits == 64 ? INT64_MIN : -(INT64_C(1) << (bits - 1));
      if (!e.wrap && sv == min_v) {
        ctfe_fail(c, e.span, "integer negation overflow in compile-time evaluation");
        return false;
      }
      ctfe_write_u64(c, dst_off, t, (uint64_t)(0 - (uint64_t)sv) & ctfe_mask_u64(bits));
      return true;
    }
    ctfe_fail(c, e.span, "unsupported unary operator in compile-time evaluation");
    return false;
  }
  case DYN_EXPR_BINARY: {
    if (e.op == DYN_OP_LOGICAL_AND || e.op == DYN_OP_LOGICAL_OR) {
      uint32_t lo = ctfe_alloc(c, 1, 1, e.span);
      if (!lo || !ctfe_eval_expr(c, fr, e.left, lo)) return false;
      bool lv = c->mem[lo] != 0;
      if (e.op == DYN_OP_LOGICAL_AND && !lv) { c->mem[dst_off] = 0; return true; }
      if (e.op == DYN_OP_LOGICAL_OR && lv) { c->mem[dst_off] = 1; return true; }
      return ctfe_eval_expr(c, fr, e.right, dst_off);
    }
    DynType lt = sema_underlying_type(c->a, c->a->expressions[e.left].type);
    DynType rt = sema_underlying_type(c->a, c->a->expressions[e.right].type);
    uint32_t lo = ctfe_alloc(c, ctfe_type_size(c, lt), ctfe_type_align(c, lt), e.span);
    uint32_t ro = ctfe_alloc(c, ctfe_type_size(c, rt), ctfe_type_align(c, rt), e.span);
    if (!lo || !ro || !ctfe_eval_expr(c, fr, e.left, lo) || !ctfe_eval_expr(c, fr, e.right, ro))
      return false;
    if (lt == DYN_TYPE_STRING && rt == DYN_TYPE_STRING && (e.op == DYN_OP_EQ || e.op == DYN_OP_NE)) {
      uint32_t lp = 0, rp = 0; uint64_t ll = 0, rl = 0;
      ctfe_read_slice(c, lo, &lp, &ll);
      ctfe_read_slice(c, ro, &rp, &rl);
      bool eq = (ll == rl) && (ll == 0 || (lp && rp && memcmp(c->mem + lp, c->mem + rp, (size_t)ll) == 0));
      c->mem[dst_off] = (e.op == DYN_OP_EQ ? eq : !eq) ? 1 : 0;
      return true;
    }
    if (lt == DYN_TYPE_F32 || lt == DYN_TYPE_F64) {
      double a = ctfe_read_f64(c, lo, lt), b = ctfe_read_f64(c, ro, rt);
      if (e.op == DYN_OP_ADD) ctfe_write_f64(c, dst_off, t, a + b);
      else if (e.op == DYN_OP_SUB) ctfe_write_f64(c, dst_off, t, a - b);
      else if (e.op == DYN_OP_MUL) ctfe_write_f64(c, dst_off, t, a * b);
      else if (e.op == DYN_OP_DIV) ctfe_write_f64(c, dst_off, t, a / b);
      else if (e.op == DYN_OP_EQ) c->mem[dst_off] = a == b ? 1 : 0;
      else if (e.op == DYN_OP_NE) c->mem[dst_off] = a != b ? 1 : 0;
      else if (e.op == DYN_OP_LT) c->mem[dst_off] = a < b ? 1 : 0;
      else if (e.op == DYN_OP_LE) c->mem[dst_off] = a <= b ? 1 : 0;
      else if (e.op == DYN_OP_GT) c->mem[dst_off] = a > b ? 1 : 0;
      else if (e.op == DYN_OP_GE) c->mem[dst_off] = a >= b ? 1 : 0;
      else { ctfe_fail(c, e.span, "unsupported float operator in compile-time evaluation"); return false; }
      return true;
    }
    if (lt == DYN_TYPE_BOOL) {
      bool a = c->mem[lo] != 0, b = c->mem[ro] != 0;
      c->mem[dst_off] = (e.op == DYN_OP_EQ ? (a == b) : (a != b)) ? 1 : 0;
      return true;
    }
    if (dyn_type_is_pointer(lt) || lt == DYN_TYPE_RAWPTR || lt == DYN_TYPE_CSTR) {
      uint32_t a = ctfe_read_ptr(c, lo), b = ctfe_read_ptr(c, ro);
      c->mem[dst_off] = (e.op == DYN_OP_EQ ? (a == b) : (a != b)) ? 1 : 0;
      return true;
    }
    if (dyn_type_is_enum(lt)) {
      DynType tt = c->a->enums[lt - DYN_TYPE_ENUM_BASE].tag_type;
      uint64_t a = ctfe_read_u64(c, lo, tt), b = ctfe_read_u64(c, ro, tt);
      c->mem[dst_off] = (e.op == DYN_OP_EQ ? (a == b) : (a != b)) ? 1 : 0;
      return true;
    }
    if (dyn_type_is_struct(lt) && (e.op == DYN_OP_EQ || e.op == DYN_OP_NE)) {
      bool eq = ctfe_values_equal(c, lt, lo, ro, 0);
      c->mem[dst_off] = (e.op == DYN_OP_EQ ? eq : !eq) ? 1 : 0;
      return true;
    }
    if (lt == DYN_TYPE_I128 || lt == DYN_TYPE_U128) {
      DynU128 a = ctfe_read_u128(c, lo);
      bool is_s = lt == DYN_TYPE_I128;
      if (e.op == DYN_OP_SHL || e.op == DYN_OP_SHR) {
        uint64_t sh = (rt == DYN_TYPE_I128 || rt == DYN_TYPE_U128) ? ctfe_read_u128(c, ro).lo : ctfe_read_u64(c, ro, rt);
        if (sh >= 128) { ctfe_fail(c, e.span, "shift count out of range in compile-time evaluation"); return false; }
        DynU128 out = {0, 0};
        if (e.op == DYN_OP_SHL) {
          if (sh == 0) out = a;
          else if (sh < 64) { out.lo = a.lo << sh; out.hi = (a.hi << sh) | (a.lo >> (64 - sh)); }
          else { out.lo = 0; out.hi = a.lo << (sh - 64); }
        } else {
          if (sh == 0) out = a;
          else if (sh < 64) {
            out.lo = (a.lo >> sh) | (a.hi << (64 - sh));
            out.hi = is_s ? (uint64_t)((int64_t)a.hi >> sh) : (a.hi >> sh);
          } else {
            out.lo = is_s ? (uint64_t)((int64_t)a.hi >> (sh - 64)) : (a.hi >> (sh - 64));
            out.hi = is_s && ((int64_t)a.hi < 0) ? ~UINT64_C(0) : 0;
          }
        }
        ctfe_write_u128(c, dst_off, out);
        return true;
      }
      DynU128 b = ctfe_read_u128(c, ro);
      if (e.op >= DYN_OP_EQ && e.op <= DYN_OP_GE) {
        int cmp;
        if (a.hi != b.hi) cmp = is_s ? ((int64_t)a.hi < (int64_t)b.hi ? -1 : 1) : (a.hi < b.hi ? -1 : 1);
        else cmp = a.lo < b.lo ? -1 : (a.lo > b.lo ? 1 : 0);
        bool r = e.op == DYN_OP_EQ ? cmp == 0 : e.op == DYN_OP_NE ? cmp != 0 :
                 e.op == DYN_OP_LT ? cmp < 0 : e.op == DYN_OP_LE ? cmp <= 0 :
                 e.op == DYN_OP_GT ? cmp > 0 : cmp >= 0;
        c->mem[dst_off] = r ? 1 : 0;
        return true;
      }
      DynU128 out = {0, 0};
      if (e.op == DYN_OP_BIT_AND) { out.lo = a.lo & b.lo; out.hi = a.hi & b.hi; }
      else if (e.op == DYN_OP_BIT_OR) { out.lo = a.lo | b.lo; out.hi = a.hi | b.hi; }
      else if (e.op == DYN_OP_BIT_XOR) { out.lo = a.lo ^ b.lo; out.hi = a.hi ^ b.hi; }
      else if (e.op == DYN_OP_ADD) { out.lo = a.lo + b.lo; out.hi = a.hi + b.hi + (out.lo < a.lo ? 1 : 0); }
      else if (e.op == DYN_OP_SUB) { out.lo = a.lo - b.lo; out.hi = a.hi - b.hi - (a.lo < b.lo ? 1 : 0); }
      else { ctfe_fail(c, e.span, "unsupported 128-bit operator in compile-time evaluation"); return false; }
      ctfe_write_u128(c, dst_off, out);
      return true;
    }
    uint64_t lu = ctfe_read_u64(c, lo, lt), ru = ctfe_read_u64(c, ro, rt);
    if (e.op >= DYN_OP_EQ && e.op <= DYN_OP_GE) {
      bool ls = ctfe_is_signed_int(lt), rs = ctfe_is_signed_int(rt);
      bool r = false;
      if (ls && rs) {
        int64_t a = (int64_t)lu, b = (int64_t)ru;
        if (e.op == DYN_OP_EQ) r = a == b;
        else if (e.op == DYN_OP_NE) r = a != b;
        else if (e.op == DYN_OP_LT) r = a < b;
        else if (e.op == DYN_OP_LE) r = a <= b;
        else if (e.op == DYN_OP_GT) r = a > b;
        else if (e.op == DYN_OP_GE) r = a >= b;
      } else if (!ls && !rs) {
        if (e.op == DYN_OP_EQ) r = lu == ru;
        else if (e.op == DYN_OP_NE) r = lu != ru;
        else if (e.op == DYN_OP_LT) r = lu < ru;
        else if (e.op == DYN_OP_LE) r = lu <= ru;
        else if (e.op == DYN_OP_GT) r = lu > ru;
        else if (e.op == DYN_OP_GE) r = lu >= ru;
      } else if (ls) {
        int64_t a = (int64_t)lu;
        int cmp = a < 0 ? -1 : ((uint64_t)a < ru ? -1 : ((uint64_t)a > ru ? 1 : 0));
        if (e.op == DYN_OP_EQ) r = cmp == 0;
        else if (e.op == DYN_OP_NE) r = cmp != 0;
        else if (e.op == DYN_OP_LT) r = cmp < 0;
        else if (e.op == DYN_OP_LE) r = cmp <= 0;
        else if (e.op == DYN_OP_GT) r = cmp > 0;
        else if (e.op == DYN_OP_GE) r = cmp >= 0;
      } else {
        int64_t b = (int64_t)ru;
        int cmp = b < 0 ? 1 : (lu < (uint64_t)b ? -1 : (lu > (uint64_t)b ? 1 : 0));
        if (e.op == DYN_OP_EQ) r = cmp == 0;
        else if (e.op == DYN_OP_NE) r = cmp != 0;
        else if (e.op == DYN_OP_LT) r = cmp < 0;
        else if (e.op == DYN_OP_LE) r = cmp <= 0;
        else if (e.op == DYN_OP_GT) r = cmp > 0;
        else if (e.op == DYN_OP_GE) r = cmp >= 0;
      }
      c->mem[dst_off] = r ? 1 : 0;
      return true;
    }
    uint64_t res = 0;
    if (!ctfe_check_int_op(c, t, (DynOperator)e.op, e.wrap, lu, ru, &res, e.span)) return false;
    ctfe_write_u64(c, dst_off, t, res);
    return true;
  }
  case DYN_EXPR_CONVERT:
  case DYN_EXPR_CAST: {
    DynType st = sema_underlying_type(c->a, c->a->expressions[e.left].type);
    uint32_t so = ctfe_alloc(c, ctfe_type_size(c, st), ctfe_type_align(c, st), e.span);
    if (!so || !ctfe_eval_expr(c, fr, e.left, so)) return false;
    if (st == t) {
      uint64_t sz = ctfe_type_size(c, t);
      if (dst_off && sz) memmove(c->mem + dst_off, c->mem + so, (size_t)sz);
      return true;
    }
    if ((st == DYN_TYPE_STRING && dyn_type_is_slice(t)) ||
        (dyn_type_is_slice(st) && (t == DYN_TYPE_STRING || dyn_type_is_slice(t)))) {
      uint32_t p = 0; uint64_t l = 0;
      ctfe_read_slice(c, so, &p, &l);
      ctfe_write_slice(c, dst_off, p, l);
      return true;
    }
    if ((dyn_type_is_pointer(st) || st == DYN_TYPE_RAWPTR) &&
        (dyn_type_is_pointer(t) || t == DYN_TYPE_RAWPTR)) {
      ctfe_write_ptr(c, dst_off, ctfe_read_ptr(c, so));
      return true;
    }
    if ((st == DYN_TYPE_F32 || st == DYN_TYPE_F64) && (t == DYN_TYPE_F32 || t == DYN_TYPE_F64)) {
      ctfe_write_f64(c, dst_off, t, ctfe_read_f64(c, so, st));
      return true;
    }
    if ((st == DYN_TYPE_F32 || st == DYN_TYPE_F64) && (ctfe_is_signed_int(t) || ctfe_is_unsigned_int(t))) {
      double d = ctfe_read_f64(c, so, st);
      if (ctfe_is_signed_int(t)) ctfe_write_u64(c, dst_off, t, (uint64_t)(int64_t)d);
      else ctfe_write_u64(c, dst_off, t, (uint64_t)d);
      return true;
    }
    if ((ctfe_is_signed_int(st) || ctfe_is_unsigned_int(st)) && (t == DYN_TYPE_F32 || t == DYN_TYPE_F64)) {
      uint64_t u = ctfe_read_u64(c, so, st);
      double d = ctfe_is_signed_int(st) ? (double)(int64_t)u : (double)u;
      ctfe_write_f64(c, dst_off, t, d);
      return true;
    }
    if ((ctfe_is_signed_int(st) || ctfe_is_unsigned_int(st) || st == DYN_TYPE_BOOL || dyn_type_is_enum(st)) &&
        (ctfe_is_signed_int(t) || ctfe_is_unsigned_int(t) || t == DYN_TYPE_BOOL || dyn_type_is_enum(t))) {
      DynType rt = dyn_type_is_enum(st) ? c->a->enums[st - DYN_TYPE_ENUM_BASE].tag_type : st;
      if (rt == DYN_TYPE_I128 || rt == DYN_TYPE_U128 || t == DYN_TYPE_I128 || t == DYN_TYPE_U128) {
        DynU128 v = {0, 0};
        if (rt == DYN_TYPE_I128 || rt == DYN_TYPE_U128) {
          v = ctfe_read_u128(c, so);
        } else {
          uint64_t u = rt == DYN_TYPE_BOOL ? (uint64_t)(c->mem[so] != 0) : ctfe_read_u64(c, so, rt);
          v.lo = u;
          v.hi = (ctfe_is_signed_int(rt) && (int64_t)u < 0) ? ~UINT64_C(0) : 0;
        }
        if (t == DYN_TYPE_I128 || t == DYN_TYPE_U128) ctfe_write_u128(c, dst_off, v);
        else if (t == DYN_TYPE_BOOL) c->mem[dst_off] = (v.lo | v.hi) != 0 ? 1 : 0;
        else if (dyn_type_is_enum(t)) ctfe_write_u64(c, dst_off, c->a->enums[t - DYN_TYPE_ENUM_BASE].tag_type, v.lo);
        else ctfe_write_u64(c, dst_off, t, v.lo & ctfe_mask_u64(ctfe_int_bits(c, t)));
        return true;
      }
      uint64_t u = rt == DYN_TYPE_BOOL ? (uint64_t)(c->mem[so] != 0) : ctfe_read_u64(c, so, rt);
      if (t == DYN_TYPE_BOOL) c->mem[dst_off] = u != 0 ? 1 : 0;
      else if (dyn_type_is_enum(t)) ctfe_write_u64(c, dst_off, c->a->enums[t - DYN_TYPE_ENUM_BASE].tag_type, u);
      else ctfe_write_u64(c, dst_off, t, u & ctfe_mask_u64(ctfe_int_bits(c, t)));
      return true;
    }
    ctfe_fail(c, e.span, "unsupported cast/conversion in compile-time evaluation");
    return false;
  }
  case DYN_EXPR_BITCAST: {
    DynType st = sema_underlying_type(c->a, c->a->expressions[e.left].type);
    uint64_t sz = ctfe_type_size(c, t);
    uint32_t so = ctfe_alloc(c, ctfe_type_size(c, st), ctfe_type_align(c, st), e.span);
    if (!so || !ctfe_eval_expr(c, fr, e.left, so)) return false;
    if (dst_off && sz && so + sz <= c->mem_used && dst_off + sz <= c->mem_used)
      memcpy(c->mem + dst_off, c->mem + so, (size_t)sz);
    return true;
  }
  case DYN_EXPR_CALL:
  case DYN_EXPR_INDIRECT_CALL: {
    uint32_t fn_id = UINT32_MAX;
    if (e.kind == DYN_EXPR_CALL) {
      fn_id = (uint32_t)e.integer;
    } else {
      uint32_t fp_off = ctfe_alloc(c, c->ptr_size, c->ptr_size, e.span);
      if (!fp_off || !ctfe_eval_expr(c, fr, e.left, fp_off)) return false;
      uint32_t enc = ctfe_read_ptr(c, fp_off);
      if (!enc || enc - 1 >= c->a->function_count) {
        ctfe_fail(c, e.span, "nil or invalid function pointer call in compile-time evaluation");
        return false;
      }
      fn_id = enc - 1;
    }
    uint32_t argc = e.item_count;
    uint32_t arg_offs_stack[16];
    uint32_t *arg_offs = argc <= 16 ? arg_offs_stack : calloc(argc, sizeof(uint32_t));
    if (!arg_offs) { ctfe_fail(c, e.span, "out of memory"); return false; }
    bool ok = true;
    for (uint32_t i = 0; i < argc && ok; ++i) {
      DynExprId ae = c->a->items[e.item_start + i].expression;
      DynType at = c->a->expressions[ae].type;
      uint32_t ao = ctfe_alloc(c, ctfe_type_size(c, at), ctfe_type_align(c, at), e.span);
      if (!ao || !ctfe_eval_expr(c, fr, ae, ao)) ok = false;
      else arg_offs[i] = ao;
    }
    if (ok) ok = ctfe_call_fn(c, fn_id, arg_offs, argc, dst_off, e.span);
    if (arg_offs != arg_offs_stack) free(arg_offs);
    return ok;
  }
  default:
    ctfe_fail(c, e.span, "unsupported expression in compile-time evaluation");
    return false;
  }
}

static bool ctfe_eval_stmt(Ctfe *c, CtfeFrame *fr, uint32_t stmt_id) {
  if (stmt_id >= c->a->statement_count) return true;
  const DynAstStmt st = c->a->statements[stmt_id];
  if (!ctfe_step(c, st.span)) return false;

  switch (st.kind) {
  case DYN_STMT_LOCAL: {
    if (st.local_id < fr->local_start || st.local_id >= fr->local_start + fr->local_count)
      return true;
    DynType lt = c->a->locals[st.local_id].type;
    uint32_t loff = ctfe_alloc(c, ctfe_type_size(c, lt), ctfe_type_align(c, lt), st.span);
    if (!loff) return false;
    fr->local_offs[st.local_id - fr->local_start] = loff;
    if (st.expression != DYN_NO_EXPR)
      return ctfe_eval_expr(c, fr, st.expression, loff);
    return true;
  }
  case DYN_STMT_ASSIGN: {
    uint32_t loff = 0;
    DynType lt = DYN_TYPE_ERROR;
    if (st.target != DYN_NO_EXPR) {
      if (!ctfe_eval_lvalue(c, fr, st.target, &loff)) return false;
      lt = sema_underlying_type(c->a, c->a->expressions[st.target].type);
    } else if (st.local_id != UINT32_MAX) {
      if (!fr || st.local_id < fr->local_start || st.local_id >= fr->local_start + fr->local_count) {
        ctfe_fail(c, st.span, "local variable out of scope in compile-time evaluation");
        return false;
      }
      loff = fr->local_offs[st.local_id - fr->local_start];
      lt = sema_underlying_type(c->a, c->a->locals[st.local_id].type);
      if (!loff) { ctfe_fail(c, st.span, "uninitialized local in compile-time evaluation"); return false; }
    } else {
      /* Discard assignment `_ = expr`. */
      if (st.expression != DYN_NO_EXPR) {
        DynType et = c->a->expressions[st.expression].type;
        uint32_t tmp = et == DYN_TYPE_VOID ? 0 : ctfe_alloc(c, ctfe_type_size(c, et), ctfe_type_align(c, et), st.span);
        return ctfe_eval_expr(c, fr, st.expression, tmp);
      }
      return true;
    }
    if (st.assignment_op == DYN_OP_NONE)
      return ctfe_eval_expr(c, fr, st.expression, loff);
    DynType rt = sema_underlying_type(c->a, c->a->expressions[st.expression].type);
    uint32_t roff = ctfe_alloc(c, ctfe_type_size(c, rt), ctfe_type_align(c, rt), st.span);
    if (!roff || !ctfe_eval_expr(c, fr, st.expression, roff)) return false;
    if (lt == DYN_TYPE_F32 || lt == DYN_TYPE_F64) {
      double a = ctfe_read_f64(c, loff, lt), b = ctfe_read_f64(c, roff, rt);
      if (st.assignment_op == DYN_OP_ADD) ctfe_write_f64(c, loff, lt, a + b);
      else if (st.assignment_op == DYN_OP_SUB) ctfe_write_f64(c, loff, lt, a - b);
      else if (st.assignment_op == DYN_OP_MUL) ctfe_write_f64(c, loff, lt, a * b);
      else if (st.assignment_op == DYN_OP_DIV) ctfe_write_f64(c, loff, lt, a / b);
      else { ctfe_fail(c, st.span, "unsupported float compound assignment in CTFE"); return false; }
      return true;
    }
    uint64_t lu = ctfe_read_u64(c, loff, lt), ru = ctfe_read_u64(c, roff, rt), res = 0;
    if (!ctfe_check_int_op(c, lt, (DynOperator)st.assignment_op, false, lu, ru, &res, st.span))
      return false;
    ctfe_write_u64(c, loff, lt, res);
    return true;
  }
  case DYN_STMT_EXPR: {
    if (st.expression == DYN_NO_EXPR) return true;
    DynType et = c->a->expressions[st.expression].type;
    uint32_t tmp = et == DYN_TYPE_VOID ? 0 : ctfe_alloc(c, ctfe_type_size(c, et), ctfe_type_align(c, et), st.span);
    return ctfe_eval_expr(c, fr, st.expression, tmp);
  }
  case DYN_STMT_RETURN: {
    if (st.expression != DYN_NO_EXPR && fr->ret_off) {
      if (!ctfe_eval_expr(c, fr, st.expression, fr->ret_off)) return false;
    }
    c->flow = CTFE_FLOW_RETURN;
    return true;
  }
  case DYN_STMT_IF: {
    bool cond = true;
    if (!st.bare_block && st.expression != DYN_NO_EXPR) {
      uint32_t co = ctfe_alloc(c, 1, 1, st.span);
      if (!co || !ctfe_eval_expr(c, fr, st.expression, co)) return false;
      cond = c->mem[co] != 0;
    }
    if (cond) return ctfe_eval_block(c, fr, st.body_start, st.body_count);
    if (st.else_count) return ctfe_eval_block(c, fr, st.else_start, st.else_count);
    return true;
  }
  case DYN_STMT_FOR: {
    if (st.for_range) {
      bool has_var = st.local_id != UINT32_MAX && fr &&
                     st.local_id >= fr->local_start && st.local_id < fr->local_start + fr->local_count;
      DynType lt = has_var ? sema_underlying_type(c->a, c->a->locals[st.local_id].type)
                           : sema_underlying_type(c->a, c->a->expressions[st.target].type);
      uint32_t lo = ctfe_alloc(c, ctfe_type_size(c, lt), ctfe_type_align(c, lt), st.span);
      uint32_t hi_o = ctfe_alloc(c, ctfe_type_size(c, lt), ctfe_type_align(c, lt), st.span);
      if (!lo || !hi_o) return false;
      if (!ctfe_eval_expr(c, fr, st.target, lo) || !ctfe_eval_expr(c, fr, st.expression, hi_o))
        return false;
      if (has_var) fr->local_offs[st.local_id - fr->local_start] = lo;
      bool is_signed = ctfe_is_signed_int(lt);
      uint64_t cur = ctfe_read_u64(c, lo, lt);
      uint64_t hi = ctfe_read_u64(c, hi_o, lt);
      for (;;) {
        if (!ctfe_step(c, st.span)) return false;
        bool done = is_signed
                        ? (st.for_inclusive ? (int64_t)cur > (int64_t)hi : (int64_t)cur >= (int64_t)hi)
                        : (st.for_inclusive ? cur > hi : cur >= hi);
        if (done) break;
        ctfe_write_u64(c, lo, lt, cur);
        if (!ctfe_eval_block(c, fr, st.body_start, st.body_count)) return false;
        if (c->flow == CTFE_FLOW_BREAK && c->target_loop == st.loop_id) { c->flow = CTFE_FLOW_NONE; break; }
        if (c->flow == CTFE_FLOW_CONTINUE && c->target_loop == st.loop_id) c->flow = CTFE_FLOW_NONE;
        if (c->flow != CTFE_FLOW_NONE) return true;
        if (st.for_inclusive && cur == hi) break;
        ++cur;
      }
      return true;
    }
    if (st.target != DYN_NO_EXPR) {
      /* Iteration over array, slice, or str (`st.target` holds the collection). */
      DynType bt = sema_underlying_type(c->a, c->a->expressions[st.target].type);
      uint32_t base_ptr = 0;
      uint64_t len = 0;
      DynType elem_t = DYN_TYPE_U8;
      if (dyn_type_is_array(bt)) {
        DynAstArray ar = c->a->arrays[bt - DYN_TYPE_ARRAY_BASE];
        len = ar.length;
        elem_t = ar.element;
        DynExprKind tk = c->a->expressions[st.target].kind;
        bool is_lval = tk == DYN_EXPR_NAME || tk == DYN_EXPR_GLOBAL ||
                       tk == DYN_EXPR_FIELD || tk == DYN_EXPR_INDEX ||
                       (tk == DYN_EXPR_UNARY && c->a->expressions[st.target].op == DYN_OP_DEREF);
        if (st.for_pointer || is_lval) {
          if (!ctfe_eval_lvalue(c, fr, st.target, &base_ptr)) return false;
        } else {
          base_ptr = ctfe_alloc(c, ctfe_type_size(c, bt), ctfe_type_align(c, bt), st.span);
          if (!base_ptr || !ctfe_eval_expr(c, fr, st.target, base_ptr)) return false;
        }
      } else if (dyn_type_is_slice(bt) || bt == DYN_TYPE_STRING) {
        uint32_t sl_off = ctfe_alloc(c, c->ptr_size * 2, c->ptr_size, st.span);
        if (!sl_off || !ctfe_eval_expr(c, fr, st.target, sl_off)) return false;
        ctfe_read_slice(c, sl_off, &base_ptr, &len);
        elem_t = bt == DYN_TYPE_STRING ? DYN_TYPE_U8 : c->a->slices[bt - DYN_TYPE_SLICE_BASE].element;
      } else {
        ctfe_fail(c, st.span, "unsupported for-in sequence in compile-time evaluation");
        return false;
      }
      uint64_t esz = ctfe_type_size(c, elem_t);
      if (len > 0 && esz > 0 && (!base_ptr || (uint64_t)base_ptr + len * esz > c->mem_used)) {
        ctfe_fail(c, st.span, "out-of-bounds sequence in compile-time evaluation");
        return false;
      }
      bool has_var = st.local_id != UINT32_MAX && fr &&
                     st.local_id >= fr->local_start && st.local_id < fr->local_start + fr->local_count;
      uint32_t vo = 0;
      if (has_var) {
        DynType vlt = c->a->locals[st.local_id].type;
        vo = ctfe_alloc(c, ctfe_type_size(c, vlt), ctfe_type_align(c, vlt), st.span);
        if (!vo) return false;
        fr->local_offs[st.local_id - fr->local_start] = vo;
      }
      uint32_t io = 0;
      bool has_idx = st.for_index && has_var && st.local_id + 1 < fr->local_start + fr->local_count;
      if (has_idx) {
        io = ctfe_alloc(c, c->ptr_size, c->ptr_size, st.span);
        if (!io) return false;
        fr->local_offs[st.local_id + 1 - fr->local_start] = io;
      }
      for (uint64_t idx = 0; idx < len; ++idx) {
        if (!ctfe_step(c, st.span)) return false;
        uint32_t elem_off = base_ptr + (uint32_t)(idx * esz);
        if (has_var) {
          if (st.for_pointer) ctfe_write_ptr(c, vo, elem_off);
          else if (esz) memcpy(c->mem + vo, c->mem + elem_off, (size_t)esz);
        }
        if (has_idx) ctfe_write_u64(c, io, DYN_TYPE_USIZE, idx);
        if (!ctfe_eval_block(c, fr, st.body_start, st.body_count)) return false;
        if (c->flow == CTFE_FLOW_BREAK && c->target_loop == st.loop_id) { c->flow = CTFE_FLOW_NONE; break; }
        if (c->flow == CTFE_FLOW_CONTINUE && c->target_loop == st.loop_id) c->flow = CTFE_FLOW_NONE;
        if (c->flow != CTFE_FLOW_NONE) return true;
      }
      return true;
    }
    /* Condition or infinite loop. */
    for (;;) {
      if (!ctfe_step(c, st.span)) return false;
      if (st.expression != DYN_NO_EXPR) {
        uint32_t co = ctfe_alloc(c, 1, 1, st.span);
        if (!co || !ctfe_eval_expr(c, fr, st.expression, co)) return false;
        if (!c->mem[co]) break;
      }
      if (!ctfe_eval_block(c, fr, st.body_start, st.body_count)) return false;
      if (c->flow == CTFE_FLOW_BREAK && c->target_loop == st.loop_id) { c->flow = CTFE_FLOW_NONE; break; }
      if (c->flow == CTFE_FLOW_CONTINUE && c->target_loop == st.loop_id) c->flow = CTFE_FLOW_NONE;
      if (c->flow != CTFE_FLOW_NONE) return true;
    }
    return true;
  }
  case DYN_STMT_BREAK:
    c->flow = CTFE_FLOW_BREAK;
    c->target_loop = st.target_loop_id;
    return true;
  case DYN_STMT_CONTINUE:
    c->flow = CTFE_FLOW_CONTINUE;
    c->target_loop = st.target_loop_id;
    return true;
  case DYN_STMT_CASE: {
    DynType sbt = sema_underlying_type(c->a, c->a->expressions[st.expression].type);
    uint32_t so = ctfe_alloc(c, ctfe_type_size(c, sbt), ctfe_type_align(c, sbt), st.span);
    if (!so || !ctfe_eval_expr(c, fr, st.expression, so)) return false;
    for (uint32_t ai = 0; ai < st.case_arm_count; ++ai) {
      DynAstCaseArm arm = c->a->case_arms[st.case_arm_start + ai];
      bool matched = arm.wildcard;
      for (uint32_t pi = 0; pi < arm.pattern_count && !matched; ++pi) {
        DynAstPattern pat = c->a->patterns[arm.pattern_start + pi];
        if (sbt == DYN_TYPE_STRING) {
          uint32_t sp = 0, pp = 0; uint64_t sl = 0, pl = 0;
          ctfe_read_slice(c, so, &sp, &sl);
          uint32_t po = ctfe_alloc(c, c->ptr_size * 2, c->ptr_size, pat.span);
          if (!po || !ctfe_eval_expr(c, fr, pat.first, po)) return false;
          ctfe_read_slice(c, po, &pp, &pl);
          matched = (sl == pl) && (sl == 0 || memcmp(c->mem + sp, c->mem + pp, (size_t)sl) == 0);
        } else if (dyn_type_is_enum(sbt)) {
          const DynAstEnum *en = &c->a->enums[sbt - DYN_TYPE_ENUM_BASE];
          uint64_t sv = ctfe_read_u64(c, so, en->tag_type);
          uint64_t pv = c->a->variants[pat.variant].tag;
          matched = (sv == pv);
        } else {
          uint64_t sv = ctfe_read_u64(c, so, sbt);
          if (pat.range) {
            if (pat.is_signed) {
              int64_t v = (int64_t)sv, a = (int64_t)pat.first_value, b = (int64_t)pat.last_value;
              matched = pat.inclusive ? (v >= a && v <= b) : (v >= a && v < b);
            } else {
              matched = pat.inclusive ? (sv >= pat.first_value && sv <= pat.last_value)
                                      : (sv >= pat.first_value && sv < pat.last_value);
            }
          } else {
            matched = (sv == pat.first_value);
          }
        }
      }
      if (matched) {
        if (arm.local_id != UINT32_MAX && dyn_type_is_enum(sbt)) {
          const DynAstEnum *en = &c->a->enums[sbt - DYN_TYPE_ENUM_BASE];
          uint64_t poff = ctfe_enum_payload_offset(c, en);
          DynType bt = c->a->locals[arm.local_id].type;
          uint32_t bo = ctfe_alloc(c, ctfe_type_size(c, bt), ctfe_type_align(c, bt), arm.span);
          if (!bo) return false;
          fr->local_offs[arm.local_id - fr->local_start] = bo;
          if (arm.pointer_binding) ctfe_write_ptr(c, bo, so + (uint32_t)poff);
          else {
            uint64_t psz = ctfe_type_size(c, bt);
            if (psz) memcpy(c->mem + bo, c->mem + so + poff, (size_t)psz);
          }
        }
        return ctfe_eval_block(c, fr, arm.body_start, arm.body_count);
      }
    }
    return true;
  }
  case DYN_STMT_DEFER:
    if (fr->defer_count < CTFE_MAX_DEFER) fr->defers[fr->defer_count++] = stmt_id;
    return true;
  case DYN_STMT_ASSERT:
  case DYN_STMT_TYPE_ALIAS:
    return true;
  case DYN_STMT_PANIC:
    ctfe_fail(c, st.span, "#panic reached during compile-time evaluation");
    return false;
  default:
    ctfe_fail(c, st.span, "unsupported statement in compile-time evaluation");
    return false;
  }
}

static bool ctfe_eval_block(Ctfe *c, CtfeFrame *fr, uint32_t start, uint32_t count) {
  uint32_t saved_defer = fr->defer_count;
  bool ok = true;
  for (uint32_t i = 0; i < count && ok && c->flow == CTFE_FLOW_NONE; ++i)
    ok = ctfe_eval_stmt(c, fr, c->a->children[start + i]);
  CtfeFlow saved_flow = c->flow;
  uint32_t saved_loop = c->target_loop;
  if (ok && fr->defer_count > saved_defer) {
    c->flow = CTFE_FLOW_NONE;
    while (fr->defer_count > saved_defer && ok) {
      uint32_t did = fr->defers[--fr->defer_count];
      DynAstStmt dst = c->a->statements[did];
      if (dst.defer_block) ok = ctfe_eval_block(c, fr, dst.body_start, dst.body_count);
      else if (dst.expression != DYN_NO_EXPR) {
        DynType et = c->a->expressions[dst.expression].type;
        uint32_t tmp = et == DYN_TYPE_VOID ? 0 : ctfe_alloc(c, ctfe_type_size(c, et), ctfe_type_align(c, et), dst.span);
        ok = ctfe_eval_expr(c, fr, dst.expression, tmp);
      }
    }
    if (ok) { c->flow = saved_flow; c->target_loop = saved_loop; }
  }
  fr->defer_count = saved_defer;
  return ok;
}

static bool ctfe_call_fn(Ctfe *c, uint32_t fn_id, const uint32_t *arg_offs, uint32_t argc,
                         uint32_t dst_off, DynSpan call_span) {
  if (fn_id >= c->a->function_count) {
    ctfe_fail(c, call_span, "invalid function call in compile-time evaluation");
    return false;
  }
  if (c->depth >= CTFE_MAX_DEPTH) {
    ctfe_fail(c, call_span, "compile-time evaluation exceeded call depth limit");
    return false;
  }
  DynAstFn *fn = &c->a->functions[fn_id];
  if (fn->foreign) {
    ctfe_fail(c, call_span, "cannot call foreign function during compile-time evaluation");
    return false;
  }
  if (fn->variadic || fn->in_region || fn->asm_only || fn->interface_only) {
    ctfe_fail(c, call_span, "cannot call variadic, asm, or 'in region' function during compile-time evaluation");
    return false;
  }
  if (!fn->sema_checked) {
    unsigned before = *c->errors;
    Sema saved = *c->sema;
    uint32_t caller_id = saved.current_function;
    uint32_t caller_lstart = (caller_id != UINT32_MAX && caller_id < c->a->function_count)
                                 ? c->a->functions[caller_id].local_start : 0;
    uint32_t caller_lcur = (uint32_t)c->a->local_count;
    c->sema->hoists = NULL;
    c->sema->hoist_count = 0;
    c->sema->hoist_capacity = 0;
    c->sema->active_loops = NULL;
    c->sema->active_loop_count = 0;
    c->sema->active_loop_capacity = 0;
    c->sema->locals = (SemaNames){0};
    c->sema->indexed_locals = 0;
    sema_check_function(c->sema, c->a, c->s, c->errors, fn_id);
    free(c->sema->hoists);
    free(c->sema->active_loops);
    free(c->sema->locals.buckets);
    free(c->sema->locals.next);
    SemaNames updated_fns = c->sema->functions, updated_globs = c->sema->globals;
    *c->sema = saved;
    c->sema->functions = updated_fns;
    c->sema->globals = updated_globs;
    if (caller_id != UINT32_MAX && caller_id < c->a->function_count) {
      uint32_t old_count = caller_lcur - caller_lstart;
      if (old_count == 0) {
        c->a->functions[caller_id].local_start = (uint32_t)c->a->local_count;
      } else if (c->a->local_count > caller_lcur) {
        uint32_t new_start = (uint32_t)c->a->local_count;
        c->a->functions[caller_id].local_count = old_count;
        if (el_relocate_fn_locals(c->a, caller_id)) {
          uint32_t delta = new_start - caller_lstart;
          for (uint32_t i = 0; i < c->sema->region_depth; ++i) {
            if (c->sema->region_stack[i].local_id >= caller_lstart &&
                c->sema->region_stack[i].local_id - caller_lstart < old_count)
              c->sema->region_stack[i].local_id += delta;
            if (c->sema->region_stack[i].owner_local != UINT32_MAX &&
                c->sema->region_stack[i].owner_local >= caller_lstart &&
                c->sema->region_stack[i].owner_local - caller_lstart < old_count)
              c->sema->region_stack[i].owner_local += delta;
          }
          for (uint32_t i = 0; i < c->sema->borrow_count; ++i) {
            if (c->sema->borrows[i].borrow_local >= caller_lstart &&
                c->sema->borrows[i].borrow_local - caller_lstart < old_count)
              c->sema->borrows[i].borrow_local += delta;
            if (c->sema->borrows[i].source_local >= caller_lstart &&
                c->sema->borrows[i].source_local - caller_lstart < old_count)
              c->sema->borrows[i].source_local += delta;
          }
          for (uint32_t i = 0; i < c->sema->cond_local_count; ++i) {
            if (c->sema->cond_locals[i] >= caller_lstart &&
                c->sema->cond_locals[i] - caller_lstart < old_count)
              c->sema->cond_locals[i] += delta;
          }
          for (size_t i = 0; i < c->sema->hoist_count; ++i) {
            if (c->sema->hoists[i].local >= caller_lstart &&
                c->sema->hoists[i].local - caller_lstart < old_count)
              c->sema->hoists[i].local += delta;
          }
          free(c->sema->locals.buckets);
          free(c->sema->locals.next);
          c->sema->locals = (SemaNames){0};
          c->sema->indexed_locals = 0;
        }
      }
    }
    fn = &c->a->functions[fn_id];
    if (*c->errors > before) {
      ctfe_fail(c, call_span, "compile-time callee contains errors");
      return false;
    }
  }
  if (fn->asm_only) {
    ctfe_fail(c, call_span, "cannot execute #asm function during compile-time evaluation");
    return false;
  }
  uint32_t lcount = fn->local_count;
  uint32_t *local_offs = lcount ? calloc(lcount, sizeof(uint32_t)) : NULL;
  if (lcount && !local_offs) { ctfe_fail(c, call_span, "out of memory"); return false; }

  CtfeFrame fr = {
      .fn_id = fn_id,
      .local_start = fn->local_start,
      .local_count = lcount,
      .local_offs = local_offs,
      .ret_off = dst_off,
      .ret_type = fn->return_type,
      .defer_count = 0
  };
  bool ok = true;
  for (uint32_t i = 0; i < fn->param_count && i < argc && ok; ++i) {
    DynAstParam p = c->a->params[fn->param_start + i];
    uint64_t sz = ctfe_type_size(c, p.type);
    uint32_t po = ctfe_alloc(c, sz, ctfe_type_align(c, p.type), call_span);
    if (!po) { ok = false; break; }
    if (sz && arg_offs[i] + sz <= c->mem_used)
      memcpy(c->mem + po, c->mem + arg_offs[i], (size_t)sz);
    if (p.local_id >= fr.local_start && p.local_id < fr.local_start + fr.local_count)
      fr.local_offs[p.local_id - fr.local_start] = po;
  }
  ++c->depth;
  if (ok) {
    uint32_t bstart = fn->body_start, bcount = fn->body_count;
    ok = ctfe_eval_block(c, &fr, bstart, bcount);
    if (c->flow == CTFE_FLOW_RETURN) c->flow = CTFE_FLOW_NONE;
  }
  --c->depth;
  free(local_offs);
  return ok;
}

static DynExprId ctfe_materialize(Ctfe *c, uint32_t off, DynType t, DynSpan span, unsigned depth) {
  if (depth > 64) {
    ctfe_fail(c, span, "compile-time value nesting too deep");
    return DYN_NO_EXPR;
  }
  DynType u = sema_underlying_type(c->a, t);
  if (u == DYN_TYPE_BOOL) {
    return sema_push_expr(c->a, (DynAstExpr){
        .kind = DYN_EXPR_BOOL, .type = t, .span = span, .boolean = c->mem[off] != 0});
  }
  if (u == DYN_TYPE_I128 || u == DYN_TYPE_U128) {
    DynU128 v = {0, 0};
    memcpy(&v.lo, c->mem + off, 8);
    memcpy(&v.hi, c->mem + off + 8, 8);
    if (c->a->int128_count == c->a->int128_capacity) {
      size_t nc = c->a->int128_capacity ? c->a->int128_capacity * 2 : 16;
      DynU128 *p = realloc(c->a->int128s, nc * sizeof(*p));
      if (!p) { c->a->allocation_failed = true; return DYN_NO_EXPR; }
      c->a->int128s = p;
      c->a->int128_capacity = nc;
    }
    uint64_t idx = c->a->int128_count;
    c->a->int128s[c->a->int128_count++] = v;
    return sema_push_expr(c->a, (DynAstExpr){
        .kind = DYN_EXPR_INT128, .type = t, .span = span, .integer = idx});
  }
  if (ctfe_is_signed_int(u) || ctfe_is_unsigned_int(u)) {
    uint64_t v = ctfe_read_u64(c, off, u);
    return sema_push_expr(c->a, (DynAstExpr){
        .kind = DYN_EXPR_INT, .type = t, .span = span, .integer = v});
  }
  if (u == DYN_TYPE_F32 || u == DYN_TYPE_F64) {
    double d = ctfe_read_f64(c, off, u);
    return sema_push_expr(c->a, (DynAstExpr){
        .kind = DYN_EXPR_FLOAT, .type = t, .span = span, .floating = d});
  }
  if (u == DYN_TYPE_STRING) {
    uint32_t ptr = 0; uint64_t len = 0;
    ctfe_read_slice(c, off, &ptr, &len);
    if (!ast_reserve_string(c->a)) return DYN_NO_EXPR;
    unsigned char *buf = dyn_ast_string_alloc(c->a, (size_t)len + 1);
    if (!buf) { c->a->allocation_failed = true; return DYN_NO_EXPR; }
    if (len && ptr + len <= c->mem_used) memcpy(buf, c->mem + ptr, (size_t)len);
    buf[len] = 0;
    uint32_t sid = (uint32_t)c->a->string_count;
    c->a->strings[c->a->string_count++] = (DynAstString){.data = buf, .length = (size_t)len};
    return sema_push_expr(c->a, (DynAstExpr){
        .kind = DYN_EXPR_STRING, .type = t, .span = span, .integer = sid});
  }
  if (dyn_type_is_pointer(u)) {
    DynType pointee = c->a->pointers[u - DYN_TYPE_POINTER_BASE].pointee;
    if (dyn_type_is_function(pointee)) {
      uint32_t enc = ctfe_read_ptr(c, off);
      if (!enc) return sema_push_expr(c->a, (DynAstExpr){.kind = DYN_EXPR_NIL, .type = t, .span = span});
      return sema_push_expr(c->a, (DynAstExpr){
          .kind = DYN_EXPR_FUNCTION, .type = t, .span = span, .integer = enc - 1});
    }
    uint32_t p = ctfe_read_ptr(c, off);
    if (!p) return sema_push_expr(c->a, (DynAstExpr){.kind = DYN_EXPR_NIL, .type = t, .span = span});
    ctfe_fail(c, span, "compile-time constant cannot contain a pointer to temporary storage");
    return DYN_NO_EXPR;
  }
  if (dyn_type_is_enum(u)) {
    const DynAstEnum *en = &c->a->enums[u - DYN_TYPE_ENUM_BASE];
    uint64_t tag = ctfe_read_u64(c, off, en->tag_type);
    uint32_t vid = UINT32_MAX;
    for (uint32_t i = 0; i < en->variant_count; ++i) {
      if (c->a->variants[en->variant_start + i].tag == tag) {
        vid = en->variant_start + i;
        break;
      }
    }
    if (vid == UINT32_MAX) {
      ctfe_fail(c, span, "invalid enum tag produced by compile-time evaluation");
      return DYN_NO_EXPR;
    }
    DynExprId payload = DYN_NO_EXPR;
    if (en->has_payload && c->a->variants[vid].payload_type != DYN_TYPE_VOID) {
      uint64_t poff = ctfe_enum_payload_offset(c, en);
      payload = ctfe_materialize(c, off + (uint32_t)poff, c->a->variants[vid].payload_type, span, depth + 1);
      if (payload == DYN_NO_EXPR) return DYN_NO_EXPR;
    }
    return sema_push_expr(c->a, (DynAstExpr){
        .kind = DYN_EXPR_ENUM, .type = t, .span = span, .left = payload, .integer = vid});
  }
  if (dyn_type_is_slice(u)) {
    DynAstSlice sl = c->a->slices[u - DYN_TYPE_SLICE_BASE];
    if (!sl.is_const) {
      ctfe_fail(c, span, "compile-time constant cannot materialize a mutable slice");
      return DYN_NO_EXPR;
    }
    uint32_t ptr = 0; uint64_t len = 0;
    ctfe_read_slice(c, off, &ptr, &len);
    if (len == 0)
      return sema_push_expr(c->a, (DynAstExpr){.kind = DYN_EXPR_NIL, .type = t, .span = span});
    uint64_t esz = ctfe_type_size(c, sl.element);
    if (!ptr || (esz && (uint64_t)ptr + len * esz > c->mem_used)) {
      ctfe_fail(c, span, "out-of-bounds slice in compile-time constant");
      return DYN_NO_EXPR;
    }
    DynExprId *elems = calloc((size_t)len, sizeof(DynExprId));
    if (!elems) { c->a->allocation_failed = true; return DYN_NO_EXPR; }
    for (uint64_t i = 0; i < len; ++i) {
      elems[i] = ctfe_materialize(c, ptr + (uint32_t)(i * esz), sl.element, span, depth + 1);
      if (elems[i] == DYN_NO_EXPR) { free(elems); return DYN_NO_EXPR; }
    }
    if (!ast_reserve_items(c->a, (size_t)len)) { free(elems); return DYN_NO_EXPR; }
    uint32_t istart = (uint32_t)c->a->item_count;
    for (uint64_t i = 0; i < len; ++i)
      c->a->items[c->a->item_count++] = (DynAstItem){.expression = elems[i], .field_index = (uint32_t)i};
    free(elems);
    DynType arr_t = sema_intern_array(c->a, sl.element, len);
    DynExprId arr = sema_push_expr(c->a, (DynAstExpr){
        .kind = DYN_EXPR_ARRAY, .type = arr_t, .span = span,
        .item_start = istart, .item_count = (uint32_t)len});
    if (arr == DYN_NO_EXPR) return DYN_NO_EXPR;
    return sema_push_expr(c->a, (DynAstExpr){
        .kind = DYN_EXPR_SLICE, .type = t, .span = span,
        .left = arr, .right = DYN_NO_EXPR, .integer = DYN_NO_EXPR});
  }
  if (dyn_type_is_array(u)) {
    DynAstArray ar = c->a->arrays[u - DYN_TYPE_ARRAY_BASE];
    uint64_t esz = ctfe_type_size(c, ar.element);
    DynExprId *elems = ar.length ? calloc((size_t)ar.length, sizeof(DynExprId)) : NULL;
    if (ar.length && !elems) { c->a->allocation_failed = true; return DYN_NO_EXPR; }
    for (uint64_t i = 0; i < ar.length; ++i) {
      elems[i] = ctfe_materialize(c, off + (uint32_t)(i * esz), ar.element, span, depth + 1);
      if (elems[i] == DYN_NO_EXPR) { free(elems); return DYN_NO_EXPR; }
    }
    if (!ast_reserve_items(c->a, (size_t)ar.length)) { free(elems); return DYN_NO_EXPR; }
    uint32_t istart = (uint32_t)c->a->item_count;
    for (uint64_t i = 0; i < ar.length; ++i)
      c->a->items[c->a->item_count++] = (DynAstItem){.expression = elems[i], .field_index = (uint32_t)i};
    free(elems);
    return sema_push_expr(c->a, (DynAstExpr){
        .kind = DYN_EXPR_ARRAY, .type = t, .span = span,
        .item_start = istart, .item_count = (uint32_t)ar.length});
  }
  if (dyn_type_is_struct(u)) {
    uint32_t sid = u - DYN_TYPE_STRUCT_BASE;
    uint32_t fstart = c->a->structs[sid].field_start;
    uint32_t fcount = c->a->structs[sid].field_count;
    DynExprId *fvals = fcount ? calloc(fcount, sizeof(DynExprId)) : NULL;
    if (fcount && !fvals) { c->a->allocation_failed = true; return DYN_NO_EXPR; }
    for (uint32_t i = 0; i < fcount; ++i) {
      DynAstField f = c->a->fields[fstart + i];
      fvals[i] = ctfe_materialize(c, off + (uint32_t)f.offset, f.type, span, depth + 1);
      if (fvals[i] == DYN_NO_EXPR) { free(fvals); return DYN_NO_EXPR; }
    }
    if (!ast_reserve_items(c->a, fcount)) { free(fvals); return DYN_NO_EXPR; }
    uint32_t istart = (uint32_t)c->a->item_count;
    for (uint32_t i = 0; i < fcount; ++i) {
      DynAstField f = c->a->fields[fstart + i];
      c->a->items[c->a->item_count++] = (DynAstItem){
          .name = f.name, .expression = fvals[i], .field_index = i};
    }
    free(fvals);
    return sema_push_expr(c->a, (DynAstExpr){
        .kind = DYN_EXPR_STRUCT, .type = t, .span = span,
        .item_start = istart, .item_count = fcount});
  }
  ctfe_fail(c, span, "compile-time constant type cannot be materialized");
  return DYN_NO_EXPR;
}

bool sema_ctfe_eval_expr(Sema *sema, DynAstProgram *a, DynExprId expr_id, DynType target_type,
                         const DynSource *s, unsigned *errors, DynExprId *out_expr) {
  *out_expr = DYN_NO_EXPR;
  if (expr_id == DYN_NO_EXPR || expr_id >= a->expression_count) return false;
  DynType t = target_type != DYN_TYPE_INFER && target_type != DYN_TYPE_ERROR
                  ? target_type
                  : a->expressions[expr_id].type;
  if (t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID || t == DYN_TYPE_INFER) return false;

  uint64_t psz = sema_type_layout(sema, a, DYN_TYPE_USIZE, false);
  Ctfe c = {
      .sema = sema, .a = a, .s = s, .errors = errors,
      .ptr_size = psz == 4 ? 4 : 8,
      .ptr_is_64 = psz != 4
  };
  DynSpan span = a->expressions[expr_id].span;
  uint32_t dst = ctfe_alloc(&c, ctfe_type_size(&c, t), ctfe_type_align(&c, t), span);
  bool ok = dst != 0 && ctfe_eval_expr(&c, NULL, expr_id, dst);
  if (ok) {
    DynExprId mat = ctfe_materialize(&c, dst, t, span, 0);
    if (mat != DYN_NO_EXPR && !c.has_error) {
      *out_expr = mat;
    } else {
      ok = false;
    }
  }
  if (!ok && c.has_error) {
    sema_error_span(c.err_span.end_byte > c.err_span.start_byte ? c.err_span : span,
                    s, errors, c.err_msg);
  }
  free(c.mem);
  return ok && *out_expr != DYN_NO_EXPR;
}
