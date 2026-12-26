#include "ssa_internal.h"

/* RISC-V64 emission for SSA code generation (included by ssa.inc).

   Register ids: 0-31 are x0-x31, X_XMM0 + n is fn. RISC-V has no condition
   flags: a comparison records its two operand registers and the following
   branch tests them directly. x5-x7 and x28-x31 are emitter scratch (x28 forms large memory addresses), as are
   f29, f30 and f31; x8 (s0) is the frame pointer. */


static bool rvs_floating(unsigned reg) { return reg >= X_XMM0; }
static unsigned rvs_f(unsigned reg) { return reg - X_XMM0; }
static void rvs_mov(BackendContext *ctx, unsigned to, unsigned from) {
  if (to == from) return;
  if (rvs_floating(to) && rvs_floating(from)) rv_r(ctx, 0x53, rvs_f(to), rvs_f(from), rvs_f(from), 0, 0x11); /* fsgnj.d */
  else if (rvs_floating(to)) rv_r(ctx, 0x53, rvs_f(to), from, 0, 0, 0x79);                                /* fmv.d.x */
  else if (rvs_floating(from)) rv_r(ctx, 0x53, to, rvs_f(from), 0, 0, 0x71);                              /* fmv.x.d */
  else rv_move(ctx, to, from);
}
/* Single-precision values sit NaN-boxed in the 64-bit float registers, so
   f32 constants move with fmv.w.x. */
static void rvs_immediate_class(BackendContext *ctx, unsigned reg, uint64_t n, uint8_t cls) {
  if (rvs_floating(reg)) {
    unsigned source = 0;
    if (n) { rv_imm(ctx, R_S4, n); source = R_S4; }
    rv_r(ctx, 0x53, rvs_f(reg), source, 0, 0, cls == SC_F32 ? 0x78 : 0x79);
    return;
  }
  rv_imm(ctx, reg, n);
}
/* rd <- rn + n; rd may equal rn. Large constants go through x7. */
void rvs_add_immediate(BackendContext *ctx, unsigned rd, unsigned rn, int64_t n) {
  if (n >= -2048 && n <= 2047) { if (n || rd != rn) rv_i(ctx, 0x13, rd, rn, n, 0); return; }
  rv_imm(ctx, R_S4, (uint64_t)n);
  rv_r(ctx, 0x33, rd, rn, R_S4, 0, 0);
}
/* Load or store: base + index * scale + disp, through x29 when needed. */
static void rvs_access(BackendContext *ctx, bool store, unsigned bits, bool sign, bool floating, unsigned reg, SsaMemory m) {
  unsigned base = (unsigned)m.base;
  int64_t disp = m.disp;
  if (disp < -2048 || disp > 2047) {
    /* Build the address in x28: rvs_add_immediate would use x7, which may
       hold the stored value. */
    rv_imm(ctx, R_T, (uint64_t)disp);
    rv_r(ctx, 0x33, R_T, R_T, base, 0, 0);
    base = R_T;
    disp = 0;
  }
  if (m.index >= 0) {
    unsigned shift = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
    unsigned index = (unsigned)m.index;
    if (shift) { rv_i(ctx, 0x13, R_S3, index, shift, 1); index = R_S3; }
    rv_r(ctx, 0x33, R_S3, base, index, 0, 0);
    base = R_S3;
  }
  unsigned f3;
  if (floating) f3 = bits == 32 ? 2 : 3;
  else if (store) f3 = bits == 8 ? 0 : bits == 16 ? 1 : bits == 32 ? 2 : 3;
  else f3 = bits == 8 ? (sign ? 0 : 4) : bits == 16 ? (sign ? 1 : 5) : bits == 32 ? (sign ? 2 : 6) : 3;
  rv_memory(ctx, store, floating ? rvs_f(reg) : reg, base, disp, f3, floating);
}
void rvs_slot_access(BackendContext *ctx, bool store, unsigned reg, SsaMemory m) {
  rvs_access(ctx, store, 64, false, rvs_floating(reg), reg, m);
}
static SsaMemory rvs_slot(SsaEmit *e, const SsaValue *v) {
  return (SsaMemory){8, -1, 1, (int32_t)(e->spill_base - 8 * (uint32_t)ssa_vslot(e->s, v))};
}
unsigned rvs_get(SsaEmit *e, int32_t id, unsigned scratch) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  SsaValue *v = &s->values[id];
  bool floating = v->cls == SC_F64 || v->cls == SC_F32;
  if (floating && !rvs_floating(scratch)) scratch = X_XMM0 + R_F1;
  if (v->op == SO_CONST && !ssa_located(e->s, v)) {
    if (!floating && !ssa_aux(s, v)) return 0; /* x0 */
    rvs_immediate_class(ctx, scratch, (uint64_t)ssa_aux(s, v), v->cls);
    return scratch;
  }
  if (v->op == SO_FRAME) { rvs_add_immediate(ctx, scratch, 8, (int32_t)ssa_aux(s, v)); return scratch; }
  int32_t fl_off = 0;
  if (ssa_remat_frame_lea(s, v, &fl_off)) { rvs_add_immediate(ctx, scratch, 8, fl_off); return scratch; }
  int vreg = ssa_reg(e->s, (uint32_t)id);
  if (vreg >= 0) return (unsigned)vreg;
  if (ssa_slot(e->s, (uint32_t)id) < 0) { ctx->text.failed = true; return scratch; }
  rvs_slot_access(ctx, false, scratch, rvs_slot(e, v));
  return scratch;
}
static unsigned rvs_target(SsaEmit *e, const SsaValue *v) {
  int vreg = ssa_vreg(e->s, v);
  if (vreg >= 0) return (unsigned)vreg;
  return v->cls == SC_F64 || v->cls == SC_F32 ? X_XMM0 + R_F1 : R_S1;
}
static void rvs_put(SsaEmit *e, const SsaValue *v, unsigned reg) {
  int vreg = ssa_vreg(e->s, v);
  if (vreg >= 0) { rvs_mov(e->ctx, (unsigned)vreg, reg); return; }
  if (ssa_vslot(e->s, v) >= 0) rvs_slot_access(e->ctx, true, reg, rvs_slot(e, v));
}
void rvs_transfer(SsaEmit *e, uint8_t dst_kind, int64_t dst, uint8_t src_kind, int64_t src, uint8_t cls) {
  BackendContext *ctx = e->ctx;
  bool fl = cls == SC_F64 || cls == SC_F32;
  unsigned reg = dst_kind == L_REG ? (unsigned)dst : fl ? X_XMM0 + R_F2 : R_S2;
  if (src_kind == L_REG) {
    if (dst_kind == L_REG) { rvs_mov(ctx, reg, (unsigned)src); return; }
    reg = (unsigned)src;
  } else if (src_kind == L_CONST) rvs_immediate_class(ctx, reg, (uint64_t)src, cls);
  else if (src_kind == L_FRAME) rvs_add_immediate(ctx, reg, 8, src);
  else rvs_slot_access(ctx, false, reg, (SsaMemory){src_kind == L_SLOT ? 8 : 2, -1, 1, (int32_t)src});
  if (dst_kind == L_REG) return;
  rvs_slot_access(ctx, true, reg, (SsaMemory){dst_kind == L_SLOT ? 8 : 2, -1, 1, (int32_t)dst});
}
/* Branch operands for a condition: registers and funct3, swapping where
   RISC-V only has the mirrored comparison. */
static void rvs_condition(int cond, unsigned a, unsigned b, unsigned *x, unsigned *y, unsigned *f3) {
  *x = a; *y = b;
  switch (cond) {
  case CC_E: *f3 = 0; break;
  case CC_NE: *f3 = 1; break;
  case CC_L: *f3 = 4; break;
  case CC_GE: *f3 = 5; break;
  case CC_B: *f3 = 6; break;
  case CC_AE: *f3 = 7; break;
  case CC_LE: *x = b; *y = a; *f3 = 5; break;
  case CC_G: *x = b; *y = a; *f3 = 4; break;
  case CC_BE: *x = b; *y = a; *f3 = 7; break;
  default: *x = b; *y = a; *f3 = 6; break; /* CC_A */
  }
}
static uint32_t rvs_b_type(unsigned x, unsigned y, unsigned f3, int32_t offset) {
  uint32_t u = (uint32_t)offset;
  return 0x63 | ((u >> 11) & 1) << 7 | ((u >> 1) & 15) << 8 | f3 << 12 | x << 15 | y << 20 | ((u >> 5) & 63) << 25 | ((u >> 12) & 1) << 31;
}
static uint32_t rvs_j_type(int32_t offset) {
  uint32_t u = (uint32_t)offset;
  return 0x6f | ((u >> 12) & 255) << 12 | ((u >> 11) & 1) << 20 | ((u >> 1) & 1023) << 21 | ((u >> 20) & 1) << 31;
}
/* A branch on the recorded comparison (or always, condition < 0): a short branch is
   one instruction, far an inverted branch over auipc/jalr. Returns the slot
   ssa_jump_to records. */
size_t rvs_branch(SsaEmit *e, int condition, bool short_branch) {
  BackendContext *ctx = e->ctx;
  unsigned x = 0, y = 0, f3 = 0;
  if (condition >= 0) rvs_condition(condition, e->rv_a, e->rv_b, &x, &y, &f3);
  if (short_branch) {
    size_t at = ctx->text.n;
    word(ctx, condition >= 0 ? rvs_b_type(x, y, f3, 0) : rvs_j_type(0));
    return at;
  }
  if (condition >= 0) word(ctx, rvs_b_type(x, y, f3 ^ 1, 12));
  size_t at = ctx->text.n;
  word(ctx, 0x00000317u);         /* auipc x6, 0 */
  rv_i(ctx, 0x67, 0, 6, 0, 0);     /* jalr x0, 0(x6) */
  return at;
}
void rvs_patch_near(BackendContext *ctx, size_t at, size_t target) {
  uint32_t instruction = (uint32_t)ctx->text.data[at] | (uint32_t)ctx->text.data[at + 1] << 8 |
                         (uint32_t)ctx->text.data[at + 2] << 16 | (uint32_t)ctx->text.data[at + 3] << 24;
  int64_t delta = (int64_t)target - (int64_t)at;
  if ((instruction & 0x7f) == 0x63) {
    if (delta < -4096 || delta > 4094) { ctx->text.failed = true; return; }
    patch_word(ctx, at, rvs_b_type(instruction >> 15 & 31, instruction >> 20 & 31, instruction >> 12 & 7, (int32_t)delta));
  } else {
    if (delta < -(1 << 20) || delta >= (1 << 20)) { ctx->text.failed = true; return; }
    patch_word(ctx, at, rvs_j_type((int32_t)delta));
  }
}
static void rvs_fail(SsaEmit *e, int condition, unsigned kind) {
  size_t at = rvs_branch(e, condition, false);
  e->stub_uses = ssa_grow(e->s, e->stub_uses, &e->stub_use_capacity, e->stub_use_count + 1, sizeof(*e->stub_uses));
  if (!e->s->failed) { e->stub_uses[e->stub_use_count].at = at; e->stub_uses[e->stub_use_count].origin = e->check_origin; e->stub_uses[e->stub_use_count].pos = e->check_pos;
    e->stub_uses[e->stub_use_count].values = e->check_values;
    e->stub_uses[e->stub_use_count].index = e->check_index; e->stub_uses[e->stub_use_count].limit = e->check_limit;
    e->stub_uses[e->stub_use_count++].kind = kind; }
}
/* Records a comparison of a and b for the next branch. */
Cond rvs_compare(SsaEmit *e, int32_t a, int32_t b, Cond cond) {
  e->rv_a = rvs_get(e, a, R_S1);
  e->rv_b = rvs_get(e, b, R_S2);
  return cond;
}
static void rvs_set(BackendContext *ctx, unsigned d, Cond cond, unsigned a, unsigned b) {
  switch (cond) {
  case CC_E: rv_r(ctx, 0x33, d, a, b, 4, 0); rv_i(ctx, 0x13, d, d, 1, 3); break;    /* xor; sltiu 1 */
  case CC_NE: rv_r(ctx, 0x33, d, a, b, 4, 0); rv_r(ctx, 0x33, d, 0, d, 3, 0); break; /* xor; sltu x0 */
  case CC_L: rv_r(ctx, 0x33, d, a, b, 2, 0); break;
  case CC_GE: rv_r(ctx, 0x33, d, a, b, 2, 0); rv_i(ctx, 0x13, d, d, 1, 4); break;
  case CC_B: rv_r(ctx, 0x33, d, a, b, 3, 0); break;
  case CC_AE: rv_r(ctx, 0x33, d, a, b, 3, 0); rv_i(ctx, 0x13, d, d, 1, 4); break;
  case CC_G: rv_r(ctx, 0x33, d, b, a, 2, 0); break;
  case CC_LE: rv_r(ctx, 0x33, d, b, a, 2, 0); rv_i(ctx, 0x13, d, d, 1, 4); break;
  case CC_A: rv_r(ctx, 0x33, d, b, a, 3, 0); break;
  default: rv_r(ctx, 0x33, d, b, a, 3, 0); rv_i(ctx, 0x13, d, d, 1, 4); break; /* CC_BE */
  }
}
static void rvs_binary(SsaEmit *e, SsaValue *v, unsigned f3, unsigned f7) {
  unsigned d = rvs_target(e, v), ra = rvs_get(e, v->a, R_S1), rb = rvs_get(e, v->b, R_S2);
  rv_r(e->ctx, 0x33, d, ra, rb, f3, f7);
  rvs_put(e, v, d);
}
static void rvs_float_binary(SsaEmit *e, SsaValue *v, unsigned f7) {
  unsigned d = rvs_target(e, v), ra = rvs_get(e, v->a, X_XMM0 + R_F1), rb = rvs_get(e, v->b, X_XMM0 + R_F2);
  rv_r(e->ctx, 0x53, rvs_f(d), rvs_f(ra), rvs_f(rb), 7, f7 | (v->cls == SC_F32 ? 0 : 1));
  rvs_put(e, v, d);
}
static void rvs_extend(BackendContext *ctx, unsigned d, unsigned n, unsigned bits, bool sign) {
  if (bits >= 64) { rv_move(ctx, d, n); return; }
  if (bits == 1) { rv_i(ctx, 0x13, d, n, 1, 7); return; }
  rv_i(ctx, 0x13, d, n, 64 - bits, 1);
  rv_i(ctx, 0x13, d, d, (sign ? 0x400 : 0) + 64 - bits, 5);
}
/* Byte-wise memmove of aux bytes: x29 destination, x30 source, x31 count. */
static void rvs_copy_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  uint32_t size = (uint32_t)ssa_aux(e->s, v);
  if (!size) return;
  unsigned rd = rvs_get(e, v->a, R_S3), rs = rvs_get(e, v->b, R_S1);
  rv_move(ctx, 5, rd); rv_move(ctx, R_S1, rs); rv_move(ctx, R_S3, 5);
  rv_imm(ctx, R_S2, size);
  /* Backward when the destination is above the source. */
  size_t forward = ctx->text.n;
  word(ctx, rvs_b_type(R_S1, R_S3, 7, 0)); /* bgeu src, dst, forward */
  size_t back = ctx->text.n;
  word(ctx, rvs_b_type(R_S2, 0, 0, 0)); /* beq count, x0, done */
  rv_i(ctx, 0x13, R_S2, R_S2, -1, 0);
  rv_r(ctx, 0x33, 6, R_S1, R_S2, 0, 0); rv_memory(ctx, false, 7, 6, 0, 4, false);
  rv_r(ctx, 0x33, 6, R_S3, R_S2, 0, 0); rv_memory(ctx, true, 7, 6, 0, 0, false);
  word(ctx, rvs_j_type((int32_t)((int64_t)back - (int64_t)ctx->text.n)));
  size_t forward_at = ctx->text.n;
  patch_word(ctx, forward, rvs_b_type(R_S1, R_S3, 7, (int32_t)(forward_at - forward)));
  size_t loop = ctx->text.n;
  word(ctx, rvs_b_type(R_S2, 0, 0, 0)); /* beq count, x0, done */
  rv_memory(ctx, false, 7, R_S1, 0, 4, false); rv_memory(ctx, true, 7, R_S3, 0, 0, false);
  rv_i(ctx, 0x13, R_S1, R_S1, 1, 0); rv_i(ctx, 0x13, R_S3, R_S3, 1, 0); rv_i(ctx, 0x13, R_S2, R_S2, -1, 0);
  word(ctx, rvs_j_type((int32_t)((int64_t)loop - (int64_t)ctx->text.n)));
  size_t done = ctx->text.n;
  patch_word(ctx, back, rvs_b_type(R_S2, 0, 0, (int32_t)(done - back)));
  patch_word(ctx, loop, rvs_b_type(R_S2, 0, 0, (int32_t)(done - loop)));
}
static void rvs_zero_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  uint32_t size = (uint32_t)ssa_aux(e->s, v);
  if (!size) return;
  rv_move(ctx, R_S3, rvs_get(e, v->a, R_S3));
  if (size <= 64) {
    for (uint32_t at = 0; at < size;) {
      unsigned width = size - at >= 8 ? 8 : size - at >= 4 ? 4 : size - at >= 2 ? 2 : 1;
      rv_memory(ctx, true, 0, R_S3, at, width == 8 ? 3 : width == 4 ? 2 : width == 2 ? 1 : 0, false);
      at += width;
    }
    return;
  }
  rv_imm(ctx, R_S2, size);
  size_t loop = ctx->text.n;
  rv_memory(ctx, true, 0, R_S3, 0, 0, false);
  rv_i(ctx, 0x13, R_S3, R_S3, 1, 0); rv_i(ctx, 0x13, R_S2, R_S2, -1, 0);
  word(ctx, rvs_b_type(R_S2, 0, 1, (int32_t)((int64_t)loop - (int64_t)ctx->text.n))); /* bne count, x0, loop */
}
static void rvs_fill_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  if (v->b >= 0) {
    unsigned rd = rvs_get(e, v->a, R_S3);
    unsigned rc = rvs_get(e, v->b, R_S2);
    if (rc == R_S3) { rv_move(ctx, R_S4, rc); rc = R_S4; }
    rv_move(ctx, R_S3, rd);
    rv_move(ctx, R_S2, rc);
  } else {
    uint32_t size = (uint32_t)ssa_aux(e->s, v);
    if (!size) return;
    rv_move(ctx, R_S3, rvs_get(e, v->a, R_S3));
    rv_imm(ctx, R_S2, size);
  }
  unsigned fill_byte = (unsigned)(ssa_aux2(e->s, v) & 0xff);
  unsigned val_reg = 0;
  if (fill_byte) {
    rv_imm(ctx, R_S1, UINT64_C(0x0101010101010101) * fill_byte);
    val_reg = R_S1;
  }
  /* Use aligned 64-bit word stores when count >= 64, aligning dst up first. */
  rv_i(ctx, 0x13, R_T, 0, 64, 0); /* addi x28, x0, 64 */
  size_t byte_tail_branch = ctx->text.n;
  word(ctx, rvs_b_type(R_S2, R_T, 6, 0)); /* bltu count, 64, byte_tail */
  size_t align_loop = ctx->text.n;
  rv_i(ctx, 0x13, R_S4, R_S3, 7, 7); /* andi x7, dst, 7 */
  size_t aligned_branch = ctx->text.n;
  word(ctx, rvs_b_type(R_S4, 0, 0, 0)); /* beq x7, x0, aligned */
  rv_memory(ctx, true, val_reg, R_S3, 0, 0, false); /* sb */
  rv_i(ctx, 0x13, R_S3, R_S3, 1, 0);
  rv_i(ctx, 0x13, R_S2, R_S2, -1, 0);
  word(ctx, rvs_j_type((int32_t)((int64_t)align_loop - (int64_t)ctx->text.n)));
  size_t aligned = ctx->text.n;
  patch_word(ctx, aligned_branch, rvs_b_type(R_S4, 0, 0, (int32_t)(aligned - aligned_branch)));
  size_t skip64 = ctx->text.n;
  word(ctx, rvs_b_type(R_S2, R_T, 6, 0)); /* bltu count, 64, loop8_check */
  size_t loop64 = ctx->text.n;
  for (int32_t off = 0; off < 64; off += 8)
    rv_memory(ctx, true, val_reg, R_S3, off, 3, false); /* sd */
  rv_i(ctx, 0x13, R_S3, R_S3, 64, 0);
  rv_i(ctx, 0x13, R_S2, R_S2, -64, 0);
  word(ctx, rvs_b_type(R_S2, R_T, 7, (int32_t)((int64_t)loop64 - (int64_t)ctx->text.n))); /* bgeu count, 64, loop64 */
  size_t loop8_check = ctx->text.n;
  patch_word(ctx, skip64, rvs_b_type(R_S2, R_T, 6, (int32_t)(loop8_check - skip64)));
  rv_i(ctx, 0x13, R_T, 0, 8, 0); /* addi x28, x0, 8 */
  size_t skip8 = ctx->text.n;
  word(ctx, rvs_b_type(R_S2, R_T, 6, 0)); /* bltu count, 8, byte_tail */
  size_t loop8 = ctx->text.n;
  rv_memory(ctx, true, val_reg, R_S3, 0, 3, false); /* sd */
  rv_i(ctx, 0x13, R_S3, R_S3, 8, 0);
  rv_i(ctx, 0x13, R_S2, R_S2, -8, 0);
  word(ctx, rvs_b_type(R_S2, R_T, 7, (int32_t)((int64_t)loop8 - (int64_t)ctx->text.n))); /* bgeu count, 8, loop8 */
  size_t byte_tail = ctx->text.n;
  patch_word(ctx, byte_tail_branch, rvs_b_type(R_S2, R_T, 6, (int32_t)(byte_tail - byte_tail_branch)));
  patch_word(ctx, skip8, rvs_b_type(R_S2, R_T, 6, (int32_t)(byte_tail - skip8)));
  size_t done_branch = ctx->text.n;
  word(ctx, rvs_b_type(R_S2, 0, 0, 0)); /* beq count, x0, done */
  size_t byte_loop = ctx->text.n;
  rv_memory(ctx, true, val_reg, R_S3, 0, 0, false); /* sb */
  rv_i(ctx, 0x13, R_S3, R_S3, 1, 0);
  rv_i(ctx, 0x13, R_S2, R_S2, -1, 0);
  word(ctx, rvs_b_type(R_S2, 0, 1, (int32_t)((int64_t)byte_loop - (int64_t)ctx->text.n))); /* bne count, x0, byte_loop */
  size_t done = ctx->text.n;
  patch_word(ctx, done_branch, rvs_b_type(R_S2, 0, 0, (int32_t)(done - done_branch)));
}
void rvs_emit_value(SsaEmit *e, SsaBlock *block, int32_t *cur) {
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
    if (ssa_located(s, v)) { d = rvs_target(e, v); rvs_immediate_class(ctx, d, (uint64_t)ssa_aux(s, v), v->cls); rvs_put(e, v, d); }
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
    if (ssa_is_const(s, v->b, &c) && (int64_t)c >= -2047 && (int64_t)c <= 2047) {
      d = rvs_target(e, v);
      rvs_add_immediate(ctx, d, rvs_get(e, v->a, R_S1), v->op == SO_ADD ? (int64_t)c : -(int64_t)c);
      rvs_put(e, v, d);
      return;
    }
    rvs_binary(e, v, 0, v->op == SO_ADD ? 0 : 0x20);
    return;
  case SO_AND: case SO_OR: case SO_XOR: {
    unsigned f3 = v->op == SO_AND ? 7u : v->op == SO_OR ? 6u : 4u;
    if (ssa_is_const(s, v->b, &c) && (int64_t)c >= -2048 && (int64_t)c <= 2047) {
      d = rvs_target(e, v);
      rv_i(ctx, 0x13, d, rvs_get(e, v->a, R_S1), (int64_t)c, f3);
      rvs_put(e, v, d);
      return;
    }
    rvs_binary(e, v, f3, 0);
    return;
  }
  case SO_MUL: rvs_binary(e, v, 0, 1); return;
  case SO_MULH: rvs_binary(e, v, ssa_aux2(s, v) ? 1 : 3, 1); return;
  case SO_SHL: case SO_SHR: case SO_SAR:
    d = rvs_target(e, v);
    if (ssa_is_const(s, v->b, &c)) {
      rv_i(ctx, 0x13, d, rvs_get(e, v->a, R_S1), (int64_t)(c & 63) | (v->op == SO_SAR ? 0x400 : 0), v->op == SO_SHL ? 1 : 5);
      rvs_put(e, v, d);
      return;
    }
    rvs_binary(e, v, v->op == SO_SHL ? 1 : 5, v->op == SO_SAR ? 0x20 : 0);
    return;
  case SO_DIV: rvs_binary(e, v, ssa_aux2(s, v) ? 4 : 5, 1); return;
  case SO_REM: rvs_binary(e, v, ssa_aux2(s, v) ? 6 : 7, 1); return;
  case SO_NEG:
    d = rvs_target(e, v);
    rv_r(ctx, 0x33, d, 0, rvs_get(e, v->a, R_S1), 0, 0x20);
    rvs_put(e, v, d);
    return;
  case SO_NOT:
    d = rvs_target(e, v);
    rv_i(ctx, 0x13, d, rvs_get(e, v->a, R_S1), -1, 4);
    rvs_put(e, v, d);
    return;
  case SO_EXT:
    d = rvs_target(e, v);
    rvs_extend(ctx, d, rvs_get(e, v->a, R_S1), (unsigned)ssa_aux(s, v), ssa_aux2(s, v) != 0);
    rvs_put(e, v, d);
    return;
  case SO_SELECT: {
    unsigned rc = rvs_get(e, v->a, R_S1);
    d = rvs_target(e, v);
    if (ssa_float_class(v->cls)) {
      unsigned rt = rvs_f(rvs_get(e, v->b, X_XMM0 + R_F1));
      unsigned rf = rvs_f(rvs_get(e, v->c, X_XMM0 + R_F2));
      unsigned df = rvs_f(d);
      if (rt != rf) {
        if (df == rf) {
          word(ctx, rvs_b_type(rc, 0, 0, 8)); /* beq rc, x0, +8 */
          rv_r(ctx, 0x53, df, rt, rt, 0, v->cls == SC_F32 ? 0x10 : 0x11);
        } else {
          if (df != rt) rv_r(ctx, 0x53, df, rt, rt, 0, v->cls == SC_F32 ? 0x10 : 0x11);
          word(ctx, rvs_b_type(rc, 0, 1, 8)); /* bne rc, x0, +8 */
          rv_r(ctx, 0x53, df, rf, rf, 0, v->cls == SC_F32 ? 0x10 : 0x11);
        }
      }
    } else {
      unsigned rt = rvs_get(e, v->b, R_S2);
      unsigned rf = rvs_get(e, v->c, R_S3);
      if (rt != rf) {
        if (rc == d) { rv_move(ctx, R_S4, rc); rc = R_S4; }
        if (d == rf) {
          word(ctx, rvs_b_type(rc, 0, 0, 8)); /* beq rc, x0, +8 */
          rv_move(ctx, d, rt);
        } else {
          if (d != rt) rv_move(ctx, d, rt);
          word(ctx, rvs_b_type(rc, 0, 1, 8)); /* bne rc, x0, +8 */
          rv_move(ctx, d, rf);
        }
      }
    }
    rvs_put(e, v, d);
    return;
  }
  case SO_CMP: {
    if (v->fused) return;
    Cond cond = (Cond)v->cond;
    d = rvs_target(e, v);
    if (ssa_is_const(s, v->b, &c) && (int64_t)c >= -2048 && (int64_t)c <= 2047) {
      unsigned ra = rvs_get(e, v->a, R_S1);
      if (cond == CC_L || cond == CC_B) {
        rv_i(ctx, 0x13, d, ra, (int64_t)c, cond == CC_L ? 2u : 3u); /* slti / sltiu */
        rvs_put(e, v, d);
        return;
      }
      if (cond == CC_GE || cond == CC_AE) {
        rv_i(ctx, 0x13, d, ra, (int64_t)c, cond == CC_GE ? 2u : 3u);
        rv_i(ctx, 0x13, d, d, 1, 4); /* xori 1 */
        rvs_put(e, v, d);
        return;
      }
      if (c == 0 && (cond == CC_E || cond == CC_NE)) {
        if (cond == CC_E) rv_i(ctx, 0x13, d, ra, 1, 3); /* seqz: sltiu d, ra, 1 */
        else rv_r(ctx, 0x33, d, 0, ra, 3, 0);           /* snez: sltu d, x0, ra */
        rvs_put(e, v, d);
        return;
      }
    }
    unsigned ra = rvs_get(e, v->a, R_S1), rb = rvs_get(e, v->b, R_S2);
    rvs_set(ctx, d, cond, ra, rb);
    rvs_put(e, v, d);
    return;
  }
  case SO_FCMP: {
    bool f32 = s->values[v->a].cls == SC_F32;
    unsigned ra = rvs_get(e, v->a, X_XMM0 + R_F1), rb = rvs_get(e, v->b, X_XMM0 + R_F2), op = (unsigned)ssa_aux(s, v);
    unsigned left = op >= 4 ? rb : ra, right = op >= 4 ? ra : rb;
    d = rvs_target(e, v);
    rv_r(ctx, 0x53, d, rvs_f(left), rvs_f(right), op < 2 ? 2 : (op == 2 || op == 4) ? 1 : 0, f32 ? 0x50 : 0x51);
    if (op == 1) rv_i(ctx, 0x13, d, d, 1, 4);
    rvs_put(e, v, d);
    return;
  }
  case SO_FADD: rvs_float_binary(e, v, 0x00); return;
  case SO_FSUB: rvs_float_binary(e, v, 0x04); return;
  case SO_FMUL: rvs_float_binary(e, v, 0x08); return;
  case SO_FDIV: rvs_float_binary(e, v, 0x0c); return;
  case SO_MATH: {
    d = rvs_target(e, v);
    unsigned ra = rvs_f(rvs_get(e, v->a, X_XMM0 + R_F1));
    if (ssa_aux(s, v) == DYN_MATH_INTRINSIC_FMA) {
      unsigned rb = rvs_f(rvs_get(e, v->b, X_XMM0 + R_F2));
      unsigned rc = rvs_f(rvs_get(e, v->c, X_XMM0 + R_F3));
      int64_t mode = ssa_aux2(s, v); /* 0: fmadd (a*b+c), 1: fmsub (a*b-c), 2: fnmsub (c-a*b) */
      uint32_t opc = mode == 1 ? 0x47u : mode == 2 ? 0x4bu : 0x43u;
      word(ctx, opc | rvs_f(d) << 7 | 7u << 12 | ra << 15 | rb << 20 |
              (v->cls == SC_F32 ? 0u : 1u) << 25 | rc << 27);
    } else if (ssa_aux(s, v) == DYN_MATH_INTRINSIC_SQRT)
      rv_r(ctx, 0x53, rvs_f(d), ra, 0, 7, v->cls == SC_F32 ? 0x2c : 0x2d);
    else if (ssa_aux(s, v) == DYN_MATH_INTRINSIC_FLOOR || ssa_aux(s, v) == DYN_MATH_INTRINSIC_CEIL ||
             ssa_aux(s, v) == DYN_MATH_INTRINSIC_TRUNC || ssa_aux(s, v) == DYN_MATH_INTRINSIC_ROUND)
      rv_round(ctx, v->cls == SC_F32, rv_round_mode((DynMathIntrinsic)ssa_aux(s, v)), rvs_f(d), ra, R_F2, R_F3, R_S1);
    else { ctx->text.failed = true; return; }
    rvs_put(e, v, d);
    return;
  }
  case SO_FNEG: {
    d = rvs_target(e, v);
    unsigned ra = rvs_f(rvs_get(e, v->a, X_XMM0 + R_F1));
    rv_r(ctx, 0x53, rvs_f(d), ra, ra, 1, v->cls == SC_F32 ? 0x10 : 0x11);
    rvs_put(e, v, d);
    return;
  }
  case SO_ITOF:
    d = rvs_target(e, v);
    rv_r(ctx, 0x53, rvs_f(d), rvs_get(e, v->a, R_S1), ssa_aux(s, v) ? 3 : 2, 7, v->cls == SC_F32 ? 0x68 : 0x69);
    rvs_put(e, v, d);
    return;
  case SO_FTOI: {
    bool f32 = s->values[v->a].cls == SC_F32;
    d = rvs_target(e, v);
    rv_r(ctx, 0x53, d, rvs_f(rvs_get(e, v->a, X_XMM0 + R_F1)), ssa_aux(s, v) ? 3 : 2, 1, f32 ? 0x60 : 0x61);
    rvs_put(e, v, d);
    return;
  }
  case SO_FCVT:
    d = rvs_target(e, v);
    rv_r(ctx, 0x53, rvs_f(d), rvs_f(rvs_get(e, v->a, X_XMM0 + R_F1)), v->cls == SC_F32 ? 1 : 0, 7, v->cls == SC_F32 ? 0x20 : 0x21);
    rvs_put(e, v, d);
    return;
  case SO_BITS: {
    d = rvs_target(e, v);
    bool wide = v->cls == SC_F64 || s->values[v->a].cls == SC_F64;
    if (rvs_floating(d)) rv_r(ctx, 0x53, rvs_f(d), rvs_get(e, v->a, R_S1), 0, 0, wide ? 0x79 : 0x78);
    else {
      rv_r(ctx, 0x53, d, rvs_f(rvs_get(e, v->a, X_XMM0 + R_F1)), 0, 0, wide ? 0x71 : 0x70);
      if (!wide) rvs_extend(ctx, d, d, 32, false); /* fmv.x.w sign-extends */
    }
    rvs_put(e, v, d);
    return;
  }
  case SO_VLOAD: case SO_VSTORE:
  case SO_LOAD: case SO_STORE: case SO_LEA: {
    if (v->op == SO_LEA && ssa_remat_frame_lea(s, v, NULL)) return;
    SsaMemory m = {8, -1, v->scale, 0};
    int64_t disp = ssa_aux(s, v);
    int32_t fl_off = 0;
    if (v->a >= 0 && s->values[v->a].op == SO_FRAME) disp += ssa_aux(s, &s->values[v->a]);
    else if (v->a >= 0 && ssa_remat_frame_lea(s, &s->values[v->a], &fl_off)) disp += fl_off;
    else if (v->a >= 0) m.base = (int)rvs_get(e, v->a, R_S1);
    if (v->b >= 0 && ssa_is_const(s, v->b, &c)) disp += (int64_t)c * v->scale;
    else if (v->b >= 0) m.index = (int)rvs_get(e, v->b, R_S2);
    if (disp != (int32_t)disp) { ctx->text.failed = true; return; }
    m.disp = (int32_t)disp;
    unsigned bits = ssa_aux2(s, v) & 0xff;
    bool sign = ssa_aux2(s, v) >> 8 & 1, fl = ssa_aux2(s, v) >> 9 & 1;
    if (v->op == SO_LEA) {
      d = rvs_target(e, v);
      unsigned base = (unsigned)m.base;
      if (m.index >= 0) {
        unsigned shift = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0, index = (unsigned)m.index;
        if (shift) { rv_i(ctx, 0x13, R_S3, index, shift, 1); index = R_S3; }
        rv_r(ctx, 0x33, d, base, index, 0, 0);
        base = d;
      }
      rvs_add_immediate(ctx, d, base, m.disp);
      rvs_put(e, v, d);
      return;
    }
    if (v->op == SO_LOAD || v->op == SO_VLOAD) {
      d = rvs_target(e, v);
      rvs_access(ctx, false, bits, sign, fl, d, m);
      rvs_put(e, v, d);
      return;
    }
    unsigned rv = rvs_get(e, v->c, fl ? X_XMM0 + R_F1 : R_S4);
    rvs_access(ctx, true, bits, false, fl, rv, m);
    return;
  }
  case SO_SYMBOL:
    d = rvs_target(e, v);
    if (ssa_aux2(s, v) == SYM_TLS) isa_tls_address_reg(ctx, d, (unsigned)ssa_aux(s, v));
    else rv_symbol(ctx, d, (unsigned)ssa_aux(s, v), ssa_aux2(s, v) == SYM_LOCAL ? v->c : 0, ssa_aux2(s, v) != SYM_LOCAL);
    rvs_put(e, v, d);
    return;
  case SO_THREAD_PTR:
    d = rvs_target(e, v);
    rvs_mov(ctx, d, 4); /* x4 = tp */
    rvs_put(e, v, d);
    return;
  case SO_ATOMIC_ADD32: {
    unsigned base = rvs_get(e, v->a, R_S1);
    d = rvs_target(e, v);
    rvs_add_immediate(ctx, R_S1, base, ssa_aux(s, v));
    rv_imm(ctx, R_S2, (uint64_t)(int64_t)(int32_t)ssa_aux2(s, v));
    rv_r(ctx, 0x2f, d, R_S1, R_S2, 2, 0x03); /* amoadd.w.aqrl d, R_S2, (R_S1) */
    /* Zero-extend old 32-bit value to 64-bit for unsigned comparisons (e.g. == 0). */
    rv_i(ctx, 0x13, d, d, 32, 1); /* slli d, d, 32 */
    rv_i(ctx, 0x13, d, d, 32, 5); /* srli d, d, 32 */
    rvs_put(e, v, d);
    return;
  }
  case SO_CHECK: {
    Cond cond = rvs_compare(e, v->a, v->b, (Cond)v->cond);
    ssa_check_values(e, v);
    rvs_fail(e, cond ^ 1, (unsigned)ssa_aux(s, v));
    e->check_values = false;
    return;
  }
  case SO_TRAP: isa_trap(ctx); return;
  case SO_COPYMEM: rvs_copy_memory(e, v); return;
  case SO_ZEROMEM: rvs_zero_memory(e, v); return;
  case SO_FILLMEM: rvs_fill_memory(e, v); return;
  case SO_ASM: ssa_asm_emit(e, v); return;
  case SO_ASM_OUT: return;
  case SO_CALL: ssa_call_emit(e, block, cur); return;
  case SO_PANIC: {
    SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
    moves[0].dst_kind = moves[1].dst_kind = L_REG; moves[0].dst = 10; moves[1].dst = 11;
    moves[0].cls = moves[1].cls = SC_INT;
    ssa_parallel(e, moves, 2);
    be_runtime_call(ctx, 0);
    isa_trap(ctx);
    return;
  }
  default:
    ctx->text.failed = true;
    return;
  }
}
