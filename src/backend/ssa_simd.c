#include "ssa_internal.h"

/* First-class 128-bit SIMD vector lowering for SSA (included by ssa.inc).
   x86-64 emits hardware SSE2; AArch64 emits hardware NEON; RISC-V, Thumb-2
   and --no-float lower to portable scalar lane loops over aligned 16-byte storage. */

static bool ssa_simd_hw(const Ssa *s, DynType vtype) {
  return dyn_simd_bytes(vtype) == 16 && !s->ctx->no_float && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32;
}
static bool ssa_simd_hw_op(const Ssa *s, DynType vtype, DynOperator op) {
  if (!ssa_simd_hw(s, vtype)) return false;
  if (!s->ctx->wasm) return true;
  if (op == DYN_OP_EQ || op == DYN_OP_NE) return false;
  if (op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR ||
      op == DYN_OP_BIT_NOT || op == DYN_OP_NEG) return true;
  DynType elem = dyn_simd_elem(vtype);
  if (elem == DYN_TYPE_U8 || elem == DYN_TYPE_I8)
    return op == DYN_OP_ADD || op == DYN_OP_SUB;
  if (elem == DYN_TYPE_F32 || elem == DYN_TYPE_F64)
    return op == DYN_OP_ADD || op == DYN_OP_SUB || op == DYN_OP_MUL || op == DYN_OP_DIV;
  return op == DYN_OP_ADD || op == DYN_OP_SUB || op == DYN_OP_MUL;
}

int32_t ssa_simd_splat(Ssa *s, DynType vtype, int32_t elem_val) {
  DynType elem = dyn_simd_elem(vtype);
  unsigned lanes = dyn_simd_lanes(vtype);
  unsigned esize = dyn_simd_bytes(vtype) / lanes;
  int32_t dst = ssa_temporary(s, vtype);
  if (ssa_simd_hw(s, vtype)) {
    int32_t vec = ssa_emit(s, SO_VOP, SC_V128, elem_val, -1, -1, (int64_t)vtype, -1);
    ssa_emit(s, SO_VSTORE_VEC, SC_NONE, dst, -1, vec, 0, 0);
    return dst;
  }
  int64_t mem = ssa_memory_type(s->ir, elem);
  for (unsigned i = 0; i < lanes; ++i)
    ssa_store(s, dst, -1, 1, (int64_t)i * (int64_t)esize, mem, elem_val);
  return dst;
}

static int32_t ssa_simd_scalar_unary(Ssa *s, DynType vtype, DynOperator op, int32_t src_addr) {
  DynType elem = dyn_simd_elem(vtype);
  unsigned lanes = dyn_simd_lanes(vtype);
  unsigned esize = dyn_simd_bytes(vtype) / lanes;
  bool fl = dyn_simd_is_float(vtype);
  uint8_t cls = ssa_class(elem);
  int64_t mem = ssa_memory_type(s->ir, elem);
  int32_t dst = ssa_temporary(s, vtype);
  for (unsigned i = 0; i < lanes; ++i) {
    int64_t off = (int64_t)i * (int64_t)esize;
    int32_t v = ssa_load(s, src_addr, -1, 1, off, mem);
    int32_t r;
    if (op == DYN_OP_BIT_NOT) {
      r = ssa_normalize(s, ssa_emit(s, SO_NOT, SC_INT, v, -1, -1, 0, 0), elem);
    } else if (fl) {
      r = ssa_emit(s, SO_FNEG, cls, v, -1, -1, 0, 0);
    } else {
      r = ssa_normalize(s, ssa_emit(s, SO_NEG, SC_INT, v, -1, -1, 0, 0), elem);
    }
    ssa_store(s, dst, -1, 1, off, mem, r);
  }
  return dst;
}

static int32_t ssa_simd_scalar_binary(Ssa *s, DynType vtype, DynOperator op, int32_t lhs_addr, int32_t rhs_addr) {
  DynType elem = dyn_simd_elem(vtype);
  unsigned lanes = dyn_simd_lanes(vtype);
  unsigned esize = dyn_simd_bytes(vtype) / lanes;
  bool fl = dyn_simd_is_float(vtype);
  uint8_t cls = ssa_class(elem);
  int64_t mem = ssa_memory_type(s->ir, elem);
  if (op == DYN_OP_EQ || op == DYN_OP_NE) {
    int32_t acc = ssa_const(s, 1, SC_INT);
    for (unsigned i = 0; i < lanes; ++i) {
      int64_t off = (int64_t)i * (int64_t)esize;
      int32_t l = ssa_load(s, lhs_addr, -1, 1, off, mem);
      int32_t r = ssa_load(s, rhs_addr, -1, 1, off, mem);
      int32_t eq = fl ? ssa_emit(s, SO_FCMP, SC_INT, l, r, -1, 0, 0) : ssa_compare(s, l, r, CC_E);
      acc = ssa_emit(s, SO_AND, SC_INT, acc, eq, -1, 0, 0);
    }
    if (op == DYN_OP_NE) acc = ssa_compare(s, acc, ssa_const(s, 0, SC_INT), CC_E);
    return acc;
  }
  int32_t dst = ssa_temporary(s, vtype);
  SsaOp sop = fl ? (op == DYN_OP_ADD ? SO_FADD : op == DYN_OP_SUB ? SO_FSUB : op == DYN_OP_MUL ? SO_FMUL : SO_FDIV)
                 : (op == DYN_OP_ADD ? SO_ADD : op == DYN_OP_SUB ? SO_SUB : op == DYN_OP_MUL ? SO_MUL :
                    op == DYN_OP_BIT_AND ? SO_AND : op == DYN_OP_BIT_OR ? SO_OR : SO_XOR);
  for (unsigned i = 0; i < lanes; ++i) {
    int64_t off = (int64_t)i * (int64_t)esize;
    int32_t l = ssa_load(s, lhs_addr, -1, 1, off, mem);
    int32_t r = ssa_load(s, rhs_addr, -1, 1, off, mem);
    int32_t res = ssa_emit(s, sop, cls, l, r, -1, 0, 0);
    if (!fl) res = ssa_normalize(s, res, elem);
    ssa_store(s, dst, -1, 1, off, mem, res);
  }
  return dst;
}

int32_t ssa_simd_unary(Ssa *s, DynType vtype, DynOperator op, int32_t src_addr) {
  if (!ssa_simd_hw_op(s, vtype, op)) return ssa_simd_scalar_unary(s, vtype, op, src_addr);
  int32_t dst = ssa_temporary(s, vtype);
  ssa_emit(s, SO_SIMD, SC_NONE, dst, src_addr, -1, (int64_t)vtype, (int64_t)op);
  return dst;
}

static bool ssa_simd_hw_shift(const Ssa *s, DynType vtype, DynOperator op) {
  if (!ssa_simd_hw(s, vtype) || dyn_simd_is_float(vtype)) return false;
  if (s->ctx->a64 || s->ctx->wasm) return true;
  unsigned ebytes = dyn_simd_bytes(vtype) / dyn_simd_lanes(vtype);
  if (ebytes == 2 || ebytes == 4) return true;
  if (ebytes == 8 && (op == DYN_OP_SHL || !dyn_simd_is_signed(vtype))) return true;
  return false;
}

static bool ssa_simd_const_shift(Ssa *s, int32_t id, uint64_t *out) {
  if (ssa_is_const(s, id, out)) return true;
  if (id < 0 || (uint32_t)id >= s->value_count) return false;
  const SsaValue *v = &s->values[id];
  uint64_t a = 0, b = 0;
  if ((v->op == SO_ADD || v->op == SO_SUB) && ssa_is_const(s, v->a, &a) && ssa_is_const(s, v->b, &b)) {
    *out = v->op == SO_ADD ? a + b : a - b;
    return true;
  }
  return false;
}

static int32_t ssa_simd_scalar_shift(Ssa *s, DynType vtype, DynOperator op, int32_t lhs_addr, int32_t shift_val) {
  DynType elem = dyn_simd_elem(vtype);
  unsigned lanes = dyn_simd_lanes(vtype);
  unsigned esize = dyn_simd_bytes(vtype) / lanes;
  int64_t mem = ssa_memory_type(s->ir, elem);
  int32_t dst = ssa_temporary(s, vtype);
  SsaOp sop = op == DYN_OP_SHL ? SO_SHL : (dyn_simd_is_signed(vtype) ? SO_SAR : SO_SHR);
  for (unsigned i = 0; i < lanes; ++i) {
    int64_t off = (int64_t)i * (int64_t)esize;
    int32_t l = ssa_load(s, lhs_addr, -1, 1, off, mem);
    int32_t res = ssa_emit(s, sop, SC_INT, l, shift_val, -1, 0, 0);
    if (op == DYN_OP_SHL) res = ssa_normalize(s, res, elem);
    ssa_store(s, dst, -1, 1, off, mem, res);
  }
  return dst;
}

int32_t ssa_simd_binary(Ssa *s, DynType vtype, DynOperator op, int32_t lhs_addr, int32_t rhs_addr) {
  if (op == DYN_OP_SHL || op == DYN_OP_SHR) {
    uint64_t shift_c = 0;
    if (ssa_simd_const_shift(s, rhs_addr, &shift_c) && ssa_simd_hw_shift(s, vtype, op)) {
      int32_t dst = ssa_temporary(s, vtype);
      int32_t v0 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, lhs_addr, -1, -1, 0, 0);
      int32_t res = v0;
      if (shift_c != 0) {
        int64_t sop = (op == DYN_OP_SHL ? (64 + 19) : (64 + 20)) | ((int64_t)(shift_c & 0xffu) << 8);
        res = ssa_emit(s, SO_VOP, SC_V128, v0, -1, -1, (int64_t)vtype, sop);
      }
      ssa_emit(s, SO_VSTORE_VEC, SC_NONE, dst, -1, res, 0, 0);
      return dst;
    }
    return ssa_simd_scalar_shift(s, vtype, op, lhs_addr, rhs_addr);
  }
  if (!ssa_simd_hw_op(s, vtype, op)) return ssa_simd_scalar_binary(s, vtype, op, lhs_addr, rhs_addr);
  if (op == DYN_OP_EQ || op == DYN_OP_NE)
    return ssa_emit(s, SO_SIMD_CMP, SC_INT, lhs_addr, rhs_addr, -1, (int64_t)vtype, (int64_t)op);
  int32_t dst = ssa_temporary(s, vtype);
  ssa_emit(s, SO_SIMD, SC_NONE, dst, lhs_addr, rhs_addr, (int64_t)vtype, (int64_t)op);
  return dst;
}

void ssa_simd_assign_op(Ssa *s, int32_t target_addr, DynType vtype, DynOperator op, int32_t rhs_addr) {
  if (op == DYN_OP_SHL || op == DYN_OP_SHR) {
    uint64_t shift_c = 0;
    if (ssa_simd_const_shift(s, rhs_addr, &shift_c) && ssa_simd_hw_shift(s, vtype, op)) {
      if (shift_c == 0) return;
      int32_t v0 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, target_addr, -1, -1, 0, 0);
      int64_t sop = (op == DYN_OP_SHL ? (64 + 19) : (64 + 20)) | ((int64_t)(shift_c & 0xffu) << 8);
      int32_t res = ssa_emit(s, SO_VOP, SC_V128, v0, -1, -1, (int64_t)vtype, sop);
      ssa_emit(s, SO_VSTORE_VEC, SC_NONE, target_addr, -1, res, 0, 0);
      return;
    }
    int32_t res = ssa_simd_scalar_shift(s, vtype, op, target_addr, rhs_addr);
    ssa_copy_aggregate(s, target_addr, res, dyn_simd_bytes(vtype), dyn_simd_align(vtype));
    return;
  }
  if (!ssa_simd_hw_op(s, vtype, op)) {
    int32_t res = ssa_simd_scalar_binary(s, vtype, op, target_addr, rhs_addr);
    ssa_copy_aggregate(s, target_addr, res, dyn_simd_bytes(vtype), dyn_simd_align(vtype));
    return;
  }
  ssa_emit(s, SO_SIMD, SC_NONE, target_addr, target_addr, rhs_addr, (int64_t)vtype, (int64_t)op);
}
