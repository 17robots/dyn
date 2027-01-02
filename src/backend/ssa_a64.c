#include "ssa_internal.h"

/* AArch64 emission for SSA code generation (included by ssa.inc).

   Register ids follow ssa.inc: 0-31 are x0-x31 and X_XMM0 + n is vn. The
   emitter's scratch registers are x14-x17 and v29/v30/v31; the allocator never
   assigns them. Frame memory and spill slots sit below x29. */


static bool a64s_floating(unsigned reg) { return reg >= X_XMM0; }
static unsigned a64s_v(unsigned reg) { return reg - X_XMM0; }
void a64s_mov(BackendContext *ctx, unsigned to, unsigned from) {
  if (to == from) return;
  if (a64s_floating(to) && a64s_floating(from)) a64_word(ctx, 0x1e604000u | a64s_v(from) << 5 | a64s_v(to)); /* fmov d, d */
  else if (a64s_floating(to)) a64_word(ctx, 0x9e670000u | from << 5 | a64s_v(to));                           /* fmov d, x */
  else if (a64s_floating(from)) a64_word(ctx, 0x9e660000u | a64s_v(from) << 5 | to);                         /* fmov x, d */
  else a64_word(ctx, 0xaa0003e0u | from << 16 | to);                                                         /* mov x, x */
}
static void a64s_mov_v128(BackendContext *ctx, unsigned to, unsigned from) {
  if (to == from) return;
  unsigned vd = a64s_v(to), vs = a64s_v(from);
  a64_word(ctx, 0x4ea01c00u | vs << 16 | vs << 5 | vd); /* orr vd.16b, vs.16b, vs.16b */
}
static void a64s_zero_v128(BackendContext *ctx, unsigned reg) {
  unsigned vr = a64s_v(reg);
  a64_word(ctx, 0x6e201c00u | vr << 16 | vr << 5 | vr); /* eor vr.16b, vr.16b, vr.16b */
}
void a64s_immediate(BackendContext *ctx, unsigned reg, uint64_t n) {
  if (a64s_floating(reg)) {
    if (!n) { a64_word(ctx, 0x9e6703e0u | a64s_v(reg)); return; } /* fmov d, xzr */
    a64_immediate(ctx, A_S2, n);
    a64s_mov(ctx, reg, A_S2);
    return;
  }
  if (!n) { a64_word(ctx, 0xd2800000u | reg); return; }
  if (~n <= 0xffff) { a64_word(ctx, 0x92800000u | (uint32_t)(~n & 0xffff) << 5 | reg); return; } /* movn */
  a64_immediate(ctx, reg, n);
}
/* rd <- rn + immediate, any 64-bit value; rd may equal rn. */
void a64s_add_immediate(BackendContext *ctx, unsigned rd, unsigned rn, int64_t n) {
  if (n >= 0 && n < 4096) { if (n || rd != rn) a64_word(ctx, 0x91000000u | (uint32_t)n << 10 | rn << 5 | rd); return; }
  if (n < 0 && -n < 4096) { a64_word(ctx, 0xd1000000u | (uint32_t)(-n) << 10 | rn << 5 | rd); return; }
  if (n >= 0 && n < (1 << 24) && !(n & 0xfff)) { a64_word(ctx, 0x91400000u | (uint32_t)(n >> 12) << 10 | rn << 5 | rd); return; }
  unsigned temp = rd == rn ? A_S4 : rd;
  a64s_immediate(ctx, temp, (uint64_t)n);
  a64_word(ctx, 0x8b000000u | temp << 16 | rn << 5 | rd);
}
/* Load or store through base + index * scale + disp. `opcode` is the
   unsigned-offset form of the instruction and `log` the access size log2. */
static void a64s_access(BackendContext *ctx, uint32_t opcode, unsigned log, unsigned rt, SsaMemory m) {
  unsigned base = (unsigned)m.base;
  int64_t disp = m.disp;
  if (m.index >= 0) {
    unsigned shift = m.scale == 16 ? 4 : m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
    if (!disp && (shift == 0 || shift == log)) {
      a64_word(ctx, (opcode & ~0x01000000u) | 0x00206800u | (uint32_t)m.index << 16 | (shift ? 1u : 0u) << 12 | base << 5 | rt);
      return;
    }
    bool direct = disp >= -256 && disp < 256;
    direct = direct || (disp >= 0 && !(disp & ((1 << log) - 1)) && (disp >> log) < 4096);
    if (!direct) {
      /* Fold the displacement first: adding it after the index would need
         a second scratch register, and A_S4 may hold the stored value. */
      a64s_add_immediate(ctx, A_S3, base, disp);
      a64_word(ctx, 0x8b000000u | shift << 10 | (uint32_t)m.index << 16 | A_S3 << 5 | A_S3);
      a64_word(ctx, opcode | A_S3 << 5 | rt);
      return;
    }
    a64_word(ctx, 0x8b000000u | shift << 10 | (uint32_t)m.index << 16 | base << 5 | A_S3); /* add x15, base, index, lsl */
    base = A_S3;
  }
  if (disp >= 0 && !(disp & ((1 << log) - 1)) && (disp >> log) < 4096) {
    a64_word(ctx, opcode | (uint32_t)(disp >> log) << 10 | base << 5 | rt);
    return;
  }
  if (disp >= -256 && disp < 256) {
    a64_word(ctx, (opcode & ~0x01000000u) | ((uint32_t)disp & 0x1ff) << 12 | base << 5 | rt);
    return;
  }
  a64s_add_immediate(ctx, A_S3, base, disp);
  a64_word(ctx, opcode | A_S3 << 5 | rt);
}
/* Unsigned-offset opcodes by access: bits, signed, floating; store or load. */
static uint32_t a64s_memory_opcode(unsigned bits, bool sign, bool floating, bool store, unsigned *log) {
  *log = bits == 8 ? 0 : bits == 16 ? 1 : bits == 32 ? 2 : bits == 128 ? 4 : 3;
  if (floating) {
    if (bits == 128) return store ? 0x3d800000u : 0x3dc00000u;
    return bits == 32 ? (store ? 0xbd000000u : 0xbd400000u) : (store ? 0xfd000000u : 0xfd400000u);
  }
  if (store) return bits == 8 ? 0x39000000u : bits == 16 ? 0x79000000u : bits == 32 ? 0xb9000000u : 0xf9000000u;
  if (sign && bits < 64) return bits == 8 ? 0x39800000u : bits == 16 ? 0x79800000u : 0xb9800000u;
  return bits == 8 ? 0x39400000u : bits == 16 ? 0x79400000u : bits == 32 ? 0xb9400000u : 0xf9400000u;
}
void a64s_memory(BackendContext *ctx, unsigned bits, bool sign, bool floating, bool store, unsigned rt, SsaMemory m) {
  unsigned log;
  uint32_t opcode = a64s_memory_opcode(bits, sign, floating, store, &log);
  a64s_access(ctx, opcode, log, rt, m);
}
static SsaMemory a64s_slot(SsaEmit *e, const SsaValue *v) {
  uint32_t extra = ssa_class_slots(v->cls) - 1;
  return (SsaMemory){A64_FP, -1, 1, (int32_t)(e->spill_base - 8 * ((uint32_t)ssa_vslot(e->s, v) + extra))};
}
static void a64s_slot_access_cls(BackendContext *ctx, bool store, unsigned reg, SsaMemory m, uint8_t cls) {
  unsigned log;
  unsigned bits = cls == SC_V128 ? 128 : 64;
  uint32_t opcode = a64s_memory_opcode(bits, false, a64s_floating(reg), store, &log);
  a64s_access(ctx, opcode, log, a64s_floating(reg) ? a64s_v(reg) : reg, m);
}
void a64s_slot_access(BackendContext *ctx, bool store, unsigned reg, SsaMemory m) {
  a64s_slot_access_cls(ctx, store, reg, m, SC_INT);
}
unsigned a64s_get(SsaEmit *e, int32_t id, unsigned scratch) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  SsaValue *v = &s->values[id];
  bool floating = ssa_float_class(v->cls);
  if (floating && !a64s_floating(scratch)) scratch = X_XMM0 + A_F1;
  if (v->op == SO_CONST && !ssa_located(e->s, v)) {
    if (v->cls == SC_V128 && !ssa_aux(s, v)) a64s_zero_v128(ctx, scratch);
    else a64s_immediate(ctx, scratch, (uint64_t)ssa_aux(s, v));
    return scratch;
  }
  if (v->op == SO_FRAME) { a64s_add_immediate(ctx, scratch, A64_FP, (int32_t)ssa_aux(s, v)); return scratch; }
  int32_t fl_off = 0;
  if (ssa_remat_frame_lea(s, v, &fl_off)) { a64s_add_immediate(ctx, scratch, A64_FP, fl_off); return scratch; }
  int vreg = ssa_reg(e->s, (uint32_t)id);
  if (vreg >= 0) return (unsigned)vreg;
  if (ssa_slot(e->s, (uint32_t)id) < 0) { ctx->text.failed = true; return scratch; }
  a64s_slot_access_cls(ctx, false, scratch, a64s_slot(e, v), v->cls);
  return scratch;
}
static unsigned a64s_target(SsaEmit *e, const SsaValue *v) {
  int vreg = ssa_vreg(e->s, v);
  if (vreg >= 0) return (unsigned)vreg;
  return ssa_float_class(v->cls) ? X_XMM0 + A_F1 : A_S1;
}
static void a64s_put(SsaEmit *e, const SsaValue *v, unsigned reg) {
  int vreg = ssa_vreg(e->s, v);
  if (vreg >= 0) {
    if (v->cls == SC_V128) a64s_mov_v128(e->ctx, (unsigned)vreg, reg);
    else a64s_mov(e->ctx, (unsigned)vreg, reg);
    return;
  }
  if (ssa_vslot(e->s, v) >= 0) a64s_slot_access_cls(e->ctx, true, reg, a64s_slot(e, v), v->cls);
}
void a64s_transfer(SsaEmit *e, uint8_t dst_kind, int64_t dst, uint8_t src_kind, int64_t src, uint8_t cls) {
  BackendContext *ctx = e->ctx;
  bool fl = ssa_float_class(cls);
  unsigned reg = dst_kind == L_REG ? (unsigned)dst : fl ? X_XMM0 + A_F2 : A_S2;
  if (src_kind == L_REG) {
    if (dst_kind == L_REG) {
      if (cls == SC_V128) a64s_mov_v128(ctx, reg, (unsigned)src);
      else a64s_mov(ctx, reg, (unsigned)src);
      return;
    }
    reg = (unsigned)src;
  } else if (src_kind == L_CONST) {
    if (cls == SC_V128 && !src) a64s_zero_v128(ctx, reg);
    else a64s_immediate(ctx, reg, (uint64_t)src);
  }
  else if (src_kind == L_FRAME) a64s_add_immediate(ctx, reg, A64_FP, src);
  else a64s_slot_access_cls(ctx, false, reg, (SsaMemory){src_kind == L_SLOT ? A64_FP : A64_SP, -1, 1, (int32_t)src}, cls);
  if (dst_kind == L_REG) return;
  a64s_slot_access_cls(ctx, true, reg, (SsaMemory){dst_kind == L_SLOT ? A64_FP : A64_SP, -1, 1, (int32_t)dst}, cls);
}
/* Conditional branch on an AArch64 condition code, inverted over `b` like
   a64_branch so the range stays +-128 MiB. Returns the patch slot. */
static size_t a64s_branch(BackendContext *ctx, unsigned code) {
  a64_word(ctx, 0x54000040u | (code ^ 1));
  size_t at = ctx->text.n;
  a64_word(ctx, 0x14000000u);
  return at;
}
static void a64s_fail(SsaEmit *e, unsigned code, unsigned kind) {
  size_t at = a64s_branch(e->ctx, code);
  e->stub_uses = ssa_grow(e->s, e->stub_uses, &e->stub_use_capacity, e->stub_use_count + 1, sizeof(*e->stub_uses));
  if (!e->s->failed) { e->stub_uses[e->stub_use_count].at = at; e->stub_uses[e->stub_use_count].origin = e->check_origin; e->stub_uses[e->stub_use_count].pos = e->check_pos;
    e->stub_uses[e->stub_use_count].values = e->check_values;
    e->stub_uses[e->stub_use_count].index = e->check_index; e->stub_uses[e->stub_use_count].limit = e->check_limit;
    e->stub_uses[e->stub_use_count++].kind = kind; }
}
Cond a64s_compare(SsaEmit *e, int32_t a, int32_t b, Cond cond, bool w32) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  uint64_t c;
  if (ssa_is_const(s, a, &c) && !ssa_is_const(s, b, &c)) { int32_t t = a; a = b; b = t; cond = ssa_swap(cond); }
  if ((cond == CC_E || cond == CC_NE) && ssa_is_const(s, b, &c) && !c &&
      a >= 0 && s->values[a].op == SO_AND && s->values[a].fused) {
    SsaValue *m = &s->values[a];
    uint64_t mask = 0;
    int32_t mx = ssa_is_const(s, m->b, &mask) ? m->a : (ssa_is_const(s, m->a, &mask), m->b);
    unsigned bit = (unsigned)__builtin_ctzll(mask);
    unsigned rx = a64s_get(e, mx, A_S1);
    unsigned immr = (64u - bit) & 63u;
    a64_word(ctx, 0xf240001fu | (immr << 16) | (rx << 5)); /* tst x, #(1<<bit) */
    return cond;
  }
  unsigned ra = a64s_get(e, a, A_S1);
  uint32_t wmask = w32 ? ~0x80000000u : ~0u;
  if (ssa_is_const(s, b, &c) && c < 4096) { a64_word(ctx, (0xf100001fu & wmask) | (uint32_t)c << 10 | ra << 5); return cond; }
  if (ssa_is_const(s, b, &c)) {
    uint64_t neg = w32 ? (uint64_t)(0u - (uint32_t)c) : (0 - c);
    if ((!w32 || c <= UINT32_MAX) && neg < 4096) {
      a64_word(ctx, (0xb100001fu & wmask) | (uint32_t)neg << 10 | ra << 5);
      return cond;
    }
  }
  unsigned rb = a64s_get(e, b, A_S2);
  a64_word(ctx, (0xeb00001fu & wmask) | rb << 16 | ra << 5);
  return cond;
}
/* d = a op b for three-register integer instructions. */
/* A w32 value (ssa_narrow32) uses the W form: bit 31 clear, and the upper
   half of the destination becomes zero. */
static void a64s_binary(SsaEmit *e, SsaValue *v, uint32_t opcode) {
  unsigned d = a64s_target(e, v), ra = a64s_get(e, v->a, A_S1), rb = a64s_get(e, v->b, A_S2);
  if (v->w32) opcode &= ~0x80000000u;
  a64_word(e->ctx, opcode | rb << 16 | ra << 5 | d);
  a64s_put(e, v, d);
}
static void a64s_float_binary(SsaEmit *e, SsaValue *v, uint32_t opcode) {
  unsigned d = a64s_target(e, v), ra = a64s_get(e, v->a, X_XMM0 + A_F1), rb = a64s_get(e, v->b, X_XMM0 + A_F2);
  if (v->cls == SC_F32) opcode &= ~0x00400000u;
  a64_word(e->ctx, opcode | a64s_v(rb) << 16 | a64s_v(ra) << 5 | a64s_v(d));
  a64s_put(e, v, d);
}
static void a64s_extend(BackendContext *ctx, unsigned d, unsigned n, unsigned bits, bool sign) {
  if (bits >= 64) { a64s_mov(ctx, d, n); return; }
  if (bits == 1) { a64_word(ctx, 0xd3400000u | n << 5 | d); return; } /* ubfx d, n, #0, #1 */
  uint32_t imms = bits - 1;
  a64_word(ctx, (sign ? 0x93400000u : 0xd3400000u) | imms << 10 | n << 5 | d);
}
static void a64s_cset(BackendContext *ctx, unsigned d, unsigned code) {
  a64_word(ctx, 0x9a9f07e0u | (code ^ 1) << 12 | d);
}
static void a64s_copy_words(BackendContext *ctx, uint32_t size, bool backward) {
  uint32_t at = backward ? size : 0, remaining = size;
  while (remaining) {
    unsigned width = remaining >= 8 ? 8 : remaining >= 4 ? 4 : remaining >= 2 ? 2 : 1;
    if (backward) at -= width;
    a64s_memory(ctx, width * 8, false, false, false, A_S4, (SsaMemory){A_S2, -1, 1, (int32_t)at});
    a64s_memory(ctx, width * 8, false, false, true, A_S4, (SsaMemory){A_S1, -1, 1, (int32_t)at});
    if (!backward) at += width;
    remaining -= width;
  }
}
/* memmove of aux bytes: destination in x16, source in x17. Large copies loop
   over eight-byte words, then bytes. */
static void a64s_copy_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  uint32_t size = (uint32_t)ssa_aux(e->s, v);
  if (!size) return;
  unsigned rd = a64s_get(e, v->a, A_S1), rs = a64s_get(e, v->b, A_S2);
  if (rs == A_S1) { a64s_mov(ctx, A_S4, rs); rs = A_S4; }
  a64s_mov(ctx, A_S1, rd);
  a64s_mov(ctx, A_S2, rs);
  if (size <= 64) {
    if (ssa_aux2(e->s, v)) { a64s_copy_words(ctx, size, false); return; }
    a64_word(ctx, 0xeb11021fu); /* cmp x16, x17 */
    size_t forward = a64s_branch(ctx, 9); /* ls */
    a64s_copy_words(ctx, size, true);
    size_t done = isa_branch(ctx, -1);
    isa_patch(ctx, forward, ctx->text.n);
    a64s_copy_words(ctx, size, false);
    isa_patch(ctx, done, ctx->text.n);
    return;
  }
  uint32_t words = size / 8, tail = size % 8;
  size_t done = 0;
  if (!ssa_aux2(e->s, v)) {
    /* Forward when the destination is not above the source. */
    a64_word(ctx, 0xeb11021fu);
    size_t forward = a64s_branch(ctx, 9);
    /* Backward: tail bytes first, then words from the end. */
    for (uint32_t i = tail; i > 0; --i) {
      a64s_memory(ctx, 8, false, false, false, A_S4, (SsaMemory){A_S2, -1, 1, (int32_t)(words * 8 + i - 1)});
      a64s_memory(ctx, 8, false, false, true, A_S4, (SsaMemory){A_S1, -1, 1, (int32_t)(words * 8 + i - 1)});
    }
    a64s_immediate(ctx, A_S3, words);
    size_t back = ctx->text.n;
    a64_word(ctx, 0xd10005efu);                    /* sub x15, x15, #1 */
    a64_word(ctx, 0xf86f7a2eu);                    /* ldr x14, [x17, x15, lsl #3] */
    a64_word(ctx, 0xf82f7a0eu);                    /* str x14, [x16, x15, lsl #3] */
    a64_word(ctx, 0xb5000000u | (uint32_t)(((int64_t)back - (int64_t)ctx->text.n) / 4 & 0x7ffff) << 5 | A_S3); /* cbnz x15, back */
    done = isa_branch(ctx, -1);
    isa_patch(ctx, forward, ctx->text.n);
  }
  a64s_immediate(ctx, A_S3, 0);
  size_t loop = ctx->text.n;
  a64_word(ctx, 0xf86f7a2eu);
  a64_word(ctx, 0xf82f7a0eu);
  a64_word(ctx, 0x910005efu);                    /* add x15, x15, #1 */
  a64s_immediate(ctx, A_S4, words);
  a64_word(ctx, 0xeb0e01ffu);                    /* cmp x15, x14 */
  a64_word(ctx, 0x54000003u | (uint32_t)(((int64_t)loop - (int64_t)ctx->text.n) / 4 & 0x7ffff) << 5); /* b.lo loop */
  for (uint32_t i = 0; i < tail; ++i) {
    a64s_memory(ctx, 8, false, false, false, A_S4, (SsaMemory){A_S2, -1, 1, (int32_t)(words * 8 + i)});
    a64s_memory(ctx, 8, false, false, true, A_S4, (SsaMemory){A_S1, -1, 1, (int32_t)(words * 8 + i)});
  }
  if (!ssa_aux2(e->s, v)) isa_patch(ctx, done, ctx->text.n);
}
static void a64s_zero_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  uint32_t size = (uint32_t)ssa_aux(e->s, v);
  if (!size) return;
  a64s_mov(ctx, A_S1, a64s_get(e, v->a, A_S1));
  uint32_t at = 0;
  if (size >= 64 && !ctx->no_float) {
    a64s_zero_v128(ctx, X_XMM0 + A_F2);
    uint32_t iters = size / 64, rem = size % 64;
    if (iters == 1) {
      a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2); /* stp q30, q30, [x16], #32 */
      a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2);
    } else {
      a64s_immediate(ctx, A_S2, iters);
      size_t loop = ctx->text.n;
      a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2);
      a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2);
      a64_word(ctx, 0xf1000400u | (A_S2 << 5) | A_S2); /* subs x17, x17, #1 */
      a64_word(ctx, 0x54000001u | (uint32_t)(((int64_t)loop - (int64_t)ctx->text.n) / 4 & 0x7ffff) << 5); /* b.ne */
    }
    if (rem >= 32) { a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2); rem -= 32; }
    if (rem >= 16) { a64_word(ctx, 0x3c810400u | (A_S1 << 5) | A_F2); rem -= 16; } /* str q30, [x16], #16 */
    if (rem >= 8) { a64_word(ctx, 0xf8008400u | (A_S1 << 5) | A_ZR); rem -= 8; }   /* str xzr, [x16], #8 */
    if (rem >= 4) { a64_word(ctx, 0xb8004400u | (A_S1 << 5) | A_ZR); rem -= 4; }   /* str wzr, [x16], #4 */
    if (rem >= 2) { a64_word(ctx, 0x78002400u | (A_S1 << 5) | A_ZR); rem -= 2; }   /* strh wzr, [x16], #2 */
    if (rem >= 1) { a64_word(ctx, 0x39000000u | (A_S1 << 5) | A_ZR); }             /* strb wzr, [x16] */
    return;
  }
  if (size > 64) {
    uint32_t words = size / 8;
    a64s_immediate(ctx, A_S3, words);
    size_t loop = ctx->text.n;
    a64_word(ctx, 0xd10005efu);                  /* sub x15, x15, #1 */
    a64_word(ctx, 0xf82f7a1fu);                  /* str xzr, [x16, x15, lsl #3] */
    a64_word(ctx, 0xb5000000u | (uint32_t)(((int64_t)loop - (int64_t)ctx->text.n) / 4 & 0x7ffff) << 5 | A_S3);
    at = words * 8;
  }
  while (at < size) {
    unsigned width = size - at >= 8 ? 8 : size - at >= 4 ? 4 : size - at >= 2 ? 2 : 1;
    a64s_memory(ctx, width * 8, false, false, true, A_ZR, (SsaMemory){A_S1, -1, 1, (int32_t)at});
    at += width;
  }
}
static void a64s_fill_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  unsigned fill_byte = (unsigned)(ssa_aux2(e->s, v) & 0xff);
  unsigned scalar = fill_byte ? A_S4 : A_ZR;
  if (v->b >= 0) {
    unsigned rd = a64s_get(e, v->a, A_S1);
    unsigned rc = a64s_get(e, v->b, A_S2);
    if (rc == A_S1) { a64s_mov(ctx, A_S4, rc); rc = A_S4; }
    a64s_mov(ctx, A_S1, rd);
    a64s_mov(ctx, A_S2, rc);
    if (fill_byte) a64s_immediate(ctx, A_S4, UINT64_C(0x0101010101010101) * fill_byte);
    if (!ctx->no_float) {
      if (!fill_byte) a64s_zero_v128(ctx, X_XMM0 + A_F2);
      else {
        a64_word(ctx, 0x9e670000u | (A_S4 << 5) | A_F2); /* fmov d30, x14 */
        a64_word(ctx, 0x4e080400u | (A_F2 << 5) | A_F2); /* dup v30.2d, v30.d[0] */
      }
      a64_word(ctx, 0xf101001fu | (A_S2 << 5)); /* cmp x17, #64 */
      size_t tail = ctx->text.n; a64_word(ctx, 0);
      size_t loop = ctx->text.n;
      a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2); /* stp q30, q30, [x16], #32 */
      a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2);
      a64_word(ctx, 0xd1010000u | (A_S2 << 5) | A_S2); /* sub x17, x17, #64 */
      a64_word(ctx, 0xf101001fu | (A_S2 << 5));         /* cmp x17, #64 */
      a64_word(ctx, 0x54000002u | (uint32_t)(((int64_t)loop - (int64_t)ctx->text.n) / 4 & 0x7ffff) << 5); /* b.hs */
      patch_word(ctx, tail, 0x54000003u | (uint32_t)(((int64_t)ctx->text.n - (int64_t)tail) / 4 & 0x7ffff) << 5); /* b.lo */
      a64_word(ctx, 0x36000000u | (5u << 19) | (2u << 5) | A_S2); /* tbz w17, #5, +8 */
      a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2);
      a64_word(ctx, 0x36000000u | (4u << 19) | (2u << 5) | A_S2); /* tbz w17, #4, +8 */
      a64_word(ctx, 0x3c810400u | (A_S1 << 5) | A_F2);            /* str q30, [x16], #16 */
    } else {
      a64_word(ctx, 0xf101001fu | (A_S2 << 5)); /* cmp x17, #64 */
      size_t tail = ctx->text.n; a64_word(ctx, 0);
      size_t loop = ctx->text.n;
      for (unsigned k = 0; k < 4; ++k)
        a64_word(ctx, 0xa8800000u | (2u << 15) | (scalar << 10) | (A_S1 << 5) | scalar); /* stp x, x, [x16], #16 */
      a64_word(ctx, 0xd1010000u | (A_S2 << 5) | A_S2);
      a64_word(ctx, 0xf101001fu | (A_S2 << 5));
      a64_word(ctx, 0x54000002u | (uint32_t)(((int64_t)loop - (int64_t)ctx->text.n) / 4 & 0x7ffff) << 5);
      patch_word(ctx, tail, 0x54000003u | (uint32_t)(((int64_t)ctx->text.n - (int64_t)tail) / 4 & 0x7ffff) << 5);
      a64_word(ctx, 0x36000000u | (5u << 19) | (3u << 5) | A_S2); /* tbz w17, #5, +12 */
      a64_word(ctx, 0xa8800000u | (2u << 15) | (scalar << 10) | (A_S1 << 5) | scalar);
      a64_word(ctx, 0xa8800000u | (2u << 15) | (scalar << 10) | (A_S1 << 5) | scalar);
      a64_word(ctx, 0x36000000u | (4u << 19) | (2u << 5) | A_S2); /* tbz w17, #4, +8 */
      a64_word(ctx, 0xa8800000u | (2u << 15) | (scalar << 10) | (A_S1 << 5) | scalar);
    }
    a64_word(ctx, 0x36000000u | (3u << 19) | (2u << 5) | A_S2); /* tbz w17, #3, +8 */
    a64_word(ctx, 0xf8008400u | (A_S1 << 5) | scalar);          /* str x, [x16], #8 */
    a64_word(ctx, 0x36000000u | (2u << 19) | (2u << 5) | A_S2); /* tbz w17, #2, +8 */
    a64_word(ctx, 0xb8004400u | (A_S1 << 5) | scalar);          /* str w, [x16], #4 */
    a64_word(ctx, 0x36000000u | (1u << 19) | (2u << 5) | A_S2); /* tbz w17, #1, +8 */
    a64_word(ctx, 0x78002400u | (A_S1 << 5) | scalar);          /* strh w, [x16], #2 */
    a64_word(ctx, 0x36000000u | (0u << 19) | (2u << 5) | A_S2); /* tbz w17, #0, +8 */
    a64_word(ctx, 0x39000000u | (A_S1 << 5) | scalar);          /* strb w, [x16] */
    return;
  }
  uint32_t size = (uint32_t)ssa_aux(e->s, v);
  if (!size) return;
  a64s_mov(ctx, A_S1, a64s_get(e, v->a, A_S1));
  if (fill_byte) a64s_immediate(ctx, A_S4, UINT64_C(0x0101010101010101) * fill_byte);
  uint32_t rem = size;
  if (!ctx->no_float && size >= 16) {
    if (!fill_byte) a64s_zero_v128(ctx, X_XMM0 + A_F2);
    else {
      a64_word(ctx, 0x9e670000u | (A_S4 << 5) | A_F2);
      a64_word(ctx, 0x4e080400u | (A_F2 << 5) | A_F2);
    }
    if (size >= 64) {
      uint32_t iters = size / 64;
      rem = size % 64;
      if (iters == 1) {
        a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2);
        a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2);
      } else {
        a64s_immediate(ctx, A_S2, iters);
        size_t loop = ctx->text.n;
        a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2);
        a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2);
        a64_word(ctx, 0xf1000400u | (A_S2 << 5) | A_S2);
        a64_word(ctx, 0x54000001u | (uint32_t)(((int64_t)loop - (int64_t)ctx->text.n) / 4 & 0x7ffff) << 5);
      }
    }
    if (rem >= 32) { a64_word(ctx, 0xac800000u | (2u << 15) | (A_F2 << 10) | (A_S1 << 5) | A_F2); rem -= 32; }
    if (rem >= 16) { a64_word(ctx, 0x3c810400u | (A_S1 << 5) | A_F2); rem -= 16; }
  } else if (size >= 64) {
    uint32_t iters = size / 64;
    rem = size % 64;
    a64s_immediate(ctx, A_S2, iters);
    size_t loop = ctx->text.n;
    for (unsigned k = 0; k < 4; ++k)
      a64_word(ctx, 0xa8800000u | (2u << 15) | (scalar << 10) | (A_S1 << 5) | scalar);
    a64_word(ctx, 0xf1000400u | (A_S2 << 5) | A_S2);
    a64_word(ctx, 0x54000001u | (uint32_t)(((int64_t)loop - (int64_t)ctx->text.n) / 4 & 0x7ffff) << 5);
    while (rem >= 16) { a64_word(ctx, 0xa8800000u | (2u << 15) | (scalar << 10) | (A_S1 << 5) | scalar); rem -= 16; }
  }
  if (rem >= 8) { a64_word(ctx, 0xf8008400u | (A_S1 << 5) | scalar); rem -= 8; }
  if (rem >= 4) { a64_word(ctx, 0xb8004400u | (A_S1 << 5) | scalar); rem -= 4; }
  if (rem >= 2) { a64_word(ctx, 0x78002400u | (A_S1 << 5) | scalar); rem -= 2; }
  if (rem >= 1) { a64_word(ctx, 0x39000000u | (A_S1 << 5) | scalar); }
}
static void a64s_symbol(SsaEmit *e, unsigned d, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  if (ssa_aux2(e->s, v) == SYM_TLS) { isa_tls_address_reg(ctx, d, (unsigned)ssa_aux(e->s, v)); return; }
  bool got = ssa_aux2(e->s, v) != SYM_LOCAL && !ctx->winarm64; /* COFF uses direct symbol addresses. */
  if (got) {
    be_relocate(ctx, (unsigned)ssa_aux(e->s, v), R_AARCH64_ADR_GOT_PAGE, 0); a64_word(ctx, 0x90000000u | d);
    be_relocate(ctx, (unsigned)ssa_aux(e->s, v), R_AARCH64_LD64_GOT_LO12_NC, 0); a64_word(ctx, 0xf9400000u | d << 5 | d);
  } else {
    be_relocate(ctx, (unsigned)ssa_aux(e->s, v), R_AARCH64_ADR_PREL_PG_HI21, v->c); a64_word(ctx, 0x90000000u | d);
    be_relocate(ctx, (unsigned)ssa_aux(e->s, v), R_AARCH64_ADD_ABS_LO12_NC, v->c); a64_word(ctx, 0x91000000u | d << 5 | d);
  }
}
/* A stack argument: `width` bytes of the value at SP + offset. */
void a64s_store_outgoing(SsaEmit *e, int32_t value, uint32_t offset, unsigned width) {
  SsaValue *v = &e->s->values[value];
  bool floating = v->cls == SC_F64 || v->cls == SC_F32;
  unsigned reg = a64s_get(e, value, floating ? X_XMM0 + A_F1 : A_S1);
  if (floating && width < 4) width = 4;
  a64s_memory(e->ctx, width * 8, false, floating, true, floating ? a64s_v(reg) : reg, (SsaMemory){A64_SP, -1, 1, (int32_t)offset});
}
/* A placeholder branch, patched once its target is known. */
static size_t a64s_later(BackendContext *ctx) {
  size_t at = ctx->text.n;
  a64_word(ctx, 0);
  return at;
}
static void a64s_conditional(BackendContext *ctx, size_t at, size_t target, unsigned condition) {
  patch_word(ctx, at, 0x54000000u | (uint32_t)(((int64_t)target - (int64_t)at) / 4 & 0x7ffff) << 5 | condition);
}
static void a64s_if_zero(BackendContext *ctx, size_t at, size_t target, unsigned reg) {
  patch_word(ctx, at, 0xb4000000u | (uint32_t)(((int64_t)target - (int64_t)at) / 4 & 0x7ffff) << 5 | reg);
}
static void a64s_back(BackendContext *ctx, size_t target, unsigned condition) {
  size_t at = a64s_later(ctx);
  a64s_conditional(ctx, at, target, condition);
}
/* Whole lanes sum in v29, then the tail runs one element at a time. */
static void a64s_sum(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  unsigned data = a64s_get(e, v->a, A_S1), count = a64s_get(e, v->b, A_S2), initial = a64s_get(e, v->c, A_S3);
  /* Operands sit in allocated registers or their own scratch. */
  a64s_mov(ctx, A_S1, data); a64s_mov(ctx, A_S2, count); a64s_mov(ctx, A_S3, initial);
  unsigned bytes = (unsigned)ssa_aux(e->s, v), lanes = 16 / bytes;
  bool wide = bytes == 8, square = ssa_aux2(e->s, v) & 1, sign = ssa_aux2(e->s, v) & 2;
  a64_word(ctx, 0x4f00e400u | A_F3); /* movi v29.16b, #0 */
  size_t loop = ctx->text.n;
  a64_word(ctx, 0xf100001fu | lanes << 10 | A_S2 << 5);
  size_t after = a64s_later(ctx);
  a64_word(ctx, 0x3cc10400u | A_S1 << 5 | A_F1); /* ldr q31, [x16], #16 */
  if (square) a64_word(ctx, 0x4ea09c00u | A_F1 << 16 | A_F1 << 5 | A_F1); /* mul */
  a64_word(ctx, (wide ? 0x4ee08400u : 0x4ea08400u) | A_F1 << 16 | A_F3 << 5 | A_F3);
  a64_word(ctx, 0xd1000000u | lanes << 10 | A_S2 << 5 | A_S2);
  a64_word(ctx, 0x14000000u | (uint32_t)(((int64_t)loop - (int64_t)ctx->text.n) / 4 & 0x3ffffff));
  a64s_conditional(ctx, after, ctx->text.n, 3); /* b.lo */
  if (wide) {
    a64_word(ctx, 0x5ef1b800u | A_F3 << 5 | A_F1); /* addp d31, v29.2d */
    a64_word(ctx, 0x9e660000u | A_F1 << 5 | A_S4);
  } else {
    a64_word(ctx, 0x4eb1b800u | A_F3 << 5 | A_F1); /* addv s31, v29.4s */
    a64_word(ctx, 0x1e260000u | A_F1 << 5 | A_S4);
  }
  a64_word(ctx, 0x8b000000u | A_S4 << 16 | A_S3 << 5 | A_S3);
  size_t empty = a64s_later(ctx), scalar = ctx->text.n;
  a64_word(ctx, (wide ? 0xf8408400u : 0xb8404400u) | A_S1 << 5 | A_S4);
  if (square) a64_word(ctx, 0x1b007c00u | A_S4 << 16 | A_S4 << 5 | A_S4);
  a64_word(ctx, 0x8b000000u | A_S4 << 16 | A_S3 << 5 | A_S3);
  a64_word(ctx, 0xf1000400u | A_S2 << 5 | A_S2);
  a64s_back(ctx, scalar, 1); /* b.ne */
  a64s_if_zero(ctx, empty, ctx->text.n, A_S2);
  if (!wide) a64_word(ctx, sign ? 0x93407c00u | A_S3 << 5 | A_S3 : 0x2a0003e0u | A_S3 << 16 | A_S3);
  unsigned d = a64s_target(e, v);
  a64s_mov(ctx, d, A_S3);
  a64s_put(e, v, d);
}
/* See ssa_axpy_emit: dst just above src runs one element at a time. */
static void a64s_svector(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  a64s_add_immediate(ctx, 9u, A64_FP, (int32_t)ssa_aux(e->s, &e->s->values[v->a]));
  unsigned bytes = (unsigned)(ssa_aux(e->s, v) & 0xf), lanes = 16 / bytes;
  bool is_flt = (ssa_aux(e->s, v) & 16) != 0, wide = bytes == 8;
  unsigned op = (unsigned)ssa_aux2(e->s, v);
  a64_word(ctx, 0xf9400000u | 0u << 10 | 9u << 5 | A_S1); /* dst = x14 */
  a64_word(ctx, 0xf9400000u | 1u << 10 | 9u << 5 | A_S2); /* lhs = x15 */
  a64_word(ctx, 0xf9400000u | 2u << 10 | 9u << 5 | A_S3); /* rhs = x16 */
  a64_word(ctx, 0xf9400000u | 3u << 10 | 9u << 5 | A_S4); /* cnt = x17 */
  /* Overlap checks: (dst - lhs - 1) < 15 or (dst - rhs - 1) < 15 -> scalar */
  a64_word(ctx, 0xcb000000u | A_S2 << 16 | A_S1 << 5 | 9u);
  a64_word(ctx, 0xd1000400u | 9u << 5 | 9u);
  a64_word(ctx, 0xf100001fu | 15u << 10 | 9u << 5);
  size_t ov1 = a64s_later(ctx);
  a64_word(ctx, 0xcb000000u | A_S3 << 16 | A_S1 << 5 | 9u);
  a64_word(ctx, 0xd1000400u | 9u << 5 | 9u);
  a64_word(ctx, 0xf100001fu | 15u << 10 | 9u << 5);
  size_t ov2 = a64s_later(ctx), loop = ctx->text.n;
  a64_word(ctx, 0xf100001fu | lanes << 10 | A_S4 << 5); /* cmp x17, #lanes */
  size_t tail = a64s_later(ctx);
  a64_word(ctx, 0x3cc10400u | A_S2 << 5 | A_F2); /* ldr q30, [x15], #16 */
  a64_word(ctx, 0x3cc10400u | A_S3 << 5 | A_F1); /* ldr q31, [x16], #16 */
  uint32_t vop;
  if (is_flt) {
    vop = op == DYN_OP_ADD ? (wide ? 0x4e60d400u : 0x4e20d400u)
        : op == DYN_OP_SUB ? (wide ? 0x4ee0d400u : 0x4ea0d400u)
                           : (wide ? 0x6e60dc00u : 0x6e20dc00u);
  } else {
    vop = op == DYN_OP_ADD ? (wide ? 0x4ee08400u : 0x4ea08400u)
        : op == DYN_OP_SUB ? (wide ? 0x6ee08400u : 0x6ea08400u)
        : op == DYN_OP_BIT_AND ? 0x4e201c00u : op == DYN_OP_BIT_OR ? 0x4ea01c00u : 0x6e201c00u;
  }
  a64_word(ctx, vop | A_F1 << 16 | A_F2 << 5 | A_F2);
  a64_word(ctx, 0x3c810400u | A_S1 << 5 | A_F2); /* str q30, [x14], #16 */
  a64_word(ctx, 0xd1000000u | lanes << 10 | A_S4 << 5 | A_S4);
  a64_word(ctx, 0x14000000u | (uint32_t)(((int64_t)loop - (int64_t)ctx->text.n) / 4 & 0x3ffffff));
  a64s_conditional(ctx, ov1, ctx->text.n, 3);
  a64s_conditional(ctx, ov2, ctx->text.n, 3);
  a64s_conditional(ctx, tail, ctx->text.n, 3);
  size_t empty = a64s_later(ctx), scalar = ctx->text.n;
  if (is_flt) {
    a64_word(ctx, (wide ? 0xfc408400u : 0xbc404400u) | A_S2 << 5 | A_F2);
    a64_word(ctx, (wide ? 0xfc408400u : 0xbc404400u) | A_S3 << 5 | A_F1);
    uint32_t sop = op == DYN_OP_ADD ? (wide ? 0x1e602800u : 0x1e202800u)
                 : op == DYN_OP_SUB ? (wide ? 0x1e603800u : 0x1e203800u)
                                    : (wide ? 0x1e600800u : 0x1e200800u);
    a64_word(ctx, sop | A_F1 << 16 | A_F2 << 5 | A_F2);
    a64_word(ctx, (wide ? 0xfc008400u : 0xbc004400u) | A_S1 << 5 | A_F2);
  } else {
    a64_word(ctx, (wide ? 0xf8408400u : 0xb8404400u) | A_S2 << 5 | 9u);
    a64_word(ctx, (wide ? 0xf8408400u : 0xb8404400u) | A_S3 << 5 | 10u);
    uint32_t sop = op == DYN_OP_ADD ? (wide ? 0x8b000000u : 0x0b000000u)
                 : op == DYN_OP_SUB ? (wide ? 0xcb000000u : 0x4b000000u)
                 : op == DYN_OP_BIT_AND ? (wide ? 0x8a000000u : 0x0a000000u)
                 : op == DYN_OP_BIT_OR  ? (wide ? 0xaa000000u : 0x2a000000u)
                                        : (wide ? 0xca000000u : 0x4a000000u);
    a64_word(ctx, sop | 10u << 16 | 9u << 5 | 9u);
    a64_word(ctx, (wide ? 0xf8008400u : 0xb8004400u) | A_S1 << 5 | 9u);
  }
  a64_word(ctx, 0xf1000400u | A_S4 << 5 | A_S4);
  a64s_back(ctx, scalar, 1);
  a64s_if_zero(ctx, empty, ctx->text.n, A_S4);
}
static void a64s_axpy(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  a64s_add_immediate(ctx, A_S4, A64_FP, (int32_t)ssa_aux(e->s, &e->s->values[v->a]));
  unsigned bytes = (unsigned)ssa_aux(e->s, v), lanes = 16 / bytes;
  bool wide = bytes == 8, minus = ssa_aux2(e->s, v) == DYN_OP_SUB;
  a64_word(ctx, 0xf9400000u | 0u << 10 | A_S4 << 5 | A_S1);
  a64_word(ctx, 0xf9400000u | 1u << 10 | A_S4 << 5 | A_S2);
  a64_word(ctx, 0xf9400000u | 2u << 10 | A_S4 << 5 | A_S3);
  a64_word(ctx, wide ? 0xfd400000u | 3u << 10 | A_S4 << 5 | A_F3 : 0xbd400000u | 6u << 10 | A_S4 << 5 | A_F3);
  a64_word(ctx, (wide ? 0x4e080400u : 0x4e040400u) | A_F3 << 5 | A_F3); /* dup */
  a64_word(ctx, 0xcb000000u | A_S2 << 16 | A_S1 << 5 | A_S4);
  a64_word(ctx, 0xd1000400u | A_S4 << 5 | A_S4);
  a64_word(ctx, 0xf100001fu | 15u << 10 | A_S4 << 5);
  size_t overlap = a64s_later(ctx), loop = ctx->text.n;
  a64_word(ctx, 0xf100001fu | lanes << 10 | A_S3 << 5);
  size_t tail = a64s_later(ctx);
  a64_word(ctx, 0x3cc10400u | A_S2 << 5 | A_F1);
  if (ctx->fp_contract) {
    a64_word(ctx, 0x3dc00000u | A_S1 << 5 | A_F2);
    uint32_t fma_op = (minus ? 0x4ea0cc00u : 0x4e20cc00u) | (wide ? 1u << 22 : 0); /* fmls / fmla */
    a64_word(ctx, fma_op | A_F3 << 16 | A_F1 << 5 | A_F2);
  } else {
    a64_word(ctx, (wide ? 0x6e60dc00u : 0x6e20dc00u) | A_F3 << 16 | A_F1 << 5 | A_F1); /* fmul */
    a64_word(ctx, 0x3dc00000u | A_S1 << 5 | A_F2);
    a64_word(ctx, (minus ? (wide ? 0x4ee0d400u : 0x4ea0d400u) : (wide ? 0x4e60d400u : 0x4e20d400u)) | A_F1 << 16 | A_F2 << 5 | A_F2);
  }
  a64_word(ctx, 0x3c810400u | A_S1 << 5 | A_F2);
  a64_word(ctx, 0xd1000000u | lanes << 10 | A_S3 << 5 | A_S3);
  a64_word(ctx, 0x14000000u | (uint32_t)(((int64_t)loop - (int64_t)ctx->text.n) / 4 & 0x3ffffff));
  a64s_conditional(ctx, overlap, ctx->text.n, 3);
  a64s_conditional(ctx, tail, ctx->text.n, 3);
  size_t empty = a64s_later(ctx), scalar = ctx->text.n;
  a64_word(ctx, (wide ? 0xfc408400u : 0xbc404400u) | A_S2 << 5 | A_F1);
  a64_word(ctx, (wide ? 0x1e600800u : 0x1e200800u) | A_F3 << 16 | A_F1 << 5 | A_F1);
  a64_word(ctx, (wide ? 0xfd400000u : 0xbd400000u) | A_S1 << 5 | A_F2);
  a64_word(ctx, (minus ? (wide ? 0x1e603800u : 0x1e203800u) : (wide ? 0x1e602800u : 0x1e202800u)) | A_F1 << 16 | A_F2 << 5 | A_F2);
  a64_word(ctx, (wide ? 0xfc008400u : 0xbc004400u) | A_S1 << 5 | A_F2);
  a64_word(ctx, 0xf1000400u | A_S3 << 5 | A_S3);
  a64s_back(ctx, scalar, 1);
  a64s_if_zero(ctx, empty, ctx->text.n, A_S3);
}
/* SO_VLOOP on AArch64: x8 the frame block, x9 the address index, x10 its end,
   x11 the vector iterations, x0-x3 the arrays, x16/x17 temporaries. Program
   registers 0-13 are v0-v7 and v16-v21; ld2/ld3/st2/st3 go through v29-v31,
   and v28 holds one lane of a sum. */
static unsigned a64vp_reg(uint32_t d) { return d < 8 ? d : d + 8; }
static void a64vp_copy(BackendContext *ctx, unsigned to, unsigned from) {
  if (to != from) a64_word(ctx, 0x4ea01c00u | from << 16 | from << 5 | to); /* mov to.16b, from.16b */
}
static void a64vp_address(BackendContext *ctx, unsigned base, unsigned scale) {
  unsigned shift = scale == 8 ? 3 : scale == 4 ? 2 : scale == 2 ? 1 : 0;
  a64_word(ctx, 0x8b000000u | 9u << 16 | shift << 10 | base << 5 | 16u);   /* add x16, base, x9, lsl shift */
}
static void a64vp_range(BackendContext *ctx, unsigned rd, unsigned base, unsigned index, unsigned scale) {
  unsigned shift = scale == 8 ? 3 : scale == 4 ? 2 : scale == 2 ? 1 : 0;
  a64_word(ctx, 0x8b000000u | index << 16 | shift << 10 | base << 5 | rd);
}
static void a64s_vloop(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  const uint32_t *w = &e->s->lists[ssa_val_list(e->s, v)];
  uint32_t bases = w[0], sums_at = w[8], inputs_at = w[9], ops = w[3], step = w[16], counter_step = w[17];
  uint32_t bytes = w[18] & 0xff, lanes = 16 / bytes;
  bool wide = bytes == 8, integer = w[18] >> 8 & 1;
  bool w32_sum_guard = (w[18] >> 12) & 1, ovf_bail = (w[18] >> 13) & 1;
  uint32_t esz = bytes == 8 ? 3u : bytes == 4 ? 2u : bytes == 2 ? 1u : 0u;
  uint32_t size = esz << 10; /* .16b/.8h/.4s/.2d in ld/st */
  const uint32_t *stride = w + 4, *scale = w + 12, *program = w + VP_HEADER;
  size_t skips[4 + VP_MAX_SUMS + VP_MAX_BASES + VP_MAX_BASES * VP_MAX_BASES]; unsigned skip_count = 0;
  unsigned skip_kinds[4 + VP_MAX_SUMS + VP_MAX_BASES + VP_MAX_BASES * VP_MAX_BASES];
  a64s_add_immediate(ctx, 8, A64_FP, (int32_t)ssa_aux(e->s, &e->s->values[v->a]));
  a64_word(ctx, 0xf9400000u | 0u << 10 | 8u << 5 | 16u);                  /* ldr x16, [x8] */
  a64_word(ctx, 0xf9400000u | 1u << 10 | 8u << 5 | 10u);                  /* ldr x10, [x8, 8] */
  a64_word(ctx, 0xeb00001fu | 10u << 16 | 16u << 5);                      /* cmp x16, x10 */
  skip_kinds[skip_count] = 2; skips[skip_count++] = a64s_later(ctx);      /* b.hs */
  a64_word(ctx, 0xcb000000u | 16u << 16 | 10u << 5 | 10u);               /* sub x10, x10, x16 */
  if (counter_step > 1) {
    a64_word(ctx, 0x91000000u | (counter_step - 1) << 10 | 10u << 5 | 10u);
    a64s_immediate(ctx, 17, counter_step);
    a64_word(ctx, 0x9ac00800u | 17u << 16 | 10u << 5 | 10u);             /* udiv */
  }
  uint32_t log2_lanes = 4u - esz;
  a64_word(ctx, 0x92400000u | (64u - log2_lanes) << 16 | (63u - log2_lanes) << 10 | 10u << 5 | 11u); /* and x11, x10, -lanes */
  skip_kinds[skip_count] = 0xff; skips[skip_count++] = a64s_later(ctx);   /* cbz x11 */
  if (w32_sum_guard) {
    /* Widening <=32->64 checked sum guard: N_vec < 2^30 and init_sum in safe range. */
    a64s_immediate(ctx, 16, UINT64_C(0x40000000));
    a64_word(ctx, 0xeb00001fu | 16u << 16 | 11u << 5);                    /* cmp x11, 2^30 */
    skip_kinds[skip_count] = 2; skips[skip_count++] = a64s_later(ctx);    /* b.hs */
    for (uint32_t j = 0; j < ops; ++j) {
      const uint32_t *o = program + VP_WORDS * j;
      if (o[0] != VP_SUM || !(o[5] & 48u)) continue;
      a64_word(ctx, 0xf9400000u | (sums_at + 8 * o[4]) / 8 << 10 | 8u << 5 | 16u);
      if (o[5] & 16u) {
        a64s_immediate(ctx, 17, UINT64_C(0x4000000000000000));
        a64_word(ctx, 0x8b000000u | 17u << 16 | 16u << 5 | 16u);          /* add x16, x16, 2^62 */
        a64s_immediate(ctx, 17, UINT64_C(0x8000000000000000));
        a64_word(ctx, 0xeb00001fu | 17u << 16 | 16u << 5);                /* cmp x16, 2^63 */
        skip_kinds[skip_count] = 8; skips[skip_count++] = a64s_later(ctx); /* b.hi */
      } else {
        a64s_immediate(ctx, 17, UINT64_C(0x8000000000000000));
        a64_word(ctx, 0xeb00001fu | 17u << 16 | 16u << 5);                /* cmp x16, 2^63 */
        skip_kinds[skip_count] = 2; skips[skip_count++] = a64s_later(ctx); /* b.hs */
      }
    }
  }
  for (uint32_t k = 0; k < w[10]; ++k) {
    a64_word(ctx, 0xf9400000u | 0u << 10 | 8u << 5 | 16u);
    a64_word(ctx, 0x8b000000u | 11u << 16 | 16u << 5 | 16u);             /* add x16, x16, x11 */
    a64_word(ctx, 0xf9400000u | (w[11] + 8 * k) / 8 << 10 | 8u << 5 | 17u);
    a64_word(ctx, 0xeb00001fu | 17u << 16 | 16u << 5);                    /* cmp x16, x17 */
    skip_kinds[skip_count] = 8; skips[skip_count++] = a64s_later(ctx);    /* b.hi */
  }
  a64_word(ctx, 0xf9400000u | 2u << 10 | 8u << 5 | 9u);                   /* ldr x9, [x8, 16] */
  if (step > 1) {
    a64s_immediate(ctx, 17, step);
    a64_word(ctx, 0x9b007c00u | 17u << 16 | 11u << 5 | 10u);             /* mul x10, x11, x17 */
    a64_word(ctx, 0x8b000000u | 9u << 16 | 10u << 5 | 10u);              /* add x10, x10, x9 */
  } else a64_word(ctx, 0x8b000000u | 9u << 16 | 11u << 5 | 10u);         /* add x10, x11, x9 */
  for (uint32_t j = 0; j < ops; ++j) {
    if (program[VP_WORDS * j] != VP_INDEX) continue;
    a64s_immediate(ctx, 17, UINT64_C(0x80000000));
    a64_word(ctx, 0xeb00001fu | 17u << 16 | 10u << 5);                    /* cmp x10, 2^31 */
    skip_kinds[skip_count] = 8; skips[skip_count++] = a64s_later(ctx);    /* b.hi */
    break;
  }
  for (uint32_t k = 0; k < bases; ++k)
    a64_word(ctx, 0xf9400000u | (3u + k) << 10 | 8u << 5 | k);
  for (uint32_t a = 0; a < bases; ++a) {
    bool stored = false;
    for (uint32_t j = 0; j < ops; ++j) {
      const uint32_t *o = program + VP_WORDS * j;
      stored |= (o[0] == VP_STORE || o[0] == VP_STORE2 || o[0] == VP_STORE3) && o[4] == a;
    }
    if (!stored) continue;
    for (uint32_t b = 0; b < bases; ++b) {
      if (b == a) continue;
      a64vp_range(ctx, 16, a, 9, scale[a]);
      a64vp_range(ctx, 17, b, 10, scale[b]);
      a64_word(ctx, 0xeb00001fu | 17u << 16 | 16u << 5);
      size_t fine = a64s_later(ctx);
      a64vp_range(ctx, 16, b, 9, scale[b]);
      a64vp_range(ctx, 17, a, 10, scale[a]);
      a64_word(ctx, 0xeb00001fu | 17u << 16 | 16u << 5);
      skip_kinds[skip_count] = 3; skips[skip_count++] = a64s_later(ctx);  /* b.lo */
      a64s_conditional(ctx, fine, ctx->text.n, 2);                        /* b.hs */
    }
  }
  for (uint32_t j = 0; j < ops; ++j) {
    const uint32_t *o = program + VP_WORDS * j;
    unsigned d = a64vp_reg(o[1]);
    if (o[0] == VP_CONST) {
      a64s_immediate(ctx, 16, wide ? (uint64_t)o[3] << 32 | o[5] : o[5]);
      a64_word(ctx, 0x4e000c00u | (bytes << 16) | 16u << 5 | d);          /* dup d, x16/w16 */
    } else if (o[0] == VP_BCAST) {
      if (bytes == 1) {
        a64_word(ctx, 0x39400000u | (inputs_at + o[4]) << 10 | 8u << 5 | 16u); /* ldrb w16 */
        a64_word(ctx, 0x4e010c00u | 16u << 5 | d);                        /* dup d.16b, w16 */
      } else if (bytes == 2) {
        a64_word(ctx, 0x79400000u | (inputs_at + 2 * o[4]) / 2 << 10 | 8u << 5 | 16u); /* ldrh w16 */
        a64_word(ctx, 0x4e020c00u | 16u << 5 | d);                        /* dup d.8h, w16 */
      } else {
        if (wide) a64_word(ctx, 0xfd400000u | (inputs_at + 8 * o[4]) / 8 << 10 | 8u << 5 | d);
        else a64_word(ctx, 0xbd400000u | (inputs_at + 4 * o[4]) / 4 << 10 | 8u << 5 | d);
        a64_word(ctx, (wide ? 0x4e080400u : 0x4e040400u) | d << 5 | d);   /* dup d, d[0] */
      }
    } else if (o[0] == VP_SUM && integer) {
      unsigned rkind = (o[5] >> 2) & 3u;
      if (wide) a64_word(ctx, 0xfd400000u | (sums_at + 8 * o[4]) / 8 << 10 | 8u << 5 | d); /* ldr d: low 64 bits, rest zero */
      else a64_word(ctx, 0xbd400000u | (sums_at + 8 * o[4]) / 4 << 10 | 8u << 5 | d);      /* ldr s: low 32 bits, rest zero */
      if (rkind == 3) a64_word(ctx, (wide ? 0x4e080400u : 0x4e040400u) | d << 5 | d);      /* dup d, d[0] for AND */
    } else if (o[0] == VP_SUM) {
      if (wide) a64_word(ctx, 0xfd400000u | (sums_at + 8 * o[4]) / 8 << 10 | 8u << 5 | d);
      else a64_word(ctx, 0xbd400000u | (sums_at + 4 * o[4]) / 4 << 10 | 8u << 5 | d);
    } else if (o[0] == VP_LANES) {
      a64s_immediate(ctx, 16, UINT64_C(0x0000000100000000));
      a64s_immediate(ctx, 17, UINT64_C(0x0000000300000002));
      a64_word(ctx, 0x4e080c00u | 16u << 5 | d);                         /* dup d.2d, x16 */
      a64_word(ctx, 0x4e181c00u | 17u << 5 | d);                         /* ins d.d[1], x17 */
    }
  }
  size_t bails[2 * VP_MAX_OPS]; unsigned bail_count = 0;
  unsigned bail_conds[2 * VP_MAX_OPS];
  size_t loop = ctx->text.n;
  for (uint32_t j = 0; j < ops; ++j) {
    const uint32_t *o = program + VP_WORDS * j;
    unsigned d = a64vp_reg(o[1]), x = a64vp_reg(o[2]), y = a64vp_reg(o[3]), base = o[4];
    switch (o[0]) {
    case VP_LOAD_S8: case VP_LOAD_U8: case VP_LOAD_S16: case VP_LOAD_U16: case VP_LOAD_S32: case VP_LOAD_U32: {
      bool is_s = o[0] == VP_LOAD_S8 || o[0] == VP_LOAD_S16 || o[0] == VP_LOAD_S32;
      uint32_t xtl = is_s ? 0x0f00a400u : 0x2f00a400u;
      a64vp_address(ctx, base, scale[base]);
      if (o[0] == VP_LOAD_S32 || o[0] == VP_LOAD_U32) {
        a64_word(ctx, 0xfd400000u | 16u << 5 | d);                        /* ldr d, [x16] */
        a64_word(ctx, xtl | 0x20u << 16 | d << 5 | d);                    /* sxtl/uxtl .2d, .2s */
      } else if (o[0] == VP_LOAD_S16 || o[0] == VP_LOAD_U16) {
        a64_word(ctx, 0xbd400000u | 16u << 5 | d);                        /* ldr s, [x16] */
        a64_word(ctx, xtl | 0x10u << 16 | d << 5 | d);                    /* sxtl/uxtl .4s, .4h */
        a64_word(ctx, xtl | 0x20u << 16 | d << 5 | d);                    /* sxtl/uxtl .2d, .2s */
      } else {
        a64_word(ctx, 0x79400000u | 16u << 5 | 17u);                      /* ldrh w17, [x16] */
        a64_word(ctx, 0x1e270000u | 17u << 5 | d);                        /* fmov s_d, w17 */
        a64_word(ctx, xtl | 0x08u << 16 | d << 5 | d);                    /* sxtl/uxtl .8h, .8b */
        a64_word(ctx, xtl | 0x10u << 16 | d << 5 | d);                    /* sxtl/uxtl .4s, .4h */
        a64_word(ctx, xtl | 0x20u << 16 | d << 5 | d);                    /* sxtl/uxtl .2d, .2s */
      }
      break;
    }
    case VP_ADDO: case VP_SUBO: {
      bool is_add = o[0] == VP_ADDO, is_signed = o[5] != 0;
      uint32_t aop = (is_add ? 0x4e208400u : 0x6e208400u) | esz << 22;
      a64_word(ctx, aop | y << 16 | x << 5 | d);                          /* add/sub d, x, y */
      if (is_signed) {
        if (is_add) {
          a64_word(ctx, 0x6e201c00u | d << 16 | x << 5 | 28u);            /* eor v28, x, d */
          a64_word(ctx, 0x6e201c00u | d << 16 | y << 5 | 29u);            /* eor v29, y, d */
        } else {
          a64_word(ctx, 0x6e201c00u | y << 16 | x << 5 | 28u);            /* eor v28, x, y */
          a64_word(ctx, 0x6e201c00u | d << 16 | x << 5 | 29u);            /* eor v29, x, d */
        }
        a64_word(ctx, 0x4e201c00u | 29u << 16 | 28u << 5 | 28u);          /* and v28, v28, v29 */
      } else if (is_add) {
        a64_word(ctx, 0x4e201c00u | y << 16 | x << 5 | 28u);              /* and v28, x, y */
        a64_word(ctx, 0x4ea01c00u | y << 16 | x << 5 | 29u);              /* orr v29, x, y */
        a64_word(ctx, 0x4e601c00u | d << 16 | 29u << 5 | 29u);            /* bic v29, v29, d */
        a64_word(ctx, 0x4ea01c00u | 29u << 16 | 28u << 5 | 28u);          /* orr v28, v28, v29 */
      } else {
        a64_word(ctx, 0x4e601c00u | x << 16 | y << 5 | 28u);              /* bic v28, y, x (~x & y) */
        a64_word(ctx, 0x6e201c00u | y << 16 | x << 5 | 29u);              /* eor v29, x, y */
        a64_word(ctx, 0x4e601c00u | 29u << 16 | d << 5 | 29u);            /* bic v29, d, (x ^ y) */
        a64_word(ctx, 0x4ea01c00u | 29u << 16 | 28u << 5 | 28u);          /* orr v28, v28, v29 */
      }
      if (bytes == 8) {
        a64_word(ctx, 0x6e004000u | 28u << 16 | 28u << 5 | 29u);          /* ext v29, v28, v28, #8 */
        a64_word(ctx, 0x4ea01c00u | 29u << 16 | 28u << 5 | 28u);          /* orr v28, v28, v29 */
        a64_word(ctx, 0x9e660000u | 28u << 5 | 16u);                      /* fmov x16, d28 */
        a64_word(ctx, 0xf100001fu | 16u << 5);                            /* cmp x16, #0 */
      } else if (bytes == 4) {
        a64_word(ctx, 0x4eb1a800u | 28u << 5 | 28u);                      /* sminv s28, v28.4s */
        a64_word(ctx, 0x1e260000u | 28u << 5 | 16u);                      /* fmov w16, s28 */
        a64_word(ctx, 0x7100001fu | 16u << 5);                            /* cmp w16, #0 */
      } else if (bytes == 2) {
        a64_word(ctx, 0x4e71a800u | 28u << 5 | 28u);                      /* sminv h28, v28.8h */
        a64_word(ctx, 0x0e022c00u | 28u << 5 | 16u);                      /* smov w16, v28.h[0] */
        a64_word(ctx, 0x7100001fu | 16u << 5);                            /* cmp w16, #0 */
      } else {
        a64_word(ctx, 0x4e31a800u | 28u << 5 | 28u);                      /* sminv b28, v28.16b */
        a64_word(ctx, 0x0e012c00u | 28u << 5 | 16u);                      /* smov w16, v28.b[0] */
        a64_word(ctx, 0x7100001fu | 16u << 5);                            /* cmp w16, #0 */
      }
      if (bail_count < 2 * VP_MAX_OPS) { bail_conds[bail_count] = 11; bails[bail_count++] = a64s_later(ctx); } /* b.lt */
      break;
    }
    case VP_MULO: {
      bool is_signed = o[5] != 0;
      a64_word(ctx, 0x4ea09c00u | y << 16 | x << 5 | d);                  /* mul d.4s, x.4s, y.4s */
      if (is_signed) {
        a64_word(ctx, 0x0ea0c000u | y << 16 | x << 5 | 29u);              /* smull v29.2d, x.2s, y.2s */
        a64_word(ctx, 0x4ea0c000u | y << 16 | x << 5 | 30u);              /* smull2 v30.2d, x.4s, y.4s */
        a64_word(ctx, 0x4e805800u | 30u << 16 | 29u << 5 | 28u);          /* uzp2 v28.4s, v29.4s, v30.4s */
        a64_word(ctx, 0x4f210400u | d << 5 | 31u);                        /* sshr v31.4s, d.4s, #31 */
        a64_word(ctx, 0x6e201c00u | 31u << 16 | 28u << 5 | 28u);          /* eor v28.16b, v28, v31 */
      } else {
        a64_word(ctx, 0x2ea0c000u | y << 16 | x << 5 | 29u);              /* umull v29.2d, x.2s, y.2s */
        a64_word(ctx, 0x6ea0c000u | y << 16 | x << 5 | 30u);              /* umull2 v30.2d, x.4s, y.4s */
        a64_word(ctx, 0x4e805800u | 30u << 16 | 29u << 5 | 28u);          /* uzp2 v28.4s, v29.4s, v30.4s */
      }
      a64_word(ctx, 0x6eb0a800u | 28u << 5 | 28u);                        /* umaxv s28, v28.4s */
      a64_word(ctx, 0x1e260000u | 28u << 5 | 16u);                        /* fmov w16, s28 */
      a64_word(ctx, 0x7100001fu | 16u << 5);                              /* cmp w16, #0 */
      if (bail_count < 2 * VP_MAX_OPS) { bail_conds[bail_count] = 1; bails[bail_count++] = a64s_later(ctx); } /* b.ne */
      break;
    }
    case VP_LOAD:
      a64vp_address(ctx, base, scale[base]);
      if (stride[base] == bytes) a64_word(ctx, 0x4c407000u | size | 16u << 5 | d); /* ld1 */
      else if (stride[base] == 2 * bytes) {
        a64_word(ctx, 0x4c408000u | size | 16u << 5 | 30u);              /* ld2 {v30, v31} */
        a64vp_copy(ctx, d, o[5] ? 31 : 30);
        const uint32_t *next = j + 1 < ops ? o + VP_WORDS : NULL;
        if (next && next[0] == VP_LOAD && next[4] == base && next[5] == (o[5] ^ bytes)) {
          a64vp_copy(ctx, a64vp_reg(next[1]), next[5] ? 31 : 30); ++j;
        }
      } else {
        a64_word(ctx, 0x4c404000u | size | 16u << 5 | 29u);              /* ld3 {v29, v30, v31} */
        a64vp_copy(ctx, d, 29);
        a64vp_copy(ctx, a64vp_reg(o[VP_WORDS + 1]), 30);
        a64vp_copy(ctx, a64vp_reg(o[2 * VP_WORDS + 1]), 31);
        j += 2;
      }
      break;
    case VP_STORE:
      a64vp_address(ctx, base, scale[base]);
      a64_word(ctx, 0x4c007000u | size | 16u << 5 | x);                  /* st1 */
      break;
    case VP_INDEX:
      a64_word(ctx, 0x4e040c00u | 9u << 5 | 28u);                        /* dup v28.4s, w9 */
      a64_word(ctx, 0x4ea08400u | x << 16 | 28u << 5 | 28u);             /* add v28.4s, v28.4s, lanes */
      a64_word(ctx, 0x4e21d800u | 28u << 5 | d);                         /* scvtf d.4s, v28.4s */
      break;
    case VP_STORE2:
      a64vp_address(ctx, base, scale[base]);
      a64vp_copy(ctx, 30, x); a64vp_copy(ctx, 31, y);
      a64_word(ctx, 0x4c008000u | size | 16u << 5 | 30u);                /* st2 */
      break;
    case VP_STORE3:
      a64vp_address(ctx, base, scale[base]);
      a64vp_copy(ctx, 29, x); a64vp_copy(ctx, 30, y); a64vp_copy(ctx, 31, a64vp_reg(o[5]));
      a64_word(ctx, 0x4c004000u | size | 16u << 5 | 29u);                /* st3 */
      break;
    case VP_ADD: case VP_SUB: case VP_MUL: case VP_DIV: {
      static const uint32_t codes[] = {0x4e20d400u, 0x4ea0d400u, 0x6e20dc00u, 0x6e20fc00u};
      if (integer) {
        uint32_t code = o[0] == VP_ADD ? (0x4e208400u | esz << 22) : o[0] == VP_SUB ? (0x6e208400u | esz << 22) :
                        o[0] == VP_MUL ? (0x4e209c00u | esz << 22) : 0;
        a64_word(ctx, code | y << 16 | x << 5 | d);
        break;
      }
      a64_word(ctx, codes[o[0] - VP_ADD] | (wide ? 1u << 22 : 0) | y << 16 | x << 5 | d);
      break;
    }
    case VP_AND: case VP_OR: case VP_XOR: {
      uint32_t code = o[0] == VP_AND ? 0x4e201c00u : o[0] == VP_OR ? 0x4ea01c00u : 0x6e201c00u;
      a64_word(ctx, code | y << 16 | x << 5 | d);
      break;
    }
    case VP_SHL: case VP_SHR: case VP_SAR: {
      unsigned sh = o[5];
      if (sh == 0) { a64vp_copy(ctx, d, x); break; }
      uint32_t bits = 8u * bytes;
      uint32_t imm = o[0] == VP_SHL ? (bits + sh) : (2u * bits - sh);
      uint32_t base_op = o[0] == VP_SHL ? 0x4f005400u : o[0] == VP_SHR ? 0x6f000400u : 0x4f000400u;
      a64_word(ctx, base_op | (imm & 0x7fu) << 16 | x << 5 | d);
      break;
    }
    case VP_FNEG: {
      a64_word(ctx, 0x6ea0f800u | (wide ? 1u << 22 : 0) | x << 5 | d); /* fneg.4s/2d */
      break;
    }
    case VP_SQRT: {
      a64_word(ctx, 0x6ea1f800u | (wide ? 1u << 22 : 0) | x << 5 | d); /* fsqrt.4s/2d */
      break;
    }
    case VP_CMP: {
      if (integer) {
        uint32_t code = base ? 0x4ea03400u : 0x6ea08c00u; /* cmgt.4s / cmeq.4s */
        a64_word(ctx, code | y << 16 | x << 5 | d);
      } else {
        uint32_t fbit = wide ? 1u << 22 : 0;
        if (base == 0) a64_word(ctx, 0x4e20e400u | fbit | y << 16 | x << 5 | d);       /* fcmeq */
        else if (base == 1) a64_word(ctx, 0x6ea0e400u | fbit | x << 16 | y << 5 | d);  /* fcmgt y, x (x < y) */
        else if (base == 2) a64_word(ctx, 0x6e20e400u | fbit | x << 16 | y << 5 | d);  /* fcmge y, x (x <= y) */
        else { /* NEQ (4) */
          a64_word(ctx, 0x4e20e400u | fbit | y << 16 | x << 5 | d);
          a64_word(ctx, 0x6e205800u | d << 5 | d);                                     /* mvn d.16b, d.16b */
        }
      }
      break;
    }
    case VP_SELECT: {
      unsigned mask = a64vp_reg(o[5]);
      a64vp_copy(ctx, 28, mask);
      a64_word(ctx, 0x6e601c00u | y << 16 | x << 5 | 28u); /* bsl v28.16b, vx.16b, vy.16b */
      a64vp_copy(ctx, d, 28);
      break;
    }
    case VP_SUM: {
      if (integer) {
        unsigned rkind = (o[5] >> 2) & 3u;
        uint32_t code = rkind == 1 ? 0x6e201c00u : rkind == 2 ? 0x4ea01c00u : rkind == 3 ? 0x4e201c00u :
                        (o[5] & 1) ? (wide ? 0x6ee08400u : 0x6ea08400u) : (wide ? 0x4ee08400u : 0x4ea08400u);
        a64_word(ctx, code | x << 16 | d << 5 | d);
        break;
      }
      /* Lane 0, then lanes 1, 2 and 3: the scalar loop's order. */
      uint32_t code = (o[5] ? 0x1e203800u : 0x1e202800u) | (wide ? 1u << 22 : 0);
      a64_word(ctx, code | x << 16 | d << 5 | d);
      for (unsigned lane = 1; lane < lanes; ++lane) {
        if (wide) a64_word(ctx, 0x5e180400u | x << 5 | 28u);             /* dup d28, x.d[1] */
        else a64_word(ctx, 0x5e040400u | lane << 19 | x << 5 | 28u);     /* dup s28, x.s[lane] */
        a64_word(ctx, code | 28u << 16 | d << 5 | d);
      }
      break;
    }
    default: break;
    }
  }
  a64_word(ctx, 0x91000000u | (lanes * step) << 10 | 9u << 5 | 9u);      /* add x9, x9, lanes * step */
  a64_word(ctx, 0xeb00001fu | 10u << 16 | 9u << 5);                      /* cmp x9, x10 */
  a64s_back(ctx, loop, 3);                                                /* b.lo */
  if (ovf_bail && bail_count) {
    size_t done_ok = a64s_later(ctx);
    for (unsigned b = 0; b < bail_count; ++b)
      a64s_conditional(ctx, bails[b], ctx->text.n, bail_conds[b]);
    a64_word(ctx, 0xf9400000u | 2u << 10 | 8u << 5 | 16u);                /* ldr x16, [x8, 16] */
    a64_word(ctx, 0xcb000000u | 16u << 16 | 9u << 5 | 11u);               /* sub x11, x9, x16 */
    if (step > 1) {
      a64s_immediate(ctx, 17, step);
      a64_word(ctx, 0x9ac00800u | 17u << 16 | 11u << 5 | 11u);            /* udiv x11, x11, step */
    }
    a64_patch(ctx, done_ok, ctx->text.n);
  }
  a64_word(ctx, 0xf9000000u | 2u << 10 | 8u << 5 | 9u);                  /* str x9, [x8, 16] */
  if (counter_step > 1) {
    a64s_immediate(ctx, 17, counter_step);
    a64_word(ctx, 0x9b007c00u | 17u << 16 | 11u << 5 | 11u);
  }
  a64_word(ctx, 0xf9400000u | 0u << 10 | 8u << 5 | 16u);
  a64_word(ctx, 0x8b000000u | 11u << 16 | 16u << 5 | 16u);
  a64_word(ctx, 0xf9000000u | 0u << 10 | 8u << 5 | 16u);                 /* i += iterations * step */
  for (uint32_t j = 0; j < ops; ++j) {
    const uint32_t *o = program + VP_WORDS * j;
    if (o[0] == VP_SUM && integer) {
      unsigned d = a64vp_reg(o[1]);
      unsigned rkind = (o[5] >> 2) & 3u;
      if (rkind == 0 && !wide) {
        a64_word(ctx, 0x4eb1b800u | d << 5 | 28u);                         /* addv s28, d.4s */
        a64_word(ctx, 0x1e260000u | 28u << 5 | 16u);                       /* fmov w16, s28 */
      } else {
        uint32_t rop = rkind == 1 ? 0x6e201c00u : rkind == 2 ? 0x4ea01c00u : rkind == 3 ? 0x4e201c00u : 0x4ee08400u;
        a64_word(ctx, 0x6e004000u | d << 16 | d << 5 | 28u);               /* ext v28.16b, d.16b, d.16b, #8 */
        a64_word(ctx, rop | 28u << 16 | d << 5 | d);
        if (wide) {
          a64_word(ctx, 0x9e660000u | d << 5 | 16u);                       /* fmov x16, d */
        } else {
          a64_word(ctx, 0x6e002000u | d << 16 | d << 5 | 28u);             /* ext v28.16b, d.16b, d.16b, #4 */
          a64_word(ctx, rop | 28u << 16 | d << 5 | d);
          a64_word(ctx, 0x1e260000u | d << 5 | 16u);                       /* fmov w16, s(d) */
        }
      }
      if (!wide) {
        if (o[5] & 2) a64_word(ctx, 0x2a1003f0u);                          /* mov w16, w16 */
        else a64_word(ctx, 0x93407c00u | 16u << 5 | 16u);                  /* sxtw x16, w16 */
      }
      a64_word(ctx, 0xf9000000u | (sums_at + 8 * o[4]) / 8 << 10 | 8u << 5 | 16u);
    } else if (o[0] == VP_SUM) {
      if (wide) a64_word(ctx, 0xfd000000u | (sums_at + 8 * o[4]) / 8 << 10 | 8u << 5 | a64vp_reg(o[1]));
      else a64_word(ctx, 0xbd000000u | (sums_at + 4 * o[4]) / 4 << 10 | 8u << 5 | a64vp_reg(o[1]));
    }
  }
  for (unsigned k = 0; k < skip_count; ++k) {
    if (skip_kinds[k] == 0xff) a64s_if_zero(ctx, skips[k], ctx->text.n, 11);
    else a64s_conditional(ctx, skips[k], ctx->text.n, skip_kinds[k]);
  }
}
static void a64s_simd_half(BackendContext *ctx, DynType vtype, DynOperator op, unsigned imm12) {
  DynType elem = dyn_simd_elem(vtype);
  bool fl = dyn_simd_is_float(vtype);
  unsigned ebytes = dyn_simd_bytes(vtype) / dyn_simd_lanes(vtype);
  unsigned sz = ebytes == 1 ? 0u : ebytes == 2 ? 1u : ebytes == 4 ? 2u : 3u;
  unsigned fsz = elem == DYN_TYPE_F64 ? 1u : 0u;
  /* ldr q31, [x17, #off] */
  a64_word(ctx, 0x3dc00000u | imm12 << 10 | A_S2 << 5 | A_F1);
  if ((int)op >= 64) {
    int sop = (int)op - 64; /* 0=MIN,1=MAX,2=ABS,3=SQRT,4=EQ,5=LT,6=LE,7=GT,8=GE */
    if (sop == 3) { /* fsqrt */
      a64_word(ctx, 0x6ea1f800u | fsz << 22 | A_F1 << 5 | A_F1);
      a64_word(ctx, 0x3d800000u | imm12 << 10 | A_S1 << 5 | A_F1);
      return;
    }
    if (sop == 2) { /* fabs / abs */
      if (fl) a64_word(ctx, 0x4ea0f800u | fsz << 22 | A_F1 << 5 | A_F1);
      else a64_word(ctx, 0x4e20b800u | sz << 22 | A_F1 << 5 | A_F1);
      a64_word(ctx, 0x3d800000u | imm12 << 10 | A_S1 << 5 | A_F1);
      return;
    }
    /* ldr q30, [x15, #off] */
    a64_word(ctx, 0x3dc00000u | imm12 << 10 | A_S3 << 5 | A_F2);
    uint32_t insn = 0;
    unsigned rn = A_F1, rm = A_F2;
    if (sop == 0 || sop == 1) {
      if (fl) insn = (sop == 0 ? 0x4ea0f400u : 0x4e20f400u) | fsz << 22; /* fmin / fmax */
      else if (dyn_simd_is_signed(vtype)) insn = (sop == 0 ? 0x4e206c00u : 0x4e206400u) | sz << 22; /* smin / smax */
      else insn = (sop == 0 ? 0x6e206c00u : 0x6e206400u) | sz << 22; /* umin / umax */
    } else if (fl) {
      if (sop == 4) insn = 0x4e20e400u | fsz << 22; /* fcmeq */
      else if (sop == 7) insn = 0x6ea0e400u | fsz << 22; /* fcmgt */
      else if (sop == 8) insn = 0x6e20e400u | fsz << 22; /* fcmge */
      else if (sop == 5) { insn = 0x6ea0e400u | fsz << 22; rn = A_F2; rm = A_F1; } /* fcmgt b, a */
      else { insn = 0x6e20e400u | fsz << 22; rn = A_F2; rm = A_F1; } /* fcmge b, a */
    } else {
      if (sop == 4) insn = 0x6e208c00u | sz << 22; /* cmeq */
      else if (sop == 7) insn = 0x4e203400u | sz << 22; /* cmgt */
      else if (sop == 8) insn = 0x4e203c00u | sz << 22; /* cmge */
      else if (sop == 5) { insn = 0x4e203400u | sz << 22; rn = A_F2; rm = A_F1; } /* cmgt b, a */
      else { insn = 0x4e203c00u | sz << 22; rn = A_F2; rm = A_F1; } /* cmge b, a */
    }
    a64_word(ctx, insn | rm << 16 | rn << 5 | A_F1);
    a64_word(ctx, 0x3d800000u | imm12 << 10 | A_S1 << 5 | A_F1);
    return;
  }
  if (op == DYN_OP_BIT_NOT) {
    a64_word(ctx, 0x6e205800u | A_F1 << 5 | A_F1); /* mvn v31.16b, v31.16b */
    a64_word(ctx, 0x3d800000u | imm12 << 10 | A_S1 << 5 | A_F1);
    return;
  }
  if (op == DYN_OP_NEG) {
    if (fl) a64_word(ctx, 0x6ea0f800u | fsz << 22 | A_F1 << 5 | A_F1); /* fneg */
    else a64_word(ctx, 0x6e20b800u | sz << 22 | A_F1 << 5 | A_F1);     /* neg */
    a64_word(ctx, 0x3d800000u | imm12 << 10 | A_S1 << 5 | A_F1);
    return;
  }
  /* ldr q30, [x15, #off] */
  a64_word(ctx, 0x3dc00000u | imm12 << 10 | A_S3 << 5 | A_F2);
  if (!fl && ebytes == 8 && op == DYN_OP_MUL) {
    /* NEON lacks 64x2 multiply; extract lanes and use scalar 64-bit mul. */
    a64_word(ctx, 0x9e660000u | A_F1 << 5 | A_S2); /* fmov x17, d31 */
    a64_word(ctx, 0x9e660000u | A_F2 << 5 | A_S3); /* fmov x15, d30 */
    a64_word(ctx, 0x9b007c00u | A_S3 << 16 | A_S2 << 5 | A_S4); /* mul x14, x17, x15 */
    a64_word(ctx, 0xf9000000u | A_S1 << 5 | A_S4); /* str x14, [x16, #0] */
    a64_word(ctx, 0x4e183c00u | A_F1 << 5 | A_S2); /* umov x17, v31.d[1] */
    a64_word(ctx, 0x4e183c00u | A_F2 << 5 | A_S3); /* umov x15, v30.d[1] */
    a64_word(ctx, 0x9b007c00u | A_S3 << 16 | A_S2 << 5 | A_S4); /* mul x14, x17, x15 */
    a64_word(ctx, 0xf9000400u | A_S1 << 5 | A_S4); /* str x14, [x16, #8] */
    return;
  }
  uint32_t insn = 0;
  if (fl) {
    if (op == DYN_OP_ADD) insn = 0x4e20d400u | fsz << 22;
    else if (op == DYN_OP_SUB) insn = 0x4ea0d400u | fsz << 22;
    else if (op == DYN_OP_MUL) insn = 0x6e20dc00u | fsz << 22;
    else insn = 0x6e20fc00u | fsz << 22; /* fdiv */
  } else {
    if (op == DYN_OP_ADD) insn = 0x4e208400u | sz << 22;
    else if (op == DYN_OP_SUB) insn = 0x6e208400u | sz << 22;
    else if (op == DYN_OP_MUL) insn = 0x4e209c00u | sz << 22;
    else if (op == DYN_OP_BIT_AND) insn = 0x4e201c00u;
    else if (op == DYN_OP_BIT_OR) insn = 0x4ea01c00u;
    else insn = 0x6e201c00u; /* eor */
  }
  a64_word(ctx, insn | A_F2 << 16 | A_F1 << 5 | A_F1);
  a64_word(ctx, 0x3d800000u | imm12 << 10 | A_S1 << 5 | A_F1);
}

static void a64s_simd(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  DynType vtype = (DynType)ssa_aux(e->s, v);
  DynOperator op = (DynOperator)ssa_aux2(e->s, v);
  unsigned n = v->c >= 0 ? 3u : 2u;
  SsaMove moves[3] = {ssa_source(e, v->a), ssa_source(e, v->b),
                      v->c >= 0 ? ssa_source(e, v->c) : (SsaMove){0}};
  unsigned regs[3] = {A_S1, A_S2, A_S3};
  for (unsigned i = 0; i < n; ++i) {
    moves[i].dst_kind = L_REG; moves[i].dst = regs[i]; moves[i].cls = SC_INT;
  }
  ssa_parallel(e, moves, n);
  a64s_simd_half(ctx, vtype, op, 0);
}

static void a64s_simd_cmp_half(BackendContext *ctx, DynType vtype, unsigned imm12, unsigned dst_v) {
  DynType elem = dyn_simd_elem(vtype);
  bool fl = dyn_simd_is_float(vtype);
  unsigned fsz = elem == DYN_TYPE_F64 ? 1u : 0u;
  a64_word(ctx, 0x3dc00000u | imm12 << 10 | A_S1 << 5 | A_F1);
  a64_word(ctx, 0x3dc00000u | imm12 << 10 | A_S2 << 5 | A_F2);
  uint32_t insn = fl ? (0x4e20e400u | fsz << 22) : 0x6e208c00u; /* fcmeq / cmeq.16b */
  a64_word(ctx, insn | A_F2 << 16 | A_F1 << 5 | dst_v);
}

static void a64s_simd_cmp(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  DynType vtype = (DynType)ssa_aux(e->s, v);
  DynOperator op = (DynOperator)ssa_aux2(e->s, v);
  SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
  moves[0].dst_kind = L_REG; moves[0].dst = A_S1; moves[0].cls = SC_INT;
  moves[1].dst_kind = L_REG; moves[1].dst = A_S2; moves[1].cls = SC_INT;
  ssa_parallel(e, moves, 2);
  a64s_simd_cmp_half(ctx, vtype, 0, A_F3);
  a64_word(ctx, 0x6e31a800u | A_F3 << 5 | A_F1); /* uminv b31, v29.16b */
  a64_word(ctx, 0x0e013c00u | A_F1 << 5 | A_S4); /* umov w14, v31.b[0] */
  a64_word(ctx, 0x7103fc1fu | A_S4 << 5);        /* cmp w14, #0xff */
  unsigned d = a64s_target(e, v);
  unsigned cond = op == DYN_OP_NE ? 1u : 0u; /* ne=1, eq=0 */
  a64_word(ctx, 0x9a9f07e0u | (cond ^ 1u) << 12 | d); /* cset xd, eq/ne */
  a64s_put(e, v, d);
}

static void a64s_vop(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  DynType vtype = (DynType)ssa_aux(e->s, v);
  int64_t op_raw = ssa_aux2(e->s, v);
  DynOperator op = (DynOperator)op_raw;
  DynType elem = dyn_simd_elem(vtype);
  bool fl = dyn_simd_is_float(vtype);
  unsigned ebytes = dyn_simd_bytes(vtype) / dyn_simd_lanes(vtype);
  unsigned sz = ebytes == 1 ? 0u : ebytes == 2 ? 1u : ebytes == 4 ? 2u : 3u;
  unsigned fsz = elem == DYN_TYPE_F64 ? 1u : 0u;
  unsigned d = a64s_target(e, v);
  if (op_raw == -1) {
    unsigned vd = a64s_v(d);
    if (fl) {
      unsigned ra = a64s_get(e, v->a, X_XMM0 + A_F1);
      unsigned va = a64s_v(ra);
      a64_word(ctx, (elem == DYN_TYPE_F64 ? 0x4e080400u : 0x4e040400u) | va << 5 | vd); /* dup vd, va[0] */
    } else {
      unsigned ra = a64s_get(e, v->a, A_S1);
      uint32_t imm5 = ebytes == 1 ? 1u : ebytes == 2 ? 2u : ebytes == 4 ? 4u : 8u;
      a64_word(ctx, 0x4e000c00u | imm5 << 16 | ra << 5 | vd); /* dup vd.<T>, w/x(ra) */
    }
    a64s_put(e, v, d);
    return;
  }
  unsigned ra = a64s_get(e, v->a, X_XMM0 + A_F1);
  unsigned va = a64s_v(ra);
  if ((int)op >= 64) {
    int sop = ((int)op & 0xff) - 64; /* 0..10, 11=MOVEMASK, 12=SHUF_BYTES, 13=SWIZZLE, 14=SHUFPS, 15=HADD, 16=HMIN, 17=HMAX, 18=DOT */
    uint8_t shuf_imm = (uint8_t)(((uint64_t)op >> 8) & 0xffu);
    if (sop == 11) { /* MOVEMASK -> GPR d */
      if (ebytes == 1) {
        a64_word(ctx, 0x4f090400u | va << 5 | A_F1); /* sshr vF1.16b, va.16b, #7 */
        a64s_immediate(ctx, A_S1, UINT64_C(0x8040201008040201));
        a64_word(ctx, 0x4e080c00u | A_S1 << 5 | A_F2); /* dup vF2.2d, xS1 */
        a64_word(ctx, 0x4e201c00u | A_F2 << 16 | A_F1 << 5 | A_F1); /* and vF1.16b, vF1.16b, vF2.16b */
        a64_word(ctx, 0x6e004000u | A_F1 << 16 | A_F1 << 5 | A_F2); /* ext vF2.16b, vF1.16b, vF1.16b, #8 */
        a64_word(ctx, 0x0e31b800u | A_F1 << 5 | A_F1); /* addv bF1, vF1.8b */
        a64_word(ctx, 0x0e31b800u | A_F2 << 5 | A_F2); /* addv bF2, vF2.8b */
        a64_word(ctx, 0x0e013c00u | A_F1 << 5 | A_S1); /* umov wS1, vF1.b[0] */
        a64_word(ctx, 0x0e013c00u | A_F2 << 5 | A_S2); /* umov wS2, vF2.b[0] */
        a64_word(ctx, 0x2a002000u | A_S2 << 16 | A_S1 << 5 | d); /* orr wd, wS1, wS2, lsl #8 */
      } else if (ebytes == 4) {
        a64_word(ctx, 0x4f210400u | va << 5 | A_F1); /* sshr vF1.4s, va.4s, #31 */
        a64s_immediate(ctx, A_S1, UINT64_C(0x0000000200000001));
        a64s_immediate(ctx, A_S2, UINT64_C(0x0000000800000004));
        a64_word(ctx, 0x9e670000u | A_S1 << 5 | A_F2); /* fmov dF2, xS1 */
        a64_word(ctx, 0x4e181c00u | A_S2 << 5 | A_F2); /* ins vF2.d[1], xS2 */
        a64_word(ctx, 0x4e201c00u | A_F2 << 16 | A_F1 << 5 | A_F1); /* and */
        a64_word(ctx, 0x4eb1b800u | A_F1 << 5 | A_F1); /* addv sF1, vF1.4s */
        a64_word(ctx, 0x0e043c00u | A_F1 << 5 | d);    /* umov wd, vF1.s[0] */
      } else {
        a64_word(ctx, 0x9e660000u | va << 5 | A_S1); /* fmov xS1, dA */
        a64_word(ctx, 0x4e183c00u | va << 5 | A_S2); /* umov xS2, vA.d[1] */
        a64_word(ctx, 0xd37ffc00u | A_S1 << 5 | A_S1); /* lsr xS1, xS1, #63 */
        a64_word(ctx, 0xd37ffc00u | A_S2 << 5 | A_S2); /* lsr xS2, xS2, #63 */
        a64_word(ctx, 0x2a000400u | A_S2 << 16 | A_S1 << 5 | d); /* orr wd, wS1, wS2, lsl #1 */
      }
      a64s_put(e, v, d);
      return;
    }
    if (sop == 15 || sop == 16 || sop == 17 || sop == 18) { /* HADD / HMIN / HMAX / DOT */
      unsigned src_v = va;
      if (sop == 18) {
        unsigned rb = a64s_get(e, v->b, X_XMM0 + A_F2);
        unsigned vb = a64s_v(rb);
        a64_word(ctx, (0x6e20dc00u | fsz << 22) | vb << 16 | va << 5 | A_F1); /* fmul vF1, va, vb */
        src_v = A_F1;
      }
      if (elem == DYN_TYPE_F32) {
        unsigned vd = a64s_v(d);
        if (sop == 15 || sop == 18) {
          a64_word(ctx, 0x6e20d400u | src_v << 16 | src_v << 5 | A_F1); /* faddp vF1.4s, src, src */
          a64_word(ctx, 0x7e30d800u | A_F1 << 5 | vd);                   /* faddp sD, vF1.2s */
        } else if (sop == 16) {
          a64_word(ctx, 0x6eb0f800u | src_v << 5 | vd); /* fminv sD, src.4s */
        } else {
          a64_word(ctx, 0x6e30f800u | src_v << 5 | vd); /* fmaxv sD, src.4s */
        }
      } else if (elem == DYN_TYPE_F64) {
        unsigned vd = a64s_v(d);
        uint32_t insn = (sop == 15 || sop == 18) ? 0x7e70d800u : sop == 16 ? 0x7ef0f800u : 0x7e70f800u;
        a64_word(ctx, insn | src_v << 5 | vd); /* faddp / fminp / fmaxp dD, src.2d */
      } else { /* i32x4 / u32x4 -> GPR d */
        uint32_t insn = sop == 15 ? 0x4eb1b800u
                      : vtype == DYN_TYPE_I32X4 ? (sop == 16 ? 0x4eb1a800u : 0x4eb0a800u)
                                                : (sop == 16 ? 0x6eb1a800u : 0x6eb0a800u);
        a64_word(ctx, insn | src_v << 5 | A_F1); /* addv / sminv / smaxv / uminv / umaxv sF1, src.4s */
        if (vtype == DYN_TYPE_I32X4)
          a64_word(ctx, 0x4e042c00u | A_F1 << 5 | d); /* smov xd, vF1.s[0] */
        else
          a64_word(ctx, 0x0e043c00u | A_F1 << 5 | d); /* umov wd, vF1.s[0] */
      }
      a64s_put(e, v, d);
      return;
    }
    unsigned vd = a64s_v(d);
    if (sop == 12) { /* SHUFFLE_BYTES: tbl with idx & 0x8f */
      unsigned rb = a64s_get(e, v->b, X_XMM0 + A_F2);
      unsigned vb = a64s_v(rb);
      a64_word(ctx, 0x4f04e5e0u | A_F3); /* movi vF3.16b, #0x8f */
      a64_word(ctx, 0x4e201c00u | A_F3 << 16 | vb << 5 | A_F2); /* and vF2.16b, vb.16b, vF3.16b */
      a64_word(ctx, 0x4e000000u | A_F2 << 16 | va << 5 | vd);   /* tbl vd.16b, {va.16b}, vF2.16b */
      a64s_put(e, v, d);
      return;
    }
    if (sop == 13 || sop == 14) { /* SWIZZLE / SHUFPS via TBL */
      uint64_t lo = 0, hi = 0;
      for (unsigned lane = 0; lane < 4; ++lane) {
        unsigned src_lane = (shuf_imm >> (lane * 2)) & 3u;
        uint64_t b = (uint64_t)(src_lane * 4u) | ((uint64_t)(src_lane * 4u + 1u) << 8) |
                     ((uint64_t)(src_lane * 4u + 2u) << 16) | ((uint64_t)(src_lane * 4u + 3u) << 24);
        if (lane < 2) lo |= b << (lane * 32u);
        else hi |= b << ((lane - 2u) * 32u);
      }
      if (sop == 13) {
        a64s_immediate(ctx, A_S1, lo);
        a64s_immediate(ctx, A_S2, hi);
        a64_word(ctx, 0x9e670000u | A_S1 << 5 | A_F2); /* fmov dF2, xS1 */
        a64_word(ctx, 0x4e181c00u | A_S2 << 5 | A_F2); /* ins vF2.d[1], xS2 */
        a64_word(ctx, 0x4e000000u | A_F2 << 16 | va << 5 | vd); /* tbl vd.16b, {va.16b}, vF2.16b */
      } else {
        unsigned rb = a64s_get(e, v->b, X_XMM0 + A_F3);
        unsigned vb = a64s_v(rb);
        a64s_immediate(ctx, A_S1, lo);
        a64s_immediate(ctx, A_S2, UINT64_C(0xffffffffffffffff));
        a64_word(ctx, 0x9e670000u | A_S1 << 5 | A_F2);
        a64_word(ctx, 0x4e181c00u | A_S2 << 5 | A_F2);
        a64_word(ctx, 0x4e000000u | A_F2 << 16 | va << 5 | A_F1); /* vF1 = low 2 lanes from va */
        a64s_immediate(ctx, A_S1, UINT64_C(0xffffffffffffffff));
        a64s_immediate(ctx, A_S2, hi);
        a64_word(ctx, 0x9e670000u | A_S1 << 5 | A_F2);
        a64_word(ctx, 0x4e181c00u | A_S2 << 5 | A_F2);
        a64_word(ctx, 0x4e000000u | A_F2 << 16 | vb << 5 | A_F2); /* vF2 = high 2 lanes from vb */
        a64_word(ctx, 0x4ea01c00u | A_F2 << 16 | A_F1 << 5 | vd); /* orr vd.16b, vF1.16b, vF2.16b */
      }
      a64s_put(e, v, d);
      return;
    }
    if (sop == 21) { /* ROTL16_U32X4: rev32 vd.8h, va.8h */
      a64_word(ctx, 0x6e600800u | (va << 5) | vd);
      a64s_put(e, v, d);
      return;
    }
    if (sop == 19 || sop == 20) { /* SHL_IMM / SHR_IMM */
      if (shuf_imm == 0) {
        if (vd != va) a64_word(ctx, 0x4ea01c00u | va << 16 | va << 5 | vd);
      } else if (sop == 19) {
        uint32_t imm7 = (ebytes * 8u) + (uint32_t)shuf_imm;
        a64_word(ctx, 0x4f005400u | (imm7 << 16) | (va << 5) | vd); /* shl vd, va, #imm */
      } else {
        uint32_t imm7 = (ebytes * 16u) - (uint32_t)shuf_imm;
        uint32_t base = dyn_simd_is_signed(vtype) ? 0x4f000400u : 0x6f000400u; /* sshr / ushr */
        a64_word(ctx, base | (imm7 << 16) | (va << 5) | vd);
      }
      a64s_put(e, v, d);
      return;
    }
    if (sop == 3) { /* fsqrt */
      a64_word(ctx, 0x6ea1f800u | fsz << 22 | va << 5 | vd);
      a64s_put(e, v, d);
      return;
    }
    if (sop == 2) { /* fabs / abs */
      if (fl) a64_word(ctx, 0x4ea0f800u | fsz << 22 | va << 5 | vd);
      else a64_word(ctx, 0x4e20b800u | sz << 22 | va << 5 | vd);
      a64s_put(e, v, d);
      return;
    }
    unsigned rb = a64s_get(e, v->b, X_XMM0 + A_F2);
    unsigned vb = a64s_v(rb);
    if (sop == 9) { /* FMA: a * b + c */
      unsigned rc = a64s_get(e, v->c, X_XMM0 + A_F3);
      unsigned vc = a64s_v(rc);
      if (vd == vc) {
        a64_word(ctx, (0x4e20cc00u | fsz << 22) | vb << 16 | va << 5 | vd); /* fmla vd, va, vb */
      } else if (vd != va && vd != vb) {
        a64_word(ctx, 0x4ea01c00u | vc << 16 | vc << 5 | vd); /* mov vd.16b, vc.16b */
        a64_word(ctx, (0x4e20cc00u | fsz << 22) | vb << 16 | va << 5 | vd);
      } else {
        if (vc != A_F3) a64_word(ctx, 0x4ea01c00u | vc << 16 | vc << 5 | A_F3);
        a64_word(ctx, (0x4e20cc00u | fsz << 22) | vb << 16 | va << 5 | A_F3);
        a64_word(ctx, 0x4ea01c00u | A_F3 << 16 | A_F3 << 5 | vd);
      }
      a64s_put(e, v, d);
      return;
    }
    if (sop == 10) { /* SELECT: bsl mask, a, b (va=mask, vb=a, vc=b) */
      unsigned rc = a64s_get(e, v->c, X_XMM0 + A_F3);
      unsigned vc = a64s_v(rc);
      if (vd == va) {
        a64_word(ctx, 0x6e601c00u | vc << 16 | vb << 5 | vd); /* bsl vd.16b, vb.16b, vc.16b */
      } else if (vd != vb && vd != vc) {
        a64_word(ctx, 0x4ea01c00u | va << 16 | va << 5 | vd);
        a64_word(ctx, 0x6e601c00u | vc << 16 | vb << 5 | vd);
      } else {
        if (va != A_F1) a64_word(ctx, 0x4ea01c00u | va << 16 | va << 5 | A_F1);
        a64_word(ctx, 0x6e601c00u | vc << 16 | vb << 5 | A_F1);
        a64_word(ctx, 0x4ea01c00u | A_F1 << 16 | A_F1 << 5 | vd);
      }
      a64s_put(e, v, d);
      return;
    }
    uint32_t insn = 0;
    unsigned rn = va, rm = vb;
    if (sop == 0 || sop == 1) {
      if (fl) insn = (sop == 0 ? 0x4ea0f400u : 0x4e20f400u) | fsz << 22;
      else if (dyn_simd_is_signed(vtype)) insn = (sop == 0 ? 0x4e206c00u : 0x4e206400u) | sz << 22;
      else insn = (sop == 0 ? 0x6e206c00u : 0x6e206400u) | sz << 22;
    } else if (fl) {
      if (sop == 4) insn = 0x4e20e400u | fsz << 22;
      else if (sop == 7) insn = 0x6ea0e400u | fsz << 22;
      else if (sop == 8) insn = 0x6e20e400u | fsz << 22;
      else if (sop == 5) { insn = 0x6ea0e400u | fsz << 22; rn = vb; rm = va; }
      else { insn = 0x6e20e400u | fsz << 22; rn = vb; rm = va; }
    } else {
      if (sop == 4) insn = 0x6e208c00u | sz << 22;
      else if (sop == 7) insn = 0x4e203400u | sz << 22;
      else if (sop == 8) insn = 0x4e203c00u | sz << 22;
      else if (sop == 5) { insn = 0x4e203400u | sz << 22; rn = vb; rm = va; }
      else { insn = 0x4e203c00u | sz << 22; rn = vb; rm = va; }
    }
    a64_word(ctx, insn | rm << 16 | rn << 5 | vd);
    a64s_put(e, v, d);
    return;
  }
  unsigned vd = a64s_v(d);
  if (op == DYN_OP_BIT_NOT) {
    a64_word(ctx, 0x6e205800u | va << 5 | vd); /* mvn vd.16b, va.16b */
    a64s_put(e, v, d);
    return;
  }
  if (op == DYN_OP_NEG) {
    if (fl) a64_word(ctx, 0x6ea0f800u | fsz << 22 | va << 5 | vd); /* fneg */
    else a64_word(ctx, 0x6e20b800u | sz << 22 | va << 5 | vd);     /* neg */
    a64s_put(e, v, d);
    return;
  }
  unsigned rb = a64s_get(e, v->b, X_XMM0 + A_F2);
  unsigned vb = a64s_v(rb);
  uint32_t insn = 0;
  if (fl) {
    if (op == DYN_OP_ADD) insn = 0x4e20d400u | fsz << 22;
    else if (op == DYN_OP_SUB) insn = 0x4ea0d400u | fsz << 22;
    else if (op == DYN_OP_MUL) insn = 0x6e20dc00u | fsz << 22;
    else insn = 0x6e20fc00u | fsz << 22; /* fdiv */
  } else {
    if (op == DYN_OP_ADD) insn = 0x4e208400u | sz << 22;
    else if (op == DYN_OP_SUB) insn = 0x6e208400u | sz << 22;
    else if (op == DYN_OP_MUL) insn = 0x4e209c00u | sz << 22;
    else if (op == DYN_OP_BIT_AND) insn = 0x4e201c00u;
    else if (op == DYN_OP_BIT_OR) insn = 0x4ea01c00u;
    else insn = 0x6e201c00u; /* eor */
  }
  a64_word(ctx, insn | vb << 16 | va << 5 | vd);
  a64s_put(e, v, d);
}

void a64s_emit_value(SsaEmit *e, SsaBlock *block, int32_t *cur) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  uint32_t id = (uint32_t)*cur;
  SsaValue *v = &s->values[id];
  e->check_origin = ssa_check_origin(s, (uint32_t)(v - s->values));
  e->check_pos = ssa_value_pos(s, id);
  if (v->dead && v->op != SO_CALL) return;
  unsigned d;
  uint64_t c;
  switch (v->op) {
  case SO_CONST:
    if (ssa_located(s, v)) {
      d = a64s_target(e, v);
      if (v->cls == SC_V128 && !ssa_aux(s, v)) a64s_zero_v128(ctx, d);
      else a64s_immediate(ctx, d, (uint64_t)ssa_aux(s, v));
      a64s_put(e, v, d);
    }
    return;
  case SO_RESULT:
    if (s->values[v->a].block != v->block) {
      SsaMove moves[4]; uint32_t n = 0;
      int32_t at = *cur, last = at;
      while (at >= 0 && s->values[at].op == SO_RESULT) {
        if (n < 4) {
          SsaValue *r = &s->values[at];
          if (!r->dead && (ssa_vreg(s, r) >= 0 || ssa_vslot(s, r) >= 0)) {
            SsaMove move = {.src_kind = L_REG, .src = ssa_result_register(ctx, ssa_aux(s, r)), .cls = r->cls};
            ssa_destination(e, &move, at);
            moves[n++] = move;
          }
        }
        last = at;
        at = s->val_links[at].next;
      }
      ssa_parallel(e, moves, n);
      *cur = last;
    }
    return;
  case SO_FRAME: case SO_PHI: case SO_PARAM: case SO_COPY:
    return;
  case SO_ADD: case SO_SUB:
    if (!v->w32 && ssa_is_const(s, v->b, &c) && (c < 4096 || 0 - c < 4096)) {
      d = a64s_target(e, v);
      int64_t n = v->op == SO_ADD ? (int64_t)c : -(int64_t)c;
      a64s_add_immediate(ctx, d, a64s_get(e, v->a, A_S1), n);
      a64s_put(e, v, d);
      return;
    }
    a64s_binary(e, v, v->op == SO_ADD ? 0x8b000000u : 0xcb000000u);
    return;
  case SO_AND: case SO_OR: case SO_XOR: {
    if (v->op == SO_AND && v->fused) return;
    uint64_t mask = 0;
    if (!v->w32 && ssa_is_const(s, v->b, &mask) && mask != 0 && mask != UINT64_MAX) {
      uint64_t starts = mask & ~((mask << 1) | (mask >> 63));
      if (starts && (starts & (starts - 1)) == 0) {
        unsigned r = (unsigned)__builtin_ctzll(starts);
        unsigned ones = (unsigned)__builtin_popcountll(mask);
        unsigned immr = (64u - r) & 63u;
        unsigned imms = ones - 1u;
        uint32_t imm = (1u << 22) | (immr << 16) | (imms << 10);
        uint32_t opc = v->op == SO_AND ? 0x92000000u : v->op == SO_OR ? 0xb2000000u : 0xd2000000u;
        d = a64s_target(e, v);
        unsigned ra = a64s_get(e, v->a, A_S1);
        a64_word(ctx, opc | imm | ra << 5 | d);
        a64s_put(e, v, d);
        return;
      }
    }
    a64s_binary(e, v, v->op == SO_AND ? 0x8a000000u : v->op == SO_OR ? 0xaa000000u : 0xca000000u);
    return;
  }
  case SO_MUL: a64s_binary(e, v, 0x9b007c00u); return;
  case SO_MULH: a64s_binary(e, v, ssa_aux2(s, v) ? 0x9b407c00u : 0x9bc07c00u); return;
  case SO_ADDO: case SO_SUBO: {
    d = a64s_target(e, v);
    unsigned ra = a64s_get(e, v->a, A_S1), rb = a64s_get(e, v->b, A_S2);
    uint32_t op = v->op == SO_ADDO ? 0xab000000u : 0xeb000000u;
    if (v->w32) op &= ~0x80000000u;
    a64_word(ctx, op | rb << 16 | ra << 5 | d);
    /* Failure: signed overflow (vs), unsigned carry out (hs) or borrow (lo). */
    a64s_fail(e, ssa_aux2(s, v) ? 6 : v->op == SO_ADDO ? 2 : 3, GUARD_OVERFLOW);
    a64s_put(e, v, d);
    return;
  }
  case SO_MULO: {
    int32_t mvar = -1; unsigned mshift = 0;
    if (ssa_u64_pow2_mul(s, v, &mvar, &mshift)) {
      /* Unsigned checked multiply by 2^k overflows iff top k bits are non-zero. */
      d = a64s_target(e, v);
      unsigned ra = a64s_get(e, mvar, A_S1);
      a64_word(ctx, 0xd340fc00u | ((64u - mshift) << 16) | (ra << 5) | A_S3); /* lsr x15, ra, #(64 - mshift) */
      a64_word(ctx, 0xf100001fu | (A_S3 << 5));                               /* cmp x15, #0 */
      a64s_fail(e, 1, GUARD_OVERFLOW);                                        /* b.ne overflow */
      a64_word(ctx, 0xd3400000u | ((64u - mshift) << 16) | ((63u - mshift) << 10) | (ra << 5) | d); /* lsl d, ra, #mshift */
      a64s_put(e, v, d);
      return;
    }
    d = a64s_target(e, v);
    unsigned ra = a64s_get(e, v->a, A_S1), rb = a64s_get(e, v->b, A_S2);
    a64_word(ctx, (ssa_aux2(s, v) ? 0x9b407c00u : 0x9bc07c00u) | rb << 16 | ra << 5 | A_S3); /* high half */
    a64_word(ctx, 0x9b007c00u | rb << 16 | ra << 5 | d);
    if (ssa_aux2(s, v)) a64_word(ctx, 0xeb80fc1fu | d << 16 | A_S3 << 5); /* cmp x15, d, asr #63 */
    else a64_word(ctx, 0xf100001fu | A_S3 << 5);
    a64s_fail(e, 1, GUARD_OVERFLOW);
    a64s_put(e, v, d);
    return;
  }
  case SO_SHL: case SO_SHR: case SO_SAR:
    d = a64s_target(e, v);
    if (ssa_is_const(s, v->b, &c)) {
      unsigned n = a64s_get(e, v->a, A_S1), amount = (unsigned)(c & 63);
      if (v->rotate && v->w32) a64_word(ctx, 0x13800000u | n << 16 | (amount & 31) << 10 | n << 5 | d); /* ror wd, wn, #c (extr) */
      else if (v->rotate) a64_word(ctx, 0x93c00000u | n << 16 | amount << 10 | n << 5 | d); /* ror xd, xn, #c (extr) */
      else if (v->w32 && v->op == SO_SHL)
        a64_word(ctx, 0x53000000u | ((32 - amount) & 31) << 16 | (31 - (amount & 31)) << 10 | n << 5 | d); /* lsl wd */
      else if (v->op == SO_SHL) a64_word(ctx, 0xd3400000u | ((64 - amount) & 63) << 16 | (63 - amount) << 10 | n << 5 | d);
      else a64_word(ctx, (v->op == SO_SHR ? 0xd340fc00u : 0x9340fc00u) | amount << 16 | n << 5 | d);
      a64s_put(e, v, d);
      return;
    }
    a64s_binary(e, v, v->op == SO_SHL ? 0x9ac02000u : v->op == SO_SHR ? 0x9ac02400u : 0x9ac02800u);
    return;
  case SO_DIV: case SO_REM: {
    d = a64s_target(e, v);
    unsigned ra = a64s_get(e, v->a, A_S1), rb = a64s_get(e, v->b, A_S2);
    uint32_t wbit = (!ssa_aux2(s, v) && v->w32) ? 0u : 0x80000000u;
    if (v->op == SO_DIV) a64_word(ctx, (wbit | (ssa_aux2(s, v) ? 0x1ac00c00u : 0x1ac00800u)) | rb << 16 | ra << 5 | d);
    else {
      a64_word(ctx, (wbit | (ssa_aux2(s, v) ? 0x1ac00c00u : 0x1ac00800u)) | rb << 16 | ra << 5 | A_S3);
      a64_word(ctx, (wbit | 0x1b008000u) | rb << 16 | ra << 10 | A_S3 << 5 | d); /* msub d, r15, b, a */
    }
    a64s_put(e, v, d);
    return;
  }
  case SO_NEG: case SO_NOT:
    d = a64s_target(e, v);
    a64_word(ctx, ((v->op == SO_NEG ? 0xcb0003e0u : 0xaa2003e0u) & (v->w32 ? ~0x80000000u : ~0u)) |
                  a64s_get(e, v->a, A_S1) << 16 | d);
    a64s_put(e, v, d);
    return;
  case SO_BSWAP:
    d = a64s_target(e, v);
    a64_word(ctx, (ssa_aux(s, v) == 64 ? 0xdac00c00u : 0x5ac00800u) | a64s_get(e, v->a, A_S1) << 5 | d);
    a64s_put(e, v, d);
    return;
  case SO_BITOP: {
    uint32_t kind = (uint32_t)ssa_aux(s, v);
    unsigned bw = (unsigned)ssa_aux2(s, v);
    d = a64s_target(e, v);
    unsigned ra = a64s_get(e, v->a, A_S1);
    if (bw < 32) {
      a64s_extend(ctx, A_S1, ra, bw, false);
      ra = A_S1;
    }
    if (kind == DYN_MATH_INTRINSIC_CLZ) {
      a64_word(ctx, (bw == 64 ? 0xdac01000u : 0x5ac01000u) | ra << 5 | d); /* clz */
      if (bw < 32)
        a64_word(ctx, 0x51000000u | ((32u - bw) << 10) | d << 5 | d);       /* sub wd, wd, #(32-W) */
    } else if (kind == DYN_MATH_INTRINSIC_CTZ) {
      if (bw < 32) {
        a64s_immediate(ctx, A_S2, (uint64_t)(1u << bw));
        a64_word(ctx, 0x2a000000u | A_S2 << 16 | ra << 5 | A_S1);           /* orr ws1, wra, ws2 */
        ra = A_S1;
      }
      a64_word(ctx, (bw == 64 ? 0xdac00000u : 0x5ac00000u) | ra << 5 | d);  /* rbit */
      a64_word(ctx, (bw == 64 ? 0xdac01000u : 0x5ac01000u) | d << 5 | d);   /* clz */
    } else {
      if (bw == 32) {
        a64_word(ctx, 0x2a0003e0u | ra << 16 | A_S1);                       /* mov ws1, wra (zero-ext 64) */
        ra = A_S1;
      }
      a64_word(ctx, 0x9e670000u | ra << 5 | A_F1);                          /* fmov d(F1), x(ra) */
      a64_word(ctx, 0x0e205800u | A_F1 << 5 | A_F1);                        /* cnt v(F1).8b, v(F1).8b */
      a64_word(ctx, 0x0e31b800u | A_F1 << 5 | A_F1);                        /* addv b(F1), v(F1).8b */
      a64_word(ctx, 0x0e013c00u | A_F1 << 5 | d);                           /* umov wd, v(F1).b[0] */
    }
    a64s_put(e, v, d);
    return;
  }
  case SO_EXT:
    d = a64s_target(e, v);
    a64s_extend(ctx, d, a64s_get(e, v->a, A_S1), (unsigned)ssa_aux(s, v), ssa_aux2(s, v) != 0);
    a64s_put(e, v, d);
    return;
  case SO_SELECT: {
    /* d = a ? b : c: compare with zero, then CSEL. */
    /* The comparison (fused into the select, or against zero) comes first:
       operand loads leave the flags alone, but a slot load far from the
       frame pointer computes its address in x15, so the true value is
       loaded last into x15 itself and the false value before it into x14. */
    unsigned code = 1; /* ne */
    SsaValue *c = &s->values[v->a];
    if (c->fused && c->op == SO_CMP) {
      if (e->flags_cmp == v->a) code = a64_cond[e->flags_cond];
      else {
        Cond cond = a64s_compare(e, c->a, c->b, (Cond)c->cond, c->w32);
        e->flags_cmp = v->a;
        e->flags_cond = cond;
        code = a64_cond[cond];
      }
    } else if (c->fused && c->op == SO_FCMP) {
      static const unsigned char fcodes[] = {0, 1, 4, 9, 12, 10}; /* eq ne mi ls gt ge */
      bool f32 = s->values[c->a].cls == SC_F32;
      unsigned fra = a64s_get(e, c->a, X_XMM0 + A_F1), frb = a64s_get(e, c->b, X_XMM0 + A_F2);
      a64_word(ctx, (f32 ? 0x1e202000u : 0x1e602000u) | a64s_v(frb) << 16 | a64s_v(fra) << 5);
      e->flags_cmp = -1;
      code = fcodes[ssa_aux(s, c)];
    } else {
      e->flags_cmp = -1;
      a64_word(ctx, 0xf100001fu | a64s_get(e, v->a, A_S1) << 5);     /* cmp rc, #0 */
    }
    if (v->cls == SC_F32 || v->cls == SC_F64) {
      unsigned rf = a64s_v(a64s_get(e, v->c, X_XMM0 + A_F2));
      unsigned rt = a64s_v(a64s_get(e, v->b, X_XMM0 + A_F1));
      d = a64s_target(e, v);
      a64_word(ctx, 0x1e200c00u | (v->cls == SC_F64 ? 1u << 22 : 0) | rf << 16 | code << 12 | rt << 5 | a64s_v(d)); /* fcsel */
      a64s_put(e, v, d);
      return;
    }
    unsigned rf = a64s_get(e, v->c, A_S4);
    unsigned rt = a64s_get(e, v->b, A_S3);
    d = a64s_target(e, v);
    a64_word(ctx, 0x9a800000u | rf << 16 | code << 12 | rt << 5 | d);   /* csel d, rt, rf, cond */
    a64s_put(e, v, d);
    return;
  }
  case SO_CMP: {
    if (v->fused) return;
    Cond cond = a64s_compare(e, v->a, v->b, (Cond)v->cond, v->w32);
    d = a64s_target(e, v);
    a64s_cset(ctx, d, a64_cond[cond]);
    a64s_put(e, v, d);
    return;
  }
  case SO_FCMP: {
    if (v->fused) return;
    static const unsigned char codes[] = {0, 1, 4, 9, 12, 10}; /* eq ne mi ls gt ge */
    bool f32 = s->values[v->a].cls == SC_F32;
    unsigned ra = a64s_get(e, v->a, X_XMM0 + A_F1), rb = a64s_get(e, v->b, X_XMM0 + A_F2);
    a64_word(ctx, (f32 ? 0x1e202000u : 0x1e602000u) | a64s_v(rb) << 16 | a64s_v(ra) << 5);
    d = a64s_target(e, v);
    a64s_cset(ctx, d, codes[ssa_aux(s, v)]);
    a64s_put(e, v, d);
    return;
  }
  /* Two f32 lanes in the low 64 bits of a vector register. */
  case SO_VPAIR: {
    unsigned d = a64s_target(e, v), ra = a64s_get(e, v->a, X_XMM0 + A_F1), rb = a64s_get(e, v->b, X_XMM0 + A_F2);
    uint32_t opcode = ssa_aux(s, v) == 0x58 ? 0x0e20d400u : ssa_aux(s, v) == 0x5c ? 0x0ea0d400u : 0x2e20dc00u; /* fadd/fsub/fmul .2s */
    a64_word(e->ctx, opcode | a64s_v(rb) << 16 | a64s_v(ra) << 5 | a64s_v(d));
    a64s_put(e, v, d);
    return;
  }
  case SO_VPACK: {
    unsigned d = a64s_target(e, v), ra = a64s_get(e, v->a, X_XMM0 + A_F1), rb = a64s_get(e, v->b, X_XMM0 + A_F2);
    a64_word(e->ctx, 0x0e803800u | a64s_v(rb) << 16 | a64s_v(ra) << 5 | a64s_v(d)); /* zip1 .2s */
    a64s_put(e, v, d);
    return;
  }
  case SO_VLANE: {
    unsigned d = a64s_target(e, v), ra = a64s_get(e, v->a, X_XMM0 + A_F1);
    if (ssa_aux(s, v) == 0) a64s_mov(e->ctx, d, ra);
    else a64_word(e->ctx, 0x5e0c0400u | a64s_v(ra) << 5 | a64s_v(d)); /* dup s, v.s[1] */
    a64s_put(e, v, d);
    return;
  }
  case SO_VHADD: {
    unsigned d = a64s_target(e, v), ra = a64s_get(e, v->a, X_XMM0 + A_F1);
    a64_word(e->ctx, 0x7e30d800u | a64s_v(ra) << 5 | a64s_v(d)); /* faddp s, v.2s */
    a64s_put(e, v, d);
    return;
  }
  case SO_FADD: a64s_float_binary(e, v, 0x1e602800u); return;
  case SO_FSUB: a64s_float_binary(e, v, 0x1e603800u); return;
  case SO_FMUL: a64s_float_binary(e, v, 0x1e600800u); return;
  case SO_FDIV: a64s_float_binary(e, v, 0x1e601800u); return;
  case SO_MATH: {
    d = a64s_target(e, v);
    unsigned ra = a64s_v(a64s_get(e, v->a, X_XMM0 + A_F1));
    bool f32 = v->cls == SC_F32;
    if (ssa_aux(s, v) == DYN_MATH_INTRINSIC_FMA) {
      unsigned rb = a64s_v(a64s_get(e, v->b, X_XMM0 + A_F2));
      unsigned rc = a64s_v(a64s_get(e, v->c, X_XMM0 + A_F3));
      int64_t mode = ssa_aux2(s, v); /* 0: fmadd (a*b+c), 1: fnmsub (a*b-c), 2: fmsub (c-a*b) */
      uint32_t base = (f32 ? 0x1f000000u : 0x1f400000u) | (mode == 1 ? 0x00208000u : mode == 2 ? 0x00008000u : 0u);
      a64_word(ctx, base | rb << 16 | rc << 10 | ra << 5 | a64s_v(d));
    } else {
      uint32_t opcode = ssa_aux(s, v) == DYN_MATH_INTRINSIC_SQRT ? 0x1e61c000u :
                        ssa_aux(s, v) == DYN_MATH_INTRINSIC_FLOOR ? 0x1e654000u :
                        ssa_aux(s, v) == DYN_MATH_INTRINSIC_CEIL ? 0x1e64c000u :
                        ssa_aux(s, v) == DYN_MATH_INTRINSIC_TRUNC ? 0x1e65c000u :
                        ssa_aux(s, v) == DYN_MATH_INTRINSIC_ROUND ? 0x1e664000u : 0;
      if (!opcode) { ctx->text.failed = true; return; }
      a64_word(ctx, (opcode & ~(f32 ? 0x400000u : 0)) | ra << 5 | a64s_v(d));
    }
    a64s_put(e, v, d);
    return;
  }
  case SO_FNEG:
    d = a64s_target(e, v);
    a64_word(ctx, (v->cls == SC_F32 ? 0x1e214000u : 0x1e614000u) | a64s_v(a64s_get(e, v->a, X_XMM0 + A_F1)) << 5 | a64s_v(d));
    a64s_put(e, v, d);
    return;
  case SO_ITOF:
    d = a64s_target(e, v);
    a64_word(ctx, (v->cls == SC_F32 ? 0x9e220000u : 0x9e620000u) | (ssa_aux(s, v) ? 0x10000u : 0) | a64s_get(e, v->a, A_S1) << 5 | a64s_v(d));
    a64s_put(e, v, d);
    return;
  case SO_FTOI: {
    bool f32 = s->values[v->a].cls == SC_F32;
    d = a64s_target(e, v);
    a64_word(ctx, (f32 ? 0x9e380000u : 0x9e780000u) | (ssa_aux(s, v) ? 0x10000u : 0) | a64s_v(a64s_get(e, v->a, X_XMM0 + A_F1)) << 5 | d);
    a64s_put(e, v, d);
    return;
  }
  case SO_FCVT:
    d = a64s_target(e, v);
    a64_word(ctx, (v->cls == SC_F32 ? 0x1e624000u : 0x1e22c000u) | a64s_v(a64s_get(e, v->a, X_XMM0 + A_F1)) << 5 | a64s_v(d));
    a64s_put(e, v, d);
    return;
  case SO_BITS: {
    d = a64s_target(e, v);
    bool wide = v->cls == SC_F64 || s->values[v->a].cls == SC_F64;
    if (a64s_floating(d)) a64_word(ctx, (wide ? 0x9e670000u : 0x1e270000u) | a64s_get(e, v->a, A_S1) << 5 | a64s_v(d));
    else a64_word(ctx, (wide ? 0x9e660000u : 0x1e260000u) | a64s_v(a64s_get(e, v->a, X_XMM0 + A_F1)) << 5 | d);
    a64s_put(e, v, d);
    return;
  }
  case SO_VLOAD: case SO_VSTORE:
  case SO_VLOAD_VEC: case SO_VSTORE_VEC:
  case SO_LOAD: case SO_STORE: case SO_LEA: {
    if (v->op == SO_LEA && ssa_remat_frame_lea(s, v, NULL)) return;
    SsaMemory m = {A64_FP, -1, v->scale, (int32_t)ssa_aux(s, v)};
    int64_t disp = ssa_aux(s, v);
    int32_t fl_off = 0;
    if (v->a >= 0 && s->values[v->a].op == SO_FRAME) disp += ssa_aux(s, &s->values[v->a]);
    else if (v->a >= 0 && ssa_remat_frame_lea(s, &s->values[v->a], &fl_off)) disp += fl_off;
    else if (v->a >= 0) m.base = (int)a64s_get(e, v->a, A_S1);
    if (v->b >= 0 && ssa_is_const(s, v->b, &c)) disp += (int64_t)c * v->scale;
    else if (v->b >= 0) m.index = (int)a64s_get(e, v->b, A_S2);
    if (disp != (int32_t)disp) { ctx->text.failed = true; return; }
    m.disp = (int32_t)disp;
    if (v->op == SO_VLOAD_VEC) {
      d = a64s_target(e, v);
      a64s_memory(ctx, 128, false, true, false, a64s_v(d), m);
      a64s_put(e, v, d);
      return;
    }
    if (v->op == SO_VSTORE_VEC) {
      unsigned rv = a64s_get(e, v->c, X_XMM0 + A_F1);
      a64s_memory(ctx, 128, false, true, true, a64s_v(rv), m);
      return;
    }
    unsigned bits = ssa_aux2(s, v) & 0xff;
    bool sign = ssa_aux2(s, v) >> 8 & 1, fl = ssa_aux2(s, v) >> 9 & 1;
    if (v->op == SO_LEA) {
      d = a64s_target(e, v);
      if (m.index >= 0) {
        unsigned shift = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
        a64_word(ctx, 0x8b000000u | shift << 10 | (uint32_t)m.index << 16 | (uint32_t)m.base << 5 | d);
        a64s_add_immediate(ctx, d, d, m.disp);
      } else a64s_add_immediate(ctx, d, (unsigned)m.base, m.disp);
      a64s_put(e, v, d);
      return;
    }
    if (v->op == SO_LOAD || v->op == SO_VLOAD) {
      d = a64s_target(e, v);
      a64s_memory(ctx, bits, sign, fl, false, fl ? a64s_v(d) : d, m);
      a64s_put(e, v, d);
      return;
    }
    unsigned rv;
    if (ssa_is_const(s, v->c, &c) && !c && !fl) rv = A_ZR;
    else rv = a64s_get(e, v->c, fl ? X_XMM0 + A_F1 : A_S4);
    a64s_memory(ctx, bits, false, fl, true, fl ? a64s_v(rv) : rv, m);
    return;
  }
  case SO_SYMBOL:
    d = a64s_target(e, v);
    a64s_symbol(e, d, v);
    a64s_put(e, v, d);
    return;
  case SO_THREAD_PTR:
    d = a64s_target(e, v);
    if (ctx->darwin) {
      a64_word(ctx, 0xd53bd060u | d); /* mrs xD, tpidrro_el0 */
      a64_word(ctx, 0xd343fc00u | d << 5 | d); /* lsr xD, xD, #3 (drop CPU id bits) */
    } else if (ctx->winarm64) {
      a64s_mov(ctx, d, 18); /* x18 = TEB */
    } else {
      a64_word(ctx, 0xd53bd040u | d); /* mrs xD, tpidr_el0 */
    }
    a64s_put(e, v, d);
    return;
  case SO_ATOMIC_ADD32: {
    unsigned base = a64s_get(e, v->a, A_S1);
    d = a64s_target(e, v);
    a64s_add_immediate(ctx, A_S4, base, ssa_aux(s, v));
    size_t loop_pc = ctx->text.n;
    a64_word(ctx, 0x885ffc00u | (A_S4 << 5) | A_S1); /* ldaxr w16, [x14] */
    int32_t delta = (int32_t)ssa_aux2(s, v);
    if (delta >= 0 && delta < 4096) {
      a64_word(ctx, 0x11000000u | ((uint32_t)delta << 10) | (A_S1 << 5) | A_S2); /* add w17, w16, #delta */
    } else if (delta > -4096 && delta < 0) {
      a64_word(ctx, 0x51000000u | ((uint32_t)(-delta) << 10) | (A_S1 << 5) | A_S2); /* sub w17, w16, #-delta */
    } else {
      a64s_immediate(ctx, A_S2, (uint64_t)(uint32_t)delta);
      a64_word(ctx, 0x0b000000u | (A_S2 << 16) | (A_S1 << 5) | A_S2); /* add w17, w16, w17 */
    }
    a64_word(ctx, 0x8800fc00u | (A_S3 << 16) | (A_S4 << 5) | A_S2); /* stlxr w15, w17, [x14] */
    int32_t disp_words = (int32_t)((int64_t)loop_pc - (int64_t)ctx->text.n) / 4;
    a64_word(ctx, 0x35000000u | (((uint32_t)disp_words & 0x7ffffu) << 5) | A_S3); /* cbnz w15, loop_pc */
    a64s_mov(ctx, d, A_S1);
    a64s_put(e, v, d);
    return;
  }
  case SO_CHECK: {
    Cond cond = a64s_compare(e, v->a, v->b, (Cond)v->cond, v->w32);
    ssa_check_values(e, v);
    a64s_fail(e, a64_cond[cond] ^ 1, (unsigned)ssa_aux(s, v));
    e->check_values = false;
    return;
  }
  case SO_SIMD: a64s_simd(e, v); return;
  case SO_SIMD_CMP: a64s_simd_cmp(e, v); return;
  case SO_VOP: a64s_vop(e, v); return;
  case SO_VECTOR: {
    /* x14/x15/x16 walk the arrays, x17 counts 16-byte lanes. */
    unsigned bytes = (unsigned)(ssa_aux2(s, v) >> 8), op = (unsigned)(ssa_aux2(s, v) & 0xff);
    a64s_add_immediate(ctx, A_S4, A64_FP, (int32_t)ssa_aux(s, &s->values[v->b]));
    a64s_add_immediate(ctx, A_S3, A64_FP, (int32_t)ssa_aux(s, &s->values[v->c]));
    a64s_add_immediate(ctx, A_S1, A64_FP, (int32_t)ssa_aux(s, &s->values[v->a]));
    a64s_immediate(ctx, A_S2, (uint64_t)ssa_aux(s, v) * bytes / 16);
    size_t begin = ctx->text.n;
    a64_word(ctx, 0x3cc10400u | A_S4 << 5 | A_F2);  /* ldr q30, [x14], #16 */
    a64_word(ctx, 0x3cc10400u | A_S3 << 5 | A_F1);  /* ldr q31, [x15], #16 */
    uint32_t instruction = op == DYN_OP_ADD ? (bytes == 8 ? 0x4ee08400u : 0x4ea08400u)
        : op == DYN_OP_SUB ? (bytes == 8 ? 0x6ee08400u : 0x6ea08400u)
        : op == DYN_OP_BIT_AND ? 0x4e201c00u : op == DYN_OP_BIT_OR ? 0x4ea01c00u : 0x6e201c00u;
    a64_word(ctx, instruction | A_F1 << 16 | A_F2 << 5 | A_F2);
    a64_word(ctx, 0x3c810400u | A_S1 << 5 | A_F2);  /* str q30, [x16], #16 */
    a64_word(ctx, 0xf1000400u | A_S2 << 5 | A_S2);  /* subs x17, x17, #1 */
    a64_word(ctx, 0x54000001u | (uint32_t)(((int64_t)begin - (int64_t)ctx->text.n) / 4 & 0x7ffff) << 5); /* b.ne */
    return;
  }
  case SO_SUM: a64s_sum(e, v); return;
  case SO_AXPY: a64s_axpy(e, v); return;
  case SO_SVECTOR: a64s_svector(e, v); return;
  case SO_VLOOP: a64s_vloop(e, v); return;
  case SO_TRAP: isa_trap(ctx); return;
  case SO_COPYMEM: a64s_copy_memory(e, v); return;
  case SO_ZEROMEM: a64s_zero_memory(e, v); return;
  case SO_FILLMEM: a64s_fill_memory(e, v); return;
  case SO_ASM: ssa_asm_emit(e, v); return;
  case SO_ASM_OUT: return;
  case SO_CALL: ssa_call_emit(e, block, cur); return;
  case SO_PANIC: {
    SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
    moves[0].dst_kind = moves[1].dst_kind = L_REG; moves[0].dst = 0; moves[1].dst = 1;
    moves[0].cls = moves[1].cls = SC_INT;
    ssa_parallel(e, moves, 2);
    if (e->omit_fp) { a64_word(ctx, 0xa9bf7bfdu); a64_word(ctx, 0x910003fdu); } /* stp x29, x30, [sp, #-16]!; mov x29, sp */
    be_runtime_call(ctx, 0);
    isa_trap(ctx);
    return;
  }
  default:
    ctx->text.failed = true;
    return;
  }
}
