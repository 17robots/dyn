#include "ssa_internal.h"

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

  /* Extended hardware SIMD builtins (op >= 64: MIN, MAX, ABS, SQRT, EQ, LT, LE, GT, GE). */
  if ((int)op >= 64) {
    int sop = (int)op - 64; /* 0=MIN,1=MAX,2=ABS,3=SQRT,4=EQ,5=LT,6=LE,7=GT,8=GE */
    if (sop == 3) { /* SQRT */
      x86_reg_op(ctx, elem == DYN_TYPE_F64 ? 0x66 : -1, false, OP2(0x0f, 0x51), x0, x0, false); /* sqrtps/sqrtpd */
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x0, (SsaMemory){X_R10, -1, 1, off}, false);
      return;
    }
    if (sop == 2) { /* ABS */
      if (elem == DYN_TYPE_F32) {
        x86_move_immediate(ctx, X_RAX, UINT32_C(0x7fffffff));
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), x1, X_RAX, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), x1, x1, false); byte(ctx, 0x00);
        x86_reg_op(ctx, -1, false, OP2(0x0f, 0x54), x0, x1, false); /* andps */
      } else if (elem == DYN_TYPE_F64) {
        x86_move_immediate(ctx, X_RAX, UINT64_C(0x7fffffffffffffff));
        x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), x1, X_RAX, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), x1, x1, false); byte(ctx, 0x44);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x54), x0, x1, false); /* andpd */
      } else if (ebytes == 4) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), x1, x0, false); /* movdqa x1, x0 */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x72), 4, x1, false); byte(ctx, 31); /* psrad x1, 31 */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x0, x1, false); /* pxor x0, x1 */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xfa), x0, x1, false); /* psubd x0, x1 */
      } else if (ebytes == 2) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), x1, x0, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 4, x1, false); byte(ctx, 15); /* psraw x1, 15 */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x0, x1, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xf9), x0, x1, false); /* psubw x0, x1 */
      } else {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x1, x1, false); /* pxor x1, x1 */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x64), x1, x0, false); /* pcmpgtb x1, x0 (0 > x0) */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x0, x1, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xf8), x0, x1, false); /* psubb x0, x1 */
      }
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x0, (SsaMemory){X_R10, -1, 1, off}, false);
      return;
    }
    /* Binary SIMD builtin: load rhs into x1. */
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_RCX, -1, 1, off}, false);
    if (sop == 0 || sop == 1) { /* MIN / MAX */
      if (fl) {
        int pfx = elem == DYN_TYPE_F64 ? 0x66 : -1;
        x86_reg_op(ctx, pfx, false, OP2(0x0f, sop == 0 ? 0x5d : 0x5f), x0, x1, false); /* minps/pd, maxps/pd */
      } else if (vtype == DYN_TYPE_I16X8) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, sop == 0 ? 0xea : 0xee), x0, x1, false); /* pminsw/pmaxsw */
      } else if (vtype == DYN_TYPE_U8X16) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, sop == 0 ? 0xda : 0xde), x0, x1, false); /* pminub/pmaxub */
      } else if (vtype == DYN_TYPE_I32X4) {
        if (ctx->sse41) {
          x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, sop == 0 ? 0x39 : 0x3d), x0, x1, false); /* pminsd/pmaxsd */
        } else {
          /* Pure SSE2: mask = (x0 > x1); min picks x1 where mask else x0; max picks x0 where mask else x1. */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), x2, x0, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x66), x2, x1, false); /* pcmpgtd x2, x1 (x0 > x1) */
          if (sop == 0) {
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdb), x1, x2, false); /* pand x1, x2 */
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdf), x2, x0, false); /* pandn x2, x0 */
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xeb), x1, x2, false); /* por x1, x2 */
            x0 = x1;
          } else {
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdb), x0, x2, false); /* pand x0, x2 */
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdf), x2, x1, false); /* pandn x2, x1 */
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xeb), x0, x2, false); /* por x0, x2 */
          }
        }
      } else if (vtype == DYN_TYPE_U32X4) {
        if (ctx->sse41) {
          x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, sop == 0 ? 0x3b : 0x3f), x0, x1, false); /* pminud/pmaxud */
        } else {
          /* Bias both by 0x80000000, compare signed, blend original x0/x1. */
          x86_move_immediate(ctx, X_RAX, UINT32_C(0x80000000));
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), x2, X_RAX, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), x2, x2, false); byte(ctx, 0x00);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x0, x2, false); /* pxor x0, bias */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x1, x2, false); /* pxor x1, bias */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), x2, x0, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x66), x2, x1, false); /* pcmpgtd */
          if (sop == 0) {
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdb), x1, x2, false);
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdf), x2, x0, false);
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xeb), x1, x2, false);
            x0 = x1;
          } else {
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdb), x0, x2, false);
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdf), x2, x1, false);
            x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xeb), x0, x2, false);
          }
          x86_move_immediate(ctx, X_RAX, UINT32_C(0x80000000));
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), x2, X_RAX, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), x2, x2, false); byte(ctx, 0x00);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x0, x2, false); /* unbias */
        }
      }
    } else { /* EQ=4, LT=5, LE=6, GT=7, GE=8 on f32x4 or i32x4 */
      if (vtype == DYN_TYPE_F32X4) {
        if (sop == 4) { x86_reg_op(ctx, -1, false, OP2(0x0f, 0xc2), x0, x1, false); byte(ctx, 0x00); }
        else if (sop == 5) { x86_reg_op(ctx, -1, false, OP2(0x0f, 0xc2), x0, x1, false); byte(ctx, 0x01); }
        else if (sop == 6) { x86_reg_op(ctx, -1, false, OP2(0x0f, 0xc2), x0, x1, false); byte(ctx, 0x02); }
        else if (sop == 7) { x86_reg_op(ctx, -1, false, OP2(0x0f, 0xc2), x1, x0, false); byte(ctx, 0x01); x0 = x1; }
        else { x86_reg_op(ctx, -1, false, OP2(0x0f, 0xc2), x1, x0, false); byte(ctx, 0x02); x0 = x1; }
      } else if (vtype == DYN_TYPE_U8X16) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x74), x0, x1, false); /* pcmpeqb */
      } else { /* i32x4 */
        if (sop == 4) { x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x76), x0, x1, false); } /* pcmpeqd */
        else if (sop == 7) { x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x66), x0, x1, false); } /* pcmpgtd a, b */
        else if (sop == 5) { x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x66), x1, x0, false); x0 = x1; } /* pcmpgtd b, a */
        else if (sop == 6) { /* !(a > b) */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x66), x0, x1, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x74), x2, x2, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x0, x2, false);
        } else { /* !(b > a) */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x66), x1, x0, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x74), x2, x2, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), x1, x2, false);
          x0 = x1;
        }
      }
    }
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x0, (SsaMemory){X_R10, -1, 1, off}, false);
    return;
  }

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

/* Register-to-register 128-bit SSE2 / SSE4.1 emission for SO_VOP. */
void ssa_vop_emit_x64(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  DynType vtype = (DynType)ssa_aux(e->s, v);
  int64_t op_raw = ssa_aux2(e->s, v);
  DynOperator op = (DynOperator)op_raw;
  DynType elem = dyn_simd_elem(vtype);
  bool fl = dyn_simd_is_float(vtype);
  unsigned ebytes = dyn_simd_bytes(vtype) / dyn_simd_lanes(vtype);
  unsigned d = ssa_target(e, v);
  if (op_raw == -1) {
    /* Register SIMD splat: broadcast scalar v->a into all lanes of d (SC_V128). */
    unsigned dr = d - X_XMM0;
    if (fl) {
      unsigned ra = ssa_get(e, v->a, SSA_XS1);
      unsigned ar = ra - X_XMM0;
      if (elem == DYN_TYPE_F32) {
        if (ctx->avx2) {
          x86_vex_reg(ctx, 2, false, 1, false, dr, 0, 0x18, ar); /* vbroadcastss dr, ar */
        } else {
          if (dr != ar) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, ar, false);
          x86_reg_op(ctx, -1, false, OP2(0x0f, 0xc6), dr, dr, false); byte(ctx, 0x00); /* shufps dr, dr, 0 */
        }
      } else {
        if (ctx->avx2) {
          x86_vex_reg(ctx, 1, false, 1, false, dr, ar, 0x14, ar); /* vunpcklpd dr, ar, ar */
        } else {
          if (dr != ar) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, ar, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x14), dr, dr, false); /* unpcklpd dr, dr */
        }
      }
    } else {
      unsigned ra = ssa_get(e, v->a, X_R11);
      if (ebytes == 8) {
        x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), dr, ra, false);  /* movq dr, ra */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6c), dr, dr, false); /* punpcklqdq dr, dr */
      } else {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), dr, ra, false); /* movd dr, ra */
        if (ebytes == 1) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x60), dr, dr, false); /* punpcklbw dr, dr */
        if (ebytes <= 2) { x86_reg_op(ctx, 0xf2, false, OP2(0x0f, 0x70), dr, dr, false); byte(ctx, 0x00); } /* pshuflw */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), dr, dr, false); byte(ctx, 0x00); /* pshufd dr, dr, 0 */
      }
    }
    ssa_put(e, v, d);
    return;
  }
  unsigned ra = ssa_get(e, v->a, SSA_XS1);
  unsigned rb = v->b >= 0 ? ssa_get(e, v->b, SSA_XS2) : 0;
  unsigned rc = v->c >= 0 ? ssa_get(e, v->c, SSA_XS3) : 0;

  /* 128-bit SSE2 / SSE4.1 / AVX2 / FMA3 register-to-register op. */
  unsigned s1 = SSA_XS1 - X_XMM0, s2 = SSA_XS2 - X_XMM0, s3 = SSA_XS3 - X_XMM0;

  /* Extended hardware SIMD builtins (op >= 64: MIN..SELECT, MOVEMASK, SHUFFLE_BYTES, SWIZZLE, SHUFPS, HADD, HMIN, HMAX, DOT). */
  if ((int)op >= 64) {
    int sop = ((int)op & 0xff) - 64;
    uint8_t shuf_imm = (uint8_t)(((uint64_t)op >> 8) & 0xffu);
    unsigned ar = ra - X_XMM0, br = rb ? rb - X_XMM0 : 0, cr = rc ? rc - X_XMM0 : 0;
    if (sop == 11) { /* MOVEMASK: vector -> GPR u32 */
      if (ebytes == 1) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xd7), d, ar, false); /* pmovmskb */
      else if (ebytes == 4) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x50), d, ar, false); /* movmskps */
      else x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x50), d, ar, false); /* movmskpd */
      ssa_put(e, v, d);
      return;
    }
    if (sop == 15 || sop == 16 || sop == 17 || sop == 18) { /* HADD / HMIN / HMAX / DOT */
      unsigned wk = s1;
      if (sop == 18) { /* DOT: mul into wk first */
        if (ctx->avx2) {
          x86_vex_reg(ctx, 1, false, elem == DYN_TYPE_F64 ? 1u : 0u, false, wk, ar, 0x59, br);
        } else {
          x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), wk, ar, false);
          x86_reg_op(ctx, elem == DYN_TYPE_F64 ? 0x66 : -1, false, OP2(0x0f, 0x59), wk, br, false);
        }
      } else {
        x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), wk, ar, false);
      }
      if (elem == DYN_TYPE_F32) {
        unsigned dr = d - X_XMM0;
        uint8_t opc = (sop == 15 || sop == 18) ? 0x58 : sop == 16 ? 0x5d : 0x5f; /* add / min / max */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s2, wk, false); byte(ctx, 0xb1); /* pshufd [1,0,3,2] */
        x86_reg_op(ctx, -1, false, OP2(0x0f, opc), wk, s2, false); /* addps/minps/maxps */
        x86_reg_op(ctx, -1, false, OP2(0x0f, 0x12), s2, wk, false); /* movhlps */
        x86_reg_op(ctx, 0xf3, false, OP2(0x0f, opc), wk, s2, false); /* addss/minss/maxss */
        if (dr != wk) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, wk, false);
      } else if (elem == DYN_TYPE_F64) {
        unsigned dr = d - X_XMM0;
        uint8_t opc = (sop == 15 || sop == 18) ? 0x58 : sop == 16 ? 0x5d : 0x5f;
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s2, wk, false); byte(ctx, 0xee); /* pshufd [2,3,2,3] */
        x86_reg_op(ctx, 0xf2, false, OP2(0x0f, opc), wk, s2, false); /* addsd/minsd/maxsd */
        if (dr != wk) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, wk, false);
      } else { /* i32x4 / u32x4 -> GPR */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s2, wk, false); byte(ctx, 0xb1);
        if (sop == 15) {
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xfe), wk, s2, false); /* paddd */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s2, wk, false); byte(ctx, 0xee);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xfe), wk, s2, false); /* paddd */
        } else {
          uint8_t opc3 = vtype == DYN_TYPE_I32X4 ? (sop == 16 ? 0x39 : 0x3d) : (sop == 16 ? 0x3b : 0x3f);
          x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, opc3), wk, s2, false); /* pminsd/pmaxsd/pminud/pmaxud */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s2, wk, false); byte(ctx, 0xee);
          x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, opc3), wk, s2, false);
        }
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x7e), wk, d, false); /* movd d, wk */
        if (vtype == DYN_TYPE_I32X4)
          x86_reg_op(ctx, -1, true, OP1(0x63), d, d, false); /* movsxd rd, ed */
      }
      ssa_put(e, v, d);
      return;
    }
    unsigned dr = d - X_XMM0;
    if (sop == 12) { /* SHUFFLE_BYTES (PSHUFB) */
      if (ctx->avx2) {
        x86_vex_reg(ctx, 2, false, 1, false, dr, ar, 0x00, br); /* vpshufb */
      } else {
        unsigned wk = (dr == br && dr != ar) ? s3 : dr;
        if (wk != ar) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), wk, ar, false);
        x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, 0x00), wk, br, false); /* pshufb */
        if (wk != dr) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), dr, wk, false);
      }
      ssa_put(e, v, d);
      return;
    }
    if (sop == 13) { /* SWIZZLE (PSHUFD) */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), dr, ar, false); byte(ctx, shuf_imm);
      ssa_put(e, v, d);
      return;
    }
    if (sop == 21) { /* ROTL16_U32X4: swap 16-bit halves of each 32-bit lane */
      if (ctx->avx2) {
        x86_vex_reg(ctx, 1, false, 3, false, dr, 0, 0x70, ar); byte(ctx, 0xb1); /* vpshuflw dr, ar, 0xb1 */
        x86_vex_reg(ctx, 1, false, 2, false, dr, 0, 0x70, dr); byte(ctx, 0xb1); /* vpshufhw dr, dr, 0xb1 */
      } else {
        x86_reg_op(ctx, 0xf2, false, OP2(0x0f, 0x70), dr, ar, false); byte(ctx, 0xb1); /* pshuflw dr, ar, 0xb1 */
        x86_reg_op(ctx, 0xf3, false, OP2(0x0f, 0x70), dr, dr, false); byte(ctx, 0xb1); /* pshufhw dr, dr, 0xb1 */
      }
      ssa_put(e, v, d);
      return;
    }
    if (sop == 19 || sop == 20) { /* SHL_IMM / SHR_IMM (psll/psrl/psra {w,d,q} imm8) */
      uint8_t opc = ebytes == 2 ? 0x71 : ebytes == 4 ? 0x72 : 0x73;
      unsigned ext = sop == 19 ? 6u : (dyn_simd_is_signed(vtype) ? 4u : 2u);
      if (ctx->avx2) {
        x86_vex_reg(ctx, 1, false, 1, false, ext, dr, opc, ar); byte(ctx, shuf_imm);
      } else {
        if (dr != ar) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), dr, ar, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, opc), ext, dr, false); byte(ctx, shuf_imm);
      }
      ssa_put(e, v, d);
      return;
    }
    if (sop == 14) { /* SHUFPS (two-vector constant shuffle) */
      if (ctx->avx2) {
        x86_vex_reg(ctx, 1, false, 0, false, dr, ar, 0xc6, br); byte(ctx, shuf_imm);
      } else {
        unsigned wk = (dr == br && dr != ar) ? s3 : dr;
        if (wk != ar) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), wk, ar, false);
        x86_reg_op(ctx, -1, false, OP2(0x0f, 0xc6), wk, br, false); byte(ctx, shuf_imm);
        if (wk != dr) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, wk, false);
      }
      ssa_put(e, v, d);
      return;
    }
    if (sop == 3) { /* SQRT */
      x86_reg_op(ctx, elem == DYN_TYPE_F64 ? 0x66 : -1, false, OP2(0x0f, 0x51), dr, ar, false);
      ssa_put(e, v, d);
      return;
    }
    if (sop == 2) { /* ABS */
      if (elem == DYN_TYPE_F32) {
        x86_move_immediate(ctx, X_RAX, UINT32_C(0x7fffffff));
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), s2, X_RAX, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s2, s2, false); byte(ctx, 0x00);
        if (ctx->avx2) {
          x86_vex_reg(ctx, 1, false, 0, false, dr, ar, 0x54, s2); /* vandps */
        } else {
          if (dr != ar) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, ar, false);
          x86_reg_op(ctx, -1, false, OP2(0x0f, 0x54), dr, s2, false); /* andps */
        }
      } else if (elem == DYN_TYPE_F64) {
        x86_move_immediate(ctx, X_RAX, UINT64_C(0x7fffffffffffffff));
        x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), s2, X_RAX, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s2, s2, false); byte(ctx, 0x44);
        if (ctx->avx2) {
          x86_vex_reg(ctx, 1, false, 1, false, dr, ar, 0x54, s2); /* vandpd */
        } else {
          if (dr != ar) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, ar, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x54), dr, s2, false); /* andpd */
        }
      } else if (ctx->sse41) {
        uint8_t opc = ebytes == 4 ? 0x1e : ebytes == 2 ? 0x1d : 0x1c; /* pabsd/pabsw/pabsb */
        x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, opc), dr, ar, false);
      } else {
        if (ebytes == 4) {
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), s2, ar, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x72), 4, s2, false); byte(ctx, 31);
        } else if (ebytes == 2) {
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), s2, ar, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x71), 4, s2, false); byte(ctx, 15);
        } else {
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), s2, s2, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x64), s2, ar, false);
        }
        if (dr != ar) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), dr, ar, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), dr, s2, false);
        uint8_t subop = ebytes == 4 ? 0xfa : ebytes == 2 ? 0xf9 : 0xf8;
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, subop), dr, s2, false);
      }
      ssa_put(e, v, d);
      return;
    }
    if (sop == 9) { /* FMA: a * b + c (requires ctx->fma) */
      bool f64 = elem == DYN_TYPE_F64;
      if (dr == ar) {
        x86_vex_reg(ctx, 2, f64, 1, false, dr, br, 0xa8, cr); /* vfmadd213ps/pd dr, br, cr */
      } else if (dr == br) {
        x86_vex_reg(ctx, 2, f64, 1, false, dr, ar, 0xa8, cr); /* vfmadd213ps/pd dr, ar, cr */
      } else if (dr == cr) {
        x86_vex_reg(ctx, 2, f64, 1, false, dr, ar, 0xb8, br); /* vfmadd231ps/pd dr, ar, br */
      } else {
        x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, ar, false);
        x86_vex_reg(ctx, 2, f64, 1, false, dr, br, 0xa8, cr);
      }
      ssa_put(e, v, d);
      return;
    }
    if (sop == 10) { /* SELECT: (a & mask) | (b & ~mask) = ((a ^ b) & mask) ^ b; ra=mask, rb=a, rc=b */
      unsigned wk = (dr != ar && dr != cr) ? dr
                  : (s1 != ar && s1 != cr) ? s1
                  : (s2 != ar && s2 != cr) ? s2 : s3;
      if (ctx->avx2) {
        x86_vex_reg(ctx, 1, false, 1, false, wk, br, 0xef, cr); /* vpxor wk, br, cr */
        x86_vex_reg(ctx, 1, false, 1, false, wk, wk, 0xdb, ar); /* vpand wk, wk, ar */
        x86_vex_reg(ctx, 1, false, 1, false, dr, wk, 0xef, cr); /* vpxor dr, wk, cr */
      } else {
        if (wk != br) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), wk, br, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), wk, cr, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdb), wk, ar, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), wk, cr, false);
        if (wk != dr) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), dr, wk, false);
      }
      ssa_put(e, v, d);
      return;
    }
    if (sop == 0 || sop == 1) { /* MIN / MAX */
      if (ctx->avx2) {
        if (fl) {
          x86_vex_reg(ctx, 1, false, elem == DYN_TYPE_F64 ? 1u : 0u, false, dr, ar, sop == 0 ? 0x5d : 0x5f, br);
        } else if (vtype == DYN_TYPE_I16X8) {
          x86_vex_reg(ctx, 1, false, 1, false, dr, ar, sop == 0 ? 0xea : 0xee, br);
        } else if (vtype == DYN_TYPE_U8X16) {
          x86_vex_reg(ctx, 1, false, 1, false, dr, ar, sop == 0 ? 0xda : 0xde, br);
        } else if (vtype == DYN_TYPE_I32X4) {
          x86_vex_reg(ctx, 2, false, 1, false, dr, ar, sop == 0 ? 0x39 : 0x3d, br);
        } else { /* u32x4 */
          x86_vex_reg(ctx, 2, false, 1, false, dr, ar, sop == 0 ? 0x3b : 0x3f, br);
        }
        ssa_put(e, v, d);
        return;
      }
      if (fl || vtype == DYN_TYPE_I16X8 || vtype == DYN_TYPE_U8X16 || ctx->sse41) {
        unsigned wk = (dr == br && dr != ar) ? s3 : dr;
        if (wk != ar) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), wk, ar, false);
        if (fl) {
          x86_reg_op(ctx, elem == DYN_TYPE_F64 ? 0x66 : -1, false, OP2(0x0f, sop == 0 ? 0x5d : 0x5f), wk, br, false);
        } else if (vtype == DYN_TYPE_I16X8) {
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, sop == 0 ? 0xea : 0xee), wk, br, false);
        } else if (vtype == DYN_TYPE_U8X16) {
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, sop == 0 ? 0xda : 0xde), wk, br, false);
        } else if (vtype == DYN_TYPE_I32X4) {
          x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, sop == 0 ? 0x39 : 0x3d), wk, br, false);
        } else {
          x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, sop == 0 ? 0x3b : 0x3f), wk, br, false);
        }
        if (wk != dr) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, wk, false);
        ssa_put(e, v, d);
        return;
      }
      /* Pure SSE2 i32x4 / u32x4 min/max without clobbering live ar/br. */
      unsigned pick_t = sop == 0 ? br : ar, pick_f = sop == 0 ? ar : br;
      unsigned wk = (dr != ar && dr != br) ? dr
                  : (s1 != ar && s1 != br) ? s1
                  : (s2 != ar && s2 != br) ? s2 : pick_t;
      if (vtype == DYN_TYPE_I32X4) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), s3, ar, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x66), s3, br, false); /* s3 = (a > b) */
      } else { /* u32x4 */
        x86_move_immediate(ctx, X_RAX, UINT32_C(0x80000000));
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), s3, X_RAX, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s3, s3, false); byte(ctx, 0x00);
        if (wk != ar && wk != br) {
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), wk, ar, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), wk, s3, false); /* wk = a ^ bias */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), s3, br, false); /* s3 = b ^ bias */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x66), wk, s3, false); /* wk = (a_u > b_u) */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), s3, wk, false); /* s3 = mask */
        } else {
          /* Both ar (s1) and br (s2) are scratch-loaded spilled operands: bias, compare, blend, unbias. */
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), ar, s3, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), br, s3, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), s3, ar, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x66), s3, br, false);
          if (wk != pick_t) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), wk, pick_t, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), wk, pick_f, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdb), wk, s3, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), wk, pick_f, false);
          x86_move_immediate(ctx, X_RAX, UINT32_C(0x80000000));
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), s3, X_RAX, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), s3, s3, false); byte(ctx, 0x00);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), wk, s3, false);
          if (wk != dr) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), dr, wk, false);
          ssa_put(e, v, d);
          return;
        }
      }
      /* Blend: MAX picks a where s3 else b = ((a^b)&s3)^b; MIN picks b where s3 else a = ((b^a)&s3)^a. */
      if (wk != pick_t) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), wk, pick_t, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), wk, pick_f, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xdb), wk, s3, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), wk, pick_f, false);
      if (wk != dr) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), dr, wk, false);
      ssa_put(e, v, d);
      return;
    }
    /* EQ=4, LT=5, LE=6, GT=7, GE=8 on f32x4 or i32x4 */
    if (vtype == DYN_TYPE_F32X4) {
      unsigned lhs = (sop == 7 || sop == 8) ? br : ar;
      unsigned rhs = (sop == 7 || sop == 8) ? ar : br;
      uint8_t imm = sop == 4 ? 0x00 : (sop == 5 || sop == 7) ? 0x01 : 0x02;
      if (ctx->avx2) {
        x86_vex_reg(ctx, 1, false, 0, false, dr, lhs, 0xc2, rhs); byte(ctx, imm);
      } else {
        unsigned wk = (dr == rhs && dr != lhs) ? s3 : dr;
        if (wk != lhs) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), wk, lhs, false);
        x86_reg_op(ctx, -1, false, OP2(0x0f, 0xc2), wk, rhs, false); byte(ctx, imm);
        if (wk != dr) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), dr, wk, false);
      }
    } else if (vtype == DYN_TYPE_U8X16) {
      if (ctx->avx2) {
        x86_vex_reg(ctx, 1, false, 1, false, dr, ar, 0x74, br); /* vpcmpeqb */
      } else {
        unsigned wk = (dr == br && dr != ar) ? s3 : dr;
        if (wk != ar) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), wk, ar, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x74), wk, br, false); /* pcmpeqb */
        if (wk != dr) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), dr, wk, false);
      }
    } else { /* i32x4 */
      bool invert = (sop == 6 || sop == 8);
      unsigned lhs = (sop == 5 || sop == 8) ? br : ar;
      unsigned rhs = (sop == 5 || sop == 8) ? ar : br;
      uint8_t opc = sop == 4 ? 0x76 : 0x66; /* pcmpeqd / pcmpgtd */
      if (ctx->avx2) {
        x86_vex_reg(ctx, 1, false, 1, false, dr, lhs, opc, rhs);
        if (invert) {
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x74), s3, s3, false);
          x86_vex_reg(ctx, 1, false, 1, false, dr, dr, 0xef, s3);
        }
      } else {
        unsigned wk = (dr == rhs && dr != lhs) ? s3 : dr;
        if (wk != lhs) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), wk, lhs, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, opc), wk, rhs, false);
        if (invert) {
          unsigned ones = (wk == s3) ? s1 : s3; /* if wk==s3, dr==rhs!=lhs so either dr or s3 safe; wait: use dr after move! */
          (void)ones;
          if (wk != dr) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), dr, wk, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x74), s3, s3, false);
          x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), dr, s3, false);
          wk = dr;
        }
        if (wk != dr) x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6f), dr, wk, false);
      }
    }
    ssa_put(e, v, d);
    return;
  }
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
  if (ctx->avx2 && (fl || op == DYN_OP_ADD || op == DYN_OP_SUB ||
                    op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR ||
                    (op == DYN_OP_MUL && (ebytes == 2 || ebytes == 4)))) {
    /* 3-address VEX128 avoids register copy moves when d != ra or d == rb. */
    unsigned dr = d - X_XMM0, ar = ra - X_XMM0, br = rb - X_XMM0;
    if (fl) {
      unsigned pp = elem == DYN_TYPE_F64 ? 1u : 0u;
      uint8_t opc = op == DYN_OP_ADD ? 0x58 : op == DYN_OP_SUB ? 0x5c : op == DYN_OP_MUL ? 0x59 : 0x5e;
      x86_vex_reg(ctx, 1, false, pp, false, dr, ar, opc, br);
    } else if (op == DYN_OP_ADD || op == DYN_OP_SUB) {
      uint8_t opc = op == DYN_OP_ADD
                        ? (ebytes == 1 ? 0xfc : ebytes == 2 ? 0xfd : ebytes == 4 ? 0xfe : 0xd4)
                        : (ebytes == 1 ? 0xf8 : ebytes == 2 ? 0xf9 : ebytes == 4 ? 0xfa : 0xfb);
      x86_vex_reg(ctx, 1, false, 1, false, dr, ar, opc, br);
    } else if (op == DYN_OP_BIT_AND || op == DYN_OP_BIT_OR || op == DYN_OP_BIT_XOR) {
      uint8_t opc = op == DYN_OP_BIT_AND ? 0xdb : op == DYN_OP_BIT_OR ? 0xeb : 0xef;
      x86_vex_reg(ctx, 1, false, 1, false, dr, ar, opc, br);
    } else if (ebytes == 2) {
      x86_vex_reg(ctx, 1, false, 1, false, dr, ar, 0xd5, br); /* vpmullw */
    } else {
      x86_vex_reg(ctx, 2, false, 1, false, dr, ar, 0x40, br); /* vpmulld */
    }
    ssa_put(e, v, d);
    return;
  }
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

void ssa_simd_emit_x64(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  DynType vtype = (DynType)ssa_aux(e->s, v);
  DynOperator op = (DynOperator)ssa_aux2(e->s, v);
  unsigned n = v->c >= 0 ? 3u : 2u;
  SsaMove moves[3] = {ssa_source(e, v->a), ssa_source(e, v->b),
                      v->c >= 0 ? ssa_source(e, v->c) : (SsaMove){0}};
  unsigned regs[3] = {X_R10, X_R11, X_RCX};
  for (unsigned i = 0; i < n; ++i) {
    moves[i].dst_kind = L_REG; moves[i].dst = regs[i]; moves[i].cls = SC_INT;
  }
  ssa_parallel(e, moves, n);
  ssa_simd_x64_half(ctx, vtype, op, 0);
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

void ssa_simd_cmp_x64(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  DynType vtype = (DynType)ssa_aux(e->s, v);
  DynOperator op = (DynOperator)ssa_aux2(e->s, v);
  SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
  moves[0].dst_kind = L_REG; moves[0].dst = X_R10; moves[0].cls = SC_INT;
  moves[1].dst_kind = L_REG; moves[1].dst = X_R11; moves[1].cls = SC_INT;
  ssa_parallel(e, moves, 2);
  DynType elem = dyn_simd_elem(vtype);
  uint32_t expected = elem == DYN_TYPE_F32 ? 0x0fu : elem == DYN_TYPE_F64 ? 0x03u : 0xffffu;
  ssa_simd_cmp_half_x64(ctx, vtype, 0, X_RAX);
  /* cmp eax, expected; set{e,ne} al; movzx eax, al */
  CODE(0x3d); word(ctx, expected);
  unsigned d = ssa_target(e, v);
  x86_reg_op(ctx, -1, false, OP2(0x0f, op == DYN_OP_NE ? 0x95 : 0x94), 0, d, true);
  x86_reg_op(ctx, -1, false, OP2(0x0f, 0xb6), d, d, true);
  ssa_put(e, v, d);
}
