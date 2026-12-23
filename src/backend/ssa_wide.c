#include "ssa_internal.h"

/* Lowering helpers for 128-bit integers (i128/u128).
   Included inside ssa.inc after ssa_saturating_float_to_int and ssa_binary. */

static void ssa_branch_cmp(Ssa *s, int32_t a, int32_t b, Cond cc, uint32_t yes, uint32_t no) {
  int32_t cond = ssa_compare(s, a, b, cc);
  ssa_branch(s, cond, yes, no);
}
static int32_t ssa_sel64(Ssa *s, int32_t cond_bit, int32_t when_true, int32_t when_false) {
  int32_t mask = ssa_emit(s, SO_SUB, SC_INT, ssa_const(s, 0, SC_INT), cond_bit, -1, 0, 0);
  int32_t nmask = ssa_emit(s, SO_NOT, SC_INT, mask, -1, -1, 0, 0);
  return ssa_emit(s, SO_OR, SC_INT,
                  ssa_emit(s, SO_AND, SC_INT, when_true, mask, -1, 0, 0),
                  ssa_emit(s, SO_AND, SC_INT, when_false, nmask, -1, 0, 0), -1, 0, 0);
}

/* ---- 128-bit integer helpers (64-bit targets: lo in value, hi in *hi_out) ---- */

static int32_t ssa_u128_divmod(Ssa *s, int32_t a_lo, int32_t a_hi, int32_t b_lo, int32_t b_hi,
                               bool want_rem, int32_t *hi_out) {
  uint32_t v_nlo = s->variable_count + s->hidden_variables++;
  uint32_t v_nhi = s->variable_count + s->hidden_variables++;
  uint32_t v_rlo = s->variable_count + s->hidden_variables++;
  uint32_t v_rhi = s->variable_count + s->hidden_variables++;
  uint32_t v_qlo = s->variable_count + s->hidden_variables++;
  uint32_t v_qhi = s->variable_count + s->hidden_variables++;
  uint32_t v_i   = s->variable_count + s->hidden_variables++;
  ssa_write(s, v_nlo, a_lo); ssa_write(s, v_nhi, a_hi);
  ssa_write(s, v_rlo, ssa_const(s, 0, SC_INT)); ssa_write(s, v_rhi, ssa_const(s, 0, SC_INT));
  ssa_write(s, v_qlo, ssa_const(s, 0, SC_INT)); ssa_write(s, v_qhi, ssa_const(s, 0, SC_INT));
  ssa_write(s, v_i, ssa_const(s, 128, SC_INT));
  uint32_t head = ssa_block(s), body = ssa_block(s), done = ssa_block(s);
  if (s->failed) return 0;
  ssa_jump(s, head);
  s->current = head;
  int32_t idx = ssa_read(s, v_i, head, SC_INT);
  ssa_branch_cmp(s, idx, ssa_const(s, 0, SC_INT), CC_NE, body, done);
  s->current = body;
  ssa_seal(s, body);
  int32_t nlo = ssa_read(s, v_nlo, body, SC_INT);
  int32_t nhi = ssa_read(s, v_nhi, body, SC_INT);
  int32_t rlo = ssa_read(s, v_rlo, body, SC_INT);
  int32_t rhi = ssa_read(s, v_rhi, body, SC_INT);
  int32_t qlo = ssa_read(s, v_qlo, body, SC_INT);
  int32_t qhi = ssa_read(s, v_qhi, body, SC_INT);
  int32_t c1 = ssa_const(s, 1, SC_INT), c63 = ssa_const(s, 63, SC_INT);
  int32_t top = ssa_emit(s, SO_SHR, SC_INT, nhi, c63, -1, 0, 0);
  int32_t nlo_top = ssa_emit(s, SO_SHR, SC_INT, nlo, c63, -1, 0, 0);
  nhi = ssa_emit(s, SO_OR, SC_INT, ssa_emit(s, SO_SHL, SC_INT, nhi, c1, -1, 0, 0), nlo_top, -1, 0, 0);
  nlo = ssa_emit(s, SO_SHL, SC_INT, nlo, c1, -1, 0, 0);
  int32_t rlo_top = ssa_emit(s, SO_SHR, SC_INT, rlo, c63, -1, 0, 0);
  rhi = ssa_emit(s, SO_OR, SC_INT, ssa_emit(s, SO_SHL, SC_INT, rhi, c1, -1, 0, 0), rlo_top, -1, 0, 0);
  rlo = ssa_emit(s, SO_OR, SC_INT, ssa_emit(s, SO_SHL, SC_INT, rlo, c1, -1, 0, 0), top, -1, 0, 0);
  int32_t gt_hi = ssa_compare(s, rhi, b_hi, CC_A);
  int32_t eq_hi = ssa_compare(s, rhi, b_hi, CC_E);
  int32_t ge_lo = ssa_compare(s, rlo, b_lo, CC_AE);
  int32_t ge = ssa_emit(s, SO_OR, SC_INT, gt_hi, ssa_emit(s, SO_AND, SC_INT, eq_hi, ge_lo, -1, 0, 0), -1, 0, 0);
  int32_t borrow = ssa_compare(s, rlo, b_lo, CC_B);
  int32_t sub_lo = ssa_emit(s, SO_SUB, SC_INT, rlo, b_lo, -1, 0, 0);
  int32_t sub_hi = ssa_emit(s, SO_SUB, SC_INT, ssa_emit(s, SO_SUB, SC_INT, rhi, b_hi, -1, 0, 0), borrow, -1, 0, 0);
  rlo = ssa_sel64(s, ge, sub_lo, rlo);
  rhi = ssa_sel64(s, ge, sub_hi, rhi);
  int32_t qlo_top = ssa_emit(s, SO_SHR, SC_INT, qlo, c63, -1, 0, 0);
  qhi = ssa_emit(s, SO_OR, SC_INT, ssa_emit(s, SO_SHL, SC_INT, qhi, c1, -1, 0, 0), qlo_top, -1, 0, 0);
  qlo = ssa_emit(s, SO_OR, SC_INT, ssa_emit(s, SO_SHL, SC_INT, qlo, c1, -1, 0, 0), ge, -1, 0, 0);
  ssa_write(s, v_nlo, nlo); ssa_write(s, v_nhi, nhi);
  ssa_write(s, v_rlo, rlo); ssa_write(s, v_rhi, rhi);
  ssa_write(s, v_qlo, qlo); ssa_write(s, v_qhi, qhi);
  ssa_write(s, v_i, ssa_emit(s, SO_SUB, SC_INT, idx, c1, -1, 0, 0));
  ssa_jump(s, head);
  ssa_seal(s, head);
  s->current = done;
  ssa_seal(s, done);
  if (hi_out) *hi_out = ssa_read(s, want_rem ? v_rhi : v_qhi, done, SC_INT);
  return ssa_read(s, want_rem ? v_rlo : v_qlo, done, SC_INT);
}

void ssa_i128_neg_pair(Ssa *s, int32_t lo, int32_t hi, int32_t *out_lo, int32_t *out_hi) {
  int32_t z = ssa_const(s, 0, SC_INT);
  int32_t borrow = ssa_compare(s, z, lo, CC_B);
  *out_lo = ssa_emit(s, SO_SUB, SC_INT, z, lo, -1, 0, 0);
  *out_hi = ssa_emit(s, SO_SUB, SC_INT, ssa_emit(s, SO_SUB, SC_INT, z, hi, -1, 0, 0), borrow, -1, 0, 0);
}

int32_t ssa_i128_binary(Ssa *s, DynType operand_type, DynOperator op, bool wrap,
                               int32_t a_lo, int32_t a_hi, int32_t b_lo, int32_t b_hi,
                               int32_t *hi_out) {
  bool is_signed = operand_type == DYN_TYPE_I128;
  int32_t z = ssa_const(s, 0, SC_INT);
  if (op == DYN_OP_BIT_AND) {
    if (hi_out) *hi_out = ssa_emit(s, SO_AND, SC_INT, a_hi, b_hi, -1, 0, 0);
    return ssa_emit(s, SO_AND, SC_INT, a_lo, b_lo, -1, 0, 0);
  }
  if (op == DYN_OP_BIT_OR) {
    if (hi_out) *hi_out = ssa_emit(s, SO_OR, SC_INT, a_hi, b_hi, -1, 0, 0);
    return ssa_emit(s, SO_OR, SC_INT, a_lo, b_lo, -1, 0, 0);
  }
  if (op == DYN_OP_BIT_XOR) {
    if (hi_out) *hi_out = ssa_emit(s, SO_XOR, SC_INT, a_hi, b_hi, -1, 0, 0);
    return ssa_emit(s, SO_XOR, SC_INT, a_lo, b_lo, -1, 0, 0);
  }
  if (op == DYN_OP_EQ || op == DYN_OP_NE) {
    int32_t diff = ssa_emit(s, SO_OR, SC_INT,
                            ssa_emit(s, SO_XOR, SC_INT, a_lo, b_lo, -1, 0, 0),
                            ssa_emit(s, SO_XOR, SC_INT, a_hi, b_hi, -1, 0, 0), -1, 0, 0);
    return ssa_compare(s, diff, z, op == DYN_OP_EQ ? CC_E : CC_NE);
  }
  if (op >= DYN_OP_LT && op <= DYN_OP_GE) {
    Cond hi_cc = op == DYN_OP_LT || op == DYN_OP_LE ? (is_signed ? CC_L : CC_B) : (is_signed ? CC_G : CC_A);
    Cond lo_cc = op == DYN_OP_LT ? CC_B : op == DYN_OP_LE ? CC_BE : op == DYN_OP_GT ? CC_A : CC_AE;
    int32_t c_hi = ssa_compare(s, a_hi, b_hi, hi_cc);
    int32_t eq_hi = ssa_compare(s, a_hi, b_hi, CC_E);
    int32_t c_lo = ssa_compare(s, a_lo, b_lo, lo_cc);
    return ssa_emit(s, SO_OR, SC_INT, c_hi, ssa_emit(s, SO_AND, SC_INT, eq_hi, c_lo, -1, 0, 0), -1, 0, 0);
  }
  bool a_hi_zero = a_hi >= 0 && s->values[a_hi].op == SO_CONST && ssa_aux(s, &s->values[a_hi]) == 0;
  bool b_hi_zero = b_hi >= 0 && s->values[b_hi].op == SO_CONST && ssa_aux(s, &s->values[b_hi]) == 0;
  if (op == DYN_OP_ADD) {
    int32_t rlo = ssa_emit(s, SO_ADD, SC_INT, a_lo, b_lo, -1, 0, 0);
    int32_t carry = ssa_compare(s, rlo, a_lo, CC_B);
    if (a_hi_zero && b_hi_zero) {
      if (hi_out) *hi_out = carry;
      return rlo;
    }
    int32_t hi1 = ssa_emit(s, SO_ADD, SC_INT, a_hi, b_hi, -1, 0, 0);
    int32_t rhi = ssa_emit(s, SO_ADD, SC_INT, hi1, carry, -1, 0, 0);
    if (!wrap) {
      if (is_signed) {
        int32_t ov = ssa_emit(s, SO_AND, SC_INT,
                              ssa_emit(s, SO_XOR, SC_INT, a_hi, rhi, -1, 0, 0),
                              ssa_emit(s, SO_XOR, SC_INT, b_hi, rhi, -1, 0, 0), -1, 0, 0);
        ssa_check(s, ov, z, CC_GE, GUARD_OVERFLOW);
      } else {
        int32_t c1 = ssa_compare(s, hi1, a_hi, CC_B);
        int32_t c2 = ssa_compare(s, rhi, hi1, CC_B);
        ssa_check(s, ssa_emit(s, SO_OR, SC_INT, c1, c2, -1, 0, 0), z, CC_E, GUARD_OVERFLOW);
      }
    }
    if (hi_out) *hi_out = rhi;
    return rlo;
  }
  if (op == DYN_OP_SUB) {
    int32_t borrow = ssa_compare(s, a_lo, b_lo, CC_B);
    int32_t rlo = ssa_emit(s, SO_SUB, SC_INT, a_lo, b_lo, -1, 0, 0);
    int32_t hi1 = ssa_emit(s, SO_SUB, SC_INT, a_hi, b_hi, -1, 0, 0);
    int32_t rhi = ssa_emit(s, SO_SUB, SC_INT, hi1, borrow, -1, 0, 0);
    if (!wrap) {
      if (is_signed) {
        int32_t ov = ssa_emit(s, SO_AND, SC_INT,
                              ssa_emit(s, SO_XOR, SC_INT, a_hi, b_hi, -1, 0, 0),
                              ssa_emit(s, SO_XOR, SC_INT, a_hi, rhi, -1, 0, 0), -1, 0, 0);
        ssa_check(s, ov, z, CC_GE, GUARD_OVERFLOW);
      } else {
        int32_t u1 = ssa_compare(s, a_hi, b_hi, CC_B);
        int32_t u2 = ssa_compare(s, hi1, borrow, CC_B);
        ssa_check(s, ssa_emit(s, SO_OR, SC_INT, u1, u2, -1, 0, 0), z, CC_E, GUARD_OVERFLOW);
      }
    }
    if (hi_out) *hi_out = rhi;
    return rlo;
  }
  if (op == DYN_OP_MUL) {
    int32_t rlo = ssa_emit(s, SO_MUL, SC_INT, a_lo, b_lo, -1, 0, 0);
    int32_t p_hi = ssa_emit(s, SO_MULH, SC_INT, a_lo, b_lo, -1, 0, 0);
    if (a_hi_zero && b_hi_zero) {
      if (!wrap && is_signed) ssa_check(s, p_hi, z, CC_GE, GUARD_OVERFLOW);
      if (hi_out) *hi_out = p_hi;
      return rlo;
    }
    int32_t cross1 = ssa_emit(s, SO_MUL, SC_INT, a_lo, b_hi, -1, 0, 0);
    int32_t cross2 = ssa_emit(s, SO_MUL, SC_INT, a_hi, b_lo, -1, 0, 0);
    int32_t s1 = ssa_emit(s, SO_ADD, SC_INT, p_hi, cross1, -1, 0, 0);
    int32_t rhi = ssa_emit(s, SO_ADD, SC_INT, s1, cross2, -1, 0, 0);
    if (!wrap) {
      int32_t c1_hi = ssa_emit(s, SO_MULH, SC_INT, a_lo, b_hi, -1, 0, 0);
      int32_t c2_hi = ssa_emit(s, SO_MULH, SC_INT, a_hi, b_lo, -1, 0, 0);
      int32_t k1 = ssa_compare(s, s1, p_hi, CC_B);
      int32_t k2 = ssa_compare(s, rhi, s1, CC_B);
      if (!is_signed) {
        int32_t both_hi = ssa_emit(s, SO_AND, SC_INT,
                                   ssa_compare(s, a_hi, z, CC_NE),
                                   ssa_compare(s, b_hi, z, CC_NE), -1, 0, 0);
        int32_t ov = ssa_emit(s, SO_OR, SC_INT,
                              ssa_emit(s, SO_OR, SC_INT, c1_hi, c2_hi, -1, 0, 0),
                              ssa_emit(s, SO_OR, SC_INT,
                                       ssa_emit(s, SO_OR, SC_INT, k1, k2, -1, 0, 0),
                                       both_hi, -1, 0, 0), -1, 0, 0);
        ssa_check(s, ov, z, CC_E, GUARD_OVERFLOW);
      } else {
        /* Upper 128 bits of unsigned A_u * B_u, then subtract sign corrections
           (s_A * B_u + s_B * A_u) * 2^128 to obtain the exact signed 256-bit high half. */
        int32_t h_lo = ssa_emit(s, SO_MUL, SC_INT, a_hi, b_hi, -1, 0, 0);
        int32_t h_hi = ssa_emit(s, SO_MULH, SC_INT, a_hi, b_hi, -1, 0, 0);
        int32_t u2_a = ssa_emit(s, SO_ADD, SC_INT, c1_hi, c2_hi, -1, 0, 0);
        int32_t ck1 = ssa_compare(s, u2_a, c1_hi, CC_B);
        int32_t u2_b = ssa_emit(s, SO_ADD, SC_INT, u2_a, h_lo, -1, 0, 0);
        int32_t ck2 = ssa_compare(s, u2_b, u2_a, CC_B);
        int32_t u2_c = ssa_emit(s, SO_ADD, SC_INT, u2_b, k1, -1, 0, 0);
        int32_t ck3 = ssa_compare(s, u2_c, u2_b, CC_B);
        int32_t u2 = ssa_emit(s, SO_ADD, SC_INT, u2_c, k2, -1, 0, 0);
        int32_t ck4 = ssa_compare(s, u2, u2_c, CC_B);
        int32_t carries = ssa_emit(s, SO_ADD, SC_INT,
                                   ssa_emit(s, SO_ADD, SC_INT, ck1, ck2, -1, 0, 0),
                                   ssa_emit(s, SO_ADD, SC_INT, ck3, ck4, -1, 0, 0), -1, 0, 0);
        int32_t u3 = ssa_emit(s, SO_ADD, SC_INT, h_hi, carries, -1, 0, 0);
        int32_t c63 = ssa_const(s, 63, SC_INT);
        int32_t sa_mask = ssa_emit(s, SO_SAR, SC_INT, a_hi, c63, -1, 0, 0);
        int32_t sb_mask = ssa_emit(s, SO_SAR, SC_INT, b_hi, c63, -1, 0, 0);
        int32_t sub_b_lo = ssa_emit(s, SO_AND, SC_INT, sa_mask, b_lo, -1, 0, 0);
        int32_t sub_b_hi = ssa_emit(s, SO_AND, SC_INT, sa_mask, b_hi, -1, 0, 0);
        int32_t bw1 = ssa_compare(s, u2, sub_b_lo, CC_B);
        int32_t t2 = ssa_emit(s, SO_SUB, SC_INT, u2, sub_b_lo, -1, 0, 0);
        int32_t t3 = ssa_emit(s, SO_SUB, SC_INT, ssa_emit(s, SO_SUB, SC_INT, u3, sub_b_hi, -1, 0, 0), bw1, -1, 0, 0);
        int32_t sub_a_lo = ssa_emit(s, SO_AND, SC_INT, sb_mask, a_lo, -1, 0, 0);
        int32_t sub_a_hi = ssa_emit(s, SO_AND, SC_INT, sb_mask, a_hi, -1, 0, 0);
        int32_t bw2 = ssa_compare(s, t2, sub_a_lo, CC_B);
        int32_t hi_lo = ssa_emit(s, SO_SUB, SC_INT, t2, sub_a_lo, -1, 0, 0);
        int32_t hi_hi = ssa_emit(s, SO_SUB, SC_INT, ssa_emit(s, SO_SUB, SC_INT, t3, sub_a_hi, -1, 0, 0), bw2, -1, 0, 0);
        int32_t sign_ext = ssa_emit(s, SO_SAR, SC_INT, rhi, c63, -1, 0, 0);
        int32_t ov = ssa_emit(s, SO_OR, SC_INT,
                              ssa_emit(s, SO_XOR, SC_INT, hi_lo, sign_ext, -1, 0, 0),
                              ssa_emit(s, SO_XOR, SC_INT, hi_hi, sign_ext, -1, 0, 0), -1, 0, 0);
        ssa_check(s, ov, z, CC_E, GUARD_OVERFLOW);
      }
    }
    if (hi_out) *hi_out = rhi;
    return rlo;
  }
  if (op == DYN_OP_SHL || op == DYN_OP_SHR) {
    int32_t cnt = ssa_emit(s, SO_AND, SC_INT, b_lo, ssa_const(s, 127, SC_INT), -1, 0, 0);
    int32_t low = ssa_emit(s, SO_AND, SC_INT, cnt, ssa_const(s, 63, SC_INT), -1, 0, 0);
    int32_t is_zero = ssa_compare(s, cnt, z, CC_E);
    int32_t ge64 = ssa_compare(s, cnt, ssa_const(s, 64, SC_INT), CC_AE);
    int32_t inv = ssa_emit(s, SO_AND, SC_INT, ssa_emit(s, SO_SUB, SC_INT, ssa_const(s, 64, SC_INT), low, -1, 0, 0), ssa_const(s, 63, SC_INT), -1, 0, 0);
    if (op == DYN_OP_SHL) {
      int32_t s_lo = ssa_emit(s, SO_SHL, SC_INT, a_lo, low, -1, 0, 0);
      int32_t s_hi = ssa_emit(s, SO_OR, SC_INT,
                              ssa_emit(s, SO_SHL, SC_INT, a_hi, low, -1, 0, 0),
                              ssa_emit(s, SO_SHR, SC_INT, a_lo, inv, -1, 0, 0), -1, 0, 0);
      int32_t big_hi = ssa_emit(s, SO_SHL, SC_INT, a_lo, low, -1, 0, 0);
      int32_t rlo = ssa_sel64(s, is_zero, a_lo, ssa_sel64(s, ge64, z, s_lo));
      int32_t rhi = ssa_sel64(s, is_zero, a_hi, ssa_sel64(s, ge64, big_hi, s_hi));
      if (!wrap) {
        int32_t back_hi = -1;
        int32_t back_lo = ssa_i128_binary(s, operand_type, DYN_OP_SHR, true, rlo, rhi, cnt, z, &back_hi);
        int32_t diff = ssa_emit(s, SO_OR, SC_INT,
                                ssa_emit(s, SO_XOR, SC_INT, back_lo, a_lo, -1, 0, 0),
                                ssa_emit(s, SO_XOR, SC_INT, back_hi, a_hi, -1, 0, 0), -1, 0, 0);
        ssa_check(s, diff, z, CC_E, GUARD_OVERFLOW);
      }
      if (hi_out) *hi_out = rhi;
      return rlo;
    } else {
      SsaOp hsh = is_signed ? SO_SAR : SO_SHR;
      int32_t s_hi = ssa_emit(s, hsh, SC_INT, a_hi, low, -1, 0, 0);
      int32_t s_lo = ssa_emit(s, SO_OR, SC_INT,
                              ssa_emit(s, SO_SHR, SC_INT, a_lo, low, -1, 0, 0),
                              ssa_emit(s, SO_SHL, SC_INT, a_hi, inv, -1, 0, 0), -1, 0, 0);
      int32_t big_lo = ssa_emit(s, hsh, SC_INT, a_hi, low, -1, 0, 0);
      int32_t big_hi = is_signed ? ssa_emit(s, SO_SAR, SC_INT, a_hi, ssa_const(s, 63, SC_INT), -1, 0, 0) : z;
      int32_t rlo = ssa_sel64(s, is_zero, a_lo, ssa_sel64(s, ge64, big_lo, s_lo));
      int32_t rhi = ssa_sel64(s, is_zero, a_hi, ssa_sel64(s, ge64, big_hi, s_hi));
      if (hi_out) *hi_out = rhi;
      return rlo;
    }
  }
  if (op == DYN_OP_DIV || op == DYN_OP_REM) {
    int32_t b_nz = ssa_emit(s, SO_OR, SC_INT, b_lo, b_hi, -1, 0, 0);
    ssa_check(s, b_nz, z, CC_NE, GUARD_DIVIDE);
    if (!is_signed)
      return ssa_u128_divmod(s, a_lo, a_hi, b_lo, b_hi, op == DYN_OP_REM, hi_out);
    /* Signed: check I128_MIN / -1 */
    int32_t min_lo = ssa_compare(s, a_lo, z, CC_E);
    int32_t min_hi = ssa_compare(s, a_hi, ssa_const(s, UINT64_C(1) << 63, SC_INT), CC_E);
    int32_t m1_lo = ssa_compare(s, b_lo, ssa_const(s, ~UINT64_C(0), SC_INT), CC_E);
    int32_t m1_hi = ssa_compare(s, b_hi, ssa_const(s, ~UINT64_C(0), SC_INT), CC_E);
    int32_t is_ov = ssa_emit(s, SO_AND, SC_INT,
                             ssa_emit(s, SO_AND, SC_INT, min_lo, min_hi, -1, 0, 0),
                             ssa_emit(s, SO_AND, SC_INT, m1_lo, m1_hi, -1, 0, 0), -1, 0, 0);
    ssa_check(s, is_ov, z, CC_E, GUARD_DIVISION_OVERFLOW);
    int32_t a_neg = ssa_emit(s, SO_SHR, SC_INT, a_hi, ssa_const(s, 63, SC_INT), -1, 0, 0);
    int32_t b_neg = ssa_emit(s, SO_SHR, SC_INT, b_hi, ssa_const(s, 63, SC_INT), -1, 0, 0);
    int32_t na_lo, na_hi, nb_lo, nb_hi;
    ssa_i128_neg_pair(s, a_lo, a_hi, &na_lo, &na_hi);
    ssa_i128_neg_pair(s, b_lo, b_hi, &nb_lo, &nb_hi);
    int32_t ua_lo = ssa_sel64(s, a_neg, na_lo, a_lo), ua_hi = ssa_sel64(s, a_neg, na_hi, a_hi);
    int32_t ub_lo = ssa_sel64(s, b_neg, nb_lo, b_lo), ub_hi = ssa_sel64(s, b_neg, nb_hi, b_hi);
    int32_t u_hi = -1;
    int32_t u_lo = ssa_u128_divmod(s, ua_lo, ua_hi, ub_lo, ub_hi, op == DYN_OP_REM, &u_hi);
    int32_t res_neg = op == DYN_OP_REM ? a_neg : ssa_emit(s, SO_XOR, SC_INT, a_neg, b_neg, -1, 0, 0);
    int32_t nr_lo, nr_hi;
    ssa_i128_neg_pair(s, u_lo, u_hi, &nr_lo, &nr_hi);
    if (hi_out) *hi_out = ssa_sel64(s, res_neg, nr_hi, u_hi);
    return ssa_sel64(s, res_neg, nr_lo, u_lo);
  }
  SSA_GIVE_UP(s);
  return 0;
}

int32_t ssa_i128_to_float(Ssa *s, DynType from, DynType to, int32_t lo, int32_t hi) {
  bool is_signed = from == DYN_TYPE_I128;
  int32_t f_hi = ssa_emit(s, SO_ITOF, SC_F64, hi, -1, -1, !is_signed, 0);
  int32_t f_lo = ssa_emit(s, SO_ITOF, SC_F64, lo, -1, -1, 1, 0);
  int32_t two64 = ssa_const(s, UINT64_C(0x43f0000000000000), SC_F64); /* 2^64 as f64 */
  int32_t combined = ssa_emit(s, SO_FADD, SC_F64,
                              ssa_emit(s, SO_FMUL, SC_F64, f_hi, two64, -1, 0, 0),
                              f_lo, -1, 0, 0);
  if (to == DYN_TYPE_F64) return combined;
  return ssa_emit(s, SO_FCVT, SC_F32, combined, -1, -1, 0, 0);
}

int32_t ssa_float_to_i128(Ssa *s, DynType from, DynType to, int32_t v, int32_t *hi_out) {
  int32_t d = from == DYN_TYPE_F32 ? ssa_emit(s, SO_FCVT, SC_F64, v, -1, -1, 0, 0) : v;
  bool is_signed = to == DYN_TYPE_I128;
  /* Extract sign, unbiased exponent, 53-bit significand from IEEE 754 f64 bits. */
  int32_t bits = ssa_emit(s, SO_BITS, SC_INT, d, -1, -1, 0, 0);
  int32_t z = ssa_const(s, 0, SC_INT);
  int32_t neg = ssa_emit(s, SO_SHR, SC_INT, bits, ssa_const(s, 63, SC_INT), -1, 0, 0);
  int32_t exp = ssa_emit(s, SO_AND, SC_INT,
                         ssa_emit(s, SO_SHR, SC_INT, bits, ssa_const(s, 52, SC_INT), -1, 0, 0),
                         ssa_const(s, 0x7ff, SC_INT), -1, 0, 0);
  int32_t mant = ssa_emit(s, SO_OR, SC_INT,
                          ssa_emit(s, SO_AND, SC_INT, bits, ssa_const(s, UINT64_C(0x000fffffffffffff), SC_INT), -1, 0, 0),
                          ssa_const(s, UINT64_C(0x0010000000000000), SC_INT), -1, 0, 0);
  /* If exp < 1023 (|d| < 1.0) or (!is_signed && neg), return 0.
     If exp >= 1023 + (is_signed ? 127 : 128), saturate to max/min.
     Otherwise shift 53-bit mantissa by (exp - 1023 - 52). */
  uint32_t v_lo = s->variable_count + s->hidden_variables++;
  uint32_t v_hi = s->variable_count + s->hidden_variables++;
  uint32_t b_small = ssa_block(s), b_check_hi = ssa_block(s), b_sat = ssa_block(s), b_conv = ssa_block(s), join = ssa_block(s);
  if (s->failed) return 0;
  ssa_write(s, v_lo, z); ssa_write(s, v_hi, z);
  ssa_branch_cmp(s, exp, ssa_const(s, 1023, SC_INT), CC_B, b_small, b_check_hi);

  s->current = b_small; ssa_seal(s, b_small);
  ssa_jump(s, join);

  s->current = b_check_hi; ssa_seal(s, b_check_hi);
  unsigned max_exp = is_signed ? 1023u + 127u : 1023u + 128u;
  ssa_branch_cmp(s, exp, ssa_const(s, max_exp, SC_INT), CC_AE, b_sat, b_conv);

  s->current = b_sat; ssa_seal(s, b_sat);
  int32_t is_nan = ssa_emit(s, SO_AND, SC_INT,
                            ssa_compare(s, exp, ssa_const(s, 0x7ff, SC_INT), CC_E),
                            ssa_compare(s,
                                        ssa_emit(s, SO_AND, SC_INT, bits, ssa_const(s, UINT64_C(0x000fffffffffffff), SC_INT), -1, 0, 0),
                                        z, CC_NE), -1, 0, 0);
  if (is_signed) {
    int32_t slo = ssa_sel64(s, neg, z, ssa_const(s, ~UINT64_C(0), SC_INT));
    int32_t shi = ssa_sel64(s, neg, ssa_const(s, UINT64_C(1) << 63, SC_INT), ssa_const(s, INT64_MAX, SC_INT));
    ssa_write(s, v_lo, ssa_sel64(s, is_nan, z, slo));
    ssa_write(s, v_hi, ssa_sel64(s, is_nan, z, shi));
  } else {
    int32_t zero_out = ssa_emit(s, SO_OR, SC_INT, is_nan, neg, -1, 0, 0);
    int32_t all1 = ssa_const(s, ~UINT64_C(0), SC_INT);
    ssa_write(s, v_lo, ssa_sel64(s, zero_out, z, all1));
    ssa_write(s, v_hi, ssa_sel64(s, zero_out, z, all1));
  }
  ssa_jump(s, join);

  s->current = b_conv; ssa_seal(s, b_conv);
  /* uexp = exp - 1023 in [0, 127]. If uexp <= 52: lo = mant >> (52 - uexp), hi = 0.
     Else: shift (mant, 0) left by (uexp - 52). */
  int32_t uexp = ssa_emit(s, SO_SUB, SC_INT, exp, ssa_const(s, 1023, SC_INT), -1, 0, 0);
  int32_t le52 = ssa_compare(s, uexp, ssa_const(s, 52, SC_INT), CC_BE);
  int32_t rsh = ssa_emit(s, SO_AND, SC_INT, ssa_emit(s, SO_SUB, SC_INT, ssa_const(s, 52, SC_INT), uexp, -1, 0, 0), ssa_const(s, 63, SC_INT), -1, 0, 0);
  int32_t small_lo = ssa_emit(s, SO_SHR, SC_INT, mant, rsh, -1, 0, 0);
  int32_t lsh = ssa_emit(s, SO_SUB, SC_INT, uexp, ssa_const(s, 52, SC_INT), -1, 0, 0);
  int32_t big_hi = -1;
  int32_t big_lo = ssa_i128_binary(s, DYN_TYPE_U128, DYN_OP_SHL, true, mant, z, lsh, z, &big_hi);
  int32_t mag_lo = ssa_sel64(s, le52, small_lo, big_lo);
  int32_t mag_hi = ssa_sel64(s, le52, z, big_hi);
  if (is_signed) {
    int32_t nlo, nhi;
    ssa_i128_neg_pair(s, mag_lo, mag_hi, &nlo, &nhi);
    ssa_write(s, v_lo, ssa_sel64(s, neg, nlo, mag_lo));
    ssa_write(s, v_hi, ssa_sel64(s, neg, nhi, mag_hi));
  } else {
    ssa_write(s, v_lo, ssa_sel64(s, neg, z, mag_lo));
    ssa_write(s, v_hi, ssa_sel64(s, neg, z, mag_hi));
  }
  ssa_jump(s, join);

  s->current = join; ssa_seal(s, join);
  if (hi_out) *hi_out = ssa_read(s, v_hi, join, SC_INT);
  return ssa_read(s, v_lo, join, SC_INT);
}

