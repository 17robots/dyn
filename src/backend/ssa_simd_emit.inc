/* x86-64 SSE2 / SSE4.1 / AVX2 emitters for SO_SIMD, SO_SIMD_CMP, and SO_VOP
   (included by ssa.inc after x86_reg_op and ssa_parallel). */

static void ssa_simd_x64_half(BackendContext *ctx, DynType vtype, DynOperator op, int32_t off) {
  unsigned x0 = SSA_XS1 - X_XMM0, x1 = SSA_XS2 - X_XMM0, x2 = SSA_XS3 - X_XMM0;
  DynType elem = dyn_simd_elem(vtype);
  bool fl = dyn_simd_is_float(vtype);
  unsigned ebytes = dyn_simd_bytes(vtype) / dyn_simd_lanes(vtype);

  if (!fl && ebytes == 8 && op == DYN_OP_MUL) {
    /* 64-bit integer lane multiply: load both products before storing so dst==lhs/rhs is safe. */
    x86_mem_op(ctx, -1, true, OP1(0x8b), X_RAX, (SsaMemory){X_R11, -1, 1, off}, false);
    x86_mem_op(ctx, -1, true, OP2(0x0f, 0xaf), X_RAX, (SsaMemory){X_RCX, -1, 1, off}, false);
    x86_mem_op(ctx, -1, true, OP1(0x8b), X_RDX, (SsaMemory){X_R11, -1, 1, off + 8}, false);
    x86_mem_op(ctx, -1, true, OP2(0x0f, 0xaf), X_RDX, (SsaMemory){X_RCX, -1, 1, off + 8}, false);
    x86_mem_op(ctx, -1, true, OP1(0x89), X_RAX, (SsaMemory){X_R10, -1, 1, off}, false);
    x86_mem_op(ctx, -1, true, OP1(0x89), X_RDX, (SsaMemory){X_R10, -1, 1, off + 8}, false);
    return;
  }

  /* movdqu x0, [r11 + off] */
  x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x0, (SsaMemory){X_R11, -1, 1, off}, false);

  if (op == DYN_OP_BIT_NOT) {
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x74), x1, x1, false); /* pcmpeqb x1, x1 (all 1s) */
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x0, x1, false); /* pxor x0, x1 */
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x0, (SsaMemory){X_R10, -1, 1, off}, false);
    return;
  }

  if (op == DYN_OP_NEG) {
    if (fl && elem == DYN_TYPE_F32) {
      x86_move_immediate(ctx, X_RAX, UINT32_C(0x80000000));
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), x1, X_RAX, false); /* movd x1, eax */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), x1, x1, false); byte(ctx, 0x00); /* pshufd */
      x86_reg_op(ctx, -1, false, OP2(0x0f, 0x57), x0, x1, false); /* xorps */
    } else if (fl && elem == DYN_TYPE_F64) {
      x86_move_immediate(ctx, X_RAX, UINT64_C(0x8000000000000000));
      x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), x1, X_RAX, false); /* movq x1, rax */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), x1, x1, false); byte(ctx, 0x44); /* pshufd [0,1,0,1] */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x57), x0, x1, false); /* xorpd */
    } else {
      uint8_t subop = ebytes == 1 ? 0xf8 : ebytes == 2 ? 0xf9 : ebytes == 4 ? 0xfa : 0xfb;
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x1, x1, false); /* pxor x1, x1 (0) */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, subop), x1, x0, false); /* psub{b,w,d,q} x1, x0 */
      x0 = x1;
    }
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x0, (SsaMemory){X_R10, -1, 1, off}, false);
    return;
  }

  /* Binary op: load rhs into x1. */
  x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_RCX, -1, 1, off}, false);

  if (fl) {
    int pfx = elem == DYN_TYPE_F64 ? 0x66 : -1;
    uint8_t opc = op == DYN_OP_ADD ? 0x58 : op == DYN_OP_SUB ? 0x5c : op == DYN_OP_MUL ? 0x59 : 0x5e;
    x86_reg_op(ctx, pfx, false, OP2(0x0f, opc), x0, x1, false);
  } else if (op == DYN_OP_ADD || op == DYN_OP_SUB) {
    uint8_t opc = op == DYN_OP_ADD
                      ? (ebytes == 1 ? 0xfc : ebytes == 2 ? 0xfd : ebytes == 4 ? 0xfe : 0xd4)
                      : (ebytes == 1 ? 0xf8 : ebytes == 2 ? 0xf9 : ebytes == 4 ? 0xfa : 0xfb);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, opc), x0, x1, false);
  } else if (op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR) {
    uint8_t opc = op == DYN_OP_BIT_AND ? 0xdb : op == DYN_OP_BIT_OR ? 0xeb : 0xef;
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, opc), x0, x1, false);
  } else if (op == DYN_OP_MUL) {
    if (ebytes == 2) {
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xd5), x0, x1, false); /* pmullw */
    } else if (ebytes == 4) {
      if (ctx->sse41) {
        x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, 0x40), x0, x1, false); /* pmulld */
      } else {
        /* Pure SSE2 exact 32-bit lane multiply. */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), x2, x0, false); /* movdqa x2, x0 */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xf4), x0, x1, false); /* pmuludq x0, x1 */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x73), 3, x2, false); byte(ctx, 4); /* psrldq x2, 4 */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x73), 3, x1, false); byte(ctx, 4); /* psrldq x1, 4 */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xf4), x2, x1, false); /* pmuludq x2, x1 */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), x0, x0, false); byte(ctx, 0x08); /* pshufd */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), x2, x2, false); byte(ctx, 0x08); /* pshufd */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x62), x0, x2, false); /* punpckldq */
      }
    } else {
      /* 8-bit lane multiply in pure SSE2 via even/odd 16-bit products. */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), x2, x0, false); /* movdqa x2, x0 */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xd5), x0, x1, false); /* pmullw x0, x1 */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 2, x2, false); byte(ctx, 8); /* psrlw x2, 8 */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 2, x1, false); byte(ctx, 8); /* psrlw x1, 8 */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xd5), x2, x1, false); /* pmullw x2, x1 */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 6, x2, false); byte(ctx, 8); /* psllw x2, 8 */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 6, x0, false); byte(ctx, 8); /* psllw x0, 8 */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 2, x0, false); byte(ctx, 8); /* psrlw x0, 8 */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xeb), x0, x2, false); /* por x0, x2 */
    }
  }

  x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x0, (SsaMemory){X_R10, -1, 1, off}, false);
}

static bool ssa_simd_x64_avx2(BackendContext *ctx, DynType vtype, DynOperator op) {
  if (!ctx->avx2 || dyn_simd_bytes(vtype) != 32) return false;
  if (op == DYN_OP_NEG || op == DYN_OP_BIT_NOT) return false; /* 2x128-bit SSE2 handles unary cleanly */
  unsigned y0 = SSA_XS1 - X_XMM0, y1 = SSA_XS2 - X_XMM0;
  DynType elem = dyn_simd_elem(vtype);
  bool fl = dyn_simd_is_float(vtype);
  /* vmovdqu y0, [r11]; vmovdqu y1, [rcx] */
  x86_vex_mem(ctx, 1, false, 2, true, y0, 0, 0x6f, (SsaMemory){X_R11, -1, 1, 0});
  x86_vex_mem(ctx, 1, false, 2, true, y1, 0, 0x6f, (SsaMemory){X_RCX, -1, 1, 0});
  if (fl) {
    unsigned pp = elem == DYN_TYPE_F64 ? 1u : 0u;
    uint8_t opc = op == DYN_OP_ADD ? 0x58 : op == DYN_OP_SUB ? 0x5c : op == DYN_OP_MUL ? 0x59 : 0x5e;
    x86_vex_reg(ctx, 1, false, pp, true, y0, y0, opc, y1);
  } else if (op == DYN_OP_MUL) {
    /* u32x8 / i32x8: vpmulld (0F 38 40) */
    x86_vex_reg(ctx, 2, false, 1, true, y0, y0, 0x40, y1);
  } else {
    uint8_t opc = op == DYN_OP_ADD ? 0xfe : op == DYN_OP_SUB ? 0xfa :
                  op == DYN_OP_BIT_AND ? 0xdb : op == DYN_OP_BIT_OR ? 0xeb : 0xef;
    x86_vex_reg(ctx, 1, false, 1, true, y0, y0, opc, y1);
  }
  /* vmovdqu [r10], y0 (vzeroupper is hoisted to calls/epilogue via e->has_avx2). */
  x86_vex_mem(ctx, 1, false, 2, true, y0, 0, 0x7f, (SsaMemory){X_R10, -1, 1, 0});
  return true;
}

/* Register-to-register SSE2 (SC_V128) and AVX2 (SC_V256) emission for SO_VOP. */
static void ssa_vop_emit_x64(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  DynType vtype = (DynType)v->aux;
  DynOperator op = (DynOperator)v->aux2;
  DynType elem = dyn_simd_elem(vtype);
  bool fl = dyn_simd_is_float(vtype);
  unsigned ebytes = dyn_simd_bytes(vtype) / dyn_simd_lanes(vtype);
  unsigned d = ssa_target(e, v);
  unsigned ra = ssa_get(e, v->a, SSA_XS1);
  unsigned rb = v->b >= 0 ? ssa_get(e, v->b, SSA_XS2) : 0;

  if (v->cls == SC_V256) {
    unsigned dr = d - X_XMM0, ar = ra - X_XMM0, br = v->b >= 0 ? rb - X_XMM0 : 0;
    unsigned t0 = SSA_XS3 - X_XMM0;
    if (op == DYN_OP_BIT_NOT) {
      x86_vex_reg(ctx, 1, false, 1, true, t0, t0, 0x76, t0); /* vpcmpeqd t0, t0, t0 */
      x86_vex_reg(ctx, 1, false, 1, true, dr, ar, 0xef, t0); /* vpxor dr, ar, t0 */
    } else if (op == DYN_OP_NEG) {
      if (fl && elem == DYN_TYPE_F32) {
        x86_move_immediate(ctx, X_RAX, UINT32_C(0x80000000));
        x86_vex_reg(ctx, 1, false, 1, false, t0, 0, 0x6e, X_RAX); /* vmovd xmm_t0, eax */
        x86_vex_reg(ctx, 2, false, 1, true, t0, 0, 0x58, t0);     /* vpbroadcastd ymm_t0, xmm_t0 */
        x86_vex_reg(ctx, 1, false, 0, true, dr, ar, 0x57, t0);    /* vxorps dr, ar, t0 */
      } else if (fl && elem == DYN_TYPE_F64) {
        x86_move_immediate(ctx, X_RAX, UINT64_C(0x8000000000000000));
        x86_vex_reg(ctx, 1, true, 1, false, t0, 0, 0x6e, X_RAX);  /* vmovq xmm_t0, rax */
        x86_vex_reg(ctx, 2, false, 1, true, t0, 0, 0x59, t0);     /* vpbroadcastq ymm_t0, xmm_t0 */
        x86_vex_reg(ctx, 1, false, 1, true, dr, ar, 0x57, t0);    /* vxorpd dr, ar, t0 */
      } else {
        x86_vex_reg(ctx, 1, false, 1, true, t0, t0, 0xef, t0);    /* vpxor t0, t0, t0 */
        x86_vex_reg(ctx, 1, false, 1, true, dr, t0, 0xfa, ar);    /* vpsubd dr, t0, ar */
      }
    } else if (fl) {
      unsigned pp = elem == DYN_TYPE_F64 ? 1u : 0u;
      uint8_t opc = op == DYN_OP_ADD ? 0x58 : op == DYN_OP_SUB ? 0x5c : op == DYN_OP_MUL ? 0x59 : 0x5e;
      x86_vex_reg(ctx, 1, false, pp, true, dr, ar, opc, br);
    } else if (op == DYN_OP_MUL) {
      x86_vex_reg(ctx, 2, false, 1, true, dr, ar, 0x40, br);      /* vpmulld */
    } else {
      uint8_t opc = op == DYN_OP_ADD ? 0xfe : op == DYN_OP_SUB ? 0xfa :
                    op == DYN_OP_BIT_AND ? 0xdb : op == DYN_OP_BIT_OR ? 0xeb : 0xef;
      x86_vex_reg(ctx, 1, false, 1, true, dr, ar, opc, br);
    }
    ssa_put(e, v, d);
    return;
  }

  /* 128-bit SSE2 / SSE4.1 register-to-register op. */
  unsigned s1 = SSA_XS1 - X_XMM0, s2 = SSA_XS2 - X_XMM0, s3 = SSA_XS3 - X_XMM0;
  if (op == DYN_OP_BIT_NOT) {
    unsigned dr = d - X_XMM0, ar = ra - X_XMM0;
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x74), s2, s2, false); /* pcmpeqb s2, s2 */
    if (dr != ar) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, ar, false);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), dr, s2, false); /* pxor dr, s2 */
    ssa_put(e, v, d);
    return;
  }
  if (op == DYN_OP_NEG) {
    unsigned dr = d - X_XMM0, ar = ra - X_XMM0;
    if (fl && elem == DYN_TYPE_F32) {
      x86_move_immediate(ctx, X_RAX, UINT32_C(0x80000000));
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), s2, X_RAX, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s2, s2, false); byte(ctx, 0x00);
      if (dr != ar) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, ar, false);
      x86_reg_op(ctx, -1, false, OP2(0x0f, 0x57), dr, s2, false);
    } else if (fl && elem == DYN_TYPE_F64) {
      x86_move_immediate(ctx, X_RAX, UINT64_C(0x8000000000000000));
      x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), s2, X_RAX, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s2, s2, false); byte(ctx, 0x44);
      if (dr != ar) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, ar, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x57), dr, s2, false);
    } else {
      uint8_t subop = ebytes == 1 ? 0xf8 : ebytes == 2 ? 0xf9 : ebytes == 4 ? 0xfa : 0xfb;
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), s2, s2, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, subop), s2, ar, false);
      if (dr != s2) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, s2, false);
    }
    ssa_put(e, v, d);
    return;
  }

  bool commutes = op == DYN_OP_ADD || op == DYN_OP_MUL || op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR;
  unsigned work = d;
  if (d == rb && d != ra) {
    if (commutes) { unsigned t = ra; ra = rb; rb = t; }
    else work = SSA_XS1;
  }
  unsigned wr = work - X_XMM0, ar = ra - X_XMM0, br = rb - X_XMM0;
  if (wr != ar) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), wr, ar, false);

  if (fl) {
    int pfx = elem == DYN_TYPE_F64 ? 0x66 : -1;
    uint8_t opc = op == DYN_OP_ADD ? 0x58 : op == DYN_OP_SUB ? 0x5c : op == DYN_OP_MUL ? 0x59 : 0x5e;
    x86_reg_op(ctx, pfx, false, OP2(0x0f, opc), wr, br, false);
  } else if (op == DYN_OP_ADD || op == DYN_OP_SUB) {
    uint8_t opc = op == DYN_OP_ADD
                      ? (ebytes == 1 ? 0xfc : ebytes == 2 ? 0xfd : ebytes == 4 ? 0xfe : 0xd4)
                      : (ebytes == 1 ? 0xf8 : ebytes == 2 ? 0xf9 : ebytes == 4 ? 0xfa : 0xfb);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, opc), wr, br, false);
  } else if (op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR) {
    uint8_t opc = op == DYN_OP_BIT_AND ? 0xdb : op == DYN_OP_BIT_OR ? 0xeb : 0xef;
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, opc), wr, br, false);
  } else if (op == DYN_OP_MUL) {
    if (ebytes == 2) {
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xd5), wr, br, false); /* pmullw */
    } else if (ebytes == 4) {
      if (ctx->sse41) {
        x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, 0x40), wr, br, false); /* pmulld */
      } else {
        /* Copy rhs to scratch s2 so pure SSE2 shift does not clobber live rb. */
        if (br != s2) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), s2, br, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), s3, wr, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xf4), wr, s2, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x73), 3, s3, false); byte(ctx, 4);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x73), 3, s2, false); byte(ctx, 4);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xf4), s3, s2, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), wr, wr, false); byte(ctx, 0x08);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s3, s3, false); byte(ctx, 0x08);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x62), wr, s3, false);
      }
    } else {
      /* 8-bit lane multiply in pure SSE2 without clobbering live rb. */
      if (br != s2) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), s2, br, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), s3, wr, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xd5), wr, s2, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 2, s3, false); byte(ctx, 8);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 2, s2, false); byte(ctx, 8);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xd5), s3, s2, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 6, s3, false); byte(ctx, 8);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 6, wr, false); byte(ctx, 8);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 2, wr, false); byte(ctx, 8);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xeb), wr, s3, false);
    }
  }
  if (work != d) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), d - X_XMM0, wr, false);
  (void)s1;
  ssa_put(e, v, d);
}

static void ssa_simd_emit_x64(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  DynType vtype = (DynType)v->aux;
  DynOperator op = (DynOperator)v->aux2;
  unsigned n = v->c >= 0 ? 3u : 2u;
  SsaMove moves[3] = {ssa_source(e, v->a), ssa_source(e, v->b),
                      v->c >= 0 ? ssa_source(e, v->c) : (SsaMove){0}};
  unsigned regs[3] = {X_R10, X_R11, X_RCX};
  for (unsigned i = 0; i < n; ++i) {
    moves[i].dst_kind = L_REG; moves[i].dst = regs[i]; moves[i].cls = SC_INT;
  }
  ssa_parallel(e, moves, n);
  if (ssa_simd_x64_avx2(ctx, vtype, op)) return;
  ssa_simd_x64_half(ctx, vtype, op, 0);
  if (dyn_simd_bytes(vtype) == 32) ssa_simd_x64_half(ctx, vtype, op, 16);
}

static void ssa_simd_cmp_half_x64(BackendContext *ctx, DynType vtype, int32_t off, unsigned dst_gpr) {
  unsigned x0 = SSA_XS1 - X_XMM0, x1 = SSA_XS2 - X_XMM0;
  DynType elem = dyn_simd_elem(vtype);
  x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x0, (SsaMemory){X_R10, -1, 1, off}, false);
  x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_R11, -1, 1, off}, false);
  if (elem == DYN_TYPE_F32) {
    x86_reg_op(ctx, -1, false, OP2(0x0f, 0xc2), x0, x1, false); byte(ctx, 0x00); /* cmpeqps */
    x86_reg_op(ctx, -1, false, OP2(0x0f, 0x50), dst_gpr, x0, false); /* movmskps */
  } else if (elem == DYN_TYPE_F64) {
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xc2), x0, x1, false); byte(ctx, 0x00); /* cmpeqpd */
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x50), dst_gpr, x0, false); /* movmskpd */
  } else {
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x74), x0, x1, false); /* pcmpeqb */
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xd7), dst_gpr, x0, false); /* pmovmskb */
  }
}

static void ssa_simd_cmp_x64(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  DynType vtype = (DynType)v->aux;
  DynOperator op = (DynOperator)v->aux2;
  SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
  moves[0].dst_kind = L_REG; moves[0].dst = X_R10; moves[0].cls = SC_INT;
  moves[1].dst_kind = L_REG; moves[1].dst = X_R11; moves[1].cls = SC_INT;
  ssa_parallel(e, moves, 2);
  DynType elem = dyn_simd_elem(vtype);
  uint32_t expected = elem == DYN_TYPE_F32 ? 0x0fu : elem == DYN_TYPE_F64 ? 0x03u : 0xffffu;
  ssa_simd_cmp_half_x64(ctx, vtype, 0, X_RAX);
  if (dyn_simd_bytes(vtype) == 32) {
    ssa_simd_cmp_half_x64(ctx, vtype, 16, X_RDX);
    x86_reg_op(ctx, -1, false, OP1(0x21), X_RDX, X_RAX, false); /* and eax, edx */
  }
  /* cmp eax, expected; set{e,ne} al; movzx eax, al */
  CODE(0x3d); word(ctx, expected);
  unsigned d = ssa_target(e, v);
  x86_reg_op(ctx, -1, false, OP2(0x0f, op == DYN_OP_NE ? 0x95 : 0x94), 0, d, true);
  x86_reg_op(ctx, -1, false, OP2(0x0f, 0xb6), d, d, true);
  ssa_put(e, v, d);
}
