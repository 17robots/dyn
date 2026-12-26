#include "codegen_wasm_internal.h"

/* WebAssembly 32-bit lowering for 128-bit integers (i128 / u128). Included by codegen_wasm.c. */

bool wasm_w128(DynType t) {
  return t == DYN_TYPE_I128 || t == DYN_TYPE_U128;
}

unsigned wasm_w128_pack(WG *g, unsigned lo, unsigned hi) {
  unsigned p = wasm_cg_slot(g, 16, 16);
  wasm_cg_store(g, p, lo, DYN_TYPE_U64);
  wasm_cg_store(g, wasm_cg_offset(g, p, 8), hi, DYN_TYPE_U64);
  return p;
}

unsigned wasm_w128_lo(WG *g, unsigned p) {
  return wasm_cg_load(g, p, DYN_TYPE_U64);
}

unsigned wasm_w128_hi(WG *g, unsigned p) {
  return wasm_cg_load(g, wasm_cg_offset(g, p, 8), DYN_TYPE_U64);
}

/* ---- 128-bit integer helpers ---- */

void wasm_w128_neg_words(WG *g, unsigned lo, unsigned hi, unsigned *olo, unsigned *ohi) {
  wasm_cg_icon(g, 0, 0x7e); wasm_cg_get(g, lo); wasm_cg_op(g, 0x54); wasm_cg_op(g, 0xad); /* borrow = 0 <u lo */
  unsigned brw = wasm_cg_save(g, 0x7e);
  wasm_cg_icon(g, 0, 0x7e); wasm_cg_get(g, lo); wasm_cg_op(g, 0x7d);
  *olo = wasm_cg_save(g, 0x7e);
  wasm_cg_icon(g, 0, 0x7e); wasm_cg_get(g, hi); wasm_cg_op(g, 0x7d); wasm_cg_get(g, brw); wasm_cg_op(g, 0x7d);
  *ohi = wasm_cg_save(g, 0x7e);
}

static void w128_u_divmod(WG *g, unsigned alo, unsigned ahi, unsigned blo, unsigned bhi,
                          bool want_rem, unsigned *olo, unsigned *ohi) {
  unsigned nlo = wasm_cg_tmp(g, 0x7e), nhi = wasm_cg_tmp(g, 0x7e);
  unsigned rlo = wasm_cg_constant(g, 0, 0x7e), rhi = wasm_cg_constant(g, 0, 0x7e);
  unsigned qlo = wasm_cg_constant(g, 0, 0x7e), qhi = wasm_cg_constant(g, 0, 0x7e);
  unsigned cnt = wasm_cg_constant(g, 128, 0x7f);
  wasm_cg_get(g, alo); wasm_cg_set(g, nlo);
  wasm_cg_get(g, ahi); wasm_cg_set(g, nhi);
  unsigned out = g->depth; wasm_cg_begin(g, 2, 0x40);
  unsigned lp = g->depth; wasm_cg_begin(g, 3, 0x40);
  wasm_cg_get(g, cnt); wasm_cg_op(g, 0x45);
  wasm_cg_branch(g, out, true);

  wasm_cg_get(g, nhi); wasm_cg_icon(g, 63, 0x7e); wasm_cg_op(g, 0x88);
  unsigned top = wasm_cg_save(g, 0x7e);
  wasm_cg_get(g, nhi); wasm_cg_icon(g, 1, 0x7e); wasm_cg_op(g, 0x86);
  wasm_cg_get(g, nlo); wasm_cg_icon(g, 63, 0x7e); wasm_cg_op(g, 0x88); wasm_cg_op(g, 0x84); wasm_cg_set(g, nhi);
  wasm_cg_get(g, nlo); wasm_cg_icon(g, 1, 0x7e); wasm_cg_op(g, 0x86); wasm_cg_set(g, nlo);

  wasm_cg_get(g, rhi); wasm_cg_icon(g, 1, 0x7e); wasm_cg_op(g, 0x86);
  wasm_cg_get(g, rlo); wasm_cg_icon(g, 63, 0x7e); wasm_cg_op(g, 0x88); wasm_cg_op(g, 0x84); wasm_cg_set(g, rhi);
  wasm_cg_get(g, rlo); wasm_cg_icon(g, 1, 0x7e); wasm_cg_op(g, 0x86); wasm_cg_get(g, top); wasm_cg_op(g, 0x84); wasm_cg_set(g, rlo);

  wasm_cg_get(g, qhi); wasm_cg_icon(g, 1, 0x7e); wasm_cg_op(g, 0x86);
  wasm_cg_get(g, qlo); wasm_cg_icon(g, 63, 0x7e); wasm_cg_op(g, 0x88); wasm_cg_op(g, 0x84); wasm_cg_set(g, qhi);
  wasm_cg_get(g, qlo); wasm_cg_icon(g, 1, 0x7e); wasm_cg_op(g, 0x86); wasm_cg_set(g, qlo);

  /* if (r >=u b) */
  wasm_cg_get(g, rhi); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x56);
  wasm_cg_get(g, rhi); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x51);
  wasm_cg_get(g, rlo); wasm_cg_get(g, blo); wasm_cg_op(g, 0x5a);
  wasm_cg_op(g, 0x71); wasm_cg_op(g, 0x72);
  wasm_cg_begin(g, 4, 0x40);
  wasm_cg_get(g, rlo); wasm_cg_get(g, blo); wasm_cg_op(g, 0x54); wasm_cg_op(g, 0xad);
  unsigned brw = wasm_cg_save(g, 0x7e);
  wasm_cg_get(g, rlo); wasm_cg_get(g, blo); wasm_cg_op(g, 0x7d); wasm_cg_set(g, rlo);
  wasm_cg_get(g, rhi); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x7d); wasm_cg_get(g, brw); wasm_cg_op(g, 0x7d); wasm_cg_set(g, rhi);
  wasm_cg_get(g, qlo); wasm_cg_icon(g, 1, 0x7e); wasm_cg_op(g, 0x84); wasm_cg_set(g, qlo);
  wasm_cg_end(g);

  wasm_cg_get(g, cnt); wasm_cg_icon(g, 1, 0x7f); wasm_cg_op(g, 0x6b); wasm_cg_set(g, cnt);
  wasm_cg_branch(g, lp, false);
  wasm_cg_end(g); wasm_cg_end(g);

  *olo = want_rem ? rlo : qlo;
  *ohi = want_rem ? rhi : qhi;
}

unsigned wasm_w128_binary(WG *g, DynOperator o, DynType t, DynType rt,
                            unsigned lp, unsigned rp, bool wrap, bool proven) {
  bool sign = t == DYN_TYPE_I128;
  bool checked = !wrap && !proven;
  unsigned alo = wasm_w128_lo(g, lp), ahi = wasm_w128_hi(g, lp);
  if (o == DYN_OP_SHL || o == DYN_OP_SHR) {
    unsigned cnt = wasm_cg_tmp(g, 0x7f);
    if (wasm_w128(rt)) {
      wasm_cg_get(g, wasm_w128_lo(g, rp)); wasm_cg_op(g, 0xa7);
    } else {
      wasm_cg_get(g, rp);
      if (wasm_cg_wvt(g, rt) == 0x7e) wasm_cg_op(g, 0xa7);
    }
    wasm_cg_icon(g, 127, 0x7f); wasm_cg_op(g, 0x71); wasm_cg_set(g, cnt);
    unsigned rlo = wasm_cg_tmp(g, 0x7e), rhi = wasm_cg_tmp(g, 0x7e);
    wasm_cg_get(g, cnt); wasm_cg_op(g, 0x45);
    wasm_cg_begin(g, 4, 0x40);
    wasm_cg_get(g, alo); wasm_cg_set(g, rlo); wasm_cg_get(g, ahi); wasm_cg_set(g, rhi);
    wasm_cg_op(g, 5);
    wasm_cg_get(g, cnt); wasm_cg_icon(g, 64, 0x7f); wasm_cg_op(g, 0x4f); /* cnt >=u 64 */
    wasm_cg_begin(g, 4, 0x40);
    wasm_cg_get(g, cnt); wasm_cg_icon(g, 64, 0x7f); wasm_cg_op(g, 0x6b); wasm_cg_op(g, 0xad);
    unsigned c64 = wasm_cg_save(g, 0x7e);
    if (o == DYN_OP_SHL) {
      wasm_cg_icon(g, 0, 0x7e); wasm_cg_set(g, rlo);
      wasm_cg_get(g, alo); wasm_cg_get(g, c64); wasm_cg_op(g, 0x86); wasm_cg_set(g, rhi);
    } else if (sign) {
      wasm_cg_get(g, ahi); wasm_cg_get(g, c64); wasm_cg_op(g, 0x87); wasm_cg_set(g, rlo);
      wasm_cg_get(g, ahi); wasm_cg_icon(g, 63, 0x7e); wasm_cg_op(g, 0x87); wasm_cg_set(g, rhi);
    } else {
      wasm_cg_get(g, ahi); wasm_cg_get(g, c64); wasm_cg_op(g, 0x88); wasm_cg_set(g, rlo);
      wasm_cg_icon(g, 0, 0x7e); wasm_cg_set(g, rhi);
    }
    wasm_cg_op(g, 5);
    wasm_cg_get(g, cnt); wasm_cg_op(g, 0xad); unsigned sh = wasm_cg_save(g, 0x7e);
    wasm_cg_icon(g, 64, 0x7e); wasm_cg_get(g, sh); wasm_cg_op(g, 0x7d); unsigned inv = wasm_cg_save(g, 0x7e);
    if (o == DYN_OP_SHL) {
      wasm_cg_get(g, alo); wasm_cg_get(g, sh); wasm_cg_op(g, 0x86); wasm_cg_set(g, rlo);
      wasm_cg_get(g, ahi); wasm_cg_get(g, sh); wasm_cg_op(g, 0x86);
      wasm_cg_get(g, alo); wasm_cg_get(g, inv); wasm_cg_op(g, 0x88); wasm_cg_op(g, 0x84); wasm_cg_set(g, rhi);
    } else {
      wasm_cg_get(g, alo); wasm_cg_get(g, sh); wasm_cg_op(g, 0x88);
      wasm_cg_get(g, ahi); wasm_cg_get(g, inv); wasm_cg_op(g, 0x86); wasm_cg_op(g, 0x84); wasm_cg_set(g, rlo);
      wasm_cg_get(g, ahi); wasm_cg_get(g, sh); wasm_cg_op(g, sign ? 0x87 : 0x88); wasm_cg_set(g, rhi);
    }
    wasm_cg_end(g);
    wasm_cg_end(g);
    if (o == DYN_OP_SHL && checked) {
      /* Verify round-trip right shift equals original input. */
      unsigned back = wasm_w128_binary(g, DYN_OP_SHR, t, DYN_TYPE_U32, wasm_w128_pack(g, rlo, rhi), cnt, true, true);
      wasm_cg_get(g, wasm_w128_lo(g, back)); wasm_cg_get(g, alo); wasm_cg_op(g, 0x51);
      wasm_cg_get(g, wasm_w128_hi(g, back)); wasm_cg_get(g, ahi); wasm_cg_op(g, 0x51);
      wasm_cg_op(g, 0x71);
      wasm_cg_guard(g);
    }
    return wasm_w128_pack(g, rlo, rhi);
  }

  unsigned blo = wasm_w128_lo(g, rp), bhi = wasm_w128_hi(g, rp);
  if (o == DYN_OP_BIT_AND || o == DYN_OP_BIT_OR || o == DYN_OP_BIT_XOR) {
    unsigned c = o == DYN_OP_BIT_AND ? 0x83 : o == DYN_OP_BIT_OR ? 0x84 : 0x85;
    wasm_cg_get(g, alo); wasm_cg_get(g, blo); wasm_cg_op(g, c); unsigned rlo = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, ahi); wasm_cg_get(g, bhi); wasm_cg_op(g, c); unsigned rhi = wasm_cg_save(g, 0x7e);
    return wasm_w128_pack(g, rlo, rhi);
  }
  if (o == DYN_OP_EQ || o == DYN_OP_NE) {
    wasm_cg_get(g, alo); wasm_cg_get(g, blo); wasm_cg_op(g, 0x85);
    wasm_cg_get(g, ahi); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x85);
    wasm_cg_op(g, 0x84);
    wasm_cg_icon(g, 0, 0x7e);
    wasm_cg_op(g, o == DYN_OP_EQ ? 0x51 : 0x52);
    return wasm_cg_save(g, 0x7f);
  }
  if (o >= DYN_OP_LT && o <= DYN_OP_GE) {
    unsigned hi_c = (o == DYN_OP_LT || o == DYN_OP_LE) ? (sign ? 0x53 : 0x54) : (sign ? 0x55 : 0x56);
    unsigned lo_c = o == DYN_OP_LT ? 0x54 : o == DYN_OP_LE ? 0x58 : o == DYN_OP_GT ? 0x56 : 0x5a;
    wasm_cg_get(g, ahi); wasm_cg_get(g, bhi); wasm_cg_op(g, hi_c);
    wasm_cg_get(g, ahi); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x51);
    wasm_cg_get(g, alo); wasm_cg_get(g, blo); wasm_cg_op(g, lo_c);
    wasm_cg_op(g, 0x71); wasm_cg_op(g, 0x72);
    return wasm_cg_save(g, 0x7f);
  }
  if (o == DYN_OP_ADD) {
    wasm_cg_get(g, alo); wasm_cg_get(g, blo); wasm_cg_op(g, 0x7c); unsigned rlo = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, rlo); wasm_cg_get(g, alo); wasm_cg_op(g, 0x54); wasm_cg_op(g, 0xad); unsigned cy = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, ahi); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x7c); unsigned hi1 = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, hi1); wasm_cg_get(g, cy); wasm_cg_op(g, 0x7c); unsigned rhi = wasm_cg_save(g, 0x7e);
    if (checked) {
      if (sign) {
        wasm_cg_get(g, ahi); wasm_cg_get(g, rhi); wasm_cg_op(g, 0x85);
        wasm_cg_get(g, bhi); wasm_cg_get(g, rhi); wasm_cg_op(g, 0x85);
        wasm_cg_op(g, 0x83); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x59); /* >=s 0 */
        wasm_cg_guard(g);
      } else {
        wasm_cg_get(g, hi1); wasm_cg_get(g, ahi); wasm_cg_op(g, 0x5a); /* hi1 >=u ahi */
        wasm_cg_get(g, rhi); wasm_cg_get(g, hi1); wasm_cg_op(g, 0x5a); /* rhi >=u hi1 */
        wasm_cg_op(g, 0x71);
        wasm_cg_guard(g);
      }
    }
    return wasm_w128_pack(g, rlo, rhi);
  }
  if (o == DYN_OP_SUB) {
    wasm_cg_get(g, alo); wasm_cg_get(g, blo); wasm_cg_op(g, 0x54); wasm_cg_op(g, 0xad); unsigned brw = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, alo); wasm_cg_get(g, blo); wasm_cg_op(g, 0x7d); unsigned rlo = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, ahi); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x7d); unsigned hi1 = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, hi1); wasm_cg_get(g, brw); wasm_cg_op(g, 0x7d); unsigned rhi = wasm_cg_save(g, 0x7e);
    if (checked) {
      if (sign) {
        wasm_cg_get(g, ahi); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x85);
        wasm_cg_get(g, ahi); wasm_cg_get(g, rhi); wasm_cg_op(g, 0x85);
        wasm_cg_op(g, 0x83); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x59);
        wasm_cg_guard(g);
      } else {
        wasm_cg_get(g, ahi); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x5a);
        wasm_cg_get(g, hi1); wasm_cg_get(g, brw); wasm_cg_op(g, 0x5a);
        wasm_cg_op(g, 0x71);
        wasm_cg_guard(g);
      }
    }
    return wasm_w128_pack(g, rlo, rhi);
  }
  if (o == DYN_OP_MUL) {
    /* 64x64 -> 128 via 32-bit limbs */
    unsigned mask32 = wasm_cg_constant(g, 0xffffffffu, 0x7e);
    wasm_cg_get(g, alo); wasm_cg_get(g, mask32); wasm_cg_op(g, 0x83); unsigned a0 = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, alo); wasm_cg_icon(g, 32, 0x7e); wasm_cg_op(g, 0x88); unsigned a1 = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, blo); wasm_cg_get(g, mask32); wasm_cg_op(g, 0x83); unsigned b0 = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, blo); wasm_cg_icon(g, 32, 0x7e); wasm_cg_op(g, 0x88); unsigned b1 = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, a0); wasm_cg_get(g, b0); wasm_cg_op(g, 0x7e); unsigned p00 = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, a0); wasm_cg_get(g, b1); wasm_cg_op(g, 0x7e); unsigned p01 = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, a1); wasm_cg_get(g, b0); wasm_cg_op(g, 0x7e); unsigned p10 = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, a1); wasm_cg_get(g, b1); wasm_cg_op(g, 0x7e); unsigned p11 = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, p00); wasm_cg_icon(g, 32, 0x7e); wasm_cg_op(g, 0x88);
    wasm_cg_get(g, p01); wasm_cg_get(g, mask32); wasm_cg_op(g, 0x83); wasm_cg_op(g, 0x7c);
    wasm_cg_get(g, p10); wasm_cg_get(g, mask32); wasm_cg_op(g, 0x83); wasm_cg_op(g, 0x7c);
    unsigned mid = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, p00); wasm_cg_get(g, mask32); wasm_cg_op(g, 0x83);
    wasm_cg_get(g, mid); wasm_cg_icon(g, 32, 0x7e); wasm_cg_op(g, 0x86); wasm_cg_op(g, 0x84);
    unsigned rlo = wasm_cg_save(g, 0x7e);
    wasm_cg_get(g, p11);
    wasm_cg_get(g, p01); wasm_cg_icon(g, 32, 0x7e); wasm_cg_op(g, 0x88); wasm_cg_op(g, 0x7c);
    wasm_cg_get(g, p10); wasm_cg_icon(g, 32, 0x7e); wasm_cg_op(g, 0x88); wasm_cg_op(g, 0x7c);
    wasm_cg_get(g, mid); wasm_cg_icon(g, 32, 0x7e); wasm_cg_op(g, 0x88); wasm_cg_op(g, 0x7c);
    wasm_cg_get(g, alo); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x7e); wasm_cg_op(g, 0x7c);
    wasm_cg_get(g, ahi); wasm_cg_get(g, blo); wasm_cg_op(g, 0x7e); wasm_cg_op(g, 0x7c);
    unsigned rhi = wasm_cg_save(g, 0x7e);
    if (checked) {
      /* Verify by dividing back when b != 0 (and catching MIN * -1). */
      unsigned res_p = wasm_w128_pack(g, rlo, rhi);
      wasm_cg_get(g, blo); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x84); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x52);
      wasm_cg_begin(g, 4, 0x40);
      if (sign) {
        wasm_cg_get(g, rlo); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x51);
        wasm_cg_get(g, rhi); wasm_cg_icon(g, UINT64_C(1) << 63, 0x7e); wasm_cg_op(g, 0x51); wasm_cg_op(g, 0x71);
        wasm_cg_get(g, blo); wasm_cg_icon(g, ~UINT64_C(0), 0x7e); wasm_cg_op(g, 0x51);
        wasm_cg_get(g, bhi); wasm_cg_icon(g, ~UINT64_C(0), 0x7e); wasm_cg_op(g, 0x51); wasm_cg_op(g, 0x71);
        wasm_cg_op(g, 0x71); wasm_cg_op(g, 0x45); wasm_cg_guard(g);
      }
      unsigned q = wasm_w128_binary(g, DYN_OP_DIV, t, t, res_p, rp, true, true);
      unsigned rem = wasm_w128_binary(g, DYN_OP_REM, t, t, res_p, rp, true, true);
      wasm_cg_get(g, wasm_w128_lo(g, q)); wasm_cg_get(g, alo); wasm_cg_op(g, 0x51);
      wasm_cg_get(g, wasm_w128_hi(g, q)); wasm_cg_get(g, ahi); wasm_cg_op(g, 0x51); wasm_cg_op(g, 0x71);
      wasm_cg_get(g, wasm_w128_lo(g, rem)); wasm_cg_get(g, wasm_w128_hi(g, rem)); wasm_cg_op(g, 0x84); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x51);
      wasm_cg_op(g, 0x71);
      wasm_cg_guard(g);
      wasm_cg_end(g);
      return res_p;
    }
    return wasm_w128_pack(g, rlo, rhi);
  }
  if (o == DYN_OP_DIV || o == DYN_OP_REM) {
    /* Divide-by-zero check */
    wasm_cg_get(g, blo); wasm_cg_get(g, bhi); wasm_cg_op(g, 0x84); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x52);
    wasm_cg_guard(g);
    bool want_rem = o == DYN_OP_REM;
    if (!sign) {
      unsigned qlo, qhi;
      w128_u_divmod(g, alo, ahi, blo, bhi, want_rem, &qlo, &qhi);
      return wasm_w128_pack(g, qlo, qhi);
    }
    /* Signed MIN / -1 check */
    wasm_cg_get(g, alo); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x51);
    wasm_cg_get(g, ahi); wasm_cg_icon(g, UINT64_C(1) << 63, 0x7e); wasm_cg_op(g, 0x51); wasm_cg_op(g, 0x71);
    wasm_cg_get(g, blo); wasm_cg_icon(g, ~UINT64_C(0), 0x7e); wasm_cg_op(g, 0x51);
    wasm_cg_get(g, bhi); wasm_cg_icon(g, ~UINT64_C(0), 0x7e); wasm_cg_op(g, 0x51); wasm_cg_op(g, 0x71);
    wasm_cg_op(g, 0x71); wasm_cg_op(g, 0x45); wasm_cg_guard(g);

    wasm_cg_get(g, ahi); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x53); unsigned aneg = wasm_cg_save(g, 0x7f);
    wasm_cg_get(g, bhi); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x53); unsigned bneg = wasm_cg_save(g, 0x7f);
    unsigned ualo = wasm_cg_tmp(g, 0x7e), uahi = wasm_cg_tmp(g, 0x7e);
    unsigned ublo = wasm_cg_tmp(g, 0x7e), ubhi = wasm_cg_tmp(g, 0x7e);
    wasm_cg_get(g, aneg);
    wasm_cg_begin(g, 4, 0x40);
    unsigned nalo, nahi; wasm_w128_neg_words(g, alo, ahi, &nalo, &nahi);
    wasm_cg_get(g, nalo); wasm_cg_set(g, ualo); wasm_cg_get(g, nahi); wasm_cg_set(g, uahi);
    wasm_cg_op(g, 5);
    wasm_cg_get(g, alo); wasm_cg_set(g, ualo); wasm_cg_get(g, ahi); wasm_cg_set(g, uahi);
    wasm_cg_end(g);
    wasm_cg_get(g, bneg);
    wasm_cg_begin(g, 4, 0x40);
    unsigned nblo, nbhi; wasm_w128_neg_words(g, blo, bhi, &nblo, &nbhi);
    wasm_cg_get(g, nblo); wasm_cg_set(g, ublo); wasm_cg_get(g, nbhi); wasm_cg_set(g, ubhi);
    wasm_cg_op(g, 5);
    wasm_cg_get(g, blo); wasm_cg_set(g, ublo); wasm_cg_get(g, bhi); wasm_cg_set(g, ubhi);
    wasm_cg_end(g);
    unsigned rlo, rhi;
    w128_u_divmod(g, ualo, uahi, ublo, ubhi, want_rem, &rlo, &rhi);
    unsigned out_lo = wasm_cg_tmp(g, 0x7e), out_hi = wasm_cg_tmp(g, 0x7e);
    if (want_rem) {
      wasm_cg_get(g, aneg);
    } else {
      wasm_cg_get(g, aneg); wasm_cg_get(g, bneg); wasm_cg_op(g, 0x73);
    }
    wasm_cg_begin(g, 4, 0x40);
    unsigned nrlo, nrhi; wasm_w128_neg_words(g, rlo, rhi, &nrlo, &nrhi);
    wasm_cg_get(g, nrlo); wasm_cg_set(g, out_lo); wasm_cg_get(g, nrhi); wasm_cg_set(g, out_hi);
    wasm_cg_op(g, 5);
    wasm_cg_get(g, rlo); wasm_cg_set(g, out_lo); wasm_cg_get(g, rhi); wasm_cg_set(g, out_hi);
    wasm_cg_end(g);
    return wasm_w128_pack(g, out_lo, out_hi);
  }
  g->failed = true;
  return lp;
}

static unsigned w128_to_f64(WG *g, unsigned p, bool is_signed) {
  unsigned lo = wasm_w128_lo(g, p), hi = wasm_w128_hi(g, p);
  unsigned two64 = wasm_cg_float_constant(g, 18446744073709551616.0, 0x7c);
  if (is_signed) {
    wasm_cg_get(g, hi); wasm_cg_op(g, 0xb9); /* f64.convert_i64_s */
    wasm_cg_get(g, two64); wasm_cg_op(g, 0xa2); /* f64.mul */
    wasm_cg_get(g, lo); wasm_cg_op(g, 0xba); /* f64.convert_i64_u */
    wasm_cg_op(g, 0xa0); /* f64.add */
    return wasm_cg_save(g, 0x7c);
  }
  wasm_cg_get(g, hi); wasm_cg_op(g, 0xba);
  wasm_cg_get(g, two64); wasm_cg_op(g, 0xa2);
  wasm_cg_get(g, lo); wasm_cg_op(g, 0xba);
  wasm_cg_op(g, 0xa0);
  return wasm_cg_save(g, 0x7c);
}

static unsigned wf64_to_128(WG *g, unsigned d, bool is_signed) {
  wasm_cg_get(g, d); wasm_cg_op(g, 0xbd);
  unsigned bits = wasm_cg_save(g, 0x7e);
  wasm_cg_get(g, bits); wasm_cg_icon(g, 63, 0x7e); wasm_cg_op(g, 0x88); wasm_cg_op(g, 0xa7);
  unsigned neg = wasm_cg_save(g, 0x7f);
  wasm_cg_get(g, bits); wasm_cg_icon(g, 52, 0x7e); wasm_cg_op(g, 0x88); wasm_cg_icon(g, 0x7ffu, 0x7e); wasm_cg_op(g, 0x83); wasm_cg_op(g, 0xa7);
  unsigned exp = wasm_cg_save(g, 0x7f);
  wasm_cg_get(g, bits); wasm_cg_icon(g, UINT64_C(0x000fffffffffffff), 0x7e); wasm_cg_op(g, 0x83);
  unsigned frac = wasm_cg_save(g, 0x7e);
  unsigned rlo = wasm_cg_constant(g, 0, 0x7e), rhi = wasm_cg_constant(g, 0, 0x7e);

  /* exp < 1023 -> 0; !is_signed && neg -> 0 */
  wasm_cg_get(g, exp); wasm_cg_icon(g, 1023, 0x7f); wasm_cg_op(g, 0x49); /* exp <u 1023 */
  if (!is_signed) { wasm_cg_get(g, neg); wasm_cg_op(g, 0x72); }
  wasm_cg_op(g, 0x45);
  wasm_cg_begin(g, 4, 0x40);
  unsigned max_exp = is_signed ? 1023u + 127u : 1023u + 128u;
  wasm_cg_get(g, exp); wasm_cg_icon(g, max_exp, 0x7f); wasm_cg_op(g, 0x4f); /* exp >=u max_exp */
  wasm_cg_begin(g, 4, 0x40);
  /* NaN -> 0; else saturate */
  wasm_cg_get(g, exp); wasm_cg_icon(g, 0x7ff, 0x7f); wasm_cg_op(g, 0x46);
  wasm_cg_get(g, frac); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x52);
  wasm_cg_op(g, 0x71); wasm_cg_op(g, 0x45);
  wasm_cg_begin(g, 4, 0x40);
  if (is_signed) {
    wasm_cg_get(g, neg);
    wasm_cg_begin(g, 4, 0x40);
    wasm_cg_icon(g, 0, 0x7e); wasm_cg_set(g, rlo);
    wasm_cg_icon(g, UINT64_C(1) << 63, 0x7e); wasm_cg_set(g, rhi);
    wasm_cg_op(g, 5);
    wasm_cg_icon(g, ~UINT64_C(0), 0x7e); wasm_cg_set(g, rlo);
    wasm_cg_icon(g, INT64_MAX, 0x7e); wasm_cg_set(g, rhi);
    wasm_cg_end(g);
  } else {
    wasm_cg_icon(g, ~UINT64_C(0), 0x7e); wasm_cg_set(g, rlo);
    wasm_cg_icon(g, ~UINT64_C(0), 0x7e); wasm_cg_set(g, rhi);
  }
  wasm_cg_end(g);
  wasm_cg_op(g, 5);
  /* In-range conversion: mant = frac | (1 << 52), uexp = exp - 1023 in [0, 127] */
  wasm_cg_get(g, frac); wasm_cg_icon(g, UINT64_C(1) << 52, 0x7e); wasm_cg_op(g, 0x84);
  unsigned mant = wasm_cg_save(g, 0x7e);
  wasm_cg_get(g, exp); wasm_cg_icon(g, 1023, 0x7f); wasm_cg_op(g, 0x6b);
  unsigned uexp = wasm_cg_save(g, 0x7f);
  wasm_cg_get(g, uexp); wasm_cg_icon(g, 52, 0x7f); wasm_cg_op(g, 0x4d); /* uexp <=u 52 */
  wasm_cg_begin(g, 4, 0x40);
  wasm_cg_get(g, mant); wasm_cg_icon(g, 52, 0x7f); wasm_cg_get(g, uexp); wasm_cg_op(g, 0x6b); wasm_cg_op(g, 0xad); wasm_cg_op(g, 0x88);
  wasm_cg_set(g, rlo);
  wasm_cg_icon(g, 0, 0x7e); wasm_cg_set(g, rhi);
  wasm_cg_op(g, 5);
  wasm_cg_get(g, uexp); wasm_cg_icon(g, 52, 0x7f); wasm_cg_op(g, 0x6b);
  unsigned sh = wasm_cg_save(g, 0x7f);
  unsigned base_p = wasm_w128_pack(g, mant, wasm_cg_constant(g, 0, 0x7e));
  unsigned shifted = wasm_w128_binary(g, DYN_OP_SHL, DYN_TYPE_U128, DYN_TYPE_U32, base_p, sh, true, true);
  wasm_cg_get(g, wasm_w128_lo(g, shifted)); wasm_cg_set(g, rlo);
  wasm_cg_get(g, wasm_w128_hi(g, shifted)); wasm_cg_set(g, rhi);
  wasm_cg_end(g);
  if (is_signed) {
    wasm_cg_get(g, neg);
    wasm_cg_begin(g, 4, 0x40);
    unsigned nlo, nhi; wasm_w128_neg_words(g, rlo, rhi, &nlo, &nhi);
    wasm_cg_get(g, nlo); wasm_cg_set(g, rlo); wasm_cg_get(g, nhi); wasm_cg_set(g, rhi);
    wasm_cg_end(g);
  }
  wasm_cg_end(g);
  wasm_cg_end(g);
  return wasm_w128_pack(g, rlo, rhi);
}

unsigned wasm_w128_convert(WG *g, unsigned v, DynType from, DynType to) {
  from = wasm_cg_wtag(g, from);
  to = wasm_cg_wtag(g, to);
  if (wasm_w128(from) && wasm_w128(to))
    return v;
  if (wasm_w128(to)) {
    if (from == DYN_TYPE_F32 || from == DYN_TYPE_F64) {
      unsigned d = from == DYN_TYPE_F64 ? v
                                        : wasm_cg_convert(g, v, DYN_TYPE_F32, DYN_TYPE_F64, false);
      return wf64_to_128(g, d, to == DYN_TYPE_I128);
    }
    unsigned lo;
    if (wasm_cg_wvt(g, from) == 0x7e) {
      lo = v;
    } else {
      wasm_cg_get(g, v);
      wasm_cg_op(g, wasm_cg_wsign(from) ? 0xac : 0xad);
      lo = wasm_cg_save(g, 0x7e);
    }
    unsigned hi;
    if (wasm_cg_wsign(from)) {
      wasm_cg_get(g, lo); wasm_cg_icon(g, 63, 0x7e); wasm_cg_op(g, 0x87);
      hi = wasm_cg_save(g, 0x7e);
    } else {
      hi = wasm_cg_constant(g, 0, 0x7e);
    }
    return wasm_w128_pack(g, lo, hi);
  }
  /* wasm_w128(from) -> non-128 */
  if (to == DYN_TYPE_F32 || to == DYN_TYPE_F64) {
    unsigned d = w128_to_f64(g, v, from == DYN_TYPE_I128);
    if (to == DYN_TYPE_F64) return d;
    return wasm_cg_convert(g, d, DYN_TYPE_F64, DYN_TYPE_F32, false);
  }
  unsigned lo = wasm_w128_lo(g, v);
  if (wasm_cg_wvt(g, to) == 0x7e)
    return lo;
  wasm_cg_get(g, lo); wasm_cg_op(g, 0xa7);
  return wasm_cg_normalize(g, wasm_cg_save(g, 0x7f), to);
}
