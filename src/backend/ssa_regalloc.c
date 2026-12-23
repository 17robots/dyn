#include "ssa_internal.h"

/* ---- Register allocation ---- */

/* Hardware registers 0-15 are RAX..R15, 16-31 XMM0..XMM15. R10, R11, XMM14
   and XMM15 stay free for the emitter; RSP and RBP hold the frame. */
const unsigned char ssa_gp_order[12] = {X_RAX, X_RCX, X_RDX, X_RSI, X_RDI, X_R8, X_R9,
                                             X_RBX, X_R12, X_R13, X_R14, X_R15};
const unsigned char ssa_gp_order_rbp[13] = {X_RAX, X_RCX, X_RDX, X_RSI, X_RDI, X_R8, X_R9,
                                                 X_RBX, X_RBP, X_R12, X_R13, X_R14, X_R15};
const unsigned char ssa_arguments[6] = {X_RDI, X_RSI, X_RDX, X_RCX, X_R8, X_R9};
/* AArch64: x14-x17 are emitter scratch, x18 is the platform register, x29 and
   x30 hold the frame; v29-v31 are floating scratch, and v8-v15 (callee
   saved) are not allocated. */
const unsigned char a64_gp_order[24] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
                                             19, 20, 21, 22, 23, 24, 25, 26, 27, 28};
const unsigned char a64_fp_order[21] = {0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28};
/* Microsoft x64: four callee-saved GP registers fit the caller's home area,
   where the prologue saves them; XMM3-XMM5 are emitter scratch, XMM0-XMM2 are
   caller-saved, and XMM6-XMM15 are callee-saved in 16-byte-aligned frame slots
   described by UWOP_SAVE_XMM128 unwind codes. */
const unsigned char win64_gp_order[9] = {X_RAX, X_RCX, X_RDX, X_R8, X_R9, X_RSI, X_RDI, X_RBX, X_R12};
const unsigned char win64_fp_order[13] = {0, 1, 2, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
const unsigned char win64_home[4] = {X_RSI, X_RDI, X_RBX, X_R12};
/* RISC-V: a0-a7 and s1-s11 are allocated; t0-t6 are emitter scratch and s0
   is the frame pointer. Floating: ft0-ft7, fa0-fa7 and ft8; ft9-ft11 are scratch. */
const unsigned char rv_gp_order[19] = {10, 11, 12, 13, 14, 15, 16, 17, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
const unsigned char rv_fp_order[17] = {0, 1, 2, 3, 4, 5, 6, 7, 10, 11, 12, 13, 14, 15, 16, 17, 28};
/* Register an argument location names on this target. */
int ssa_location_register(const BackendContext *ctx, int location) {
  if (location == SSA_RESULT_POINTER) return 8;
  if (location == SSA_TARGET) return ctx->a64 ? 9 : ctx->rv64 ? 28 : X_RAX;
  if (ctx->win64) { static const unsigned char order[] = {X_RCX, X_RDX, X_R8, X_R9}; return location >= 8 ? X_XMM0 + location - 8 : order[location & 3]; }
  if (ctx->rv64) return location >= 16 ? X_XMM0 + 10 + location - 16 : location >= 8 ? X_XMM0 + 10 + location - 8 : 10 + location;
  if (location >= 8) return X_XMM0 + location - 8;
  return ctx->a64 ? location : ssa_arguments[location];
}
uint64_t ssa_caller_saved(const BackendContext *ctx) {
  return ctx->a64 ? A64_CALLER_SAVED : ctx->rv64 ? RV_CALLER_SAVED : ctx->win64 ? WIN64_CALLER_SAVED : SSA_CALLER_SAVED;
}
/* A register clobber at position. A saveable one is an unprotected call:
   a value may keep a clobbered register across it when the call saves and
   restores that register around itself, at cost per crossing. */
/* A value the call at `call` saves before itself and restores after. */

/* Hardware register of result part aux: 0 and 1 the integer result
   registers, X_XMM0 + n floating result register n. */
int ssa_result_register(const BackendContext *ctx, int64_t aux) {
  if (ctx->rv64) return aux >= X_XMM0 ? (int)aux + 10 : 10 + (int)aux;
  if (aux >= X_XMM0 || ctx->a64) return (int)aux;
  return aux == 0 ? X_RAX : aux == 1 ? X_RDX : X_RCX;
}
/* Whether a value occupies a register or slot (constants and frame
   addresses are rematerialized at each use). */
bool ssa_located(const Ssa *s, const SsaValue *v) {
  bool constant = v->op == SO_CONST && v->cls == SC_INT && !v->retain_constant;
  return !v->dead && v->cls != SC_NONE && !constant && !ssa_remat_sym(s, v) && v->op != SO_FRAME && !v->fused;
}
static const uint8_t ssa_may_clobber_op[SO_COUNT] = {
    [SO_ASM] = 1, [SO_VLOOP] = 1, [SO_SVECTOR] = 1, [SO_CALL] = 1, [SO_PANIC] = 1,
    [SO_DIV] = 1, [SO_REM] = 1, [SO_MULH] = 1, [SO_MULO] = 1, [SO_SHL] = 1,
    [SO_SHR] = 1, [SO_SAR] = 1, [SO_COPYMEM] = 1, [SO_ZEROMEM] = 1, [SO_FILLMEM] = 1,
    [SO_SUM] = 1, [SO_AXPY] = 1, [SO_BYTE_COUNT] = 1, [SO_COPYN] = 1,
    [SO_SIMD] = 1, [SO_SIMD_CMP] = 1, [SO_VOP] = 1,
};
static uint64_t ssa_clobbers(Ssa *s, const SsaValue *v) {
  if (v->op == SO_ASM) return s->asm_blocks[v->aux].clobbers;
  if (s->ctx->a64 && (v->op == SO_VLOOP || v->op == SO_SVECTOR)) return A64_CALLER_SAVED;
  if ((s->ctx->a64 || s->ctx->rv64) && v->op != SO_CALL && v->op != SO_PANIC) return 0;
  switch (v->op) {
  case SO_VLOOP: return SSA_CALLER_SAVED;
  case SO_CALL: case SO_PANIC:
    return s->ctx->a64 ? A64_CALLER_SAVED : s->ctx->rv64 ? RV_CALLER_SAVED : s->ctx->win64 ? WIN64_CALLER_SAVED : SSA_CALLER_SAVED;
  case SO_DIV: case SO_REM: case SO_MULH: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RDX;
  case SO_MULO: return v->aux2 ? 0 : UINT64_C(1) << X_RAX | UINT64_C(1) << X_RDX;
  case SO_SHL: case SO_SHR: case SO_SAR: {
    uint64_t c;
    return ssa_is_const(s, v->b, &c) || s->ctx->bmi2 ? 0 : UINT64_C(1) << X_RCX;
  }
  case SO_COPYMEM:
    if (v->aux <= 64 || (v->aux <= 1024 && v->aux2 && !s->ctx->no_float && !s->ctx->a64 && !s->ctx->rv64))
      return UINT64_C(1) << X_RCX;
    return UINT64_C(1) << X_RCX | UINT64_C(1) << X_RSI | UINT64_C(1) << X_RDI;
  /* rep stosb (ssa_zero_memory): over 4096 bytes, or over 256 with
     --no-float, which has no 16-byte store loop. */
  case SO_ZEROMEM:
    return v->aux > 4096 || (v->aux > 256 && s->ctx->no_float) ? (UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDI) : 0;
  case SO_FILLMEM: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDI;
  case SO_SUM:
  case SO_AXPY:
  case SO_BYTE_COUNT: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDX |
                            UINT64_C(1) << X_R10 | UINT64_C(1) << X_R11;
  case SO_SVECTOR: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDX |
                          UINT64_C(1) << X_R8 | UINT64_C(1) << X_R9 | UINT64_C(1) << X_R10 | UINT64_C(1) << X_R11;
  case SO_COPYN: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RSI | UINT64_C(1) << X_RDI |
                        UINT64_C(1) << X_R11;
  case SO_SIMD: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDX;
  case SO_SIMD_CMP: return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RDX;
  case SO_VOP: return v->aux2 == DYN_OP_NEG && dyn_simd_is_float((DynType)v->aux) ? (UINT64_C(1) << X_RAX) : 0;
  default: return 0;
  }
}
static inline uint64_t ssa_clobbers_fast(Ssa *s, const SsaValue *v) {
  return ssa_may_clobber_op[v->op] ? ssa_clobbers(s, v) : 0;
}
/* Loop depth from the control flow, as LLVM's LoopInfo has it: the number of
   natural loops, each a header with back edges, that contain the block. A
   one-shot loop, such as the frame of an inlined call, never branches back
   and adds nothing. */
void ssa_loop_depths(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  uint32_t *seen = ssa_temp_zero(s, (size_t)(s->block_count + 1) * (sizeof(uint32_t)));
  if (!work || !seen) { return; }
  for (uint32_t i = 0; i < n; ++i) s->blocks[order[i]].loop_depth = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t header = order[i];
    SsaBlock *h = &s->blocks[header];
    uint32_t top = 0, mark = i + 1;
    for (uint32_t p = 0; p < h->preds.count; ++p) {
      uint32_t pred = h->preds.items[p];
      if (s->blocks[pred].order >= h->order && seen[pred] != mark) { seen[pred] = mark; work[top++] = pred; }
    }
    if (!top) continue;
    seen[header] = mark;
    ++h->loop_depth;
    while (top) {
      uint32_t x = work[--top];
      ++s->blocks[x].loop_depth;
      for (uint32_t p = 0; p < s->blocks[x].preds.count; ++p) {
        uint32_t pred = s->blocks[x].preds.items[p];
        if (seen[pred] != mark && s->blocks[pred].reachable) { seen[pred] = mark; work[top++] = pred; }
      }
    }
  }
  
}
/* Static block frequency in the way LLVM estimates it without a profile: a
   block every path from which ends in a failure exit is cold. The entry
   block never is. */
void ssa_mark_cold(Ssa *s, const uint32_t *order, uint32_t n) {
  for (uint32_t i = 0; i < n; ++i) s->blocks[order[i]].cold = false;
  /* With a profile, so is a block that never ran in training, and every
     block it dominates: order is a reverse postorder, so a block's
     dominator comes before it. */
  for (uint32_t i = 1; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    uint32_t idom = block->idom;
    block->cold = block->profile_cold || (idom < s->block_count && idom != order[0] && s->blocks[idom].cold);
  }
  for (bool changed = true; changed;) {
    changed = false;
    if (s->dom_valid) {
      for (uint32_t i = 1; i < n; ++i) {
        SsaBlock *block = &s->blocks[order[i]];
        if (block->cold) continue;
        uint32_t idom = block->idom;
        if (idom < s->block_count && idom != order[0] && s->blocks[idom].cold) {
          block->cold = true;
          changed = true;
        }
      }
    }
    for (uint32_t i = n; i-- > 1;) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->cold) continue;
      bool now = block->kind == SB_EXIT;
      uint32_t count = ssa_successors(s, block);
      if (!now && count && block->kind != SB_RETURN) {
        now = true;
        for (uint32_t j = 0; j < count && now; ++j) {
          uint32_t succ = ssa_successor(s, block, j);
          now = succ != UINT32_MAX && s->blocks[succ].cold;
        }
      }
      if (now) { block->cold = true; changed = true; }
    }
  }
}
/* Relative execution cost of a block: 8x per loop level, 1 when cold. */
static uint64_t ssa_block_cost(const SsaBlock *b) {
  if (b->cold) return 1;
  return UINT64_C(16) << (3 * (b->loop_depth < 5 ? b->loop_depth : 5));
}
/* value holds reg inside its loop. evicted, when not UINT32_MAX, held reg
   through the loop without a use there: it goes to evicted_slot at the
   preheader and comes back at each exit. carried marks a phi of the loop's
   header: its back edges write reg alone, so each exit stores reg to the
   phi's slot. cache_member rows hold 1 for a loop block and 2 for an exit. */
/* Whether id is used in block at or after position. */
static bool ssa_used_from(SsaAlloc *a, uint32_t block, uint32_t position, uint32_t id) {
  Ssa *s = a->s;
  SsaBlock *b = &s->blocks[block];
  if (b->control == (int32_t)id || b->control2 == (int32_t)id || b->control3 == (int32_t)id || b->control4 == (int32_t)id)
    return true;
  for (uint32_t k = 0; k < b->values.count; ++k) {
    uint32_t user = b->values.items[k];
    SsaValue *u = &s->values[user];
    if (u->dead || (!u->fused && a->live[user].start < position)) continue;
    uint32_t n = ssa_operands(s, user, ssa_slots, SSA_MAX_OPERANDS);
    for (uint32_t j = 0; j < n; ++j)
      if (*ssa_slots[j] == (int32_t)id) return true;
  }
  return false;
}
static inline bool ssa_clobber_reg_hit(const SsaAlloc *a, uint32_t i, unsigned reg, uint32_t id) {
  if (a->clobbers[i].mask >> reg & 1) return true;
  /* Win64 ABI preserves only the low 128 bits of XMM6-XMM15 across calls;
     the upper 128 bits of YMM6-YMM15 are volatile and cleared by vzeroupper. */
  if (a->s->ctx->win64 && reg >= X_XMM0 + 6 && reg <= X_XMM0 + 15 &&
      id != UINT32_MAX && a->s->values[id].cls == SC_V256) {
    uint8_t op = a->s->values[a->clobbers[i].value].op;
    if (op == SO_CALL || op == SO_PANIC) return true;
  }
  return false;
}
/* Whether clobber i takes reg from value id. */
static bool ssa_dead_over(SsaAlloc *a, uint32_t w, uint32_t from, uint32_t to);
static bool ssa_clobber_hits(SsaAlloc *a, uint32_t i, unsigned reg, uint32_t id) {
  if (!ssa_clobber_reg_hit(a, i, reg, id)) return false;
  SsaBlock *b = &a->s->blocks[a->clobbers[i].block];
  if (b->kind == SB_EXIT && id != UINT32_MAX &&
      !ssa_used_from(a, a->clobbers[i].block, a->clobbers[i].position, id))
    return false;
  if (id != UINT32_MAX && a->block_start && a->block_end && a->n <= 2048) {
    uint8_t op = a->s->values[a->clobbers[i].value].op;
    if ((op == SO_CALL || op == SO_PANIC) &&
        ssa_dead_over(a, id, a->clobbers[i].position, a->clobbers[i].position))
      return false;
  }
  return true;
}
static uint32_t ssa_first_clobber(SsaAlloc *a, uint32_t start) {
  uint32_t low = 0, high = a->clobber_count;
  while (low < high) { uint32_t mid = (low + high) / 2; if (a->clobbers[mid].position <= start) low = mid + 1; else high = mid; }
  return low;
}
/* Cost of keeping reg across (start, end) by saving it around each call
   that clobbers it, or UINT64_MAX when another clobber takes it. */
static uint64_t ssa_save_cost(SsaAlloc *a, unsigned reg, uint32_t start, uint32_t end, uint32_t id) {
  uint64_t cost = 0;
  for (uint32_t i = ssa_first_clobber(a, start); i < a->clobber_count && a->clobbers[i].position < end; ++i) {
    if (!ssa_clobber_hits(a, i, reg, id)) continue;
    if (!a->clobbers[i].saveable) return UINT64_MAX;
    cost += 2 * a->clobbers[i].cost;
  }
  return cost;
}
static bool ssa_clobbered(SsaAlloc *a, unsigned reg, uint32_t start, uint32_t end, uint32_t id) {
  /* Any clobber of reg strictly inside (start, end)? Clobbers are sorted.
     A clobber in a failure exit block, which never continues, only matters
     when the value is still used there. Without this, a cold cleanup call
     on a check's failure path keeps hot loop values out of caller-saved
     registers. */
  uint32_t low = 0, high = a->clobber_count;
  while (low < high) { uint32_t mid = (low + high) / 2; if (a->clobbers[mid].position <= start) low = mid + 1; else high = mid; }
  for (uint32_t i = low; i < a->clobber_count && a->clobbers[i].position < end; ++i) {
    if (!ssa_clobber_reg_hit(a, i, reg, id)) continue;
    SsaBlock *b = &a->s->blocks[a->clobbers[i].block];
    if ((b->kind == SB_EXIT || b->kind == SB_RETURN) && id != UINT32_MAX &&
        !ssa_used_from(a, a->clobbers[i].block, a->clobbers[i].position, id)) continue;
    if (id != UINT32_MAX && a->block_start && a->block_end && a->n <= 2048) {
      uint8_t op = a->s->values[a->clobbers[i].value].op;
      if ((op == SO_CALL || op == SO_PANIC) &&
          ssa_dead_over(a, id, a->clobbers[i].position, a->clobbers[i].position))
        continue;
    }
    return true;
  }
  return false;
}
/* Live intervals: each value's definition through its last use, widened to
   the end of every block it is live out of. */
bool ssa_intervals(SsaAlloc *a) {
  Ssa *s = a->s;
  uint32_t position = 0;
  a->block_start = ssa_keep(s, s->block_count * sizeof(uint32_t));
  a->block_end = ssa_keep(s, s->block_count * sizeof(uint32_t));
  a->live = ssa_keep(s, (s->value_count ? s->value_count : 1) * sizeof(SsaLive));
  uint32_t *stamp = ssa_temp_zero(s, (size_t)(s->block_count) * (sizeof(uint32_t)));
  uint32_t *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  if (!a->block_start || !a->block_end || !a->live || !stamp || !work) { return false; }
  for (uint32_t vi = 0; vi < s->value_count; ++vi) a->live[vi] = (SsaLive){0, 0, -1};
  uint32_t clobber_capacity = 0;
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    a->block_start[b] = position;
    position += 2;
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t vid = block->values.items[k];
      SsaValue *v = &s->values[vid];
      if (v->op == SO_PHI) { a->live[vid].start = a->live[vid].end = a->block_start[b]; continue; }
      a->live[vid].start = a->live[vid].end = position;
      uint64_t mask = ssa_clobbers_fast(s, v);
      if (mask) {
        a->clobbers = ssa_grow(s, a->clobbers, &clobber_capacity, a->clobber_count + 1, sizeof(SsaClobber));
        if (s->failed) { return false; }
        uint64_t cost = ssa_block_cost(block);
        a->clobbers[a->clobber_count++] = (SsaClobber){position, mask, b, vid, cost,
                                                       v->op == SO_CALL && !v->cond};
      }
      position += 2;
    }
    a->block_end[b] = position;
    position += 2;
  }
  /* Each use extends the interval of its operand. */
  typedef struct { uint32_t value, block; } SsaLiveIn;
  SsaLiveIn *live = NULL; uint32_t live_count = 0, live_capacity = 0;
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    for (uint32_t k = 0; k <= block->values.count; ++k) {
      int32_t operands[SSA_MAX_OPERANDS]; uint32_t count = 0, at;
      int32_t phi = -1;
      if (k < block->values.count) {
        uint32_t id = block->values.items[k];
        const SsaValue *v = &s->values[id];
        uint8_t vop = v->op;
        if (vop == SO_PHI || vop == SO_ASM) {
          if (v->count > SSA_MAX_OPERANDS) { SSA_GIVE_UP(s); return false; }
          const uint32_t *list = &s->lists[v->list];
          for (uint32_t j = 0; j < v->count; ++j) operands[j] = (int32_t)list[j];
          count = v->count;
        } else if (vop == SO_CALL) {
          if (v->count > SSA_MAX_OPERANDS) { SSA_GIVE_UP(s); return false; }
          const uint32_t *list = &s->lists[v->list];
          for (uint32_t j = 0; j < v->count; ++j) operands[j] = (int32_t)list[3 * j];
          count = v->count;
        } else if (vop != SO_CONST && vop != SO_PARAM && vop != SO_FRAME && vop != SO_SYMBOL && vop != SO_THREAD_PTR) {
          if (v->a >= 0) operands[count++] = v->a;
          if (v->b >= 0) operands[count++] = v->b;
          if (v->c >= 0) operands[count++] = v->c;
        }
        at = a->live[id].start;
        if (vop == SO_PHI) phi = (int32_t)id;
        if (v->fused) at = a->block_end[b];
      } else {
        if (block->kind == SB_IF || block->kind == SB_RETURN || block->kind == SB_SWITCH) {
          if (block->control >= 0) operands[count++] = block->control;
          if (block->control2 >= 0) operands[count++] = block->control2;
          if (block->control3 >= 0) operands[count++] = block->control3;
          if (block->control4 >= 0) operands[count++] = block->control4;
        }
        at = a->block_end[b];
      }
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = operands[j];
        if (op < 0) continue;
        /* Where the use happens: phi operands at the end of their predecessor. */
        uint32_t use_block = phi >= 0 ? block->preds.items[j] : b;
        uint32_t use_at = phi >= 0 ? a->block_end[use_block] : at;
        SsaLive *lv = &a->live[op];
        if (use_at > lv->end) lv->end = use_at;
        if (lv->start >= a->block_start[use_block] && lv->start < a->block_end[use_block]) continue;
        /* Live into use_block: walked below, grouped by value. */
        if (live_count == live_capacity) {
          uint32_t capacity = live_capacity ? 2 * live_capacity : 256;
          live = ssa_grow_temp(s, live, &live_capacity, capacity, sizeof(*live));
          if (s->failed) return false;
        }
        live[live_count++] = (SsaLiveIn){(uint32_t)op, use_block};
      }
    }
  }
  /* Walk predecessors back to each definition. Interval ends only grow, so
     the order is free: grouping a value's uses lets one stamp per value skip
     every block an earlier walk for the same value already covered. */
  uint32_t *first = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(uint32_t)));
  SsaLiveIn *sorted = ssa_temp(s, (live_count ? live_count : 1) * sizeof(*sorted));
  if (!first || !sorted) { ssa_out_of_memory(s); return false; }
  for (uint32_t i = 0; i < live_count; ++i) ++first[live[i].value + 1];
  for (uint32_t v = 0; v < s->value_count; ++v) first[v + 1] += first[v];
  for (uint32_t i = 0; i < live_count; ++i) sorted[first[live[i].value]++] = live[i];
  for (uint32_t i = 0; i < live_count; ++i) {
    uint32_t ov = sorted[i].value;
    SsaValue *o = &s->values[ov];
    uint32_t visit = ov + 1, use_block = sorted[i].block, top = 0;
    if (stamp[use_block] == visit) continue;
    stamp[use_block] = visit; work[top++] = use_block;
    while (top) {
      uint32_t x = work[--top];
      if (x == o->block) continue;
      SsaBlock *xb = &s->blocks[x];
      for (uint32_t p = 0; p < xb->preds.count; ++p) {
        uint32_t pred = xb->preds.items[p];
        if (a->block_end[pred] > a->live[ov].end) a->live[ov].end = a->block_end[pred];
        if (stamp[pred] != visit) { stamp[pred] = visit; work[top++] = pred; }
      }
    }
  }
  
  return true;
}
static bool ssa_two_address(const SsaValue *v) {
  switch (v->op) {
  case SO_ADD: case SO_SUB: case SO_ADDO: case SO_SUBO: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR: case SO_SHL: case SO_SHR:
  case SO_SAR: case SO_NEG: case SO_NOT: case SO_BSWAP: case SO_EXT: case SO_LEA: case SO_VOP: return !v->dead;
  default: return false;
  }
}
/* Register preferences that remove moves: phis and their operands share a
   register, two-address results reuse their first operand's, and values
   headed to or from fixed registers prefer them. */
/* The register an #asm operand would best take now that the function is
   simplified: a parameter's arrival register for an input, the result
   register for an output the function returns; -1 for none. */
static int asm_preference(SsaAlloc *a, const struct SsaAsm *info, const SsaValue *v, uint32_t hole, int32_t output) {
  Ssa *s = a->s;
  if (info->input[hole] >= 0) {
    int32_t at = (int32_t)s->lists[v->list + (uint32_t)info->input[hole]];
    for (unsigned depth = 0; depth < 8 && at >= 0; ++depth) {
      const SsaValue *x = &s->values[at];
      if (x->op == SO_PARAM) return ssa_location_register(s->ctx, (int)x->aux);
      if (x->op == SO_COPY || (x->op == SO_EXT && x->a >= 0 && a->live[x->a].end == a->live[at].start)) { at = x->a; continue; }
      if (x->op == SO_PHI && x->count) {
        int32_t first = (int32_t)s->lists[x->list];
        bool same = true;
        for (uint32_t p = 1; p < x->count; ++p) same = same && (int32_t)s->lists[x->list + p] == first;
        if (same) { at = first; continue; }
      }
      break;
    }
  }
  if (output >= 0) {
    for (uint32_t i = 0; i < a->n; ++i) {
      const SsaBlock *block = &s->blocks[a->order[i]];
      if (block->kind != SB_RETURN || block->control < 0) continue;
      int32_t at = block->control;
      for (unsigned depth = 0; depth < 4 && at >= 0 && at != output; ++depth) {
        const SsaValue *x = &s->values[at];
        at = x->op == SO_EXT || x->op == SO_COPY ? x->a : -1;
      }
      if (at == output) return ssa_result_register(s->ctx, 0);
    }
  }
  return -1;
}
/* Chooses each #asm block's operand registers again, now that copies and
   trivial phis are gone: a value stays in the register it is in where it
   can, so free register choice costs no moves. Holes keep distinct
   registers (or the register they share), so the text means the same. */
static void ssa_asm_assign(SsaAlloc *a) {
  Ssa *s = a->s;
  if (!s->asm_count) return;
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      SsaValue *v = &s->values[block->values.items[k]];
      if (v->dead || v->op != SO_ASM) continue;
      struct SsaAsm *info = &s->asm_blocks[v->aux];
      const DynIrExpr *x = &s->ir->expressions[info->expression];
      uint32_t holes = x->item_count;
      uint8_t pool[32];
      size_t pool_count = asm_pool(s->ctx, pool);
      uint64_t taken = info->taken;
      int16_t chosen[32];
      /* The outputs follow their SO_ASM; each belongs to the hole group
         whose register it was written in. */
      int32_t output[32];
      for (uint32_t h = 0; h < holes; ++h) chosen[h] = -1, output[h] = -1;
      for (uint32_t j = k + 1; j < block->values.count; ++j) {
        uint32_t id = block->values.items[j];
        if (s->values[id].op != SO_ASM_OUT || s->values[id].a != (int32_t)block->values.items[k]) break;
        for (uint32_t h = 0; h < holes; ++h)
          if (info->leader[h] >= 0 && info->values[h].reg == s->values[id].aux) output[info->leader[h]] = (int32_t)id;
      }
      for (uint32_t h = 0; h < holes; ++h) {
        if (info->leader[h] != (int8_t)h) continue;
        int pref = asm_preference(a, info, v, h, output[h]);
        for (uint32_t j = h + 1; j < holes && pref < 0; ++j)
          if (info->leader[j] == (int8_t)h) pref = asm_preference(a, info, v, j, output[h]);
        bool allowed = false;
        for (size_t p = 0; p < pool_count; ++p) allowed = allowed || pool[p] == pref;
        if (pref >= 0 && allowed && !(taken >> pref & 1)) {
          chosen[h] = (int16_t)pref;
          taken |= UINT64_C(1) << pref;
        }
      }
      size_t next = 0;
      for (uint32_t h = 0; h < holes; ++h) {
        if (info->leader[h] != (int8_t)h || chosen[h] >= 0) continue;
        while (next < pool_count && (taken >> pool[next] & 1)) ++next;
        if (next == pool_count) return; /* cannot happen: the builder found as many */
        chosen[h] = pool[next];
        taken |= UINT64_C(1) << pool[next];
      }
      uint64_t clobbers = info->written;
      for (uint32_t h = 0; h < holes; ++h) {
        if (info->values[h].as != ASM_OPERAND_REG) continue;
        if (info->leader[h] >= 0) {
          int16_t reg = chosen[info->leader[h]];
          info->values[h].reg = reg;
          if (info->input[h] >= 0) info->input_reg[info->input[h]] = (uint8_t)reg;
        }
        clobbers |= UINT64_C(1) << info->values[h].reg;
      }
      for (uint32_t h = 0; h < holes; ++h)
        if (output[h] >= 0) s->values[output[h]].aux = chosen[h];
      if (info->call) clobbers |= ssa_caller_saved(s->ctx);
      info->clobbers = clobbers;
      /* ssa_intervals recorded the builder's registers; the allocator must
         see the ones chosen here, or a value may live in a register this
         block now writes (a parameter's arrival register, say). */
      for (uint32_t c = 0; c < a->clobber_count; ++c)
        if (a->clobbers[c].value == block->values.items[k]) a->clobbers[c].mask = clobbers;
    }
  }
}
void ssa_hints(SsaAlloc *a) {
  Ssa *s = a->s;
  SsaLive *live = a->live;
  ssa_asm_assign(a);
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      switch (v->op) {
      case SO_PHI:
        for (uint32_t p = 0; p < v->count; ++p) {
          int32_t op = (int32_t)s->lists[v->list + p];
          SsaValue *o = &s->values[op];
          if (o->op == SO_CONST || o->op == SO_FRAME || ssa_remat_sym(s, o)) continue;
          if (live[op].start < live[id].start) {
            if (live[id].hint == -1 || (o->op == SO_PHI && s->values[live[id].hint].op != SO_PHI)) live[id].hint = op;
          } else if (live[op].hint == -1) live[op].hint = (int32_t)id;
        }
        break;
      case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR: case SO_SHL: case SO_SHR:
      case SO_SAR: case SO_NEG: case SO_NOT: case SO_BSWAP: case SO_EXT: case SO_ADDO: case SO_SUBO: case SO_FADD: case SO_FSUB:
      case SO_FMUL: case SO_FDIV: case SO_FNEG: case SO_MATH: case SO_LEA: case SO_VPAIR: case SO_VPACK: case SO_VOP:
        if (live[id].hint == -1 && v->a >= 0 && s->values[v->a].op != SO_CONST && s->values[v->a].op != SO_FRAME &&
            !ssa_remat_sym(s, &s->values[v->a]) &&
            live[v->a].end == live[id].start)
          live[id].hint = v->a;
        break;
      case SO_PARAM:
        live[id].hint = -2 - ssa_location_register(s->ctx, (int)v->aux);
        break;
      case SO_RESULT: if (v->aux < X_X87) live[id].hint = -2 - ssa_result_register(s->ctx, v->aux); break;
      case SO_ASM:
        for (uint32_t p = 0; p < v->count; ++p) {
          int32_t op = (int32_t)s->lists[v->list + p];
          SsaValue *o = &s->values[op];
          if (live[op].hint != -1 || live[op].end != live[id].start || o->op == SO_CONST || o->op == SO_FRAME || ssa_remat_sym(s, o)) continue;
          live[op].hint = -2 - (int32_t)s->asm_blocks[v->aux].input_reg[p];
        }
        break;
      case SO_ASM_OUT: live[id].hint = -2 - (int32_t)v->aux; break;
      case SO_DIV: live[id].hint = -2 - X_RAX; break;
      case SO_MULH: live[id].hint = -2 - X_RDX; break;
      case SO_REM: live[id].hint = -2 - X_RDX; break;
      case SO_CALL:
        for (uint32_t p = 0; p < v->count; ++p) {
          int32_t op = (int32_t)s->lists[v->list + 3 * p], location = (int32_t)s->lists[v->list + 3 * p + 1];
          if (live[op].hint != -1 || live[op].end != live[id].start || location >= SSA_STACK) continue;
          live[op].hint = -2 - ssa_location_register(s->ctx, location);
        }
        break;
      default: break;
      }
    }
    if (block->kind == SB_RETURN && block->control >= 0) {
      SsaValue *r = &s->values[block->control];
      if (live[block->control].hint == -1)
        live[block->control].hint = -2 - ssa_result_register(s->ctx, r->cls == SC_F64 || r->cls == SC_F32 ? X_XMM0 : 0);
    }
  }
  /* A phi's next value is often a short two-address chain, such as
     `at = (at + 1) & mask`: (at + 1) dies into the AND that the phi takes
     along its back edge. The whole chain prefers the phi's register, so the
     phi's hole may begin at the chain's first value (ssa_phi_chain). */
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *p = &s->values[id];
      if (p->op != SO_PHI || p->dead) continue;
      for (uint32_t j = 0; j < p->count; ++j) {
        int32_t at = (int32_t)s->lists[p->list + j];
        for (unsigned depth = 0; depth < 4 && at >= 0; ++depth) {
          SsaValue *v = &s->values[at];
          if (live[at].hint != (int32_t)id || !ssa_two_address(v) || v->a < 0 || v->a == (int32_t)id) break;
          SsaValue *x = &s->values[v->a];
          if (live[v->a].hint != -1 || !ssa_two_address(x) || live[v->a].end != live[at].start || x->block != v->block) break;
          live[v->a].hint = (int32_t)id;
          at = v->a;
        }
      }
      /* Conditional update inside a loop: `p = phi(init, q)` where `q = phi(p, upd)`.
         Hint `upd` to `p` so both `upd` and `q` can coalesce into `p`'s register. */
      for (uint32_t j = 0; j < p->count; ++j) {
        uint32_t qid = s->lists[p->list + j];
        SsaValue *q = &s->values[qid];
        if (q->op != SO_PHI || q->dead || live[qid].hint != (int32_t)id) continue;
        for (uint32_t m = 0; m < q->count; ++m) {
          uint32_t op = s->lists[q->list + m];
          if (op == id) continue;
          SsaValue *ov = &s->values[op];
          if (live[op].hint == -1 && !ov->dead && ov->op != SO_PHI && ov->op != SO_CONST &&
              ov->op != SO_FRAME && !ssa_remat_sym(s, ov))
            live[op].hint = (int32_t)id;
        }
      }
    }
  }
}
/* Whether the allocator may assign a register on this target. */
static bool ssa_allocatable(const BackendContext *ctx, unsigned reg) {
  const unsigned char *list; unsigned count, id = reg;
  if (reg >= X_XMM0) {
    id = reg - X_XMM0;
    if (ctx->a64) { list = a64_fp_order; count = sizeof(a64_fp_order); }
    else if (ctx->rv64) { list = rv_fp_order; count = sizeof(rv_fp_order); }
    else if (ctx->win64) { list = win64_fp_order; count = sizeof(win64_fp_order); }
    else return id < 13u;
  } else if (ctx->a64) { list = a64_gp_order; count = ctx->winarm64 ? 14 : sizeof(a64_gp_order); }
  else if (ctx->win64) { list = win64_gp_order; count = sizeof(win64_gp_order); }
  else if (ctx->rv64) { list = rv_gp_order; count = sizeof(rv_gp_order); }
  else { list = ssa_gp_order; count = sizeof(ssa_gp_order); }
  for (unsigned i = 0; i < count; ++i) if (list[i] == id) return true;
  return false;
}
static inline bool ssa_allocatable_s(const Ssa *s, unsigned reg) {
  return (reg == X_RBP && s->use_rsp) || ssa_allocatable(s->ctx, reg);
}
static inline uint64_t ssa_callee_mask(const Ssa *s) {
  if (s->ctx->a64) return A64_CALLEE_SAVED;
  if (s->ctx->rv64) return RV_CALLEE_SAVED;
  if (s->ctx->win64) return WIN64_CALLEE_SAVED;
  return UINT64_C(1) << X_RBX | UINT64_C(1) << X_R12 | UINT64_C(1) << X_R13 |
         UINT64_C(1) << X_R14 | UINT64_C(1) << X_R15 | (s->use_rsp ? UINT64_C(1) << X_RBP : 0);
}
bool ssa_can_use_rsp(const Ssa *s, const uint32_t *order, uint32_t n) {
  const BackendContext *ctx = s->ctx;
  if (ctx->a64 || ctx->rv64 || ctx->rv32 || ctx->t32 || ctx->win64 || ctx->darwin ||
      ctx->debug_mode || ctx->dwarf || ctx->trace_table || ctx->bare_stack_limit ||
      ctx->bare_stack_checks || ctx->runtime_support || s->x87_offset || s->asm_count ||
      (s->f && s->f->variadic) || !ssa_pass_on("use_rsp"))
    return false;
  for (uint32_t i = 0; i < n; ++i) {
    const SsaBlock *b = &s->blocks[order[i]];
    for (uint32_t k = 0; k < b->values.count; ++k) {
      const SsaValue *v = &s->values[b->values.items[k]];
      if (v->dead) continue;
      if (v->op == SO_VLOOP || v->op == SO_SUM || v->op == SO_AXPY ||
          v->op == SO_SVECTOR || v->op == SO_VECTOR)
        return false;
    }
  }
  return true;
}
/* qsort has no context argument in C11; emission is single-threaded per context. */
static _Thread_local SsaLive *ssa_sort_live;
static int ssa_sort_start(const void *x, const void *y) {
  const SsaLive *l = ssa_sort_live;
  uint32_t a = *(const uint32_t *)x, b = *(const uint32_t *)y;
  if (l[a].start != l[b].start) return l[a].start < l[b].start ? -1 : 1;
  return a < b ? -1 : a > b;
}
static int ssa_save_order(const void *x, const void *y) {
  const SsaSave *a = x, *b = y;
  if (a->call != b->call) return a->call < b->call ? -1 : 1;
  return a->value < b->value ? -1 : a->value > b->value;
}
/* Whether value v, the operand phi p takes along a loop's back edge, may
   share p's register although p's interval covers v's. A single interval
   cannot show the hole after v where p is dead, as LLVM's segmented live
   ranges do: from v to the back edge nothing reads p and nothing leaves the
   loop or jumps back into it before v, so the register holds v there and p
   again everywhere else, the phi move becomes nothing. */
static bool ssa_dead_over(SsaAlloc *a, uint32_t w, uint32_t from, uint32_t to);
static bool ssa_phi_hole(SsaAlloc *a, uint32_t phi, uint32_t id, const bool *saved) {
  Ssa *s = a->s;
  SsaValue *p = &s->values[phi], *v = &s->values[id];
  if (p->op != SO_PHI || p->block == v->block) return false;
  if (v->op == SO_PHI) {
    /* A merge phi (e.g. `if cond { count += 1 }`) may share an outer loop phi's
       register only when EVERY incoming operand is already in `p->reg` (so
       ssa_phi_moves emits zero moves in predecessors). */
    for (uint32_t m = 0; m < v->count; ++m) {
      uint32_t op = s->lists[v->list + m];
      if (op == phi) continue;
      if (s->values[op].reg != p->reg || (saved && saved[op])) return false;
    }
  }
  SsaBlock *header = &s->blocks[p->block];
  /* id is the back-edge operand, a two-address chain into it, or feeds a merge
     phi that is the back-edge operand (e.g. `if cond { x += 1 }`). */
  uint32_t operand = id;
  bool reached = false;
  for (unsigned depth = 0; depth < 4; ++depth) {
    for (uint32_t j = 0; j < p->count; ++j)
      if (s->lists[p->list + j] == operand) { reached = true; break; }
    if (reached) break;
    SsaBlock *block = &s->blocks[s->values[operand].block];
    uint32_t next = UINT32_MAX;
    for (uint32_t k = 0; k < block->values.count && next == UINT32_MAX; ++k) {
      uint32_t uk = block->values.items[k];
      SsaValue *u = &s->values[uk];
      if (ssa_two_address(u) && u->a == (int32_t)operand && a->live[uk].hint == (int32_t)phi && a->live[uk].start == a->live[operand].end)
        next = uk;
    }
    if (next == UINT32_MAX) {
      /* Check if `operand` feeds a merge SO_PHI `q` that is a back-edge operand of `phi`. */
      for (uint32_t j = 0; j < p->count && next == UINT32_MAX; ++j) {
        uint32_t qid = s->lists[p->list + j];
        SsaValue *q = &s->values[qid];
        if (q->op != SO_PHI || q->dead || a->live[qid].hint != (int32_t)phi) continue;
        for (uint32_t m = 0; m < q->count; ++m)
          if (s->lists[q->list + m] == operand) { next = qid; break; }
      }
    }
    if (next == UINT32_MAX) return false;
    operand = next;
  }
  if (!reached) {
    for (uint32_t j = 0; j < p->count; ++j)
      if (s->lists[p->list + j] == operand) { reached = true; break; }
    if (!reached) return false;
  }
  uint32_t latch = UINT32_MAX;
  for (uint32_t j = 0; j < p->count; ++j)
    if (s->lists[p->list + j] == operand) {
      if (latch != UINT32_MAX) return false;
      latch = header->preds.items[j];
    }
  if (latch == UINT32_MAX || a->block_end[latch] < a->live[id].start) return false;
  uint32_t from = a->live[id].start, to = a->block_end[latch];
  if (to - from > 4096) return false;
  bool need_dead_check = a->live[id].end > to;
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    bool inside = a->block_end[b] > from && a->block_start[b] <= to;
    if (inside) {
      if (block->kind != SB_PLAIN && block->kind != SB_IF) return false;
      for (uint32_t j = 0; j < ssa_successors(s, block); ++j) {
        uint32_t next = ssa_successor(s, block, j);
        if (next != p->block && !(a->block_start[next] > from && a->block_start[next] <= to))
          need_dead_check = true;
      }
    }
    /* No read of p inside the hole. */
    for (uint32_t k = 0; k <= block->values.count; ++k) {
      int32_t operands[SSA_MAX_OPERANDS]; uint32_t count = 0; bool is_phi = false; uint32_t at = a->block_end[b];
      if (k < block->values.count) {
        uint32_t user = block->values.items[k];
        SsaValue *u = &s->values[user];
        if (u->dead) continue;
        uint32_t c = ssa_operands(s, user, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t j = 0; j < c; ++j) operands[count++] = *ssa_slots[j];
        is_phi = u->op == SO_PHI;
        at = u->fused ? a->block_end[b] : a->live[user].start;
        if ((u->op == SO_CALL || u->op == SO_PANIC) && u->cond) at = a->live[user].start + 1;
      } else {
        if (block->control >= 0) operands[count++] = block->control;
        if (block->control2 >= 0) operands[count++] = block->control2;
        if (block->control3 >= 0) operands[count++] = block->control3;
        if (block->control4 >= 0) operands[count++] = block->control4;
      }
      for (uint32_t j = 0; j < count; ++j) {
        if (operands[j] != (int32_t)phi) continue;
        uint32_t use = is_phi ? a->block_end[block->preds.items[j]] : at;
        if (use > from && use <= to) return false;
      }
    }
  }
  if (need_dead_check) {
    uint32_t check_to = a->live[id].end > to ? a->live[id].end : to;
    if (!ssa_dead_over(a, phi, from, check_to)) return false;
  }
  /* No call or other clobber in the hole: a save of p there would restore
     over v. */
  for (uint32_t c = ssa_first_clobber(a, from); c < a->clobber_count && a->clobbers[c].position <= to; ++c)
    if (ssa_clobber_hits(a, c, (unsigned)p->reg, phi)) return false;
  return true;
}
/* Whether w holds nothing anyone reads over positions [from, to]: no use of
   w lies in that range or later in the blocks it covers, and no path from
   those blocks reaches a use of w without first passing w's definition (SSA
   values are defined once, so a path through it sees a new value). A
   single interval cannot show such a hole; LLVM's segmented live ranges
   can. Bounded: large functions answer no. */
/* Build per-value use lists once per allocation for ssa_dead_over. */
static bool ssa_dead_index(SsaAlloc *a) {
  Ssa *s = a->s;
  a->dead_indexed = true;
  uint32_t vc = s->value_count, bc = s->block_count;
  uint32_t *off = ssa_keep_zero(s, (size_t)(vc + 1) * sizeof(uint32_t));
  uint32_t *used = ssa_keep_zero(s, (size_t)(bc + 1) * sizeof(uint32_t));
  uint32_t *seen = ssa_keep_zero(s, (size_t)(bc + 1) * sizeof(uint32_t));
  uint32_t *work = ssa_keep(s, (size_t)(bc + 1) * sizeof(uint32_t));
  if (!off || !used || !seen || !work) return false;
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *u = &s->values[id];
      if (u->dead) continue;
      uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = *ssa_slots[j];
        if (op >= 0) ++off[op + 1];
      }
    }
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned j = 0; j < 4; ++j) if (controls[j] >= 0) ++off[controls[j] + 1];
  }
  for (uint32_t v = 0; v < vc; ++v) off[v + 1] += off[v];
  uint32_t total = off[vc];
  SsaDeadUse *uses = ssa_keep(s, (size_t)(total ? total : 1) * sizeof(SsaDeadUse));
  SsaMark cur_mark = ssa_mark(s);
  uint32_t *cur = ssa_temp(s, (size_t)(vc + 1) * sizeof(uint32_t));
  if (!uses || !cur) { ssa_rewind(s, cur_mark); return false; }
  memcpy(cur, off, (size_t)(vc + 1) * sizeof(uint32_t));
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *u = &s->values[id];
      if (u->dead) continue;
      uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      bool phi = u->op == SO_PHI;
      uint32_t at = u->fused ? a->block_end[b] : a->live[id].start;
      if ((u->op == SO_CALL || u->op == SO_PANIC) && u->cond) at = a->live[id].start + 1;
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = *ssa_slots[j];
        if (op < 0) continue;
        uint32_t user = phi ? block->preds.items[j] : b;
        uint32_t position = phi ? a->block_end[user] : at;
        uses[cur[op]++] = (SsaDeadUse){user, position};
      }
    }
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    uint32_t bend = a->block_end[b];
    for (unsigned j = 0; j < 4; ++j)
      if (controls[j] >= 0) uses[cur[controls[j]]++] = (SsaDeadUse){b, bend};
  }
  ssa_rewind(s, cur_mark);
  a->dead_use_off = off;
  a->dead_uses = uses;
  a->dead_used = used;
  a->dead_seen = seen;
  a->dead_work = work;
  a->dead_stamp = 0;
  return true;
}
static bool ssa_dead_over(SsaAlloc *a, uint32_t w, uint32_t from, uint32_t to) {
  Ssa *s = a->s;
  if (s->block_count > 4096) return false;
  if (!a->dead_indexed) ssa_dead_index(a);
  if (!a->dead_use_off) return false;
  uint32_t home = s->values[w].block;
  uint32_t stamp = ++a->dead_stamp;
  if (!stamp) {
    memset(a->dead_used, 0, (size_t)(s->block_count + 1) * sizeof(uint32_t));
    memset(a->dead_seen, 0, (size_t)(s->block_count + 1) * sizeof(uint32_t));
    stamp = a->dead_stamp = 1;
  }
  uint32_t *used = a->dead_used, *seen = a->dead_seen, *work = a->dead_work;
  const SsaDeadUse *uses = a->dead_uses;
  for (uint32_t k = a->dead_use_off[w], kend = a->dead_use_off[w + 1]; k < kend; ++k) {
    uint32_t user = uses[k].block, position = uses[k].pos;
    /* The value itself may read w at its start, before it writes. */
    if (position > from && position <= to) return false;
    used[user] = stamp;
    /* A use after the range, in a block the range covers, still reads w. */
    if (position > to && a->block_start[user] <= to) return false;
  }
  uint32_t lo = 0, hi = a->n;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (a->block_end[a->order[mid]] < from) lo = mid + 1; else hi = mid;
  }
  uint32_t top = 0;
  for (uint32_t i = lo; i < a->n; ++i) {
    uint32_t b = a->order[i];
    if (a->block_start[b] > to) break;
    for (uint32_t j = 0; j < ssa_successors(s, &s->blocks[b]); ++j) {
      uint32_t next = ssa_successor(s, &s->blocks[b], j);
      if (seen[next] != stamp) { seen[next] = stamp; work[top++] = next; }
    }
  }
  while (top) {
    uint32_t b = work[--top];
    if (b == home) continue; /* w is defined again before any read */
    if (used[b] == stamp) return false;
    for (uint32_t j = 0; j < ssa_successors(s, &s->blocks[b]); ++j) {
      uint32_t next = ssa_successor(s, &s->blocks[b], j);
      if (seen[next] != stamp) { seen[next] = stamp; work[top++] = next; }
    }
  }
  return true;
}
typedef struct {
  uint32_t lo, hi, index;
  uint8_t kind; /* 0 = spilled value, 1 = call-save entry */
} SsaSpillItem;
static int ssa_spill_item_order(const void *x, const void *y) {
  const SsaSpillItem *a = x, *b = y;
  if (a->lo != b->lo) return a->lo < b->lo ? -1 : 1;
  if (a->hi != b->hi) return a->hi < b->hi ? -1 : 1;
  if (a->kind != b->kind) return a->kind < b->kind ? -1 : 1;
  return a->index < b->index ? -1 : a->index > b->index;
}
bool ssa_allocate(SsaAlloc *a) {
  Ssa *s = a->s;
  uint32_t *list = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t)), count = 0;
  uint32_t *active = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t)), actives = 0;
  uint64_t *weight = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(uint64_t)));
  bool *saved = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(bool)));
  bool *has_hot_use = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(bool)));
  /* shares[v]: the phi whose register v holds through that phi's hole, plus one. */
  uint32_t *shares = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(uint32_t)));
  if (!list || !active || !weight || !saved || !has_hot_use || !shares) {
    return false;
  }
  /* Weight actual uses in loops; cap the depth estimate. Track whether each
     value has any non-cold use so cold-only temps never evict hot values. */
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *b = &s->blocks[a->order[i]];
    uint64_t cost = ssa_block_cost(b);
    bool bhot = !b->cold;
    if (b->kind == SB_IF || b->kind == SB_RETURN || b->kind == SB_SWITCH) {
      if (b->control >= 0) { weight[b->control] += cost; if (bhot) has_hot_use[b->control] = true; }
      if (b->kind == SB_RETURN) {
        if (b->control2 >= 0) { weight[b->control2] += cost; if (bhot) has_hot_use[b->control2] = true; }
        if (b->control3 >= 0) { weight[b->control3] += cost; if (bhot) has_hot_use[b->control3] = true; }
        if (b->control4 >= 0) { weight[b->control4] += cost; if (bhot) has_hot_use[b->control4] = true; }
      }
    }
    for (uint32_t k = 0; k < b->values.count; ++k) {
      uint32_t id = b->values.items[k];
      const SsaValue *v = &s->values[id];
      if (v->dead) continue;
      uint8_t vop = v->op;
      if (vop == SO_CONST || vop == SO_PARAM || vop == SO_FRAME || vop == SO_SYMBOL || vop == SO_THREAD_PTR) continue;
      if (vop == SO_PHI || vop == SO_ASM) {
        const uint32_t *list = &s->lists[v->list];
        for (uint32_t j = 0; j < v->count; ++j)
          if ((int32_t)list[j] >= 0) { weight[list[j]] += cost; if (bhot) has_hot_use[list[j]] = true; }
      } else if (vop == SO_CALL) {
        const uint32_t *list = &s->lists[v->list];
        for (uint32_t j = 0; j < v->count; ++j)
          if ((int32_t)list[3 * j] >= 0) { weight[list[3 * j]] += cost; if (bhot) has_hot_use[list[3 * j]] = true; }
      } else {
        if (v->a >= 0) { weight[v->a] += cost; if (bhot) has_hot_use[v->a] = true; }
        if (v->b >= 0) { weight[v->b] += cost; if (bhot) has_hot_use[v->b] = true; }
        if (v->c >= 0) { weight[v->c] += cost; if (bhot) has_hot_use[v->c] = true; }
      }
    }
  }
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    for (uint32_t k = 0; k < block->values.count; ++k) {
      uint32_t id = block->values.items[k];
      SsaValue *v = &s->values[id];
      v->reg = v->slot = -1;
      if (ssa_located(s, v)) list[count++] = id;
    }
  }
  SsaLive *live = a->live;
  ssa_sort_live = live;
  qsort(list, count, sizeof(uint32_t), ssa_sort_start);
  uint32_t owner[64];
  for (unsigned r = 0; r < 64; ++r) owner[r] = UINT32_MAX;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = list[i];
    SsaValue *v = &s->values[id];
    SsaLive vl = live[id];
    /* Expire intervals that ended before this one starts. */
    uint32_t kept = 0;
    for (uint32_t j = 0; j < actives; ++j) {
      uint32_t aid = active[j];
      SsaValue *w = &s->values[aid];
      if (live[aid].end < vl.start || (live[aid].end == vl.start && v->op != SO_PHI)) {
        if (w->reg >= 0 && owner[w->reg] == aid) {
          /* The phi whose hole this value filled has the register back. */
          uint32_t back = shares[aid] ? shares[aid] - 1 : UINT32_MAX;
          owner[w->reg] = back != UINT32_MAX && s->values[back].reg == w->reg && live[back].end > vl.start ? back : UINT32_MAX;
        }
      }
      else active[kept++] = aid;
    }
    actives = kept;
    bool floating = ssa_float_class(v->cls);
    int chosen = -1;
    /* Hints: >= 0 another value's register, <= -2 register -2 - hint. */
    int want = vl.hint >= 0 ? s->values[vl.hint].reg : vl.hint <= -2 ? -2 - vl.hint : -1;
    if (want >= 0 && !ssa_allocatable_s(s, (unsigned)want)) want = -1;
    if (want >= 0 && (want >= X_XMM0) == floating && owner[want] == UINT32_MAX &&
        !ssa_clobbered(a, (unsigned)want, vl.start, vl.end, id))
      chosen = want;
    /* The back-edge operand of a phi may fill the phi's hole. */
    if (chosen < 0 && want >= 0 && vl.hint >= 0 && owner[want] == (uint32_t)vl.hint && !saved[vl.hint] &&
        (want >= X_XMM0) == floating && !ssa_clobbered(a, (unsigned)want, vl.start, vl.end, id) &&
        ssa_phi_hole(a, (uint32_t)vl.hint, id, saved)) {
      chosen = want;
      shares[id] = (uint32_t)vl.hint + 1;
    }
    /* The register's owner may be dead where this value lives (a hole in
       its interval): share it, and hand it back when this value ends. A phi
       never takes a hole: its moves write the register in predecessors,
       before its interval starts. */
    if (chosen < 0 && want >= 0 && (want >= X_XMM0) == floating && owner[want] != UINT32_MAX &&
        v->op != SO_PHI && owner[want] != id && !saved[owner[want]] && !shares[owner[want]] &&
        s->values[owner[want]].reg == want && !ssa_clobbered(a, (unsigned)want, vl.start, vl.end, id) &&
        ssa_dead_over(a, owner[want], vl.start, vl.end)) {
      chosen = want;
      shares[id] = owner[want] + 1;
    }
    if (chosen >= 0) {}
    else if (floating) {
      unsigned count = s->ctx->a64 ? sizeof(a64_fp_order) : s->ctx->rv64 ? sizeof(rv_fp_order)
                     : s->ctx->win64 ? sizeof(win64_fp_order) : 13;
      for (unsigned j = 0; j < count && chosen < 0; ++j) {
        unsigned r = X_XMM0 + (s->ctx->a64 ? a64_fp_order[j] : s->ctx->rv64 ? rv_fp_order[j]
                               : s->ctx->win64 ? win64_fp_order[j] : j);
        if (owner[r] == UINT32_MAX && !ssa_clobbered(a, r, vl.start, vl.end, id)) chosen = (int)r;
      }
    } else {
      const unsigned char *gp = s->ctx->a64 ? a64_gp_order : s->ctx->rv64 ? rv_gp_order : s->ctx->win64 ? win64_gp_order
                              : s->use_rsp ? ssa_gp_order_rbp : ssa_gp_order;
      unsigned count = s->ctx->a64 ? (s->ctx->winarm64 ? 14 : sizeof(a64_gp_order)) : s->ctx->rv64 ? sizeof(rv_gp_order)
                     : s->ctx->win64 ? sizeof(win64_gp_order) : s->use_rsp ? sizeof(ssa_gp_order_rbp) : sizeof(ssa_gp_order);
      for (unsigned j = 0; j < count && chosen < 0; ++j) {
        unsigned r = gp[j];
        if (owner[r] == UINT32_MAX && !ssa_clobbered(a, r, vl.start, vl.end, id)) chosen = (int)r;
      }
    }
    if (chosen < 0 && v->op != SO_PHI && a->block_start && a->block_end && a->n <= 512 && ssa_pass_on("hole_share")) {
      /* Generalized dead-hole sharing: reuse any register whose active owner
         is dead across [vl.start, vl.end] before paying call saves or spills. */
      const unsigned char *regs = floating
        ? (s->ctx->a64 ? a64_fp_order : s->ctx->rv64 ? rv_fp_order : s->ctx->win64 ? win64_fp_order : NULL)
        : (s->ctx->a64 ? a64_gp_order : s->ctx->rv64 ? rv_gp_order : s->ctx->win64 ? win64_gp_order
           : s->use_rsp ? ssa_gp_order_rbp : ssa_gp_order);
      unsigned rcount = floating
        ? (s->ctx->a64 ? sizeof(a64_fp_order) : s->ctx->rv64 ? sizeof(rv_fp_order) : s->ctx->win64 ? sizeof(win64_fp_order) : 13u)
        : (s->ctx->a64 ? (s->ctx->winarm64 ? 14u : sizeof(a64_gp_order)) : s->ctx->rv64 ? sizeof(rv_gp_order)
           : s->ctx->win64 ? sizeof(win64_gp_order) : s->use_rsp ? sizeof(ssa_gp_order_rbp) : sizeof(ssa_gp_order));
      for (unsigned j = 0; j < rcount && chosen < 0; ++j) {
        unsigned r = floating ? (X_XMM0 + (regs ? regs[j] : j)) : regs[j];
        uint32_t own = owner[r];
        if (own == UINT32_MAX || own == id || saved[own] || shares[own]) continue;
        if (s->values[own].reg != (int)r || ssa_clobbered(a, r, vl.start, vl.end, id)) continue;
        if (s->values[own].op == SO_PHI) {
          SsaBlock *pb = &s->blocks[s->values[own].block];
          bool hits_edge = false;
          for (uint32_t p = 0; p < pb->preds.count; ++p) {
            uint32_t pe = a->block_end[pb->preds.items[p]];
            if (pe >= vl.start && pe <= vl.end) { hits_edge = true; break; }
          }
          if (hits_edge) continue;
        }
        SsaMark hole_mark = ssa_mark(s);
        bool dead = ssa_dead_over(a, own, vl.start, vl.end);
        ssa_rewind(s, hole_mark);
        if (dead) {
          chosen = (int)r;
          shares[id] = own + 1;
        }
      }
    }
    if (chosen < 0) {
      /* A caller-saved register saved around the calls it crosses, when
         that costs less than reloading the value at every use. */
      uint64_t best = weight[id] + 1;
      for (unsigned r = 0; r < 64; ++r) {
        if (owner[r] != UINT32_MAX || (r >= X_XMM0) != floating || !ssa_allocatable_s(s, r)) continue;
        uint64_t cost = ssa_save_cost(a, r, vl.start, vl.end, id);
        if (cost < best) { best = cost; chosen = (int)r; }
      }
      if (chosen >= 0) saved[id] = true;
    }
    if (chosen < 0) {
      /* Spill weight as LLVM's greedy allocator defines it: uses scaled by
         block frequency over the length of the interval. The value of the
         lowest density spills, which may be the incoming one. A constant
         that can be rematerialized at each use spills before any regular
         value, ordered by its own use density so repeatedly used wide loop
         constants stay in registers ahead of single-use ones. */
      int victim = -1;
      bool x64_remat = !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32;
      bool v_hot = has_hot_use[id];
      bool v_remat = (v->op == SO_CONST && !(v->retain_constant && weight[id] >= 128)) ||
                     (x64_remat && v->op == SO_SYMBOL && v->aux2 != SYM_TLS);
      double v_density = (double)weight[id] / (double)(vl.end - vl.start + 1);
      double lowest = v_remat ? -1.0 - 1.0 / (1.0 + v_density)
                              : (!v_hot ? -1.0 / (1.0 + v_density) : v_density);
      for (uint32_t j = 0; j < actives; ++j) {
        uint32_t aid = active[j];
        SsaValue *w = &s->values[aid];
        if (w->reg < 0 || (w->reg >= X_XMM0) != floating || ssa_clobbered(a, (unsigned)w->reg, vl.start, vl.end, id)) continue;
        /* A shared register stays with both of its values. */
        if (shares[aid] || owner[w->reg] != aid) continue;
        bool w_hot = has_hot_use[aid];
        bool w_remat = (w->op == SO_CONST && !(w->retain_constant && weight[aid] >= 128)) ||
                       (x64_remat && w->op == SO_SYMBOL && w->aux2 != SYM_TLS);
        double w_density = (double)weight[aid] / (double)(live[aid].end - live[aid].start + 1);
        double density = w_remat ? -1.0 - 1.0 / (1.0 + w_density)
                                 : (!w_hot ? -1.0 / (1.0 + w_density) : w_density);
        if (density < lowest || (density == lowest && victim >= 0 && live[aid].end > live[active[victim]].end)) {
          lowest = density; victim = (int)j;
        }
      }
      if (victim >= 0) {
        SsaValue *w = &s->values[active[victim]];
        chosen = w->reg;
        w->reg = -1;
        active[victim] = active[--actives];
      }
    }
    if (chosen >= 0) {
      v->reg = chosen;
      owner[chosen] = id;
      active[actives++] = id;
    }
  }
  /* Spill slots and callee-saved registers. */
  bool reuse_slots = ssa_pass_on("spill_reuse");
  uint32_t spilled_count = 0;
  uint64_t callee_mask = ssa_callee_mask(s);
  for (uint32_t i = 0; i < count; ++i) {
    SsaValue *v = &s->values[list[i]];
    bool remat_ok = v->op == SO_CONST ||
                    (!s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32 &&
                     v->op == SO_SYMBOL && v->aux2 != SYM_TLS);
    if (v->reg < 0 && remat_ok && v->retain_constant) v->retain_constant = false;
    else if (v->reg < 0) {
      if (reuse_slots) { v->slot = -2; ++spilled_count; }
      else { v->slot = (int32_t)a->spill_slots; a->spill_slots += ssa_class_slots(v->cls); }
    } else if (callee_mask >> v->reg & 1)
      a->used_callee |= UINT64_C(1) << v->reg;
  }
  /* Callee-saved registers clobbered by #asm or fixed-register ops (e.g. Win64
     RSI/RDI in rep movsb/stosb) must be preserved like allocated ones. */
  for (uint32_t i = 0; i < s->value_count; ++i) {
    const SsaValue *v = &s->values[i];
    if (v->dead) continue;
    a->used_callee |= ssa_clobbers_fast(s, v) & callee_mask;
  }
  /* Each saved value gets an entry at every call it crosses. */
  uint32_t save_capacity = 0;
  for (uint32_t i = 0; i < count && !s->failed; ++i) {
    uint32_t id = list[i];
    SsaValue *v = &s->values[id];
    if (!saved[id] || v->reg < 0) continue;
    int32_t slot = -1;
    if (!reuse_slots) { slot = (int32_t)a->spill_slots; a->spill_slots += ssa_class_slots(v->cls); }
    for (uint32_t c = ssa_first_clobber(a, live[id].start); c < a->clobber_count && a->clobbers[c].position < live[id].end; ++c) {
      if (!ssa_clobber_hits(a, c, (unsigned)v->reg, id)) continue;
      a->saves = ssa_grow(s, a->saves, &save_capacity, a->save_count + 1, sizeof(SsaSave));
      if (s->failed) break;
      a->saves[a->save_count++] = (SsaSave){a->clobbers[c].value, id, slot};
    }
  }
  /* Left-edge interval coloring for spill slots: non-overlapping spilled values
     and per-call save entries reuse the same stack slots, shrinking frames. */
  if (reuse_slots && !s->failed && (spilled_count || a->save_count)) {
    uint32_t total = spilled_count + a->save_count;
    SsaMark spill_mark = ssa_mark(s);
    SsaSpillItem *items = ssa_temp(s, (size_t)total * sizeof(SsaSpillItem));
    uint32_t *slot_end = ssa_temp(s, (size_t)total * 4 * sizeof(uint32_t));
    if (!items || !slot_end) { ssa_out_of_memory(s); return false; }
    uint32_t item_count = 0;
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t id = list[i];
      SsaValue *v = &s->values[id];
      if (v->slot != -2) continue;
      uint32_t lo = live[id].start, hi = live[id].end;
      if (v->op == SO_PHI && v->block < s->block_count && a->block_start && a->block_end) {
        SsaBlock *pb = &s->blocks[v->block];
        bool has_back = false;
        for (uint32_t p = 0; p < pb->preds.count; ++p) {
          uint32_t pe = a->block_end[pb->preds.items[p]];
          if (pe < lo) lo = pe;
          if (pe > hi) hi = pe;
          if (pe >= live[id].start) has_back = true;
        }
        /* A carried loop-header phi (ssa_cache_loops) stores back to its slot
           at the start of every loop exit block. */
        if (has_back) {
          uint32_t loop_hi = hi;
          for (uint32_t bi = 0; bi < a->n; ++bi) {
            uint32_t b = a->order[bi];
            if (a->block_start[b] < live[id].start || a->block_end[b] > loop_hi) continue;
            SsaBlock *bb = &s->blocks[b];
            uint32_t sc = ssa_successors(s, bb);
            for (uint32_t si = 0; si < sc; ++si) {
              uint32_t succ = ssa_successor(s, bb, si);
              if (succ < s->block_count && a->block_start[succ] > hi) hi = a->block_start[succ];
            }
          }
        }
      }
      items[item_count++] = (SsaSpillItem){lo, hi, id, 0};
    }
    for (uint32_t k = 0; k < a->save_count; ++k) {
      uint32_t call_id = a->saves[k].call;
      uint32_t lo = live[call_id].start, hi = lo;
      SsaBlock *cb = &s->blocks[s->values[call_id].block];
      /* ssa_call_emit stores all trailing SO_RESULTs before reloading saves. */
      for (uint32_t j = 0; j < cb->values.count; ++j) {
        if (cb->values.items[j] != call_id) continue;
        while (j + 1 < cb->values.count) {
          uint32_t rid = cb->values.items[j + 1];
          SsaValue *r = &s->values[rid];
          if (r->op != SO_RESULT || r->a != (int32_t)call_id) break;
          if (live[rid].start > hi) hi = live[rid].start;
          ++j;
        }
        break;
      }
      items[item_count++] = (SsaSpillItem){lo, hi, k, 1};
    }
    if (item_count > 1) qsort(items, item_count, sizeof(SsaSpillItem), ssa_spill_item_order);
    for (uint32_t i = 0; i < item_count; ++i) {
      uint8_t cls = items[i].kind == 0 ? s->values[items[i].index].cls
                                       : s->values[a->saves[items[i].index].value].cls;
      uint32_t need = ssa_class_slots(cls);
      uint32_t chosen_slot = UINT32_MAX;
      for (uint32_t sl = 0; sl + need <= a->spill_slots; ++sl) {
        bool free_run = true;
        for (uint32_t j = 0; j < need; ++j)
          if (slot_end[sl + j] >= items[i].lo) { free_run = false; break; }
        if (free_run) { chosen_slot = sl; break; }
      }
      if (chosen_slot == UINT32_MAX) {
        chosen_slot = a->spill_slots;
        a->spill_slots += need;
      }
      for (uint32_t j = 0; j < need; ++j) slot_end[chosen_slot + j] = items[i].hi;
      if (items[i].kind == 0) s->values[items[i].index].slot = (int32_t)chosen_slot;
      else a->saves[items[i].index].slot = (int32_t)chosen_slot;
    }
    ssa_rewind(s, spill_mark);
  }
  if (a->save_count > 1) qsort(a->saves, a->save_count, sizeof(SsaSave), ssa_save_order);
  return !s->failed;
}

/* Block-local register allocator for debug builds: zero phis (synthetic temps
   spill to frame slots in ssa_write/ssa_read), single reverse-RPO pass for
   exact liveness and cross-block spill assignment, and one forward pass per
   block over the target's register order with per-block spill-slot reuse. */
bool ssa_debug_allocate(SsaAlloc *a) {
  Ssa *s = a->s;
  const BackendContext *ctx = s->ctx;
  uint32_t *use_pos = ssa_temp_zero(s, (size_t)(s->value_count + 1) * sizeof(uint32_t));
  if (!use_pos) { ssa_out_of_memory(s); return false; }
  typedef struct { uint32_t pos; uint64_t mask; bool is_call; } SsaDbgClob;
  SsaDbgClob stack_clobs[256];
  SsaDbgClob *clobs = stack_clobs;
  uint32_t clob_count = 0, clob_cap = 256;
  uint32_t *clob_range = ssa_temp(s, (size_t)(a->n + 1) * sizeof(uint32_t));
  if (!clob_range) { ssa_out_of_memory(s); return false; }
  uint64_t callee_mask = ctx->a64 ? A64_CALLEE_SAVED : ctx->rv64 ? RV_CALLEE_SAVED
                       : ctx->win64 ? WIN64_CALLEE_SAVED
                       : (UINT64_C(1) << X_RBX | UINT64_C(1) << X_R12 | UINT64_C(1) << X_R13 |
                          UINT64_C(1) << X_R14 | UINT64_C(1) << X_R15);
  uint32_t cross_slots = 0;
  bool single_block = a->n == 1;
  SsaValue *values = s->values;
  const uint32_t *lists = s->lists;
  /* Pass 1: reverse RPO visits every use strictly before its definition,
     collecting live clobbers per block so Pass 2 avoids a second scan. */
  clob_range[a->n] = 0;
  for (uint32_t i = a->n; i-- > 0;) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    block->loop_depth = 0;
    block->cold = false;
    uint32_t m = block->values.count;
    if (block->kind == SB_IF || block->kind == SB_RETURN || block->kind == SB_SWITCH) {
      int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
      for (unsigned c = 0; c < 4; ++c) {
        int32_t op = controls[c];
        if (op < 0) continue;
        uint32_t u = use_pos[op];
        if (u == UINT32_MAX) continue;
        if (!single_block && values[op].block != b) use_pos[op] = UINT32_MAX;
        else if (u < m + 1) use_pos[op] = m + 1;
      }
    }
    const uint32_t *items = block->values.items;
    for (uint32_t k = m; k-- > 0;) {
      uint32_t id = items[k];
      SsaValue *v = &values[id];
      v->block = b;
      v->reg = v->slot = -1;
      uint8_t vop = v->op;
      bool root = v->effect && vop != SO_RESULT && vop != SO_PARAM && vop != SO_ASM_OUT &&
                  vop != SO_DIV && vop != SO_REM && vop != SO_LOAD;
      uint32_t uid = use_pos[id];
      if (!root && !uid) {
        v->dead = true;
        continue;
      }
      v->dead = false;
      if (uid == UINT32_MAX && ssa_located(s, v)) {
        v->slot = (int32_t)cross_slots;
        cross_slots += ssa_class_slots(v->cls);
      }
      uint64_t cmask = ssa_clobbers_fast(s, v);
      if (cmask) {
        a->used_callee |= cmask & callee_mask;
        if (clob_count == clob_cap) {
          uint32_t ncap = clob_cap * 2;
          SsaDbgClob *grown = ssa_temp(s, (size_t)ncap * sizeof(*grown));
          if (!grown) { ssa_out_of_memory(s); return false; }
          memcpy(grown, clobs, (size_t)clob_count * sizeof(*grown));
          clobs = grown;
          clob_cap = ncap;
        }
        clobs[clob_count++] = (SsaDbgClob){k, cmask, vop == SO_CALL || vop == SO_PANIC};
      }
      if (vop == SO_CONST || vop == SO_PARAM || vop == SO_FRAME || vop == SO_SYMBOL || vop == SO_THREAD_PTR) continue;
      uint32_t pos = k + 1;
      if (vop == SO_PHI || vop == SO_ASM) {
        const uint32_t *list = &lists[v->list];
        for (uint32_t j = 0; j < v->count; ++j) {
          int32_t op = (int32_t)list[j];
          if (op < 0) continue;
          uint32_t u = use_pos[op];
          if (u == UINT32_MAX) continue;
          if (!single_block && values[op].block != b) use_pos[op] = UINT32_MAX;
          else if (u < pos) use_pos[op] = pos;
        }
      } else if (vop == SO_CALL) {
        const uint32_t *list = &lists[v->list];
        for (uint32_t j = 0; j < v->count; ++j) {
          int32_t op = (int32_t)list[3 * j];
          if (op < 0) continue;
          uint32_t u = use_pos[op];
          if (u == UINT32_MAX) continue;
          if (!single_block && values[op].block != b) use_pos[op] = UINT32_MAX;
          else if (u < pos) use_pos[op] = pos;
        }
      } else {
        int32_t op = v->a;
        if (op >= 0) {
          uint32_t u = use_pos[op];
          if (u != UINT32_MAX) {
            if (!single_block && values[op].block != b) use_pos[op] = UINT32_MAX;
            else if (u < pos) use_pos[op] = pos;
          }
        }
        op = v->b;
        if (op >= 0) {
          uint32_t u = use_pos[op];
          if (u != UINT32_MAX) {
            if (!single_block && values[op].block != b) use_pos[op] = UINT32_MAX;
            else if (u < pos) use_pos[op] = pos;
          }
        }
        op = v->c;
        if (op >= 0) {
          uint32_t u = use_pos[op];
          if (u != UINT32_MAX) {
            if (!single_block && values[op].block != b) use_pos[op] = UINT32_MAX;
            else if (u < pos) use_pos[op] = pos;
          }
        }
      }
    }
    clob_range[i] = clob_count;
  }
  const unsigned char *gp_order = ctx->a64 ? a64_gp_order : ctx->rv64 ? rv_gp_order
                                : ctx->win64 ? win64_gp_order : ssa_gp_order;
  unsigned gp_count = ctx->a64 ? (ctx->winarm64 ? 14u : (unsigned)sizeof(a64_gp_order))
                    : ctx->rv64 ? (unsigned)sizeof(rv_gp_order)
                    : ctx->win64 ? (unsigned)sizeof(win64_gp_order) : (unsigned)sizeof(ssa_gp_order);
  const unsigned char *fp_order = ctx->a64 ? a64_fp_order : ctx->rv64 ? rv_fp_order
                                : ctx->win64 ? win64_fp_order : NULL;
  unsigned fp_count = ctx->a64 ? (unsigned)sizeof(a64_fp_order) : ctx->rv64 ? (unsigned)sizeof(rv_fp_order)
                    : ctx->win64 ? (unsigned)sizeof(win64_fp_order) : 13u;
  uint32_t max_spills = cross_slots;
  bool sysv_x64 = !ctx->a64 && !ctx->rv64 && !ctx->win64;
  /* Pass 2: single forward pass per block over local registers, reusing temp
     spill slots across blocks. Clobbers for block i sit at
     clobs[clob_range[i+1] .. clob_range[i]-1] in descending k order. */
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    uint32_t m = block->values.count;
    uint32_t *items = block->values.items;
    uint32_t c_lo = clob_range[i + 1], c_hi = clob_range[i];
    int64_t clob_cur = (int64_t)c_hi - 1;
    uint32_t reg_end[64];
    uint64_t live_regs = 0;
    uint32_t min_end = UINT32_MAX;
    uint32_t block_spills = cross_slots, kept = 0;
    for (uint32_t k = 0; k < m; ++k) {
      uint32_t id = items[k];
      SsaValue *v = &values[id];
      if (live_regs && k + 1 >= min_end) {
        uint32_t next_min = UINT32_MAX;
        for (uint64_t msk = live_regs; msk; msk &= msk - 1) {
          unsigned r = (unsigned)__builtin_ctzll(msk);
          if (reg_end[r] <= k + 1) live_regs &= ~(UINT64_C(1) << r);
          else if (reg_end[r] < next_min) next_min = reg_end[r];
        }
        min_end = next_min;
      }
      if (v->dead) {
        if (v->op == SO_PARAM) items[kept++] = id;
        continue;
      }
      items[kept++] = id;
      if (!ssa_located(s, v) || v->slot >= 0) continue;
      uint32_t end_pos = use_pos[id] ? use_pos[id] : k + 1;
      uint64_t clob = 0;
      if (clob_cur >= (int64_t)c_lo && end_pos > k + 2) {
        while (clob_cur >= (int64_t)c_lo && clobs[clob_cur].pos <= k) --clob_cur;
        for (int64_t c = clob_cur; c >= (int64_t)c_lo && clobs[c].pos < end_pos - 1; --c) {
          clob |= clobs[c].mask;
          if (ctx->win64 && v->cls == SC_V256 && clobs[c].is_call)
            clob |= UINT64_C(0x3ff) << (X_XMM0 + 6);
        }
      }
      uint64_t avail = ~(live_regs | clob);
      bool floating = ssa_float_class(v->cls);
      int chosen = -1;
      if (v->op == SO_PARAM) {
        int arr = ssa_location_register(ctx, (int)v->aux);
        if (arr >= 0 && (arr >= X_XMM0) == floating && ssa_allocatable(ctx, (unsigned)arr) &&
            (avail >> arr & 1))
          chosen = arr;
      }
      if (chosen < 0 && floating) {
        if (!fp_order) {
          uint64_t fm = (avail >> X_XMM0) & ((UINT64_C(1) << fp_count) - 1);
          if (fm) chosen = (int)(X_XMM0 + (unsigned)__builtin_ctzll(fm));
        } else {
          for (unsigned j = 0; j < fp_count; ++j) {
            unsigned r = X_XMM0 + fp_order[j];
            if (avail >> r & 1) { chosen = (int)r; break; }
          }
        }
      } else if (chosen < 0) {
        if (sysv_x64) {
          uint64_t c0 = avail & UINT64_C(0x03c7); /* RAX,RCX,RDX,RSI,RDI,R8,R9 */
          if (c0) chosen = (int)__builtin_ctzll(c0);
          else {
            uint64_t c1 = avail & UINT64_C(0xf008); /* RBX,R12,R13,R14,R15 */
            if (c1) chosen = (int)__builtin_ctzll(c1);
          }
        } else {
          for (unsigned j = 0; j < gp_count; ++j) {
            unsigned r = gp_order[j];
            if (avail >> r & 1) { chosen = (int)r; break; }
          }
        }
      }
      if (chosen >= 0) {
        v->reg = chosen;
        reg_end[chosen] = end_pos;
        live_regs |= UINT64_C(1) << chosen;
        if (end_pos < min_end) min_end = end_pos;
        if (callee_mask >> chosen & 1) a->used_callee |= UINT64_C(1) << chosen;
      } else {
        v->slot = (int32_t)block_spills;
        block_spills += ssa_class_slots(v->cls);
      }
    }
    block->values.count = kept;
    if (block_spills > max_spills) max_spills = block_spills;
  }
  a->spill_slots = max_spills;
  return !s->failed;
}

/* Live range splitting around loops, in the spirit of LLVM's region
   splitting. A value spilled for its whole interval, defined before a loop
   and used in it, gets a register of its own through the loop when one is
   free there and no call in the loop takes it: the preheader loads it once
   and every use in the loop reads the register. SSA values never change,
   so the slot stays valid and the loop's exits need no stores.

   A phi of the loop's header, such as a counter that later calls push out
   of registers, is carried the same way: the preheader loads the entry
   value, back edges move the next value into the register, and each exit,
   entered from the loop alone, stores the register to the phi's slot.
   Critical edges are split, so loops with breaks have such exits too. */
enum { SSA_CACHES = 64 };
typedef struct { uint32_t id, block, start, end; } SsaRegLive;
static bool ssa_cache_free(SsaAlloc *a, unsigned reg, const bool *member,
                           const uint32_t *loop_blocks, uint32_t loop_block_count,
                           uint32_t preheader, uint32_t from, uint32_t to, uint32_t except,
                           const SsaRegLive *reg_live, const uint32_t *reg_off,
                           uint64_t loop_clobber_mask) {
  if ((loop_clobber_mask >> reg) & 1) return false;
  Ssa *s = a->s;
  uint32_t pre_end = a->block_end[preheader];
  for (uint32_t c = 0; c < a->cache_count; ++c) {
    if (a->caches[c].reg != (int)reg) continue;
    if (a->caches[c].evicted == except && except != UINT32_MAX) continue;
    const uint8_t *row = &a->cache_member[(size_t)c * s->block_count];
    uint32_t cp = a->caches[c].preheader;
    if (row[preheader] || preheader == cp) return false;
    for (uint32_t li = 0; li < loop_block_count; ++li) {
      uint32_t b = loop_blocks[li];
      if (row[b] || b == cp) return false;
    }
  }
  uint32_t r0 = reg_off[reg], r1 = reg_off[reg + 1];
  for (uint32_t ri = r0; ri < r1; ++ri) {
    const SsaRegLive *e = &reg_live[ri];
    if (e->id == except) continue;
    if (e->block == preheader && e->start <= pre_end && e->end >= pre_end) return false;
    if (e->block < s->block_count && member[e->block]) {
      if ((e->start <= a->block_end[e->block] && e->end >= a->block_start[e->block]) ||
          (e->end >= from && e->start <= to))
        return false;
      continue;
    }
    if (e->end < from || e->start > to) continue;
    for (uint32_t li = 0; li < loop_block_count; ++li) {
      uint32_t b = loop_blocks[li];
      if (e->start <= a->block_end[b] && e->end >= a->block_start[b]) return false;
    }
  }
  return true;
}
/* A spilled value used more than once in a block reloads its slot at every
   use: the JSON decoder read its cursor from the stack a dozen times on its
   fast path, spilled for living across calls further on. Splitting its
   range there, LLVM's local splitting, gives each run of uses in a block a
   register that no other value holds and no clobber touches over the run:
   one load before the first use, then the register. The slot stays the
   value's home, so nothing is stored back. x86-64 release code only. */
/* defined: the split starts at the value's definition, which then writes the
   register and stores it to the slot once, instead of reloading it. */
typedef struct { uint32_t start, end, max_end, value; } SsaSpan;
typedef struct { uint32_t value, position; } SsaUse;
static int ssa_use_order(const void *x, const void *y) {
  const SsaUse *a = x, *b = y;
  if (a->value != b->value) return a->value < b->value ? -1 : 1;
  return a->position < b->position ? -1 : a->position > b->position;
}
static int ssa_split_order(const void *x, const void *y) {
  const SsaSplit *a = x, *b = y;
  return a->first < b->first ? -1 : a->first > b->first;
}
static int ssa_span_order(const void *x, const void *y) {
  const SsaSpan *a = x, *b = y;
  return a->start < b->start ? -1 : a->start > b->start;
}
static bool ssa_loop_header(Ssa *s, uint32_t b) {
  SsaBlock *block = &s->blocks[b];
  for (uint32_t p = 0; p < block->preds.count; ++p)
    if (s->blocks[block->preds.items[p]].order >= block->order) return true;
  return false;
}
/* Whether a call (or a panic) lies strictly between two positions. */
static bool ssa_call_between(SsaAlloc *a, uint32_t from, uint32_t to) {
  for (uint32_t c = ssa_first_clobber(a, from); c < a->clobber_count && a->clobbers[c].position < to; ++c) {
    uint8_t op = a->s->values[a->clobbers[c].value].op;
    if (op == SO_CALL || op == SO_PANIC) return true;
  }
  return false;
}
void ssa_local_splits(SsaAlloc *a) {
  Ssa *s = a->s;
  BackendContext *ctx = s->ctx;
  if (ctx->rv32 || ctx->t32 || ctx->debug_mode || !a->spill_slots) return;
  /* DYN_NO_SPLIT=1 turns local splitting off, for tests comparing both. */
  static _Atomic(const char *) env_slot = dyn_env_unread;
  const char *off = dyn_env_once(&env_slot, "DYN_NO_SPLIT");
  if (off && *off && strcmp(off, "0")) return;
  /* Occupied spans per register, by start, with the largest end so far. */
  uint32_t counts[64] = {0}, at[64] = {0};
  for (uint32_t id = 0; id < s->value_count; ++id) {
    SsaValue *v = &s->values[id];
    if (v->reg >= 0 && v->reg < 64 && !v->dead) ++counts[v->reg];
  }
  SsaSpan *spans[64];
  for (unsigned r = 0; r < 64; ++r) {
    spans[r] = counts[r] ? ssa_temp(s, counts[r] * sizeof(SsaSpan)) : NULL;
    if (counts[r] && !spans[r]) { ssa_out_of_memory(s); return; }
  }
  for (uint32_t id = 0; id < s->value_count; ++id) {
    SsaValue *v = &s->values[id];
    if (v->reg >= 0 && v->reg < 64 && !v->dead)
      spans[v->reg][at[v->reg]++] = (SsaSpan){a->live[id].start, a->live[id].end, a->live[id].end, id};
  }
  for (unsigned r = 0; r < 64; ++r) {
    if (counts[r] > 1) qsort(spans[r], counts[r], sizeof(SsaSpan), ssa_span_order);
    for (uint32_t i = 1; i < counts[r]; ++i)
      if (spans[r][i].max_end < spans[r][i - 1].max_end) spans[r][i].max_end = spans[r][i - 1].max_end;
  }
  uint32_t capacity = 0;
  SsaUse *uses_list = NULL;
  uint32_t uses_capacity = 0, uses_count = 0;
  /* Regions: runs of consecutive blocks where each later block is entered
     from the one before it alone, such as a fast path past its checks. A
     register loaded in one of them is still there in the next. */
  bool *cached = ssa_temp_zero(s, (size_t)(s->block_count + 1) * sizeof(bool));
  if (!cached) { ssa_out_of_memory(s); return; }
  for (uint32_t c = 0; c < a->cache_count; ++c)
    for (uint32_t b = 0; b < s->block_count; ++b)
      if (a->cache_member[(size_t)c * s->block_count + b]) cached[b] = true;
  /* Loop caches set and clear their values' registers block by block. */
  bool *cache_value = ssa_temp_zero(s, (size_t)(s->value_count + 1) * sizeof(bool));
  if (!cache_value) { ssa_out_of_memory(s); return; }
  for (uint32_t c = 0; c < a->cache_count; ++c) {
    cache_value[a->caches[c].value] = true;
    if (a->caches[c].evicted != UINT32_MAX) cache_value[a->caches[c].evicted] = true;
  }
  for (uint32_t i = 0; i < a->n && !s->failed;) {
    if (cached[a->order[i]]) { ++i; continue; }
    /* Loop rotation emits a header again at its latches, which then jump to
       the header's successors: a region must not continue past a loop
       header, nor past the comparison after a header of phis. */
    uint32_t end = i + 1;
    while (end < a->n && !cached[a->order[end]] && s->blocks[a->order[end]].preds.count == 1 &&
           s->blocks[a->order[end]].preds.items[0] == a->order[end - 1] &&
           !ssa_loop_header(s, a->order[end - 1]) &&
           !(s->blocks[a->order[end - 1]].preds.count == 1 && ssa_loop_header(s, s->blocks[a->order[end - 1]].preds.items[0])))
      ++end;
    uint32_t head = a->order[i], region_start = a->block_start[head];
    uses_count = 0;
    for (uint32_t r_index = i; r_index < end; ++r_index) {
    uint32_t b = a->order[r_index];
    SsaBlock *block = &s->blocks[b];
    for (uint32_t k = 0; k <= block->values.count; ++k) {
      int32_t operands[SSA_MAX_OPERANDS]; uint32_t count = 0, position;
      if (k < block->values.count) {
        uint32_t uid = block->values.items[k];
        SsaValue *user = &s->values[uid];
        if (user->dead || user->op == SO_PHI) continue;
        uint32_t c = ssa_operands(s, uid, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t j = 0; j < c; ++j) operands[count++] = *ssa_slots[j];
        /* A fused value is emitted by its user, at the latest by the
           terminator: its operands count as used there. */
        position = user->fused ? a->block_end[b] : a->live[uid].start;
      } else {
        /* The terminator, including phi moves into the successors. */
        int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
        for (unsigned j = 0; j < 4; ++j) if (controls[j] >= 0) operands[count++] = controls[j];
        for (uint32_t j = 0; j < ssa_successors(s, block) && count < SSA_MAX_OPERANDS - 64; ++j) {
          SsaBlock *next = &s->blocks[ssa_successor(s, block, j)];
          for (uint32_t p = 0; p < next->preds.count; ++p) {
            if (next->preds.items[p] != b) continue;
            for (uint32_t q = 0; q < next->values.count && count < SSA_MAX_OPERANDS; ++q) {
              SsaValue *phi = &s->values[next->values.items[q]];
              if (phi->op == SO_PHI && p < phi->count) operands[count++] = (int32_t)s->lists[phi->list + p];
            }
          }
        }
        position = a->block_end[b];
      }
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = operands[j];
        if (op < 0) continue;
        SsaValue *v = &s->values[op];
        if (v->reg >= 0 || v->slot < 0 || v->dead || v->cls == SC_NONE || ssa_vec_class(v->cls) || v->op == SO_CONST || cache_value[op]) continue;
        uses_list = ssa_grow_temp(s, uses_list, &uses_capacity, uses_count + 1, sizeof(SsaUse));
        if (s->failed) return;
        uses_list[uses_count++] = (SsaUse){(uint32_t)op, position};
      }
    }
    }
    if (uses_count > 1) qsort(uses_list, uses_count, sizeof(SsaUse), ssa_use_order);
    for (uint32_t u = 0; u < uses_count;) {
      uint32_t id = uses_list[u].value;
      SsaValue *v = &s->values[id];
      /* Segments: uses with no call between consecutive ones. A register
         that survives calls is rarely free, so each run between calls gets
         its own split, the first one possibly from the definition. */
      bool first_segment = true;
      while (u < uses_count && uses_list[u].value == id) {
        uint32_t from = uses_list[u].position, to = from, n = 1, w = u + 1;
        while (w < uses_count && uses_list[w].value == id &&
               !ssa_call_between(a, to, uses_list[w].position)) { to = uses_list[w].position; ++n; ++w; }
        u = w;
        bool may_define = first_segment;
        first_segment = false;
        /* A definition earlier in this region starts the split. A call result
           starts it at its call, whose emission moves the result into place;
           not past a protected call, whose results arrive in the next block,
           nor from the x87 stack. */
        bool result = v->op == SO_RESULT && v->a >= 0 && !s->values[v->a].cond && v->aux < X_X87 &&
                      a->live[v->a].start >= region_start;
        /* So does an #asm output at its block, which writes it in place
           (ssa_asm_emit) before the output's own position comes. */
        if (v->op == SO_ASM_OUT && v->a >= 0 && a->live[v->a].start >= region_start) result = true;
        bool defined = may_define && a->live[id].start >= region_start && a->live[id].start < from && v->op != SO_PHI &&
                       ((v->op != SO_RESULT && v->op != SO_ASM_OUT) || result) && v->op != SO_PARAM &&
                       v->op != SO_CALL && !v->fused;
        if (defined && ssa_call_between(a, result ? a->live[v->a].start + 1 : a->live[id].start, from)) defined = false;
        if (defined) from = result ? a->live[v->a].start : a->live[id].start;
        else if (n < 2 || to == from) continue;
        /* A phi's predecessors write its slot in their phi moves: a split
           holding the phi through one of them would take that write instead. */
        bool written = false;
        if (v->op == SO_PHI) {
          SsaBlock *home = &s->blocks[v->block];
          for (uint32_t p = 0; p < home->preds.count && !written; ++p) {
            uint32_t at = a->block_end[home->preds.items[p]];
            written = at >= from && at <= to;
          }
        }
        if (written) continue;
        bool floating = v->cls == SC_F64 || v->cls == SC_F32;
        int chosen = -1;
        uint32_t hole_from = defined ? from : (from ? from - 1 : 0);
        for (unsigned pass = 0; pass < 2 && chosen < 0; ++pass) {
          if (pass == 1 && (a->n > 2048 || !ssa_pass_on("hole_share"))) break;
          for (unsigned r = floating ? X_XMM0 : 0; r < (floating ? 64u : (unsigned)X_XMM0) && chosen < 0; ++r) {
            /* The first use may itself clobber (a call taking the value as an
               argument), unlike a definition there: include it. */
            if (!ssa_allocatable_s(s, r) || ssa_clobbered(a, r, defined ? from : from - 1, to, id)) continue;
            /* Occupied when some span in r starts by `to` and ends at `from` or later. */
            uint32_t lo = 0, hi = counts[r];
            while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (spans[r][mid].start <= to) lo = mid + 1; else hi = mid; }
            if (lo && spans[r][lo - 1].max_end >= from) {
              if (pass == 0) continue;
              bool all_dead = true;
              for (uint32_t q = lo; q-- > 0 && spans[r][q].max_end >= from;) {
                if (spans[r][q].end < from) continue;
                uint32_t w = spans[r][q].value;
                if (w == id || cache_value[w] || (spans[r][q].start >= hole_from && spans[r][q].start <= to)) {
                  all_dead = false; break;
                }
                if (s->values[w].op == SO_PHI) {
                  SsaBlock *pb = &s->blocks[s->values[w].block];
                  for (uint32_t p = 0; p < pb->preds.count; ++p) {
                    uint32_t pe = a->block_end[pb->preds.items[p]];
                    if (pe >= hole_from && pe <= to) { all_dead = false; break; }
                  }
                  if (!all_dead) break;
                }
                if (!ssa_dead_over(a, w, hole_from, to)) { all_dead = false; break; }
              }
              if (!all_dead) continue;
            }
            /* Nor another split of this region over the same stretch. */
            bool taken = false;
            for (uint32_t q = a->split_count; q-- > 0 && a->splits[q].block == head && !taken;)
              taken = a->splits[q].reg == (int)r && a->splits[q].first <= to && a->splits[q].last >= from;
            if (!taken) chosen = (int)r;
          }
        }
        if (chosen < 0) continue;
        a->splits = ssa_grow(s, a->splits, &capacity, a->split_count + 1, sizeof(SsaSplit));
        if (s->failed) return;
        a->splits[a->split_count++] = (SsaSplit){id, head, from, to, chosen, defined, false};
        if (ssa_callee_mask(s) >> chosen & 1)
          a->used_callee |= UINT64_C(1) << chosen;
      }
    }
    i = end;
  }
  /* Emission activates splits in order of their first position. */
  if (a->split_count > 1) qsort(a->splits, a->split_count, sizeof(SsaSplit), ssa_split_order);
}
void ssa_cache_loops(SsaAlloc *a) {
  Ssa *s = a->s;
  uint32_t cache_capacity = a->cache_count, member_capacity = a->cache_count;
  bool x86_remat = !s->ctx->a64 && !s->ctx->rv64;
  if (s->ctx->rv32 || s->ctx->t32 || (!a->spill_slots && !x86_remat) || !s->has_loops) return;
  unsigned max_depth = 0;
  for (uint32_t i = 0; i < a->n; ++i)
    if (s->blocks[a->order[i]].loop_depth > max_depth) max_depth = s->blocks[a->order[i]].loop_depth;
  if (!max_depth) return;
  if (max_depth > 5) max_depth = 5;
  bool *member = ssa_temp_zero(s, (size_t)(s->block_count + 1) * (sizeof(bool)));
  uint32_t *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  uint32_t *loop_blocks = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  uint32_t *exit_blocks = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  uint32_t *uses = ssa_temp_zero(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
  uint32_t *touched = ssa_temp(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
  uint32_t *spill_cands = ssa_temp(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
  bool *exit_block = ssa_temp_zero(s, (size_t)(s->block_count + 1) * (sizeof(bool)));
  bool *cold_seen = ssa_temp_zero(s, (size_t)(s->block_count + 1) * (sizeof(bool)));
  uint32_t *cold_list = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  bool *cold_used = ssa_temp_zero(s, ((size_t)s->value_count + 1) * sizeof(bool));
  uint32_t *cold_touched = ssa_temp(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
  /* Pre-index live register-assigned values into compact 16-byte per-register slices
     so loop register availability checks never stride across 104-byte SsaValue[]. */
  uint32_t reg_count[65] = {0}, reg_off[65], reg_cur[65];
  uint32_t total_live = 0;
  for (uint32_t id = 0; id < s->value_count; ++id) {
    const SsaValue *v = &s->values[id];
    if (!v->dead && v->reg >= 0 && v->reg < 64) { ++reg_count[(unsigned)v->reg]; ++total_live; }
  }
  SsaRegLive *reg_live = ssa_temp(s, ((size_t)total_live + 1) * sizeof(SsaRegLive));
  if (!member || !work || !loop_blocks || !exit_blocks || !uses || !touched || !spill_cands ||
      !exit_block || !cold_seen || !cold_list || !cold_used || !cold_touched || !reg_live) { return; }
  reg_off[0] = 0;
  for (unsigned r = 0; r < 64; ++r) { reg_cur[r] = reg_off[r]; reg_off[r + 1] = reg_off[r] + reg_count[r]; }
  for (uint32_t id = 0; id < s->value_count; ++id) {
    const SsaValue *v = &s->values[id];
    if (!v->dead && v->reg >= 0 && v->reg < 64)
      reg_live[reg_cur[(unsigned)v->reg]++] = (SsaRegLive){id, v->block, a->live[id].start, a->live[id].end};
  }
  /* Innermost loops first: they hold the hottest uses. */
  for (unsigned depth = max_depth + 1; depth-- > 1 && a->cache_count < SSA_CACHES;) {
    for (uint32_t i = 0; i < a->n && a->cache_count < SSA_CACHES; ++i) {
      uint32_t header = a->order[i];
      SsaBlock *h = &s->blocks[header];
      if (h->loop_depth != depth) continue;
      uint32_t preheader = UINT32_MAX, entries = 0, latches = 0;
      for (uint32_t p = 0; p < h->preds.count; ++p) {
        uint32_t pred = h->preds.items[p];
        if (s->blocks[pred].order < h->order) { preheader = pred; ++entries; } else ++latches;
      }
      if (entries != 1 || !latches || s->blocks[preheader].kind != SB_PLAIN || s->blocks[preheader].succ[0] != header) continue;
      /* The loop: blocks that reach a back edge without passing the header. */
      uint32_t top = 0, member_count = 0;
      member[header] = true;
      loop_blocks[member_count++] = header;
      bool natural = true;
      for (uint32_t p = 0; p < h->preds.count; ++p) {
        uint32_t pred = h->preds.items[p];
        if (pred != preheader && !member[pred]) {
          member[pred] = true;
          loop_blocks[member_count++] = pred;
          work[top++] = pred;
        }
      }
      while (top && natural) {
        uint32_t x = work[--top];
        if (s->blocks[x].order < h->order) natural = false;
        for (uint32_t p = 0; p < s->blocks[x].preds.count; ++p) {
          uint32_t pred = s->blocks[x].preds.items[p];
          if (pred == preheader) natural = false;
          if (!member[pred]) {
            member[pred] = true;
            loop_blocks[member_count++] = pred;
            work[top++] = pred;
          }
        }
      }
      if (!natural) {
        for (uint32_t mi = 0; mi < member_count; ++mi) member[loop_blocks[mi]] = false;
        continue;
      }
      /* Compact reachable member list and collect exits + [from, to].
         Save full member list in work[0..member_count) so every member bit is cleared. */
      uint32_t loop_block_count = 0, exit_block_count = 0, cold_count = 0, cold_touched_count = 0;
      bool exits_closed = true;
      uint32_t from = a->block_end[preheader], to = 0;
      for (uint32_t mi = 0; mi < member_count; ++mi) {
        uint32_t b = loop_blocks[mi];
        work[mi] = b;
        if (!s->blocks[b].reachable) continue;
        loop_blocks[loop_block_count++] = b;
        if (a->block_start[b] < from) from = a->block_start[b];
        if (a->block_end[b] > to) to = a->block_end[b];
        for (unsigned k = 0; k < ssa_successors(s, &s->blocks[b]); ++k) {
          uint32_t succ = ssa_successor(s, &s->blocks[b], k);
          if (succ == UINT32_MAX || member[succ]) continue;
          /* A true SB_EXIT failure block (noreturn panic/abort) never returns
             to live code, so it does not need evicted registers restored or
             carried phis written back—provided nothing in it reads them.
             Never skip profile_cold blocks, which still return to live code. */
          if (s->blocks[succ].kind == SB_EXIT) {
            if (!cold_seen[succ]) {
              cold_seen[succ] = true;
              cold_list[cold_count++] = succ;
            }
            continue;
          }
          if (!exit_block[succ]) {
            exit_block[succ] = true;
            exit_blocks[exit_block_count++] = succ;
            for (uint32_t p = 0; p < s->blocks[succ].preds.count; ++p)
              if (!member[s->blocks[succ].preds.items[p]]) exits_closed = false;
          }
        }
      }
      for (uint32_t ci = 0; ci < cold_count; ++ci) {
        uint32_t cb = cold_list[ci];
        SsaBlock *cblock = &s->blocks[cb];
        int32_t controls[4] = {cblock->control, cblock->control2, cblock->control3, cblock->control4};
        for (unsigned c = 0; c < 4; ++c) {
          if (controls[c] >= 0 && !cold_used[(uint32_t)controls[c]]) {
            cold_used[(uint32_t)controls[c]] = true;
            cold_touched[cold_touched_count++] = (uint32_t)controls[c];
          }
        }
        for (uint32_t k = 0; k < cblock->values.count; ++k) {
          uint32_t count = ssa_operands(s, cblock->values.items[k], ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t o = 0; o < count; ++o) {
            if (*ssa_slots[o] >= 0 && !cold_used[(uint32_t)*ssa_slots[o]]) {
              cold_used[(uint32_t)*ssa_slots[o]] = true;
              cold_touched[cold_touched_count++] = (uint32_t)*ssa_slots[o];
            }
          }
        }
        for (unsigned k = 0; k < ssa_successors(s, cblock); ++k) {
          uint32_t cs = ssa_successor(s, cblock, k);
          if (cs != UINT32_MAX && s->blocks[cs].kind == SB_EXIT && !cold_seen[cs]) {
            cold_seen[cs] = true;
            cold_list[cold_count++] = cs;
          }
        }
      }
      /* Spilled values defined outside and used inside, hottest first. */
      uint32_t touched_count = 0;
      for (uint32_t li = 0; li < loop_block_count; ++li) {
        uint32_t b = loop_blocks[li];
        SsaBlock *block = &s->blocks[b];
        int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
        for (unsigned c = 0; c < 4; ++c) {
          if (controls[c] >= 0) {
            uint32_t u = (uint32_t)controls[c];
            if (!uses[u]) touched[touched_count++] = u;
            ++uses[u];
          }
        }
        for (uint32_t k = 0; k < block->values.count; ++k) {
          uint32_t vid = block->values.items[k];
          SsaValue *uv = &s->values[vid];
          uint32_t count = ssa_operands(s, vid, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t o = 0; o < count; ++o) {
            if (*ssa_slots[o] >= 0) {
              uint32_t u = (uint32_t)*ssa_slots[o];
              if (x86_remat && s->values[u].op == SO_CONST && s->values[u].cls == SC_INT &&
                  (uint64_t)s->values[u].aux <= UINT32_MAX) {
                if ((uv->op == SO_CMP || uv->op == SO_CHECK) && uv->w32) continue;
                if (uv->op == SO_STORE && (uv->aux2 & 0xff) <= 32 && !(uv->aux2 >> 9 & 1) &&
                    ssa_slots[o] == &uv->c) continue;
              }
              if (!uses[u]) touched[touched_count++] = u;
              ++uses[u];
            }
          }
        }
      }
      uint32_t spill_cand_count = 0;
      for (uint32_t ti = 0; ti < touched_count; ++ti) {
        uint32_t id = touched[ti];
        SsaValue *v = &s->values[id];
        if (v->reg >= 0 || v->dead || ssa_vec_class(v->cls)) continue;
        bool remat_cand = x86_remat && v->slot < 0 &&
                          (ssa_remat_sym(s, v) ||
                           (v->op == SO_CONST && v->cls == SC_INT && !ssa_located(s, v) &&
                            (v->aux < INT32_MIN || v->aux > INT32_MAX)));
        if (!remat_cand && (v->slot < 0 || !ssa_located(s, v))) continue;
        spill_cands[spill_cand_count++] = id;
      }
      if (spill_cand_count) {
        /* Precompute loop clobber mask and exit-phi register mask once per loop. */
        uint64_t loop_clobber_mask = 0;
        uint32_t low = 0, high = a->clobber_count;
        while (low < high) { uint32_t mid = (low + high) / 2; if (a->clobbers[mid].position < from) low = mid + 1; else high = mid; }
        for (uint32_t ci = low; ci < a->clobber_count && a->clobbers[ci].position < to; ++ci)
          if (member[a->clobbers[ci].block]) loop_clobber_mask |= a->clobbers[ci].mask;
        uint64_t exit_phi_mask = 0;
        for (uint32_t ei = 0; ei < exit_block_count; ++ei) {
          SsaBlock *eb = &s->blocks[exit_blocks[ei]];
          for (uint32_t k = 0; k < eb->values.count; ++k) {
            SsaValue *w = &s->values[eb->values.items[k]];
            if (w->op != SO_PHI) break;
            if (!w->dead && w->reg >= 0 && w->reg < 64) exit_phi_mask |= UINT64_C(1) << (unsigned)w->reg;
          }
        }
        for (;;) {
          if (a->cache_count >= SSA_CACHES) break;
          int32_t best = -1;
          uint32_t best_uses = 0;
          for (uint32_t si = 0; si < spill_cand_count; ++si) {
            uint32_t id = spill_cands[si];
            uint32_t u = uses[id];
            if (!u || u < best_uses || (u == best_uses && best >= 0 && id >= (uint32_t)best)) continue;
            SsaValue *v = &s->values[id];
            bool remat_cand = v->slot < 0;
            if (member[v->block] && !remat_cand) {
              bool cached = false;
              for (uint32_t c = 0; c < a->cache_count && !cached; ++c) cached = a->caches[c].value == id;
              if (v->op != SO_PHI || v->block != header || !exits_closed || cached || cold_used[id]) continue;
            }
            best = (int32_t)id; best_uses = u;
          }
          if (best < 0) break;
          SsaValue *v = &s->values[best];
          bool floating = v->cls == SC_F64 || v->cls == SC_F32;
          bool carried = member[v->block] && v->slot >= 0;
          int chosen = -1;
          uint32_t evicted = UINT32_MAX;
          for (unsigned r = 0; r < 64 && chosen < 0; ++r) {
            if ((r >= X_XMM0) != floating || !ssa_allocatable_s(s, r)) continue;
            if (carried && ((exit_phi_mask >> r) & 1)) continue;
            if (ssa_cache_free(a, r, member, loop_blocks, loop_block_count, preheader, from, to, UINT32_MAX,
                               reg_live, reg_off, loop_clobber_mask))
              chosen = (int)r;
          }
          /* Or take the register of a value live through the loop and unused
             in it, when every exit is entered only from the loop. */
          for (uint32_t j = 0; j < a->n && chosen < 0 && exits_closed; ++j) {
            SsaBlock *block = &s->blocks[a->order[j]];
            for (uint32_t k = 0; k < block->values.count && chosen < 0; ++k) {
              uint32_t id = block->values.items[k];
              SsaValue *w = &s->values[id];
              if (w->dead || w->reg < 0 || (w->reg >= X_XMM0) != floating || uses[id] || cold_used[id] || w->cls != v->cls) continue;
              if (!(a->live[id].start < from && a->live[id].end > to) || member[w->block]) continue;
              if (carried && ((exit_phi_mask >> (unsigned)w->reg) & 1)) continue;
              if ((loop_clobber_mask >> (unsigned)w->reg) & 1) continue;
              bool busy = false;
              for (uint32_t c = 0; c < a->cache_count && !busy; ++c)
                busy = a->caches[c].value == id || a->caches[c].evicted == id;
              for (uint32_t q = 0; q < a->save_count && !busy; ++q) busy = a->saves[q].value == id;
              /* Nothing else may hold the register inside w's interval, as a
                 value filling a hole in it does (ssa_dead_over): the exits
                 restore w there. */
              for (uint32_t ri = reg_off[(unsigned)w->reg], re = reg_off[(unsigned)w->reg + 1]; ri < re && !busy; ++ri) {
                const SsaRegLive *x = &reg_live[ri];
                busy = x->id != id && x->start <= a->live[id].end && x->end >= a->live[id].start;
              }
              if (busy || !ssa_cache_free(a, (unsigned)w->reg, member, loop_blocks, loop_block_count, preheader, from, to, id,
                                          reg_live, reg_off, loop_clobber_mask)) continue;
              chosen = w->reg;
              evicted = id;
            }
          }
          uses[best] = 0;
          if (chosen < 0) continue;
          a->caches = ssa_grow(s, a->caches, &cache_capacity, a->cache_count + 1, sizeof(SsaCache));
          /* One row of block_count bytes per cache. */
          a->cache_member = ssa_grow(s, a->cache_member, &member_capacity, a->cache_count + 1, s->block_count);
          if (s->failed) break;
          a->caches[a->cache_count] = (SsaCache){(uint32_t)best, preheader, evicted, chosen,
                                                 evicted == UINT32_MAX ? -1 : (int32_t)a->spill_slots++, carried};
          uint8_t *row = &a->cache_member[(size_t)a->cache_count * s->block_count];
          for (uint32_t b = 0; b < s->block_count; ++b) row[b] = member[b] ? 1 : exit_block[b] ? 2 : 0;
          ++a->cache_count;
          if (chosen >= 0 && (ssa_callee_mask(s) >> chosen & 1))
            a->used_callee |= UINT64_C(1) << chosen;
        }
      }
      for (uint32_t ti = 0; ti < touched_count; ++ti) uses[touched[ti]] = 0;
      for (uint32_t mi = 0; mi < member_count; ++mi) member[work[mi]] = false;
      for (uint32_t ei = 0; ei < exit_block_count; ++ei) exit_block[exit_blocks[ei]] = false;
      for (uint32_t ci = 0; ci < cold_count; ++ci) cold_seen[cold_list[ci]] = false;
      for (uint32_t ci = 0; ci < cold_touched_count; ++ci) cold_used[cold_touched[ci]] = false;
    }
  }
}
