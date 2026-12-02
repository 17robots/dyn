/* WebAssembly 32-bit lowering for IEEE 754 binary16 (f16) and 128-bit
 * integers (i128 / u128). Included by codegen_wasm.c. */

static bool w128(DynType t) {
  return t == DYN_TYPE_I128 || t == DYN_TYPE_U128;
}
static bool wf16(DynType t) {
  return t == DYN_TYPE_F16;
}

static unsigned w128_pack(WG *g, unsigned lo, unsigned hi) {
  unsigned p = slot(g, 16, 16);
  store(g, p, lo, DYN_TYPE_U64);
  store(g, offset(g, p, 8), hi, DYN_TYPE_U64);
  return p;
}

static unsigned w128_lo(WG *g, unsigned p) {
  return load(g, p, DYN_TYPE_U64);
}

static unsigned w128_hi(WG *g, unsigned p) {
  return load(g, offset(g, p, 8), DYN_TYPE_U64);
}

/* ---- IEEE 754 binary16 <-> binary32 / binary64 ---- */

static unsigned wf16_to_f32(WG *g, unsigned h) {
  get(g, h); icon(g, 0x8000u, 0x7f); op(g, 0x71); icon(g, 16, 0x7f); op(g, 0x74);
  unsigned sign = save(g, 0x7f);
  get(g, h); icon(g, 10, 0x7f); op(g, 0x76); icon(g, 0x1fu, 0x7f); op(g, 0x71);
  unsigned exp = save(g, 0x7f);
  get(g, h); icon(g, 0x3ffu, 0x7f); op(g, 0x71);
  unsigned frac = save(g, 0x7f);
  unsigned bits = tmp(g, 0x7f);

  get(g, exp); op(g, 0x45); /* exp == 0 */
  begin(g, 4, 0x40);
  get(g, frac); op(g, 0x45); /* frac == 0 */
  begin(g, 4, 0x40);
  get(g, sign); set(g, bits);
  op(g, 5);
  /* Subnormal: normalize frac until bit 10 is set. */
  unsigned e = constant(g, 127 - 14, 0x7f);
  unsigned f = tmp(g, 0x7f);
  get(g, frac); set(g, f);
  unsigned out = g->depth; begin(g, 2, 0x40);
  unsigned lp = g->depth; begin(g, 3, 0x40);
  get(g, f); icon(g, 0x400u, 0x7f); op(g, 0x71);
  branch(g, out, true);
  get(g, f); icon(g, 1, 0x7f); op(g, 0x74); set(g, f);
  get(g, e); icon(g, 1, 0x7f); op(g, 0x6b); set(g, e);
  branch(g, lp, false);
  end(g); end(g);
  get(g, sign);
  get(g, e); icon(g, 23, 0x7f); op(g, 0x74); op(g, 0x72);
  get(g, f); icon(g, 0x3ffu, 0x7f); op(g, 0x71); icon(g, 13, 0x7f); op(g, 0x74); op(g, 0x72);
  set(g, bits);
  end(g);
  op(g, 5);
  get(g, exp); icon(g, 31, 0x7f); op(g, 0x46); /* exp == 31 */
  begin(g, 4, 0x40);
  get(g, sign); icon(g, 0x7f800000u, 0x7f); op(g, 0x72);
  get(g, frac); icon(g, 0, 0x7f); op(g, 0x47);
  begin(g, 4, 0x7f);
  icon(g, 0x00400000u, 0x7f);
  get(g, frac); icon(g, 13, 0x7f); op(g, 0x74); op(g, 0x72);
  op(g, 5);
  icon(g, 0, 0x7f);
  end(g);
  op(g, 0x72);
  set(g, bits);
  op(g, 5);
  /* Normal */
  get(g, sign);
  get(g, exp); icon(g, 112, 0x7f); op(g, 0x6a); icon(g, 23, 0x7f); op(g, 0x74); op(g, 0x72);
  get(g, frac); icon(g, 13, 0x7f); op(g, 0x74); op(g, 0x72);
  set(g, bits);
  end(g);
  end(g);

  get(g, bits);
  op(g, 0xbe); /* f32.reinterpret_i32 */
  return save(g, 0x7d);
}

static unsigned wf32_to_f16(WG *g, unsigned f) {
  get(g, f); op(g, 0xbc); /* i32.reinterpret_f32 */
  unsigned bits = save(g, 0x7f);
  get(g, bits); icon(g, 16, 0x7f); op(g, 0x76); icon(g, 0x8000u, 0x7f); op(g, 0x71);
  unsigned sign = save(g, 0x7f);
  get(g, bits); icon(g, 23, 0x7f); op(g, 0x76); icon(g, 0xffu, 0x7f); op(g, 0x71);
  unsigned exp = save(g, 0x7f);
  get(g, bits); icon(g, 0x7fffffu, 0x7f); op(g, 0x71);
  unsigned frac = save(g, 0x7f);
  unsigned res = tmp(g, 0x7f);

  get(g, exp); icon(g, 255, 0x7f); op(g, 0x46);
  begin(g, 4, 0x40);
  get(g, frac); icon(g, 0, 0x7f); op(g, 0x47);
  begin(g, 4, 0x40);
  get(g, frac); icon(g, 13, 0x7f); op(g, 0x76);
  unsigned pay = save(g, 0x7f);
  get(g, sign); icon(g, 0x7e00u, 0x7f); op(g, 0x72);
  get(g, pay); icon(g, 0, 0x7f); op(g, 0x47);
  begin(g, 4, 0x7f); get(g, pay); op(g, 5); icon(g, 1, 0x7f); end(g);
  op(g, 0x72); set(g, res);
  op(g, 5);
  get(g, sign); icon(g, 0x7c00u, 0x7f); op(g, 0x72); set(g, res);
  end(g);
  op(g, 5);
  /* e = (int)exp - 112 */
  get(g, exp); icon(g, 112, 0x7f); op(g, 0x6b);
  unsigned e = save(g, 0x7f);
  get(g, e); icon(g, 31, 0x7f); op(g, 0x4e); /* e >=s 31 */
  begin(g, 4, 0x40);
  get(g, sign); icon(g, 0x7c00u, 0x7f); op(g, 0x72); set(g, res);
  op(g, 5);
  get(g, e); icon(g, 0, 0x7f); op(g, 0x4c); /* e <=s 0 */
  begin(g, 4, 0x40);
  get(g, e); icon(g, (uint32_t)-10, 0x7f); op(g, 0x48); /* e <s -10 */
  begin(g, 4, 0x40);
  get(g, sign); set(g, res);
  op(g, 5);
  /* Subnormal: mant = frac | 0x800000, shift = 14 - e (14..24) */
  get(g, frac); icon(g, 0x800000u, 0x7f); op(g, 0x72);
  unsigned mant = save(g, 0x7f);
  icon(g, 14, 0x7f); get(g, e); op(g, 0x6b);
  unsigned shift = save(g, 0x7f);
  get(g, mant); get(g, shift); op(g, 0x76);
  unsigned q = save(g, 0x7f);
  icon(g, 1, 0x7f); get(g, shift); op(g, 0x74); icon(g, 1, 0x7f); op(g, 0x6b);
  get(g, mant); op(g, 0x71);
  unsigned rem = save(g, 0x7f);
  icon(g, 1, 0x7f); get(g, shift); icon(g, 1, 0x7f); op(g, 0x6b); op(g, 0x74);
  unsigned half = save(g, 0x7f);
  get(g, rem); get(g, half); op(g, 0x4b); /* rem >u half */
  get(g, rem); get(g, half); op(g, 0x46);
  get(g, q); icon(g, 1, 0x7f); op(g, 0x71);
  op(g, 0x71);
  op(g, 0x72);
  get(g, q); op(g, 0x6a);
  get(g, sign); op(g, 0x72);
  set(g, res);
  end(g);
  op(g, 5);
  /* Normal: biased = (e << 23) | frac, round at bit 13 */
  get(g, e); icon(g, 23, 0x7f); op(g, 0x74); get(g, frac); op(g, 0x72);
  unsigned biased = save(g, 0x7f);
  get(g, biased); icon(g, 13, 0x7f); op(g, 0x76);
  unsigned qn = save(g, 0x7f);
  get(g, biased); icon(g, 0x1fffu, 0x7f); op(g, 0x71);
  unsigned remn = save(g, 0x7f);
  get(g, remn); icon(g, 0x1000u, 0x7f); op(g, 0x4b);
  get(g, remn); icon(g, 0x1000u, 0x7f); op(g, 0x46);
  get(g, qn); icon(g, 1, 0x7f); op(g, 0x71);
  op(g, 0x71);
  op(g, 0x72);
  get(g, qn); op(g, 0x6a);
  get(g, sign); op(g, 0x72);
  set(g, res);
  end(g);
  end(g);
  end(g);
  return res;
}

static unsigned wf64_to_f16(WG *g, unsigned d) {
  get(g, d); op(g, 0xbd); /* i64.reinterpret_f64 */
  unsigned bits = save(g, 0x7e);
  get(g, bits); icon(g, 48, 0x7e); op(g, 0x88); icon(g, 0x8000u, 0x7e); op(g, 0x83); op(g, 0xa7);
  unsigned sign = save(g, 0x7f);
  get(g, bits); icon(g, 52, 0x7e); op(g, 0x88); icon(g, 0x7ffu, 0x7e); op(g, 0x83); op(g, 0xa7);
  unsigned exp = save(g, 0x7f);
  get(g, bits); icon(g, UINT64_C(0x000fffffffffffff), 0x7e); op(g, 0x83);
  unsigned frac = save(g, 0x7e);
  unsigned res = tmp(g, 0x7f);

  get(g, exp); icon(g, 2047, 0x7f); op(g, 0x46);
  begin(g, 4, 0x40);
  get(g, frac); icon(g, 0, 0x7e); op(g, 0x52);
  begin(g, 4, 0x40);
  get(g, frac); icon(g, 42, 0x7e); op(g, 0x88); op(g, 0xa7);
  unsigned pay = save(g, 0x7f);
  get(g, sign); icon(g, 0x7e00u, 0x7f); op(g, 0x72);
  get(g, pay); icon(g, 0, 0x7f); op(g, 0x47);
  begin(g, 4, 0x7f); get(g, pay); op(g, 5); icon(g, 1, 0x7f); end(g);
  op(g, 0x72); set(g, res);
  op(g, 5);
  get(g, sign); icon(g, 0x7c00u, 0x7f); op(g, 0x72); set(g, res);
  end(g);
  op(g, 5);
  get(g, exp); icon(g, 1008, 0x7f); op(g, 0x6b);
  unsigned e = save(g, 0x7f);
  get(g, e); icon(g, 31, 0x7f); op(g, 0x4e);
  begin(g, 4, 0x40);
  get(g, sign); icon(g, 0x7c00u, 0x7f); op(g, 0x72); set(g, res);
  op(g, 5);
  get(g, e); icon(g, 0, 0x7f); op(g, 0x4c);
  begin(g, 4, 0x40);
  get(g, e); icon(g, (uint32_t)-10, 0x7f); op(g, 0x48);
  begin(g, 4, 0x40);
  get(g, sign); set(g, res);
  op(g, 5);
  get(g, frac); icon(g, UINT64_C(1) << 52, 0x7e); op(g, 0x84);
  unsigned mant = save(g, 0x7e);
  icon(g, 43, 0x7f); get(g, e); op(g, 0x6b); op(g, 0xad);
  unsigned shift = save(g, 0x7e);
  get(g, mant); get(g, shift); op(g, 0x88);
  unsigned q = save(g, 0x7e);
  icon(g, 1, 0x7e); get(g, shift); op(g, 0x86); icon(g, 1, 0x7e); op(g, 0x7d);
  get(g, mant); op(g, 0x83);
  unsigned rem = save(g, 0x7e);
  icon(g, 1, 0x7e); get(g, shift); icon(g, 1, 0x7e); op(g, 0x7d); op(g, 0x86);
  unsigned half = save(g, 0x7e);
  get(g, rem); get(g, half); op(g, 0x56); /* rem >u half */
  get(g, rem); get(g, half); op(g, 0x51);
  get(g, q); icon(g, 1, 0x7e); op(g, 0x83); op(g, 0xa7);
  op(g, 0x71);
  op(g, 0x72);
  get(g, q); op(g, 0xa7); op(g, 0x6a);
  get(g, sign); op(g, 0x72);
  set(g, res);
  end(g);
  op(g, 5);
  get(g, e); op(g, 0xad); icon(g, 52, 0x7e); op(g, 0x86); get(g, frac); op(g, 0x84);
  unsigned biased = save(g, 0x7e);
  get(g, biased); icon(g, 42, 0x7e); op(g, 0x88);
  unsigned qn = save(g, 0x7e);
  get(g, biased); icon(g, (UINT64_C(1) << 42) - 1, 0x7e); op(g, 0x83);
  unsigned remn = save(g, 0x7e);
  unsigned halfn = constant(g, UINT64_C(1) << 41, 0x7e);
  get(g, remn); get(g, halfn); op(g, 0x56);
  get(g, remn); get(g, halfn); op(g, 0x51);
  get(g, qn); icon(g, 1, 0x7e); op(g, 0x83); op(g, 0xa7);
  op(g, 0x71);
  op(g, 0x72);
  get(g, qn); op(g, 0xa7); op(g, 0x6a);
  get(g, sign); op(g, 0x72);
  set(g, res);
  end(g);
  end(g);
  end(g);
  return res;
}

/* ---- 128-bit integer helpers ---- */

static void w128_neg_words(WG *g, unsigned lo, unsigned hi, unsigned *olo, unsigned *ohi) {
  icon(g, 0, 0x7e); get(g, lo); op(g, 0x54); op(g, 0xad); /* borrow = 0 <u lo */
  unsigned brw = save(g, 0x7e);
  icon(g, 0, 0x7e); get(g, lo); op(g, 0x7d);
  *olo = save(g, 0x7e);
  icon(g, 0, 0x7e); get(g, hi); op(g, 0x7d); get(g, brw); op(g, 0x7d);
  *ohi = save(g, 0x7e);
}

static void w128_u_divmod(WG *g, unsigned alo, unsigned ahi, unsigned blo, unsigned bhi,
                          bool want_rem, unsigned *olo, unsigned *ohi) {
  unsigned nlo = tmp(g, 0x7e), nhi = tmp(g, 0x7e);
  unsigned rlo = constant(g, 0, 0x7e), rhi = constant(g, 0, 0x7e);
  unsigned qlo = constant(g, 0, 0x7e), qhi = constant(g, 0, 0x7e);
  unsigned cnt = constant(g, 128, 0x7f);
  get(g, alo); set(g, nlo);
  get(g, ahi); set(g, nhi);
  unsigned out = g->depth; begin(g, 2, 0x40);
  unsigned lp = g->depth; begin(g, 3, 0x40);
  get(g, cnt); op(g, 0x45);
  branch(g, out, true);

  get(g, nhi); icon(g, 63, 0x7e); op(g, 0x88);
  unsigned top = save(g, 0x7e);
  get(g, nhi); icon(g, 1, 0x7e); op(g, 0x86);
  get(g, nlo); icon(g, 63, 0x7e); op(g, 0x88); op(g, 0x84); set(g, nhi);
  get(g, nlo); icon(g, 1, 0x7e); op(g, 0x86); set(g, nlo);

  get(g, rhi); icon(g, 1, 0x7e); op(g, 0x86);
  get(g, rlo); icon(g, 63, 0x7e); op(g, 0x88); op(g, 0x84); set(g, rhi);
  get(g, rlo); icon(g, 1, 0x7e); op(g, 0x86); get(g, top); op(g, 0x84); set(g, rlo);

  get(g, qhi); icon(g, 1, 0x7e); op(g, 0x86);
  get(g, qlo); icon(g, 63, 0x7e); op(g, 0x88); op(g, 0x84); set(g, qhi);
  get(g, qlo); icon(g, 1, 0x7e); op(g, 0x86); set(g, qlo);

  /* if (r >=u b) */
  get(g, rhi); get(g, bhi); op(g, 0x56);
  get(g, rhi); get(g, bhi); op(g, 0x51);
  get(g, rlo); get(g, blo); op(g, 0x5a);
  op(g, 0x71); op(g, 0x72);
  begin(g, 4, 0x40);
  get(g, rlo); get(g, blo); op(g, 0x54); op(g, 0xad);
  unsigned brw = save(g, 0x7e);
  get(g, rlo); get(g, blo); op(g, 0x7d); set(g, rlo);
  get(g, rhi); get(g, bhi); op(g, 0x7d); get(g, brw); op(g, 0x7d); set(g, rhi);
  get(g, qlo); icon(g, 1, 0x7e); op(g, 0x84); set(g, qlo);
  end(g);

  get(g, cnt); icon(g, 1, 0x7f); op(g, 0x6b); set(g, cnt);
  branch(g, lp, false);
  end(g); end(g);

  *olo = want_rem ? rlo : qlo;
  *ohi = want_rem ? rhi : qhi;
}

static unsigned w128_binary(WG *g, DynOperator o, DynType t, DynType rt,
                            unsigned lp, unsigned rp, bool wrap, bool proven) {
  bool sign = t == DYN_TYPE_I128;
  bool checked = !wrap && !proven;
  unsigned alo = w128_lo(g, lp), ahi = w128_hi(g, lp);
  if (o == DYN_OP_SHL || o == DYN_OP_SHR) {
    unsigned cnt = tmp(g, 0x7f);
    if (w128(rt)) {
      get(g, w128_lo(g, rp)); op(g, 0xa7);
    } else {
      get(g, rp);
      if (wvt(g, rt) == 0x7e) op(g, 0xa7);
    }
    icon(g, 127, 0x7f); op(g, 0x71); set(g, cnt);
    unsigned rlo = tmp(g, 0x7e), rhi = tmp(g, 0x7e);
    get(g, cnt); op(g, 0x45);
    begin(g, 4, 0x40);
    get(g, alo); set(g, rlo); get(g, ahi); set(g, rhi);
    op(g, 5);
    get(g, cnt); icon(g, 64, 0x7f); op(g, 0x4f); /* cnt >=u 64 */
    begin(g, 4, 0x40);
    get(g, cnt); icon(g, 64, 0x7f); op(g, 0x6b); op(g, 0xad);
    unsigned c64 = save(g, 0x7e);
    if (o == DYN_OP_SHL) {
      icon(g, 0, 0x7e); set(g, rlo);
      get(g, alo); get(g, c64); op(g, 0x86); set(g, rhi);
    } else if (sign) {
      get(g, ahi); get(g, c64); op(g, 0x87); set(g, rlo);
      get(g, ahi); icon(g, 63, 0x7e); op(g, 0x87); set(g, rhi);
    } else {
      get(g, ahi); get(g, c64); op(g, 0x88); set(g, rlo);
      icon(g, 0, 0x7e); set(g, rhi);
    }
    op(g, 5);
    get(g, cnt); op(g, 0xad); unsigned sh = save(g, 0x7e);
    icon(g, 64, 0x7e); get(g, sh); op(g, 0x7d); unsigned inv = save(g, 0x7e);
    if (o == DYN_OP_SHL) {
      get(g, alo); get(g, sh); op(g, 0x86); set(g, rlo);
      get(g, ahi); get(g, sh); op(g, 0x86);
      get(g, alo); get(g, inv); op(g, 0x88); op(g, 0x84); set(g, rhi);
    } else {
      get(g, alo); get(g, sh); op(g, 0x88);
      get(g, ahi); get(g, inv); op(g, 0x86); op(g, 0x84); set(g, rlo);
      get(g, ahi); get(g, sh); op(g, sign ? 0x87 : 0x88); set(g, rhi);
    }
    end(g);
    end(g);
    if (o == DYN_OP_SHL && checked) {
      /* Verify round-trip right shift equals original input. */
      unsigned back = w128_binary(g, DYN_OP_SHR, t, DYN_TYPE_U32, w128_pack(g, rlo, rhi), cnt, true, true);
      get(g, w128_lo(g, back)); get(g, alo); op(g, 0x51);
      get(g, w128_hi(g, back)); get(g, ahi); op(g, 0x51);
      op(g, 0x71);
      guard(g);
    }
    return w128_pack(g, rlo, rhi);
  }

  unsigned blo = w128_lo(g, rp), bhi = w128_hi(g, rp);
  if (o == DYN_OP_BIT_AND || o == DYN_OP_BIT_OR || o == DYN_OP_BIT_XOR) {
    unsigned c = o == DYN_OP_BIT_AND ? 0x83 : o == DYN_OP_BIT_OR ? 0x84 : 0x85;
    get(g, alo); get(g, blo); op(g, c); unsigned rlo = save(g, 0x7e);
    get(g, ahi); get(g, bhi); op(g, c); unsigned rhi = save(g, 0x7e);
    return w128_pack(g, rlo, rhi);
  }
  if (o == DYN_OP_EQ || o == DYN_OP_NE) {
    get(g, alo); get(g, blo); op(g, 0x85);
    get(g, ahi); get(g, bhi); op(g, 0x85);
    op(g, 0x84);
    icon(g, 0, 0x7e);
    op(g, o == DYN_OP_EQ ? 0x51 : 0x52);
    return save(g, 0x7f);
  }
  if (o >= DYN_OP_LT && o <= DYN_OP_GE) {
    unsigned hi_c = (o == DYN_OP_LT || o == DYN_OP_LE) ? (sign ? 0x53 : 0x54) : (sign ? 0x55 : 0x56);
    unsigned lo_c = o == DYN_OP_LT ? 0x54 : o == DYN_OP_LE ? 0x58 : o == DYN_OP_GT ? 0x56 : 0x5a;
    get(g, ahi); get(g, bhi); op(g, hi_c);
    get(g, ahi); get(g, bhi); op(g, 0x51);
    get(g, alo); get(g, blo); op(g, lo_c);
    op(g, 0x71); op(g, 0x72);
    return save(g, 0x7f);
  }
  if (o == DYN_OP_ADD) {
    get(g, alo); get(g, blo); op(g, 0x7c); unsigned rlo = save(g, 0x7e);
    get(g, rlo); get(g, alo); op(g, 0x54); op(g, 0xad); unsigned cy = save(g, 0x7e);
    get(g, ahi); get(g, bhi); op(g, 0x7c); unsigned hi1 = save(g, 0x7e);
    get(g, hi1); get(g, cy); op(g, 0x7c); unsigned rhi = save(g, 0x7e);
    if (checked) {
      if (sign) {
        get(g, ahi); get(g, rhi); op(g, 0x85);
        get(g, bhi); get(g, rhi); op(g, 0x85);
        op(g, 0x83); icon(g, 0, 0x7e); op(g, 0x59); /* >=s 0 */
        guard(g);
      } else {
        get(g, hi1); get(g, ahi); op(g, 0x5a); /* hi1 >=u ahi */
        get(g, rhi); get(g, hi1); op(g, 0x5a); /* rhi >=u hi1 */
        op(g, 0x71);
        guard(g);
      }
    }
    return w128_pack(g, rlo, rhi);
  }
  if (o == DYN_OP_SUB) {
    get(g, alo); get(g, blo); op(g, 0x54); op(g, 0xad); unsigned brw = save(g, 0x7e);
    get(g, alo); get(g, blo); op(g, 0x7d); unsigned rlo = save(g, 0x7e);
    get(g, ahi); get(g, bhi); op(g, 0x7d); unsigned hi1 = save(g, 0x7e);
    get(g, hi1); get(g, brw); op(g, 0x7d); unsigned rhi = save(g, 0x7e);
    if (checked) {
      if (sign) {
        get(g, ahi); get(g, bhi); op(g, 0x85);
        get(g, ahi); get(g, rhi); op(g, 0x85);
        op(g, 0x83); icon(g, 0, 0x7e); op(g, 0x59);
        guard(g);
      } else {
        get(g, ahi); get(g, bhi); op(g, 0x5a);
        get(g, hi1); get(g, brw); op(g, 0x5a);
        op(g, 0x71);
        guard(g);
      }
    }
    return w128_pack(g, rlo, rhi);
  }
  if (o == DYN_OP_MUL) {
    /* 64x64 -> 128 via 32-bit limbs */
    unsigned mask32 = constant(g, 0xffffffffu, 0x7e);
    get(g, alo); get(g, mask32); op(g, 0x83); unsigned a0 = save(g, 0x7e);
    get(g, alo); icon(g, 32, 0x7e); op(g, 0x88); unsigned a1 = save(g, 0x7e);
    get(g, blo); get(g, mask32); op(g, 0x83); unsigned b0 = save(g, 0x7e);
    get(g, blo); icon(g, 32, 0x7e); op(g, 0x88); unsigned b1 = save(g, 0x7e);
    get(g, a0); get(g, b0); op(g, 0x7e); unsigned p00 = save(g, 0x7e);
    get(g, a0); get(g, b1); op(g, 0x7e); unsigned p01 = save(g, 0x7e);
    get(g, a1); get(g, b0); op(g, 0x7e); unsigned p10 = save(g, 0x7e);
    get(g, a1); get(g, b1); op(g, 0x7e); unsigned p11 = save(g, 0x7e);
    get(g, p00); icon(g, 32, 0x7e); op(g, 0x88);
    get(g, p01); get(g, mask32); op(g, 0x83); op(g, 0x7c);
    get(g, p10); get(g, mask32); op(g, 0x83); op(g, 0x7c);
    unsigned mid = save(g, 0x7e);
    get(g, p00); get(g, mask32); op(g, 0x83);
    get(g, mid); icon(g, 32, 0x7e); op(g, 0x86); op(g, 0x84);
    unsigned rlo = save(g, 0x7e);
    get(g, p11);
    get(g, p01); icon(g, 32, 0x7e); op(g, 0x88); op(g, 0x7c);
    get(g, p10); icon(g, 32, 0x7e); op(g, 0x88); op(g, 0x7c);
    get(g, mid); icon(g, 32, 0x7e); op(g, 0x88); op(g, 0x7c);
    get(g, alo); get(g, bhi); op(g, 0x7e); op(g, 0x7c);
    get(g, ahi); get(g, blo); op(g, 0x7e); op(g, 0x7c);
    unsigned rhi = save(g, 0x7e);
    if (checked) {
      /* Verify by dividing back when b != 0 (and catching MIN * -1). */
      unsigned res_p = w128_pack(g, rlo, rhi);
      get(g, blo); get(g, bhi); op(g, 0x84); icon(g, 0, 0x7e); op(g, 0x52);
      begin(g, 4, 0x40);
      if (sign) {
        get(g, rlo); icon(g, 0, 0x7e); op(g, 0x51);
        get(g, rhi); icon(g, UINT64_C(1) << 63, 0x7e); op(g, 0x51); op(g, 0x71);
        get(g, blo); icon(g, ~UINT64_C(0), 0x7e); op(g, 0x51);
        get(g, bhi); icon(g, ~UINT64_C(0), 0x7e); op(g, 0x51); op(g, 0x71);
        op(g, 0x71); op(g, 0x45); guard(g);
      }
      unsigned q = w128_binary(g, DYN_OP_DIV, t, t, res_p, rp, true, true);
      unsigned rem = w128_binary(g, DYN_OP_REM, t, t, res_p, rp, true, true);
      get(g, w128_lo(g, q)); get(g, alo); op(g, 0x51);
      get(g, w128_hi(g, q)); get(g, ahi); op(g, 0x51); op(g, 0x71);
      get(g, w128_lo(g, rem)); get(g, w128_hi(g, rem)); op(g, 0x84); icon(g, 0, 0x7e); op(g, 0x51);
      op(g, 0x71);
      guard(g);
      end(g);
      return res_p;
    }
    return w128_pack(g, rlo, rhi);
  }
  if (o == DYN_OP_DIV || o == DYN_OP_REM) {
    /* Divide-by-zero check */
    get(g, blo); get(g, bhi); op(g, 0x84); icon(g, 0, 0x7e); op(g, 0x52);
    guard(g);
    bool want_rem = o == DYN_OP_REM;
    if (!sign) {
      unsigned qlo, qhi;
      w128_u_divmod(g, alo, ahi, blo, bhi, want_rem, &qlo, &qhi);
      return w128_pack(g, qlo, qhi);
    }
    /* Signed MIN / -1 check */
    get(g, alo); icon(g, 0, 0x7e); op(g, 0x51);
    get(g, ahi); icon(g, UINT64_C(1) << 63, 0x7e); op(g, 0x51); op(g, 0x71);
    get(g, blo); icon(g, ~UINT64_C(0), 0x7e); op(g, 0x51);
    get(g, bhi); icon(g, ~UINT64_C(0), 0x7e); op(g, 0x51); op(g, 0x71);
    op(g, 0x71); op(g, 0x45); guard(g);

    get(g, ahi); icon(g, 0, 0x7e); op(g, 0x53); unsigned aneg = save(g, 0x7f);
    get(g, bhi); icon(g, 0, 0x7e); op(g, 0x53); unsigned bneg = save(g, 0x7f);
    unsigned ualo = tmp(g, 0x7e), uahi = tmp(g, 0x7e);
    unsigned ublo = tmp(g, 0x7e), ubhi = tmp(g, 0x7e);
    get(g, aneg);
    begin(g, 4, 0x40);
    unsigned nalo, nahi; w128_neg_words(g, alo, ahi, &nalo, &nahi);
    get(g, nalo); set(g, ualo); get(g, nahi); set(g, uahi);
    op(g, 5);
    get(g, alo); set(g, ualo); get(g, ahi); set(g, uahi);
    end(g);
    get(g, bneg);
    begin(g, 4, 0x40);
    unsigned nblo, nbhi; w128_neg_words(g, blo, bhi, &nblo, &nbhi);
    get(g, nblo); set(g, ublo); get(g, nbhi); set(g, ubhi);
    op(g, 5);
    get(g, blo); set(g, ublo); get(g, bhi); set(g, ubhi);
    end(g);
    unsigned rlo, rhi;
    w128_u_divmod(g, ualo, uahi, ublo, ubhi, want_rem, &rlo, &rhi);
    unsigned out_lo = tmp(g, 0x7e), out_hi = tmp(g, 0x7e);
    if (want_rem) {
      get(g, aneg);
    } else {
      get(g, aneg); get(g, bneg); op(g, 0x73);
    }
    begin(g, 4, 0x40);
    unsigned nrlo, nrhi; w128_neg_words(g, rlo, rhi, &nrlo, &nrhi);
    get(g, nrlo); set(g, out_lo); get(g, nrhi); set(g, out_hi);
    op(g, 5);
    get(g, rlo); set(g, out_lo); get(g, rhi); set(g, out_hi);
    end(g);
    return w128_pack(g, out_lo, out_hi);
  }
  g->failed = true;
  return lp;
}

static unsigned w128_to_f64(WG *g, unsigned p, bool is_signed) {
  unsigned lo = w128_lo(g, p), hi = w128_hi(g, p);
  unsigned two64 = float_constant(g, 18446744073709551616.0, 0x7c);
  if (is_signed) {
    get(g, hi); op(g, 0xb9); /* f64.convert_i64_s */
    get(g, two64); op(g, 0xa2); /* f64.mul */
    get(g, lo); op(g, 0xba); /* f64.convert_i64_u */
    op(g, 0xa0); /* f64.add */
    return save(g, 0x7c);
  }
  get(g, hi); op(g, 0xba);
  get(g, two64); op(g, 0xa2);
  get(g, lo); op(g, 0xba);
  op(g, 0xa0);
  return save(g, 0x7c);
}

static unsigned wf64_to_128(WG *g, unsigned d, bool is_signed) {
  get(g, d); op(g, 0xbd);
  unsigned bits = save(g, 0x7e);
  get(g, bits); icon(g, 63, 0x7e); op(g, 0x88); op(g, 0xa7);
  unsigned neg = save(g, 0x7f);
  get(g, bits); icon(g, 52, 0x7e); op(g, 0x88); icon(g, 0x7ffu, 0x7e); op(g, 0x83); op(g, 0xa7);
  unsigned exp = save(g, 0x7f);
  get(g, bits); icon(g, UINT64_C(0x000fffffffffffff), 0x7e); op(g, 0x83);
  unsigned frac = save(g, 0x7e);
  unsigned rlo = constant(g, 0, 0x7e), rhi = constant(g, 0, 0x7e);

  /* exp < 1023 -> 0; !is_signed && neg -> 0 */
  get(g, exp); icon(g, 1023, 0x7f); op(g, 0x49); /* exp <u 1023 */
  if (!is_signed) { get(g, neg); op(g, 0x72); }
  op(g, 0x45);
  begin(g, 4, 0x40);
  unsigned max_exp = is_signed ? 1023u + 127u : 1023u + 128u;
  get(g, exp); icon(g, max_exp, 0x7f); op(g, 0x4f); /* exp >=u max_exp */
  begin(g, 4, 0x40);
  /* NaN -> 0; else saturate */
  get(g, exp); icon(g, 0x7ff, 0x7f); op(g, 0x46);
  get(g, frac); icon(g, 0, 0x7e); op(g, 0x52);
  op(g, 0x71); op(g, 0x45);
  begin(g, 4, 0x40);
  if (is_signed) {
    get(g, neg);
    begin(g, 4, 0x40);
    icon(g, 0, 0x7e); set(g, rlo);
    icon(g, UINT64_C(1) << 63, 0x7e); set(g, rhi);
    op(g, 5);
    icon(g, ~UINT64_C(0), 0x7e); set(g, rlo);
    icon(g, INT64_MAX, 0x7e); set(g, rhi);
    end(g);
  } else {
    icon(g, ~UINT64_C(0), 0x7e); set(g, rlo);
    icon(g, ~UINT64_C(0), 0x7e); set(g, rhi);
  }
  end(g);
  op(g, 5);
  /* In-range conversion: mant = frac | (1 << 52), uexp = exp - 1023 in [0, 127] */
  get(g, frac); icon(g, UINT64_C(1) << 52, 0x7e); op(g, 0x84);
  unsigned mant = save(g, 0x7e);
  get(g, exp); icon(g, 1023, 0x7f); op(g, 0x6b);
  unsigned uexp = save(g, 0x7f);
  get(g, uexp); icon(g, 52, 0x7f); op(g, 0x4d); /* uexp <=u 52 */
  begin(g, 4, 0x40);
  get(g, mant); icon(g, 52, 0x7f); get(g, uexp); op(g, 0x6b); op(g, 0xad); op(g, 0x88);
  set(g, rlo);
  icon(g, 0, 0x7e); set(g, rhi);
  op(g, 5);
  get(g, uexp); icon(g, 52, 0x7f); op(g, 0x6b);
  unsigned sh = save(g, 0x7f);
  unsigned base_p = w128_pack(g, mant, constant(g, 0, 0x7e));
  unsigned shifted = w128_binary(g, DYN_OP_SHL, DYN_TYPE_U128, DYN_TYPE_U32, base_p, sh, true, true);
  get(g, w128_lo(g, shifted)); set(g, rlo);
  get(g, w128_hi(g, shifted)); set(g, rhi);
  end(g);
  if (is_signed) {
    get(g, neg);
    begin(g, 4, 0x40);
    unsigned nlo, nhi; w128_neg_words(g, rlo, rhi, &nlo, &nhi);
    get(g, nlo); set(g, rlo); get(g, nhi); set(g, rhi);
    end(g);
  }
  end(g);
  end(g);
  return w128_pack(g, rlo, rhi);
}

static unsigned w128_convert(WG *g, unsigned v, DynType from, DynType to) {
  from = wtag(g, from);
  to = wtag(g, to);
  if (w128(from) && w128(to))
    return v;
  if (w128(to)) {
    if (from == DYN_TYPE_F16 || from == DYN_TYPE_F32 || from == DYN_TYPE_F64) {
      unsigned d = from == DYN_TYPE_F64 ? v
                   : from == DYN_TYPE_F32 ? convert(g, v, DYN_TYPE_F32, DYN_TYPE_F64, false)
                                          : convert(g, wf16_to_f32(g, v), DYN_TYPE_F32, DYN_TYPE_F64, false);
      return wf64_to_128(g, d, to == DYN_TYPE_I128);
    }
    unsigned lo;
    if (wvt(g, from) == 0x7e) {
      lo = v;
    } else {
      get(g, v);
      op(g, wsign(from) ? 0xac : 0xad);
      lo = save(g, 0x7e);
    }
    unsigned hi;
    if (wsign(from)) {
      get(g, lo); icon(g, 63, 0x7e); op(g, 0x87);
      hi = save(g, 0x7e);
    } else {
      hi = constant(g, 0, 0x7e);
    }
    return w128_pack(g, lo, hi);
  }
  /* w128(from) -> non-128 */
  if (to == DYN_TYPE_F16 || to == DYN_TYPE_F32 || to == DYN_TYPE_F64) {
    unsigned d = w128_to_f64(g, v, from == DYN_TYPE_I128);
    if (to == DYN_TYPE_F64) return d;
    if (to == DYN_TYPE_F32) return convert(g, d, DYN_TYPE_F64, DYN_TYPE_F32, false);
    return wf64_to_f16(g, d);
  }
  unsigned lo = w128_lo(g, v);
  if (wvt(g, to) == 0x7e)
    return lo;
  get(g, lo); op(g, 0xa7);
  return normalize(g, save(g, 0x7f), to);
}
