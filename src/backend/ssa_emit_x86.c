#include "ssa_internal.h"

/* ---- x86-64 emission ---- */

/* Parallel moves between registers, frame slots, outgoing stack slots and
   constants (see ssa_parallel). */


/* x86-64 floating scratch: XMM13-XMM15, or XMM3-XMM5 on Windows,
   where XMM6-XMM15 are callee-saved. Every user has `ctx` in scope. */
static void x86_rex(BackendContext *ctx, bool w, unsigned reg, unsigned index, unsigned base, bool byte_reg) {
  unsigned rex = 0x40 | (w ? 8 : 0) | (reg >> 3 & 1) << 2 | (index >> 3 & 1) << 1 | (base >> 3 & 1);
  if (rex != 0x40 || byte_reg) byte(ctx, rex);
}
/* ModRM, SIB and displacement for a memory operand. RIP-relative operands
   are written by their callers. */
static void x86_memory_operand(BackendContext *ctx, unsigned reg, SsaMemory m) {
  unsigned base = (unsigned)m.base & 7;
  int32_t disp = m.disp;
  unsigned mode = disp == 0 && base != 5 ? 0 : disp >= -128 && disp <= 127 ? 1 : 2;
  if (m.index >= 0) {
    unsigned scale = m.scale == 8 ? 3 : m.scale == 4 ? 2 : m.scale == 2 ? 1 : 0;
    byte(ctx, mode << 6 | (reg & 7) << 3 | 4);
    byte(ctx, scale << 6 | ((unsigned)m.index & 7) << 3 | base);
  } else {
    byte(ctx, mode << 6 | (reg & 7) << 3 | base);
    if (base == 4) byte(ctx, 0x24);
  }
  if (mode == 1) byte(ctx, (uint8_t)disp);
  else if (mode == 2) word(ctx, (uint32_t)disp);
}
/* Opcodes of one or two bytes, packed with their length: OP1(0x8b), OP2(0x0f, 0xb6). */
static void x86_opcode(BackendContext *ctx, uint32_t opcode) {
  for (unsigned i = 0; i < opcode >> 24; ++i) byte(ctx, opcode >> (8 * i) & 0xff);
}
/* [prefix] REX opcode modrm(mem) */
void x86_mem_op(BackendContext *ctx, int prefix, bool w, uint32_t opcode, unsigned reg, SsaMemory m, bool byte_reg) {
  if (prefix >= 0) byte(ctx, (unsigned)prefix);
  x86_rex(ctx, w, reg, m.index >= 0 ? (unsigned)m.index : 0, (unsigned)m.base, byte_reg && reg >= 4 && reg < 8);
  x86_opcode(ctx, opcode);
  x86_memory_operand(ctx, reg, m);
}
void x86_reg_op(BackendContext *ctx, int prefix, bool w, uint32_t opcode, unsigned reg, unsigned rm, bool byte_reg) {
  if (prefix >= 0) byte(ctx, (unsigned)prefix);
  x86_rex(ctx, w, reg, 0, rm, byte_reg && ((reg >= 4 && reg < 8) || (rm >= 4 && rm < 8)));
  x86_opcode(ctx, opcode);
  byte(ctx, 0xc0 | (reg & 7) << 3 | (rm & 7));
}
static void x86_vex3(BackendContext *ctx, unsigned map, bool w, unsigned pp, bool l256,
                     unsigned reg, unsigned vvvv, unsigned index, unsigned base) {
  byte(ctx, 0xc4);
  byte(ctx, (uint8_t)((((reg >> 3) ^ 1u) << 7) | (((index >> 3) ^ 1u) << 6) |
                      (((base >> 3) ^ 1u) << 5) | (map & 0x1fu)));
  byte(ctx, (uint8_t)(((w ? 1u : 0u) << 7) | (((~vvvv) & 0xfu) << 3) |
                      ((l256 ? 1u : 0u) << 2) | (pp & 3u)));
}
void x86_vex_mem(BackendContext *ctx, unsigned map, bool w, unsigned pp, bool l256,
                 unsigned reg, unsigned vvvv, uint8_t opcode, SsaMemory m) {
  x86_vex3(ctx, map, w, pp, l256, reg, vvvv, m.index >= 0 ? (unsigned)m.index : 0, (unsigned)m.base);
  byte(ctx, opcode);
  x86_memory_operand(ctx, reg, m);
}
void x86_vex_reg(BackendContext *ctx, unsigned map, bool w, unsigned pp, bool l256,
                 unsigned reg, unsigned vvvv, uint8_t opcode, unsigned rm) {
  x86_vex3(ctx, map, w, pp, l256, reg, vvvv, 0, rm);
  byte(ctx, opcode);
  byte(ctx, (uint8_t)(0xc0 | ((reg & 7) << 3) | (rm & 7)));
}
static void x86_mov(BackendContext *ctx, unsigned to, unsigned from) {
  if (to == from) return;
  if (to >= X_XMM0 && from >= X_XMM0) x86_reg_op(ctx, -1, false, OP2(0x0f, 0x28), to - X_XMM0, from - X_XMM0, false); /* movaps */
  else if (to >= X_XMM0) x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), to - X_XMM0, from, false); /* movq xmm, r64 */
  else if (from >= X_XMM0) x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x7e), from - X_XMM0, to, false); /* movq r64, xmm */
  else x86_reg_op(ctx, -1, true, OP1(0x89), from, to, false);
}
static void x86_vmov(BackendContext *ctx, unsigned to, unsigned from, uint8_t cls) {
  if (to == from) return;
  if (cls == SC_V256 && to >= X_XMM0 && from >= X_XMM0)
    x86_vex_reg(ctx, 1, false, 0, true, to - X_XMM0, 0, 0x28, from - X_XMM0); /* vmovaps ymm, ymm */
  else x86_mov(ctx, to, from);
}
void x86_move_immediate(BackendContext *ctx, unsigned reg, uint64_t n) {
  if (reg >= X_XMM0) {
    if (!n) { x86_reg_op(ctx, -1, false, OP2(0x0f, 0x57), reg - X_XMM0, reg - X_XMM0, false); return; } /* xorps */
    x86_move_immediate(ctx, X_R10, n);
    x86_mov(ctx, reg, X_R10);
    return;
  }
  if (!n) { x86_reg_op(ctx, -1, false, OP1(0x31), reg, reg, false); return; } /* xor r32, r32 */
  if (n <= UINT32_MAX) { if (reg >= 8) byte(ctx, 0x41); byte(ctx, 0xb8 + (reg & 7)); word(ctx, (uint32_t)n); return; }
  if ((int64_t)n >= INT32_MIN && (int64_t)n <= INT32_MAX) {
    x86_reg_op(ctx, -1, true, OP1(0xc7), 0, reg, false); word(ctx, (uint32_t)n); return;
  }
  byte(ctx, 0x48 | (reg >> 3 & 1)); byte(ctx, 0xb8 + (reg & 7)); immediate(ctx, n);
}
static void x86_vmove_zero(BackendContext *ctx, unsigned reg, uint8_t cls) {
  if (cls == SC_V256 && reg >= X_XMM0)
    x86_vex_reg(ctx, 1, false, 0, true, reg - X_XMM0, reg - X_XMM0, 0x57, reg - X_XMM0); /* vxorps ymm, ymm, ymm */
  else x86_move_immediate(ctx, reg, 0);
}
static bool ssa_imm32(Ssa *s, int32_t id, int32_t *out) {
  uint64_t c;
  if (!ssa_is_const(s, id, &c) || (int64_t)c < INT32_MIN || (int64_t)c > INT32_MAX) return false;
  *out = (int32_t)c;
  return true;
}
static bool ssa_cmp_imm(Ssa *s, int32_t id, bool w32, int32_t *out) {
  if (!w32) return ssa_imm32(s, id, out);
  uint64_t c;
  if (!ssa_is_const(s, id, &c) || c > UINT32_MAX) return false;
  *out = (int32_t)(uint32_t)c;
  return true;
}
static inline SsaMemory ssa_frame_mem(const SsaEmit *e, int32_t disp) {
  if (e->use_rsp) return (SsaMemory){X_RSP, -1, 1, (int32_t)((int64_t)e->frame_bytes + disp)};
  return (SsaMemory){X_RBP, -1, 1, disp};
}
static inline int32_t ssa_slot_disp(const SsaEmit *e, const SsaValue *v) {
  uint32_t extra = ssa_class_slots(v->cls) - 1;
  return (int32_t)(e->spill_base - 8 * ((uint32_t)ssa_vslot(e->s, v) + extra));
}
static SsaMemory ssa_slot_memory(SsaEmit *e, const SsaValue *v) {
  return ssa_frame_mem(e, ssa_slot_disp(e, v));
}
static void x86_emit_symbol(const Ssa *s, BackendContext *ctx, unsigned d, const SsaValue *v) {
  bool got = ssa_aux2(s, v) != SYM_LOCAL && !ctx->win64 && !(v->defined_global && !ctx->shared && !ctx->darwin); /* COFF has no GOT; defined ELF globals use PC32 */
  x86_rex(ctx, true, d, 0, 0, false);
  byte(ctx, got ? 0x8b : 0x8d); byte(ctx, 0x05 | (d & 7) << 3);
  be_relocate(ctx, (unsigned)ssa_aux(s, v), got ? R_X86_64_GOTPCREL : R_X86_64_PC32, got ? -4 : (int64_t)v->c - 4);
  word(ctx, 0);
}
/* A register holding the value: its own, or `scratch` after a reload. */
unsigned ssa_get(SsaEmit *e, int32_t id, unsigned scratch) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  SsaValue *v = &s->values[id];
  int vreg = ssa_reg(s, (uint32_t)id);
  if (vreg >= 0) return (unsigned)vreg;
  if (v->op == SO_CONST && !ssa_located(s, v)) {
    bool fl = ssa_float_class(v->cls);
    if (fl && scratch < X_XMM0) scratch = SSA_XS1;
    if (ssa_vec_class(v->cls) && !ssa_aux(s, v)) x86_vmove_zero(ctx, scratch, v->cls);
    else x86_move_immediate(ctx, scratch, (uint64_t)ssa_aux(s, v));
    return scratch;
  }
  if (v->op == SO_FRAME) {
    x86_mem_op(ctx, -1, true, OP1(0x8d), scratch, ssa_frame_mem(e, (int32_t)ssa_aux(s, v)), false);
    return scratch;
  }
  if (ssa_remat_sym(s, v)) {
    x86_emit_symbol(s, ctx, scratch, v);
    return scratch;
  }
  if (ssa_slot(s, (uint32_t)id) < 0) { e->ctx->text.failed = true; return scratch; }
  SsaMemory m = ssa_slot_memory(e, v);
  if (ssa_float_class(v->cls)) {
    if (scratch < X_XMM0) scratch = SSA_XS1;
    if (v->cls == SC_V256) x86_vex_mem(ctx, 1, false, 0, true, scratch - X_XMM0, 0, 0x10, m); /* vmovups */
    else if (v->cls == SC_V128) x86_mem_op(ctx, -1, false, OP2(0x0f, 0x10), scratch - X_XMM0, m, false); /* movups */
    else x86_mem_op(ctx, 0xf2, false, OP2(0x0f, 0x10), scratch - X_XMM0, m, false); /* movsd */
  } else x86_mem_op(ctx, -1, true, OP1(0x8b), scratch, m, false);
  return scratch;
}
/* Destination register; ssa_put stores it when the value is spilled. */
unsigned ssa_target(SsaEmit *e, const SsaValue *v) {
  BackendContext *ctx = e->ctx;
  int vreg = ssa_vreg(e->s, v);
  if (vreg >= 0) return (unsigned)vreg;
  return ssa_float_class(v->cls) ? SSA_XS1 : X_R11;
}
void ssa_put(SsaEmit *e, const SsaValue *v, unsigned reg) {
  int vreg = ssa_vreg(e->s, v);
  if (vreg >= 0) { x86_vmov(e->ctx, (unsigned)vreg, reg, v->cls); return; }
  if (ssa_vslot(e->s, v) < 0) return;
  SsaMemory m = ssa_slot_memory(e, v);
  if (v->cls == SC_V256) x86_vex_mem(e->ctx, 1, false, 0, true, reg - X_XMM0, 0, 0x11, m);
  else if (v->cls == SC_V128) x86_mem_op(e->ctx, -1, false, OP2(0x0f, 0x11), reg - X_XMM0, m, false);
  else if (reg >= X_XMM0) x86_mem_op(e->ctx, 0xf2, false, OP2(0x0f, 0x11), reg - X_XMM0, m, false);
  else x86_mem_op(e->ctx, -1, true, OP1(0x89), reg, m, false);
}
/* Memory operand for a value's address: frame addresses fold into RBP. */
static SsaMemory ssa_address_of(SsaEmit *e, int32_t base, int32_t index, unsigned scale, int64_t disp, unsigned base_scratch,
                                unsigned index_scratch) {
  Ssa *s = e->s;
  SsaMemory m = {e->use_rsp ? X_RSP : X_RBP, -1, 1, 0};
  int64_t total = disp;
  if (base >= 0 && s->values[base].op == SO_FRAME) {
    total += ssa_aux(s, &s->values[base]);
    if (e->use_rsp) { total += (int64_t)e->frame_bytes; m.base = X_RSP; }
    else m.base = X_RBP;
  } else if (base >= 0) m.base = (int)ssa_get(e, base, base_scratch);
  else if (e->use_rsp) total += (int64_t)e->frame_bytes;
  uint64_t c;
  if (index >= 0 && ssa_is_const(s, index, &c)) {
    uint64_t scaled = (uint64_t)c * (uint64_t)scale;
    int64_t sum = (int64_t)((uint64_t)total + scaled);
    if (sum == (int32_t)sum) {
      total = sum;
      index = -1;
    }
  }
  if (index >= 0) { m.index = (int)ssa_get(e, index, index_scratch); m.scale = scale; }
  if (total != (int32_t)total) { e->ctx->text.failed = true; total = 0; }
  m.disp = (int32_t)total;
  if (m.index == X_RSP) e->ctx->text.failed = true;
  return m;
}
/* Parallel moves between registers, frame slots, outgoing stack slots and
   constants, resolving cycles through R11 or XMM15. */
SsaMove ssa_source(SsaEmit *e, int32_t id) {
  SsaValue *v = &e->s->values[id];
  SsaMove m = {0};
  m.cls = v->cls;
  int vreg = ssa_reg(e->s, (uint32_t)id);
  if (vreg >= 0) { m.src_kind = L_REG; m.src = vreg; }
  else if (v->op == SO_CONST && !ssa_located(e->s, v)) { m.src_kind = L_CONST; m.src = ssa_aux(e->s, v); }
  else if (v->op == SO_FRAME) { m.src_kind = L_FRAME; m.src = ssa_aux(e->s, v); }
  else if (ssa_remat_sym(e->s, v)) { m.src_kind = L_SYM; m.src = id; }
  else { m.src_kind = L_SLOT; m.src = ssa_slot_disp(e, v); }
  return m;
}
void ssa_destination(SsaEmit *e, SsaMove *m, int32_t id) {
  SsaValue *v = &e->s->values[id];
  int vreg = ssa_reg(e->s, (uint32_t)id);
  if (vreg >= 0) { m->dst_kind = L_REG; m->dst = vreg; }
  else { m->dst_kind = L_SLOT; m->dst = ssa_slot_disp(e, v); }
}
/* Moves one value between any two locations, with `via` as the scratch for
   memory-to-memory transfers. */
static void ssa_transfer(SsaEmit *e, uint8_t dst_kind, int64_t dst, uint8_t src_kind, int64_t src, uint8_t cls, unsigned via) {
  BackendContext *ctx = e->ctx;
  if (ctx->a64) { a64s_transfer(e, dst_kind, dst, src_kind, src, cls); return; }
  if (ctx->rv64) { rvs_transfer(e, dst_kind, dst, src_kind, src, cls); return; }
  bool fl = ssa_float_class(cls);
  if (fl && via < X_XMM0) via = SSA_XS2;
  unsigned reg;
  if (dst_kind == L_REG) reg = (unsigned)dst;
  else reg = via;
  if (src_kind == L_REG) { if (dst_kind == L_REG) { x86_vmov(ctx, reg, (unsigned)src, cls); return; } reg = (unsigned)src; }
  else if (src_kind == L_CONST) {
    int64_t value = src;
    if (dst_kind != L_REG && !fl && value == (int32_t)value) {
      SsaMemory m = dst_kind == L_SLOT ? ssa_frame_mem(e, (int32_t)dst) : (SsaMemory){X_RSP, -1, 1, (int32_t)dst};
      x86_mem_op(ctx, -1, true, OP1(0xc7), 0, m, false); word(ctx, (uint32_t)value);
      return;
    }
    if (ssa_vec_class(cls) && !value) x86_vmove_zero(ctx, reg, cls);
    else x86_move_immediate(ctx, reg, (uint64_t)value);
  } else if (src_kind == L_FRAME) {
    if (fl) { ctx->text.failed = true; return; }
    x86_mem_op(ctx, -1, true, OP1(0x8d), reg, ssa_frame_mem(e, (int32_t)src), false);
  } else if (src_kind == L_SYM) {
    if (fl) { ctx->text.failed = true; return; }
    x86_emit_symbol(e->s, ctx, reg, &e->s->values[src]);
  } else {
    SsaMemory m = src_kind == L_SLOT ? ssa_frame_mem(e, (int32_t)src) : (SsaMemory){X_RSP, -1, 1, (int32_t)src};
    if (cls == SC_V256) x86_vex_mem(ctx, 1, false, 0, true, reg - X_XMM0, 0, 0x10, m);
    else if (cls == SC_V128) x86_mem_op(ctx, -1, false, OP2(0x0f, 0x10), reg - X_XMM0, m, false);
    else if (fl) x86_mem_op(ctx, 0xf2, false, OP2(0x0f, 0x10), reg - X_XMM0, m, false);
    else x86_mem_op(ctx, -1, true, OP1(0x8b), reg, m, false);
  }
  if (dst_kind == L_REG) return;
  SsaMemory m = dst_kind == L_SLOT ? ssa_frame_mem(e, (int32_t)dst) : (SsaMemory){X_RSP, -1, 1, (int32_t)dst};
  if (cls == SC_V256) x86_vex_mem(ctx, 1, false, 0, true, reg - X_XMM0, 0, 0x11, m);
  else if (cls == SC_V128) x86_mem_op(ctx, -1, false, OP2(0x0f, 0x11), reg - X_XMM0, m, false);
  else if (reg >= X_XMM0) x86_mem_op(ctx, 0xf2, false, OP2(0x0f, 0x11), reg - X_XMM0, m, false);
  else x86_mem_op(ctx, -1, true, OP1(0x89), reg, m, false);
}
static bool ssa_reads(const SsaMove *m, uint8_t kind, int64_t location) {
  return (m->src_kind == L_REG || m->src_kind == L_SLOT || m->src_kind == L_OUT) && m->src_kind == kind && m->src == location;
}
void ssa_parallel(SsaEmit *e, SsaMove *moves, uint32_t count) {
  BackendContext *ctx = e->ctx;
  /* Drop moves onto themselves. */
  uint32_t n = 0;
  for (uint32_t i = 0; i < count; ++i)
    if (!(moves[i].dst_kind == moves[i].src_kind && moves[i].dst == moves[i].src)) moves[n++] = moves[i];
  while (n) {
    bool progress = false;
    for (uint32_t i = 0; i < n; ++i) {
      bool blocked = false;
      for (uint32_t j = 0; j < n && !blocked; ++j)
        if (j != i && ssa_reads(&moves[j], moves[i].dst_kind, moves[i].dst)) blocked = true;
      if (blocked) continue;
      ssa_transfer(e, moves[i].dst_kind, moves[i].dst, moves[i].src_kind, moves[i].src, moves[i].cls, X_R10);
      moves[i] = moves[--n];
      progress = true;
      break;
    }
    if (progress) continue;
    /* Every remaining move is in a cycle: park one destination's value. */
    SsaMove *m = &moves[0];
    bool fl = ssa_float_class(m->cls);
    unsigned temp = e->ctx->a64 ? (fl ? X_XMM0 + 31 : 16) : e->ctx->rv64 ? (fl ? X_XMM0 + 31 : 30) : fl ? SSA_XS1 : X_R11;
    ssa_transfer(e, L_REG, temp, m->dst_kind, m->dst, m->cls, X_R10);
    for (uint32_t j = 0; j < n; ++j)
      if (ssa_reads(&moves[j], m->dst_kind, m->dst)) { moves[j].src_kind = L_REG; moves[j].src = temp; }
  }
}
/* Branches to blocks: short forms when the first emission measured the
   target within reach. Code between a branch and its target only shrinks
   in the final emission, so a measured distance stays an upper bound. */
/* The block control really reaches through b: past plain blocks that emit
   nothing and move no phis, so a branch targets their successor directly. */
/* Whether the edge from -> to moves nothing: each phi's incoming value
   already sits where the phi lives. */
static bool ssa_edge_moves_nothing(SsaEmit *e, uint32_t from, uint32_t to) {
  Ssa *s = e->s;
  SsaBlock *target = &s->blocks[to];
  uint32_t index = UINT32_MAX;
  for (uint32_t p = 0; p < target->preds.count; ++p) if (target->preds.items[p] == from) { index = p; break; }
  if (index == UINT32_MAX) return false;
  SSA_FOR_VAL(s, target, id) {
    SsaValue *phi = &s->values[id];
    if (phi->op != SO_PHI) break;
    if (phi->dead || (ssa_vreg(s, phi) < 0 && ssa_vslot(s, phi) < 0)) continue;
    SsaMove m = ssa_source(e, (int32_t)s->lists[ssa_val_list(s, phi) + index]);
    ssa_destination(e, &m, id);
    if (m.src_kind != m.dst_kind || m.src != m.dst || (m.src_kind != L_REG && m.src_kind != L_SLOT)) return false;
  }
  return true;
}
/* Whether b emits loop cache moves (a preheader's loads, or an exit's
   stores and reloads), so jumps cannot pass through it. */
static bool ssa_cache_moves(SsaEmit *e, uint32_t b) {
  for (uint32_t c = 0; c < e->alloc->cache_count; ++c)
    if (e->alloc->caches[c].preheader == b ||
        ((e->alloc->caches[c].evicted != UINT32_MAX || e->alloc->caches[c].carried) &&
         e->alloc->cache_member[(size_t)c * e->s->block_count + b] == 2))
      return true;
  return false;
}
static uint32_t ssa_landing(SsaEmit *e, uint32_t b) {
  Ssa *s = e->s;
  /* Follow the whole chain. A cap shorter than the chain would return a block
     that itself forwards: emission skips it, so jumps to it had no address.
     block_count hops bound a cycle of forwarding blocks. */
  for (uint32_t hops = 0; hops < s->block_count && b < s->block_count; ++hops) {
    if (ssa_cache_moves(e, b)) return b;
    SsaBlock *block = &s->blocks[b];
    if (block->kind != SB_PLAIN || block->succ[0] == b || block->succ[0] >= s->block_count ||
        s->blocks[block->succ[0]].order <= block->order) return b;
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (!(v->dead && v->op != SO_CALL) && v->op != SO_COPY && v->op != SO_PARAM && v->op != SO_FRAME &&
          !(v->op == SO_CONST && !ssa_located(s, v)) && !ssa_remat_sym(s, v)) return b;
    }
    if (!ssa_edge_moves_nothing(e, b, block->succ[0])) return b;
    b = block->succ[0];
  }
  return b;
}
static void ssa_jump_to(SsaEmit *e, int condition, uint32_t block) {
  BackendContext *ctx = e->ctx;
  block = ssa_landing(e, block);
  bool short_branch = false;
  if (e->measured_blocks && e->jump_count < e->measured_jump_count &&
      (!e->cold_block || e->cold_block[e->cur_block] == e->cold_block[block])) {
    int64_t distance = (int64_t)e->measured_blocks[block] - (int64_t)e->measured_jumps[e->jump_count];
    short_branch = ctx->a64 ? condition >= 0 && distance > -(1 << 20) && distance < (1 << 20)
         : ctx->rv64 ? (condition >= 0 ? distance > -4000 && distance < 4000 : distance > -(1 << 19) && distance < (1 << 19))
         : distance > -100 && distance < 100;
  }
  size_t at;
  if (ctx->rv64) at = rvs_branch(e, condition, short_branch);
  else if (short_branch && ctx->a64) { at = ctx->text.n; a64_word(ctx, 0x54000000u | a64_cond[condition]); }
  else if (short_branch) {
    byte(ctx, condition >= 0 ? 0x70 | (x86_jcc[condition] & 0x0f) : 0xeb);
    at = ctx->text.n; byte(ctx, 0);
  } else at = isa_branch(ctx, condition);
  e->jumps = ssa_grow(e->s, e->jumps, &e->jump_capacity, e->jump_count + 1, sizeof(*e->jumps));
  if (!e->s->failed) {
    e->jumps[e->jump_count].at = at; e->jumps[e->jump_count].block = block; e->jumps[e->jump_count++].short_branch = short_branch;
  }
}
/* Branch to the shared failure path of a check kind when `failure` holds. */
static void ssa_fail_when(SsaEmit *e, int failure, unsigned kind) {
  size_t at = isa_branch(e->ctx, failure);
  e->stub_uses = ssa_grow(e->s, e->stub_uses, &e->stub_use_capacity, e->stub_use_count + 1, sizeof(*e->stub_uses));
  if (!e->s->failed) { e->stub_uses[e->stub_use_count].at = at; e->stub_uses[e->stub_use_count].origin = e->check_origin; e->stub_uses[e->stub_use_count].pos = e->check_pos;
    e->stub_uses[e->stub_use_count].values = e->check_values;
    e->stub_uses[e->stub_use_count].index = e->check_index; e->stub_uses[e->stub_use_count].limit = e->check_limit;
    e->stub_uses[e->stub_use_count++].kind = kind; }
}
/* Sets flags for a against b; returns the condition to use (swapped when
   the constant had to move to the right). */
static Cond ssa_emit_bt(SsaEmit *e, const SsaValue *sh, Cond cond) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  int32_t cnt = sh->b;
  if (cnt >= 0 && s->values[cnt].op == SO_AND && s->values[cnt].fused) {
    SsaValue *cm = &s->values[cnt];
    uint64_t c = 0;
    cnt = (ssa_is_const(s, cm->b, &c) && c == 63) ? cm->a : cm->b;
  }
  unsigned rm = ssa_get(e, sh->a, X_R11);
  unsigned rc = ssa_get(e, cnt, X_R10);
  x86_reg_op(ctx, -1, true, OP2(0x0f, 0xa3), rc, rm, false); /* bt r64, r64: CF = bit (rc & 63) of rm */
  return cond == CC_NE ? CC_B : CC_AE;
}
static Cond ssa_compare_values(SsaEmit *e, int32_t a, int32_t b, Cond cond, bool w32) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  int32_t imm = 0;
  /* `x & mask` against zero (ssa_fuse): test x, mask (or bt for `(mask >> bit) & 1`). */
  if (s->values[b].op == SO_AND && s->values[b].fused) { int32_t t = a; a = b; b = t; cond = ssa_swap(cond); }
  if (s->values[a].op == SO_AND && s->values[a].fused) {
    SsaValue *m = &s->values[a];
    int32_t x = m->a;
    if (!ssa_imm32(s, m->b, &imm)) { x = m->b; ssa_imm32(s, m->a, &imm); }
    if (imm == 1 && x >= 0 && s->values[x].op == SO_SHR && s->values[x].fused)
      return ssa_emit_bt(e, &s->values[x], cond);
    x86_reg_op(ctx, -1, false, OP1(0xf7), 0, ssa_get(e, x, X_R11), false);
    word(ctx, (uint32_t)imm);
    return cond;
  }
  if (s->values[b].op == SO_LOAD && s->values[b].fused) { int32_t t = a; a = b; b = t; cond = ssa_swap(cond); }
  if (s->values[a].op == SO_LOAD && s->values[a].fused) {
    SsaValue *la = &s->values[a], *vb = &s->values[b];
    unsigned bits = (unsigned)(ssa_aux2(s, la) & 0xff);
    bool wide = bits == 64;
    SsaMemory m = ssa_address_of(e, la->a, la->b, la->scale, ssa_aux(s, la), X_R10, X_R11);
    uint64_t uimm;
    if (bits == 8 && ssa_is_const(s, b, &uimm) && uimm <= UINT8_MAX) {
      x86_mem_op(ctx, -1, false, OP1(0x80), 7, m, false);
      byte(ctx, (uint8_t)uimm);
      return cond;
    }
    if (wide && ssa_imm32(s, b, &imm)) {
      if (imm >= -128 && imm <= 127) { x86_mem_op(ctx, -1, true, OP1(0x83), 7, m, false); byte(ctx, (uint8_t)imm); }
      else { x86_mem_op(ctx, -1, true, OP1(0x81), 7, m, false); word(ctx, (uint32_t)imm); }
      return cond;
    }
    if (!wide && ssa_is_const(s, b, &uimm) && uimm <= UINT32_MAX) {
      int32_t simm = (int32_t)(uint32_t)uimm;
      if (simm >= -128 && simm <= 127) { x86_mem_op(ctx, -1, false, OP1(0x83), 7, m, false); byte(ctx, (uint8_t)simm); }
      else { x86_mem_op(ctx, -1, false, OP1(0x81), 7, m, false); word(ctx, (uint32_t)uimm); }
      return cond;
    }
    if (ssa_vreg(s, vb) >= 0) {
      x86_mem_op(ctx, -1, wide, OP1(0x39), (unsigned)ssa_vreg(s, vb), m, false);
      return cond;
    }
    x86_mem_op(ctx, -1, wide, OP1(0x8b), X_R10, m, false);
    unsigned rb = ssa_get(e, b, X_R11);
    x86_reg_op(ctx, -1, wide, OP1(0x39), rb, X_R10, false);
    return cond;
  }
  bool wide = !w32;
  if (ssa_cmp_imm(s, a, w32, &imm) && !ssa_cmp_imm(s, b, w32, &imm)) { int32_t t = a; a = b; b = t; cond = ssa_swap(cond); }
  /* Fold a spilled left operand against an existing register. Immediate
     comparisons keep the register TEST/CMP forms used by branch fusion. */
  SsaValue *va = &s->values[a], *vb = &s->values[b];
  if (ssa_reg(s, (uint32_t)a) < 0 && ssa_slot(s, (uint32_t)a) >= 0 && ssa_reg(s, (uint32_t)b) >= 0) {
    x86_mem_op(ctx, -1, wide, OP1(0x39), (unsigned)ssa_reg(s, (uint32_t)b), ssa_slot_memory(e, va), false);
    return cond;
  }
  unsigned ra = ssa_get(e, a, X_R11);
  if (ssa_cmp_imm(s, b, w32, &imm)) {
    if (!imm) x86_reg_op(ctx, -1, wide, OP1(0x85), ra, ra, false); /* test */
    else if (imm >= -128 && imm <= 127) { x86_reg_op(ctx, -1, wide, OP1(0x83), 7, ra, false); byte(ctx, (uint8_t)imm); }
    else { x86_reg_op(ctx, -1, wide, OP1(0x81), 7, ra, false); word(ctx, (uint32_t)imm); }
    return cond;
  }
  if (ssa_reg(s, (uint32_t)b) < 0 && ssa_slot(s, (uint32_t)b) >= 0) { x86_mem_op(ctx, -1, wide, OP1(0x3b), ra, ssa_slot_memory(e, vb), false); return cond; }
  unsigned rb = ssa_get(e, b, X_R10);
  x86_reg_op(ctx, -1, wide, OP1(0x39), rb, ra, false);
  return cond;
}
/* d = a op b for two-address integer instructions. */
static void ssa_alu(SsaEmit *e, SsaValue *v, unsigned extension, unsigned char opcode, bool commutative) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  int32_t a = v->a, b = v->b, imm;
  bool wide = !v->w32;
  unsigned d = ssa_target(e, v);
  if (commutative && ssa_cmp_imm(s, a, v->w32, &imm) && !ssa_cmp_imm(s, b, v->w32, &imm)) { int32_t t = a; a = b; b = t; }
  if (ssa_cmp_imm(s, b, v->w32, &imm)) {
    x86_mov(ctx, d, ssa_get(e, a, d));
    if (imm >= -128 && imm <= 127) { x86_reg_op(ctx, -1, wide, OP1(0x83), extension, d, false); byte(ctx, (uint8_t)imm); }
    else { x86_reg_op(ctx, -1, wide, OP1(0x81), extension, d, false); word(ctx, (uint32_t)imm); }
    return;
  }
  SsaValue *vb = &s->values[b];
  if (ssa_reg(s, (uint32_t)b) >= 0 && (unsigned)ssa_reg(s, (uint32_t)b) == d && a != b) {
    if (commutative) { int32_t t = a; a = b; b = t; vb = &s->values[b]; }
    else { x86_mov(ctx, X_R10, d); x86_mov(ctx, d, ssa_get(e, a, d)); x86_reg_op(ctx, -1, wide, OP1(opcode), d, X_R10, false); return; }
  }
  x86_mov(ctx, d, ssa_get(e, a, d));
  if (ssa_reg(s, (uint32_t)b) < 0 && ssa_slot(s, (uint32_t)b) >= 0) x86_mem_op(ctx, -1, wide, OP1(opcode), d, ssa_slot_memory(e, vb), false);
  else x86_reg_op(ctx, -1, wide, OP1(opcode), d, ssa_get(e, b, X_R10), false);
}
static void ssa_float_op(SsaEmit *e, SsaValue *v, unsigned char opcode, bool commutative) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  int prefix = v->cls == SC_F32 ? 0xf3 : 0xf2;
  int32_t a = v->a, b = v->b;
  unsigned d = ssa_target(e, v);
  SsaValue *vb = &s->values[b];
  if (ctx->avx2) {
    unsigned pp = v->cls == SC_F32 ? 2u : 3u;
    unsigned ra = ssa_get(e, a, SSA_XS1);
    if (vb->op != SO_CONST && ssa_reg(s, (uint32_t)b) < 0)
      x86_vex_mem(ctx, 1, false, pp, false, d - X_XMM0, ra - X_XMM0, opcode, ssa_slot_memory(e, vb));
    else {
      unsigned rb = ssa_get(e, b, SSA_XS2);
      x86_vex_reg(ctx, 1, false, pp, false, d - X_XMM0, ra - X_XMM0, opcode, rb - X_XMM0);
    }
    return;
  }
  if (ssa_reg(s, (uint32_t)b) >= 0 && (unsigned)ssa_reg(s, (uint32_t)b) == d && a != b) {
    if (commutative) { int32_t t = a; a = b; b = t; vb = &s->values[b]; }
    else { x86_mov(ctx, SSA_XS2, d); x86_mov(ctx, d, ssa_get(e, a, d)); x86_reg_op(ctx, prefix, false, OP2(0x0f, opcode), d - X_XMM0, SSA_XS2 - X_XMM0, false); return; }
  }
  x86_mov(ctx, d, ssa_get(e, a, d));
  if (vb->op != SO_CONST && ssa_reg(s, (uint32_t)b) < 0) x86_mem_op(ctx, prefix, false, OP2(0x0f, opcode), d - X_XMM0, ssa_slot_memory(e, vb), false);
  else x86_reg_op(ctx, prefix, false, OP2(0x0f, opcode), d - X_XMM0, ssa_get(e, b, SSA_XS2) - X_XMM0, false);
}
static void ssa_extend_register(BackendContext *ctx, unsigned d, unsigned source, unsigned bits, bool sign) {
  if (bits == 1) { x86_mov(ctx, d, source); x86_reg_op(ctx, -1, false, OP1(0x83), 4, d, false); byte(ctx, 1); }
  else if (bits == 8) x86_reg_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbe) : OP2(0x0f, 0xb6), d, source, true);
  else if (bits == 16) x86_reg_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbf) : OP2(0x0f, 0xb7), d, source, false);
  else if (bits == 32) { if (sign) x86_reg_op(ctx, -1, true, OP1(0x63), d, source, false); else x86_reg_op(ctx, -1, false, OP1(0x89), source, d, false); }
  else x86_mov(ctx, d, source);
}
static void ssa_setcc(BackendContext *ctx, unsigned d, int cond) {
  x86_reg_op(ctx, -1, false, OP2(0x0f, x86_setcc[cond]), 0, d, true);
}
static void ssa_fail_raw(SsaEmit *e, unsigned char jcc, unsigned kind) {
  BackendContext *ctx = e->ctx;
  CODE(0x0f, jcc);
  size_t at = ctx->text.n; word(ctx, 0);
  e->stub_uses = ssa_grow(e->s, e->stub_uses, &e->stub_use_capacity, e->stub_use_count + 1, sizeof(*e->stub_uses));
  if (!e->s->failed) { e->stub_uses[e->stub_use_count].at = at; e->stub_uses[e->stub_use_count].origin = e->check_origin; e->stub_uses[e->stub_use_count].pos = e->check_pos;
    e->stub_uses[e->stub_use_count].values = e->check_values;
    e->stub_uses[e->stub_use_count].index = e->check_index; e->stub_uses[e->stub_use_count].limit = e->check_limit;
    e->stub_uses[e->stub_use_count++].kind = kind; }
}
/* Copies size bytes from [r11] to [r10] through RCX, forwards or backwards. */
static void ssa_copy_words(BackendContext *ctx, uint32_t size, bool backward) {
  uint32_t at = backward ? size : 0, remaining = size;
  while (remaining) {
    unsigned width = remaining >= 8 ? 8 : remaining >= 4 ? 4 : remaining >= 2 ? 2 : 1;
    if (backward) at -= width;
    SsaMemory from = {X_R11, -1, 1, (int32_t)at}, to = {X_R10, -1, 1, (int32_t)at};
    int prefix = width == 2 ? 0x66 : -1;
    x86_mem_op(ctx, prefix, width == 8, width == 1 ? OP1(0x8a) : OP1(0x8b), X_RCX, from, false);
    x86_mem_op(ctx, prefix, width == 8, width == 1 ? OP1(0x88) : OP1(0x89), X_RCX, to, false);
    if (!backward) at += width;
    remaining -= width;
  }
}
static void ssa_copy_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  uint32_t size = (uint32_t)ssa_aux(e->s, v);
  if (!size) return;
  bool inline_sse = ssa_aux2(e->s, v) && !ctx->no_float && size >= 16 && size <= 1024;
  if (size <= 64 || inline_sse) {
    /* Destination in R10, source in R11; RCX carries the data (or swap/loop scratch). */
    SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
    moves[0].dst_kind = moves[1].dst_kind = L_REG; moves[0].dst = X_R10; moves[1].dst = X_R11;
    moves[0].cls = moves[1].cls = SC_INT;
    if (moves[0].src_kind == L_REG && moves[0].src == X_R11 && moves[1].src_kind == L_REG && moves[1].src == X_R10) {
      x86_mov(ctx, X_RCX, X_R10); x86_mov(ctx, X_R10, X_R11); x86_mov(ctx, X_R11, X_RCX);
    } else if (moves[1].src_kind == L_REG && moves[1].src == X_R10) {
      ssa_transfer(e, L_REG, X_R11, moves[1].src_kind, moves[1].src, SC_INT, X_RCX);
      ssa_transfer(e, L_REG, X_R10, moves[0].src_kind, moves[0].src, SC_INT, X_RCX);
    } else {
      ssa_transfer(e, L_REG, X_R10, moves[0].src_kind, moves[0].src, SC_INT, X_RCX);
      ssa_transfer(e, L_REG, X_R11, moves[1].src_kind, moves[1].src, SC_INT, X_RCX);
    }
    if (inline_sse) {
      unsigned x1 = SSA_XS1 - X_XMM0, x2 = SSA_XS2 - X_XMM0;
      if (size > 128) {
        /* 129..1024 disjoint bytes: copy trailing 32B upfront, then 32B/iter SSE2 loop. */
        int32_t tail = (int32_t)(size - 32);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_R11, -1, 1, tail}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x2, (SsaMemory){X_R11, -1, 1, tail + 16}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x1, (SsaMemory){X_R10, -1, 1, tail}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x2, (SsaMemory){X_R10, -1, 1, tail + 16}, false);
        uint32_t chunks = (size - 1u) & ~31u;
        byte(ctx, 0xb9); word(ctx, chunks); /* mov ecx, chunks */
        size_t loop = ctx->text.n;
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_R11, -1, 1, 0}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x2, (SsaMemory){X_R11, -1, 1, 16}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x1, (SsaMemory){X_R10, -1, 1, 0}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x2, (SsaMemory){X_R10, -1, 1, 16}, false);
        CODE(0x49, 0x83, 0xc3, 0x20, 0x49, 0x83, 0xc2, 0x20, 0x83, 0xe9, 0x20, 0x0f, 0x85);
        word(ctx, (uint32_t)((int64_t)loop - (int64_t)(ctx->text.n + 4)));
        return;
      }
      uint32_t at = 0;
      for (; at + 32 <= size; at += 32) {
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_R11, -1, 1, (int32_t)at}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x2, (SsaMemory){X_R11, -1, 1, (int32_t)(at + 16)}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x1, (SsaMemory){X_R10, -1, 1, (int32_t)at}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x2, (SsaMemory){X_R10, -1, 1, (int32_t)(at + 16)}, false);
      }
      if (at + 16 <= size) {
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_R11, -1, 1, (int32_t)at}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x1, (SsaMemory){X_R10, -1, 1, (int32_t)at}, false);
        at += 16;
      }
      if (at < size) {
        int32_t tail = (int32_t)(size - 16);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_R11, -1, 1, tail}, false);
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x1, (SsaMemory){X_R10, -1, 1, tail}, false);
      }
      return;
    }
    if (ssa_aux2(e->s, v)) { ssa_copy_words(ctx, size, false); return; }
    CODE(0x4d, 0x39, 0xda, 0x0f, 0x86); size_t forward = ctx->text.n; word(ctx, 0); /* cmp r10, r11; jbe */
    ssa_copy_words(ctx, size, true);
    byte(ctx, 0xe9); size_t done = ctx->text.n; word(ctx, 0);
    patch_word(ctx, forward, (uint32_t)(ctx->text.n - forward - 4));
    ssa_copy_words(ctx, size, false);
    patch_word(ctx, done, (uint32_t)(ctx->text.n - done - 4));
    return;
  }
  SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
  moves[0].dst_kind = moves[1].dst_kind = L_REG; moves[0].dst = X_RDI; moves[1].dst = X_RSI;
  moves[0].cls = moves[1].cls = SC_INT;
  if (ctx->win64) CODE(0x56, 0x57); /* RSI and RDI are callee-saved on Windows */
  ssa_parallel(e, moves, 2);
  /* Reclaim dead stack frame regions and color non-overlapping temporary /
     non-escaping stack regions to shrink stack frames and keep hot locals in L1d. */
  if (ssa_aux2(e->s, v)) {
    CODE(0xb9); word(ctx, size);
    CODE(0xf3, 0xa4); /* rep movsb (ABI guarantees DF=0) */
  } else {
    /* The tree emitter's memmove: backwards only when the ranges overlap with
       the destination above the source. */
    CODE(0xb9); word(ctx, size);
    CODE(0x48, 0x39, 0xf7, 0x0f, 0x86); size_t forward = ctx->text.n; word(ctx, 0);
    CODE(0x48, 0x8d, 0x8e); word(ctx, size);
    CODE(0x48, 0x39, 0xcf, 0xb9); word(ctx, size);
    CODE(0x0f, 0x83); size_t disjoint = ctx->text.n; word(ctx, 0);
    CODE(0x48, 0x81, 0xc6); word(ctx, size - 1); CODE(0x48, 0x81, 0xc7); word(ctx, size - 1);
    CODE(0xfd, 0xf3, 0xa4, 0xfc, 0xe9); size_t done = ctx->text.n; word(ctx, 0);
    patch_word(ctx, forward, (uint32_t)(ctx->text.n - forward - 4));
    patch_word(ctx, disjoint, (uint32_t)(ctx->text.n - disjoint - 4));
    CODE(0xf3, 0xa4);
    patch_word(ctx, done, (uint32_t)(ctx->text.n - done - 4));
  }
  if (ctx->win64) CODE(0x5f, 0x5e);
}
static void ssa_zero_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  uint32_t size = (uint32_t)ssa_aux(e->s, v);
  if (!size) return;
  if (size <= 256) {
    /* Unaligned stores: 16 bytes at a time from a zeroed scratch register,
       then the tail. --no-float uses 8-byte immediate stores throughout. */
    SsaMemory m = ssa_address_of(e, v->a, -1, 1, 0, X_R10, X_R11);
    uint32_t at = 0;
    if (size >= 32 && !ctx->no_float) {
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), SSA_XS1 - X_XMM0, SSA_XS1 - X_XMM0, false); /* pxor */
      for (; size - at >= 16; at += 16) {
        SsaMemory slot = m; slot.disp += (int32_t)at;
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), SSA_XS1 - X_XMM0, slot, false); /* movdqu */
      }
    }
    while (at < size) {
      unsigned width = size - at >= 8 ? 8 : size - at >= 4 ? 4 : size - at >= 2 ? 2 : 1;
      SsaMemory slot = m; slot.disp += (int32_t)at;
      if (width == 1) { x86_mem_op(ctx, -1, false, OP1(0xc6), 0, slot, false); byte(ctx, 0); }
      else if (width == 2) { x86_mem_op(ctx, 0x66, false, OP1(0xc7), 0, slot, false); byte(ctx, 0); byte(ctx, 0); }
      else { x86_mem_op(ctx, -1, width == 8, OP1(0xc7), 0, slot, false); word(ctx, 0); }
      at += width;
    }
    return;
  }
  if (size <= 4096 && !ctx->no_float) {
    /* A loop of two 16-byte stores, then the tail: rep stosb costs a fixed
       30 or so cycles to start, which dominated a 296-byte status struct
       zeroed per loop iteration, and unrolled stores would cost about ten
       bytes of code per 16 bytes. R11 walks the bytes; R10 counts. */
    SsaMemory m = ssa_address_of(e, v->a, -1, 1, 0, X_R10, X_R11);
    x86_mem_op(ctx, -1, true, OP1(0x8d), X_R11, m, false);                                   /* lea r11, [address] */
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), SSA_XS1 - X_XMM0, SSA_XS1 - X_XMM0, false); /* pxor */
    CODE(0x41, 0xba); word(ctx, size / 32);                                                    /* mov r10d, size / 32 */
    size_t loop = ctx->text.n;
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), SSA_XS1 - X_XMM0, (SsaMemory){X_R11, -1, 1, 0}, false);  /* movdqu [r11] */
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), SSA_XS1 - X_XMM0, (SsaMemory){X_R11, -1, 1, 16}, false); /* movdqu [r11 + 16] */
    CODE(0x49, 0x83, 0xc3, 0x20);                                                              /* add r11, 32 */
    CODE(0x41, 0xff, 0xca);                                                                    /* dec r10d */
    CODE(0x0f, 0x85); word(ctx, (uint32_t)((int64_t)loop - (int64_t)(ctx->text.n + 4)));     /* jnz loop */
    uint32_t tail = size % 32, at = 0;
    if (tail >= 16) {
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), SSA_XS1 - X_XMM0, (SsaMemory){X_R11, -1, 1, 0}, false);
      at = 16;
    }
    while (at < tail) {
      unsigned width = tail - at >= 8 ? 8 : tail - at >= 4 ? 4 : tail - at >= 2 ? 2 : 1;
      SsaMemory slot = {X_R11, -1, 1, (int32_t)at};
      if (width == 1) { x86_mem_op(ctx, -1, false, OP1(0xc6), 0, slot, false); byte(ctx, 0); }
      else if (width == 2) { x86_mem_op(ctx, 0x66, false, OP1(0xc7), 0, slot, false); byte(ctx, 0); byte(ctx, 0); }
      else { x86_mem_op(ctx, -1, width == 8, OP1(0xc7), 0, slot, false); word(ctx, 0); }
      at += width;
    }
    return;
  }
  SsaMove move = ssa_source(e, v->a);
  if (ctx->win64) CODE(0x57);
  ssa_transfer(e, L_REG, X_RDI, move.src_kind, move.src, SC_INT, X_R10);
  CODE(0x31, 0xc0, 0xb9); word(ctx, size); CODE(0xfc, 0xf3, 0xaa);
  if (ctx->win64) CODE(0x5f);
}
/* #asm: the inputs into the registers the builder chose (one parallel
   move), the instructions from the built-in assembler, then every output
   from its register to where the allocator keeps it. */
uint8_t asm_target_arch(const BackendContext *ctx) {
  return ctx->a64 ? ASM_AARCH64 : ctx->rv64 ? ASM_RISCV64 : ctx->rv32 ? ASM_RISCV32 : ctx->t32 ? ASM_THUMB : ASM_X86_64;
}
static unsigned asm_relocation(const BackendContext *ctx, uint8_t kind) {
  switch (kind) {
  case ASM_RELOC_X86_PLT32: return R_X86_64_PLT32;
  case ASM_RELOC_X86_PC32: return 2; /* R_X86_64_PC32 */
  case ASM_RELOC_A64_CALL26: return R_AARCH64_CALL26;
  case ASM_RELOC_A64_JUMP26: return 282; /* R_AARCH64_JUMP26 */
  case ASM_RELOC_RV_CALL: return 19; /* R_RISCV_CALL_PLT */
  case ASM_RELOC_ARM_THM_CALL: return 10;
  case ASM_RELOC_ARM_THM_JUMP24: return 30;
  default: (void)ctx; return 0;
  }
}
/* Splits a template into lines for the assembler. */
size_t asm_lines(const DynIrString *text, const char **lines, size_t *lengths, size_t capacity) {
  size_t count = 0, begin = 0;
  for (size_t i = 0; i <= text->length && count < capacity; ++i)
    if (i == text->length || text->data[i] == '\n') {
      lines[count] = (const char *)text->data + begin;
      lengths[count++] = i - begin;
      begin = i + 1;
    }
  return count;
}
/* Encodes an #asm block at the current text position with the given hole
   values; fixups become relocations against the hole's function symbol. */
bool asm_place(BackendContext *ctx, const DynIrProgram *ir, DynExprId expression, const AsmHoleInfo *infos,
                      const AsmHoleValue *values, const uint32_t *symbols, size_t limit) {
  const DynIrExpr *x = &ir->expressions[expression];
  const char *lines[256];
  size_t lengths[256];
  size_t n = asm_lines(&ir->strings[x->integer], lines, lengths, 256);
  if (limit && limit < n) n = limit;
  AsmBlock block;
  unsigned char stack_out[256];
  AsmOutput out = {.bytes = stack_out, .capacity = sizeof(stack_out), .borrowed = true};
  char error[256];
  bool ok = asm_parse(asm_target_arch(ctx), lines, lengths, n, infos, x->item_count, &block) &&
            asm_encode(&block, values, &out, error, sizeof(error));
  if (!ok) {
    backend_report(ctx, "#asm cannot be encoded here: %s\n", block.error[0] ? block.error : error);
    asm_block_free(&block);
    asm_output_free(&out);
    return false;
  }
  size_t fixup = 0;
  for (size_t i = 0; i < out.count; ++i) {
    while (fixup < out.fixup_count && out.fixups[fixup].offset == i) {
      const AsmFixup *f = &out.fixups[fixup++];
      unsigned symbol = 0;
      for (uint32_t h = 0; h < x->item_count; ++h)
        if (values[h].as == ASM_OPERAND_SYMBOL && values[h].symbol && !strcmp(values[h].symbol, f->symbol)) symbol = symbols[h];
      unsigned type = asm_relocation(ctx, f->kind);
      if (!symbol || !type) {
        backend_report(ctx, "#asm: %s cannot refer to %s here\n", "an instruction", f->symbol);
        asm_block_free(&block);
        asm_output_free(&out);
        return false;
      }
      be_relocate(ctx, symbol, type, f->addend);
    }
    byte(ctx, out.bytes[i]);
  }
  asm_block_free(&block);
  asm_output_free(&out);
  return true;
}
void ssa_asm_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  Ssa *s = e->s;
  struct SsaAsm *info = &s->asm_blocks[ssa_aux(s, v)];
  SsaMove moves[64];
  uint32_t n = 0;
  for (uint32_t i = 0; i < ssa_val_count(s, v) && n < 64; ++i) {
    moves[n] = ssa_source(e, (int32_t)s->lists[ssa_val_list(s, v) + i]);
    moves[n].dst_kind = L_REG;
    moves[n].dst = info->input_reg[i];
    moves[n].cls = SC_INT;
    ++n;
  }
  ssa_parallel(e, moves, n);
  if (!asm_place(ctx, s->ir, info->expression, info->infos, info->values, info->symbols, info->lines)) {
    ctx->text.failed = true;
    return;
  }
  n = 0;
  int32_t vid = (int32_t)(v - s->values);
  for (int32_t id = s->val_links[vid].next; id >= 0 && n < 64; id = s->val_links[id].next) {
    SsaValue *out = &s->values[id];
    if (out->op != SO_ASM_OUT || out->a != vid) break;
    if (!ssa_located(s, out) || (ssa_vreg(s, out) < 0 && ssa_vslot(s, out) < 0 && ssa_vslot(s, out) != -2)) continue;
    moves[n].src_kind = L_REG;
    moves[n].src = ssa_aux(s, out);
    moves[n].cls = SC_INT;
    ssa_destination(e, &moves[n], id);
    ++n;
  }
  ssa_parallel(e, moves, n);
}
static void ssa_fill_memory(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  uint8_t fill_byte = (uint8_t)ssa_aux2(e->s, v);
  if (ctx->win64) CODE(0x57); /* RDI is callee-saved on Windows. */
  if (v->b >= 0) {
    SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
    moves[0].dst_kind = L_REG; moves[0].dst = X_RDI; moves[0].cls = SC_INT;
    moves[1].dst_kind = L_REG; moves[1].dst = X_RCX; moves[1].cls = SC_INT;
    ssa_parallel(e, moves, 2);
    if (ctx->no_float) {
      if (!fill_byte) { CODE(0x31, 0xc0); }
      else { CODE(0xb8); word(ctx, fill_byte); }
      CODE(0xfc, 0xf3, 0xaa); /* cld; rep stosb */
    } else if (ctx->avx2) {
      unsigned xmm = SSA_XS1 - X_XMM0;
      CODE(0x48, 0x83, 0xf9, 0x20, 0x0f, 0x82); size_t lt32 = ctx->text.n; word(ctx, 0); /* cmp rcx, 32; jb lt32 */
      if (!fill_byte) {
        x86_vex_reg(ctx, 1, false, 0, true, xmm, xmm, 0x57, xmm); /* vxorps ymm, ymm, ymm */
      } else {
        x86_move_immediate(ctx, X_RAX, UINT64_C(0x0101010101010101) * fill_byte);
        x86_vex_reg(ctx, 1, true, 1, false, xmm, 0, 0x6e, X_RAX); /* vmovq xmm, rax */
        x86_vex_reg(ctx, 2, false, 1, true, xmm, 0, 0x59, xmm);   /* vpbroadcastq ymm, xmm */
      }
      CODE(0x48, 0x81, 0xf9); word(ctx, 128); CODE(0x0f, 0x82); size_t lt128 = ctx->text.n; word(ctx, 0); /* cmp rcx, 128; jb lt128 */
      size_t loop = ctx->text.n;
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 0});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 32});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 64});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 96});
      CODE(0x48, 0x81, 0xc7); word(ctx, 128); /* add rdi, 128 */
      CODE(0x48, 0x81, 0xe9); word(ctx, 128); /* sub rcx, 128 */
      CODE(0x48, 0x81, 0xf9); word(ctx, 128); CODE(0x0f, 0x83); word(ctx, (uint32_t)((int64_t)loop - (int64_t)(ctx->text.n + 4)));
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, X_RCX, 1, -128});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, X_RCX, 1, -96});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, X_RCX, 1, -64});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, X_RCX, 1, -32});
      if (!e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
      CODE(0xe9); size_t done1 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt128, (uint32_t)(ctx->text.n - lt128 - 4));
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 0});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, X_RCX, 1, -32});
      CODE(0x48, 0x83, 0xf9, 0x40, 0x0f, 0x86); size_t le64 = ctx->text.n; word(ctx, 0); /* cmp rcx, 64; jbe le64 */
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 32});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, X_RCX, 1, -64});
      patch_word(ctx, le64, (uint32_t)(ctx->text.n - le64 - 4));
      if (!e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
      CODE(0xe9); size_t done2 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt32, (uint32_t)(ctx->text.n - lt32 - 4));
      CODE(0x48, 0x83, 0xf9, 0x10, 0x0f, 0x82); size_t lt16 = ctx->text.n; word(ctx, 0); /* cmp rcx, 16; jb lt16 */
      if (!fill_byte) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), xmm, xmm, false);
      } else {
        x86_move_immediate(ctx, X_RAX, UINT64_C(0x0101010101010101) * fill_byte);
        x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), xmm, X_RAX, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6c), xmm, xmm, false);
      }
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, X_RCX, 1, -16}, false);
      CODE(0xe9); size_t done3 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt16, (uint32_t)(ctx->text.n - lt16 - 4));
      if (!fill_byte) { CODE(0x31, 0xc0); }
      else { x86_move_immediate(ctx, X_RAX, UINT64_C(0x0101010101010101) * fill_byte); }
      CODE(0x48, 0x83, 0xf9, 0x08, 0x0f, 0x82); size_t lt8 = ctx->text.n; word(ctx, 0);
      x86_mem_op(ctx, -1, true, OP1(0x89), X_RAX, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, -1, true, OP1(0x89), X_RAX, (SsaMemory){X_RDI, X_RCX, 1, -8}, false);
      CODE(0xe9); size_t done4 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt8, (uint32_t)(ctx->text.n - lt8 - 4));
      CODE(0x48, 0x83, 0xf9, 0x04, 0x0f, 0x82); size_t lt4 = ctx->text.n; word(ctx, 0);
      x86_mem_op(ctx, -1, false, OP1(0x89), X_RAX, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, -1, false, OP1(0x89), X_RAX, (SsaMemory){X_RDI, X_RCX, 1, -4}, false);
      CODE(0xe9); size_t done5 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt4, (uint32_t)(ctx->text.n - lt4 - 4));
      CODE(0x48, 0x83, 0xf9, 0x02, 0x0f, 0x82); size_t lt2 = ctx->text.n; word(ctx, 0);
      x86_mem_op(ctx, 0x66, false, OP1(0x89), X_RAX, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, 0x66, false, OP1(0x89), X_RAX, (SsaMemory){X_RDI, X_RCX, 1, -2}, false);
      CODE(0xe9); size_t done6 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt2, (uint32_t)(ctx->text.n - lt2 - 4));
      CODE(0x48, 0x85, 0xc9, 0x0f, 0x84); size_t done7 = ctx->text.n; word(ctx, 0);
      x86_mem_op(ctx, -1, false, OP1(0x88), X_RAX, (SsaMemory){X_RDI, -1, 1, 0}, false);
      size_t end_pc = ctx->text.n;
      patch_word(ctx, done1, (uint32_t)(end_pc - done1 - 4));
      patch_word(ctx, done2, (uint32_t)(end_pc - done2 - 4));
      patch_word(ctx, done3, (uint32_t)(end_pc - done3 - 4));
      patch_word(ctx, done4, (uint32_t)(end_pc - done4 - 4));
      patch_word(ctx, done5, (uint32_t)(end_pc - done5 - 4));
      patch_word(ctx, done6, (uint32_t)(end_pc - done6 - 4));
      patch_word(ctx, done7, (uint32_t)(end_pc - done7 - 4));
    } else {
      unsigned xmm = SSA_XS1 - X_XMM0;
      CODE(0x48, 0x83, 0xf9, 0x10, 0x0f, 0x82); size_t lt16 = ctx->text.n; word(ctx, 0); /* cmp rcx, 16; jb lt16 */
      if (!fill_byte) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), xmm, xmm, false); /* pxor xmm14, xmm14 */
      } else {
        x86_move_immediate(ctx, X_RAX, UINT64_C(0x0101010101010101) * fill_byte);
        x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), xmm, X_RAX, false);  /* movq xmm14, rax */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6c), xmm, xmm, false);   /* punpcklqdq xmm14, xmm14 */
      }
      CODE(0x48, 0x83, 0xf9, 0x40, 0x0f, 0x82); size_t lt64 = ctx->text.n; word(ctx, 0); /* cmp rcx, 64; jb lt64 */
      size_t loop = ctx->text.n;
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 16}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 32}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 48}, false);
      CODE(0x48, 0x83, 0xc7, 0x40, 0x48, 0x83, 0xe9, 0x40); /* add rdi, 64; sub rcx, 64 */
      CODE(0x48, 0x83, 0xf9, 0x40, 0x0f, 0x83); word(ctx, (uint32_t)((int64_t)loop - (int64_t)(ctx->text.n + 4))); /* cmp rcx, 64; jae loop */
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, X_RCX, 1, -64}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, X_RCX, 1, -48}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, X_RCX, 1, -32}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, X_RCX, 1, -16}, false);
      CODE(0xe9); size_t done1 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt64, (uint32_t)(ctx->text.n - lt64 - 4));
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, X_RCX, 1, -16}, false);
      CODE(0x48, 0x83, 0xf9, 0x20, 0x0f, 0x86); size_t done2 = ctx->text.n; word(ctx, 0); /* cmp rcx, 32; jbe done */
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 16}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, X_RCX, 1, -32}, false);
      CODE(0xe9); size_t done3 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt16, (uint32_t)(ctx->text.n - lt16 - 4));
      if (!fill_byte) { CODE(0x31, 0xc0); }
      else { x86_move_immediate(ctx, X_RAX, UINT64_C(0x0101010101010101) * fill_byte); }
      CODE(0x48, 0x83, 0xf9, 0x08, 0x0f, 0x82); size_t lt8 = ctx->text.n; word(ctx, 0); /* cmp rcx, 8; jb lt8 */
      x86_mem_op(ctx, -1, true, OP1(0x89), X_RAX, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, -1, true, OP1(0x89), X_RAX, (SsaMemory){X_RDI, X_RCX, 1, -8}, false);
      CODE(0xe9); size_t done4 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt8, (uint32_t)(ctx->text.n - lt8 - 4));
      CODE(0x48, 0x83, 0xf9, 0x04, 0x0f, 0x82); size_t lt4 = ctx->text.n; word(ctx, 0); /* cmp rcx, 4; jb lt4 */
      x86_mem_op(ctx, -1, false, OP1(0x89), X_RAX, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, -1, false, OP1(0x89), X_RAX, (SsaMemory){X_RDI, X_RCX, 1, -4}, false);
      CODE(0xe9); size_t done5 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt4, (uint32_t)(ctx->text.n - lt4 - 4));
      CODE(0x48, 0x83, 0xf9, 0x02, 0x0f, 0x82); size_t lt2 = ctx->text.n; word(ctx, 0); /* cmp rcx, 2; jb lt2 */
      x86_mem_op(ctx, 0x66, false, OP1(0x89), X_RAX, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, 0x66, false, OP1(0x89), X_RAX, (SsaMemory){X_RDI, X_RCX, 1, -2}, false);
      CODE(0xe9); size_t done6 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, lt2, (uint32_t)(ctx->text.n - lt2 - 4));
      CODE(0x48, 0x85, 0xc9, 0x0f, 0x84); size_t done7 = ctx->text.n; word(ctx, 0); /* test rcx, rcx; jz done */
      x86_mem_op(ctx, -1, false, OP1(0x88), X_RAX, (SsaMemory){X_RDI, -1, 1, 0}, false);
      size_t end_pc = ctx->text.n;
      patch_word(ctx, done1, (uint32_t)(end_pc - done1 - 4));
      patch_word(ctx, done2, (uint32_t)(end_pc - done2 - 4));
      patch_word(ctx, done3, (uint32_t)(end_pc - done3 - 4));
      patch_word(ctx, done4, (uint32_t)(end_pc - done4 - 4));
      patch_word(ctx, done5, (uint32_t)(end_pc - done5 - 4));
      patch_word(ctx, done6, (uint32_t)(end_pc - done6 - 4));
      patch_word(ctx, done7, (uint32_t)(end_pc - done7 - 4));
    }
  } else {
    uint32_t size = (uint32_t)ssa_aux(e->s, v);
    SsaMove move = ssa_source(e, v->a);
    ssa_transfer(e, L_REG, X_RDI, move.src_kind, move.src, SC_INT, X_R10);
    if (ctx->no_float || size < 64) {
      if (!fill_byte) { CODE(0x31, 0xc0); }
      else { CODE(0xb8); word(ctx, fill_byte); }
      CODE(0xb9); word(ctx, size);
      CODE(0xfc, 0xf3, 0xaa); /* cld; rep stosb */
    } else if (ctx->avx2 && size >= 128) {
      unsigned xmm = SSA_XS1 - X_XMM0;
      if (!fill_byte) {
        x86_vex_reg(ctx, 1, false, 0, true, xmm, xmm, 0x57, xmm); /* vxorps ymm, ymm, ymm */
      } else {
        x86_move_immediate(ctx, X_RAX, UINT64_C(0x0101010101010101) * fill_byte);
        x86_vex_reg(ctx, 1, true, 1, false, xmm, 0, 0x6e, X_RAX); /* vmovq xmm, rax */
        x86_vex_reg(ctx, 2, false, 1, true, xmm, 0, 0x59, xmm);   /* vpbroadcastq ymm, xmm */
      }
      uint32_t iters = size / 128, rem = size % 128;
      CODE(0xb9); word(ctx, iters); /* mov ecx, size / 128 */
      size_t loop = ctx->text.n;
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 0});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 32});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 64});
      x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 96});
      CODE(0x48, 0x81, 0xc7); word(ctx, 128); /* add rdi, 128 */
      CODE(0xff, 0xc9); /* dec ecx */
      CODE(0x0f, 0x85); word(ctx, (uint32_t)((int64_t)loop - (int64_t)(ctx->text.n + 4)));
      uint32_t at = 0;
      for (; rem - at >= 32; at += 32)
        x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, (int32_t)at});
      if (at < rem)
        x86_vex_mem(ctx, 1, false, 2, true, xmm, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, (int32_t)rem - 32});
      if (!e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
    } else {
      unsigned xmm = SSA_XS1 - X_XMM0;
      if (!fill_byte) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0xef), xmm, xmm, false); /* pxor xmm14, xmm14 */
      } else {
        x86_move_immediate(ctx, X_RAX, UINT64_C(0x0101010101010101) * fill_byte);
        x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), xmm, X_RAX, false);  /* movq xmm14, rax */
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6c), xmm, xmm, false);   /* punpcklqdq xmm14, xmm14 */
      }
      uint32_t iters = size / 64, rem = size % 64;
      CODE(0xb9); word(ctx, iters); /* mov ecx, size / 64 */
      size_t loop = ctx->text.n;
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 16}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 32}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, 48}, false);
      CODE(0x48, 0x83, 0xc7, 0x40); /* add rdi, 64 */
      CODE(0xff, 0xc9); /* dec ecx */
      CODE(0x0f, 0x85); word(ctx, (uint32_t)((int64_t)loop - (int64_t)(ctx->text.n + 4))); /* jnz loop */
      uint32_t at = 0;
      for (; rem - at >= 16; at += 16)
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, (int32_t)at}, false);
      if (at < rem)
        x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), xmm, (SsaMemory){X_RDI, -1, 1, (int32_t)rem - 16}, false);
    }
  }
  if (ctx->win64) CODE(0x5f);
}
/* SSE2 only. No vector load crosses the logical end; the byte tail also
   handles a null zero-length slice without dereferencing its address. */
static void ssa_byte_count_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  SsaMove moves[3] = {ssa_source(e, v->a), ssa_source(e, v->b), ssa_source(e, v->c)};
  unsigned registers[3] = {X_R10, X_R11, X_RCX};
  for (unsigned i = 0; i < 3; ++i) {
    moves[i].dst_kind = L_REG; moves[i].dst = registers[i]; moves[i].cls = SC_INT;
  }
  ssa_parallel(e, moves, 3);
  size_t loop = ctx->text.n;
  CODE(0x49,0x83,0xfb,0x10); /* remaining >= 16 */
  size_t short_tail = isa_branch(ctx, CC_B);
  CODE(0x48,0x83,0xf9,0xef); /* count <= UINT64_MAX - 16 */
  size_t overflow_tail = isa_branch(ctx, CC_A);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xef), SSA_XS2 - X_XMM0, SSA_XS2 - X_XMM0, false);
  bool data_loaded = false;
  for (unsigned i = 0; i < (unsigned)ssa_aux2(e->s, v); ++i) {
    unsigned term = (unsigned)((uint64_t)ssa_aux(e->s, v) >> (10 * i)) & 1023, value = term & 255;
    if ((term & 256) && value == 0) {
      /* LT zero is false; its inverse is true for every unsigned byte. */
      if (term & 512) {
        x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x74), SSA_XS3 - X_XMM0, SSA_XS3 - X_XMM0, false);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xeb), SSA_XS2 - X_XMM0, SSA_XS3 - X_XMM0, false);
      }
      continue;
    }
    if (!data_loaded) {
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f,0x6f), SSA_XS1 - X_XMM0, (SsaMemory){X_R10,-1,1,0}, false);
      data_loaded = true;
    }
    CODE(0xb8); word(ctx, (uint32_t)(term & 256 ? value - 1 : value) * UINT32_C(0x01010101));
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x6e), SSA_XS3 - X_XMM0, X_RAX, false);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), SSA_XS3 - X_XMM0, SSA_XS3 - X_XMM0, false); byte(ctx, 0);
    if (term & 256) {
      /* Saturated byte subtraction is zero exactly when data < value. */
      x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xd8), SSA_XS1 - X_XMM0, SSA_XS3 - X_XMM0, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xef), SSA_XS3 - X_XMM0, SSA_XS3 - X_XMM0, false);
      data_loaded = false;
    }
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x74), SSA_XS3 - X_XMM0, SSA_XS1 - X_XMM0, false);
    if (term & 512) {
      x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x74), SSA_XS1 - X_XMM0, SSA_XS1 - X_XMM0, false);
      x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xef), SSA_XS3 - X_XMM0, SSA_XS1 - X_XMM0, false);
      data_loaded = false;
    }
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xeb), SSA_XS2 - X_XMM0, SSA_XS3 - X_XMM0, false);
  }
  /* One count per matching lane, with no byte-lane accumulation overflow. */
  CODE(0xb8); word(ctx, UINT32_C(0x01010101));
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x6e), SSA_XS3 - X_XMM0, X_RAX, false);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), SSA_XS3 - X_XMM0, SSA_XS3 - X_XMM0, false); byte(ctx, 0);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xdb), SSA_XS2 - X_XMM0, SSA_XS3 - X_XMM0, false);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xef), SSA_XS1 - X_XMM0, SSA_XS1 - X_XMM0, false);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xf6), SSA_XS2 - X_XMM0, SSA_XS1 - X_XMM0, false);
  x86_reg_op(ctx, 0x66, true, OP2(0x0f,0x7e), SSA_XS2 - X_XMM0, X_RDX, false);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x73), 3, SSA_XS2 - X_XMM0, false); byte(ctx, 8);
  x86_reg_op(ctx, 0x66, true, OP2(0x0f,0x7e), SSA_XS2 - X_XMM0, X_RAX, false);
  CODE(0x48,0x01,0xd1,0x48,0x01,0xc1,0x49,0x83,0xc2,0x10,0x49,0x83,0xeb,0x10);
  isa_patch(ctx, isa_branch(ctx, -1), loop);
  isa_patch(ctx, short_tail, ctx->text.n); isa_patch(ctx, overflow_tail, ctx->text.n);
  CODE(0x4d,0x85,0xdb);
  size_t empty = isa_branch(ctx, CC_E), scalar = ctx->text.n;
  x86_mem_op(ctx, -1, false, OP2(0x0f,0xb6), X_RAX, (SsaMemory){X_R10,-1,1,0}, false);
  size_t matches[3];
  for (unsigned i = 0; i < (unsigned)ssa_aux2(e->s, v); ++i) {
    unsigned term = (unsigned)((uint64_t)ssa_aux(e->s, v) >> (10 * i)) & 1023;
    if ((term & 255) <= 127) { CODE(0x83,0xf8); byte(ctx, term & 255); }
    else { CODE(0x3d); word(ctx, term & 255); }
    Cond condition = term & 256 ? CC_B : CC_E;
    matches[i] = isa_branch(ctx, term & 512 ? ssa_negate(condition) : condition);
  }
  size_t miss = isa_branch(ctx, -1);
  for (unsigned i = 0; i < (unsigned)ssa_aux2(e->s, v); ++i) isa_patch(ctx, matches[i], ctx->text.n);
  CODE(0x48,0x83,0xc1,1);
  ssa_fail_when(e, CC_B, GUARD_OVERFLOW);
  isa_patch(ctx, miss, ctx->text.n);
  CODE(0x49,0xff,0xc2,0x49,0xff,0xcb);
  isa_patch(ctx, isa_branch(ctx, CC_NE), scalar);
  isa_patch(ctx, empty, ctx->text.n);
  ssa_put(e, v, X_RCX);
}
/* Lanes match the scalar order unless dst sits less than one vector above src;
   then a later element reads an earlier write, and every element runs alone. */
/* SO_VLOOP: rcx is the index, rdx the end of the vector part, r8-r11 the
   arrays, xmm14/xmm15 temporaries; the program assigned xmm0-13. */
static void vp_sse(BackendContext *ctx, int prefix, unsigned opcode, unsigned to, unsigned from) {
  x86_reg_op(ctx, prefix, false, OP2(0x0f, opcode), to, from, false);
}
/* shufps to, from: lanes a, b of to, then c, d of from. */
static void vp_shuffle(BackendContext *ctx, unsigned to, unsigned from, unsigned a, unsigned b, unsigned c, unsigned d) {
  vp_sse(ctx, -1, 0xc6, to, from); byte(ctx, a | b << 2 | c << 4 | d << 6);
}
static void vp_copy(BackendContext *ctx, unsigned to, unsigned from) {
  if (to != from) vp_sse(ctx, -1, 0x28, to, from);
}
static void vp_element(BackendContext *ctx, unsigned opcode, unsigned reg, unsigned base, unsigned scale, int32_t at) {
  x86_mem_op(ctx, -1, false, OP2(0x0f, opcode), reg, (SsaMemory){(int)(X_R8 + base), X_RCX, scale, at}, false);
}
static void ssa_vloop_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  const uint32_t *w = &e->s->lists[ssa_val_list(e->s, v)];
  int32_t frame = (int32_t)ssa_aux(e->s, &e->s->values[v->a]);
  uint32_t bases = w[0], sums_at = w[8], inputs_at = w[9], ops = w[3], step = w[16];
  const uint32_t *stride = w + 4, *scale = w + 12, *program = w + VP_HEADER;
  const unsigned t1 = 14, t2 = 15;
  uint32_t counter_step = w[17], bytes = w[18] & 0xff;
  bool wide = bytes == 8, integer = (w[18] >> 8) & 1;
  bool avx2 = (w[18] >> 9) & 1, u27_guard = (w[18] >> 10) & 1;
  uint32_t lanes = (avx2 ? 32u : 16u) / bytes;
  int packed = wide ? 0x66 : -1, single = wide ? 0xf2 : 0xf3;
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_RAX, (SsaMemory){X_RBP, -1, 1, frame}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_RDX, (SsaMemory){X_RBP, -1, 1, frame + 8}, false);
  x86_reg_op(ctx, -1, true, OP1(0x39), X_RDX, X_RAX, false);              /* cmp rax, rdx */
  size_t skips[2 + VP_MAX_BASES + VP_MAX_BASES * VP_MAX_BASES]; unsigned skip_count = 0;
  skips[skip_count++] = isa_branch(ctx, CC_AE);
  /* The scalar loop runs ceil((end - i) / step) times; the vector part runs
     rdi of them, whole groups of four. */
  x86_reg_op(ctx, -1, true, OP1(0x29), X_RAX, X_RDX, false);              /* sub rdx, rax */
  x86_reg_op(ctx, -1, true, OP1(0x89), X_RDX, X_RAX, false);              /* mov rax, rdx */
  if (counter_step > 1) {
    CODE(0x48, 0x83, 0xc0); byte(ctx, counter_step - 1);                  /* add rax, step - 1 */
    x86_move_immediate(ctx, X_RSI, counter_step);
    CODE(0x31, 0xd2);                                                     /* xor edx, edx */
    CODE(0x48, 0xf7, 0xf6);                                               /* div rsi */
  }
  CODE(0x48, 0x83, 0xe0); byte(ctx, 256 - lanes);                        /* and rax, -lanes */
  skips[skip_count++] = isa_branch(ctx, CC_E);
  x86_reg_op(ctx, -1, true, OP1(0x89), X_RAX, X_RDI, false);              /* mov rdi, rax */
  /* Every checked index of the vector part is below i + rdi <= length. */
  for (uint32_t k = 0; k < w[10]; ++k) {
    x86_mem_op(ctx, -1, true, OP1(0x8b), X_RSI, (SsaMemory){X_RBP, -1, 1, frame}, false);
    x86_reg_op(ctx, -1, true, OP1(0x01), X_RDI, X_RSI, false);            /* add rsi, rdi */
    x86_mem_op(ctx, -1, true, OP1(0x3b), X_RSI, (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(w[11] + 8 * k)}, false);
    skips[skip_count++] = isa_branch(ctx, CC_A);
  }
  /* rcx walks the address index from its start to rdx. */
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_RCX, (SsaMemory){X_RBP, -1, 1, frame + 16}, false);
  x86_reg_op(ctx, -1, true, OP1(0x89), X_RDI, X_RDX, false);              /* mov rdx, rdi */
  if (step > 1) { CODE(0x48, 0x6b, 0xd2); byte(ctx, step); }             /* imul rdx, rdx, step */
  x86_reg_op(ctx, -1, true, OP1(0x01), X_RCX, X_RDX, false);              /* add rdx, rcx */
  for (uint32_t j = 0; j < ops; ++j) {
    if (program[VP_WORDS * j] != VP_INDEX) continue;
    x86_move_immediate(ctx, X_RAX, UINT64_C(0x80000000));
    x86_reg_op(ctx, -1, true, OP1(0x39), X_RAX, X_RDX, false);            /* cmp rdx, 2^31 */
    skips[skip_count++] = isa_branch(ctx, CC_A);
    break;
  }
  for (uint32_t k = 0; k < bases; ++k)
    x86_mem_op(ctx, -1, true, OP1(0x8b), X_R8 + k, (SsaMemory){X_RBP, -1, 1, frame + 24 + 8 * (int32_t)k}, false);
  /* Each stored array's bytes over the vector part, [base + rcx*scale,
     base + rdx*scale), against every other array's. */
  for (uint32_t a = 0; a < bases; ++a) {
    bool stored = false;
    for (uint32_t j = 0; j < ops; ++j) {
      const uint32_t *o = program + VP_WORDS * j;
      stored |= (o[0] == VP_STORE || o[0] == VP_STORE2 || o[0] == VP_STORE3) && o[4] == a;
    }
    if (!stored) continue;
    for (uint32_t b = 0; b < bases; ++b) {
      if (b == a) continue;
      x86_mem_op(ctx, -1, true, OP1(0x8d), X_RAX, (SsaMemory){(int)(X_R8 + a), X_RCX, scale[a], 0}, false);
      x86_mem_op(ctx, -1, true, OP1(0x8d), X_RSI, (SsaMemory){(int)(X_R8 + b), X_RDX, scale[b], 0}, false);
      x86_reg_op(ctx, -1, true, OP1(0x39), X_RSI, X_RAX, false);          /* cmp rax, rsi */
      size_t fine = isa_branch(ctx, CC_AE);
      x86_mem_op(ctx, -1, true, OP1(0x8d), X_RAX, (SsaMemory){(int)(X_R8 + b), X_RCX, scale[b], 0}, false);
      x86_mem_op(ctx, -1, true, OP1(0x8d), X_RSI, (SsaMemory){(int)(X_R8 + a), X_RDX, scale[a], 0}, false);
      x86_reg_op(ctx, -1, true, OP1(0x39), X_RSI, X_RAX, false);
      skips[skip_count++] = isa_branch(ctx, CC_B);
      isa_patch(ctx, fine, ctx->text.n);
    }
  }
  for (uint32_t j = 0; j < ops; ++j) {
    const uint32_t *o = program + VP_WORDS * j;
    if (avx2) {
      if (o[0] == VP_CONST) {
        x86_move_immediate(ctx, X_RAX, wide ? (uint64_t)o[3] << 32 | o[5] : o[5]);
        x86_vex_reg(ctx, 1, wide, 1, false, o[1], 0, 0x6e, X_RAX);          /* vmovq/vmovd */
        x86_vex_reg(ctx, 2, false, 1, true, o[1], 0, wide ? 0x59 : 0x58, o[1]); /* vpbroadcastq/d */
      } else if (o[0] == VP_BCAST) {
        SsaMemory bm = {X_RBP, -1, 1, frame + (int32_t)(inputs_at + bytes * o[4])};
        x86_vex_mem(ctx, 2, false, 1, true, o[1], 0, wide ? 0x59 : 0x58, bm);
      } else if (o[0] == VP_SUM && integer) {
        x86_vex_mem(ctx, 1, false, 1, false, o[1], 0, 0x6e,
                    (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + 8 * o[4])});
      } else if (o[0] == VP_SUM) {
        x86_vex_mem(ctx, 1, false, wide ? 3u : 2u, false, o[1], 0, 0x10,
                    (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + bytes * o[4])});
      }
      continue;
    }
    if (o[0] == VP_CONST) {
      x86_move_immediate(ctx, X_RAX, wide ? (uint64_t)o[3] << 32 | o[5] : o[5]);
      x86_reg_op(ctx, 0x66, wide, OP2(0x0f, 0x6e), o[1], X_RAX, false);   /* movd / movq */
      if (wide) vp_sse(ctx, 0x66, 0x14, o[1], o[1]);                      /* unpcklpd */
      else vp_shuffle(ctx, o[1], o[1], 0, 0, 0, 0);
    } else if (o[0] == VP_BCAST && integer && !wide) {
      x86_mem_op(ctx, 0x66, false, OP2(0x0f, 0x6e), o[1], (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(inputs_at + 4 * o[4])}, false);
      vp_sse(ctx, 0x66, 0x70, o[1], o[1]); byte(ctx, 0);                  /* pshufd */
    } else if (o[0] == VP_SUM && integer) {
      /* Lane 0 starts at the sum's low 32 bits, the others at zero. */
      x86_mem_op(ctx, 0x66, false, OP2(0x0f, 0x6e), o[1], (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + 8 * o[4])}, false);
    } else if (o[0] == VP_BCAST) {
      x86_mem_op(ctx, single, false, OP2(0x0f, 0x10), o[1], (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(inputs_at + bytes * o[4])}, false);
      if (wide) vp_sse(ctx, 0x66, 0x14, o[1], o[1]);
      else vp_shuffle(ctx, o[1], o[1], 0, 0, 0, 0);
    } else if (o[0] == VP_SUM) {
      x86_mem_op(ctx, single, false, OP2(0x0f, 0x10), o[1], (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + bytes * o[4])}, false);
    } else if (o[0] == VP_LANES) {
      x86_move_immediate(ctx, X_RAX, UINT64_C(0x0000000100000000));
      x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), o[1], X_RAX, false);   /* movq */
      x86_move_immediate(ctx, X_RAX, UINT64_C(0x0000000300000002));
      x86_reg_op(ctx, 0x66, true, OP2(0x0f, 0x6e), 14, X_RAX, false);
      vp_sse(ctx, 0x66, 0x6c, o[1], 14);                                  /* punpcklqdq: 0 1 2 3 */
    }
  }
  size_t bails[VP_MAX_OPS]; unsigned bail_count = 0;
  if (u27_guard) CODE(0x31, 0xf6);                                          /* xor esi, esi */
  size_t loop = ctx->text.n;
  for (uint32_t j = 0; j < ops; ++j) {
    const uint32_t *o = program + VP_WORDS * j;
    unsigned d = o[1], x = o[2], y = o[3], base = o[4], sc = base < bases ? scale[base] : 0;
    if (avx2) {
      switch (o[0]) {
      case VP_LOAD: {
        bool pair = false;
        unsigned next_reg = 0;
        if (stride[base] == bytes) {
          x86_vex_mem(ctx, 1, false, 0, true, d, 0, 0x10, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 0});
        } else {
          const uint32_t *next = j + 1 < ops ? o + VP_WORDS : NULL;
          pair = next && next[0] == VP_LOAD && next[4] == base && next[5] == (o[5] ^ bytes);
          if (pair) next_reg = next[1];
          x86_vex_mem(ctx, 1, false, 0, true, t2, 0, 0x10, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 0});
          x86_vex_mem(ctx, 1, false, 0, true, t1, 0, 0x10, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 32});
          if (wide) {
            x86_vex_reg(ctx, 1, false, 1, true, d, t2, o[5] ? 0x6d : 0x6c, t1);
            if (pair) { x86_vex_reg(ctx, 1, false, 1, true, next_reg, t2, next[5] ? 0x6d : 0x6c, t1); ++j; }
          } else {
            x86_vex_reg(ctx, 1, false, 0, true, d, t2, 0xc6, t1); byte(ctx, o[5] ? 0xdd : 0x88);
            if (pair) { x86_vex_reg(ctx, 1, false, 0, true, next_reg, t2, 0xc6, t1); byte(ctx, next[5] ? 0xdd : 0x88); ++j; }
          }
        }
        if (u27_guard) {
          if (pair) x86_vex_reg(ctx, 1, false, 1, true, t2, d, 0xeb, next_reg); /* vpor */
          else x86_vex_reg(ctx, 1, false, 0, true, t2, 0, 0x28, d);
          x86_vex_reg(ctx, 1, false, 1, true, 2, t2, 0x73, t2); byte(ctx, 27);  /* vpsrlq t2, t2, 27 */
          x86_vex_reg(ctx, 2, false, 1, true, t2, 0, 0x17, t2);                 /* vptest t2, t2 */
          if (bail_count < VP_MAX_OPS) bails[bail_count++] = isa_branch(ctx, CC_NE);
        }
        break;
      }
      case VP_STORE:
        x86_vex_mem(ctx, 1, false, 0, true, x, 0, 0x11, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 0});
        break;
      case VP_STORE2:
        if (wide) {
          x86_vex_reg(ctx, 1, false, 1, true, t1, x, 0x6c, y);
          x86_vex_mem(ctx, 1, false, 0, true, t1, 0, 0x11, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 0});
          x86_vex_reg(ctx, 1, false, 1, true, t1, x, 0x6d, y);
          x86_vex_mem(ctx, 1, false, 0, true, t1, 0, 0x11, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 32});
        } else {
          x86_vex_reg(ctx, 1, false, 0, true, t1, x, 0x14, y);
          x86_vex_mem(ctx, 1, false, 0, true, t1, 0, 0x11, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 0});
          x86_vex_reg(ctx, 1, false, 0, true, t1, x, 0x15, y);
          x86_vex_mem(ctx, 1, false, 0, true, t1, 0, 0x11, (SsaMemory){(int)(X_R8 + base), X_RCX, sc, 32});
        }
        break;
      case VP_MUL32:
        x86_vex_reg(ctx, 1, false, 1, true, d, x, 0xf4, y);                     /* vpmuludq */
        break;
      case VP_SREM_C:
        x86_vex_reg(ctx, 1, false, 1, true, t1, x, 0xf4, y);                    /* vpmuludq t1, x, m32 */
        x86_vex_reg(ctx, 1, false, 1, true, 2, t1, 0x73, t1); byte(ctx, (uint8_t)o[5]); /* vpsrlq */
        x86_vex_reg(ctx, 1, false, 1, true, t1, t1, 0xf4, base);                /* vpmuludq t1, t1, d */
        x86_vex_reg(ctx, 1, false, 1, true, d, x, 0xfb, t1);                    /* vpsubq d, x, t1 */
        break;
      case VP_AND: case VP_OR: case VP_XOR:
      case VP_ADD: case VP_SUB: case VP_MUL: case VP_DIV:
        if (integer) {
          if (o[0] == VP_MUL) x86_vex_reg(ctx, 2, false, 1, true, d, x, 0x40, y); /* vpmulld */
          else {
            uint8_t code = o[0] == VP_ADD ? (wide ? 0xd4 : 0xfe) : o[0] == VP_SUB ? (wide ? 0xfb : 0xfa) :
                           o[0] == VP_AND ? 0xdb : o[0] == VP_OR ? 0xeb : 0xef;
            x86_vex_reg(ctx, 1, false, 1, true, d, x, code, y);
          }
        } else {
          static const uint8_t codes[] = {0x58, 0x5c, 0x59, 0x5e};
          x86_vex_reg(ctx, 1, false, wide ? 1u : 0u, true, d, x, codes[o[0] - VP_ADD], y);
        }
        break;
      case VP_SUM:
        if (integer) {
          x86_vex_reg(ctx, 1, false, 1, true, d, d, o[5] & 1 ? 0xfa : 0xfe, x);
        } else {
          /* Exact scalar lane order across low 128-bit and high 128-bit halves. */
          unsigned spp = wide ? 3u : 2u;
          uint8_t scode = o[5] ? 0x5c : 0x58;
          x86_vex_reg(ctx, 1, false, spp, false, d, d, scode, x);
          if (wide) {
            x86_vex_reg(ctx, 1, false, 1, false, t1, 0, 0x70, x); byte(ctx, 0xee);
            x86_vex_reg(ctx, 1, false, spp, false, d, d, scode, t1);
            x86_vex_reg(ctx, 3, false, 1, true, x, 0, 0x19, t2); byte(ctx, 1); /* vextractf128 t2, x, 1 */
            x86_vex_reg(ctx, 1, false, spp, false, d, d, scode, t2);
            x86_vex_reg(ctx, 1, false, 1, false, t1, 0, 0x70, t2); byte(ctx, 0xee);
            x86_vex_reg(ctx, 1, false, spp, false, d, d, scode, t1);
          } else {
            for (unsigned lane = 1; lane < 4; ++lane) {
              x86_vex_reg(ctx, 1, false, 1, false, t1, 0, 0x70, x); byte(ctx, (uint8_t)(lane * 0x55));
              x86_vex_reg(ctx, 1, false, spp, false, d, d, scode, t1);
            }
            x86_vex_reg(ctx, 3, false, 1, true, x, 0, 0x19, t2); byte(ctx, 1); /* vextractf128 t2, x, 1 */
            x86_vex_reg(ctx, 1, false, spp, false, d, d, scode, t2);
            for (unsigned lane = 1; lane < 4; ++lane) {
              x86_vex_reg(ctx, 1, false, 1, false, t1, 0, 0x70, t2); byte(ctx, (uint8_t)(lane * 0x55));
              x86_vex_reg(ctx, 1, false, spp, false, d, d, scode, t1);
            }
          }
        }
        break;
      default: break;
      }
      continue;
    }
    switch (o[0]) {
    case VP_LOAD:
      if (stride[base] == bytes) vp_element(ctx, 0x10, d, base, sc, 0);
      else if (wide && stride[base] == 16) {
        /* Two f64 fields: lo = x0 y0, hi = x1 y1. */
        const uint32_t *next = j + 1 < ops ? o + VP_WORDS : NULL;
        bool pair = next && next[0] == VP_LOAD && next[4] == base && next[5] == (o[5] ^ 8);
        vp_element(ctx, 0x10, d, base, sc, 0);
        vp_element(ctx, 0x10, t1, base, sc, 16);
        if (pair) vp_copy(ctx, next[1], d);
        vp_sse(ctx, 0x66, o[5] ? 0x15 : 0x14, d, t1);
        if (pair) { vp_sse(ctx, 0x66, next[5] ? 0x15 : 0x14, next[1], t1); ++j; }
      } else if (wide) {
        /* Three f64 fields: a = x0 y0, b = z0 x1, c = y1 z1. */
        unsigned rx = d, ry = o[VP_WORDS + 1], rz = o[2 * VP_WORDS + 1];
        vp_element(ctx, 0x10, rx, base, sc, 0);
        vp_element(ctx, 0x10, ry, base, sc, 16);
        vp_element(ctx, 0x10, rz, base, sc, 32);
        vp_copy(ctx, t1, rx); vp_sse(ctx, 0x66, 0xc6, t1, ry); byte(ctx, 2); /* x0 x1 */
        vp_sse(ctx, 0x66, 0xc6, rx, rz); byte(ctx, 1);                     /* y0 y1 */
        vp_sse(ctx, 0x66, 0xc6, ry, rz); byte(ctx, 2);                     /* z0 z1 */
        vp_copy(ctx, rz, ry); vp_copy(ctx, ry, rx); vp_copy(ctx, rx, t1);
        j += 2;
      } else if (stride[base] == 8) {
        /* The other field of the same elements, next in the program, shares
           the two loads. */
        const uint32_t *next = j + 1 < ops ? o + VP_WORDS : NULL;
        bool pair = next && next[0] == VP_LOAD && next[4] == base && next[5] == (o[5] ^ 4);
        vp_element(ctx, 0x10, d, base, sc, 0);
        vp_element(ctx, 0x10, t1, base, sc, 16);
        if (pair) vp_copy(ctx, next[1], d);
        vp_sse(ctx, -1, 0xc6, d, t1); byte(ctx, o[5] ? 0xdd : 0x88);
        if (pair) { vp_sse(ctx, -1, 0xc6, next[1], t1); byte(ctx, next[5] ? 0xdd : 0x88); ++j; }
      } else {
        /* Fields 0, 4 and 8 of four 12-byte elements: a = x0 y0 z0 x1,
           b = y1 z1 x2 y2, c = z2 x3 y3 z3. */
        unsigned rx = d, ry = o[VP_WORDS + 1], rz = o[2 * VP_WORDS + 1];
        vp_element(ctx, 0x10, rx, base, sc, 0);
        vp_element(ctx, 0x10, ry, base, sc, 16);
        vp_element(ctx, 0x10, rz, base, sc, 32);
        vp_copy(ctx, t1, rx); vp_shuffle(ctx, t1, ry, 1, 1, 0, 0);       /* a1 a1 b0 b0 */
        vp_copy(ctx, t2, ry); vp_shuffle(ctx, t2, rz, 3, 3, 2, 2);       /* b3 b3 c2 c2 */
        vp_shuffle(ctx, t1, t2, 0, 2, 0, 2);                             /* y */
        vp_copy(ctx, t2, ry); vp_shuffle(ctx, t2, rz, 2, 0, 1, 0);       /* b2 b0 c1 c0 */
        vp_shuffle(ctx, ry, rx, 1, 1, 2, 2);                             /* b1 b1 a2 a2 */
        vp_shuffle(ctx, rz, rz, 0, 0, 3, 3);                             /* c0 c0 c3 c3 */
        vp_shuffle(ctx, ry, rz, 2, 0, 0, 2);                             /* z */
        vp_shuffle(ctx, rx, t2, 0, 3, 0, 2);                             /* x */
        vp_copy(ctx, rz, ry);
        vp_copy(ctx, ry, t1);
        j += 2;
      }
      break;
    case VP_STORE:
      vp_element(ctx, 0x11, x, base, sc, 0);
      break;
    case VP_INDEX:
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x6e), t1, X_RCX, false);    /* movd t1, ecx */
      vp_sse(ctx, 0x66, 0x70, t1, t1); byte(ctx, 0);                      /* pshufd */
      vp_sse(ctx, 0x66, 0xfe, t1, x);                                     /* paddd */
      vp_sse(ctx, -1, 0x5b, d, t1);                                       /* cvtdq2ps */
      break;
    case VP_STORE2:
      vp_copy(ctx, t1, x); vp_sse(ctx, packed, 0x14, t1, y);
      vp_element(ctx, 0x11, t1, base, sc, 0);
      vp_copy(ctx, t1, x); vp_sse(ctx, packed, 0x15, t1, y);
      vp_element(ctx, 0x11, t1, base, sc, 16);
      break;
    case VP_STORE3: {
      unsigned z = o[5];
      if (wide) {
        vp_copy(ctx, t1, x); vp_sse(ctx, 0x66, 0x14, t1, y);              /* x0 y0 */
        vp_element(ctx, 0x11, t1, base, sc, 0);
        vp_copy(ctx, t1, z); vp_sse(ctx, 0x66, 0xc6, t1, x); byte(ctx, 2); /* z0 x1 */
        vp_element(ctx, 0x11, t1, base, sc, 16);
        vp_copy(ctx, t1, y); vp_sse(ctx, 0x66, 0x15, t1, z);              /* y1 z1 */
        vp_element(ctx, 0x11, t1, base, sc, 32);
        break;
      }
      vp_copy(ctx, t1, x); vp_shuffle(ctx, t1, y, 0, 0, 0, 0);           /* x0 x0 y0 y0 */
      vp_copy(ctx, t2, z); vp_shuffle(ctx, t2, x, 0, 0, 1, 1);           /* z0 z0 x1 x1 */
      vp_shuffle(ctx, t1, t2, 0, 2, 0, 2);
      vp_element(ctx, 0x11, t1, base, sc, 0);
      vp_copy(ctx, t1, y); vp_shuffle(ctx, t1, z, 1, 1, 1, 1);           /* y1 y1 z1 z1 */
      vp_copy(ctx, t2, x); vp_shuffle(ctx, t2, y, 2, 2, 2, 2);           /* x2 x2 y2 y2 */
      vp_shuffle(ctx, t1, t2, 0, 2, 0, 2);
      vp_element(ctx, 0x11, t1, base, sc, 16);
      vp_copy(ctx, t1, z); vp_shuffle(ctx, t1, x, 2, 2, 3, 3);           /* z2 z2 x3 x3 */
      vp_copy(ctx, t2, y); vp_shuffle(ctx, t2, z, 3, 3, 3, 3);           /* y3 y3 z3 z3 */
      vp_shuffle(ctx, t1, t2, 0, 2, 0, 2);
      vp_element(ctx, 0x11, t1, base, sc, 32);
      break;
    }
    case VP_AND: case VP_OR: case VP_XOR:
    case VP_ADD: case VP_SUB: case VP_MUL: case VP_DIV: if (integer) {
      bool commutes = o[0] != VP_SUB;
      unsigned code = o[0] == VP_ADD ? (wide ? 0xd4 : 0xfe) : o[0] == VP_SUB ? (wide ? 0xfb : 0xfa) :
                      o[0] == VP_AND ? 0xdb : o[0] == VP_OR ? 0xeb : 0xef; /* paddq/paddd, psubq/psubd */
      #define VP_INT_OP(to, from) do { if (o[0] == VP_MUL) x86_reg_op(ctx, 0x66, false, OP3(0x0f, 0x38, 0x40), to, from, false); \
                                       else vp_sse(ctx, 0x66, code, to, from); } while (0)
      if (d == x) VP_INT_OP(d, y);
      else if (d == y && commutes) VP_INT_OP(d, x);
      else if (d == y) { vp_copy(ctx, t2, x); VP_INT_OP(t2, y); vp_copy(ctx, d, t2); }
      else { vp_copy(ctx, d, x); VP_INT_OP(d, y); }
      #undef VP_INT_OP
      break;
    } else {
      static const unsigned char codes[] = {0x58, 0x5c, 0x59, 0x5e};
      unsigned code = codes[o[0] - VP_ADD];
      if (d == x) vp_sse(ctx, packed, code, d, y);
      else if (d == y && (o[0] == VP_ADD || o[0] == VP_MUL)) vp_sse(ctx, packed, code, d, x);
      else if (d == y) { vp_copy(ctx, t2, x); vp_sse(ctx, packed, code, t2, y); vp_copy(ctx, d, t2); }
      else { vp_copy(ctx, d, x); vp_sse(ctx, packed, code, d, y); }
      break;
    }
    case VP_SUM: {
      if (integer) { vp_sse(ctx, 0x66, o[5] & 1 ? 0xfa : 0xfe, d, x); break; } /* paddd / psubd */
      /* Lane 0, then lanes 1, 2 and 3: the scalar loop's order. */
      unsigned code = o[5] ? 0x5c : 0x58;
      vp_sse(ctx, single, code, d, x);
      for (unsigned lane = 1; lane < lanes; ++lane) {
        vp_sse(ctx, 0x66, 0x70, t1, x); byte(ctx, wide ? 0xee : lane * 0x55); /* pshufd t1, x, lane */
        vp_sse(ctx, single, code, d, t1);
      }
      break;
    }
    default: break;
    }
  }
  uint32_t advance = lanes * step;
  if (advance <= 127) { CODE(0x48, 0x83, 0xc1); byte(ctx, (uint8_t)advance); } /* add rcx, lanes * step */
  else { CODE(0x48, 0x81, 0xc1); word(ctx, advance); }
  if (u27_guard) { CODE(0x48, 0x83, 0xc6); byte(ctx, (uint8_t)lanes); }     /* add rsi, lanes */
  x86_reg_op(ctx, -1, true, OP1(0x39), X_RDX, X_RCX, false);                /* cmp rcx, rdx */
  isa_patch(ctx, isa_branch(ctx, CC_B), loop);
  for (unsigned b = 0; b < bail_count; ++b) isa_patch(ctx, bails[b], ctx->text.n);
  /* Where the scalar loop resumes: the address index, and the counter
     advanced by completed iterations (rsi under guard, else rdi). */
  x86_mem_op(ctx, -1, true, OP1(0x89), X_RCX, (SsaMemory){X_RBP, -1, 1, frame + 16}, false);
  unsigned done_reg = u27_guard ? X_RSI : X_RDI;
  if (counter_step > 1) {
    x86_reg_op(ctx, -1, true, OP1(0x6b), done_reg, done_reg, false);
    byte(ctx, (uint8_t)counter_step);
  }
  x86_mem_op(ctx, -1, true, OP1(0x01), done_reg, (SsaMemory){X_RBP, -1, 1, frame}, false);
  for (uint32_t j = 0; j < ops; ++j) {
    const uint32_t *o = program + VP_WORDS * j;
    if (o[0] == VP_SUM && integer) {
      if (avx2) {
        x86_vex_reg(ctx, 3, false, 1, true, o[1], 0, 0x39, t1); byte(ctx, 1); /* vextracti128 xmm_t1, ymm_o1, 1 */
        x86_vex_reg(ctx, 1, false, 1, false, o[1], o[1], 0xfe, t1);         /* vpaddd */
        x86_vex_reg(ctx, 1, false, 1, false, t1, 0, 0x70, o[1]); byte(ctx, 0x4e);
        x86_vex_reg(ctx, 1, false, 1, false, o[1], o[1], 0xfe, t1);
        x86_vex_reg(ctx, 1, false, 1, false, t1, 0, 0x70, o[1]); byte(ctx, 0xb1);
        x86_vex_reg(ctx, 1, false, 1, false, o[1], o[1], 0xfe, t1);
        x86_vex_reg(ctx, 1, false, 1, false, o[1], 0, 0x7e, X_RAX);         /* vmovd eax, xmm */
      } else {
        /* Fold the lanes, then extend 32 bits as the scalar sum does. */
        vp_sse(ctx, 0x66, 0x70, t1, o[1]); byte(ctx, 0x4e); vp_sse(ctx, 0x66, 0xfe, o[1], t1);
        vp_sse(ctx, 0x66, 0x70, t1, o[1]); byte(ctx, 0xb1); vp_sse(ctx, 0x66, 0xfe, o[1], t1);
        x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x7e), o[1], X_RAX, false);  /* movd eax, sum */
      }
      if (!(o[5] & 2)) CODE(0x48, 0x63, 0xc0);                              /* movsxd rax, eax */
      x86_mem_op(ctx, -1, true, OP1(0x89), X_RAX, (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + 8 * o[4])}, false);
    } else if (o[0] == VP_SUM) {
      if (avx2)
        x86_vex_mem(ctx, 1, false, wide ? 3u : 2u, false, o[1], 0, 0x11,
                    (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + bytes * o[4])});
      else
        x86_mem_op(ctx, single, false, OP2(0x0f, 0x11), o[1],
                   (SsaMemory){X_RBP, -1, 1, frame + (int32_t)(sums_at + bytes * o[4])}, false);
    }
  }
  if (avx2) CODE(0xc5, 0xf8, 0x77);                                         /* vzeroupper */
  for (unsigned k = 0; k < skip_count; ++k) isa_patch(ctx, skips[k], ctx->text.n);
}
static void ssa_pad_nops(BackendContext *ctx, unsigned pad) {
  static const unsigned char nops[][9] = {{0x90}, {0x66, 0x90}, {0x0f, 0x1f, 0x00}, {0x0f, 0x1f, 0x40, 0x00},
    {0x0f, 0x1f, 0x44, 0x00, 0x00}, {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00}, {0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00},
    {0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00}, {0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00}};
  while (pad) { unsigned n = pad > 9 ? 9 : pad; code(ctx, nops[n - 1], n); pad -= n; }
}
static void ssa_svector_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  int32_t frame = (int32_t)ssa_aux(e->s, &e->s->values[v->a]);
  unsigned bytes = (unsigned)(ssa_aux(e->s, v) & 0xf);
  bool avx2 = ctx->avx2 && !ctx->a64 && !ctx->rv64;
  unsigned vbytes = avx2 ? 32u : 16u, lanes = vbytes / bytes;
  bool is_flt = (ssa_aux(e->s, v) & 16) != 0, wide = bytes == 8;
  unsigned one = SSA_XS1 - X_XMM0, two = SSA_XS2 - X_XMM0;
  unsigned op = (unsigned)ssa_aux2(e->s, v);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_R10, (SsaMemory){X_RBP, -1, 1, frame}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_R8,  (SsaMemory){X_RBP, -1, 1, frame + 8}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_R9,  (SsaMemory){X_RBP, -1, 1, frame + 16}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_RCX, (SsaMemory){X_RBP, -1, 1, frame + 24}, false);
  /* Fall back to scalar loop if dst overlaps lhs or rhs within a vector window. */
  CODE(0x4c,0x89,0xd0, 0x4c,0x29,0xc0, 0x48,0x8d,0x50,0xff, 0x48,0x83,0xfa); byte(ctx, (uint8_t)(vbytes - 1));
  size_t overlap1 = isa_branch(ctx, CC_B);
  CODE(0x4c,0x89,0xd0, 0x4c,0x29,0xc8, 0x48,0x8d,0x50,0xff, 0x48,0x83,0xfa); byte(ctx, (uint8_t)(vbytes - 1));
  size_t overlap2 = isa_branch(ctx, CC_B);
  CODE(0x48,0x89,0xc8);                           /* mov rax, rcx */
  CODE(0x48,0x83,0xe0); byte(ctx, 256 - lanes);   /* and rax, -lanes */
  CODE(0x48,0xc1,0xe0); byte(ctx, wide ? 3 : 2);  /* shl rax, log2(bytes) */
  CODE(0x48,0x85,0xc0);                           /* test rax, rax */
  size_t tail = isa_branch(ctx, CC_E);
  CODE(0x31,0xd2);                                /* xor edx, edx */
  size_t loop = ctx->text.n;
  if (avx2) {
    x86_vex_mem(ctx, 1, false, 2, true, two, 0, 0x6f, (SsaMemory){X_R8, X_RDX, 1, 0});
    x86_vex_mem(ctx, 1, false, 2, true, one, 0, 0x6f, (SsaMemory){X_R9, X_RDX, 1, 0});
    if (is_flt) {
      uint8_t fop = op == DYN_OP_ADD ? 0x58 : op == DYN_OP_SUB ? 0x5c : 0x59;
      x86_vex_reg(ctx, 1, false, wide ? 1u : 0u, true, two, two, fop, one);
    } else {
      uint8_t iop = op == DYN_OP_ADD ? (wide ? 0xd4 : 0xfe) : op == DYN_OP_SUB ? (wide ? 0xfb : 0xfa)
                  : op == DYN_OP_BIT_AND ? 0xdb : op == DYN_OP_BIT_OR ? 0xeb : 0xef;
      x86_vex_reg(ctx, 1, false, 1, true, two, two, iop, one);
    }
    x86_vex_mem(ctx, 1, false, 2, true, two, 0, 0x7f, (SsaMemory){X_R10, X_RDX, 1, 0});
    CODE(0x48,0x83,0xc2,0x20);                    /* add rdx, 32 */
  } else {
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), two, (SsaMemory){X_R8, X_RDX, 1, 0}, false);
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), one, (SsaMemory){X_R9, X_RDX, 1, 0}, false);
    if (is_flt) {
      unsigned char fop = op == DYN_OP_ADD ? 0x58 : op == DYN_OP_SUB ? 0x5c : 0x59;
      x86_reg_op(ctx, wide ? 0x66 : -1, false, OP2(0x0f, fop), two, one, false);
    } else {
      unsigned char iop = op == DYN_OP_ADD ? (wide ? 0xd4 : 0xfe) : op == DYN_OP_SUB ? (wide ? 0xfb : 0xfa)
                        : op == DYN_OP_BIT_AND ? 0xdb : op == DYN_OP_BIT_OR ? 0xeb : 0xef;
      x86_reg_op(ctx, 0x66, false, OP2(0x0f, iop), two, one, false);
    }
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), two, (SsaMemory){X_R10, X_RDX, 1, 0}, false);
    CODE(0x48,0x83,0xc2,0x10);                    /* add rdx, 16 */
  }
  CODE(0x48,0x39,0xc2);                           /* cmp rdx, rax */
  isa_patch(ctx, isa_branch(ctx, CC_B), loop);
  if (avx2 && !e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
  x86_reg_op(ctx, -1, true, OP1(0x01), X_RAX, X_R10, false);
  x86_reg_op(ctx, -1, true, OP1(0x01), X_RAX, X_R8, false);
  x86_reg_op(ctx, -1, true, OP1(0x01), X_RAX, X_R9, false);
  CODE(0x48,0x83,0xe1); byte(ctx, lanes - 1);     /* and rcx, lanes - 1 */
  isa_patch(ctx, overlap1, ctx->text.n);
  isa_patch(ctx, overlap2, ctx->text.n);
  isa_patch(ctx, tail, ctx->text.n);
  CODE(0x48,0x85,0xc9);                           /* test rcx, rcx */
  size_t done = isa_branch(ctx, CC_E), scalar = ctx->text.n;
  if (is_flt) {
    int single = wide ? 0xf2 : 0xf3;
    unsigned char fop = op == DYN_OP_ADD ? 0x58 : op == DYN_OP_SUB ? 0x5c : 0x59;
    x86_mem_op(ctx, single, false, OP2(0x0f, 0x10), two, (SsaMemory){X_R8, -1, 1, 0}, false);
    x86_mem_op(ctx, single, false, OP2(0x0f, 0x10), one, (SsaMemory){X_R9, -1, 1, 0}, false);
    x86_reg_op(ctx, single, false, OP2(0x0f, fop), two, one, false);
    x86_mem_op(ctx, single, false, OP2(0x0f, 0x11), two, (SsaMemory){X_R10, -1, 1, 0}, false);
  } else {
    x86_mem_op(ctx, -1, wide, OP1(0x8b), X_RAX, (SsaMemory){X_R8, -1, 1, 0}, false);
    x86_mem_op(ctx, -1, wide, OP1(0x8b), X_RDX, (SsaMemory){X_R9, -1, 1, 0}, false);
    unsigned char iop = op == DYN_OP_ADD ? 0x01 : op == DYN_OP_SUB ? 0x29
                      : op == DYN_OP_BIT_AND ? 0x21 : op == DYN_OP_BIT_OR ? 0x09 : 0x31;
    x86_reg_op(ctx, -1, wide, OP1(iop), X_RDX, X_RAX, false);
    x86_mem_op(ctx, -1, wide, OP1(0x89), X_RAX, (SsaMemory){X_R10, -1, 1, 0}, false);
  }
  x86_reg_op(ctx, -1, true, OP1(0x83), 0, X_R10, false); byte(ctx, bytes);
  x86_reg_op(ctx, -1, true, OP1(0x83), 0, X_R8, false);  byte(ctx, bytes);
  x86_reg_op(ctx, -1, true, OP1(0x83), 0, X_R9, false);  byte(ctx, bytes);
  CODE(0x48,0xff,0xc9);                           /* dec rcx */
  isa_patch(ctx, isa_branch(ctx, CC_NE), scalar);
  isa_patch(ctx, done, ctx->text.n);
}
static void ssa_axpy_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  int32_t frame = (int32_t)ssa_aux(e->s, &e->s->values[v->a]);
  unsigned bytes = (unsigned)ssa_aux(e->s, v);
  bool avx2 = ctx->avx2 && !ctx->a64 && !ctx->rv64;
  unsigned vbytes = avx2 ? 32u : 16u, lanes = vbytes / bytes;
  unsigned one = SSA_XS1 - X_XMM0, two = SSA_XS2 - X_XMM0, factor = SSA_XS3 - X_XMM0;
  bool wide = bytes == 8;
  int packed = wide ? 0x66 : -1, single = wide ? 0xf2 : 0xf3;
  unsigned char op = ssa_aux2(e->s, v) == DYN_OP_SUB ? 0x5c : 0x58;
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_R10, (SsaMemory){X_RBP,-1,1,frame}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_R11, (SsaMemory){X_RBP,-1,1,frame + 8}, false);
  x86_mem_op(ctx, -1, true, OP1(0x8b), X_RCX, (SsaMemory){X_RBP,-1,1,frame + 16}, false);
  if (!avx2) {
    x86_mem_op(ctx, single, false, OP2(0x0f,0x10), factor, (SsaMemory){X_RBP,-1,1,frame + 24}, false);
    if (wide) x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x14), factor, factor, false);
    else { x86_reg_op(ctx, -1, false, OP2(0x0f,0xc6), factor, factor, false); byte(ctx, 0); }
  }
  CODE(0x4c,0x89,0xd0,0x4c,0x29,0xd8,0x48,0x8d,0x50,0xff,0x48,0x83,0xfa); byte(ctx, (uint8_t)(vbytes - 1));
  size_t overlap = isa_branch(ctx, CC_B);
  /* Whole vectors with one byte index into both arrays and one bottom-tested
     branch, as LLVM and GCC lay this loop out; the pointers and the count
     move past them once, after the loop. */
  CODE(0x48,0x89,0xc8);                       /* mov rax, rcx */
  CODE(0x48,0x83,0xe0); byte(ctx, 256 - lanes); /* and rax, -lanes */
  CODE(0x48,0xc1,0xe0); byte(ctx, wide ? 3 : 2); /* shl rax, log2(bytes) */
  CODE(0x48,0x85,0xc0);                       /* test rax, rax */
  size_t tail = isa_branch(ctx, CC_E);
  if (avx2) {
    x86_vex_mem(ctx, 2, false, 1, true, factor, 0, wide ? 0x19 : 0x18, (SsaMemory){X_RBP,-1,1,frame + 24}); /* vbroadcastsd/ss */
  }
  CODE(0x31,0xd2);                            /* xor edx, edx */
  /* The vector loop fits inside one 64-byte fetch line when started on
     a line boundary; crossing a line splits its cmp/jb and costs ~1.85x on matmul. */
  if (!ctx->debug_mode && !ctx->dwarf && !ctx->trace_table) {
    ctx->text_aligned_64 = true;
    if (ctx->shard) ctx->shard->aligned_entry = true;
    unsigned pad = !e->measured_blocks ? SSA_LOOP_ENTRY_ALIGN - 1 : (unsigned)(-ctx->text.n & (SSA_LOOP_ENTRY_ALIGN - 1));
    ssa_pad_nops(ctx, pad);
  }
  size_t loop = ctx->text.n;
  if (avx2) {
    unsigned pp = wide ? 1u : 0u;
    x86_vex_mem(ctx, 1, false, pp, true, one, 0, 0x10, (SsaMemory){X_R11,X_RDX,1,0});   /* vmovupd/ps */
    x86_vex_reg(ctx, 1, false, pp, true, one, one, 0x59, factor);                       /* vmulpd/ps */
    x86_vex_mem(ctx, 1, false, pp, true, two, 0, 0x10, (SsaMemory){X_R10,X_RDX,1,0});   /* vmovupd/ps */
    x86_vex_reg(ctx, 1, false, pp, true, two, two, op, one);                            /* vaddpd/vsubpd */
    x86_vex_mem(ctx, 1, false, pp, true, two, 0, 0x11, (SsaMemory){X_R10,X_RDX,1,0});   /* vmovupd/ps */
    CODE(0x48,0x83,0xc2,0x20);                  /* add rdx, 32 */
  } else {
    x86_mem_op(ctx, -1, false, OP2(0x0f,0x10), one, (SsaMemory){X_R11,X_RDX,1,0}, false);
    x86_reg_op(ctx, packed, false, OP2(0x0f,0x59), one, factor, false);
    x86_mem_op(ctx, -1, false, OP2(0x0f,0x10), two, (SsaMemory){X_R10,X_RDX,1,0}, false);
    x86_reg_op(ctx, packed, false, OP2(0x0f,op), two, one, false);
    x86_mem_op(ctx, -1, false, OP2(0x0f,0x11), two, (SsaMemory){X_R10,X_RDX,1,0}, false);
    CODE(0x48,0x83,0xc2,0x10);                  /* add rdx, 16 */
  }
  CODE(0x48,0x39,0xc2);                       /* cmp rdx, rax */
  isa_patch(ctx, isa_branch(ctx, CC_B), loop);
  if (avx2 && !e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
  CODE(0x49,0x01,0xc2,0x49,0x01,0xc3);        /* add r10, rax; add r11, rax */
  CODE(0x48,0x83,0xe1); byte(ctx, lanes - 1); /* and rcx, lanes - 1 */
  isa_patch(ctx, overlap, ctx->text.n); isa_patch(ctx, tail, ctx->text.n);
  CODE(0x48,0x85,0xc9);
  size_t done = isa_branch(ctx, CC_E);
  if (avx2)
    x86_mem_op(ctx, single, false, OP2(0x0f,0x10), factor, (SsaMemory){X_RBP,-1,1,frame + 24}, false);
  size_t scalar = ctx->text.n;
  x86_mem_op(ctx, single, false, OP2(0x0f,0x10), one, (SsaMemory){X_R11,-1,1,0}, false);
  x86_reg_op(ctx, single, false, OP2(0x0f,0x59), one, factor, false);
  x86_mem_op(ctx, single, false, OP2(0x0f,0x10), two, (SsaMemory){X_R10,-1,1,0}, false);
  x86_reg_op(ctx, single, false, OP2(0x0f,op), two, one, false);
  x86_mem_op(ctx, single, false, OP2(0x0f,0x11), two, (SsaMemory){X_R10,-1,1,0}, false);
  CODE(0x49,0x83,0xc2); byte(ctx, bytes);
  CODE(0x49,0x83,0xc3); byte(ctx, bytes);
  CODE(0x48,0xff,0xc9);
  isa_patch(ctx, isa_branch(ctx, CC_NE), scalar);
  isa_patch(ctx, done, ctx->text.n);
}
/* Wrapping integer addition is associative, so whole lanes sum in XS3. SSE2 has
   no 32-bit lane multiply: odd and even lanes square separately and recombine. */
static void ssa_sum_emit(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  SsaMove moves[3] = {ssa_source(e, v->a), ssa_source(e, v->b), ssa_source(e, v->c)};
  unsigned registers[3] = {X_R10, X_R11, X_RCX};
  for (unsigned i = 0; i < 3; ++i) {
    moves[i].dst_kind = L_REG; moves[i].dst = registers[i]; moves[i].cls = SC_INT;
  }
  ssa_parallel(e, moves, 3);
  unsigned bytes = (unsigned)ssa_aux(e->s, v), lanes = 16 / bytes, one = SSA_XS1 - X_XMM0, two = SSA_XS2 - X_XMM0, total = SSA_XS3 - X_XMM0;
  bool wide = bytes == 8, square = ssa_aux2(e->s, v) & 1, sign = ssa_aux2(e->s, v) & 2;
  unsigned char add = wide ? 0xd4 : 0xfe;
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xef), total, total, false);
  CODE(0x49,0x83,0xfb); byte(ctx, lanes);
  size_t short_input = isa_branch(ctx, CC_B), loop = ctx->text.n;
  x86_mem_op(ctx, 0xf3, false, OP2(0x0f,0x6f), one, (SsaMemory){X_R10,-1,1,0}, false);
  if (square) {
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), two, one, false); byte(ctx, 0xf5);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xf4), one, one, false);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0xf4), two, two, false);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), one, one, false); byte(ctx, 0x08);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), two, two, false); byte(ctx, 0x08);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x62), one, two, false);
  }
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,add), total, one, false);
  CODE(0x49,0x83,0xc2,0x10,0x49,0x83,0xeb); byte(ctx, lanes);
  CODE(0x49,0x83,0xfb); byte(ctx, lanes);
  isa_patch(ctx, isa_branch(ctx, CC_AE), loop);
  isa_patch(ctx, short_input, ctx->text.n);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), one, total, false); byte(ctx, 0x4e);
  x86_reg_op(ctx, 0x66, false, OP2(0x0f,add), total, one, false);
  if (!wide) {
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,0x70), one, total, false); byte(ctx, 0xb1);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f,add), total, one, false);
  }
  x86_reg_op(ctx, 0x66, wide, OP2(0x0f,0x7e), total, X_RAX, false);
  if (wide) byte(ctx, 0x48);
  CODE(0x01,0xc1);
  CODE(0x4d,0x85,0xdb);
  size_t empty = isa_branch(ctx, CC_E), scalar = ctx->text.n;
  x86_mem_op(ctx, -1, wide, OP1(0x8b), X_RAX, (SsaMemory){X_R10,-1,1,0}, false);
  if (square) CODE(0x0f,0xaf,0xc0);
  if (wide) byte(ctx, 0x48);
  CODE(0x01,0xc1,0x49,0x83,0xc2); byte(ctx, bytes);
  CODE(0x49,0xff,0xcb);
  isa_patch(ctx, isa_branch(ctx, CC_NE), scalar);
  isa_patch(ctx, empty, ctx->text.n);
  if (!wide) { if (sign) CODE(0x48,0x63,0xc9); else CODE(0x89,0xc9); }
  ssa_put(e, v, X_RCX);
}
/* SO_COPYN: c bytes from b to a with the result of a forward byte loop,
   overlap included. Disjoint ranges of 32 to 1023 bytes move 16 bytes at a
   time; larger or overlapping ones, and every one under --no-float, use
   rep movsb from 32 bytes. Below that, disjoint ranges
   copy 8 or 4 bytes at a time, the last move overlapping the one before;
   overlapping ranges go one byte at a time. RAX and R11 carry the data. */
static void ssa_copy_bytes(SsaEmit *e, SsaValue *v) {
  BackendContext *ctx = e->ctx;
  SsaMove moves[3] = {ssa_source(e, v->a), ssa_source(e, v->b), ssa_source(e, v->c)};
  moves[0].dst_kind = moves[1].dst_kind = moves[2].dst_kind = L_REG;
  moves[0].dst = X_RDI; moves[1].dst = X_RSI; moves[2].dst = X_RCX;
  moves[0].cls = moves[1].cls = moves[2].cls = SC_INT;
  if (ctx->win64) CODE(0x56, 0x57); /* RSI and RDI are callee-saved on Windows */
  ssa_parallel(e, moves, 3);
  bool disjoint = ssa_aux2(e->s, v) != 0;
  CODE(0x48, 0x83, 0xf9, 0x20, 0x0f, 0x83); size_t large = ctx->text.n; word(ctx, 0); /* cmp rcx, 32; jae */
  /* Disjoint: rdi - rsi >= rcx and rsi - rdi >= rcx, unsigned. */
  size_t overlap1 = SIZE_MAX, overlap2 = SIZE_MAX;
  if (!disjoint) {
    CODE(0x48, 0x89, 0xf8, 0x48, 0x29, 0xf0, 0x48, 0x39, 0xc8, 0x0f, 0x82);            /* rax = rdi - rsi; cmp rax, rcx; jb */
    overlap1 = ctx->text.n; word(ctx, 0);
    CODE(0x48, 0x89, 0xf0, 0x48, 0x29, 0xf8, 0x48, 0x39, 0xc8, 0x0f, 0x82);            /* rax = rsi - rdi; cmp rax, rcx; jb */
    overlap2 = ctx->text.n; word(ctx, 0);
  }
  size_t done_16 = SIZE_MAX;
  if (!ctx->no_float) {
    unsigned x1 = SSA_XS1 - X_XMM0, x2 = SSA_XS2 - X_XMM0;
    CODE(0x48, 0x83, 0xf9, 0x10, 0x0f, 0x82); size_t under16 = ctx->text.n; word(ctx, 0); /* cmp rcx, 16; jb */
    /* 16 to 31 disjoint bytes: two overlapping 16-byte moves, no loop. */
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_RSI, -1, 1, 0}, false);
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x2, (SsaMemory){X_RSI, X_RCX, 1, -16}, false);
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x1, (SsaMemory){X_RDI, -1, 1, 0}, false);
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x2, (SsaMemory){X_RDI, X_RCX, 1, -16}, false);
    byte(ctx, 0xe9); done_16 = ctx->text.n; word(ctx, 0);
    patch_word(ctx, under16, (uint32_t)(ctx->text.n - under16 - 4));
    CODE(0x48, 0x83, 0xf9, 0x08, 0x0f, 0x82); size_t under8 = ctx->text.n; word(ctx, 0); /* cmp rcx, 8; jb */
    /* 8 to 15 disjoint bytes: two overlapping 8-byte moves, no loop. */
    CODE(0x48, 0x8b, 0x06, 0x4c, 0x8b, 0x5c, 0x0e, 0xf8);                               /* rax = [rsi]; r11 = [rsi+rcx-8] */
    CODE(0x48, 0x89, 0x07, 0x4c, 0x89, 0x5c, 0x0f, 0xf8);                               /* [rdi] = rax; [rdi+rcx-8] = r11 */
    byte(ctx, 0xe9); size_t done_words = ctx->text.n; word(ctx, 0);
    patch_word(ctx, under8, (uint32_t)(ctx->text.n - under8 - 4));
    CODE(0x48, 0x83, 0xf9, 0x04, 0x0f, 0x82); size_t under4 = ctx->text.n; word(ctx, 0); /* cmp rcx, 4; jb */
    CODE(0x8b, 0x06, 0x44, 0x8b, 0x5c, 0x0e, 0xfc, 0x89, 0x07, 0x44, 0x89, 0x5c, 0x0f, 0xfc); /* 4 from each end */
    byte(ctx, 0xe9); size_t done_halves = ctx->text.n; word(ctx, 0);
    patch_word(ctx, under4, (uint32_t)(ctx->text.n - under4 - 4));
    size_t done_2 = SIZE_MAX, done_bytes = SIZE_MAX, done_tail = SIZE_MAX;
    if (disjoint) {
      CODE(0x48, 0x83, 0xf9, 0x02, 0x0f, 0x82); size_t under2 = ctx->text.n; word(ctx, 0); /* cmp rcx, 2; jb */
      CODE(0x0f, 0xb7, 0x06, 0x44, 0x0f, 0xb7, 0x5c, 0x0e, 0xfe);                       /* movzwl [rsi], eax; [rsi+rcx-2], r11d */
      CODE(0x66, 0x89, 0x07, 0x66, 0x44, 0x89, 0x5c, 0x0f, 0xfe);                       /* mov [rdi], ax; [rdi+rcx-2], r11w */
      byte(ctx, 0xe9); done_2 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, under2, (uint32_t)(ctx->text.n - under2 - 4));
      CODE(0x48, 0x85, 0xc9, 0x0f, 0x84); done_bytes = ctx->text.n; word(ctx, 0);       /* test rcx, rcx; jz */
      CODE(0x8a, 0x06, 0x88, 0x07);                                                      /* [rdi] = [rsi] */
      byte(ctx, 0xe9); done_tail = ctx->text.n; word(ctx, 0);
    } else {
      patch_word(ctx, overlap1, (uint32_t)(ctx->text.n - overlap1 - 4));
      patch_word(ctx, overlap2, (uint32_t)(ctx->text.n - overlap2 - 4));
      CODE(0x48, 0x85, 0xc9, 0x0f, 0x84); done_bytes = ctx->text.n; word(ctx, 0);       /* test rcx, rcx; jz */
      size_t bytes = ctx->text.n;
      CODE(0x8a, 0x06, 0x88, 0x07, 0x48, 0xff, 0xc6, 0x48, 0xff, 0xc7, 0x48, 0xff, 0xc9); /* one byte; rsi++; rdi++; rcx-- */
      CODE(0x0f, 0x85); word(ctx, (uint32_t)((int64_t)bytes - (int64_t)(ctx->text.n + 4)));
      byte(ctx, 0xe9); done_tail = ctx->text.n; word(ctx, 0);
    }
    patch_word(ctx, large, (uint32_t)(ctx->text.n - large - 4));
    size_t done_vector = SIZE_MAX, done_32 = SIZE_MAX, done_aligned = SIZE_MAX;
    if (ctx->avx2) {
      /* Disjoint >= 32 bytes with AVX2 32-byte vectors:
         - 32..63 B: two overlapping unaligned 32B loads/stores.
         - 64..255 B: unaligned 64B/iter loop (zero alignment setup overhead).
         - >= 256 B: 32B dst-aligned vmovdqa 64B/iter loop (beats rep movsb
           across L1/L2/L3 sizes on Zen 5 and modern x86-64).
         Overlapping ranges fall through to forward rep movsb. */
      size_t overlap3 = SIZE_MAX, overlap4 = SIZE_MAX;
      if (!disjoint) {
        CODE(0x48, 0x89, 0xf8, 0x48, 0x29, 0xf0, 0x48, 0x39, 0xc8, 0x0f, 0x82);          /* rax = rdi - rsi; cmp rax, rcx; jb */
        overlap3 = ctx->text.n; word(ctx, 0);
        CODE(0x48, 0x89, 0xf0, 0x48, 0x29, 0xf8, 0x48, 0x39, 0xc8, 0x0f, 0x82);          /* rax = rsi - rdi; cmp rax, rcx; jb */
        overlap4 = ctx->text.n; word(ctx, 0);
      }
      CODE(0x48, 0x83, 0xf9, 0x40, 0x0f, 0x83); size_t ge64 = ctx->text.n; word(ctx, 0); /* cmp rcx, 64; jae */
      x86_vex_mem(ctx, 1, false, 2, true, x1, 0, 0x6f, (SsaMemory){X_RSI, -1, 1, 0});
      x86_vex_mem(ctx, 1, false, 2, true, x2, 0, 0x6f, (SsaMemory){X_RSI, X_RCX, 1, -32});
      x86_vex_mem(ctx, 1, false, 2, true, x1, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 0});
      x86_vex_mem(ctx, 1, false, 2, true, x2, 0, 0x7f, (SsaMemory){X_RDI, X_RCX, 1, -32});
      if (!e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
      byte(ctx, 0xe9); done_32 = ctx->text.n; word(ctx, 0);
      patch_word(ctx, ge64, (uint32_t)(ctx->text.n - ge64 - 4));
      x86_vex_mem(ctx, 1, false, 2, true, x1, 0, 0x6f, (SsaMemory){X_RSI, X_RCX, 1, -64});
      x86_vex_mem(ctx, 1, false, 2, true, x2, 0, 0x6f, (SsaMemory){X_RSI, X_RCX, 1, -32});
      x86_vex_mem(ctx, 1, false, 2, true, x1, 0, 0x7f, (SsaMemory){X_RDI, X_RCX, 1, -64});
      x86_vex_mem(ctx, 1, false, 2, true, x2, 0, 0x7f, (SsaMemory){X_RDI, X_RCX, 1, -32});
      CODE(0x48, 0x81, 0xf9); word(ctx, 256); CODE(0x0f, 0x83); size_t ge256 = ctx->text.n; word(ctx, 0); /* cmp rcx, 256; jae */
      size_t vector = ctx->text.n;
      x86_vex_mem(ctx, 1, false, 2, true, x1, 0, 0x6f, (SsaMemory){X_RSI, -1, 1, 0});
      x86_vex_mem(ctx, 1, false, 2, true, x2, 0, 0x6f, (SsaMemory){X_RSI, -1, 1, 32});
      x86_vex_mem(ctx, 1, false, 2, true, x1, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 0});
      x86_vex_mem(ctx, 1, false, 2, true, x2, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 32});
      CODE(0x48, 0x83, 0xc6, 0x40, 0x48, 0x83, 0xc7, 0x40, 0x48, 0x83, 0xe9, 0x40);     /* rsi += 64; rdi += 64; rcx -= 64 */
      CODE(0x48, 0x83, 0xf9, 0x40, 0x0f, 0x87); word(ctx, (uint32_t)((int64_t)vector - (int64_t)(ctx->text.n + 4))); /* cmp 64; ja */
      if (!e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
      byte(ctx, 0xe9); done_vector = ctx->text.n; word(ctx, 0);
      patch_word(ctx, ge256, (uint32_t)(ctx->text.n - ge256 - 4));
      /* Copy head 32 bytes, then advance rdi/rsi to next 32B-aligned rdi. */
      x86_vex_mem(ctx, 1, false, 2, true, x1, 0, 0x6f, (SsaMemory){X_RSI, -1, 1, 0});
      x86_vex_mem(ctx, 1, false, 2, true, x1, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 0});
      CODE(0x48, 0x89, 0xf8, 0x48, 0x83, 0xe0, 0x1f);                                   /* rax = rdi & 31 */
      CODE(0x41, 0xbb, 0x20, 0x00, 0x00, 0x00, 0x49, 0x29, 0xc3);                       /* r11 = 32 - rax */
      CODE(0x4c, 0x01, 0xdf, 0x4c, 0x01, 0xde, 0x4c, 0x29, 0xd9);                       /* rdi += r11; rsi += r11; rcx -= r11 */
      size_t aligned_loop = ctx->text.n;
      x86_vex_mem(ctx, 1, false, 2, true, x1, 0, 0x6f, (SsaMemory){X_RSI, -1, 1, 0});
      x86_vex_mem(ctx, 1, false, 2, true, x2, 0, 0x6f, (SsaMemory){X_RSI, -1, 1, 32});
      x86_vex_mem(ctx, 1, false, 1, true, x1, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 0});   /* vmovdqa [rdi], ymm */
      x86_vex_mem(ctx, 1, false, 1, true, x2, 0, 0x7f, (SsaMemory){X_RDI, -1, 1, 32});  /* vmovdqa [rdi+32], ymm */
      CODE(0x48, 0x83, 0xc6, 0x40, 0x48, 0x83, 0xc7, 0x40, 0x48, 0x83, 0xe9, 0x40);     /* rsi += 64; rdi += 64; rcx -= 64 */
      CODE(0x48, 0x83, 0xf9, 0x40, 0x0f, 0x87); word(ctx, (uint32_t)((int64_t)aligned_loop - (int64_t)(ctx->text.n + 4))); /* cmp 64; ja */
      if (!e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
      if (!disjoint) {
        byte(ctx, 0xe9); done_aligned = ctx->text.n; word(ctx, 0);
        patch_word(ctx, overlap3, (uint32_t)(ctx->text.n - overlap3 - 4));
        patch_word(ctx, overlap4, (uint32_t)(ctx->text.n - overlap4 - 4));
        CODE(0xf3, 0xa4);                                                               /* rep movsb */
      }
    } else {
      /* 32 to 1023 disjoint bytes: the last 32 first, then 32 at a time from
         the start with unaligned 16-byte moves. Above 1023 bytes, ERMS rep movsb
         uses wide internal vector paths without bloating SSE2 call sites. */
      CODE(0x48, 0x81, 0xf9); word(ctx, 1024); CODE(0x0f, 0x83); size_t huge = ctx->text.n; word(ctx, 0); /* cmp rcx, 1024; jae */
      size_t overlap3 = SIZE_MAX, overlap4 = SIZE_MAX;
      if (!disjoint) {
        CODE(0x48, 0x89, 0xf8, 0x48, 0x29, 0xf0, 0x48, 0x39, 0xc8, 0x0f, 0x82);          /* rax = rdi - rsi; cmp rax, rcx; jb */
        overlap3 = ctx->text.n; word(ctx, 0);
        CODE(0x48, 0x89, 0xf0, 0x48, 0x29, 0xf8, 0x48, 0x39, 0xc8, 0x0f, 0x82);          /* rax = rsi - rdi; cmp rax, rcx; jb */
        overlap4 = ctx->text.n; word(ctx, 0);
      }
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_RSI, X_RCX, 1, -32}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x2, (SsaMemory){X_RSI, X_RCX, 1, -16}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x1, (SsaMemory){X_RDI, X_RCX, 1, -32}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x2, (SsaMemory){X_RDI, X_RCX, 1, -16}, false);
      size_t vector = ctx->text.n;
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x1, (SsaMemory){X_RSI, -1, 1, 0}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), x2, (SsaMemory){X_RSI, -1, 1, 16}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x1, (SsaMemory){X_RDI, -1, 1, 0}, false);
      x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), x2, (SsaMemory){X_RDI, -1, 1, 16}, false);
      CODE(0x48, 0x83, 0xc6, 0x20, 0x48, 0x83, 0xc7, 0x20, 0x48, 0x83, 0xe9, 0x20);     /* rsi += 32; rdi += 32; rcx -= 32 */
      CODE(0x48, 0x83, 0xf9, 0x20, 0x0f, 0x87); word(ctx, (uint32_t)((int64_t)vector - (int64_t)(ctx->text.n + 4))); /* cmp 32; ja */
      byte(ctx, 0xe9); done_vector = ctx->text.n; word(ctx, 0);
      patch_word(ctx, huge, (uint32_t)(ctx->text.n - huge - 4));
      if (!disjoint) {
        patch_word(ctx, overlap3, (uint32_t)(ctx->text.n - overlap3 - 4));
        patch_word(ctx, overlap4, (uint32_t)(ctx->text.n - overlap4 - 4));
      }
      CODE(0xf3, 0xa4);                                                                  /* rep movsb */
    }
    if (done_aligned != SIZE_MAX) patch_word(ctx, done_aligned, (uint32_t)(ctx->text.n - done_aligned - 4));
    if (done_vector != SIZE_MAX) patch_word(ctx, done_vector, (uint32_t)(ctx->text.n - done_vector - 4));
    if (done_32 != SIZE_MAX) patch_word(ctx, done_32, (uint32_t)(ctx->text.n - done_32 - 4));
    patch_word(ctx, done_16, (uint32_t)(ctx->text.n - done_16 - 4));
    patch_word(ctx, done_words, (uint32_t)(ctx->text.n - done_words - 4));
    patch_word(ctx, done_halves, (uint32_t)(ctx->text.n - done_halves - 4));
    if (done_2 != SIZE_MAX) patch_word(ctx, done_2, (uint32_t)(ctx->text.n - done_2 - 4));
    patch_word(ctx, done_bytes, (uint32_t)(ctx->text.n - done_bytes - 4));
    patch_word(ctx, done_tail, (uint32_t)(ctx->text.n - done_tail - 4));
    if (ctx->win64) CODE(0x5f, 0x5e);
    return;
  }
  CODE(0x48, 0x83, 0xf9, 0x08, 0x0f, 0x82); size_t under8 = ctx->text.n; word(ctx, 0); /* cmp rcx, 8; jb */
  /* 8 to 31 bytes (no-float): the last 8 first, then 8 at a time from the start. */
  CODE(0x4c, 0x8b, 0x5c, 0x0e, 0xf8, 0x4c, 0x89, 0x5c, 0x0f, 0xf8);                    /* r11 = [rsi+rcx-8]; [rdi+rcx-8] = r11 */
  size_t words = ctx->text.n;
  CODE(0x48, 0x8b, 0x06, 0x48, 0x89, 0x07);                                           /* rax = [rsi]; [rdi] = rax */
  CODE(0x48, 0x83, 0xc6, 0x08, 0x48, 0x83, 0xc7, 0x08, 0x48, 0x83, 0xe9, 0x08);       /* rsi += 8; rdi += 8; rcx -= 8 */
  CODE(0x48, 0x83, 0xf9, 0x08, 0x0f, 0x83); word(ctx, (uint32_t)((int64_t)words - (int64_t)(ctx->text.n + 4))); /* cmp 8; jae */
  byte(ctx, 0xe9); size_t done_words = ctx->text.n; word(ctx, 0);
  patch_word(ctx, under8, (uint32_t)(ctx->text.n - under8 - 4));
  CODE(0x48, 0x83, 0xf9, 0x04, 0x0f, 0x82); size_t under4 = ctx->text.n; word(ctx, 0); /* cmp rcx, 4; jb */
  CODE(0x8b, 0x06, 0x44, 0x8b, 0x5c, 0x0e, 0xfc, 0x89, 0x07, 0x44, 0x89, 0x5c, 0x0f, 0xfc); /* 4 from each end */
  byte(ctx, 0xe9); size_t done_halves = ctx->text.n; word(ctx, 0);
  patch_word(ctx, under4, (uint32_t)(ctx->text.n - under4 - 4));
  if (!disjoint) {
    patch_word(ctx, overlap1, (uint32_t)(ctx->text.n - overlap1 - 4));
    patch_word(ctx, overlap2, (uint32_t)(ctx->text.n - overlap2 - 4));
  }
  CODE(0x48, 0x85, 0xc9, 0x0f, 0x84); size_t done_bytes = ctx->text.n; word(ctx, 0);  /* test rcx, rcx; jz */
  size_t bytes = ctx->text.n;
  CODE(0x8a, 0x06, 0x88, 0x07, 0x48, 0xff, 0xc6, 0x48, 0xff, 0xc7, 0x48, 0xff, 0xc9); /* one byte; rsi++; rdi++; rcx-- */
  CODE(0x0f, 0x85); word(ctx, (uint32_t)((int64_t)bytes - (int64_t)(ctx->text.n + 4)));
  byte(ctx, 0xe9); size_t done_tail = ctx->text.n; word(ctx, 0);
  patch_word(ctx, large, (uint32_t)(ctx->text.n - large - 4));
  CODE(0xf3, 0xa4);                                                                    /* rep movsb */
  patch_word(ctx, done_words, (uint32_t)(ctx->text.n - done_words - 4));
  patch_word(ctx, done_halves, (uint32_t)(ctx->text.n - done_halves - 4));
  patch_word(ctx, done_bytes, (uint32_t)(ctx->text.n - done_bytes - 4));
  patch_word(ctx, done_tail, (uint32_t)(ctx->text.n - done_tail - 4));
  if (ctx->win64) CODE(0x5f, 0x5e);
}
/* The name dyn_check_failed reports: the function, and in debug builds
   "at path:line" for the statement, as the tree emitter writes it. */
static size_t ssa_check_name(SsaEmit *e, uint32_t origin, uint32_t pos, size_t *length) {
  BackendContext *ctx = e->ctx; Ssa *s = e->s;
  const char *name = report_name(origin && origin <= s->ir->function_count ? &s->ir->functions[origin - 1] : s->f);
  size_t n = strlen(name);
  if (n > 800) n = 800;
  char located[801];
  if (ctx->debug_mode && ctx->debug_locations && pos) {
    const char *path; unsigned line, column;
    dyn_location_get(ctx->debug_locations, ctx->debug_source, pos - 1, &path, &line, &column);
    int written = snprintf(located, sizeof(located), "%.*s at %s:%u", (int)n, name, path, line);
    if (written > 0) {
      name = located;
      n = (size_t)written < sizeof(located) ? (size_t)written : sizeof(located) - 1;
    }
  }
  *length = n;
  return literal(ctx, name, n);
}
/* Records where an index check's operands are, before its failure branch. */
SsaMove ssa_source(SsaEmit *e, int32_t id);
void ssa_parallel(SsaEmit *e, SsaMove *moves, uint32_t count);
void ssa_check_values(SsaEmit *e, const SsaValue *v) {
  e->check_values = e->ctx->debug_mode && ssa_aux(e->s, v) == GUARD_INDEX;
  if (!e->check_values) return;
  e->check_index = ssa_source(e, v->a);
  e->check_limit = ssa_source(e, v->b);
}
/* dyn_check_failed's third and fourth arguments: the index and the limit. */
static void ssa_report_values(SsaEmit *e, SsaMove index, SsaMove limit) {
  SsaMove moves[2] = {index, limit};
  for (unsigned i = 0; i < 2; ++i) {
    moves[i].dst_kind = L_REG; moves[i].dst = ssa_location_register(e->ctx, 2 + (int)i); moves[i].cls = SC_INT;
  }
  ssa_parallel(e, moves, 2);
}
/* Debug builds: the statement at pos begins. Records a line row for the
   debugger and for stack traces. */
void ssa_debug_position(SsaEmit *e, uint32_t pos) {
  BackendContext *ctx = e->ctx;
  if (!pos || pos == e->last_pos || !ctx->debug_locations) return;
  e->last_pos = pos;
  if (!ctx->dwarf && !ctx->trace_table) return;
  const char *path; unsigned line, column;
  dyn_location_get(ctx->debug_locations, ctx->debug_source, pos - 1, &path, &line, &column);
  e->rows = ssa_grow(e->s, e->rows, &e->row_capacity, e->row_count + 1, sizeof(*e->rows));
  if (e->s->failed) return;
  e->rows[e->row_count].pc = ctx->text.n; e->rows[e->row_count].path = path;
  e->rows[e->row_count].line = line; e->rows[e->row_count].column = column;
  e->rows[e->row_count].pos = pos; e->rows[e->row_count++].prologue_end = false;
}
static void ssa_debug_epilogue(SsaEmit *e) {
  if (!e->ctx->dwarf) return;
  e->epilogues = ssa_grow(e->s, e->epilogues, &e->epilogue_capacity, e->epilogue_count + 1, sizeof(*e->epilogues));
  if (!e->s->failed) e->epilogues[e->epilogue_count++] = e->ctx->text.n;
}
/* Where a call result part arrives: its register, or for x87 parts the
   slot ssa_x87_pop stored it in. */
static SsaMove ssa_result_source(SsaEmit *e, const SsaValue *r) {
  if (ssa_aux(e->s, r) >= X_X87)
    return (SsaMove){.src_kind = L_SLOT, .src = (int32_t)e->s->x87_offset + 8 * (int32_t)(ssa_aux(e->s, r) - X_X87), .cls = r->cls};
  return (SsaMove){.src_kind = L_REG, .src = ssa_result_register(e->ctx, ssa_aux(e->s, r)), .cls = r->cls};
}
/* Empties the x87 stack after a call that returned float leaves there,
   st(0) first, into Ssa.x87_offset: the stack must be empty again before
   any other call. */
static void ssa_x87_pop(SsaEmit *e, const SsaValue *call) {
  BackendContext *ctx = e->ctx;
  unsigned count = call->x87 & 3u;
  for (unsigned j = 0; j < count; ++j) {
    bool f32 = (call->x87 >> (2 + j)) & 1u;
    /* fstp dword/qword [rbp + disp32] */
    byte(ctx, f32 ? 0xd9 : 0xdd); byte(ctx, 0x9d); word(ctx, (uint32_t)((int32_t)e->s->x87_offset + 8 * (int32_t)j));
  }
}
void ssa_call_emit(SsaEmit *e, SsaBlock *block, int32_t *cur) {
  (void)block;
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  uint32_t id = (uint32_t)*cur;
  SsaValue *v = &s->values[id];
  SsaMove moves[1100]; uint32_t count = 0;
  if (ssa_val_count(s, v) > 1000) { ctx->text.failed = true; return; }
  /* Values kept in caller-saved registers across this call. */
  SsaAlloc *alloc = e->alloc;
  uint32_t first_save = 0, high = alloc->save_count;
  while (first_save < high) {
    uint32_t mid = (first_save + high) / 2;
    if (alloc->saves[mid].call < id) first_save = mid + 1; else high = mid;
  }
  uint32_t end_save = first_save;
  while (end_save < alloc->save_count && alloc->saves[end_save].call == id) ++end_save;
  for (uint32_t i = first_save; i < end_save; ++i) {
    SsaValue *w = &s->values[alloc->saves[i].value];
    uint32_t extra = ssa_class_slots(w->cls) - 1;
    ssa_transfer(e, L_SLOT, (int32_t)(e->spill_base - 8 * ((uint32_t)alloc->saves[i].slot + extra)), L_REG, ssa_reg(s, alloc->saves[i].value), w->cls, X_R11);
  }
  e->call_save_end = ctx->text.n;
  /* Memory-class arguments copy into the outgoing area first; registers
     still hold every other argument. */
  for (uint32_t i = 0; i < ssa_val_count(s, v); ++i) {
    int32_t value = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i], location = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i + 1];
    int32_t bytes = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i + 2];
    if (bytes <= 0) continue;
    SsaMove from = ssa_source(e, value);
    if (ctx->rv64) {
      /* x7 walks the source; eight-byte words then single bytes. */
      rvs_transfer(e, L_REG, 7, from.src_kind, from.src, SC_INT);
      for (int32_t at = 0; at < bytes;) {
        bool whole = bytes - at >= 8;
        rv_memory(ctx, false, 6, 7, at, whole ? 3 : 4, false);
        rv_memory(ctx, true, 6, 2, location - SSA_STACK + at, whole ? 3 : 0, false);
        at += whole ? 8 : 1;
      }
      continue;
    }
    ssa_transfer(e, L_REG, X_R10, from.src_kind, from.src, SC_INT, X_R11);
    if (bytes >= 64) {
      /* Large copies use rep movsb with RSI, RDI and RCX saved around it:
         they may hold arguments already. The pushes move RSP by 24. */
      CODE(0x56, 0x57, 0x51);                                      /* push rsi; push rdi; push rcx */
      CODE(0x4c, 0x89, 0xd6);                                      /* mov rsi, r10 */
      CODE(0x48, 0x8d, 0xbc, 0x24); word(ctx, (uint32_t)(location - SSA_STACK + 24)); /* lea rdi, [rsp + 24 + at] */
      byte(ctx, 0xb9); word(ctx, (uint32_t)bytes);                 /* mov ecx, bytes */
      CODE(0xf3, 0xa4);                                            /* rep movsb */
      CODE(0x59, 0x5f, 0x5e);                                      /* pop rcx; pop rdi; pop rsi */
      continue;
    }
    for (int32_t at = 0; at < bytes;) {
      unsigned width = bytes - at >= 8 ? 8 : bytes - at >= 4 ? 4 : bytes - at >= 2 ? 2 : 1;
      int prefix = width == 2 ? 0x66 : -1;
      x86_mem_op(ctx, prefix, width == 8, width == 1 ? OP1(0x8a) : OP1(0x8b), X_R11, (SsaMemory){X_R10, -1, 1, at}, true);
      x86_mem_op(ctx, prefix, width == 8, width == 1 ? OP1(0x88) : OP1(0x89), X_R11,
                 (SsaMemory){X_RSP, -1, 1, location - SSA_STACK + at}, true);
      at += (int32_t)width;
    }
  }
  for (uint32_t i = 0; i < ssa_val_count(s, v) && ctx->a64; ++i) {
    int32_t value = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i], location = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i + 1];
    int32_t bytes = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i + 2];
    if (location < SSA_STACK || bytes > 0) continue;
    a64s_store_outgoing(e, value, (uint32_t)(location - SSA_STACK), bytes ? (unsigned)-bytes : 8);
  }
  for (uint32_t i = 0; i < ssa_val_count(s, v); ++i) {
    int32_t value = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i], location = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i + 1];
    int32_t bytes = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i + 2];
    if (bytes > 0 || (ctx->a64 && location >= SSA_STACK)) continue;
    SsaMove m = ssa_source(e, value);
    if (location >= SSA_STACK) { m.dst_kind = L_OUT; m.dst = location - SSA_STACK; }
    else { m.dst_kind = L_REG; m.dst = ssa_location_register(ctx, location); }
    moves[count++] = m;
  }
  ssa_parallel(e, moves, count);
  if (e->has_avx2 && !ctx->a64 && !ctx->rv64) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
  e->call_insn_pc = ctx->text.n;
  if (ssa_aux2(s, v) == 2 && ctx->a64) a64_word(ctx, 0xd63f0120u); /* blr x9 */
  else if (ssa_aux2(s, v) == 2 && ctx->rv64) rv_i(ctx, 0x67, 1, 28, 0, 0); /* jalr ra, x28 */
  else if (ssa_aux2(s, v) == 2 && v->al_count) {
    CODE(0x49, 0x89, 0xc3);                       /* mov r11, rax */
    byte(ctx, 0xb8); word(ctx, v->al_count - 1u); /* mov eax, count */
    CODE(0x41, 0xff, 0xd3);                       /* call r11 */
  }
  else if (ssa_aux2(s, v) == 2) CODE(0xff, 0xd0); /* call rax */
  else if (ssa_aux2(s, v) == 1) {
    if (ssa_aux(s, v) == 1) trace_start_argument(ctx);
    if (ssa_aux(s, v) == RUNTIME_PROFILE_WRITE) profile_write_argument(ctx);
    be_runtime_call(ctx, (unsigned)ssa_aux(s, v));
  }
  else if (ctx->win64) { byte(ctx, 0xe8); be_relocate(ctx, (unsigned)ssa_aux(s, v), R_X86_64_PLT32, -4); word(ctx, 0); } /* home area is in the frame */
  else isa_call_symbol(ctx, (unsigned)ssa_aux(s, v));
  e->call_end = ctx->text.n;
  ssa_x87_pop(e, v);
  /* Results follow their call directly. */
  count = 0;
  for (int32_t next = s->val_links[*cur].next;
       next >= 0 && s->values[next].op == SO_RESULT && s->values[next].a == (int32_t)id;
       next = s->val_links[*cur].next) {
    *cur = next;
    SsaValue *r = &s->values[next];
    if (r->dead || (ssa_vreg(s, r) < 0 && ssa_vslot(s, r) < 0)) continue;
    SsaMove m = ssa_result_source(e, r);
    ssa_destination(e, &m, next);
    moves[count++] = m;
  }
  ssa_parallel(e, moves, count);
  for (uint32_t i = first_save; i < end_save; ++i) {
    SsaValue *w = &s->values[alloc->saves[i].value];
    uint32_t extra = ssa_class_slots(w->cls) - 1;
    ssa_transfer(e, L_REG, ssa_reg(s, alloc->saves[i].value), L_SLOT, (int32_t)(e->spill_base - 8 * ((uint32_t)alloc->saves[i].slot + extra)), w->cls, X_R11);
  }
}
static void ssa_emit_value(SsaEmit *e, SsaBlock *block, int32_t *cur) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  uint32_t id = (uint32_t)*cur;
  SsaValue *v = &s->values[id];
  e->check_origin = ssa_check_origin(s, (uint32_t)(v - s->values));
  e->check_pos = ssa_value_pos(s, id);
  if (v->dead && v->op != SO_CALL) return;
  /* An and or 1-bit bool ext fused into its test (ssa_fuse) is emitted there. */
  if ((v->op == SO_AND || v->op == SO_SHR || (v->op == SO_EXT && ssa_aux(s, v) == 1)) && v->fused) return;
  unsigned d;
  int32_t imm, imm32_scratch = 0;
  switch (v->op) {
  case SO_CONST:
    if (ssa_located(s, v)) {
      d = ssa_target(e, v);
      if (ssa_vec_class(v->cls) && !ssa_aux(s, v)) x86_vmove_zero(ctx, d, v->cls);
      else x86_move_immediate(ctx, d, (uint64_t)ssa_aux(s, v));
      ssa_put(e, v, d);
    }
    return;
  case SO_RESULT:
    /* After a protected call, results arrive in the next block. */
    if (s->values[v->a].block != v->block && (ssa_reg(s, id) >= 0 || ssa_slot(s, id) >= 0)) {
      SsaMove moves[4]; uint32_t n = 0, count = 0;
      int32_t rid = *cur, last_rid = *cur;
      while (rid >= 0 && s->values[rid].op == SO_RESULT) {
        if (count < 4) {
          SsaValue *r = &s->values[rid];
          if (!r->dead && (ssa_vreg(s, r) >= 0 || ssa_vslot(s, r) >= 0)) {
            SsaMove move = ssa_result_source(e, r);
            ssa_destination(e, &move, rid);
            moves[n++] = move;
          }
        }
        last_rid = rid;
        ++count;
        rid = s->val_links[rid].next;
      }
      ssa_parallel(e, moves, n);
      *cur = last_rid;
    }
    return;
  case SO_FRAME: case SO_PHI: case SO_PARAM: case SO_COPY:
    return;
  case SO_ADD: {
    /* Three-address addition through LEA when the result has its own register. */
    int xr = ssa_reg(s, (uint32_t)v->a), yr = ssa_reg(s, (uint32_t)v->b);
    d = ssa_target(e, v);
    bool imm = ssa_imm32(s, v->b, &imm32_scratch);
    if (xr >= 0 && (unsigned)xr != d && (imm || (yr >= 0 && (unsigned)yr != d))) {
      SsaMemory m = imm ? (SsaMemory){xr, -1, 1, imm32_scratch} : (SsaMemory){xr, yr, 1, 0};
      if (m.index == X_RSP) { m.index = m.base; m.base = X_RSP; }
      x86_mem_op(ctx, -1, !v->w32, OP1(0x8d), d, m, false);
    } else ssa_alu(e, v, 0, 0x03, true);
    ssa_put(e, v, d);
    return;
  }
  case SO_SUB: {
    /* Three-address subtraction by immediate through LEA when dst != src. */
    int xr = ssa_reg(s, (uint32_t)v->a);
    d = ssa_target(e, v);
    if (xr >= 0 && (unsigned)xr != d && ssa_imm32(s, v->b, &imm32_scratch) && imm32_scratch != INT32_MIN) {
      x86_mem_op(ctx, -1, !v->w32, OP1(0x8d), d, (SsaMemory){xr, -1, 1, -imm32_scratch}, false);
    } else ssa_alu(e, v, 5, 0x2b, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_AND: {
    uint64_t mask;
    if (!v->w32 && ssa_is_const(s, v->b, &mask) && mask == UINT32_MAX && v->a >= 0) {
      /* x & 0xffffffff: a 32-bit move zero-extends. */
      d = ssa_target(e, v);
      x86_reg_op(ctx, -1, false, OP1(0x8b), d, ssa_get(e, v->a, d), false);
      ssa_put(e, v, d);
      return;
    }
    ssa_alu(e, v, 4, 0x23, true);
    ssa_put(e, v, ssa_target(e, v));
    return;
  }
  case SO_OR: ssa_alu(e, v, 1, 0x0b, true); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_XOR: ssa_alu(e, v, 6, 0x33, true); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_ADDO: case SO_SUBO:
    ssa_alu(e, v, v->op == SO_ADDO ? 0 : 5, v->op == SO_ADDO ? 0x03 : 0x2b, v->op == SO_ADDO);
    ssa_fail_raw(e, ssa_aux2(s, v) ? JCC_O : JCC_B, GUARD_OVERFLOW);
    ssa_put(e, v, ssa_target(e, v));
    return;
  case SO_MUL: case SO_MULO: {
    int32_t mvar = -1; unsigned mshift = 0;
    if (ssa_u64_pow2_mul(s, v, &mvar, &mshift)) {
      /* Unsigned checked multiply by 2^k overflows iff top k bits are non-zero. */
      d = ssa_target(e, v);
      unsigned ra = ssa_get(e, mvar, X_R10);
      x86_mov(ctx, X_R11, ra);
      x86_reg_op(ctx, -1, true, OP1(0xc1), 5, X_R11, false); byte(ctx, (uint8_t)(64 - mshift));
      ssa_fail_raw(e, JCC_NE, GUARD_OVERFLOW);
      if (mshift == 1 && ra != X_RSP && ra != d) {
        x86_mem_op(ctx, -1, true, OP1(0x8d), d, (SsaMemory){(int)ra, (int)ra, 1, 0}, false);
      } else {
        x86_mov(ctx, d, ra);
        x86_reg_op(ctx, -1, true, OP1(0xc1), 4, d, false); byte(ctx, (uint8_t)mshift);
      }
      ssa_put(e, v, d);
      return;
    }
    if (v->op == SO_MULO && !ssa_aux2(s, v)) {
      /* Unsigned checked multiply: MUL sets CF and OF on a high half. */
      unsigned rb = ssa_get(e, v->b, X_R11);
      if (rb != X_R11) x86_mov(ctx, X_R11, rb);
      x86_mov(ctx, X_RAX, ssa_get(e, v->a, X_RAX));
      CODE(0x49, 0xf7, 0xe3); /* mul r11 */
      ssa_fail_raw(e, JCC_O, GUARD_OVERFLOW);
      ssa_put(e, v, X_RAX);
      return;
    }
    d = ssa_target(e, v);
    int32_t a = v->a, b = v->b;
    if (ssa_imm32(s, a, &imm) && !ssa_imm32(s, b, &imm)) { int32_t t = a; a = b; b = t; }
    if (ssa_imm32(s, b, &imm)) {
      unsigned ra = ssa_get(e, a, d);
      bool wide = !v->w32;
      if (v->op == SO_MUL && ra != X_RSP && (imm == 3 || imm == 5 || imm == 9)) {
        unsigned scale = imm == 3 ? 2 : imm == 5 ? 4 : 8;
        x86_mem_op(ctx, -1, wide, OP1(0x8d), d, (SsaMemory){(int)ra, (int)ra, scale, 0}, false);
      } else if (imm >= -128 && imm <= 127) {
        x86_reg_op(ctx, -1, wide, OP1(0x6b), d, ra, false); byte(ctx, (uint8_t)imm);
      } else {
        x86_reg_op(ctx, -1, wide, OP1(0x69), d, ra, false); word(ctx, (uint32_t)imm);
      }
    } else {
      SsaValue *vb = &s->values[b];
      if (ssa_reg(s, (uint32_t)b) >= 0 && (unsigned)ssa_reg(s, (uint32_t)b) == d && a != b) { int32_t t = a; a = b; b = t; vb = &s->values[b]; }
      x86_mov(ctx, d, ssa_get(e, a, d));
      if (ssa_reg(s, (uint32_t)b) < 0 && ssa_slot(s, (uint32_t)b) >= 0) x86_mem_op(ctx, -1, !v->w32, OP2(0x0f, 0xaf), d, ssa_slot_memory(e, vb), false);
      else x86_reg_op(ctx, -1, !v->w32, OP2(0x0f, 0xaf), d, ssa_get(e, b, X_R10), false);
    }
    if (v->op == SO_MULO) ssa_fail_raw(e, JCC_O, GUARD_OVERFLOW);
    ssa_put(e, v, d);
    return;
  }
  case SO_SHL: case SO_SHR: case SO_SAR: {
    unsigned extension = v->rotate ? 1 : v->op == SO_SHL ? 4 : v->op == SO_SHR ? 5 : 7;
    d = ssa_target(e, v);
    uint64_t c;
    if (ssa_is_const(s, v->b, &c)) {
      unsigned amt = (unsigned)(c & (v->w32 ? 31 : 63));
      int ra = ssa_reg(s, (uint32_t)v->a);
      if (!v->rotate && v->op == SO_SHL && amt == 1 && ra >= 0 && (unsigned)ra != d && ra != X_RSP) {
        x86_mem_op(ctx, -1, !v->w32, OP1(0x8d), d, (SsaMemory){ra, ra, 1, 0}, false);
      } else {
        x86_mov(ctx, d, ssa_get(e, v->a, d));
        x86_reg_op(ctx, -1, !v->w32, OP1(0xc1), extension, d, false); byte(ctx, (uint8_t)amt);
      }
    } else if (ctx->bmi2) {
      unsigned ra = ssa_get(e, v->a, X_R11), rc = ssa_get(e, v->b, X_R10);
      byte(ctx, 0xc4);
      byte(ctx, (~(d >> 3) & 1) << 7 | 1 << 6 | (~(ra >> 3) & 1) << 5 | 0x02);
      byte(ctx, 0x80 | (~rc & 15) << 3 | (v->op == SO_SHL ? 1 : v->op == SO_SHR ? 3 : 2));
      byte(ctx, 0xf7);
      byte(ctx, 0xc0 | (d & 7) << 3 | (ra & 7));
    } else {
      x86_mov(ctx, X_R11, ssa_get(e, v->a, X_R11));
      x86_mov(ctx, X_RCX, ssa_get(e, v->b, X_RCX));
      x86_reg_op(ctx, -1, true, OP1(0xd3), extension, X_R11, false);
      x86_mov(ctx, d, X_R11);
    }
    ssa_put(e, v, d);
    return;
  }
  case SO_DIV: case SO_REM: {
    unsigned rb = ssa_get(e, v->b, X_R11);
    if (rb != X_R11) x86_mov(ctx, X_R11, rb);
    x86_mov(ctx, X_RAX, ssa_get(e, v->a, X_RAX));
    if (ssa_aux2(s, v)) CODE(0x48, 0x99, 0x49, 0xf7, 0xfb); /* cqo; idiv r11 */
    else if (v->w32) CODE(0x31, 0xd2, 0x41, 0xf7, 0xf3); /* xor edx, edx; div r11d */
    else CODE(0x31, 0xd2, 0x49, 0xf7, 0xf3); /* xor edx, edx; div r11 */
    ssa_put(e, v, v->op == SO_DIV ? X_RAX : X_RDX);
    return;
  }
  case SO_SELECT: {
    d = ssa_target(e, v);
    SsaValue *c = &s->values[v->a];
    int32_t base = v->c, other = v->b; /* d = base, then CMOVcc d, other */
    bool invert = false;
    SsaValue *vt = &s->values[v->b], *vf = &s->values[v->c];
    int vtr = ssa_reg(s, (uint32_t)v->b), vfr = ssa_reg(s, (uint32_t)v->c);
    bool t_const = vtr < 0 && vt->op == SO_CONST && !ssa_located(s, vt),
         f_const = vfr < 0 && vf->op == SO_CONST && !ssa_located(s, vf);
    if ((t_const && !f_const) || (vtr >= 0 && (unsigned)vtr == d)) { base = v->b; other = v->c; invert = true; }
    SsaValue *vo = &s->values[other];
    int vor = ssa_reg(s, (uint32_t)other), vos = ssa_slot(s, (uint32_t)other);
    bool other_ok = (vor >= 0 ||
                     (!(vo->op == SO_CONST && !ssa_located(s, vo)) && vo->op != SO_FRAME && !ssa_remat_sym(s, vo) &&
                      vos >= 0)) &&
                    !(vor >= 0 && (unsigned)vor == d);
    /* A comparison fused into the select (ssa_fuse) is emitted here: d gets
       its base value first, since immediate loads may write flags, so d must
       not hold a compare operand. */
      SsaValue *vb = &s->values[base];
      int vbr = ssa_reg(s, (uint32_t)base), vbs = ssa_slot(s, (uint32_t)base);
      bool base_in_d = vbr >= 0 && (unsigned)vbr == d;
      bool cmp_uses_d = false;
      for (unsigned side = 0; side < 2; ++side) {
        int32_t operand = side ? c->b : c->a;
        if (operand < 0) continue;
        const SsaValue *o = &s->values[operand];
        int or_ = ssa_reg(s, (uint32_t)operand);
        cmp_uses_d = cmp_uses_d || (or_ >= 0 && (unsigned)or_ == d);
        /* An and fused into the compare reads its operands there. */
        if (o->op == SO_AND && o->fused)
          for (unsigned k = 0; k < 2; ++k) {
            int32_t x = k ? o->b : o->a;
            cmp_uses_d = cmp_uses_d || (x >= 0 && ssa_reg(s, (uint32_t)x) >= 0 && (unsigned)ssa_reg(s, (uint32_t)x) == d);
          }
      }
      /* Emit fused compare before d when base preserves RFLAGS (allowing spilled
         selects and in-place d == c->a/c->b when c has no later re-evaluation). */
      bool base_keeps_flags = (vbr >= 0) ||
                              (vb->op != SO_CONST && vb->op != SO_FRAME && !ssa_remat_sym(s, vb) && vbs >= 0);
      if (c->fused && c->op == SO_CMP && other_ok &&
          ((ssa_reg(s, id) >= 0 && (!cmp_uses_d || (base_in_d && (ssa_uses(s, (uint32_t)v->a) == 1 || e->flags_cmp == v->a)))) ||
           (base_keeps_flags && (!cmp_uses_d || ssa_uses(s, (uint32_t)v->a) == 1 || e->flags_cmp == v->a)))) {
      Cond cond;
      if (e->flags_cmp == v->a && base_keeps_flags) {
        if (!base_in_d) x86_mov(ctx, d, ssa_get(e, base, d));
        cond = e->flags_cond;
      } else if (base_keeps_flags) {
        cond = ssa_compare_values(e, c->a, c->b, (Cond)c->cond, c->w32);
        if (!base_in_d) x86_mov(ctx, d, ssa_get(e, base, d));
        e->flags_cmp = v->a;
        e->flags_cond = cond;
      } else {
        if (!base_in_d) x86_mov(ctx, d, ssa_get(e, base, d));
        cond = ssa_compare_values(e, c->a, c->b, (Cond)c->cond, c->w32);
        e->flags_cmp = v->a;
        e->flags_cond = cond;
      }
      unsigned char op = (unsigned char)(x86_setcc[cond] - 0x50);
      if (invert) op ^= 1;
      if (vor >= 0) x86_reg_op(ctx, -1, true, OP2(0x0f, op), d, (unsigned)vor, false);
      else x86_mem_op(ctx, -1, true, OP2(0x0f, op), d, ssa_slot_memory(e, vo), false);
      ssa_put(e, v, d);
      return;
    }
    e->flags_cmp = -1;
    /* Otherwise the condition as a value in a register, then TEST and CMOV.
       d may be a scratch register itself (a spilled select). */
    unsigned rc;
    if (c->fused && c->op == SO_CMP) {
      Cond cond = ssa_compare_values(e, c->a, c->b, (Cond)c->cond, c->w32);
      ssa_setcc(ctx, X_R10, cond);
      x86_reg_op(ctx, -1, false, OP2(0x0f, 0xb6), X_R10, X_R10, true); /* movzx r10d, r10b */
      rc = X_R10;
    } else rc = ssa_get(e, v->a, X_R10);
    if (rc == d) { x86_mov(ctx, X_R10, rc); rc = X_R10; }
    /* base goes into d first; other is the CMOV source. */
    unsigned char cmov = 0x45; /* cmovne: d = other when the condition holds */
    base = v->c; other = v->b;
    if (vtr >= 0 && (unsigned)vtr == d) { base = v->b; other = v->c; cmov = 0x44; }
    if (!(ssa_reg(s, (uint32_t)base) >= 0 && (unsigned)ssa_reg(s, (uint32_t)base) == d)) x86_mov(ctx, d, ssa_get(e, base, d));
    x86_reg_op(ctx, -1, true, OP1(0x85), rc, rc, false);
    vo = &s->values[other];
    vor = ssa_reg(s, (uint32_t)other);
    if (vor >= 0) x86_reg_op(ctx, -1, true, OP2(0x0f, cmov), d, (unsigned)vor, false);
    else if (vo->op != SO_CONST && vo->op != SO_FRAME && ssa_slot(s, (uint32_t)other) >= 0)
      x86_mem_op(ctx, -1, true, OP2(0x0f, cmov), d, ssa_slot_memory(e, vo), false);
    else {
      /* A constant or frame address: into a scratch register the condition
         no longer needs, without touching the flags (no XOR). */
      unsigned scratch = d == X_R10 ? X_R11 : X_R10;
      if (vo->op == SO_CONST) {
        uint64_t n = (uint64_t)ssa_aux(s, vo);
        if (n <= UINT32_MAX) { if (scratch >= 8) byte(ctx, 0x41); byte(ctx, 0xb8 + (scratch & 7)); word(ctx, (uint32_t)n); }
        else x86_move_immediate(ctx, scratch, n);
      } else if (ssa_remat_sym(s, vo)) x86_emit_symbol(s, ctx, scratch, vo);
      else x86_mem_op(ctx, -1, true, OP1(0x8d), scratch, ssa_frame_mem(e, (int32_t)ssa_aux(s, vo)), false);
      x86_reg_op(ctx, -1, true, OP2(0x0f, cmov), d, scratch, false);
    }
    ssa_put(e, v, d);
    return;
  }
  case SO_MULH: {
    /* A register operand serves as it is (a loop keeps a division's magic
       constant in one); only rax, which takes a, needs a copy. */
    unsigned rb = ssa_get(e, v->b, X_R11);
    if (rb == X_RAX) { x86_mov(ctx, X_R11, rb); rb = X_R11; }
    x86_mov(ctx, X_RAX, ssa_get(e, v->a, X_RAX));
    x86_reg_op(ctx, -1, true, OP1(0xf7), ssa_aux2(s, v) ? 5 : 4, rb, false); /* imul or mul: rdx:rax */
    ssa_put(e, v, X_RDX);
    return;
  }
  case SO_NEG: case SO_NOT:
    d = ssa_target(e, v);
    x86_mov(ctx, d, ssa_get(e, v->a, d));
    x86_reg_op(ctx, -1, !v->w32, OP1(0xf7), v->op == SO_NEG ? 3 : 2, d, false);
    ssa_put(e, v, d);
    return;
  case SO_BSWAP:
    d = ssa_target(e, v);
    x86_mov(ctx, d, ssa_get(e, v->a, d));
    x86_rex(ctx, ssa_aux(s, v) == 64, 0, 0, d, false);
    CODE(0x0f, (uint8_t)(0xc8 + (d & 7)));
    ssa_put(e, v, d);
    return;
  case SO_EXT:
    d = ssa_target(e, v);
    ssa_extend_register(ctx, d, ssa_get(e, v->a, d), (unsigned)ssa_aux(s, v), ssa_aux2(s, v) != 0);
    ssa_put(e, v, d);
    return;
  case SO_CMP: {
    if (v->fused) return;
    Cond cond = ssa_compare_values(e, v->a, v->b, (Cond)v->cond, v->w32);
    d = ssa_target(e, v);
    ssa_setcc(ctx, d, cond);
    ssa_extend_register(ctx, d, d, 8, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_FCMP: {
    if (v->fused) return;
    bool f32 = s->values[v->a].cls == SC_F32;
    unsigned ra = ssa_get(e, v->a, SSA_XS1), rb = ssa_get(e, v->b, SSA_XS2);
    x86_reg_op(ctx, f32 ? -1 : 0x66, false, OP2(0x0f, 0x2e), ra - X_XMM0, rb - X_XMM0, false);
    static const unsigned char predicates[] = {0x94, 0x95, 0x92, 0x96, 0x97, 0x93};
    d = ssa_target(e, v);
    unsigned op = (unsigned)ssa_aux(s, v);
    x86_reg_op(ctx, -1, false, OP2(0x0f, predicates[op]), 0, d, true);
    x86_reg_op(ctx, -1, false, OP2(0x0f, op == 1 ? 0x9a : 0x9b), 0, X_R10, true);
    x86_reg_op(ctx, -1, false, OP1(op == 1 ? 0x08 : 0x20), X_R10, d, true);
    ssa_extend_register(ctx, d, d, 8, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_VPAIR: {
    /* addps/subps/mulps: ssa_float_op's form without a scalar prefix. */
    int32_t a = v->a, b = v->b;
    unsigned opcode = (unsigned)ssa_aux(s, v);
    d = ssa_target(e, v);
    if (ssa_reg(s, (uint32_t)b) >= 0 && (unsigned)ssa_reg(s, (uint32_t)b) == d && a != b) {
      if (opcode != 0x5c) { int32_t t = a; a = b; b = t; }
      else { x86_mov(ctx, SSA_XS2, d); x86_mov(ctx, d, ssa_get(e, a, d)); x86_reg_op(ctx, -1, false, OP2(0x0f, opcode), d - X_XMM0, SSA_XS2 - X_XMM0, false); ssa_put(e, v, d); return; }
    }
    x86_mov(ctx, d, ssa_get(e, a, d));
    x86_reg_op(ctx, -1, false, OP2(0x0f, opcode), d - X_XMM0, ssa_get(e, b, SSA_XS2) - X_XMM0, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_VPACK: {
    d = ssa_target(e, v);
    unsigned second = ssa_get(e, v->b, SSA_XS2);
    if (second == d && v->a != v->b) { x86_mov(ctx, SSA_XS2, d); second = SSA_XS2; }
    x86_mov(ctx, d, ssa_get(e, v->a, d));
    x86_reg_op(ctx, -1, false, OP2(0x0f, 0x14), d - X_XMM0, second - X_XMM0, false); /* unpcklps */
    ssa_put(e, v, d);
    return;
  }
  case SO_VLANE: {
    d = ssa_target(e, v);
    unsigned source = ssa_get(e, v->a, d);
    if (ssa_aux(s, v) == 0) x86_mov(ctx, d, source);
    else { x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), d - X_XMM0, source - X_XMM0, false); byte(ctx, 0x55); } /* pshufd */
    ssa_put(e, v, d);
    return;
  }
  case SO_VHADD: {
    d = ssa_target(e, v);
    unsigned source = ssa_get(e, v->a, SSA_XS1);
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, 0x70), SSA_XS2 - X_XMM0, source - X_XMM0, false); byte(ctx, 0x55);
    x86_mov(ctx, d, source);
    x86_reg_op(ctx, 0xf3, false, OP2(0x0f, 0x58), d - X_XMM0, SSA_XS2 - X_XMM0, false); /* addss */
    ssa_put(e, v, d);
    return;
  }
  case SO_FADD: ssa_float_op(e, v, 0x58, true); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_FSUB: ssa_float_op(e, v, 0x5c, false); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_FMUL: ssa_float_op(e, v, 0x59, true); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_FDIV: ssa_float_op(e, v, 0x5e, false); ssa_put(e, v, ssa_target(e, v)); return;
  case SO_MATH:
    if (ssa_aux(s, v) == DYN_MATH_INTRINSIC_FMA) {
      d = ssa_target(e, v);
      unsigned ra = ssa_get(e, v->a, SSA_XS1);
      unsigned rb = ssa_get(e, v->b, SSA_XS2);
      unsigned rc = ssa_get(e, v->c, SSA_XS3);
      bool f64 = v->cls == SC_F64;
      unsigned dr = d - X_XMM0, ar = ra - X_XMM0, br = rb - X_XMM0, cr = rc - X_XMM0;
      if (d == ra) {
        /* vfmadd213s{s,d} d, rb, rc  =>  d = d * rb + rc */
        x86_vex_reg(ctx, 2, f64, 1, false, dr, br, 0xa9, cr);
      } else if (d == rb) {
        /* vfmadd213s{s,d} d, ra, rc  =>  d = d * ra + rc */
        x86_vex_reg(ctx, 2, f64, 1, false, dr, ar, 0xa9, cr);
      } else if (d == rc) {
        /* vfmadd231s{s,d} d, ra, rb  =>  d = ra * rb + d */
        x86_vex_reg(ctx, 2, f64, 1, false, dr, ar, 0xb9, br);
      } else {
        x86_mov(ctx, d, ra);
        x86_vex_reg(ctx, 2, f64, 1, false, dr, br, 0xa9, cr);
      }
      ssa_put(e, v, d);
      return;
    }
    d = ssa_target(e, v);
    if (ssa_aux(s, v) == DYN_MATH_INTRINSIC_SQRT)
      x86_reg_op(ctx, v->cls == SC_F32 ? 0xf3 : 0xf2, false, OP2(0x0f, 0x51),
                 d - X_XMM0, ssa_get(e, v->a, SSA_XS1) - X_XMM0, false);
    else if (ssa_aux(s, v) == DYN_MATH_INTRINSIC_FLOOR || ssa_aux(s, v) == DYN_MATH_INTRINSIC_CEIL || ssa_aux(s, v) == DYN_MATH_INTRINSIC_TRUNC) {
      x86_reg_op(ctx, 0x66, false, OP3(0x0f,0x3a,v->cls == SC_F32 ? 0x0a : 0x0b), d - X_XMM0,
                 ssa_get(e, v->a, SSA_XS1) - X_XMM0, false);
      byte(ctx,ssa_aux(s, v) == DYN_MATH_INTRINSIC_FLOOR ? 9 : ssa_aux(s, v) == DYN_MATH_INTRINSIC_CEIL ? 10 : 11);
    } else { ctx->text.failed = true; return; }
    ssa_put(e, v, d);
    return;
  case SO_FNEG:
    d = ssa_target(e, v);
    x86_mov(ctx, d, ssa_get(e, v->a, d));
    x86_move_immediate(ctx, X_R11, v->cls == SC_F32 ? UINT64_C(0x80000000) : UINT64_C(1) << 63);
    x86_mov(ctx, SSA_XS2, X_R11);
    x86_reg_op(ctx, -1, false, OP2(0x0f, 0x57), d - X_XMM0, SSA_XS2 - X_XMM0, false);
    ssa_put(e, v, d);
    return;
  case SO_ITOF: {
    bool f32 = v->cls == SC_F32;
    int prefix = f32 ? 0xf3 : 0xf2;
    d = ssa_target(e, v);
    unsigned ra = ssa_get(e, v->a, X_R11);
    x86_reg_op(ctx, -1, false, OP2(0x0f, 0x57), d - X_XMM0, d - X_XMM0, false);
    if (ssa_aux(s, v)) {
      /* Unsigned 64-bit: halve values with the top bit set, keeping a sticky
         low bit, convert, then double. */
      x86_mov(ctx, X_R11, ra);
      CODE(0x4d, 0x85, 0xdb, 0x0f, 0x89); size_t ordinary = ctx->text.n; word(ctx, 0); /* test r11, r11; jns */
      CODE(0x4d, 0x89, 0xda, 0x41, 0x83, 0xe2, 0x01, 0x49, 0xd1, 0xeb, 0x4d, 0x09, 0xd3); /* r10=r11&1; r11>>=1; r11|=r10 */
      x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2a), d - X_XMM0, X_R11, false);
      x86_reg_op(ctx, prefix, false, OP2(0x0f, 0x58), d - X_XMM0, d - X_XMM0, false);
      byte(ctx, 0xe9); size_t done = ctx->text.n; word(ctx, 0);
      patch_word(ctx, ordinary, (uint32_t)(ctx->text.n - ordinary - 4));
      x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2a), d - X_XMM0, X_R11, false);
      patch_word(ctx, done, (uint32_t)(ctx->text.n - done - 4));
    } else x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2a), d - X_XMM0, ra, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_FTOI: {
    bool f32 = s->values[v->a].cls == SC_F32;
    int prefix = f32 ? 0xf3 : 0xf2;
    d = ssa_target(e, v);
    unsigned ra = ssa_get(e, v->a, SSA_XS1);
    if (ssa_aux(s, v)) {
      x86_mov(ctx, SSA_XS1, ra);
      x86_move_immediate(ctx, X_R11, f32 ? UINT64_C(0x5f000000) : UINT64_C(0x43e0000000000000));
      x86_mov(ctx, SSA_XS2, X_R11);
      x86_reg_op(ctx, f32 ? -1 : 0x66, false, OP2(0x0f, 0x2e), SSA_XS1 - X_XMM0, SSA_XS2 - X_XMM0, false);
      CODE(0x0f, 0x82); size_t ordinary = ctx->text.n; word(ctx, 0);
      x86_reg_op(ctx, prefix, false, OP2(0x0f, 0x5c), SSA_XS1 - X_XMM0, SSA_XS2 - X_XMM0, false);
      x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2c), X_R11, SSA_XS1 - X_XMM0, false);
      x86_move_immediate(ctx, X_R10, UINT64_C(1) << 63);
      x86_reg_op(ctx, -1, true, OP1(0x31), X_R10, X_R11, false);
      byte(ctx, 0xe9); size_t done = ctx->text.n; word(ctx, 0);
      patch_word(ctx, ordinary, (uint32_t)(ctx->text.n - ordinary - 4));
      x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2c), X_R11, SSA_XS1 - X_XMM0, false);
      patch_word(ctx, done, (uint32_t)(ctx->text.n - done - 4));
      x86_mov(ctx, d, X_R11);
    } else x86_reg_op(ctx, prefix, true, OP2(0x0f, 0x2c), d, ra - X_XMM0, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_FCVT: {
    d = ssa_target(e, v);
    bool to32 = v->cls == SC_F32;
    x86_reg_op(ctx, to32 ? 0xf2 : 0xf3, false, OP2(0x0f, 0x5a), d - X_XMM0, ssa_get(e, v->a, SSA_XS1) - X_XMM0, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_BITS: {
    d = ssa_target(e, v);
    unsigned ra = ssa_get(e, v->a, d >= X_XMM0 ? X_R11 : SSA_XS1);
    bool wide = v->cls == SC_F64 || s->values[v->a].cls == SC_F64;
    if (d >= X_XMM0) x86_reg_op(ctx, 0x66, wide, OP2(0x0f, 0x6e), d - X_XMM0, ra, false);
    else x86_reg_op(ctx, 0x66, wide, OP2(0x0f, 0x7e), ra - X_XMM0, d, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_VLOAD:
  case SO_LOAD: {
    if (v->fused) return;
    d = ssa_target(e, v);
    unsigned bits = ssa_aux2(s, v) & 0xff;
    bool sign = ssa_aux2(s, v) >> 8 & 1, fl = ssa_aux2(s, v) >> 9 & 1;
    /* Direct RIP-relative load from local literal pools / defined ELF globals:
       one `mov sym+off(%rip), d` instead of `lea sym(%rip), %r10; mov off(%r10), d`. */
    if (v->op == SO_LOAD && v->b < 0 && v->a >= 0 && !ctx->win64 && !ctx->darwin &&
        ssa_remat_sym(s, &s->values[v->a])) {
      const SsaValue *sym = &s->values[v->a];
      bool got = ssa_aux2(s, sym) != SYM_LOCAL && !(sym->defined_global && !ctx->shared);
      int64_t total_off = (int64_t)sym->c + ssa_aux(s, v);
      if (!got && total_off >= (int64_t)INT32_MIN + 4 && total_off <= (int64_t)INT32_MAX &&
          (bits == 8 || bits == 16 || bits == 32 || bits == 64)) {
        if (fl) {
          unsigned rx = d - X_XMM0;
          byte(ctx, bits == 32 ? 0xf3 : 0xf2);
          x86_rex(ctx, false, rx, 0, 0, false);
          byte(ctx, 0x0f); byte(ctx, 0x10);
          byte(ctx, 0x05 | ((rx & 7) << 3));
        } else {
          if (bits == 8) { x86_rex(ctx, sign, d, 0, 0, false); byte(ctx, 0x0f); byte(ctx, sign ? 0xbe : 0xb6); }
          else if (bits == 16) { x86_rex(ctx, sign, d, 0, 0, false); byte(ctx, 0x0f); byte(ctx, sign ? 0xbf : 0xb7); }
          else if (bits == 32) { x86_rex(ctx, sign, d, 0, 0, false); byte(ctx, sign ? 0x63 : 0x8b); }
          else { x86_rex(ctx, true, d, 0, 0, false); byte(ctx, 0x8b); }
          byte(ctx, 0x05 | ((d & 7) << 3));
        }
        be_relocate(ctx, (unsigned)ssa_aux(s, sym), R_X86_64_PC32, total_off - 4);
        word(ctx, 0);
        ssa_put(e, v, d);
        return;
      }
    }
    SsaMemory m = ssa_address_of(e, v->a, v->b, v->scale, ssa_aux(s, v), X_R10, X_R11);
    if (fl) x86_mem_op(ctx, bits == 32 ? 0xf3 : 0xf2, false, OP2(0x0f, 0x10), d - X_XMM0, m, false);
    else if (bits == 8) x86_mem_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbe) : OP2(0x0f, 0xb6), d, m, false);
    else if (bits == 16) x86_mem_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbf) : OP2(0x0f, 0xb7), d, m, false);
    else if (bits == 32) x86_mem_op(ctx, -1, sign, sign ? OP1(0x63) : OP1(0x8b), d, m, false);
    else x86_mem_op(ctx, -1, true, OP1(0x8b), d, m, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_VSTORE:
  case SO_STORE: {
    unsigned bits = ssa_aux2(s, v) & 0xff;
    bool fl = ssa_aux2(s, v) >> 9 & 1;
    int32_t constant = 0;
    uint64_t uconst = 0;
    bool immediate_store = !fl && (bits == 64 ? ssa_imm32(s, v->c, &constant)
      : (ssa_is_const(s, v->c, &uconst) && (constant = (int32_t)(uint32_t)uconst, true)));
    unsigned rv = 0;
    bool base_scratch = v->a >= 0 && s->values[v->a].op != SO_FRAME && ssa_reg(s, (uint32_t)v->a) < 0;
    uint64_t c;
    bool index_scratch = v->b >= 0 && !ssa_is_const(s, v->b, &c) && ssa_reg(s, (uint32_t)v->b) < 0;
    bool value_scratch = !immediate_store && !fl && ssa_reg(s, (uint32_t)v->c) < 0;
    SsaMemory m;
    if (base_scratch && index_scratch && value_scratch) {
      unsigned base = ssa_get(e, v->a, X_R10), index = ssa_get(e, v->b, X_R11);
      x86_mem_op(ctx, -1, true, OP1(0x8d), X_R10, (SsaMemory){(int)base, (int)index, v->scale, 0}, false);
      m = (SsaMemory){X_R10, -1, 1, (int32_t)ssa_aux(s, v)};
      rv = ssa_get(e, v->c, X_R11);
    } else {
      if (!immediate_store) rv = ssa_get(e, v->c, fl ? SSA_XS1 : (base_scratch ? X_R11 : X_R10));
      m = ssa_address_of(e, v->a, v->b, v->scale, ssa_aux(s, v), value_scratch && rv == X_R10 ? X_R11 : X_R10,
                         value_scratch && rv == X_R11 ? X_R10 : X_R11);
    }
    if (fl) x86_mem_op(ctx, bits == 32 ? 0xf3 : 0xf2, false, OP2(0x0f, 0x11), rv - X_XMM0, m, false);
    else if (immediate_store) {
      if (bits == 8) { x86_mem_op(ctx, -1, false, OP1(0xc6), 0, m, false); byte(ctx, (uint8_t)constant); }
      else if (bits == 16) { x86_mem_op(ctx, 0x66, false, OP1(0xc7), 0, m, false); byte(ctx, (uint8_t)constant); byte(ctx, (uint8_t)(constant >> 8)); }
      else { x86_mem_op(ctx, -1, bits == 64, OP1(0xc7), 0, m, false); word(ctx, (uint32_t)constant); }
    } else if (bits == 8) x86_mem_op(ctx, -1, false, OP1(0x88), rv, m, true);
    else if (bits == 16) x86_mem_op(ctx, 0x66, false, OP1(0x89), rv, m, false);
    else x86_mem_op(ctx, -1, bits == 64, OP1(0x89), rv, m, false);
    return;
  }
  case SO_LEA: {
    d = ssa_target(e, v);
    SsaMemory m = ssa_address_of(e, v->a, v->b, v->scale, ssa_aux(s, v), X_R10, X_R11);
    if (m.index < 0 && !m.disp) x86_mov(ctx, d, (unsigned)m.base);
    else x86_mem_op(ctx, -1, true, OP1(0x8d), d, m, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_SYMBOL: {
    if (ssa_remat_sym(s, v)) return;
    d = ssa_target(e, v);
    if (ssa_aux2(s, v) == SYM_TLS) {
      isa_tls_address_reg(ctx, d, (unsigned)ssa_aux(s, v));
      ssa_put(e, v, d);
      return;
    }
    x86_emit_symbol(s, ctx, d, v);
    ssa_put(e, v, d);
    return;
  }
  case SO_THREAD_PTR: {
    d = ssa_target(e, v);
    if (ctx->win64) {
      byte(ctx, 0x65); /* gs:[0x30] = NT_TIB.Self */
      byte(ctx, (uint8_t)(0x48 | (d >= 8 ? 4 : 0)));
      byte(ctx, 0x8b);
      byte(ctx, (uint8_t)(0x04 | ((d & 7) << 3)));
      byte(ctx, 0x25);
      word(ctx, 0x30);
    } else {
      byte(ctx, 0x64); /* fs:[0] = ELF TCB self pointer */
      byte(ctx, (uint8_t)(0x48 | (d >= 8 ? 4 : 0)));
      byte(ctx, 0x8b);
      byte(ctx, (uint8_t)(0x04 | ((d & 7) << 3)));
      byte(ctx, 0x25);
      word(ctx, 0);
    }
    ssa_put(e, v, d);
    return;
  }
  case SO_ATOMIC_ADD32: {
    unsigned base = ssa_get(e, v->a, X_R10);
    d = ssa_target(e, v);
    unsigned xr = (d == base) ? X_R11 : d;
    x86_move_immediate(ctx, xr, (uint64_t)(uint32_t)(int32_t)ssa_aux2(s, v));
    x86_mem_op(ctx, 0xf0, false, OP2(0x0f, 0xc1), xr, (SsaMemory){(int)base, -1, 1, (int32_t)ssa_aux(s, v)}, false);
    if (xr != d) x86_mov(ctx, d, xr);
    ssa_put(e, v, d);
    return;
  }
  case SO_CHECK: {
    Cond cond = ssa_compare_values(e, v->a, v->b, (Cond)v->cond, v->w32);
    ssa_check_values(e, v);
    ssa_fail_when(e, cond ^ 1, (unsigned)ssa_aux(s, v));
    e->check_values = false;
    return;
  }
  case SO_SIMD: ssa_simd_emit_x64(e, v); return;
  case SO_SIMD_CMP: ssa_simd_cmp_x64(e, v); return;
  case SO_VLOAD_VEC: {
    d = ssa_target(e, v);
    SsaMemory m = ssa_address_of(e, v->a, v->b, v->scale, ssa_aux(s, v), X_R10, X_R11);
    if (v->cls == SC_V256) x86_vex_mem(ctx, 1, false, 0, true, d - X_XMM0, 0, 0x10, m);
    else x86_mem_op(ctx, -1, false, OP2(0x0f, 0x10), d - X_XMM0, m, false);
    ssa_put(e, v, d);
    return;
  }
  case SO_VSTORE_VEC: {
    unsigned rv = ssa_get(e, v->c, SSA_XS1);
    SsaMemory m = ssa_address_of(e, v->a, v->b, v->scale, ssa_aux(s, v), X_R10, X_R11);
    if (s->values[v->c].cls == SC_V256) x86_vex_mem(ctx, 1, false, 0, true, rv - X_XMM0, 0, 0x11, m);
    else x86_mem_op(ctx, -1, false, OP2(0x0f, 0x11), rv - X_XMM0, m, false);
    return;
  }
  case SO_VOP: ssa_vop_emit_x64(e, v); return;
  case SO_VECTOR: {
    /* R11 walks the three frame arrays by byte offset; XMM14/15 carry lanes. */
    int32_t destination = (int32_t)ssa_aux(s, &s->values[v->a]), left = (int32_t)ssa_aux(s, &s->values[v->b]), right = (int32_t)ssa_aux(s, &s->values[v->c]);
    unsigned bytes = (unsigned)(ssa_aux2(s, v) >> 8), op = (unsigned)(ssa_aux2(s, v) & 0xff);
    uint32_t limit = (uint32_t)ssa_aux(s, v) * bytes;
    x86_move_immediate(ctx, X_R11, 0);
    size_t begin = ctx->text.n;
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), SSA_XS2 - X_XMM0, (SsaMemory){X_RBP, X_R11, 1, left}, false);
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x6f), SSA_XS1 - X_XMM0, (SsaMemory){X_RBP, X_R11, 1, right}, false);
    unsigned char opcode = op == DYN_OP_ADD ? (bytes == 8 ? 0xd4 : 0xfe) : op == DYN_OP_SUB ? (bytes == 8 ? 0xfb : 0xfa)
                         : op == DYN_OP_BIT_AND ? 0xdb : op == DYN_OP_BIT_OR ? 0xeb : 0xef;
    x86_reg_op(ctx, 0x66, false, OP2(0x0f, opcode), SSA_XS2 - X_XMM0, SSA_XS1 - X_XMM0, false);
    x86_mem_op(ctx, 0xf3, false, OP2(0x0f, 0x7f), SSA_XS2 - X_XMM0, (SsaMemory){X_RBP, X_R11, 1, destination}, false);
    x86_reg_op(ctx, -1, true, OP1(0x83), 0, X_R11, false); byte(ctx, 16);
    x86_reg_op(ctx, -1, true, OP1(0x81), 7, X_R11, false); word(ctx, limit);
    isa_patch(ctx, isa_branch(ctx, CC_NE), begin);
    return;
  }
  case SO_TRAP: isa_trap(ctx); return;
  case SO_COPYMEM: ssa_copy_memory(e, v); return;
  case SO_ZEROMEM: ssa_zero_memory(e, v); return;
  case SO_FILLMEM: ssa_fill_memory(e, v); return;
  case SO_ASM: ssa_asm_emit(e, v); return;
  case SO_ASM_OUT: return;
  case SO_BYTE_COUNT: ssa_byte_count_emit(e, v); return;
  case SO_SUM: ssa_sum_emit(e, v); return;
  case SO_SVECTOR: ssa_svector_emit(e, v); return;
  case SO_COPYN: ssa_copy_bytes(e, v); return;
  case SO_AXPY: ssa_axpy_emit(e, v); return;
  case SO_VLOOP: ssa_vloop_emit(e, v); return;
  case SO_CALL: ssa_call_emit(e, block, cur); return;
  case SO_PANIC: {
    SsaMove moves[2] = {ssa_source(e, v->a), ssa_source(e, v->b)};
    moves[0].dst_kind = moves[1].dst_kind = L_REG;
    moves[0].dst = ssa_location_register(ctx, 0); moves[1].dst = ssa_location_register(ctx, 1);
    moves[0].cls = moves[1].cls = SC_INT;
    ssa_parallel(e, moves, 2);
    if (e->omit_fp) CODE(0x55, 0x48, 0x89, 0xe5); /* push rbp; mov rbp, rsp */
    be_runtime_call(ctx, 0);
    isa_trap(ctx);
    return;
  }
  default:
    ctx->text.failed = true;
    return;
  }
}
/* Moves a split value between its slot and its split register. */
static void ssa_split_transfer(SsaEmit *e, bool load, int reg, const SsaValue *v) {
  int32_t disp = (int32_t)(e->spill_base - 8 * (uint32_t)ssa_vslot(e->s, v));
  if (e->ctx->a64) {
    if (load) a64s_transfer(e, L_REG, reg, L_SLOT, disp, v->cls); else a64s_transfer(e, L_SLOT, disp, L_REG, reg, v->cls);
  } else if (e->ctx->rv64) {
    if (load) rvs_transfer(e, L_REG, reg, L_SLOT, disp, v->cls); else rvs_transfer(e, L_SLOT, disp, L_REG, reg, v->cls);
  } else if (load) ssa_transfer(e, L_REG, reg, L_SLOT, disp, v->cls, X_R11);
  else ssa_transfer(e, L_SLOT, disp, L_REG, reg, v->cls, X_R11);
}
/* A comparison used only by its block's branch is emitted at the branch. */
/* Flags for a fused ordered float comparison; returns the condition. */
static int ssa_float_branch(SsaEmit *e, const SsaValue *c) {
  Ssa *s = e->s;
  BackendContext *ctx = e->ctx;
  bool swap = ssa_aux(s, c) == 2 || ssa_aux(s, c) == 3;
  int32_t left = swap ? c->b : c->a, right = swap ? c->a : c->b;
  bool f32 = s->values[left].cls == SC_F32;
  unsigned ra = ssa_get(e, left, SSA_XS1), rb = ssa_get(e, right, SSA_XS2);
  x86_reg_op(ctx, f32 ? -1 : 0x66, false, OP2(0x0f, 0x2e), ra - X_XMM0, rb - X_XMM0, false);
  return ssa_aux(s, c) == 2 || ssa_aux(s, c) == 4 ? CC_A : CC_AE;
}
/* x86-64 and AArch64: a 32-bit zero-extension whose operand is an integer operation
   used nowhere else becomes that operation on 32-bit registers, which
   zero-extends its result for free. Then x >> c | x << (32 - c), with x
   known to fit in 32 bits, becomes ROR. Runs after dce, which counts uses. */
/* Which values are below 2^32, as a fixpoint: phis start optimistic (a u32
   loop variable carried around a loop), and anything an operand disproves
   drops out until nothing changes. */
static bool ssa_fits32_value(Ssa *s, const bool *fits, uint32_t id) {
  SsaValue *v = &s->values[id];
  uint64_t c;
  if (v->cls != SC_INT) return false;
  if (v->w32) return true;
  switch (v->op) {
  case SO_CONST: return (uint64_t)ssa_aux(s, v) <= UINT32_MAX;
  case SO_EXT: return !ssa_aux2(s, v) && ssa_aux(s, v) <= 32;
  case SO_LOAD: return !(ssa_aux2(s, v) >> 9 & 1) && !(ssa_aux2(s, v) >> 8 & 1) && (ssa_aux2(s, v) & 0xff) <= 32;
  case SO_RESULT: return !s->ctx->rv32 && !s->ctx->t32 && ssa_aux2(s, v) && !(ssa_aux2(s, v) >> 8 & 1) && (ssa_aux2(s, v) & 0xff) <= 32;
  case SO_CMP: case SO_FCMP: return true;
  case SO_AND: return (v->a >= 0 && fits[v->a]) || (v->b >= 0 && fits[v->b]);
  case SO_OR: case SO_XOR: return v->a >= 0 && v->b >= 0 && fits[v->a] && fits[v->b];
  case SO_SHR: return v->a >= 0 && fits[v->a];
  case SO_COPY: return v->a >= 0 && fits[v->a];
  case SO_SELECT: {
    if (v->b >= 0 && v->c >= 0 && fits[v->b] && fits[v->c]) return true;
    int32_t ma = -1, mb = -1;
    return ssa_select_min_of(s, (int32_t)id, &ma, &mb) && ((ma >= 0 && fits[ma]) || (mb >= 0 && fits[mb]));
  }
  case SO_REM: return !ssa_aux2(s, v) && ssa_is_const(s, v->b, &c) && c && c - 1 <= UINT32_MAX;
  case SO_ADD: case SO_ADDO:
    if (v->op == SO_ADDO && ssa_aux2(s, v)) return false;
    if (v->a >= 0 && v->b >= 0 && fits[v->a] && ssa_is_const(s, v->b, &c) && c <= UINT32_MAX && s->dom_valid) {
      uint64_t lo = 0, hi = UINT64_MAX;
      ssa_range(s, v->a, v->block, &lo, &hi, 0);
      if (hi <= UINT32_MAX - c) return true;
    }
    return false;
  case SO_PHI: {
    SsaBlock *pb = v->block < s->block_count ? &s->blocks[v->block] : NULL;
    for (uint32_t k = 0; k < ssa_val_count(s, v); ++k) {
      int32_t operand = (int32_t)s->lists[ssa_val_list(s, v) + k];
      if (operand < 0) return false;
      if (fits[operand]) continue;
      if (s->dom_valid && pb && k < pb->preds.count) {
        uint64_t lo = 0, hi = UINT64_MAX;
        ssa_range(s, operand, pb->preds.items[k], &lo, &hi, 0);
        if (hi <= UINT32_MAX) continue;
      }
      return false;
    }
    return true;
  }
  default: return false;
  }
}
static bool *ssa_fits32_all(Ssa *s, const uint32_t *order, uint32_t n) {
  bool *fits = ssa_temp(s, (s->value_count + 1) * sizeof(bool));
  if (!fits) return NULL;
  for (uint32_t i = 0; i < s->value_count; ++i) fits[i] = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id)
      fits[id] = s->values[id].cls == SC_INT;
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, id) {
        if (fits[id] && !ssa_fits32_value(s, fits, (uint32_t)id)) { fits[id] = false; changed = true; }
      }
    }
  }
  return fits;
}
/* An extension whose every use reads only bits it leaves alone is its
   operand: in `line[at] = #cast(u8, rest - q * 10) + '0'` the byte store
   reads 8 bits, so neither the cast's zero extension nor the u8 addition's
   is needed. Demand flows backward from the uses: a store of w bits or an
   extension from w bits reads the low w; addition, subtraction,
   multiplication, bitwise operations, left shifts (their first operand),
   copies and phis read the low n bits of their operands for the low n bits
   of their result; everything else, and anything a branch, return or
   32-bit operation (ssa_narrow32) reads, takes all 64. */
/* Whether v's low n result bits depend only on its operands' low n bits
   (for a left shift, its first operand's). */
static bool ssa_low_bits_only(const SsaValue *v) {
  if (v->cls != SC_INT || v->w32) return false;
  switch (v->op) {
  case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR: case SO_NOT: case SO_NEG:
  case SO_COPY: case SO_PHI: return true;
  case SO_SHL: return !v->rotate;
  default: return false;
  }
}
bool ssa_drop_extensions(Ssa *s, const uint32_t *order, uint32_t n) {
  if (!ssa_pass_on("drop_extensions")) return false;
  /* Only where an extension can be dropped: a narrow store or an
     extension reading one, directly or through low-bit operations. */
  bool any = false;
  for (uint32_t i = 0; i < n && !any; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (int32_t id = block->first_val; id >= 0 && !any; id = s->val_links[id].next) {
      SsaValue *v = &s->values[id];
      int32_t x = v->dead ? -1 : v->op == SO_STORE && (ssa_aux2(s, v) & 0xff) < 64 && !(ssa_aux2(s, v) >> 9 & 1) ? v->c
                : v->op == SO_EXT && ssa_aux(s, v) < 64 ? v->a : -1;
      if (x < 0) continue;
      const SsaValue *w = &s->values[x];
      any = w->op == SO_EXT || (ssa_low_bits_only(w) && w->op != SO_PHI &&
                                ((w->a >= 0 && s->values[w->a].op == SO_EXT) || (w->b >= 0 && s->values[w->b].op == SO_EXT)));
    }
  }
  if (!any) return false;
  /* need: bits some use reads. One pass gives every use whose demand is
     its own (a store, an extension, all 64); a work list carries demand
     through the operations that pass low bits on. */
  size_t count = (size_t)s->value_count + 1;
  uint8_t *need = ssa_temp_zero(s, count);
  bool *queued = ssa_temp_zero(s, count * sizeof(bool));
  uint32_t *work = ssa_temp(s, count * sizeof(uint32_t));
  if (!need || !queued || !work) { ssa_out_of_memory(s); return false; }
  uint32_t top = 0;
#define SSA_DEMAND(operand, bits) do { int32_t o_ = (operand); unsigned b_ = (bits); \
    if (o_ >= 0 && need[o_] < b_) { need[o_] = (uint8_t)b_; \
      if (!queued[o_] && ssa_low_bits_only(&s->values[o_])) { queued[o_] = true; work[top++] = (uint32_t)o_; } } } while (0)
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) SSA_DEMAND(controls[c], 64);
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->dead || ssa_low_bits_only(v)) continue;
      uint32_t operands = ssa_operands(s, (uint32_t)id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < operands; ++j) {
        unsigned demand = 64;
        if (v->op == SO_STORE && ssa_slots[j] == &v->c && !(ssa_aux2(s, v) >> 9 & 1)) demand = (unsigned)(ssa_aux2(s, v) & 0xff);
        else if (v->op == SO_EXT) demand = (unsigned)ssa_aux(s, v);
        SSA_DEMAND(*ssa_slots[j], demand > 64 ? 64 : demand);
      }
    }
  }
  while (top) {
    uint32_t id = work[--top];
    queued[id] = false;
    SsaValue *v = &s->values[id];
    uint32_t operands = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
    for (uint32_t j = 0; j < operands; ++j)
      SSA_DEMAND(*ssa_slots[j], v->op == SO_SHL && ssa_slots[j] != &v->a ? 64u : need[id]);
  }
#undef SSA_DEMAND
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->dead || v->op != SO_EXT || v->a < 0 || ssa_aux(s, v) >= 64 || need[id] > ssa_aux(s, v) || v->cls != SC_INT ||
          s->values[v->a].cls != SC_INT)
        continue;
      /* The operand takes over the extension's uses; no dce pass needed. */
      uint32_t vuses = ssa_uses(s, (uint32_t)id);
      ssa_add_uses(s, (uint32_t)v->a, vuses ? vuses - 1 : 0);
      ssa_replace(s, id, v->a);
      changed = true;
    }
  }
  if (changed) ssa_resolve_all(s);
  return changed;
}
void ssa_narrow32(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->dead || v->op != SO_EXT || ssa_aux(s, v) != 32 || ssa_aux2(s, v) || v->a < 0) continue;
      SsaValue *x = &s->values[v->a];
      if (x->dead || x->cls != SC_INT || ssa_uses(s, (uint32_t)v->a) != 1 || x->w32) continue;
      uint64_t c;
      bool narrow = false;
      switch (x->op) {
      case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR: case SO_NEG: case SO_NOT:
        narrow = true;
        break;
      case SO_SHL:
        narrow = ssa_is_const(s, x->b, &c) && c < 32;
        break;
      default:
        break;
      }
      if (!narrow) continue;
      x->w32 = true;
      ssa_replace(s, id, v->a);
      changed = true;
    }
  }
  if (changed) {
    ssa_resolve_all(s);
    ssa_dce(s, order, n);
  }
  bool has_udiv = false, has_u32_ext = false, has_u32_cmp = false;
  for (uint32_t i = 0; i < n && !(has_udiv && has_u32_ext && has_u32_cmp); ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if ((v->op == SO_DIV || v->op == SO_REM) && !ssa_aux2(s, v) && !v->w32) has_udiv = true;
      else if (v->op == SO_EXT && ssa_aux(s, v) == 32 && !ssa_aux2(s, v) && v->a >= 0) has_u32_ext = true;
      else if ((v->op == SO_CMP || v->op == SO_CHECK) && !v->w32 &&
               (v->cond == CC_E || v->cond == CC_NE || v->cond == CC_B ||
                v->cond == CC_BE || v->cond == CC_A || v->cond == CC_AE))
        has_u32_cmp = true;
    }
  }
  if (!changed && !has_udiv && !has_u32_ext && !has_u32_cmp) return;
  ++s->range_stamp;
  bool *fits = ssa_fits32_all(s, order, n);
  if (!fits) return;
  /* Lower u32 checked add/sub (`full = a +- b; ext = zext32(full); check(ext == full, OVERFLOW)`)
     into a single 32-bit zero-extending SO_ADDO/SO_SUBO with hardware carry/borrow check. */
  bool ext_dropped = false;
  if (has_u32_ext) {
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, cid) {
        SsaValue *chk = &s->values[cid];
        if (chk->dead || chk->op != SO_CHECK || chk->cond != CC_E || ssa_aux(s, chk) != GUARD_OVERFLOW ||
            chk->a < 0 || chk->b < 0) continue;
        int32_t ext_id = -1, full_id = -1;
        SsaValue *va = &s->values[chk->a], *vb = &s->values[chk->b];
        if (!va->dead && va->op == SO_EXT && ssa_aux(s, va) == 32 && !ssa_aux2(s, va) && va->a == chk->b) {
          ext_id = chk->a; full_id = chk->b;
        } else if (!vb->dead && vb->op == SO_EXT && ssa_aux(s, vb) == 32 && !ssa_aux2(s, vb) && vb->a == chk->a) {
          ext_id = chk->b; full_id = chk->a;
        }
        if (ext_id < 0 || full_id < 0) continue;
        SsaValue *full = &s->values[full_id];
        if (full->dead || full->cls != SC_INT || full->w32 || full->block != order[i] ||
            (full->op != SO_ADD && full->op != SO_SUB) ||
            full->a < 0 || full->b < 0 || !fits[full->a] || !fits[full->b])
          continue;
        /* Ensure no effectful op lies between full and chk (preserves panic ordering). */
        bool ok = false;
        for (int32_t qid = s->val_links[cid].prev; qid >= 0; qid = s->val_links[qid].prev) {
          if (qid == full_id) { ok = true; break; }
          SsaValue *u = &s->values[qid];
          if (!u->dead && u->effect) break;
        }
        if (!ok) continue;
        full->op = full->op == SO_ADD ? SO_ADDO : SO_SUBO;
        full->w32 = true;
        ssa_set_aux(s, full, 0);
        ssa_set_aux2(s, full, 0);
        full->effect = true;
        uint32_t chk_orig = ssa_check_origin(s, (uint32_t)(chk - s->values));
        if (chk_orig) ssa_set_check_origin(s, full_id, chk_orig);
        fits[full_id] = true;
        chk->effect = false;
        chk->dead = true;
        ssa_replace(s, ext_id, full_id);
        s->values[ext_id].dead = true;
        ext_dropped = true;
      }
    }
    if (ext_dropped) ssa_resolve_all(s);
  }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if ((v->op == SO_CMP || v->op == SO_CHECK) && !v->w32 && v->a >= 0 && v->b >= 0 &&
          (v->cond == CC_E || v->cond == CC_NE || v->cond == CC_B ||
           v->cond == CC_BE || v->cond == CC_A || v->cond == CC_AE)) {
        bool fa = fits[v->a], fb = fits[v->b];
        if ((!fa || !fb) && s->dom_valid) {
          uint64_t uc = 0;
          bool wide_u32 = (ssa_is_const(s, v->a, &uc) && uc > (uint64_t)INT32_MAX && uc <= UINT32_MAX) ||
                          (ssa_is_const(s, v->b, &uc) && uc > (uint64_t)INT32_MAX && uc <= UINT32_MAX);
          if (wide_u32) {
            if (!fa) {
              uint64_t lo = 0, hi = UINT64_MAX;
              ssa_range(s, v->a, order[i], &lo, &hi, 0);
              fa = hi <= UINT32_MAX;
            }
            if (fa && !fb) {
              uint64_t lo = 0, hi = UINT64_MAX;
              ssa_range(s, v->b, order[i], &lo, &hi, 0);
              fb = hi <= UINT32_MAX;
            }
          }
        }
        if (fa && fb) {
          v->w32 = true;
          continue;
        }
      }
      if (v->cls != SC_INT) continue;
      if (v->op == SO_EXT && ssa_aux(s, v) == 32 && !ssa_aux2(s, v) && v->a >= 0 && fits[v->a]) {
        ssa_replace(s, id, v->a);
        ext_dropped = true;
        continue;
      }
      if (v->a < 0 || v->b < 0) continue;
      if ((v->op == SO_DIV || v->op == SO_REM) && !ssa_aux2(s, v) && !v->w32 && fits[v->a] && fits[v->b]) {
        v->w32 = true;
        continue;
      }
      if (!changed || v->op != SO_OR) continue;
      int32_t right = v->a, left = v->b;
      if (s->values[right].op != SO_SHR) { int32_t t = right; right = left; left = t; }
      SsaValue *r = &s->values[right], *l = &s->values[left];
      uint64_t rc, lc;
      if (r->op != SO_SHR || r->rotate || l->op != SO_SHL || !l->w32 || r->a != l->a || r->a < 0 ||
          !ssa_is_const(s, r->b, &rc) || !ssa_is_const(s, l->b, &lc) || rc == 0 || rc >= 32 || lc != 32 - rc ||
          !fits[r->a])
        continue;
      v->op = SO_SHR;
      v->a = r->a;
      v->b = r->b;
      v->w32 = v->rotate = true;
    }
  }
  if (ext_dropped) ssa_resolve_all(s);
  if (changed || ext_dropped) ssa_dce(s, order, n);
}
/* x86-64 and AArch64: x >> c | x << (64 - c) on 64-bit values becomes one
   ROR, as BLAKE2b, SHA-512 and Argon2 write their rotations. */
void ssa_rotate64(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->dead || v->op != SO_OR || v->cls != SC_INT || v->w32 || v->a < 0 || v->b < 0) continue;
      int32_t right = v->a, left = v->b;
      if (s->values[right].op != SO_SHR) { int32_t t = right; right = left; left = t; }
      SsaValue *r = &s->values[right], *l = &s->values[left];
      uint64_t rc, lc;
      if (r->op != SO_SHR || r->rotate || r->w32 || l->op != SO_SHL || l->w32 || r->a != l->a || r->a < 0 ||
          r->cls != SC_INT || !ssa_is_const(s, r->b, &rc) || !ssa_is_const(s, l->b, &lc) || rc == 0 || rc >= 64 ||
          lc != 64 - rc)
        continue;
      v->op = SO_SHR;
      v->a = r->a;
      v->b = r->b;
      v->rotate = true;
      changed = true;
    }
  }
  if (changed) ssa_dce(s, order, n);
}
/* x86-64, after the loop passes, which look for adds and shifts, and after
   ssa_narrow32: t + (p << k)
   with k in 1..3 is one LEA [t + p*2^k], as in a + b + 2 * x * y. */
/* Load combining: an OR of unsigned integer loads from one base and index,
   each shifted left by eight times its distance from the lowest offset, and
   together covering 16, 32 or 64 contiguous bits, is one load of that width
   on little-endian targets that allow unaligned access (x86-64, AArch64).
   `x[0] | x[1] << 8 | ...` written byte by byte becomes one MOV. The same
   bytes are read, so no new fault is possible; the combined load sits at the
   OR, so only loads in its block with nothing that writes memory between
   them and the OR take part. */
typedef struct { int32_t load; unsigned shift; } SsaLoadPiece;
static bool ssa_load_pieces(Ssa *s, int32_t id, unsigned shift, SsaLoadPiece *pieces, unsigned *count, unsigned depth) {
  if (id < 0 || depth > 16 || shift >= 64) return false;
  SsaValue *v = &s->values[id];
  uint64_t c;
  if (v->cls != SC_INT || v->w32) return false;
  switch (v->op) {
  case SO_OR:
    return ssa_load_pieces(s, v->a, shift, pieces, count, depth + 1) &&
           ssa_load_pieces(s, v->b, shift, pieces, count, depth + 1);
  case SO_SHL:
    return ssa_is_const(s, v->b, &c) && c % 8 == 0 && c < 64 &&
           ssa_load_pieces(s, v->a, shift + (unsigned)c, pieces, count, depth + 1);
  case SO_EXT: {
    /* A zero extension changes nothing when every piece under it fits. */
    if (ssa_aux2(s, v) || v->a < 0) return false;
    unsigned before = *count;
    if (!ssa_load_pieces(s, v->a, shift, pieces, count, depth + 1)) return false;
    for (unsigned q = before; q < *count; ++q)
      if (pieces[q].shift + (unsigned)(ssa_aux2(s, &s->values[pieces[q].load]) & 0xff) > shift + (uint64_t)ssa_aux(s, v)) return false;
    return true;
  }
  case SO_LOAD: {
    unsigned bits = (unsigned)(ssa_aux2(s, v) & 0xff);
    if (ssa_aux2(s, v) != SSA_MEM(bits, 0, 0) || (bits != 8 && bits != 16 && bits != 32) || *count >= 8) return false;
    pieces[(*count)++] = (SsaLoadPiece){id, shift};
    return true;
  }
  default:
    return false;
  }
}
/* A value as a root plus a constant: x + 1 and x + 2 share the root x. */
static int32_t ssa_constant_offset(Ssa *s, int32_t id, int64_t *offset) {
  uint64_t c;
  for (unsigned depth = 0; id >= 0 && depth < 8; ++depth) {
    const SsaValue *v = &s->values[id];
    if (v->op == SO_COPY && v->a >= 0) id = v->a;
    else if (v->op == SO_ADD && v->cls == SC_INT && !v->w32 && v->b >= 0 && ssa_is_const(s, v->b, &c)) {
      *offset += (int64_t)c;
      id = v->a;
    } else if (v->op == SO_ADD && v->cls == SC_INT && !v->w32 && v->a >= 0 && ssa_is_const(s, v->a, &c)) {
      *offset += (int64_t)c;
      id = v->b;
    } else break;
  }
  return id;
}
/* A load's address [base + index * scale + offset], with constants moved
   out of base and index into offset. */
typedef struct { int32_t base, index; int64_t offset; } SsaAddress;
static SsaAddress ssa_load_address(Ssa *s, const SsaValue *load) {
  SsaAddress address = {-1, -1, ssa_aux(s, load)};
  address.base = ssa_constant_offset(s, load->a, &address.offset);
  uint64_t c;
  if (load->b >= 0 && ssa_is_const(s, load->b, &c)) {
    address.offset += (int64_t)c * (int64_t)load->scale;
  } else if (load->b >= 0) {
    int64_t steps = 0;
    address.index = ssa_constant_offset(s, load->b, &steps);
    address.offset += steps * (int64_t)load->scale;
  }
  return address;
}
/* The values a byte store's value passes through, each with the bit position
   of the stored byte in it: x >> 8 stores bit 8 of x and bit 0 of x >> 8.
   Zero extensions that keep the byte pass through. Returns how many. */
typedef struct { int32_t value; unsigned shift; } SsaByteSource;
static unsigned ssa_byte_sources(Ssa *s, int32_t id, SsaByteSource *chain) {
  uint64_t c;
  unsigned shift = 0, count = 0;
  for (unsigned depth = 0; id >= 0 && depth < 8; ++depth) {
    const SsaValue *v = &s->values[id];
    if (v->cls != SC_INT) break;
    chain[count++] = (SsaByteSource){id, shift};
    if (v->op == SO_SHR && v->b >= 0 && ssa_is_const(s, v->b, &c) && c % 8 == 0 &&
        shift + c < (v->w32 ? 32u : 64u)) {
      shift += (unsigned)c;
      id = v->a;
    } else if (!v->w32 && v->op == SO_EXT && !ssa_aux2(s, v) && v->a >= 0 && (uint64_t)ssa_aux(s, v) >= 8 && shift + 8 <= (uint64_t)ssa_aux(s, v)) {
      id = v->a;
    } else if (!v->w32 && v->op == SO_COPY && v->a >= 0) {
      id = v->a;
    } else {
      break;
    }
  }
  return count;
}
static bool ssa_byte_source_at(const SsaByteSource *chain, unsigned count, int32_t value, unsigned shift) {
  for (unsigned q = 0; q < count; ++q)
    if (chain[q].value == value && chain[q].shift == shift) return true;
  return false;
}
/* Store combining: byte stores of the successive bytes of one value to
   consecutive addresses, with nothing between them that reads or writes
   memory, are one 16-, 32- or 64-bit store on x86-64 and AArch64. The same
   bytes are written; the store happens at the last of them. */
bool ssa_combine_stores(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32) return false;
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, kid) {
      const SsaValue *head = &s->values[kid];
      if (head->dead || head->op != SO_STORE || ssa_aux2(s, head) != SSA_MEM(8, 0, 0) || head->c < 0) continue;
      /* Up to eight byte stores, only pure values between them. */
      int32_t at[8];
      unsigned count = 0;
      for (int32_t qid = kid; qid >= 0 && count < 8; qid = s->val_links[qid].next) {
        const SsaValue *v = &s->values[qid];
        if (v->dead) continue;
        if (v->op == SO_STORE && ssa_aux2(s, v) == SSA_MEM(8, 0, 0) && v->c >= 0) { at[count++] = qid; continue; }
        if (v->effect) break;
      }
      unsigned sizes[3] = {8, 4, 2};
      for (unsigned z = 0; z < 3; ++z) {
        unsigned m = sizes[z];
        if (m > count) continue;
        const SsaValue *first = &s->values[at[0]];
        SsaAddress address = ssa_load_address(s, first);
        if (address.base < 0) continue;
        SsaByteSource chain[8];
        unsigned length = ssa_byte_sources(s, first->c, chain);
        /* The deepest value that holds the first byte at bit 0 and every
           later byte q at bit 8q. */
        int32_t root = -1;
        for (unsigned d = length; d-- > 0 && root < 0;) {
          if (chain[d].shift != 0) continue;
          bool match = true;
          for (unsigned q = 1; q < m && match; ++q) {
            const SsaValue *v = &s->values[at[q]];
            SsaAddress here = ssa_load_address(s, v);
            SsaByteSource other[8];
            unsigned others = ssa_byte_sources(s, v->c, other);
            match = ssa_byte_source_at(other, others, chain[d].value, 8 * q) && here.base == address.base &&
                    here.index == address.index && (v->b < 0 || v->scale == first->scale) &&
                    here.offset == address.offset + (int64_t)q;
          }
          if (match) root = chain[d].value;
        }
        /* Big-endian 4- or 8-byte store: MSB at offset 0, LSB at offset m-1 -> bswap + single store. */
        if (root < 0 && (m == 4 || m == 8)) {
          int32_t be_root = -1;
          for (unsigned d = length; d-- > 0 && be_root < 0;) {
            if (chain[d].shift != 8 * (m - 1)) continue;
            bool match = true;
            for (unsigned q = 1; q < m && match; ++q) {
              const SsaValue *v = &s->values[at[q]];
              SsaAddress here = ssa_load_address(s, v);
              SsaByteSource other[8];
              unsigned others = ssa_byte_sources(s, v->c, other);
              match = ssa_byte_source_at(other, others, chain[d].value, 8 * (m - 1 - q)) && here.base == address.base &&
                      here.index == address.index && (v->b < 0 || v->scale == first->scale) &&
                      here.offset == address.offset + (int64_t)q;
            }
            if (match) be_root = chain[d].value;
          }
          if (be_root >= 0) {
            root = ssa_value(s, order[i], SO_BSWAP, SC_INT, be_root, -1, -1, 8 * (int64_t)m, 0);
            if (s->failed) return false;
            ssa_block_insert_before(s, order[i], at[m - 1], (uint32_t)root);
            first = &s->values[at[0]];
          }
        }
        /* Constant bytes, such as a literal stored byte by byte, become
           one constant word. */
        uint64_t word = 0, byte;
        bool constant = true;
        for (unsigned q = 0; q < m && constant; ++q) {
          const SsaValue *v = &s->values[at[q]];
          SsaAddress here = ssa_load_address(s, v);
          constant = ssa_is_const(s, v->c, &byte) && here.base == address.base && here.index == address.index &&
                     (v->b < 0 || v->scale == first->scale) && here.offset == address.offset + (int64_t)q;
          word |= (byte & 0xff) << (8 * q);
        }
        if (root < 0 && constant) {
          root = ssa_value(s, order[i], SO_CONST, SC_INT, -1, -1, -1, (int64_t)word, 0);
          if (s->failed) return false;
          ssa_block_insert_before(s, order[i], at[m - 1], (uint32_t)root);
        }
        bool match = root >= 0;
        if (!match) continue;
        /* ssa_value may have moved the values: read through indexes. */
        uint8_t scale = s->values[at[0]].scale;
        SsaValue *last = &s->values[at[m - 1]];
        last->a = address.base; last->b = address.index; last->c = root;
        last->scale = address.index >= 0 ? scale : 1;
        ssa_set_aux(s, last, address.offset); ssa_set_aux2(s, last, SSA_MEM(8 * m, 0, 0));
        for (unsigned q = 0; q + 1 < m; ++q) s->values[at[q]].dead = true;
        changed = true;
        break;
      }
    }
    if (changed) {
      SSA_FOR_VAL_SAFE(s, block, id, nxt) {
        if (s->values[id].dead && s->values[id].op == SO_STORE) ssa_block_unlink(s, order[i], (uint32_t)id);
      }
    }
  }
  if (changed) ssa_dce(s, order, n);
  return changed;
}
bool ssa_combine_loads(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32) return false;
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (int32_t root = block->last_val; root >= 0; root = s->val_links[root].prev) {
      SsaValue *v = &s->values[root];
      if (v->dead || v->op != SO_OR || v->cls != SC_INT || v->w32) continue;
      SsaLoadPiece pieces[8];
      unsigned count = 0;
      if (!ssa_load_pieces(s, root, 0, pieces, &count, 0) || count < 2) continue;
      const SsaValue *first = &s->values[pieces[0].load];
      SsaAddress address = ssa_load_address(s, first);
      int64_t offsets[8];
      int64_t lowest = address.offset;
      unsigned total = 0;
      bool same = address.base >= 0;
      for (unsigned q = 0; q < count && same; ++q) {
        const SsaValue *load = &s->values[pieces[q].load];
        SsaAddress at = ssa_load_address(s, load);
        offsets[q] = at.offset;
        same = at.base == address.base && at.index == address.index && (load->b < 0 || load->scale == first->scale) &&
               load->block == order[i];
        if (offsets[q] < lowest) lowest = offsets[q];
        total += (unsigned)(ssa_aux2(s, load) & 0xff);
      }
      if (!same || (total != 16 && total != 32 && total != 64)) continue;
      /* Each piece sits at its byte distance, and the pieces do not overlap. */
      uint64_t covered = 0;
      bool placed = true;
      for (unsigned q = 0; q < count && placed; ++q) {
        const SsaValue *load = &s->values[pieces[q].load];
        unsigned bits = (unsigned)(ssa_aux2(s, load) & 0xff);
        int64_t distance = offsets[q] - lowest;
        uint64_t mask = (bits == 64 ? ~0ull : (1ull << bits) - 1) << pieces[q].shift;
        placed = distance >= 0 && (uint64_t)distance * 8 == pieces[q].shift && pieces[q].shift + bits <= total &&
                 !(covered & mask);
        covered |= mask;
      }
      if (!placed || covered != (total == 64 ? ~0ull : (1ull << total) - 1)) continue;
      /* Nothing between the earliest piece and the OR writes memory. */
      unsigned remaining = count;
      bool quiet = true;
      for (int32_t q = s->val_links[root].prev; q >= 0 && remaining > 0; q = s->val_links[q].prev) {
        if (ssa_value_writes(&s->values[q])) { quiet = false; break; }
        for (unsigned r = 0; r < count; ++r)
          if (pieces[r].load == q) { --remaining; break; }
      }
      if (!quiet || remaining > 0) continue;
      /* The index keeps its scale; the constants it carried are in lowest. */
      uint8_t scale = first->scale;
      v->op = SO_LOAD; v->a = address.base; v->b = address.index; v->c = -1; v->scale = address.index >= 0 ? scale : 1;
      ssa_set_aux(s, v, lowest); ssa_set_aux2(s, v, SSA_MEM(total, 0, 0)); v->effect = first->effect;
      changed = true;
    }
  }
  if (changed) ssa_dce(s, order, n);
  return changed;
}
/* Match a block ending in `SB_IF(load8(addr) == const_byte, next, fail)` (or
   `!=` with inverted edges) where `load8` is a single-use slice/array element
   load and `cmp` is single-use. */
static bool ssa_match_byte_cmp(Ssa *s, uint32_t b, int32_t *out_ld, int32_t *out_cmp,
                               uint8_t *out_byte, uint32_t *out_next, uint32_t *out_fail) {
  SsaBlock *blk = &s->blocks[b];
  if (blk->kind != SB_IF || blk->control < 0 || blk->succ[0] == blk->succ[1]) return false;
  int32_t cid = blk->control;
  SsaValue *cmp = &s->values[cid];
  if (cmp->dead || cmp->op != SO_CMP || ssa_uses(s, (uint32_t)cid) != 1 || cmp->block != b ||
      (cmp->cond != CC_E && cmp->cond != CC_NE) || cmp->a < 0 || cmp->b < 0)
    return false;
  uint64_t imm = 0;
  int32_t lid = -1;
  if (ssa_is_const(s, cmp->b, &imm) && imm <= UINT8_MAX) lid = cmp->a;
  else if (ssa_is_const(s, cmp->a, &imm) && imm <= UINT8_MAX) lid = cmp->b;
  else return false;
  SsaValue *ld = &s->values[lid];
  if (ld->dead || ld->op != SO_LOAD || !ld->index_load || ld->cls != SC_INT ||
      ssa_aux2(s, ld) != SSA_MEM(8, 0, 0) || ssa_uses(s, (uint32_t)lid) != 1 || ld->block != b)
    return false;
  *out_ld = lid;
  *out_cmp = cid;
  *out_byte = (uint8_t)imm;
  *out_next = cmp->cond == CC_E ? blk->succ[0] : blk->succ[1];
  *out_fail = cmp->cond == CC_E ? blk->succ[1] : blk->succ[0];
  return true;
}
static uint32_t ssa_peel_empty_plain(Ssa *s, uint32_t from, uint32_t edge, uint32_t *pred_in_target) {
  if (edge < s->block_count) {
    SsaBlock *eb = &s->blocks[edge];
    if (eb->kind == SB_PLAIN && eb->val_count == 0 && eb->preds.count == 1 &&
        eb->preds.items[0] == from && eb->succ[0] < s->block_count && eb->succ[0] != edge) {
      *pred_in_target = edge;
      return eb->succ[0];
    }
  }
  *pred_in_target = from;
  return edge;
}
/* Combine consecutive bounds-proven byte-compare branches targeting the same
   mismatch block (e.g. unrolled `at(p, i, "//")` / `token_is(p, "struct")`)
   into 2-, 4-, or 8-byte word compares on little-endian unaligned targets. */
bool ssa_combine_byte_cmps(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 || s->ctx->debug_mode || n < 2) return false;
  uint8_t *done = ssa_temp_zero(s, (size_t)s->block_count);
  if (!done) { ssa_out_of_memory(s); return false; }
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b0 = order[i];
    if (done[b0]) continue;
    uint32_t blks[8], fail_preds[8];
    int32_t lds[8], cmps[8];
    uint8_t bytes[8];
    uint32_t next_b = UINT32_MAX, raw_fail0 = UINT32_MAX;
    if (!ssa_match_byte_cmp(s, b0, &lds[0], &cmps[0], &bytes[0], &next_b, &raw_fail0)) continue;
    uint32_t fail_b = ssa_peel_empty_plain(s, b0, raw_fail0, &fail_preds[0]);
    /* No memory write after ld[0] inside b0. */
    SsaBlock *blk0 = &s->blocks[b0];
    bool saw_ld0 = false, b0_clean = true;
    SSA_FOR_VAL(s, blk0, vid) {
      if (vid == lds[0]) { saw_ld0 = true; continue; }
      if (saw_ld0 && !s->values[vid].dead && ssa_value_writes(&s->values[vid])) { b0_clean = false; break; }
    }
    if (!saw_ld0 || !b0_clean) continue;
    SsaValue *ld0 = &s->values[lds[0]];
    SsaAddress addr0 = ssa_load_address(s, ld0);
    if (addr0.base < 0) continue;
    uint8_t scale0 = ld0->scale;
    blks[0] = b0;
    unsigned len = 1;
    uint32_t fail_p0 = UINT32_MAX;
    SsaBlock *fb = fail_b < s->block_count ? &s->blocks[fail_b] : NULL;
    if (!fb) continue;
    for (uint32_t p = 0; p < fb->preds.count; ++p)
      if (fb->preds.items[p] == fail_preds[0]) { fail_p0 = p; break; }
    if (fail_p0 == UINT32_MAX) continue;
    while (len < 8 && next_b < s->block_count && !done[next_b] && next_b != b0 && next_b != fail_b) {
      uint32_t bj = next_b;
      SsaBlock *blk = &s->blocks[bj];
      if (blk->preds.count != 1 || blk->preds.items[0] != blks[len - 1]) break;
      int32_t ldj = -1, cmpj = -1;
      uint8_t bytej = 0;
      uint32_t nxtj = UINT32_MAX, raw_flj = UINT32_MAX;
      if (!ssa_match_byte_cmp(s, bj, &ldj, &cmpj, &bytej, &nxtj, &raw_flj)) break;
      uint32_t fpj = UINT32_MAX;
      uint32_t flj = ssa_peel_empty_plain(s, bj, raw_flj, &fpj);
      if (flj != fail_b) break;
      /* Verify bj has no phis, no side effects/checks, and no value escaping bj. */
      bool bj_ok = true;
      for (int32_t vid = blk->first_val; vid >= 0 && bj_ok; vid = s->val_links[vid].next) {
        SsaValue *v = &s->values[vid];
        if (v->dead) continue;
        if (v->op == SO_PHI) { bj_ok = false; break; }
        if (vid == ldj || vid == cmpj) continue;
        if (v->effect || !ssa_pure(s, v)) { bj_ok = false; break; }
        uint32_t vuses = ssa_uses(s, (uint32_t)vid);
        if (vuses > 0) {
          uint32_t in_blk_uses = 0;
          for (int32_t uid = s->val_links[vid].next; uid >= 0; uid = s->val_links[uid].next) {
            if (s->values[uid].dead) continue;
            uint32_t oc = ssa_operands(s, (uint32_t)uid, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t o = 0; o < oc; ++o)
              if (*ssa_slots[o] == vid) ++in_blk_uses;
          }
          if (in_blk_uses != vuses) { bj_ok = false; break; }
        }
      }
      if (!bj_ok) break;
      SsaValue *lv = &s->values[ldj];
      SsaAddress aj = ssa_load_address(s, lv);
      if (aj.base != addr0.base || aj.index != addr0.index ||
          (lv->b >= 0 && lv->scale != scale0) || aj.offset != addr0.offset + (int64_t)len)
        break;
      /* Check any phis in fail_b receive identical values from bj and b0. */
      uint32_t fail_pj = UINT32_MAX;
      for (uint32_t p = 0; p < fb->preds.count; ++p)
        if (fb->preds.items[p] == fpj) { fail_pj = p; break; }
      if (fail_pj == UINT32_MAX) break;
      bool phis_match = true;
      for (int32_t pid = fb->first_val; pid >= 0 && phis_match; pid = s->val_links[pid].next) {
        SsaValue *phi = &s->values[pid];
        if (phi->op != SO_PHI) break;
        if (phi->dead) continue;
        int32_t v0 = (int32_t)s->lists[ssa_val_list(s, phi) + fail_p0];
        int32_t vj = (int32_t)s->lists[ssa_val_list(s, phi) + fail_pj];
        if (v0 != vj) {
          uint64_t c0 = 0, cj = 0;
          if (!(ssa_is_const(s, v0, &c0) && ssa_is_const(s, vj, &cj) && c0 == cj))
            phis_match = false;
        }
      }
      if (!phis_match) break;
      blks[len] = bj;
      fail_preds[len] = fpj;
      lds[len] = ldj;
      cmps[len] = cmpj;
      bytes[len] = bytej;
      next_b = nxtj;
      ++len;
    }
    if (len < 2 || next_b == fail_b || next_b >= s->block_count) continue;
    /* Plan 1 or 2 word compares covering [0 .. len - 1] (4+4 overlap for 7). */
    unsigned ch_off[2] = {0, 0}, ch_w[2] = {0, 0}, n_ch = 0;
    if (len == 8) { ch_off[0] = 0; ch_w[0] = 8; n_ch = 1; }
    else if (len == 7) { ch_off[0] = 0; ch_w[0] = 4; ch_off[1] = 3; ch_w[1] = 4; n_ch = 2; }
    else if (len == 6) { ch_off[0] = 0; ch_w[0] = 4; ch_off[1] = 4; ch_w[1] = 2; n_ch = 2; }
    else if (len == 5) { ch_off[0] = 0; ch_w[0] = 4; ch_off[1] = 4; ch_w[1] = 1; n_ch = 2; }
    else if (len == 4) { ch_off[0] = 0; ch_w[0] = 4; n_ch = 1; }
    else if (len == 3) { ch_off[0] = 0; ch_w[0] = 2; ch_off[1] = 2; ch_w[1] = 1; n_ch = 2; }
    else { ch_off[0] = 0; ch_w[0] = 2; n_ch = 1; }
    for (unsigned c = 0; c < n_ch; ++c) {
      uint64_t imm = 0;
      for (unsigned bi = 0; bi < ch_w[c]; ++bi)
        imm |= (uint64_t)bytes[ch_off[c] + bi] << (bi * 8);
      SsaValue *ld = &s->values[lds[c]];
      ld->a = addr0.base;
      ld->b = addr0.index;
      ld->scale = addr0.index >= 0 ? scale0 : 1;
      ssa_set_aux(s, ld, addr0.offset + (int64_t)ch_off[c]);
      ssa_set_aux2(s, ld, SSA_MEM(ch_w[c] * 8, 0, 0));
      int32_t cv = ssa_value(s, blks[c], SO_CONST, SC_INT, -1, -1, -1, (int64_t)imm, 0);
      if (s->failed) return changed;
      /* Insert cv right before cmps[c] in blks[c]. */
      ssa_block_insert_before(s, blks[c], cmps[c], (uint32_t)cv);
      SsaValue *cmp = &s->values[cmps[c]];
      if (cmp->a == lds[c]) cmp->b = cv;
      else cmp->a = cv;
    }
    /* Rewire last chunk block's match edge to next_b and drop skipped blocks. */
    uint32_t last_blk = blks[n_ch - 1];
    SsaBlock *lb = &s->blocks[last_blk];
    if (s->values[cmps[n_ch - 1]].cond == CC_E) lb->succ[0] = next_b;
    else lb->succ[1] = next_b;
    SsaBlock *nb = &s->blocks[next_b];
    for (uint32_t p = 0; p < nb->preds.count; ++p)
      if (nb->preds.items[p] == blks[len - 1]) { nb->preds.items[p] = last_blk; break; }
    for (unsigned j = n_ch; j < len; ++j) {
      ssa_drop_pred(s, fail_b, fail_preds[j]);
      if (fail_preds[j] != blks[j]) {
        s->blocks[fail_preds[j]].preds.count = 0;
        ssa_block_clear(s, fail_preds[j]);
        s->blocks[fail_preds[j]].kind = SB_EXIT;
        s->blocks[fail_preds[j]].succ[0] = s->blocks[fail_preds[j]].succ[1] = UINT32_MAX;
        done[fail_preds[j]] = 1;
      }
      s->blocks[blks[j]].preds.count = 0;
      ssa_block_clear(s, blks[j]);
      s->blocks[blks[j]].kind = SB_EXIT;
      s->blocks[blks[j]].succ[0] = s->blocks[blks[j]].succ[1] = UINT32_MAX;
      done[blks[j]] = 1;
    }
    for (unsigned j = 0; j < n_ch; ++j) done[blks[j]] = 1;
    changed = true;
  }
  return changed;
}
void ssa_late_lea(Ssa *s, const uint32_t *order, uint32_t n) {
  if (!x86_lea_target(s) && !s->ctx->a64) return;
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      /* A 32-bit add (ssa_narrow32) stays one: LEA here is 64-bit. */
      if (v->dead || v->op != SO_ADD || v->cls != SC_INT || v->w32 || v->a < 0 || v->b < 0) continue;
      for (unsigned side = 0; side < 2; ++side) {
        int32_t shifted = side ? v->a : v->b, other = side ? v->b : v->a;
        SsaValue *sh = &s->values[shifted];
        uint64_t bits;
        if (sh->op != SO_SHL || sh->w32 || sh->cls != SC_INT || sh->a < 0 || !ssa_is_const(s, sh->b, &bits) || bits < 1 || bits > 3)
          continue;
        v->op = SO_LEA; v->a = other; v->b = sh->a; v->scale = (uint8_t)(1u << bits); ssa_set_aux(s, v, 0);
        changed = true;
        break;
      }
    }
  }
  if (changed) ssa_dce(s, order, n);
}
/* Cold-path sinking: move pure values and non-aliased loads whose every use is
   dominated by a single cold / early-exit target block T out of hot blocks into T.
   Eliminates hot-loop loads & spills that only feed cold error calls (e.g.
   `nodes[id].start` passed to `charge()`'s `fail()` path in `finish_tree`). */
void ssa_sink_cold(Ssa *s, const uint32_t *order, uint32_t n) {
  if (n < 2 || !s->value_count || s->ctx->debug_mode) return;
  ssa_dominators(s, order, n);
  if (s->failed || !s->dom_valid) return;
  if (s->has_loops) ssa_loop_depths(s, order, n);
  else for (uint32_t i = 0; i < n; ++i) s->blocks[order[i]].loop_depth = 0;
  int32_t *target = ssa_temp(s, (size_t)s->value_count * sizeof(int32_t));
  if (!target) { ssa_out_of_memory(s); return; }
  for (uint32_t v = 0; v < s->value_count; ++v) target[v] = -1;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t u = order[i];
    SsaBlock *ub = &s->blocks[u];
    SSA_FOR_VAL(s, ub, id) {
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if (v->op == SO_PHI) {
        for (uint32_t p = 0; p < ssa_val_count(s, v) && p < ub->preds.count; ++p) {
          int32_t op = (int32_t)s->lists[ssa_val_list(s, v) + p];
          if (op < 0 || (uint32_t)op >= s->value_count) continue;
          uint32_t pb = ub->preds.items[p];
          if (pb == s->values[op].block) target[op] = -2;
          else if (target[op] == -1) target[op] = (int32_t)pb;
          else if (target[op] >= 0 && (uint32_t)target[op] != pb) {
            if (ssa_dom_pair(s, (uint32_t)target[op], pb)) {}
            else if (ssa_dom_pair(s, pb, (uint32_t)target[op])) target[op] = (int32_t)pb;
            else target[op] = -2;
          }
        }
        continue;
      }
      uint32_t oc = ssa_operands(s, (uint32_t)id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < oc; ++o) {
        int32_t op = *ssa_slots[o];
        if (op < 0 || (uint32_t)op >= s->value_count) continue;
        if (u == s->values[op].block) target[op] = -2;
        else if (target[op] == -1) target[op] = (int32_t)u;
        else if (target[op] >= 0 && (uint32_t)target[op] != u) {
          if (ssa_dom_pair(s, (uint32_t)target[op], u)) {}
          else if (ssa_dom_pair(s, u, (uint32_t)target[op])) target[op] = (int32_t)u;
          else target[op] = -2;
        }
      }
    }
    if (ub->kind == SB_IF || ub->kind == SB_RETURN || ub->kind == SB_SWITCH) {
      int32_t ctrls[4] = {ub->control, ub->control2, ub->control3, ub->control4};
      for (unsigned c = 0; c < 4; ++c) {
        int32_t op = ctrls[c];
        if (op < 0 || (uint32_t)op >= s->value_count) continue;
        if (u == s->values[op].block) target[op] = -2;
        else if (target[op] == -1) target[op] = (int32_t)u;
        else if (target[op] >= 0 && (uint32_t)target[op] != u) {
          if (ssa_dom_pair(s, (uint32_t)target[op], u)) {}
          else if (ssa_dom_pair(s, u, (uint32_t)target[op])) target[op] = (int32_t)u;
          else target[op] = -2;
        }
      }
    }
  }
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    if (s->blocks[b].cold || s->blocks[b].profile_cold) continue;
    for (int32_t id = s->blocks[b].last_val, prev = id >= 0 ? s->val_links[id].prev : -1;
         id >= 0; id = prev, prev = id >= 0 ? s->val_links[id].prev : -1) {
      SsaValue *v = &s->values[id];
      if (v->dead || v->fused) continue;
      if (v->op == SO_PHI || v->op == SO_CONST || v->op == SO_PARAM || v->op == SO_FRAME || v->op == SO_SYMBOL)
        continue;
      bool is_load = v->op == SO_LOAD;
      if (!is_load && !ssa_pure(s, v)) continue;
      int32_t tid = target[id];
      if (tid < 0 || (uint32_t)tid == b || (uint32_t)tid >= s->block_count) continue;
      uint32_t t = (uint32_t)tid;
      SsaBlock *tb = &s->blocks[t];
      bool t_cold = tb->cold || tb->profile_cold || tb->kind == SB_RETURN || tb->kind == SB_EXIT ||
                    (tb->kind == SB_PLAIN && tb->succ[0] < s->block_count &&
                     (s->blocks[tb->succ[0]].kind == SB_RETURN || s->blocks[tb->succ[0]].kind == SB_EXIT));
      if (!t_cold) {
        SSA_FOR_VAL(s, tb, qid)
          if (!s->values[qid].dead && s->values[qid].op == SO_CALL) {
            t_cold = true; break;
          }
      }
      /* Immutable literal-pool loads can also sink safely into any branch
         target at the same or shallower loop depth, shrinking live ranges. */
      bool imm_load = is_load && v->a >= 0 && v->b < 0 && ssa_immutable_symbol(s, v->a) &&
                      tb->loop_depth <= s->blocks[b].loop_depth;
      if (!t_cold && !imm_load) continue;
      /* Verify unique single-predecessor chain b -> ... -> t with at least one
         branching block on the chain (sinking along a pure SB_PLAIN chain saves
         zero executions and only splits idioms / stretches live ranges). */
      uint32_t chain[8], clen = 0, cur = t;
      bool path_ok = false, branched = false;
      for (unsigned h = 0; h < 8; ++h) {
        if (s->blocks[cur].preds.count != 1) break;
        uint32_t pred = s->blocks[cur].preds.items[0];
        if (s->blocks[pred].kind != SB_PLAIN) branched = true;
        chain[clen++] = cur;
        if (pred == b) { path_ok = true; break; }
        cur = pred;
      }
      if (!path_ok || !branched) continue;
      if (is_load) {
        SsaPlace lp = ssa_place(s, v);
        uint64_t lbytes = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
        bool hazard = false;
        for (int32_t qid = s->val_links[id].next; qid >= 0 && !hazard; qid = s->val_links[qid].next) {
          const SsaValue *u = &s->values[qid];
          if (u->dead || !ssa_value_writes(u)) continue;
          if (u->op != SO_STORE) { hazard = true; break; }
          SsaPlace sp = ssa_place(s, u);
          uint64_t sbytes = ((uint64_t)ssa_aux2(s, u) & 0xff) / 8;
          if (!ssa_places_disjoint(s, lp, lbytes, v->tbaa, sp, sbytes, u->tbaa)) hazard = true;
        }
        for (uint32_t ci = 1; ci < clen && !hazard; ++ci) {
          SsaBlock *mb = &s->blocks[chain[ci]];
          for (int32_t qid = mb->first_val; qid >= 0 && !hazard; qid = s->val_links[qid].next) {
            const SsaValue *u = &s->values[qid];
            if (u->dead || !ssa_value_writes(u)) continue;
            if (u->op != SO_STORE) { hazard = true; break; }
            SsaPlace sp = ssa_place(s, u);
            uint64_t sbytes = ((uint64_t)ssa_aux2(s, u) & 0xff) / 8;
            if (!ssa_places_disjoint(s, lp, lbytes, v->tbaa, sp, sbytes, u->tbaa)) hazard = true;
          }
        }
        if (hazard) continue;
      }
      /* Move id from b into t right after t's phis. */
      ssa_block_unlink(s, b, (uint32_t)id);
      int32_t pos = s->blocks[t].first_val;
      while (pos >= 0 && s->values[pos].op == SO_PHI) pos = s->val_links[pos].next;
      ssa_block_insert_before(s, t, pos, (uint32_t)id);
    }
  }
}
void ssa_fuse(Ssa *s, const uint32_t *order, uint32_t n) {
  /* A comparison used only by selects in its block sits right before the first
     select and is emitted by it: CMP then CMOVcc (reusing flags across
     consecutive selects), or CSEL on AArch64. */
  for (uint32_t i = 0; i < n && !s->ctx->rv64; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (block->first_val < 0) continue;
    for (int32_t kid = s->val_links[block->first_val].next; kid >= 0; kid = s->val_links[kid].next) {
      SsaValue *v = &s->values[kid];
      if (v->op != SO_SELECT || v->dead || v->a < 0) continue;
      SsaValue *c = &s->values[v->a];
      uint32_t cuses = ssa_uses(s, (uint32_t)v->a);
      if (c->op != SO_CMP || cuses == 0 || c->block != order[i] || c->fused) continue;
      if (cuses > 1) {
        uint32_t select_uses = 0;
        SSA_FOR_VAL(s, block, qid) {
          SsaValue *u = &s->values[qid];
          if (!u->dead && u->op == SO_SELECT && u->a == v->a) ++select_uses;
        }
        if (select_uses != cuses) continue;
      }
      bool found = false;
      for (int32_t qid = s->val_links[kid].prev; qid >= 0; qid = s->val_links[qid].prev)
        if (qid == v->a) { found = true; break; }
      if (!found) continue;
      if (s->val_links[kid].prev != v->a) {
        ssa_block_unlink(s, order[i], (uint32_t)v->a);
        ssa_block_insert_before(s, order[i], kid, (uint32_t)v->a);
      }
      c->fused = true;
    }
  }
  /* x86-64: when a SO_CMP is shared solely across 2..4 SB_IF branches (e.g. GVN
     merged identical guard compares from adjacent inlined calls), clone it into
     each branch so every branch emits one macro-fused `cmp; jcc` instead of
     `cmp; setcc; movzbl; test; jcc` + `test; jcc`. */
  if (!s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32) {
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->kind != SB_IF || block->control < 0) continue;
      int32_t cid = block->control;
      SsaValue *cv = &s->values[cid];
      uint32_t cuses = ssa_uses(s, (uint32_t)cid);
      if (cv->op != SO_CMP || cv->dead || cv->fused || cuses < 2 || cuses > 4 ||
          cv->a < 0 || cv->b < 0)
        continue;
      uint32_t users[4], ucount = 0;
      for (uint32_t j = 0; j < n; ++j) {
        SsaBlock *ub = &s->blocks[order[j]];
        if (ub->kind == SB_IF && ub->control == cid) {
          if (ucount < 4) users[ucount] = order[j];
          ++ucount;
        }
      }
      if (ucount != cuses) continue;
      int32_t oa = cv->a, ob = cv->b;
      uint8_t cond = cv->cond;
      bool w32 = cv->w32;
      for (uint32_t u = 0; u < ucount; ++u) {
        int32_t clone = ssa_value(s, users[u], SO_CMP, SC_INT, oa, ob, -1, 0, 0);
        if (s->failed) return;
        s->values[clone].cond = cond;
        s->values[clone].w32 = w32;
        ssa_set_uses(s, (uint32_t)clone, 1);
        s->values[clone].fused = true;
        ssa_block_append(s, users[u], (uint32_t)clone);
        s->blocks[users[u]].control = clone;
      }
      ssa_add_uses(s, (uint32_t)oa, ucount - 1);
      ssa_add_uses(s, (uint32_t)ob, ucount - 1);
      s->values[cid].dead = true;
      ssa_set_uses(s, (uint32_t)cid, 0);
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (block->kind != SB_IF || block->control < 0) continue;
    SsaValue *v = &s->values[block->control];
    /* Ordered float comparisons branch directly on x86-64: ucomis then ja or
       jae, with the operands swapped for < and <=, so NaN needs no parity
       test. Equality keeps the materialized form. */
    bool float_branch = v->op == SO_FCMP && !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32 &&
                        ssa_aux(s, v) >= 2 && ssa_aux(s, v) <= 5;
    bool and_branch = v->op == SO_AND && v->cls == SC_INT && !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 &&
                      !s->ctx->t32 && ssa_pass_on("and_test") && v->a >= 0 && v->b >= 0;
    bool bool_ext_branch = v->op == SO_EXT && ssa_aux(s, v) == 1 && v->cls == SC_INT && !s->ctx->a64 && !s->ctx->rv64 &&
                           !s->ctx->rv32 && !s->ctx->t32 && ssa_pass_on("and_test") && v->a >= 0;
    if ((v->op != SO_CMP && !float_branch && !and_branch && !bool_ext_branch) || ssa_uses(s, (uint32_t)block->control) != 1) continue;
    if (v->block != order[i]) {
      /* A comparison used only by this branch moves down to it; its block
         dominates this one, so its operands are available here too. */
      uint32_t home_id = v->block;
      SsaBlock *home = &s->blocks[home_id];
      bool found = false;
      SSA_FOR_VAL(s, home, qid) {
        if (qid == block->control) { found = true; break; }
      }
      if (!found) continue;
      ssa_block_unlink(s, home_id, (uint32_t)block->control);
      ssa_block_append(s, order[i], (uint32_t)block->control);
    }
    v->fused = true;
    /* Keep it last so its operands stay live to the branch. */
    if (block->last_val != block->control) {
      bool in_block = false;
      SSA_FOR_VAL(s, block, qid) {
        if (qid == block->control) { in_block = true; break; }
      }
      if (in_block) {
        ssa_block_unlink(s, order[i], (uint32_t)block->control);
        ssa_block_append(s, order[i], (uint32_t)block->control);
      }
    }
  }
  /* x86-64: `(x & mask) == 0` or `!= 0`, as alignment checks and flag
     tests are, is one `test x, mask` when nothing else reads the and. */
  if (!s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32 && ssa_pass_on("and_test")) {
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->first_val < 0) continue;
      for (int32_t kid = s->val_links[block->first_val].next; kid >= 0; kid = s->val_links[kid].next) {
        SsaValue *c = &s->values[kid];
        if (c->dead || (c->op != SO_CHECK && c->op != SO_CMP) || (c->cond != CC_E && c->cond != CC_NE) ||
            c->a < 0 || c->b < 0)
          continue;
        uint64_t zero;
        int32_t and_id = ssa_is_const(s, c->b, &zero) && !zero ? c->a : ssa_is_const(s, c->a, &zero) && !zero ? c->b : -1;
        if (and_id < 0) continue;
        SsaValue *m = &s->values[and_id];
        int32_t imm;
        if (m->op != SO_AND || m->dead || m->fused || ssa_uses(s, (uint32_t)and_id) != 1 || m->cls != SC_INT ||
            m->a < 0 || m->b < 0)
          continue;
        bool right = ssa_imm32(s, m->b, &imm) && imm >= 0, left = !right && ssa_imm32(s, m->a, &imm) && imm >= 0;
        if (!right && !left) continue;
        if (m->block != order[i]) {
          /* Sink a single-use `x & imm32` from a dominating block (e.g. hoisted
             out of a loop) right before its check/compare so it fuses into `test`. */
          uint32_t home_id = m->block;
          SsaBlock *home = &s->blocks[home_id];
          bool found = false;
          SSA_FOR_VAL(s, home, qid) {
            if (qid == and_id) { found = true; break; }
          }
          if (!found) continue;
          ssa_block_unlink(s, home_id, (uint32_t)and_id);
          ssa_block_insert_before(s, order[i], kid, (uint32_t)and_id);
          m->fused = true;
          continue;
        }
        bool found = false;
        for (int32_t qid = s->val_links[kid].prev; qid >= 0; qid = s->val_links[qid].prev)
          if (qid == and_id) { found = true; break; }
        if (!found) continue;
        /* Right before its user, so its operand's interval reaches the test. */
        if (s->val_links[kid].prev != and_id) {
          ssa_block_unlink(s, order[i], (uint32_t)and_id);
          ssa_block_insert_before(s, order[i], kid, (uint32_t)and_id);
        }
        m->fused = true;
      }
    }
  }
  /* x86-64: fuse `((mask >> shift) & 1) == 0 / != 0` in branch controls into
     one `btq shift, mask` (+ strip redundant `shift & 63`, since btq masks mod 64). */
  if (!s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32 && ssa_pass_on("and_test")) {
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->kind != SB_IF || block->control < 0) continue;
      SsaValue *ctrl = &s->values[block->control];
      if (!ctrl->fused || ctrl->dead) continue;
      SsaValue *m = NULL;
      if (ctrl->op == SO_AND) m = ctrl;
      else if (ctrl->op == SO_CMP && (ctrl->cond == CC_E || ctrl->cond == CC_NE)) {
        if (ctrl->a >= 0 && s->values[ctrl->a].op == SO_AND && s->values[ctrl->a].fused) m = &s->values[ctrl->a];
        else if (ctrl->b >= 0 && s->values[ctrl->b].op == SO_AND && s->values[ctrl->b].fused) m = &s->values[ctrl->b];
      }
      if (!m || m->a < 0 || m->b < 0) continue;
      int32_t imm = 0, sh_id = -1;
      if (ssa_imm32(s, m->b, &imm) && imm == 1) sh_id = m->a;
      else if (ssa_imm32(s, m->a, &imm) && imm == 1) sh_id = m->b;
      if (sh_id < 0) continue;
      SsaValue *sh = &s->values[sh_id];
      uint64_t c = 0;
      if (sh->op != SO_SHR || sh->dead || sh->fused || ssa_uses(s, (uint32_t)sh_id) != 1 || sh->cls != SC_INT ||
          sh->w32 || sh->rotate || sh->block != order[i] || sh->a < 0 || sh->b < 0 ||
          ssa_is_const(s, sh->b, &c))
        continue;
      sh->fused = true;
      SsaValue *cnt = &s->values[sh->b];
      if (cnt->op == SO_AND && !cnt->dead && !cnt->fused && ssa_uses(s, (uint32_t)sh->b) == 1 && cnt->cls == SC_INT &&
          cnt->block == order[i] && cnt->a >= 0 && cnt->b >= 0 &&
          ((ssa_is_const(s, cnt->b, &c) && c == 63) || (ssa_is_const(s, cnt->a, &c) && c == 63)))
        cnt->fused = true;
    }
  }
  /* x86-64: fold a single-use 64-bit or u32 load directly into a branch-fused
     SO_CMP when no memory effect intervenes, emitting one `cmp reg/imm, mem`. */
  if (!s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32) {
    bool *fits = NULL;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->kind != SB_IF || block->control < 0 || block->val_count < 2) continue;
      SsaValue *c = &s->values[block->control];
      if (c->op != SO_CMP || !c->fused || c->dead || c->a < 0 || c->b < 0) continue;
      if (block->last_val != block->control) continue;
      for (unsigned side = 0; side < 2; ++side) {
        int32_t lid = side ? c->b : c->a, oid = side ? c->a : c->b;
        SsaValue *ld = &s->values[lid];
        if (ld->op != SO_LOAD || ld->dead || ld->fused || ld->cls != SC_INT || ssa_uses(s, (uint32_t)lid) != 1 || ld->block != order[i])
          continue;
        bool is64 = (ssa_aux2(s, ld) & 0xff) == 64;
        bool is_unsigned_cmp = c->cond == CC_E || c->cond == CC_NE || c->cond == CC_B ||
                               c->cond == CC_BE || c->cond == CC_A || c->cond == CC_AE;
        uint64_t uimm8 = 0;
        bool is_u8 = ssa_aux2(s, ld) == SSA_MEM(8, 0, 0) && is_unsigned_cmp &&
                     ssa_is_const(s, oid, &uimm8) && uimm8 <= UINT8_MAX;
        bool is_u32 = ssa_aux2(s, ld) == SSA_MEM(32, 0, 0) && is_unsigned_cmp;
        if (!is64 && !is_u32 && !is_u8) continue;
        if (is_u32) {
          if (!fits) { ++s->range_stamp; fits = ssa_fits32_all(s, order, n); }
          if (!fits || !fits[oid]) continue;
        }
        bool found = false, hazard = false;
        for (int32_t qid = s->val_links[block->control].prev; qid >= 0; qid = s->val_links[qid].prev) {
          if (qid == lid) { found = true; break; }
          SsaValue *u = &s->values[qid];
          if (!u->dead && u->effect && u->op != SO_LOAD) { hazard = true; break; }
        }
        if (!found || hazard) continue;
        /* Place ld right before c so ssa_intervals keeps its address operands live. */
        if (s->val_links[block->control].prev != lid) {
          ssa_block_unlink(s, order[i], (uint32_t)lid);
          ssa_block_insert_before(s, order[i], block->control, (uint32_t)lid);
        }
        ld->fused = true;
        if (!is64 && s->values[oid].op == SO_CONST && s->values[oid].cls == SC_INT &&
            s->values[oid].retain_constant && ssa_uses(s, (uint32_t)oid) == 1 &&
            (uint64_t)ssa_aux(s, &s->values[oid]) <= UINT32_MAX)
          s->values[oid].retain_constant = false;
        break;
      }
    }
    /* Clear retain_constant on u32 constants whose every live use folds as an
       x86-64 32-bit immediate (w32 CMP/CHECK/ALU or <=32-bit STORE). */
    bool any_retained = false;
    for (uint32_t id = 0; id < s->value_count; ++id) {
      SsaValue *v = &s->values[id];
      if (!v->dead && v->op == SO_CONST && v->cls == SC_INT && v->retain_constant &&
          (uint64_t)ssa_aux(s, v) <= UINT32_MAX) { any_retained = true; break; }
    }
    if (any_retained) {
      SsaMark rmark = ssa_mark(s);
      uint8_t *needs_reg = ssa_temp_zero(s, (size_t)(s->value_count + 1));
      if (needs_reg) {
        for (uint32_t i = 0; i < n; ++i) {
          SsaBlock *block = &s->blocks[order[i]];
          int32_t ctrls[4] = {block->control, block->control2, block->control3, block->control4};
          for (unsigned j = 0; j < 4; ++j) if (ctrls[j] >= 0) needs_reg[ctrls[j]] = 1;
          SSA_FOR_VAL(s, block, uid) {
            SsaValue *u = &s->values[uid];
            if (u->dead) continue;
            uint32_t cnt = ssa_operands(s, (uint32_t)uid, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t j = 0; j < cnt; ++j) {
              int32_t op = *ssa_slots[j];
              if (op < 0 || s->values[op].op != SO_CONST || !s->values[op].retain_constant) continue;
              if ((u->op == SO_CMP || u->op == SO_CHECK) && u->w32) continue;
              if (u->op == SO_STORE && (ssa_aux2(s, u) & 0xff) <= 32 && !(ssa_aux2(s, u) >> 9 & 1) &&
                  ssa_slots[j] == &u->c) continue;
              if ((u->op == SO_ADD || u->op == SO_SUB || u->op == SO_ADDO || u->op == SO_SUBO ||
                   u->op == SO_AND || u->op == SO_OR || u->op == SO_XOR) && u->w32 &&
                  (ssa_slots[j] == &u->b || (u->op != SO_SUB && u->op != SO_SUBO && ssa_slots[j] == &u->a)))
                continue;
              needs_reg[op] = 1;
            }
          }
        }
        for (uint32_t id = 0; id < s->value_count; ++id) {
          SsaValue *v = &s->values[id];
          if (!v->dead && v->op == SO_CONST && v->cls == SC_INT && v->retain_constant &&
              (uint64_t)ssa_aux(s, v) <= UINT32_MAX && !needs_reg[id])
            v->retain_constant = false;
        }
      }
      ssa_rewind(s, rmark);
    }
  }
}
static void ssa_phi_moves(SsaEmit *e, uint32_t from, uint32_t to) {
  Ssa *s = e->s;
  SsaBlock *target = &s->blocks[to];
  uint32_t index = UINT32_MAX;
  for (uint32_t p = 0; p < target->preds.count; ++p) if (target->preds.items[p] == from) { index = p; break; }
  if (index == UINT32_MAX) return;
  SsaMove stack_moves[64], *moves = stack_moves;
  uint32_t count = 0, capacity = 64;
  SSA_FOR_VAL(s, target, id) {
    SsaValue *phi = &s->values[id];
    if (phi->op != SO_PHI) break;
    if (phi->dead || (ssa_vreg(s, phi) < 0 && ssa_vslot(s, phi) < 0)) continue;
    if (count == capacity) {
      SsaMove *grown = ssa_temp(s, 2 * capacity * sizeof(SsaMove));
      if (!grown) return;
      memcpy(grown, moves, count * sizeof(SsaMove));
      moves = grown; capacity *= 2;
    }
    SsaMove m = ssa_source(e, (int32_t)s->lists[ssa_val_list(s, phi) + index]);
    m.cls = phi->cls;
    ssa_destination(e, &m, id);
    moves[count++] = m;
  }
  ssa_parallel(e, moves, count);
}
/* Whether any SO_FRAME address in the function escapes to a call, store value,
   inline asm, or return (if false, sibling tail calls may safely tear down the
   caller's stack frame before jumping to the callee). */
static bool ssa_frame_escapes(Ssa *s, const uint32_t *order, uint32_t n) {
  bool any_frame = false;
  for (uint32_t i = 0; i < n && !any_frame; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      const SsaValue *u = &s->values[id];
      if (!u->dead && u->op == SO_FRAME) { any_frame = true; break; }
    }
  }
  if (!any_frame) return false;
  SsaMark mark = ssa_mark(s);
  uint8_t *is_frame = ssa_temp_zero(s, (size_t)s->value_count + 1);
  if (!is_frame) { ssa_rewind(s, mark); return true; }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      if (!s->values[id].dead && s->values[id].op == SO_FRAME) is_frame[id] = 1;
    }
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, id) {
        const SsaValue *u = &s->values[id];
        if (u->dead || is_frame[id]) continue;
        bool f = false;
        if (u->op == SO_LEA || u->op == SO_COPY) f = u->a >= 0 && is_frame[u->a];
        else if (u->op == SO_ADD || u->op == SO_SUB)
          f = (u->a >= 0 && is_frame[u->a]) || (u->b >= 0 && is_frame[u->b]);
        else if (u->op == SO_SELECT)
          f = (u->b >= 0 && is_frame[u->b]) || (u->c >= 0 && is_frame[u->c]);
        else if (u->op == SO_PHI) {
          for (uint32_t p = 0; p < ssa_val_count(s, u) && !f; ++p) {
            int32_t op = (int32_t)s->lists[ssa_val_list(s, u) + p];
            if (op >= 0 && is_frame[op]) f = true;
          }
        }
        if (f) { is_frame[id] = 1; changed = true; }
      }
    }
  }
  bool escapes = false;
  for (uint32_t i = 0; i < n && !escapes; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c)
      if (controls[c] >= 0 && is_frame[controls[c]]) { escapes = true; break; }
    for (int32_t id = block->first_val; id >= 0 && !escapes; id = s->val_links[id].next) {
      const SsaValue *u = &s->values[id];
      if (u->dead) continue;
      switch (u->op) {
      case SO_FRAME: case SO_LEA: case SO_ADD: case SO_SUB: case SO_COPY: case SO_PHI: case SO_SELECT:
      case SO_CMP: case SO_CHECK: case SO_ZEROMEM:
        continue;
      case SO_LOAD:
        if (u->b >= 0 && is_frame[u->b]) escapes = true;
        continue;
      case SO_STORE:
        if ((u->b >= 0 && is_frame[u->b]) || (u->c >= 0 && is_frame[u->c])) escapes = true;
        continue;
      case SO_COPYMEM: case SO_COPYN:
        if (u->c >= 0 && is_frame[u->c]) escapes = true;
        continue;
      default: {
        uint32_t oc = ssa_operands(s, (uint32_t)id, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t q = 0; q < oc; ++q)
          if (*ssa_slots[q] >= 0 && is_frame[*ssa_slots[q]]) { escapes = true; break; }
        break;
      }
      }
    }
  }
  ssa_rewind(s, mark);
  return escapes;
}
/* Returns the value id within `block` of a direct x86-64 SysV SO_CALL
   eligible for sibling tail-call optimization, or -1 if none. */
static int32_t ssa_find_sibling_tail_call(SsaEmit *e, const SsaBlock *block) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  if (block->kind != SB_RETURN || !block->val_count ||
      ctx->debug_mode || ctx->dwarf || ctx->trace_table ||
      ctx->win64 || ctx->darwin || ctx->a64 || ctx->rv64 || ctx->rv32 || ctx->t32 ||
      ctx->bare_stack_limit || ctx->bare_stack_checks ||
      e->has_avx2 || e->frame_escapes || s->x87_offset ||
      !s->f || s->f->is_main || abi_memory(ctx, s->ir, s->f->return_type))
    return -1;
  int32_t call_id = -1;
  for (int32_t id = block->last_val; id >= 0; id = s->val_links[id].prev) {
    const SsaValue *u = &s->values[id];
    if (u->dead && u->op != SO_CALL) continue;
    if (u->op == SO_CALL) { call_id = id; break; }
    if (u->op == SO_RESULT || u->op == SO_EXT || u->op == SO_COPY || u->op == SO_CONST) continue;
    return -1;
  }
  if (call_id < 0) return -1;
  const SsaValue *v = &s->values[call_id];
  if (ssa_aux2(s, v) != 0 || v->al_count || v->x87 || ssa_val_count(s, v) > 16) return -1;
  for (uint32_t i = 0; i < ssa_val_count(s, v); ++i) {
    int32_t loc = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i + 1];
    int32_t bytes = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i + 2];
    if (bytes > 0 || loc >= SSA_STACK) return -1;
  }
  SsaAlloc *alloc = e->alloc;
  uint32_t lo = 0, hi = alloc->save_count;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if (alloc->saves[mid].call < (uint32_t)call_id) lo = mid + 1; else hi = mid;
  }
  if (lo < alloc->save_count && alloc->saves[lo].call == (uint32_t)call_id) return -1;
  int32_t ret_vals[4] = {block->control, block->control2, block->control3, block->control4};
  if (ret_vals[0] < 0) {
    if (s->f->return_type != DYN_TYPE_VOID) return -1;
    for (int32_t id = s->val_links[call_id].next; id >= 0; id = s->val_links[id].next) {
      const SsaValue *u = &s->values[id];
      if (u->dead) continue;
      if (u->op == SO_RESULT && u->a == call_id) continue;
      return -1;
    }
    return call_id;
  }
  unsigned integers = 0, floats = 0;
  for (unsigned p = 0; p < 4; ++p) {
    if (ret_vals[p] < 0) continue;
    int32_t rv = ret_vals[p];
    const SsaValue *u = &s->values[rv];
    if (u->op != SO_RESULT || u->a != call_id || ssa_aux(s, u) >= X_X87) return -1;
    unsigned src_reg = ssa_result_register(ctx, ssa_aux(s, u));
    unsigned dst_reg = ssa_float_class(u->cls) ? ssa_result_register(ctx, X_XMM0 + floats++)
                                               : ssa_result_register(ctx, integers++);
    if (src_reg != dst_reg) return -1;
  }
  for (int32_t id = s->val_links[call_id].next; id >= 0; id = s->val_links[id].next) {
    const SsaValue *u = &s->values[id];
    if (u->dead) continue;
    if (u->op == SO_RESULT && u->a == call_id) continue;
    return -1;
  }
  return call_id;
}
static void ssa_emit_sibling_tail_call(SsaEmit *e, int32_t call_id) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  const SsaValue *v = &s->values[call_id];
  SsaMove moves[16];
  uint32_t count = 0;
  for (uint32_t i = 0; i < ssa_val_count(s, v); ++i) {
    int32_t value = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i];
    int32_t location = (int32_t)s->lists[ssa_val_list(s, v) + 3 * i + 1];
    SsaMove m = ssa_source(e, value);
    m.dst_kind = L_REG;
    m.dst = ssa_location_register(ctx, location);
    moves[count++] = m;
  }
  ssa_parallel(e, moves, count);
  unsigned k = 0;
  for (unsigned r = 0; r < 16; ++r) {
    if (!(e->alloc->used_callee >> r & 1)) continue;
    x86_mem_op(ctx, -1, true, OP1(0x8b), r, ssa_frame_mem(e, (int32_t)(e->save_base - 8 * k++)), false);
  }
  if (s->has_canary) {
    size_t at;
    if (e->use_rsp) {
      x86_mem_op(ctx, -1, true, OP1(0x8b), X_R11, ssa_frame_mem(e, -8), false);
      CODE(0x64, 0x4c, 0x33, 0x1c, 0x25, 0x28, 0x00, 0x00, 0x00); /* xor %fs:0x28, %r11 */
      CODE(0x0f, 0x85); at = ctx->text.n; word(ctx, 0); /* jne rel32 */
    } else at = canary_emit_check(ctx);
    e->canary_fails = ssa_grow(s, e->canary_fails, &e->canary_fail_capacity, e->canary_fail_count + 1, sizeof(*e->canary_fails));
    if (!s->failed) e->canary_fails[e->canary_fail_count++] = at;
  }
  if (!e->omit_fp) {
    if (e->use_rsp) x86_stack_adjust(ctx, (int64_t)e->frame_bytes + 8);
    else byte(ctx, 0xc9); /* leave */
  }
  byte(ctx, 0xe9); /* jmp rel32 */
  be_relocate(ctx, (unsigned)ssa_aux(s, v), R_X86_64_PLT32, -4);
  word(ctx, 0);
}
static void ssa_epilogue(SsaEmit *e) {
  BackendContext *ctx = e->ctx;
  unsigned k = 0;
  if (ctx->rv64) {
    for (unsigned r = 0; r < 32; ++r)
      if (e->alloc->used_callee >> r & 1)
        rvs_slot_access(ctx, false, r, (SsaMemory){8, -1, 1, (int32_t)(e->save_base - 8 * k++)});
    if (e->s->has_canary) {
      size_t at = canary_emit_check(ctx);
      e->canary_fails = ssa_grow(e->s, e->canary_fails, &e->canary_fail_capacity, e->canary_fail_count + 1, sizeof(*e->canary_fails));
      if (!e->s->failed) e->canary_fails[e->canary_fail_count++] = at;
    }
    ssa_debug_epilogue(e);
    rv_move(ctx, 2, 8);
    rv_memory(ctx, false, 8, 2, 0, 3, false); rv_memory(ctx, false, 1, 2, 8, 3, false);
    rv_i(ctx, 0x13, 2, 2, 16, 0); rv_i(ctx, 0x67, 0, 1, 0, 0);
    return;
  }
  if (ctx->a64) {
    if (ctx->winarm64) {
      /* isa_return would mark the epilogue directly; SSA marks it once the
         final emission is known to stand. */
      BackendDwarf *dwarf = ctx->dwarf;
      ssa_debug_epilogue(e);
      ctx->dwarf = NULL; isa_return(ctx); ctx->dwarf = dwarf;
      return;
    }
    for (unsigned r = 0; r < 32; ++r)
      if (e->alloc->used_callee >> r & 1)
        a64s_slot_access(ctx, false, r, (SsaMemory){A64_FP, -1, 1, (int32_t)(e->save_base - 8 * k++)});
    if (e->s->has_canary) {
      size_t at = canary_emit_check(ctx);
      e->canary_fails = ssa_grow(e->s, e->canary_fails, &e->canary_fail_capacity, e->canary_fail_count + 1, sizeof(*e->canary_fails));
      if (!e->s->failed) e->canary_fails[e->canary_fail_count++] = at;
    }
    ssa_debug_epilogue(e);
    if (e->omit_fp) { a64_word(ctx, 0xd65f03c0u); return; } /* ret */
    a64_word(ctx, 0x910003bfu); /* mov sp, x29 */
    a64_word(ctx, 0xa8c17bfdu); /* ldp x29, x30, [sp], #16 */
    a64_word(ctx, 0xd65f03c0u); /* ret */
    return;
  }
  if (ctx->win64) {
    if (e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper before SSE XMM6-15 restores */
    for (unsigned h = 0; h < 4; ++h)
      if (e->alloc->used_callee >> win64_home[h] & 1)
        x86_mem_op(ctx, -1, true, OP1(0x8b), win64_home[h], (SsaMemory){X_RBP, -1, 1, 16 + 8 * (int32_t)h}, false);
    for (unsigned r = X_R13; r <= X_R15; ++r)
      if (e->alloc->used_callee >> r & 1)
        x86_mem_op(ctx, -1, true, OP1(0x8b), r, (SsaMemory){X_RBP, -1, 1, (int32_t)(e->save_base - 8 * k++)}, false);
    unsigned xk = 0;
    for (unsigned x = 6; x <= 15; ++x)
      if (e->alloc->used_callee >> (X_XMM0 + x) & 1)
        x86_mem_op(ctx, -1, false, OP2(0x0f, 0x28), x, (SsaMemory){X_RSP, -1, 1, (int32_t)(e->xmm_save_base + 16u * xk++)}, false);
  } else {
    for (unsigned r = 0; r < 16; ++r) {
      if (!(e->alloc->used_callee >> r & 1)) continue;
      x86_mem_op(ctx, -1, true, OP1(0x8b), r, ssa_frame_mem(e, (int32_t)(e->save_base - 8 * k++)), false);
    }
    if (e->has_avx2) CODE(0xc5, 0xf8, 0x77); /* vzeroupper */
    if (e->s->has_canary) {
      size_t at;
      if (e->use_rsp) {
        x86_mem_op(ctx, -1, true, OP1(0x8b), X_R11, ssa_frame_mem(e, -8), false);
        CODE(0x64, 0x4c, 0x33, 0x1c, 0x25, 0x28, 0x00, 0x00, 0x00); /* xor %fs:0x28, %r11 */
        CODE(0x0f, 0x85); at = ctx->text.n; word(ctx, 0); /* jne rel32 */
      } else at = canary_emit_check(ctx);
      e->canary_fails = ssa_grow(e->s, e->canary_fails, &e->canary_fail_capacity, e->canary_fail_count + 1, sizeof(*e->canary_fails));
      if (!e->s->failed) e->canary_fails[e->canary_fail_count++] = at;
    }
  }
  ssa_debug_epilogue(e);
  if (e->omit_fp) { CODE(0xc3); return; } /* ret */
  if (e->use_rsp) {
    x86_stack_adjust(ctx, (int64_t)e->frame_bytes + 8);
    CODE(0xc3); /* ret */
    return;
  }
  CODE(0xc9, 0xc3); /* leave; ret */
}
/* Shrink-wrapping by duplication: when a path from the entry reaches a
   return through blocks without effects, that path runs once before the
   prologue, straight from the argument registers. Its loads go to scratch
   registers, its checks and every branch off the path jump to the regular
   entry, which repeats the work with the frame in place. Emission is
   speculative: a path that meets anything else is rewound. */
typedef struct {
  uint8_t kind; /* 0 not yet known, 1 constant k, 2 register reg + k, 3 same as value k */
  uint8_t reg;
  int64_t k;
} SsaSymbol;
typedef struct {
  SsaEmit *e;
  SsaSymbol *sym;
  uint8_t *visited;
  unsigned scratch;
  size_t exits[16];
  unsigned exit_count;
} SsaEarly;
static bool ssa_early_pure(uint8_t op) {
  switch (op) {
  case SO_CONST: case SO_PARAM: case SO_PHI: case SO_COPY: case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND:
  case SO_OR: case SO_XOR: case SO_SHL: case SO_SHR: case SO_SAR: case SO_NEG: case SO_NOT: case SO_BSWAP: case SO_EXT: case SO_CMP:
  case SO_FCMP: case SO_FADD: case SO_FSUB: case SO_FMUL: case SO_FDIV: case SO_FNEG: case SO_ITOF: case SO_FCVT:
  case SO_BITS: case SO_SYMBOL: case SO_FRAME: case SO_LEA: case SO_SELECT: case SO_MULH: case SO_LOAD: return true;
  default: return false;
  }
}
static int ssa_early_scratch(SsaEarly *w) {
  static const unsigned char x86[] = {X_RAX, X_R10, X_R11}, a64[] = {9, 10, 11, 12, 13};
  if (w->e->ctx->a64) return w->scratch < sizeof(a64) ? a64[w->scratch++] : -1;
  return w->scratch < sizeof(x86) ? x86[w->scratch++] : -1;
}
/* A register holding the symbol exactly, emitting a move or an add if needed. */
static int ssa_early_register(SsaEarly *w, SsaSymbol x) {
  BackendContext *ctx = w->e->ctx;
  if (x.kind == 2 && !x.k) return x.reg;
  int d = ssa_early_scratch(w);
  if (d < 0) return -1;
  if (ctx->a64) {
    if (x.kind == 1) a64s_immediate(ctx, (unsigned)d, (uint64_t)x.k);
    else if (x.k > -4096 && x.k < 4096) a64s_add_immediate(ctx, (unsigned)d, x.reg, x.k);
    else return -1;
    return d;
  }
  if (x.kind == 1) x86_move_immediate(ctx, (unsigned)d, (uint64_t)x.k);
  else if (x.k >= INT32_MIN && x.k <= INT32_MAX)
    x86_mem_op(ctx, -1, true, OP1(0x8d), (unsigned)d, (SsaMemory){(int)x.reg, -1, 1, (int32_t)x.k}, false);
  else return -1;
  return d;
}
static bool ssa_early_value(SsaEarly *w, int32_t id, SsaSymbol *out) {
  Ssa *s = w->e->s; BackendContext *ctx = w->e->ctx;
  for (unsigned hops = 0; w->sym[id].kind == 3 && hops < 64; ++hops) id = (int32_t)w->sym[id].k;
  if (w->sym[id].kind == 3) return false;
  if (w->sym[id].kind) { *out = w->sym[id]; return true; }
  SsaValue *v = &s->values[id];
  /* 32-bit forms (ssa_narrow32) take the regular path. */
  if (v->cls != SC_INT || !w->visited[v->block] || v->w32) return false;
  SsaSymbol x = {0, 0, 0}, y = {0, 0, 0}, r = {0, 0, 0};
  switch (v->op) {
  case SO_CONST: r = (SsaSymbol){1, 0, ssa_aux(s, v)}; break;
  case SO_COPY: if (!ssa_early_value(w, v->a, &r)) return false; break;
  case SO_ADD: case SO_SUB: case SO_AND: case SO_OR: case SO_XOR: {
    if (!ssa_early_value(w, v->a, &x) || !ssa_early_value(w, v->b, &y)) return false;
    uint64_t a = (uint64_t)x.k, b = (uint64_t)y.k;
    if (x.kind == 1 && y.kind == 1) {
      uint64_t n = v->op == SO_ADD ? a + b : v->op == SO_SUB ? a - b : v->op == SO_AND ? (a & b) : v->op == SO_OR ? (a | b) : (a ^ b);
      r = (SsaSymbol){1, 0, (int64_t)n};
    } else if (v->op == SO_ADD && (x.kind == 1 || y.kind == 1)) {
      SsaSymbol base = x.kind == 1 ? y : x;
      r = (SsaSymbol){2, base.reg, (int64_t)((uint64_t)base.k + (x.kind == 1 ? a : b))};
    } else if (v->op == SO_SUB && y.kind == 1) {
      r = (SsaSymbol){2, x.reg, (int64_t)(a - b)};
    } else if (v->op != SO_SUB && v->op != SO_ADD && y.kind == 1 && y.k >= INT32_MIN && y.k <= INT32_MAX && !ctx->a64) {
      int source = ssa_early_register(w, x), d = ssa_early_scratch(w);
      if (source < 0 || d < 0) return false;
      x86_mov(ctx, (unsigned)d, (unsigned)source);
      unsigned extension = v->op == SO_AND ? 4 : v->op == SO_OR ? 1 : 6;
      if (y.k >= -128 && y.k <= 127) { x86_reg_op(ctx, -1, true, OP1(0x83), extension, (unsigned)d, false); byte(ctx, (uint8_t)y.k); }
      else { x86_reg_op(ctx, -1, true, OP1(0x81), extension, (unsigned)d, false); word(ctx, (uint32_t)y.k); }
      r = (SsaSymbol){2, (uint8_t)d, 0};
    } else if (v->op != SO_SUB && v->op != SO_ADD && ctx->a64) {
      int left = ssa_early_register(w, x), right = ssa_early_register(w, y), d = ssa_early_scratch(w);
      if (left < 0 || right < 0 || d < 0) return false;
      uint32_t opcode = v->op == SO_AND ? 0x8a000000u : v->op == SO_OR ? 0xaa000000u : 0xca000000u;
      a64_word(ctx, opcode | (uint32_t)right << 16 | (uint32_t)left << 5 | (uint32_t)d);
      r = (SsaSymbol){2, (uint8_t)d, 0};
    } else return false;
    break;
  }
  case SO_LOAD: {
    unsigned bits = ssa_aux2(s, v) & 0xff;
    bool sign = ssa_aux2(s, v) >> 8 & 1;
    if (v->b >= 0 || ssa_aux2(s, v) >> 9 & 1 || !ssa_early_value(w, v->a, &x) || x.kind != 2) return false;
    int64_t disp = x.k + ssa_aux(s, v);
    int d = ssa_early_scratch(w);
    if (d < 0 || disp < INT32_MIN || disp > INT32_MAX) return false;
    SsaMemory m = {(int)x.reg, -1, 1, (int32_t)disp};
    if (ctx->a64) a64s_memory(ctx, bits, sign, false, false, (unsigned)d, m);
    else if (bits == 8) x86_mem_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbe) : OP2(0x0f, 0xb6), (unsigned)d, m, false);
    else if (bits == 16) x86_mem_op(ctx, -1, sign, sign ? OP2(0x0f, 0xbf) : OP2(0x0f, 0xb7), (unsigned)d, m, false);
    else if (bits == 32) x86_mem_op(ctx, -1, sign, sign ? OP1(0x63) : OP1(0x8b), (unsigned)d, m, false);
    else x86_mem_op(ctx, -1, true, OP1(0x8b), (unsigned)d, m, false);
    r = (SsaSymbol){2, (uint8_t)d, 0};
    break;
  }
  default: return false;
  }
  w->sym[id] = r;
  *out = r;
  return true;
}
/* Sets the flags for a cond b; the condition to branch on comes back. */
static bool ssa_early_compare(SsaEarly *w, int32_t a, int32_t b, Cond *cond) {
  BackendContext *ctx = w->e->ctx;
  SsaSymbol x, y;
  if (*cond >= 10 || !ssa_early_value(w, b, &y)) return false;
  /* (p & mask) == 0, as an alignment check tests: TEST without the AND. */
  SsaValue *and = &w->e->s->values[a];
  if (!ctx->a64 && (*cond == CC_E || *cond == CC_NE) && y.kind == 1 && !y.k && and->op == SO_AND && !w->sym[a].kind) {
    SsaSymbol mask;
    if (ssa_early_value(w, and->b, &mask) && mask.kind == 1 && mask.k >= INT32_MIN && mask.k <= INT32_MAX &&
        ssa_early_value(w, and->a, &x) && x.kind == 2) {
      int left = ssa_early_register(w, x);
      if (left < 0) return false;
      x86_reg_op(ctx, -1, true, OP1(0xf7), 0, (unsigned)left, false);
      word(ctx, (uint32_t)mask.k);
      return true;
    }
  }
  if (!ssa_early_value(w, a, &x)) return false;
  if (x.kind == 1 && y.kind != 1) { SsaSymbol t = x; x = y; y = t; *cond = ssa_swap(*cond); }
  int left = ssa_early_register(w, x);
  if (left < 0) return false;
  if (ctx->a64) {
    if (y.kind == 1 && (uint64_t)y.k < 4096) a64_word(ctx, 0xf100001fu | (uint32_t)y.k << 10 | (uint32_t)left << 5);
    else if (y.kind == 1 && 0 - (uint64_t)y.k < 4096) a64_word(ctx, 0xb100001fu | (uint32_t)(0 - (uint64_t)y.k) << 10 | (uint32_t)left << 5);
    else {
      int right = ssa_early_register(w, y);
      if (right < 0) return false;
      a64_word(ctx, 0xeb00001fu | (uint32_t)right << 16 | (uint32_t)left << 5);
    }
    return true;
  }
  if (y.kind == 1 && !y.k) x86_reg_op(ctx, -1, true, OP1(0x85), (unsigned)left, (unsigned)left, false);
  else if (y.kind == 1 && y.k >= -128 && y.k <= 127) { x86_reg_op(ctx, -1, true, OP1(0x83), 7, (unsigned)left, false); byte(ctx, (uint8_t)y.k); }
  else if (y.kind == 1 && y.k >= INT32_MIN && y.k <= INT32_MAX) { x86_reg_op(ctx, -1, true, OP1(0x81), 7, (unsigned)left, false); word(ctx, (uint32_t)y.k); }
  else {
    int right = ssa_early_register(w, y);
    if (right < 0) return false;
    x86_reg_op(ctx, -1, true, OP1(0x39), (unsigned)right, (unsigned)left, false);
  }
  return true;
}
/* A branch to the regular entry when cond holds; patched at the end. */
static bool ssa_early_leave(SsaEarly *w, Cond cond) {
  BackendContext *ctx = w->e->ctx;
  if (w->exit_count >= sizeof(w->exits) / sizeof(w->exits[0])) return false;
  w->exits[w->exit_count++] = ctx->text.n + (ctx->a64 ? 0 : 1);
  if (ctx->a64) a64_word(ctx, 0x54000000u | a64_cond[cond]);
  else { byte(ctx, (unsigned char)(x86_jcc[cond] - 0x10)); byte(ctx, 0); }
  return true;
}
static bool ssa_early_walk(SsaEarly *w, uint32_t b, uint32_t from, unsigned depth) {
  Ssa *s = w->e->s; BackendContext *ctx = w->e->ctx;
  if (depth > 8 || w->visited[b]) return false;
  w->visited[b] = 1;
  SsaBlock *block = &s->blocks[b];
  uint32_t edge = 0;
  if (from != UINT32_MAX) {
    while (edge < block->preds.count && block->preds.items[edge] != from) ++edge;
    if (edge == block->preds.count) return false;
  }
  SSA_FOR_VAL(s, block, id) {
    SsaValue *v = &s->values[id];
    if (v->dead) continue;
    if (v->op == SO_PHI) {
      if (edge >= ssa_val_count(s, v)) return false;
      w->sym[id] = (SsaSymbol){3, 0, s->lists[ssa_val_list(s, v) + edge]};
    } else if (v->op == SO_PARAM) {
      if (from != UINT32_MAX) return false;
      if (v->cls == SC_INT && ssa_aux(s, v) >= 0 && ssa_aux(s, v) < 8) w->sym[id] = (SsaSymbol){2, (uint8_t)ssa_location_register(ctx, (int)ssa_aux(s, v)), 0};
    } else if (v->op == SO_CHECK) {
      Cond cond = (Cond)v->cond;
      if (!ssa_early_compare(w, v->a, v->b, &cond) || !ssa_early_leave(w, ssa_negate(cond))) return false;
    } else if (v->op == SO_ADDO || v->op == SO_SUBO) {
      /* Checked add/sub with a known-zero identity operand cannot overflow. */
      SsaSymbol ax, by;
      if (v->cls != SC_INT || v->w32 || !ssa_early_value(w, v->a, &ax) || !ssa_early_value(w, v->b, &by)) return false;
      if (v->op == SO_ADDO && ax.kind == 1 && ax.k == 0) w->sym[id] = by;
      else if (by.kind == 1 && by.k == 0) w->sym[id] = ax;
      else return false;
    } else if ((v->effect && v->op != SO_LOAD) || !ssa_early_pure(v->op)) return false;
  }
  if (block->kind == SB_PLAIN) return ssa_early_walk(w, block->succ[0], b, depth + 1);
  if (block->kind == SB_RETURN) {
    if (block->control2 >= 0) return false;
    if (block->control < 0) {
      if (s->f->return_type != DYN_TYPE_VOID) return false;
    } else {
      SsaSymbol r;
      if (s->values[block->control].cls != SC_INT || !ssa_early_value(w, block->control, &r)) return false;
      if (ctx->a64) {
        if (r.kind == 1) a64s_immediate(ctx, 0, (uint64_t)r.k);
        else if (r.k > -4096 && r.k < 4096) a64s_add_immediate(ctx, 0, r.reg, r.k);
        else return false;
      } else {
        if (r.kind == 1) x86_move_immediate(ctx, X_RAX, (uint64_t)r.k);
        else if (!r.k) x86_mov(ctx, X_RAX, r.reg);
        else if (r.k >= INT32_MIN && r.k <= INT32_MAX)
          x86_mem_op(ctx, -1, true, OP1(0x8d), X_RAX, (SsaMemory){(int)r.reg, -1, 1, (int32_t)r.k}, false);
        else return false;
      }
    }
    if (ctx->a64) a64_word(ctx, 0xd65f03c0u); /* ret */
    else byte(ctx, 0xc3);
    return true;
  }
  if (block->kind != SB_IF || block->control < 0) return false;
  SsaValue *c = &s->values[block->control];
  Cond cond = CC_NE;
  if (c->op == SO_CMP && c->cls == SC_INT) {
    cond = (Cond)c->cond;
    if (!ssa_early_compare(w, c->a, c->b, &cond)) return false;
  } else {
    SsaSymbol x;
    if (!ssa_early_value(w, block->control, &x)) return false;
    int left = ssa_early_register(w, x);
    if (left < 0) return false;
    if (ctx->a64) a64_word(ctx, 0xf100001fu | (uint32_t)left << 5);
    else x86_reg_op(ctx, -1, true, OP1(0x85), (unsigned)left, (unsigned)left, false);
  }
  /* Try the warm side first; the other one leaves for the regular entry. */
  size_t n = (size_t)(s->value_count + 1);
  SsaSymbol *saved = ssa_temp(s, n * sizeof(SsaSymbol));
  uint8_t *seen = ssa_temp(s, s->block_count + 1);
  if (!saved || !seen) return false;
  memcpy(saved, w->sym, n * sizeof(SsaSymbol));
  memcpy(seen, w->visited, s->block_count + 1);
  size_t text = ctx->text.n;
  unsigned scratch = w->scratch, exits = w->exit_count;
  bool cold_first = s->blocks[block->succ[0]].cold && !s->blocks[block->succ[1]].cold;
  for (unsigned attempt = 0; attempt < 2; ++attempt) {
    unsigned side = attempt ^ (cold_first ? 1u : 0u);
    if (ssa_early_leave(w, side ? cond : ssa_negate(cond)) && ssa_early_walk(w, block->succ[side], b, depth + 1)) return true;
    ctx->text.n = text; w->scratch = scratch; w->exit_count = exits;
    memcpy(w->sym, saved, n * sizeof(SsaSymbol));
    memcpy(w->visited, seen, s->block_count + 1);
  }
  return false;
}
static void ssa_early_return(SsaEmit *e, const uint32_t *order) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  const DynIrFunction *f = s->f;
  if (ctx->rv64 || ctx->win64 || ctx->winarm64 || f->is_main || f->variadic || ctx->debug_mode || ctx->dwarf ||
      ctx->trace_table || !e->alloc->used_callee || s->return_slot != UINT32_MAX || s->x87_offset) return;
  SsaEarly w = {.e = e};
  w.sym = ssa_temp_zero(s, (size_t)(s->value_count + 1) * sizeof(SsaSymbol));
  w.visited = ssa_temp_zero(s, s->block_count + 1);
  if (!w.sym || !w.visited) return;
  size_t start = ctx->text.n;
  bool ok = ssa_early_walk(&w, order[0], UINT32_MAX, 0);
  /* Worth it only when short: the regular entry repeats this work. */
  if (ok && ctx->text.n - start > (ctx->a64 ? 64 : 48)) ok = false;
  for (unsigned i = 0; ok && i < w.exit_count; ++i) {
    size_t at = w.exits[i];
    if (ctx->a64) {
      uint32_t instruction;
      memcpy(&instruction, ctx->text.data + at, 4);
      instruction |= (uint32_t)((ctx->text.n - at) / 4) << 5;
      memcpy(ctx->text.data + at, &instruction, 4);
    } else if (ctx->text.n - at - 1 > 127) ok = false;
    else ctx->text.data[at] = (unsigned char)(ctx->text.n - at - 1);
  }
  if (!ok) ctx->text.n = start;
}
/* order with cold blocks moved to the end, keeping relative order within
   each group. A block is cold when it is a failure exit or every successor
   is cold. The entry block stays first. */
bool ssa_is_rotatable_header(const Ssa *s, const SsaBlock *h) {
  if (h->kind != SB_IF || h->control < 0) return false;
  const SsaValue *c = &s->values[h->control];
  if (!c->fused || c->op != SO_CMP) return false;
  SSA_FOR_VAL(s, h, vid) {
    const SsaValue *v = &s->values[vid];
    if (v->op == SO_PHI || vid == h->control ||
        (v->op == SO_CONST && !ssa_located(s, v)) || ssa_remat_sym(s, v))
      continue;
    return false;
  }
  return true;
}
/* Follow empty forwarding blocks with zero phi moves (mirrors ssa_landing
   before SsaEmit is constructed). */
static uint32_t ssa_layout_landing(const Ssa *s, const SsaAlloc *a, uint32_t b) {
  for (uint32_t hops = 0; hops < s->block_count && b < s->block_count; ++hops) {
    if (a && a->cache_count) {
      bool cm = false;
      for (uint32_t c = 0; c < a->cache_count && !cm; ++c)
        cm = a->caches[c].preheader == b || a->cache_member[(size_t)c * s->block_count + b] == 2;
      if (cm) return b;
    }
    const SsaBlock *block = &s->blocks[b];
    if (block->kind != SB_PLAIN || block->succ[0] == b || block->succ[0] >= s->block_count ||
        s->blocks[block->succ[0]].order <= block->order)
      return b;
    bool empty = true;
    SSA_FOR_VAL(s, block, id) {
      const SsaValue *v = &s->values[id];
      if (!(v->dead && v->op != SO_CALL) && v->op != SO_COPY && v->op != SO_PARAM && v->op != SO_FRAME &&
          !(v->op == SO_CONST && !ssa_located(s, v)) && !ssa_remat_sym(s, v)) {
        empty = false;
        break;
      }
    }
    if (!empty) return b;
    const SsaBlock *to = &s->blocks[block->succ[0]];
    uint32_t pred = UINT32_MAX;
    for (uint32_t p = 0; p < to->preds.count; ++p)
      if (to->preds.items[p] == b) { pred = p; break; }
    if (pred == UINT32_MAX) return b;
    bool zero_moves = true;
    SSA_FOR_VAL(s, to, pid) {
      const SsaValue *phi = &s->values[pid];
      if (phi->op != SO_PHI) break;
      if (phi->dead || pred >= ssa_val_count(s, phi)) continue;
      uint32_t src = s->lists[ssa_val_list(s, phi) + pred];
      int pr = ssa_reg(s, (uint32_t)pid), sr = ssa_reg(s, src);
      int ps = ssa_slot(s, (uint32_t)pid), ss = ssa_slot(s, src);
      if (pr != sr || (pr < 0 && ps != ss)) { zero_moves = false; break; }
    }
    if (!zero_moves) return b;
    b = block->succ[0];
  }
  return b;
}
uint32_t *ssa_cold_layout(Ssa *s, const SsaAlloc *a, const uint32_t *order, uint32_t n) {
  uint32_t *layout = ssa_keep(s, (n + 1) * sizeof(uint32_t));
  if (!layout) return NULL;
  uint32_t hot_n = 0;
  for (uint32_t i = 0; i < n; ++i) if (i == 0 || !s->blocks[order[i]].cold) layout[hot_n++] = order[i];
  uint32_t at = hot_n;
  for (uint32_t i = 1; i < n; ++i) if (s->blocks[order[i]].cold) layout[at++] = order[i];
  /* Loop-top latch rotation (MachineBlockPlacement): for a loop with a
     rotatable pure-compare header `h` and a single hot back-edge `latch`,
     when the loop body starts with `if cond { taken } -> latch`, placing
     `latch` immediately before `body_top` lets `latch` fall straight through
     into `body_top` after repeating `h`'s test. That cuts skipped iterations
     from 2 taken branches (`jne latch` + `jb body_top`) down to 1 (`jne latch`),
     strictly reducing taken branches across all branch probabilities. */
  if (hot_n >= 4 && s->has_loops && !s->ctx->debug_mode && (!a || !a->split_count)) {
    for (uint32_t hi = 0; hi + 2 < hot_n; ++hi) {
      uint32_t h = layout[hi];
      const SsaBlock *hb = &s->blocks[h];
      if (!ssa_is_rotatable_header(s, hb)) continue;
      uint32_t latch = UINT32_MAX, back_edges = 0;
      for (uint32_t p = 0; p < hb->preds.count; ++p) {
        uint32_t pred = hb->preds.items[p];
        if (s->blocks[pred].order >= hb->order) {
          ++back_edges;
          latch = pred;
        }
      }
      if (back_edges != 1 || latch == h || s->blocks[latch].cold ||
          s->blocks[latch].kind != SB_PLAIN || s->blocks[latch].succ[0] != h)
        continue;
      /* Find the real in-loop body_top (following any empty forwarding block). */
      uint32_t l0 = ssa_layout_landing(s, a, hb->succ[0]);
      uint32_t l1 = ssa_layout_landing(s, a, hb->succ[1]);
      uint32_t bt_pos = UINT32_MAX, latch_pos = UINT32_MAX;
      for (uint32_t k = hi + 1; k < hot_n; ++k) {
        if (layout[k] == latch) latch_pos = k;
        if (bt_pos == UINT32_MAX && (layout[k] == l0 || layout[k] == l1) &&
            s->blocks[layout[k]].loop_depth >= hb->loop_depth)
          bt_pos = k;
      }
      if (bt_pos == UINT32_MAX || latch_pos == UINT32_MAX || latch_pos <= bt_pos) continue;
      /* A loop latch often follows a PHI-only merge block (`merge -> latch`)
         where `if` arms join before the loop counter increment. Treat that
         2-block `[merge, latch]` pair as one latch unit when rotating. */
      uint32_t latch_start_pos = latch_pos;
      uint32_t target_latch = latch;
      const SsaBlock *lb = &s->blocks[latch];
      if (lb->preds.count == 1 && latch_pos > bt_pos + 1 && layout[latch_pos - 1] == lb->preds.items[0]) {
        uint32_t m = layout[latch_pos - 1];
        const SsaBlock *mb = &s->blocks[m];
        if (mb->kind == SB_PLAIN && !mb->cold && mb->succ[0] == latch) {
          bool phi_only = true;
          SSA_FOR_VAL(s, mb, mvid) {
            const SsaValue *mv = &s->values[mvid];
            if (!mv->dead && mv->op != SO_PHI && mv->op != SO_COPY &&
                !(mv->op == SO_CONST && !ssa_located(s, mv)) && !ssa_remat_sym(s, mv)) {
              phi_only = false;
              break;
            }
          }
          if (phi_only) { latch_start_pos = latch_pos - 1; target_latch = m; }
        }
      }
      uint32_t body_top = layout[bt_pos];
      const SsaBlock *bt = &s->blocks[body_top];
      if (bt->kind != SB_IF || bt->cold) continue;
      uint32_t bt0 = ssa_layout_landing(s, a, bt->succ[0]);
      uint32_t bt1 = ssa_layout_landing(s, a, bt->succ[1]);
      bool s0_latch = bt0 == target_latch;
      bool s1_latch = bt1 == target_latch;
      if (s0_latch == s1_latch) continue;
      uint32_t taken = s0_latch ? bt1 : bt0;
      bool taken_inside = false;
      for (uint32_t k = bt_pos + 1; k < latch_start_pos; ++k)
        if (layout[k] == taken) { taken_inside = true; break; }
      if (!taken_inside) continue;
      bool ok = true;
      for (uint32_t k = bt_pos; k <= latch_pos && ok; ++k)
        if (s->blocks[layout[k]].loop_depth < hb->loop_depth) ok = false;
      if (a && a->cache_count) {
        for (uint32_t c = 0; c < a->cache_count && ok; ++c) {
          uint8_t hm = a->cache_member[(size_t)c * s->block_count + h];
          for (uint32_t k = hi; k <= latch_pos && ok; ++k) {
            uint32_t bk = layout[k];
            uint8_t bm = a->cache_member[(size_t)c * s->block_count + bk];
            if (a->caches[c].preheader == bk || bm == 2 || bm != hm) ok = false;
          }
        }
      }
      if (!ok) continue;
      uint32_t move_n = latch_pos - latch_start_pos + 1;
      uint32_t moved[2] = {layout[latch_start_pos], layout[latch_pos]};
      memmove(&layout[bt_pos + move_n], &layout[bt_pos], (latch_start_pos - bt_pos) * sizeof(uint32_t));
      for (uint32_t m = 0; m < move_n; ++m) layout[bt_pos + m] = moved[m];
      hi = bt_pos + move_n - 1;
    }
  }
  return layout;
}
typedef struct {
  uint32_t target_block, tslot;
  int32_t target_k, value;
  uint8_t part;
} SsaResolvedBind;
typedef struct { uint32_t id, start, end; } SsaRegIv;
typedef struct {
  size_t open_pc;
  uint8_t expr[24];
  uint8_t expr_len;
} SsaLocOpen;
typedef struct {
  bool active;
  SsaMark mark;
  uint32_t tracked_count, nvars;
  uint32_t *slot_to_local;
  bool *slot_is_pair, *slot_is_alias, *slot_is_signed;
  uint32_t *block_to_idx;
  int32_t *block_in, *cur_vals;
  SsaLocOpen *open;
  SsaResolvedBind *binds;
  uint32_t *block_bind_first, *block_bind_end;
  SsaRegIv *reg_iv;
  uint32_t reg_iv_first[65];
  const SsaLive *live;
} SsaLocTracker;

static bool ssa_loc_init(SsaEmit *e, SsaLocTracker *t, uint32_t n) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  const DynIrProgram *ir = s->ir; const DynIrFunction *f = s->f;
  t->active = false;
  if (!ctx->dwarf || ctx->debug_mode || !e->rpo || !n || !f->local_count) return false;
  uint32_t tracked = 0;
  for (uint32_t i = 0; i < f->local_count; ++i)
    if (!s->memory_local[i] || s->alias[i] >= 0) ++tracked;
  if (!tracked) return false;
  uint32_t nvars = 2 * tracked;
  if ((uint64_t)n * (uint64_t)nvars > (1u << 22)) return false;
  t->mark = ssa_mark(s);
  t->tracked_count = tracked;
  t->nvars = nvars;
  uint32_t *local_to_slot = ssa_temp(s, f->local_count * sizeof(uint32_t));
  t->slot_to_local = ssa_temp(s, tracked * sizeof(uint32_t));
  t->slot_is_pair = ssa_temp_zero(s, tracked * sizeof(bool));
  t->slot_is_alias = ssa_temp_zero(s, tracked * sizeof(bool));
  t->slot_is_signed = ssa_temp_zero(s, tracked * sizeof(bool));
  t->block_to_idx = ssa_temp(s, s->block_count * sizeof(uint32_t));
  t->block_in = ssa_temp(s, (size_t)n * nvars * sizeof(int32_t));
  int32_t *block_out = ssa_temp(s, (size_t)n * nvars * sizeof(int32_t));
  t->cur_vals = ssa_temp(s, nvars * sizeof(int32_t));
  t->open = ssa_temp_zero(s, tracked * sizeof(SsaLocOpen));
  t->block_bind_first = ssa_temp_zero(s, s->block_count * sizeof(uint32_t));
  t->block_bind_end = ssa_temp_zero(s, s->block_count * sizeof(uint32_t));
  int32_t *val_pos = ssa_temp(s, (s->value_count ? s->value_count : 1) * sizeof(int32_t));
  if (!local_to_slot || !t->slot_to_local || !t->slot_is_pair || !t->slot_is_alias ||
      !t->slot_is_signed || !t->block_to_idx || !t->block_in || !block_out || !t->cur_vals ||
      !t->open || !t->block_bind_first || !t->block_bind_end || !val_pos) {
    ssa_rewind(s, t->mark);
    return false;
  }
  for (uint32_t i = 0, ts = 0; i < f->local_count; ++i) {
    if (s->memory_local[i] && s->alias[i] < 0) { local_to_slot[i] = UINT32_MAX; continue; }
    local_to_slot[i] = ts;
    t->slot_to_local[ts] = i;
    DynType lt = ir->locals[f->local_start + i].type;
    t->slot_is_pair[ts] = pair_value(lt);
    t->slot_is_alias[ts] = s->alias[i] >= 0;
    t->slot_is_signed[ts] = signed_scalar(storage_type(ir, lt));
    ++ts;
  }
  for (uint32_t b = 0; b < s->block_count; ++b) t->block_to_idx[b] = UINT32_MAX;
  for (uint32_t v = 0; v < s->value_count; ++v) val_pos[v] = -1;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = e->rpo[i];
    t->block_to_idx[b] = i;
    SsaBlock *blk = &s->blocks[b];
    uint32_t k = 0;
    SSA_FOR_VAL(s, blk, vid) { val_pos[vid] = (int32_t)k++; }
  }
  /* Resolve debug bindings to final surviving (block, instruction index). */
  uint32_t raw_cap = s->debug_bind_count ? s->debug_bind_count : 1;
  SsaResolvedBind *raw = ssa_temp(s, raw_cap * sizeof(SsaResolvedBind));
  uint32_t raw_count = 0;
  if (!raw) { ssa_rewind(s, t->mark); return false; }
  for (uint32_t i = 0; i < s->debug_bind_count; ++i) {
    const SsaDebugBind *db = &s->debug_binds[i];
    if (db->local >= f->local_count) continue;
    uint32_t ts = local_to_slot[db->local];
    if (ts == UINT32_MAX || t->slot_is_alias[ts]) continue;
    int32_t val = ssa_resolve_fast(s->values, db->value);
    if (val < 0 || (uint32_t)val >= s->value_count) continue;
    uint32_t tb = UINT32_MAX;
    int32_t tk = -1;
    if (db->block < s->block_count && t->block_to_idx[db->block] != UINT32_MAX) {
      tb = db->block;
      if (db->is_phi || db->anchor == UINT32_MAX) {
        tk = -1;
      } else if (db->anchor < s->value_count && val_pos[db->anchor] >= 0 &&
                 s->values[db->anchor].block == db->block) {
        tk = val_pos[db->anchor];
      } else {
        SsaBlock *blk = &s->blocks[db->block];
        uint32_t k = 0;
        SSA_FOR_VAL(s, blk, vid) {
          if (s->values[vid].op != SO_PHI && (uint32_t)vid < s->build_value_count && (uint32_t)vid < db->anchor)
            tk = (int32_t)k;
          ++k;
        }
        const SsaValue *vv = &s->values[val];
        if (vv->block == db->block && vv->op != SO_PHI && vv->op != SO_CONST &&
            vv->op != SO_FRAME && val_pos[val] > tk)
          tk = val_pos[val];
      }
    } else if (db->anchor != UINT32_MAX && db->anchor < s->value_count && val_pos[db->anchor] >= 0) {
      tb = s->values[db->anchor].block;
      tk = val_pos[db->anchor];
    } else if (val_pos[val] >= 0 && s->values[val].op != SO_CONST &&
               s->values[val].op != SO_PARAM && s->values[val].op != SO_FRAME) {
      tb = s->values[val].block;
      tk = val_pos[val];
    }
    if (tb >= s->block_count || t->block_to_idx[tb] == UINT32_MAX) continue;
    raw[raw_count++] = (SsaResolvedBind){.target_block = tb, .tslot = ts, .target_k = tk,
                                         .value = val, .part = db->part};
  }
  /* Group resolved bindings by target_block, preserving instruction and recording order. */
  t->binds = ssa_temp(s, (raw_count ? raw_count : 1) * sizeof(SsaResolvedBind));
  uint32_t *counts = ssa_temp_zero(s, s->block_count * sizeof(uint32_t));
  if (!t->binds || !counts) { ssa_rewind(s, t->mark); return false; }
  for (uint32_t i = 0; i < raw_count; ++i) ++counts[raw[i].target_block];
  uint32_t acc = 0;
  for (uint32_t b = 0; b < s->block_count; ++b) {
    t->block_bind_first[b] = acc;
    acc += counts[b];
    t->block_bind_end[b] = acc;
    counts[b] = t->block_bind_first[b];
  }
  for (uint32_t i = 0; i < raw_count; ++i) t->binds[counts[raw[i].target_block]++] = raw[i];
  for (uint32_t b = 0; b < s->block_count; ++b) {
    uint32_t lo = t->block_bind_first[b], hi = t->block_bind_end[b];
    for (uint32_t i = lo + 1; i < hi; ++i) {
      SsaResolvedBind cur = t->binds[i];
      uint32_t j = i;
      while (j > lo && t->binds[j - 1].target_k > cur.target_k) { t->binds[j] = t->binds[j - 1]; --j; }
      t->binds[j] = cur;
    }
  }
  /* Predecessor-meet dataflow over RPO to compute exact block_in[b] for each variable. */
  size_t total_cells = (size_t)n * nvars;
  for (size_t i = 0; i < total_cells; ++i) t->block_in[i] = block_out[i] = -2;
  for (unsigned iter = 0; iter < 4; ++iter) {
    bool changed = false;
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t b = e->rpo[i];
      int32_t *in = &t->block_in[(size_t)i * nvars];
      int32_t *out = &block_out[(size_t)i * nvars];
      if (i == 0) {
        for (uint32_t v = 0; v < nvars; ++v) in[v] = -1;
        for (uint32_t ts = 0; ts < tracked; ++ts)
          if (t->slot_is_alias[ts])
            in[2 * ts] = ssa_resolve_fast(s->values, s->alias[t->slot_to_local[ts]]);
      } else {
        SsaBlock *blk = &s->blocks[b];
        for (uint32_t v = 0; v < nvars; ++v) {
          int32_t merged = -2;
          for (uint32_t p = 0; p < blk->preds.count; ++p) {
            uint32_t pi = t->block_to_idx[blk->preds.items[p]];
            if (pi == UINT32_MAX) continue;
            int32_t pv = block_out[(size_t)pi * nvars + v];
            if (pv == -2) continue;
            if (merged == -2) merged = pv;
            else if (merged != pv) merged = -1;
          }
          in[v] = merged == -2 ? -1 : merged;
        }
      }
      uint32_t bi = t->block_bind_first[b], be = t->block_bind_end[b];
      while (bi < be && t->binds[bi].target_k < 0) {
        in[2 * t->binds[bi].tslot + t->binds[bi].part] = t->binds[bi].value;
        ++bi;
      }
      memcpy(t->cur_vals, in, nvars * sizeof(int32_t));
      while (bi < be) {
        t->cur_vals[2 * t->binds[bi].tslot + t->binds[bi].part] = t->binds[bi].value;
        ++bi;
      }
      for (uint32_t v = 0; v < nvars; ++v) {
        if (out[v] != t->cur_vals[v]) { out[v] = t->cur_vals[v]; changed = true; }
      }
    }
    if (!changed) break;
  }
  /* Index permanent register intervals for dead-hole sharing shadow detection. */
  uint32_t rcount[64] = {0}, rtotal = 0;
  for (uint32_t id = 0; id < s->value_count; ++id) {
    const SsaValue *v = &s->values[id];
    int vr = ssa_reg(s, id), vsl = ssa_slot(s, id);
    if (!v->dead && v->op != SO_PHI && vr >= 0 && vr < 64 && vsl < 0) {
      ++rcount[vr]; ++rtotal;
    }
  }
  t->reg_iv = ssa_temp(s, (rtotal ? rtotal : 1) * sizeof(SsaRegIv));
  if (!t->reg_iv) { ssa_rewind(s, t->mark); return false; }
  uint32_t rcur[64];
  for (unsigned r = 0, off = 0; r < 64; ++r) {
    t->reg_iv_first[r] = off;
    rcur[r] = off;
    off += rcount[r];
  }
  t->reg_iv_first[64] = rtotal;
  t->live = e->alloc->live;
  for (uint32_t id = 0; id < s->value_count; ++id) {
    const SsaValue *v = &s->values[id];
    int vr = ssa_reg(s, id), vsl = ssa_slot(s, id);
    if (!v->dead && v->op != SO_PHI && vr >= 0 && vr < 64 && vsl < 0)
      t->reg_iv[rcur[vr]++] = (SsaRegIv){id, t->live[id].start, t->live[id].end};
  }
  t->active = true;
  return true;
}

static bool ssa_loc_reg_shadowed(const SsaLocTracker *t, const SsaValue *w, uint32_t val_id,
                                 unsigned reg, uint32_t pos) {
  if (reg >= 64) return false;
  uint32_t w_start = w->op == SO_PARAM ? 0 : t->live[val_id].start;
  for (uint32_t i = t->reg_iv_first[reg], end = t->reg_iv_first[reg + 1]; i < end; ++i) {
    const SsaRegIv *iv = &t->reg_iv[i];
    if (iv->id != val_id && iv->start > w_start && iv->start < pos && pos <= iv->end)
      return true;
  }
  return false;
}

static int32_t ssa_loc_call_save_slot(const SsaAlloc *a, uint32_t call_id, uint32_t val_id) {
  uint32_t lo = 0, hi = a->save_count;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if (a->saves[mid].call < call_id) lo = mid + 1; else hi = mid;
  }
  for (uint32_t i = lo; i < a->save_count && a->saves[i].call == call_id; ++i)
    if (a->saves[i].value == val_id) return a->saves[i].slot;
  return -1;
}

static uint8_t ssa_loc_expr_val(SsaEmit *e, const SsaLocTracker *t, int32_t val, uint32_t pos,
                                bool is_alias, bool is_signed, uint32_t save_call_id,
                                uint8_t *out, size_t cap) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  if (val < 0 || (uint32_t)val >= s->value_count) return 0;
  const SsaValue *v = &s->values[val];
  if (is_alias) {
    if (v->op == SO_FRAME) return backend_dwarf_expr_fbreg(out, cap, ssa_aux(s, v), false);
    if (v->dead) return 0;
    bool live = v->op == SO_PARAM ? (pos <= t->live[val].end) : (t->live[val].start <= pos && pos <= t->live[val].end);
    if (!live) return 0;
    if (save_call_id != UINT32_MAX) {
      int32_t sl = ssa_loc_call_save_slot(e->alloc, save_call_id, (uint32_t)val);
      if (sl >= 0) {
        int32_t fb = (int32_t)(e->spill_base - 8 * ((uint32_t)sl + ssa_class_slots(v->cls) - 1));
        return backend_dwarf_expr_fbreg(out, cap, fb, true);
      }
    }
    int vreg = ssa_reg(s, (uint32_t)val);
    int32_t vsl = ssa_slot(s, (uint32_t)val);
    if (vreg >= 0 && !ssa_loc_reg_shadowed(t, v, (uint32_t)val, (unsigned)vreg, pos))
      return backend_dwarf_expr_reg(ctx->dwarf, out, cap, (unsigned)vreg, true);
    if (vsl >= 0) {
      int32_t fb = (int32_t)(e->spill_base - 8 * ((uint32_t)vsl + ssa_class_slots(v->cls) - 1));
      return backend_dwarf_expr_fbreg(out, cap, fb, true);
    }
    return 0;
  }
  if (v->op == SO_CONST) {
    if (v->cls == SC_INT) return backend_dwarf_expr_const(out, cap, (uint64_t)ssa_aux(s, v), is_signed);
    if (v->cls == SC_F64 || v->cls == SC_F32) {
      if (!v->dead && t->live[val].start <= pos && pos <= t->live[val].end) {
        if (save_call_id != UINT32_MAX) {
          int32_t sl = ssa_loc_call_save_slot(e->alloc, save_call_id, (uint32_t)val);
          if (sl >= 0) {
            int32_t fb = (int32_t)(e->spill_base - 8 * ((uint32_t)sl + ssa_class_slots(v->cls) - 1));
            return backend_dwarf_expr_fbreg(out, cap, fb, false);
          }
        }
        int vreg = ssa_reg(s, (uint32_t)val);
        int32_t vsl = ssa_slot(s, (uint32_t)val);
        if (vreg >= 0 && !ssa_loc_reg_shadowed(t, v, (uint32_t)val, (unsigned)vreg, pos))
          return backend_dwarf_expr_reg(ctx->dwarf, out, cap, (unsigned)vreg, false);
        if (vsl >= 0) {
          int32_t fb = (int32_t)(e->spill_base - 8 * ((uint32_t)vsl + ssa_class_slots(v->cls) - 1));
          return backend_dwarf_expr_fbreg(out, cap, fb, false);
        }
      }
      uint64_t bits = v->cls == SC_F32 ? (uint32_t)ssa_aux(s, v) : (uint64_t)ssa_aux(s, v);
      return backend_dwarf_expr_const(out, cap, bits, false);
    }
    return 0;
  }
  if (v->op == SO_FRAME) {
    uint8_t n = backend_dwarf_expr_fbreg(out, cap ? cap - 1 : 0, ssa_aux(s, v), false);
    if (!n) return 0;
    out[n] = 0x9f; /* DW_OP_stack_value: the pointer value itself is FP + aux */
    return (uint8_t)(n + 1);
  }
  if (v->dead) return 0;
  bool live = v->op == SO_PARAM ? (pos <= t->live[val].end) : (t->live[val].start <= pos && pos <= t->live[val].end);
  if (!live) return 0;
  if (save_call_id != UINT32_MAX) {
    int32_t sl = ssa_loc_call_save_slot(e->alloc, save_call_id, (uint32_t)val);
    if (sl >= 0) {
      int32_t fb = (int32_t)(e->spill_base - 8 * ((uint32_t)sl + ssa_class_slots(v->cls) - 1));
      return backend_dwarf_expr_fbreg(out, cap, fb, false);
    }
  }
  int vreg = ssa_reg(s, (uint32_t)val);
  int32_t vsl = ssa_slot(s, (uint32_t)val);
  if (vreg >= 0 && !ssa_loc_reg_shadowed(t, v, (uint32_t)val, (unsigned)vreg, pos))
    return backend_dwarf_expr_reg(ctx->dwarf, out, cap, (unsigned)vreg, false);
  if (vsl >= 0) {
    int32_t fb = (int32_t)(e->spill_base - 8 * ((uint32_t)vsl + ssa_class_slots(v->cls) - 1));
    return backend_dwarf_expr_fbreg(out, cap, fb, false);
  }
  return 0;
}

static void ssa_loc_push(SsaEmit *e, uint32_t local, size_t begin, size_t end,
                         const uint8_t *expr, uint8_t expr_len) {
  if (end <= begin || !expr_len) return;
  e->dwarf_locs = ssa_grow(e->s, e->dwarf_locs, &e->dwarf_loc_capacity,
                           e->dwarf_loc_count + 1, sizeof(*e->dwarf_locs));
  if (e->s->failed) return;
  BackendDwarfLoc loc = {.begin = begin, .end = end, .expr_len = expr_len};
  memcpy(loc.expr, expr, expr_len);
  e->dwarf_locs[e->dwarf_loc_count].local = local;
  e->dwarf_locs[e->dwarf_loc_count++].loc = loc;
}

static void ssa_loc_sync(SsaEmit *e, SsaLocTracker *t, size_t cur_pc, uint32_t pos, uint32_t save_call_id) {
  if (!t->active) return;
  for (uint32_t ts = 0; ts < t->tracked_count; ++ts) {
    uint8_t expr[24];
    uint8_t len = 0;
    if (t->slot_is_pair[ts]) {
      uint8_t lo[12], hi[12];
      uint8_t lo_len = ssa_loc_expr_val(e, t, t->cur_vals[2 * ts], pos, false, false, save_call_id, lo, sizeof(lo));
      uint8_t hi_len = ssa_loc_expr_val(e, t, t->cur_vals[2 * ts + 1], pos, false, false, save_call_id, hi, sizeof(hi));
      if (lo_len && hi_len) len = backend_dwarf_expr_pair(expr, sizeof(expr), lo, lo_len, hi, hi_len, 8);
    } else {
      len = ssa_loc_expr_val(e, t, t->cur_vals[2 * ts], pos, t->slot_is_alias[ts],
                             t->slot_is_signed[ts], save_call_id, expr, sizeof(expr));
    }
    SsaLocOpen *op = &t->open[ts];
    if (op->expr_len == len && (!len || !memcmp(op->expr, expr, len))) continue;
    if (op->expr_len && cur_pc > op->open_pc)
      ssa_loc_push(e, t->slot_to_local[ts], op->open_pc, cur_pc, op->expr, op->expr_len);
    op->open_pc = cur_pc;
    op->expr_len = len;
    if (len) memcpy(op->expr, expr, len);
  }
}

static void ssa_loc_flush(SsaEmit *e, SsaLocTracker *t, size_t cur_pc) {
  if (!t->active) return;
  for (uint32_t ts = 0; ts < t->tracked_count; ++ts) {
    SsaLocOpen *op = &t->open[ts];
    if (op->expr_len && cur_pc > op->open_pc)
      ssa_loc_push(e, t->slot_to_local[ts], op->open_pc, cur_pc, op->expr, op->expr_len);
    op->expr_len = 0;
  }
}

bool ssa_emit_function(SsaEmit *e, const uint32_t *order, uint32_t n) {
  Ssa *s = e->s; BackendContext *ctx = e->ctx;
  SsaAlloc *a = e->alloc;
  /* Local splits (ssa_local_splits), in order of first position: active
     ones hold their register from the first use to the last. */
  uint32_t split_next = 0, split_active[64], split_actives = 0;
  /* Unset until emitted, so a jump to a block that never gets an address
     fails the build instead of branching into another function. */
  for (uint32_t b = 0; b < s->block_count; ++b) s->blocks[b].at = SIZE_MAX;
  unsigned saves = 0, xmm_saves = 0;
  if (ctx->win64) {
    for (unsigned r = X_R13; r <= X_R15; ++r) saves += a->used_callee >> r & 1;
    for (unsigned x = 6; x <= 15; ++x) xmm_saves += a->used_callee >> (X_XMM0 + x) & 1;
  } else {
    for (unsigned r = 0; r < 32; ++r) saves += a->used_callee >> r & 1;
  }
  uint32_t frame = (s->frame + 7) / 8 * 8;
  e->save_base = 0u - frame - 8;
  e->spill_base = 0u - frame - 8 * saves - 8;
  /* Microsoft x64: every call needs the 32-byte home area, even one
     without stack arguments such as main's initializer call. */
  if (ctx->win64 && s->calls && s->outgoing < 32) s->outgoing = 32;
  uint32_t xmm_off = xmm_saves ? (s->outgoing + 15u) / 16u * 16u : 0u;
  if (xmm_saves && (xmm_off >> 4) > 0x3fffffu) return false;
  e->xmm_save_base = xmm_off;
  uint64_t lower = xmm_saves ? (uint64_t)xmm_off + 16u * xmm_saves : (uint64_t)s->outgoing;
  uint64_t total = (uint64_t)frame + 8 * saves + 8 * (uint64_t)a->spill_slots + lower;
  total = (total + 15) / 16 * 16;
  if (total > MAX_AGGREGATE + (1u << 20)) return false;
  e->frame_bytes = (uint32_t)total;
  bool leaf_plain = !ctx->rv64 && !ctx->win64 && !ctx->winarm64 && !ctx->debug_mode &&
                    !ctx->dwarf && !ctx->trace_table && total == 0 && saves == 0 &&
                    s->return_slot == UINT32_MAX && !s->x87_offset && ssa_pass_on("omit_fp");
  for (uint32_t i = 0; i < n && leaf_plain; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    for (int32_t vid = block->first_val; vid >= 0 && leaf_plain; vid = s->val_links[vid].next) {
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      /* A check or panic sets up a frame on its own non-returning path, so a
         leaf with only checks/panics/traps needs no frame in its prologue. */
      if (v->op == SO_CALL || (v->op == SO_ASM && s->asm_blocks[ssa_aux(s, v)].call) ||
          v->op == SO_FRAME || v->op == SO_VLOOP || (v->op == SO_PARAM && ssa_aux(s, v) >= SSA_STACK) ||
          ((v->op == SO_CHECK || v->op == SO_PANIC) && !ssa_pass_on("frameless_checks")))
        leaf_plain = false;
    }
  }
  e->omit_fp = leaf_plain;
  e->use_rsp = s->use_rsp;
  e->has_avx2 = false;
  if (ctx->avx2 && !ctx->a64 && !ctx->rv64) {
    for (uint32_t i = 0; i < n && !e->has_avx2; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, vid) {
        SsaValue *v = &s->values[vid];
        if (v->dead) continue;
        if (v->cls == SC_V256 ||
            (v->op == SO_VLOOP && (s->lists[ssa_val_list(s, v) + 18] >> 9 & 1)) ||
            (v->op == SO_SIMD && dyn_simd_bytes((DynType)ssa_aux(s, v)) == 32 &&
             ssa_aux2(s, v) != DYN_OP_NEG && ssa_aux2(s, v) != DYN_OP_BIT_NOT)) {
          e->has_avx2 = true;
          break;
        }
      }
    }
  }
  bare_stack_check(ctx,e->frame_bytes + 16);
  unsigned k = 0;
  e->row_count = e->epilogue_count = e->dwarf_loc_count = 0;
  e->canary_fail_count = 0;
  e->canary_fail_pc = SIZE_MAX;
  e->cold_start = SIZE_MAX;
  e->first_cold = n;
  e->cur_block = n ? order[0] : 0;
  e->frame_escapes = (!ctx->debug_mode && !ctx->dwarf && !ctx->trace_table &&
                      !ctx->win64 && !ctx->darwin && !ctx->a64 && !ctx->rv64 && !ctx->rv32 && !ctx->t32)
                         ? ssa_frame_escapes(s, order, n)
                         : true;
  if (ssa_cold_split_enabled(ctx) && s->f && s->f->profile_weight > 0 && n > 0) {
    if (!e->cold_block) e->cold_block = ssa_keep(s, (size_t)s->block_count);
    if (e->cold_block) {
      memset(e->cold_block, 0, (size_t)s->block_count);
      uint32_t fc = n;
      while (fc > 1 && s->blocks[order[fc - 1]].cold) --fc;
      e->first_cold = fc;
      for (uint32_t i = fc; i < n; ++i)
        if (ssa_landing(e, order[i]) == order[i]) e->cold_block[order[i]] = 1;
      for (uint32_t i = 0; i < n; ++i)
        e->cold_block[order[i]] = e->cold_block[ssa_landing(e, order[i])];
    }
  }
  e->last_pos = 0; e->last_line = 0;
  ssa_early_return(e, order);
  e->prologue_pc = ctx->text.n;
  if (ctx->rv64) {
    rv_i(ctx, 0x13, 2, 2, -16, 0);
    rv_memory(ctx, true, 8, 2, 0, 3, false); rv_memory(ctx, true, 1, 2, 8, 3, false);
    rv_move(ctx, 8, 2);
    rv_unix_stack_alloc(ctx, total);
    if (s->has_canary) canary_emit_prologue(ctx);
    for (unsigned r = 0; r < 32; ++r)
      if (a->used_callee >> r & 1)
        rvs_slot_access(ctx, true, r, (SsaMemory){8, -1, 1, (int32_t)(e->save_base - 8 * k++)});
  } else if (ctx->winarm64) {
    /* Windows unwind metadata describes the canonical page-probing prologue.
       Keep x19-x28 unallocated until their save locations can be described. */
    ctx->frame_bytes = (uint32_t)total;
    isa_enter(ctx);
  } else if (ctx->a64) {
    if (!e->omit_fp) {
      a64_word(ctx, 0xa9bf7bfdu); /* stp x29, x30, [sp, #-16]! */
      a64_word(ctx, 0x910003fdu); /* mov x29, sp */
      a64_unix_stack_alloc(ctx, total);
      if (s->has_canary) canary_emit_prologue(ctx);
      for (unsigned r = 0; r < 32; ++r)
        if (a->used_callee >> r & 1)
          a64s_slot_access(ctx, true, r, (SsaMemory){A64_FP, -1, 1, (int32_t)(e->save_base - 8 * k++)});
    }
  } else if (ctx->win64) {
    /* Callee-saved registers go to the caller's home area (RSI, RDI, RBX, R12)
       and frame save slots (R13-R15 if clobbered), in a fixed order the unwind
       codes describe (coff_unwind_info). */
    size_t start = ctx->text.n;
    if (ctx->unwind_frame_count >= ctx->symbol_capacity) { ctx->text.failed = true; return false; }
    uint32_t *uframe = ctx->unwind_frames[ctx->unwind_frame_count++];
    CODE(0x55, 0x48, 0x89, 0xe5);
    uint32_t mask = 0;
    for (unsigned h = 0; h < 4; ++h)
      if (a->used_callee >> win64_home[h] & 1) {
        mask |= 1u << h;
        x86_mem_op(ctx, -1, true, OP1(0x89), win64_home[h], (SsaMemory){X_RBP, -1, 1, 16 + 8 * (int32_t)h}, false);
      }
    if (total >= 4096) {
      byte(ctx, 0xb8); word(ctx, (uint32_t)total);
      if (!ctx->runtime_index[RUNTIME_CHKSTK]) ctx->runtime_index[RUNTIME_CHKSTK] = (unsigned)(ctx->runtime_base + ctx->runtime_count++);
      byte(ctx, 0xe8); be_relocate(ctx, ctx->runtime_index[RUNTIME_CHKSTK], R_X86_64_PLT32, -4); word(ctx, 0);
      CODE(0x48, 0x29, 0xc4);
    } else if (total > 0) { CODE(0x48, 0x81, 0xec); word(ctx, (uint32_t)total); }
    for (unsigned r = X_R13; r <= X_R15; ++r)
      if (a->used_callee >> r & 1) {
        mask |= 1u << (4u + (r - X_R13));
        x86_mem_op(ctx, -1, true, OP1(0x89), r, (SsaMemory){X_RBP, -1, 1, (int32_t)(e->save_base - 8 * k++)}, false);
      }
    uint32_t xmm_mask = 0;
    unsigned xk = 0;
    for (unsigned x = 6; x <= 15; ++x)
      if (a->used_callee >> (X_XMM0 + x) & 1) {
        xmm_mask |= 1u << (x - 6u);
        x86_mem_op(ctx, -1, false, OP2(0x0f, 0x29), x,
                   (SsaMemory){X_RSP, -1, 1, (int32_t)(e->xmm_save_base + 16u * xk++)}, false);
      }
    if (mask >> 4) {
      uint32_t extra_base_qwords = (uint32_t)((total - frame - 8) / 8);
      mask |= extra_base_qwords << 7;
    }
    if (ctx->text.n - start > 255) { ctx->text.failed = true; return false; }
    uframe[0] = (uint32_t)start; uframe[1] = (uint32_t)(ctx->text.n - start);
    uframe[2] = (uint32_t)total; uframe[3] = mask;
    uframe[4] = xmm_mask ? (xmm_mask | ((e->xmm_save_base / 16u) << 10)) : 0u;
  } else if (!e->omit_fp) {
    if (e->use_rsp) {
      x86_unix_stack_alloc(ctx, total + 8);
      if (s->has_canary) {
        CODE(0x64, 0x4c, 0x8b, 0x1c, 0x25, 0x28, 0x00, 0x00, 0x00); /* mov %fs:0x28, %r11 */
        x86_mem_op(ctx, -1, true, OP1(0x89), X_R11, ssa_frame_mem(e, -8), false);
        CODE(0x45, 0x31, 0xdb); /* xor %r11d, %r11d */
      }
    } else {
      CODE(0x55, 0x48, 0x89, 0xe5); /* push rbp; mov rbp, rsp */
      x86_unix_stack_alloc(ctx, total);
      if (s->has_canary) canary_emit_prologue(ctx);
    }
    for (unsigned r = 0; r < 16; ++r) {
      if (!(a->used_callee >> r & 1)) continue;
      x86_mem_op(ctx, -1, true, OP1(0x89), r, ssa_frame_mem(e, (int32_t)(e->save_base - 8 * k++)), false);
    }
  }
  /* Parameters leave the argument registers together. */
  SsaBlock *entry = &s->blocks[order[0]];
  SsaMove moves[600]; uint32_t count = 0;
  SSA_FOR_VAL(s, entry, pid) {
    SsaValue *v = &s->values[pid];
    if (v->op != SO_PARAM) continue;
    if (v->dead || (ssa_vreg(s, v) < 0 && ssa_vslot(s, v) < 0)) continue;
    if (count >= 600) { SSA_GIVE_UP(s); return false; }
    SsaMove m = {.src_kind = L_REG, .cls = v->cls};
    m.src = ssa_location_register(ctx, (int)ssa_aux(s, v));
    ssa_destination(e, &m, pid);
    moves[count++] = m;
  }
  ssa_parallel(e, moves, count);
  if (ctx->dwarf || ctx->trace_table) {
    /* The body begins: where a breakpoint on the function stops. */
    e->rows = ssa_grow(s, e->rows, &e->row_capacity, e->row_count + 1, sizeof(*e->rows));
    if (s->failed) return false;
    const char *path; unsigned line, column;
    dyn_location_get(ctx->debug_locations, ctx->debug_source, s->f->source_offset, &path, &line, &column);
    e->rows[e->row_count].pc = ctx->text.n; e->rows[e->row_count].path = path;
    e->rows[e->row_count].line = line; e->rows[e->row_count].column = column;
    e->rows[e->row_count].pos = 0; e->rows[e->row_count++].prologue_end = true;
  }
  SsaLocTracker loc_tracker = {0};
  ssa_loc_init(e, &loc_tracker, n);
  for (uint32_t i = 0; i < n && !ctx->text.failed && !s->failed; ++i) {
    if (i == e->first_cold && e->cold_start == SIZE_MAX) e->cold_start = ctx->text.n;
    uint32_t b = order[i];
    e->cur_block = b;
    SsaBlock *block = &s->blocks[b];
    /* A block that only forwards emits nothing: every jump to it lands on
       its target, and its address becomes the target's below. */
    if (i && ssa_landing(e, b) != b) continue;
    /* Values cached through a loop live in their register inside it; a value
       they evicted lives in its slot there and comes back at each exit. A
       value cached in several loops takes its register from the one that
       holds b, whichever order the caches come in. */
    for (uint32_t c = 0; c < a->cache_count; ++c) ssa_set_reg(s, a->caches[c].value, -1);
    for (uint32_t c = 0; c < a->cache_count; ++c) {
      uint8_t place = a->cache_member[(size_t)c * s->block_count + b];
      if (place == 1) ssa_set_reg(s, a->caches[c].value, a->caches[c].reg);
      if (a->caches[c].evicted != UINT32_MAX) {
        ssa_set_reg(s, a->caches[c].evicted, place == 1 ? -1 : a->caches[c].reg);
        ssa_set_slot(s, a->caches[c].evicted, place == 1 ? a->caches[c].evicted_slot : -1);
      }
    }
    /* Loop headers start on the boundary ssa_loop_alignment chose, so short
       loops do not straddle fetch lines; the padding is one multi-byte NOP
       run. Debug code is not tuned and its functions start anywhere: no
       padding, so a function's code does not depend on where it lands and
       emission workers can make it. The measuring pass reserves the most a
       32-byte header can need, so no branch it measured as short grows longer. */
    unsigned align = e->header_align ? e->header_align[b] : 0;
    if (align && !ctx->debug_mode) {
      if (ctx->a64) {
        unsigned pad = align > SSA_LOOP_HEADER_ALIGN && !e->measured_blocks ? (align - 4) : (unsigned)(-ctx->text.n & (align - 1));
        for (unsigned k = 0; k < pad; k += 4) a64_word(ctx, 0xd503201fu); /* nop */
      } else if (ctx->rv64) {
        unsigned pad = align > SSA_LOOP_HEADER_ALIGN && !e->measured_blocks ? (align - 4) : (unsigned)(-ctx->text.n & (align - 1));
        for (unsigned k = 0; k < pad; k += 4) word(ctx, 0x00000013u); /* nop */
      } else if (!ctx->rv32 && !ctx->t32) {
        unsigned pad = align > SSA_LOOP_HEADER_ALIGN && !e->measured_blocks ? align - 1 : (unsigned)(-ctx->text.n & (align - 1));
        ssa_pad_nops(ctx, pad);
      }
    }
    block->at = ctx->text.n;
    for (uint32_t c = 0; c < a->cache_count; ++c) {
      if (a->cache_member[(size_t)c * s->block_count + b] != 2) continue;
      /* A carried phi leaves the loop in its register. */
      if (a->caches[c].carried) {
        SsaValue *v = &s->values[a->caches[c].value];
        ssa_transfer(e, L_SLOT, (int32_t)(e->spill_base - 8 * (uint32_t)ssa_slot(s, a->caches[c].value)), L_REG, a->caches[c].reg, v->cls, X_R11);
      }
      if (a->caches[c].evicted == UINT32_MAX) continue;
      SsaValue *w = &s->values[a->caches[c].evicted];
      ssa_transfer(e, L_REG, a->caches[c].reg, L_SLOT, (int32_t)(e->spill_base - 8 * (uint32_t)a->caches[c].evicted_slot), w->cls, X_R11);
    }
    /* Control may arrive from anywhere: the first statement stores again. */
    e->last_pos = 0; e->last_line = 0; e->flags_cmp = -1;
    /* Splits end before anything past their last use is emitted. */
    for (uint32_t q = 0; q < split_actives;) {
      SsaSplit *split = &a->splits[split_active[q]];
      if (split->last < a->block_start[b]) { ssa_set_reg(s, split->value, -1); split_active[q] = split_active[--split_actives]; }
      else ++q;
    }
    uint32_t bind_cursor = 0, bind_end = 0;
    if (loc_tracker.active) {
      uint32_t bidx = loc_tracker.block_to_idx[b];
      if (bidx != UINT32_MAX) {
        memcpy(loc_tracker.cur_vals, &loc_tracker.block_in[(size_t)bidx * loc_tracker.nvars],
               loc_tracker.nvars * sizeof(int32_t));
      } else {
        for (uint32_t v = 0; v < loc_tracker.nvars; ++v) loc_tracker.cur_vals[v] = -1;
      }
      bind_cursor = loc_tracker.block_bind_first[b];
      bind_end = loc_tracker.block_bind_end[b];
      while (bind_cursor < bind_end && loc_tracker.binds[bind_cursor].target_k < 0) ++bind_cursor;
      ssa_loc_sync(e, &loc_tracker, ctx->text.n, a->block_start[b], UINT32_MAX);
    }
    int32_t tail_call_id = ssa_find_sibling_tail_call(e, block);
    bool did_tail_call = false;
    uint32_t val_k = 0;
    for (int32_t cur = block->first_val; cur >= 0; cur = s->val_links[cur].next, ++val_k) {
      uint32_t emitted = (uint32_t)cur;
      uint32_t position = a->live ? a->live[emitted].start : 0;
      for (uint32_t q = 0; q < split_actives;) {
        SsaSplit *split = &a->splits[split_active[q]];
        if (split->last < position) { ssa_set_reg(s, split->value, -1); split_active[q] = split_active[--split_actives]; }
        else ++q;
      }
      /* A split whose first position passed without emission (a value a
         call consumed) stays unloaded: its uses read the slot. */
      while (split_next < a->split_count && a->splits[split_next].first <= position) {
        SsaSplit *split = &a->splits[split_next++];
        SsaValue *v = &s->values[split->value];
        if (split->first != position || s->values[emitted].op == SO_PHI || split_actives == 64) continue;
        if (!split->defined) { ssa_split_transfer(e, true, split->reg, v); e->flags_cmp = -1; }
        ssa_set_reg(s, split->value, split->reg);
        split->stored = false;
        split_active[split_actives++] = (uint32_t)(split - a->splits);
      }
      if (cur == tail_call_id) {
        ssa_emit_sibling_tail_call(e, tail_call_id);
        for (uint32_t q = 0; q < split_actives; ++q) ssa_set_reg(s, a->splits[split_active[q]].value, -1);
        split_actives = 0;
        did_tail_call = true;
        break;
      }
      SsaValue *ev = &s->values[emitted];
      uint32_t pre_pos = position;
      bool is_call = ev->op == SO_CALL;
      if (loc_tracker.active) {
        e->call_save_end = e->call_insn_pc = ctx->text.n;
        ssa_loc_sync(e, &loc_tracker, ctx->text.n, pre_pos, UINT32_MAX);
      }
      if (ev->op != SO_SELECT && !ev->dead && !(ev->op == SO_CMP && ev->fused)) e->flags_cmp = -1;
      ssa_debug_position(e, ssa_value_pos(s, emitted));
      if (ctx->a64) a64s_emit_value(e, block, &cur);
      else if (ctx->rv64) rvs_emit_value(e, block, &cur);
      else ssa_emit_value(e, block, &cur);
      for (int32_t p = (int32_t)emitted; p != cur; p = s->val_links[p].next) ++val_k;
      if (loc_tracker.active) {
        if (is_call) {
          ssa_loc_sync(e, &loc_tracker, e->call_save_end, pre_pos, emitted);
          ssa_loc_sync(e, &loc_tracker, e->call_insn_pc, pre_pos + 1, emitted);
        }
        while (bind_cursor < bind_end && loc_tracker.binds[bind_cursor].target_k <= (int32_t)val_k) {
          const SsaResolvedBind *rb = &loc_tracker.binds[bind_cursor++];
          loc_tracker.cur_vals[2 * rb->tslot + rb->part] = rb->value;
        }
      }
      position = a->live ? a->live[cur].start : 0;
      /* A split definition (or a call's result) wrote its register; the
         slot keeps the value for the rest of the function. */
      (void)emitted;
      for (uint32_t q = 0; q < split_actives; ++q) {
        SsaSplit *split = &a->splits[split_active[q]];
        SsaValue *defined = &s->values[split->value];
        if (split->defined && !split->stored && a->live[split->value].start <= position && ssa_reg(s, split->value) == split->reg) {
          ssa_split_transfer(e, false, split->reg, defined);
          e->flags_cmp = -1;
          split->stored = true;
        }
      }
      for (uint32_t q = 0; q < split_actives;) {
        SsaSplit *split = &a->splits[split_active[q]];
        if (split->last <= position) { ssa_set_reg(s, split->value, -1); split_active[q] = split_active[--split_actives]; }
        else ++q;
      }
      if (loc_tracker.active)
        ssa_loc_sync(e, &loc_tracker, ctx->text.n, position + 1, UINT32_MAX);
    }
    if (did_tail_call) continue;
    /* A split whose last use is this terminator keeps its register through
       it; the next block's first value releases it. */
    /* Falling through reaches the next block emitted. */
    uint32_t next = UINT32_MAX;
    for (uint32_t j = i + 1; j < n && next == UINT32_MAX; ++j)
      if (ssa_landing(e, order[j]) == order[j]) next = order[j];
#define SSA_NEXT(tgt) (ssa_landing(e, (tgt)) == next && (!e->cold_block || e->cold_block[b] == e->cold_block[next]))
    if (block->kind == SB_PLAIN) {
      if (loc_tracker.active) ssa_loc_flush(e, &loc_tracker, ctx->text.n);
      ssa_phi_moves(e, b, block->succ[0]);
      for (uint32_t c = 0; c < a->cache_count; ++c) {
        if (a->caches[c].preheader != b) continue;
        SsaValue *v = &s->values[a->caches[c].value];
        if (a->caches[c].evicted != UINT32_MAX)
          ssa_transfer(e, L_SLOT, (int32_t)(e->spill_base - 8 * (uint32_t)a->caches[c].evicted_slot), L_REG,
                       a->caches[c].reg, v->cls, X_R11);
        int32_t csl = ssa_slot(s, a->caches[c].value);
        if (csl >= 0)
          ssa_transfer(e, L_REG, a->caches[c].reg, L_SLOT, (int32_t)(e->spill_base - 8 * (uint32_t)csl), v->cls, X_R11);
        else if (v->op == SO_SYMBOL)
          ssa_transfer(e, L_REG, a->caches[c].reg, L_SYM, (int64_t)a->caches[c].value, v->cls, X_R11);
        else
          ssa_transfer(e, L_REG, a->caches[c].reg, L_CONST, ssa_aux(s, v), v->cls, X_R11);
      }
      /* The back edge may pass through forwarding blocks that move nothing. */
      uint32_t head = ssa_landing(e, block->succ[0]);
      SsaBlock *target = &s->blocks[head];
      bool back = target->order < block->order;
      /* A header of phis alone moves nothing once this edge's phi moves are
         done, so the comparison block after it can be repeated instead. */
      if (back && target->kind == SB_PLAIN && target->succ[0] < s->block_count &&
          !ssa_cache_moves(e, head) && ssa_edge_moves_nothing(e, head, target->succ[0]) &&
          s->blocks[target->succ[0]].kind == SB_IF && s->blocks[target->succ[0]].preds.count == 1) {
        bool phis = true;
        for (int32_t id = target->first_val; phis && id >= 0; id = s->val_links[id].next)
          phis = s->values[id].op == SO_PHI;
        if (phis) target = &s->blocks[target->succ[0]];
      }
      /* A back edge to a header that only compares and branches repeats the
         comparison here, saving a jump per iteration (loop rotation). */
      bool rotate = !SSA_NEXT(block->succ[0]) && back && target->kind == SB_IF &&
                    s->values[target->control].fused && s->values[target->control].op == SO_CMP;
      for (int32_t id = target->first_val; rotate && id >= 0; id = s->val_links[id].next) {
        SsaValue *v = &s->values[id];
        /* Integer constants emit nothing; uses rematerialize them. */
        rotate = v->op == SO_PHI || id == target->control ||
                 (v->op == SO_CONST && !ssa_located(s, v)) || ssa_remat_sym(s, v);
      }
      /* A header that loads, computes or checks before comparing (such as
         `for values[i] < pivot` with its bounds check) is emitted again here
         instead of jumped to. After this edge's phi moves the registers hold
         exactly what the header starts with, and its own values are not live
         into it, so their registers are free. Calls and cache moves keep the
         jump; so do debug builds, where each statement has one address. */
      bool repeat = false;
      if (!rotate && !SSA_NEXT(block->succ[0]) && back && !ctx->debug_mode && target->kind == SB_IF &&
          s->values[target->control].fused && s->values[target->control].op == SO_CMP &&
          (uint32_t)(target - s->blocks) == head && !ssa_cache_moves(e, head)) {
        unsigned body = 0;
        repeat = true;
        for (int32_t id = target->first_val; repeat && id >= 0; id = s->val_links[id].next) {
          SsaValue *v = &s->values[id];
          if (v->op == SO_PHI || v->dead) continue;
          repeat = ++body <= 12 && v->op != SO_CALL && v->op != SO_RESULT && v->op != SO_PARAM && v->op != SO_VLOOP &&
                   v->op != SO_VECTOR && v->op != SO_SIMD && v->op != SO_SIMD_CMP && v->op != SO_PANIC && v->op != SO_TRAP;
        }
        for (uint32_t c = 0; repeat && c < a->cache_count; ++c)
          repeat = a->cache_member[(size_t)c * s->block_count + b] == a->cache_member[(size_t)c * s->block_count + head];
        if (repeat) {
          /* If the latch ended with a 64-bit integer store `mov val, disp(base)`
             and neither `base` nor `val` was clobbered by phi/cache moves, forward
             it directly to a matching leading load in the repeated header (avoids
             a store-to-load forwarding stall on every iteration, e.g. `state.at += 1`
             followed by `peek(state)`). */
          bool fwd_ok = true;
          int32_t fwd_base = -1, fwd_val = -1, fwd_base_reg = -1, fwd_val_reg = -1;
          int64_t fwd_off = 0, fwd_aux2 = 0;
          for (uint32_t c = 0; c < a->cache_count; ++c)
            if (a->caches[c].preheader == b) { fwd_ok = false; break; }
          if (fwd_ok && block->succ[0] != head && !ssa_edge_moves_nothing(e, b, block->succ[0])) fwd_ok = false;
          if (fwd_ok) {
            int32_t last_id = -1;
            for (int32_t id = block->last_val; id >= 0; id = s->val_links[id].prev) {
              SsaValue *lv = &s->values[id];
              if (lv->dead || lv->fused || lv->op == SO_PHI || lv->op == SO_COPY) continue;
              if (lv->op == SO_CONST && !ssa_located(s, lv)) continue;
              last_id = id;
              break;
            }
            if (last_id >= 0) {
              SsaValue *st = &s->values[last_id];
              if (st->op == SO_STORE && st->b < 0 && st->a >= 0 && st->c >= 0 &&
                  (ssa_aux2(s, st) & 0xff) == 64 && !(ssa_aux2(s, st) & 512)) {
                fwd_base = ssa_resolve(s, st->a);
                fwd_val = ssa_resolve(s, st->c);
                if (fwd_base >= 0 && fwd_val >= 0 &&
                    s->values[fwd_base].cls == SC_INT && ssa_reg(s, (uint32_t)fwd_base) >= 0 && ssa_slot(s, (uint32_t)fwd_base) < 0 &&
                    s->values[fwd_val].cls == SC_INT && ssa_reg(s, (uint32_t)fwd_val) >= 0 && ssa_slot(s, (uint32_t)fwd_val) < 0) {
                  fwd_base_reg = ssa_reg(s, (uint32_t)fwd_base);
                  fwd_val_reg = ssa_reg(s, (uint32_t)fwd_val);
                  fwd_off = ssa_aux(s, st);
                  fwd_aux2 = ssa_aux2(s, st);
                } else fwd_ok = false;
              } else fwd_ok = false;
            } else fwd_ok = false;
          }
          if (fwd_ok) {
            SsaBlock *pb = &s->blocks[block->succ[0]];
            SSA_FOR_VAL(s, pb, pid) {
              SsaValue *phi = &s->values[pid];
              if (phi->op != SO_PHI) break;
              int pr = ssa_reg(s, (uint32_t)pid);
              if (!phi->dead && (pr == fwd_base_reg || pr == fwd_val_reg)) { fwd_ok = false; break; }
            }
            for (uint32_t q = 0; fwd_ok && q < a->split_count; ++q) {
              SsaSplit *sp = &a->splits[q];
              if (sp->value == (uint32_t)fwd_base || sp->value == (uint32_t)fwd_val ||
                  sp->reg == fwd_base_reg || sp->reg == fwd_val_reg)
                fwd_ok = false;
            }
          }
          e->flags_cmp = -1;
          for (int32_t rcur = target->first_val; rcur >= 0; rcur = s->val_links[rcur].next) {
            uint32_t rvid = (uint32_t)rcur;
            SsaValue *rv = &s->values[rvid];
            if (rv->op == SO_PHI) continue;
            int rvr = ssa_reg(s, rvid);
            if (fwd_ok && !rv->dead && !rv->fused && rv->op == SO_LOAD && rv->cls == SC_INT &&
                rvr >= 0 && ssa_slot(s, rvid) < 0 && rv->b < 0 && (ssa_aux2(s, rv) & 0xff) == 64 && !(ssa_aux2(s, rv) & 512) &&
                ssa_resolve(s, rv->a) == fwd_base && ssa_aux(s, rv) == fwd_off &&
                (fwd_aux2 == ssa_aux2(s, rv) || ((fwd_aux2 ^ ssa_aux2(s, rv)) & ~(int64_t)256) == 0)) {
              e->flags_cmp = -1;
              if (rvr != fwd_val_reg)
                ssa_transfer(e, L_REG, rvr, L_REG, fwd_val_reg, SC_INT, X_R11);
              if (rvr == fwd_base_reg) fwd_ok = false;
              continue;
            }
            if (rv->op != SO_SELECT && !rv->dead && !(rv->op == SO_CMP && rv->fused)) e->flags_cmp = -1;
            if (ctx->a64) a64s_emit_value(e, target, &rcur);
            else if (ctx->rv64) rvs_emit_value(e, target, &rcur);
            else ssa_emit_value(e, target, &rcur);
            if (fwd_ok && !rv->dead) {
              bool keep = (rv->op == SO_CONST || rv->op == SO_LOAD || rv->op == SO_LEA) &&
                          rvr != fwd_base_reg && rvr != fwd_val_reg;
              if (!keep) fwd_ok = false;
            }
          }
        }
      }
      if (rotate || repeat) {
        SsaValue *c = &s->values[target->control];
        int cond = ctx->a64 ? a64s_compare(e, c->a, c->b, (Cond)c->cond, c->w32) : ctx->rv64 ? rvs_compare(e, c->a, c->b, (Cond)c->cond)
                   : ssa_compare_values(e, c->a, c->b, (Cond)c->cond, c->w32);
        if (SSA_NEXT(target->succ[1])) ssa_jump_to(e, cond, target->succ[0]);
        else if (SSA_NEXT(target->succ[0])) ssa_jump_to(e, cond ^ 1, target->succ[1]);
        else { ssa_jump_to(e, cond, target->succ[0]); ssa_jump_to(e, -1, target->succ[1]); }
      } else if (!SSA_NEXT(block->succ[0])) ssa_jump_to(e, -1, block->succ[0]);
    } else if (block->kind == SB_IF) {
      SsaValue *c = &s->values[block->control];
      int cond;
      /* A fallthrough from one fused integer comparison can test the same
         operands under a different condition without comparing again. Only
         a sole predecessor and an empty emitted body preserve that proof. */
      bool same_flags = false;
      bool prior_w32 = false;
      if (c->fused && c->op == SO_CMP && !ctx->a64 && !ctx->rv64 && i && ctx->text.n == block->at &&
          block->preds.count == 1 && block->preds.items[0] == order[i - 1]) {
        SsaBlock *prior = &s->blocks[order[i - 1]];
        if (prior->kind == SB_IF && prior->control >= 0) {
          SsaValue *p = &s->values[prior->control];
          same_flags = p->fused && p->op == SO_CMP && p->a == c->a && p->b == c->b && (p->w32 == c->w32 || (!p->w32 && c->w32));
          prior_w32 = p->w32;
        }
      }
      if (same_flags) {
        int32_t imm;
        cond = c->cond;
        if (ssa_cmp_imm(s, c->a, prior_w32, &imm) && !ssa_cmp_imm(s, c->b, prior_w32, &imm)) cond = ssa_swap((Cond)cond);
      } else if (c->fused && c->op == SO_FCMP) cond = ssa_float_branch(e, c);
      else if (c->fused && c->op == SO_EXT && ssa_aux(s, c) == 1) {
        x86_reg_op(ctx, -1, false, OP1(0xf6), 0, ssa_get(e, c->a, X_R11), true);
        byte(ctx, 1);
        cond = CC_NE;
      } else if (c->fused && c->op == SO_AND) {
        int32_t x = -1, imm = 0;
        if (ssa_imm32(s, c->b, &imm) && imm >= 0) x = c->a;
        else if (ssa_imm32(s, c->a, &imm) && imm >= 0) x = c->b;
        if (x >= 0) {
          if (imm == 1 && s->values[x].op == SO_SHR && s->values[x].fused) {
            cond = ssa_emit_bt(e, &s->values[x], CC_NE);
          } else {
            x86_reg_op(ctx, -1, false, OP1(0xf7), 0, ssa_get(e, x, X_R11), false);
            word(ctx, (uint32_t)imm);
            cond = CC_NE;
          }
        } else {
          unsigned ra = ssa_get(e, c->a, X_R10);
          unsigned rb = ssa_get(e, c->b, X_R11);
          x86_reg_op(ctx, -1, !c->w32, OP1(0x85), rb, ra, false);
          cond = CC_NE;
        }
      } else if (c->fused) cond = ctx->a64 ? a64s_compare(e, c->a, c->b, (Cond)c->cond, c->w32) : ctx->rv64 ? rvs_compare(e, c->a, c->b, (Cond)c->cond)
                           : ssa_compare_values(e, c->a, c->b, (Cond)c->cond, c->w32);
      else if (ctx->rv64) { e->rv_a = rvs_get(e, block->control, R_S1); e->rv_b = 0; cond = CC_NE; }
      else if (ctx->a64) {
        a64_word(ctx, 0xf100001fu | a64s_get(e, block->control, A_S1) << 5);
        cond = CC_NE;
      } else {
        unsigned r = ssa_get(e, block->control, X_R11);
        x86_reg_op(ctx, -1, true, OP1(0x85), r, r, false);
        cond = CC_NE;
      }
      if (SSA_NEXT(block->succ[1])) ssa_jump_to(e, cond, block->succ[0]);
      else if (SSA_NEXT(block->succ[0])) ssa_jump_to(e, cond ^ 1, block->succ[1]);
      else { ssa_jump_to(e, cond, block->succ[0]); ssa_jump_to(e, -1, block->succ[1]); }
      if (loc_tracker.active) ssa_loc_flush(e, &loc_tracker, ctx->text.n);
    } else if (block->kind == SB_SWITCH) {
      /* index = control - minimum; out of range goes to the default target. */
      uint32_t entries = s->lists[block->table + 1], fallback = s->lists[block->table + 2];
      int64_t minimum = ssa_aux(s, &s->values[block->control2]);
      size_t at;
      if (ctx->rv64) {
        rv_move(ctx, R_S1, rvs_get(e, block->control, R_S1));
        rvs_add_immediate(ctx, R_S1, R_S1, -minimum);
        rv_imm(ctx, R_S2, entries);
        e->rv_a = R_S1; e->rv_b = R_S2;
        ssa_jump_to(e, CC_AE, fallback);
        at = ctx->text.n;
        word(ctx, R_S2 << 7 | 0x17);                     /* auipc x31, table */
        rv_i(ctx, 0x13, R_S2, R_S2, 0, 0);               /* addi x31, x31, table */
        rv_i(ctx, 0x13, R_S1, R_S1, 2, 1);               /* slli x30, x30, 2 */
        rv_r(ctx, 0x33, R_S1, R_S2, R_S1, 0, 0);
        rv_memory(ctx, false, R_S1, R_S1, 0, 2, false);  /* lw */
        rv_r(ctx, 0x33, R_S1, R_S2, R_S1, 0, 0);
        rv_i(ctx, 0x67, 0, R_S1, 0, 0);                  /* jr x30 */
      } else if (ctx->a64) {
        a64s_mov(ctx, A_S1, a64s_get(e, block->control, A_S1));
        a64s_add_immediate(ctx, A_S1, A_S1, -minimum);
        a64_word(ctx, 0xf100001fu | (entries - 1) << 10 | A_S1 << 5);
        ssa_jump_to(e, CC_A, fallback);
        at = ctx->text.n;
        a64_word(ctx, 0x10000000u | A_S2);              /* adr x17, table */
        a64_word(ctx, 0xb8a07800u | A_S1 << 16 | A_S2 << 5 | A_S1); /* ldrsw x16, [x17, x16, lsl #2] */
        a64_word(ctx, 0x8b000000u | A_S1 << 16 | A_S2 << 5 | A_S1); /* add x16, x17, x16 */
        a64_word(ctx, 0xd61f0000u | A_S1 << 5);         /* br x16 */
      } else {
        x86_mov(ctx, X_R11, ssa_get(e, block->control, X_R11));
        if (minimum == (int32_t)minimum) { if (minimum) { x86_reg_op(ctx, -1, true, OP1(0x81), 5, X_R11, false); word(ctx, (uint32_t)minimum); } }
        else { x86_move_immediate(ctx, X_R10, (uint64_t)minimum); x86_reg_op(ctx, -1, true, OP1(0x29), X_R10, X_R11, false); }
        x86_reg_op(ctx, -1, true, OP1(0x81), 7, X_R11, false); word(ctx, entries - 1);
        ssa_jump_to(e, CC_A, fallback);
        /* The table lives in read-only data, so disassemblers never decode it;
           entries are offsets from the address after the second lea. */
        CODE(0x4c, 0x8d, 0x15); at = ctx->relocation_count;
        be_relocate(ctx, 1, R_X86_64_PC32, -4); word(ctx, 0);   /* lea r10, [rip + table] */
        CODE(0x4f, 0x63, 0x1c, 0x9a);                    /* movsxd r11, [r10 + r11*4] */
        CODE(0x4c, 0x8d, 0x15, 0x00, 0x00, 0x00, 0x00);  /* lea r10, [rip] */
        CODE(0x4d, 0x01, 0xd3, 0x41, 0xff, 0xe3);        /* add r11, r10; jmp r11 */
        e->anchor = ctx->text.n - 6;
      }
      e->tables = ssa_grow(s, e->tables, &e->table_capacity, e->table_count + 1, sizeof(*e->tables));
      if (!s->failed) { e->tables[e->table_count].at = at; e->tables[e->table_count].anchor = e->anchor; e->tables[e->table_count++].block = b; }
      if (loc_tracker.active) ssa_loc_flush(e, &loc_tracker, ctx->text.n);
    } else if (block->kind == SB_RETURN) {
      size_t term_start = ctx->text.n;
      SsaMove results[4]; uint32_t parts = 0;
      unsigned integers = 0, floats = 0;
      int32_t values[4] = {block->control, block->control2, block->control3, block->control4};
      /* On x86-64 System V, float parts past XMM1 go to the x87 stack:
         through the x87 slot, loaded last part first so st(0) holds the
         third float. AArch64 returns up to four floats in registers (HFAs). */
      unsigned x87 = 0; uint8_t x87_cls[2] = {0, 0};
      bool x87_results = !ctx->a64 && !ctx->rv64 && !ctx->win64;
      for (unsigned p = 0; p < 4; ++p) {
        if (values[p] < 0) continue;
        SsaMove m = ssa_source(e, values[p]);
        if (x87_results && ssa_float_class(m.cls) && floats >= 2) {
          m.dst_kind = L_SLOT; m.dst = (int32_t)s->x87_offset + 8 * (int32_t)x87;
          x87_cls[x87++] = m.cls; ++floats;
          ssa_parallel(e, &m, 1);
          continue;
        }
        m.dst_kind = L_REG;
        m.dst = ssa_float_class(m.cls) ? ssa_result_register(ctx, X_XMM0 + floats++) : ssa_result_register(ctx, integers++);
        results[parts++] = m;
      }
      ssa_parallel(e, results, parts);
      while (x87) {
        --x87;
        /* fld dword/qword [rbp + disp32] */
        byte(ctx, x87_cls[x87] == SC_F32 ? 0xd9 : 0xdd); byte(ctx, 0x85);
        word(ctx, (uint32_t)((int32_t)s->x87_offset + 8 * (int32_t)x87));
      }
      if (loc_tracker.active) {
        size_t ep_start = ctx->text.n;
        size_t flush_pc = ep_start == term_start ? ep_start + (ctx->a64 || ctx->rv64 ? 4 : 1) : ep_start;
        ssa_loc_flush(e, &loc_tracker, flush_pc);
      }
      ssa_epilogue(e);
    } else if (loc_tracker.active) {
      ssa_loc_flush(e, &loc_tracker, ctx->text.n);
    }
  }
  if (loc_tracker.active) ssa_rewind(s, loc_tracker.mark);
  if (e->cold_start == SIZE_MAX && ssa_cold_split_enabled(ctx)) e->cold_start = ctx->text.n;
  /* Share failure paths only when both kind and original callee match. */
  for (uint32_t i = 0; i < e->stub_use_count; ++i) {
    unsigned kind = e->stub_uses[i].kind, origin = e->stub_uses[i].origin;
    /* Debug messages name the statement, so its checks share a path. */
    uint32_t pos = ctx->debug_mode ? e->stub_uses[i].pos : 0;
    size_t target = SIZE_MAX;
    /* A path that reports values serves its own check only. */
    for (uint32_t j = 0; j < i && !e->stub_uses[i].values; ++j) {
      if (e->stub_uses[j].kind == kind && e->stub_uses[j].origin == origin && !e->stub_uses[j].values &&
          (ctx->debug_mode ? e->stub_uses[j].pos : 0) == pos) {
        target = e->stub_uses[j].target; break;
      }
    }
    if (target == SIZE_MAX) {
      target = ctx->text.n;
      /* The out-of-line path belongs to its statement's line, for the
         debugger and stack traces. */
      if (pos) { e->last_pos = 0; ssa_debug_position(e, pos); }
      size_t length, at = ssa_check_name(e, origin, pos, &length);
      /* A function without a frame makes one here, so the call finds the
         stack aligned and the frame chain whole. */
      if (e->omit_fp && ctx->a64) { a64_word(ctx, 0xa9bf7bfdu); a64_word(ctx, 0x910003fdu); } /* stp x29, x30, [sp, #-16]!; mov x29, sp */
      else if (e->omit_fp) CODE(0x55, 0x48, 0x89, 0xe5); /* push rbp; mov rbp, rsp */
      if (e->stub_uses[i].values) ssa_report_values(e, e->stub_uses[i].index, e->stub_uses[i].limit);
      isa_string_arguments(ctx, at, (size_t)kind << 24 | (e->stub_uses[i].values ? 0x800000u : 0) | length);
      be_runtime_call(ctx, RUNTIME_CHECK_FAILED);
      isa_trap(ctx);
    }
    e->stub_uses[i].target = target;
    isa_patch(ctx, e->stub_uses[i].at, target);
  }
  if (e->canary_fail_count) {
    size_t fail_pc = ctx->text.n;
    e->canary_fail_pc = fail_pc;
    be_runtime_call(ctx, RUNTIME_STACK_CHK_FAIL);
    isa_trap(ctx);
    for (uint32_t i = 0; i < e->canary_fail_count; ++i)
      isa_patch(ctx, e->canary_fails[i], fail_pc);
  }
  for (uint32_t i = 1; i < n; ++i) {
    uint32_t landing = ssa_landing(e, order[i]);
    if (landing != order[i]) s->blocks[order[i]].at = s->blocks[landing].at;
  }
  /* Jump tables: 32-bit offsets of each target from the table start. */
  for (uint32_t i = 0; i < e->table_count && !s->failed; ++i) {
    if (!ctx->a64 && !ctx->rv64) {
      /* x86-64: entries in read-only data, relative to the anchor. */
      SsaBlock *block = &s->blocks[e->tables[i].block];
      uint32_t entries = s->lists[block->table + 1];
      char *bytes = ssa_temp(s, (size_t)entries * 4 + 1);
      if (!bytes) { ssa_out_of_memory(s); break; }
      for (uint32_t k = 0; k < entries; ++k) {
        int32_t delta = (int32_t)((int64_t)s->blocks[s->lists[block->table + 3 + k]].at - (int64_t)e->tables[i].anchor);
        for (unsigned j = 0; j < 4; ++j) bytes[4 * k + j] = (char)(delta >> (8 * j));
      }
      size_t table = rodata_words(ctx, bytes, (size_t)entries * 4);
      e->tables[i].rodata = ctx->shard ? 0 : table;
      e->tables[i].piece = ctx->shard ? ctx->shard->piece_count - 1u : 0u;
      ctx->relocations[e->tables[i].at].r_addend = (int64_t)table - 4;
      continue;
    }
    while (ctx->text.n & 3) byte(ctx, ctx->a64 || ctx->rv64 ? 0 : 0xcc);
    size_t table = ctx->text.n, at = e->tables[i].at;
    SsaBlock *block = &s->blocks[e->tables[i].block];
    uint32_t entries = s->lists[block->table + 1];
    for (uint32_t k = 0; k < entries; ++k) word(ctx, (uint32_t)(s->blocks[s->lists[block->table + 3 + k]].at - table));
    if (ctx->rv64) {
      int64_t delta = (int64_t)table - (int64_t)at;
      uint32_t high = (uint32_t)((delta + 2048) >> 12), low = (uint32_t)delta & 4095;
      patch_word(ctx, at, high << 12 | R_S2 << 7 | 0x17);
      patch_word(ctx, at + 4, low << 20 | R_S2 << 15 | R_S2 << 7 | 0x13);
    } else if (ctx->a64) {
      uint32_t delta = (uint32_t)(table - at);
      patch_word(ctx, at, 0x10000000u | (delta & 3) << 29 | (delta >> 2 & 0x7ffff) << 5 | A_S2);
    } else patch_word(ctx, at, (uint32_t)(table - (at + 4)));
  }
  for (uint32_t i = 0; i < e->jump_count; ++i) {
    size_t at = e->jumps[i].at, target = s->blocks[e->jumps[i].block].at;
    if (target == SIZE_MAX) { ctx->text.failed = true; continue; }
    if (e->jumps[i].short_branch && ctx->rv64) { rvs_patch_near(ctx, at, target); continue; }
    if (e->jumps[i].short_branch && ctx->a64) {
      int64_t delta = ((int64_t)target - (int64_t)at) / 4;
      if (delta >= (1 << 18) || delta < -(1 << 18)) { ctx->text.failed = true; continue; }
      patch_word(ctx, at, (uint32_t)ctx->text.data[at] | (uint32_t)ctx->text.data[at + 1] << 8 |
                          (uint32_t)ctx->text.data[at + 2] << 16 | (uint32_t)ctx->text.data[at + 3] << 24 |
                          ((uint32_t)delta & 0x7ffff) << 5);
      continue;
    }
    if (e->jumps[i].short_branch) {
      int64_t delta = (int64_t)target - (int64_t)(at + 1);
      if (delta < -128 || delta > 127) { ctx->text.failed = true; continue; }
      ctx->text.data[at] = (unsigned char)(int8_t)delta;
      continue;
    }
    isa_patch(ctx, at, target);
  }
  for (uint32_t q = 0; q < a->split_count; ++q) ssa_set_reg(s, a->splits[q].value, -1);
  /* Cached values are spilled outside their loops; the next emission pass
     sets their registers again block by block. */
  for (uint32_t c = 0; c < a->cache_count; ++c) {
    ssa_set_reg(s, a->caches[c].value, -1);
    if (a->caches[c].evicted != UINT32_MAX) {
      ssa_set_reg(s, a->caches[c].evicted, a->caches[c].reg);
      ssa_set_slot(s, a->caches[c].evicted, -1);
    }
  }
  return !ctx->text.failed && !ctx->rodata.failed && !ctx->relocation_failed && !s->failed;
}
#undef SSA_NEXT

/* Paired-register, frame-slot lowering; never enters the native allocator. */

