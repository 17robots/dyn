#include "ssa_internal.h"

/* ---- Target descriptors ---- */

/* Hardware register IDs: 0-31 general registers, 32-63 floating/vector
   registers (offset from SSA_FP_BASE). Each target supplies its register
   allocation orders, bitmasks, ABI location maps, and fixed-register clobber
   rules via a static SsaTarget descriptor. */
static const unsigned char ssa_gp_order[12] = {X_RAX, X_RCX, X_RDX, X_RSI, X_RDI, X_R8, X_R9,
                                               X_RBX, X_R12, X_R13, X_R14, X_R15};
static const unsigned char ssa_gp_order_rbp[13] = {X_RAX, X_RCX, X_RDX, X_RSI, X_RDI, X_R8, X_R9,
                                                   X_RBX, X_RBP, X_R12, X_R13, X_R14, X_R15};
static const unsigned char ssa_sysv_fp_order[13] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
static const unsigned char ssa_arguments[6] = {X_RDI, X_RSI, X_RDX, X_RCX, X_R8, X_R9};
/* AArch64: x14-x17 are emitter scratch, x18 is the platform register, x29 and
   x30 hold the frame; v29-v31 are floating scratch, and v8-v15 (callee
   saved) are not allocated. */
static const unsigned char a64_gp_order[24] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
                                               19, 20, 21, 22, 23, 24, 25, 26, 27, 28};
static const unsigned char a64_fp_order[21] = {0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28};
/* Microsoft x64: four callee-saved GP registers fit the caller's home area,
   where the prologue saves them; XMM3-XMM5 are emitter scratch, XMM0-XMM2 are
   caller-saved, and XMM6-XMM15 are callee-saved in 16-byte-aligned frame slots
   described by UWOP_SAVE_XMM128 unwind codes. */
static const unsigned char win64_gp_order[12] = {X_RAX, X_RCX, X_RDX, X_R8, X_R9, X_RSI, X_RDI, X_RBX, X_R12, X_R13, X_R14, X_R15};
static const unsigned char win64_fp_order[13] = {0, 1, 2, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
const unsigned char win64_home[4] = {X_RSI, X_RDI, X_RBX, X_R12};
/* RISC-V: a0-a7 and s1-s11 are allocated; t0-t6 are emitter scratch and s0
   is the frame pointer. Floating: ft0-ft7, fa0-fa7 and ft8; ft9-ft11 are scratch. */
static const unsigned char rv_gp_order[19] = {10, 11, 12, 13, 14, 15, 16, 17, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
static const unsigned char rv_fp_order[17] = {0, 1, 2, 3, 4, 5, 6, 7, 10, 11, 12, 13, 14, 15, 16, 17, 28};

static int x64_sysv_location_reg(int location) {
  if (location == SSA_RESULT_POINTER) return 8;
  if (location == SSA_TARGET) return X_RAX;
  if (location >= 8) return SSA_FP_BASE + location - 8;
  return ssa_arguments[location];
}
static int x64_win64_location_reg(int location) {
  static const unsigned char order[] = {X_RCX, X_RDX, X_R8, X_R9};
  if (location == SSA_RESULT_POINTER) return 8;
  if (location == SSA_TARGET) return X_RAX;
  return location >= 8 ? SSA_FP_BASE + location - 8 : order[location & 3];
}
static int a64_location_reg(int location) {
  if (location == SSA_RESULT_POINTER) return 8;
  if (location == SSA_TARGET) return 9;
  if (location >= 8) return SSA_FP_BASE + location - 8;
  return location;
}
static int rv64_location_reg(int location) {
  if (location == SSA_RESULT_POINTER) return 8;
  if (location == SSA_TARGET) return 28;
  return location >= 16 ? SSA_FP_BASE + 10 + location - 16
       : location >= 8  ? SSA_FP_BASE + 10 + location - 8
                        : 10 + location;
}

static int x64_result_reg(int64_t aux) {
  if (aux >= SSA_FP_BASE) return (int)aux;
  return aux == 0 ? X_RAX : aux == 1 ? X_RDX : X_RCX;
}
static int a64_result_reg(int64_t aux) { return (int)aux; }
static int rv64_result_reg(int64_t aux) {
  return aux >= SSA_FP_BASE ? (int)aux + 10 : 10 + (int)aux;
}

static uint64_t x64_op_clobbers(Ssa *s, const SsaValue *v) {
  switch (v->op) {
  case SO_VLOOP: return SSA_CALLER_SAVED;
  case SO_CALL: case SO_PANIC:
    return s->ctx->win64 ? WIN64_CALLER_SAVED : SSA_CALLER_SAVED;
  case SO_DIV: case SO_REM: case SO_MULH:
    return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RDX;
  case SO_MULO:
    return (ssa_aux2(s, v) || ssa_u64_pow2_mul(s, v, NULL, NULL)) ? 0 : (UINT64_C(1) << X_RAX | UINT64_C(1) << X_RDX);
  case SO_SHL: case SO_SHR: case SO_SAR: {
    uint64_t c;
    return ssa_is_const(s, v->b, &c) || s->ctx->bmi2 ? 0 : UINT64_C(1) << X_RCX;
  }
  case SO_COPYMEM:
    if (ssa_aux(s, v) <= 64 || (ssa_aux(s, v) <= 1024 && ssa_aux2(s, v) && !s->ctx->no_float))
      return UINT64_C(1) << X_RCX;
    return UINT64_C(1) << X_RCX | UINT64_C(1) << X_RSI | UINT64_C(1) << X_RDI;
  /* rep stosb (ssa_zero_memory): over 4096 bytes, or over 256 with
     --no-float, which has no 16-byte store loop. */
  case SO_ZEROMEM:
    return ssa_aux(s, v) > 4096 || (ssa_aux(s, v) > 256 && s->ctx->no_float)
         ? (UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDI) : 0;
  case SO_FILLMEM:
    return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDI;
  case SO_SUM:
    return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDX |
           UINT64_C(1) << X_R10 | UINT64_C(1) << X_R11 | (UINT64_C(7) << SSA_FP_BASE);
  case SO_AXPY:
  case SO_BYTE_COUNT:
    return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDX |
           UINT64_C(1) << X_R10 | UINT64_C(1) << X_R11;
  case SO_SVECTOR:
    return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDX |
           UINT64_C(1) << X_R8 | UINT64_C(1) << X_R9 | UINT64_C(1) << X_R10 | UINT64_C(1) << X_R11;
  case SO_COPYN:
    return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RSI |
           UINT64_C(1) << X_RDI | UINT64_C(1) << X_R11;
  case SO_SIMD:
    return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RCX | UINT64_C(1) << X_RDX;
  case SO_SIMD_CMP:
    return UINT64_C(1) << X_RAX | UINT64_C(1) << X_RDX;
  case SO_VOP: {
    int64_t op = ssa_aux2(s, v);
    DynType vt = (DynType)ssa_aux(s, v);
    if ((op == DYN_OP_NEG || op == 66 /* ABS */) && dyn_simd_is_float(vt))
      return UINT64_C(1) << X_RAX;
    if ((op == 64 /* MIN */ || op == 65 /* MAX */) && vt == DYN_TYPE_U32X4 && !s->ctx->sse41)
      return UINT64_C(1) << X_RAX;
    return 0;
  }
  default: return 0;
  }
}
static uint64_t a64_op_clobbers(Ssa *s, const SsaValue *v) {
  (void)s;
  switch (v->op) {
  case SO_CALL: case SO_PANIC: case SO_VLOOP: case SO_SVECTOR:
    return A64_CALLER_SAVED;
  default: return 0;
  }
}
static uint64_t rv64_op_clobbers(Ssa *s, const SsaValue *v) {
  (void)s;
  return (v->op == SO_CALL || v->op == SO_PANIC) ? RV_CALLER_SAVED : 0;
}

static const SsaTarget ssa_target_sysv_x64 = {
  .name = "x86_64-sysv",
  .gp_order = ssa_gp_order, .fp_order = ssa_sysv_fp_order,
  .gp_count = (uint8_t)sizeof(ssa_gp_order), .fp_count = (uint8_t)sizeof(ssa_sysv_fp_order),
  .div_hint = X_RAX, .rem_hint = X_RDX,
  .is_x64 = true, .is_32bit = false, .remat_symbols = true, .fp_contiguous = true,
  .allocatable_mask = UINT64_C(0x00001fff0000f3cf),
  .caller_saved = SSA_CALLER_SAVED,
  .callee_saved = (UINT64_C(1) << X_RBX) | (UINT64_C(1) << X_R12) | (UINT64_C(1) << X_R13) |
                  (UINT64_C(1) << X_R14) | (UINT64_C(1) << X_R15),
  .fast_gp_caller_mask = UINT64_C(0x03c7),
  .fast_gp_callee_mask = UINT64_C(0xf008),
  .v256_call_clobber_mask = 0,
  .op_clobbers = x64_op_clobbers,
  .location_reg = x64_sysv_location_reg,
  .result_reg = x64_result_reg,
};
static const SsaTarget ssa_target_sysv_x64_rbp = {
  .name = "x86_64-sysv-rbp",
  .gp_order = ssa_gp_order_rbp, .fp_order = ssa_sysv_fp_order,
  .gp_count = (uint8_t)sizeof(ssa_gp_order_rbp), .fp_count = (uint8_t)sizeof(ssa_sysv_fp_order),
  .div_hint = X_RAX, .rem_hint = X_RDX,
  .is_x64 = true, .is_32bit = false, .remat_symbols = true, .fp_contiguous = true,
  .allocatable_mask = UINT64_C(0x00001fff0000f3ef),
  .caller_saved = SSA_CALLER_SAVED,
  .callee_saved = (UINT64_C(1) << X_RBX) | (UINT64_C(1) << X_RBP) | (UINT64_C(1) << X_R12) |
                  (UINT64_C(1) << X_R13) | (UINT64_C(1) << X_R14) | (UINT64_C(1) << X_R15),
  .fast_gp_caller_mask = UINT64_C(0x03c7),
  .fast_gp_callee_mask = UINT64_C(0xf028),
  .v256_call_clobber_mask = 0,
  .op_clobbers = x64_op_clobbers,
  .location_reg = x64_sysv_location_reg,
  .result_reg = x64_result_reg,
};
static const SsaTarget ssa_target_win64_x64 = {
  .name = "x86_64-win64",
  .gp_order = win64_gp_order, .fp_order = win64_fp_order,
  .gp_count = (uint8_t)sizeof(win64_gp_order), .fp_count = (uint8_t)sizeof(win64_fp_order),
  .div_hint = X_RAX, .rem_hint = X_RDX,
  .is_x64 = true, .is_32bit = false, .remat_symbols = true, .fp_contiguous = false,
  .allocatable_mask = UINT64_C(0x0000ffc70000f3cf),
  .caller_saved = WIN64_CALLER_SAVED,
  .callee_saved = WIN64_CALLEE_SAVED,
  .fast_gp_caller_mask = 0, .fast_gp_callee_mask = 0,
  .v256_call_clobber_mask = UINT64_C(0x3ff) << (SSA_FP_BASE + 6),
  .op_clobbers = x64_op_clobbers,
  .location_reg = x64_win64_location_reg,
  .result_reg = x64_result_reg,
};
static const SsaTarget ssa_target_a64 = {
  .name = "aarch64",
  .gp_order = a64_gp_order, .fp_order = a64_fp_order,
  .gp_count = (uint8_t)sizeof(a64_gp_order), .fp_count = (uint8_t)sizeof(a64_fp_order),
  .div_hint = -1, .rem_hint = -1,
  .is_x64 = false, .is_32bit = false, .remat_symbols = false, .fp_contiguous = false,
  .allocatable_mask = UINT64_C(0x1fff00ff1ff83fff),
  .caller_saved = A64_CALLER_SAVED,
  .callee_saved = A64_CALLEE_SAVED,
  .fast_gp_caller_mask = 0, .fast_gp_callee_mask = 0,
  .v256_call_clobber_mask = 0,
  .op_clobbers = a64_op_clobbers,
  .location_reg = a64_location_reg,
  .result_reg = a64_result_reg,
};
static const SsaTarget ssa_target_winarm64 = {
  .name = "aarch64-win64",
  .gp_order = a64_gp_order, .fp_order = a64_fp_order,
  .gp_count = 14, .fp_count = (uint8_t)sizeof(a64_fp_order),
  .div_hint = -1, .rem_hint = -1,
  .is_x64 = false, .is_32bit = false, .remat_symbols = false, .fp_contiguous = false,
  .allocatable_mask = UINT64_C(0x1fff00ff00003fff),
  .caller_saved = A64_CALLER_SAVED,
  .callee_saved = A64_CALLEE_SAVED,
  .fast_gp_caller_mask = 0, .fast_gp_callee_mask = 0,
  .v256_call_clobber_mask = 0,
  .op_clobbers = a64_op_clobbers,
  .location_reg = a64_location_reg,
  .result_reg = a64_result_reg,
};
static const SsaTarget ssa_target_rv64 = {
  .name = "riscv64",
  .gp_order = rv_gp_order, .fp_order = rv_fp_order,
  .gp_count = (uint8_t)sizeof(rv_gp_order), .fp_count = (uint8_t)sizeof(rv_fp_order),
  .div_hint = -1, .rem_hint = -1,
  .is_x64 = false, .is_32bit = false, .remat_symbols = false, .fp_contiguous = false,
  .allocatable_mask = UINT64_C(0x1003fcff0ffffe00),
  .caller_saved = RV_CALLER_SAVED,
  .callee_saved = RV_CALLEE_SAVED,
  .fast_gp_caller_mask = 0, .fast_gp_callee_mask = 0,
  .v256_call_clobber_mask = 0,
  .op_clobbers = rv64_op_clobbers,
  .location_reg = rv64_location_reg,
  .result_reg = rv64_result_reg,
};
static const SsaTarget ssa_target_32 = {
  .name = "32bit",
  .gp_order = NULL, .fp_order = NULL, .gp_count = 0, .fp_count = 0,
  .div_hint = -1, .rem_hint = -1,
  .is_x64 = false, .is_32bit = true, .remat_symbols = false, .fp_contiguous = false,
  .allocatable_mask = 0, .caller_saved = 0, .callee_saved = 0,
  .fast_gp_caller_mask = 0, .fast_gp_callee_mask = 0,
  .v256_call_clobber_mask = 0,
  .op_clobbers = rv64_op_clobbers,
  .location_reg = x64_sysv_location_reg,
  .result_reg = x64_result_reg,
};

const SsaTarget *ssa_target_for_ctx(const BackendContext *ctx, bool use_rsp) {
  if (ctx->rv32 || ctx->t32) return &ssa_target_32;
  if (ctx->a64) return ctx->winarm64 ? &ssa_target_winarm64 : &ssa_target_a64;
  if (ctx->rv64) return &ssa_target_rv64;
  if (ctx->win64) return &ssa_target_win64_x64;
  return use_rsp ? &ssa_target_sysv_x64_rbp : &ssa_target_sysv_x64;
}

/* ---- Register allocation ---- */

/* Register an argument location names on this target. */
int ssa_location_register(const BackendContext *ctx, int location) {
  return ssa_target_for_ctx(ctx, false)->location_reg(location);
}
uint64_t ssa_caller_saved(const BackendContext *ctx) {
  return ssa_target_for_ctx(ctx, false)->caller_saved;
}
/* Hardware register of result part aux: 0 and 1 the integer result
   registers, SSA_FP_BASE + n floating result register n. */
int ssa_result_register(const BackendContext *ctx, int64_t aux) {
  return ssa_target_for_ctx(ctx, false)->result_reg(aux);
}
/* Whether a value occupies a register or slot (constants and frame
   addresses are rematerialized at each use). */
bool ssa_located(const Ssa *s, const SsaValue *v) {
  bool constant = v->op == SO_CONST && v->cls == SC_INT && !v->retain_constant;
  return !v->dead && v->cls != SC_NONE && !constant && !ssa_remat_sym(s, v) && v->op != SO_FRAME &&
         !ssa_remat_frame_lea(s, v, NULL) && !v->fused;
}
static uint64_t ssa_clobbers(Ssa *s, const SsaValue *v) {
  if (v->op == SO_ASM) return s->asm_blocks[ssa_aux(s, v)].clobbers;
  return ssa_target_desc(s)->op_clobbers(s, v);
}
static inline uint64_t ssa_clobbers_fast(Ssa *s, const SsaValue *v) {
  return ssa_op_may_clobber(v->op) ? ssa_clobbers(s, v) : 0;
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
  SSA_FOR_VAL(s, b, user_i) {
    uint32_t user = (uint32_t)user_i;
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
  /* Target-specific extra call clobber mask for 256-bit vectors (e.g. Win64
     YMM6-YMM15 upper 128 bits are volatile and cleared by vzeroupper). */
  uint64_t v256_clob = ssa_target_desc(a->s)->v256_call_clobber_mask;
  if (v256_clob && ((v256_clob >> reg) & 1) &&
      id != UINT32_MAX && a->s->values[id].cls == SC_V256) {
    uint8_t op = a->s->values[a->clobbers[i].value].op;
    if (op == SO_CALL || op == SO_PANIC) return true;
  }
  return false;
}
/* Whether clobber i takes reg from value id. */
static bool ssa_dead_over_at(SsaAlloc *a, uint32_t w, uint32_t from, uint32_t to, uint32_t hint_block);
static bool ssa_dead_at_clobber(SsaAlloc *a, uint32_t id, uint32_t clobber_idx) {
  if (!a->dead_call_cache && a->clobber_count) {
    a->dead_call_cache = ssa_keep_zero(a->s, (size_t)a->clobber_count);
    a->dead_call_id = UINT32_MAX;
  }
  uint32_t cpos = a->clobbers[clobber_idx].position;
  uint32_t cblk = a->clobbers[clobber_idx].block;
  if (a->dead_call_cache) {
    if (a->dead_call_id != id) {
      memset(a->dead_call_cache, 0, (size_t)a->clobber_count);
      a->dead_call_id = id;
    }
    uint8_t cached = a->dead_call_cache[clobber_idx];
    if (cached) return cached == 1;
    bool dead = ssa_dead_over_at(a, id, cpos, cpos, cblk);
    a->dead_call_cache[clobber_idx] = dead ? 1u : 2u;
    return dead;
  }
  return ssa_dead_over_at(a, id, cpos, cpos, cblk);
}
static bool ssa_clobber_hits(SsaAlloc *a, uint32_t i, unsigned reg, uint32_t id) {
  if (!ssa_clobber_reg_hit(a, i, reg, id)) return false;
  SsaBlock *b = &a->s->blocks[a->clobbers[i].block];
  if (b->kind == SB_EXIT && id != UINT32_MAX &&
      !ssa_used_from(a, a->clobbers[i].block, a->clobbers[i].position, id))
    return false;
  if (id != UINT32_MAX && a->block_start && a->block_end && a->n <= 2048) {
    uint8_t op = a->s->values[a->clobbers[i].value].op;
    if ((op == SO_CALL || op == SO_PANIC) && ssa_dead_at_clobber(a, id, i))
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
      if ((op == SO_CALL || op == SO_PANIC) && ssa_dead_at_clobber(a, id, i))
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
    SSA_FOR_VAL(s, block, vid_i) {
      uint32_t vid = (uint32_t)vid_i;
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
    int32_t cur_v = block->first_val;
    for (bool term = false; !term; ) {
      int32_t operands[SSA_MAX_OPERANDS]; uint32_t count = 0, at;
      int32_t phi = -1;
      if (cur_v >= 0) {
        uint32_t id = (uint32_t)cur_v;
        cur_v = s->val_links[cur_v].next;
        const SsaValue *v = &s->values[id];
        uint8_t vop = v->op;
        if (vop == SO_PHI || vop == SO_ASM) {
          if (ssa_val_count(s, v) > SSA_MAX_OPERANDS) { SSA_GIVE_UP(s); return false; }
          const uint32_t *list = &s->lists[ssa_val_list(s, v)];
          for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) operands[j] = (int32_t)list[j];
          count = ssa_val_count(s, v);
        } else if (vop == SO_CALL) {
          if (ssa_val_count(s, v) > SSA_MAX_OPERANDS) { SSA_GIVE_UP(s); return false; }
          const uint32_t *list = &s->lists[ssa_val_list(s, v)];
          for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) operands[j] = (int32_t)list[3 * j];
          count = ssa_val_count(s, v);
        } else if (!ssa_op_has_no_args(vop)) {
          if (v->a >= 0) operands[count++] = v->a;
          if (v->b >= 0) operands[count++] = v->b;
          if (v->c >= 0) operands[count++] = v->c;
        }
        at = a->live[id].start;
        if (vop == SO_PHI) phi = (int32_t)id;
        if (v->fused) at = a->block_end[b];
      } else {
        term = true;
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
  case SO_SAR: case SO_NEG: case SO_NOT: case SO_BSWAP: case SO_BITOP: case SO_EXT: case SO_LEA:
  case SO_FADD: case SO_FSUB: case SO_FMUL: case SO_FDIV: case SO_FNEG: return !v->dead;
  case SO_VOP: return !v->dead && v->cls == SC_V128;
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
    int32_t at = (int32_t)s->lists[ssa_val_list(s, v) + (uint32_t)info->input[hole]];
    for (unsigned depth = 0; depth < 8 && at >= 0; ++depth) {
      const SsaValue *x = &s->values[at];
      if (x->op == SO_PARAM) return ssa_location_register(s->ctx, (int)ssa_aux(s, x));
      if (x->op == SO_COPY || (x->op == SO_EXT && x->a >= 0 && a->live[x->a].end == a->live[at].start)) { at = x->a; continue; }
      if (x->op == SO_PHI && ssa_val_count(s, x)) {
        int32_t first = (int32_t)s->lists[ssa_val_list(s, x)];
        bool same = true;
        for (uint32_t p = 1; p < ssa_val_count(s, x); ++p) same = same && (int32_t)s->lists[ssa_val_list(s, x) + p] == first;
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
    SSA_FOR_VAL(s, block, asm_vid) {
      SsaValue *v = &s->values[asm_vid];
      if (v->dead || v->op != SO_ASM) continue;
      struct SsaAsm *info = &s->asm_blocks[ssa_aux(s, v)];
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
      for (int32_t oid_i = s->val_links[asm_vid].next; oid_i >= 0; oid_i = s->val_links[oid_i].next) {
        uint32_t id = (uint32_t)oid_i;
        if (s->values[id].op != SO_ASM_OUT || s->values[id].a != asm_vid) break;
        for (uint32_t h = 0; h < holes; ++h)
          if (info->leader[h] >= 0 && info->values[h].reg == ssa_aux(s, &s->values[id])) output[info->leader[h]] = (int32_t)id;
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
        if (output[h] >= 0) ssa_set_aux(s, &s->values[output[h]], chosen[h]);
      if (info->call) clobbers |= ssa_caller_saved(s->ctx);
      info->clobbers = clobbers;
      /* ssa_intervals recorded the builder's registers; the allocator must
         see the ones chosen here, or a value may live in a register this
         block now writes (a parameter's arrival register, say). */
      for (uint32_t c = 0; c < a->clobber_count; ++c)
        if (a->clobbers[c].value == (uint32_t)asm_vid) a->clobbers[c].mask = clobbers;
    }
  }
}
void ssa_hints(SsaAlloc *a) {
  Ssa *s = a->s;
  const SsaTarget *target = ssa_target_desc(s);
  SsaLive *live = a->live;
  ssa_asm_assign(a);
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    SSA_FOR_VAL(s, block, vid_i) {
      uint32_t id = (uint32_t)vid_i;
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      switch (v->op) {
      case SO_PHI:
        for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
          int32_t op = (int32_t)s->lists[ssa_val_list(s, v) + p];
          SsaValue *o = &s->values[op];
          if (o->op == SO_CONST || o->op == SO_FRAME || ssa_remat_frame_lea(s, o, NULL) || ssa_remat_sym(s, o)) continue;
          if (live[op].start < live[id].start) {
            if (live[id].hint == -1 || (o->op == SO_PHI && s->values[live[id].hint].op != SO_PHI)) live[id].hint = op;
          } else if (live[op].hint == -1) live[op].hint = (int32_t)id;
        }
        break;
      case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR: case SO_SHL: case SO_SHR:
      case SO_SAR: case SO_NEG: case SO_NOT: case SO_BSWAP: case SO_BITOP: case SO_EXT: case SO_ADDO: case SO_SUBO: case SO_FADD: case SO_FSUB:
      case SO_FMUL: case SO_FDIV: case SO_FNEG: case SO_MATH: case SO_LEA: case SO_VPAIR: case SO_VPACK: case SO_VOP:
        if (live[id].hint == -1 && (v->op != SO_VOP || v->cls == SC_V128)) {
          if (v->a >= 0 && s->values[v->a].cls == v->cls && s->values[v->a].op != SO_CONST && s->values[v->a].op != SO_FRAME &&
              !ssa_remat_sym(s, &s->values[v->a]) && live[v->a].end == live[id].start)
            live[id].hint = v->a;
          else if (ssa_op_is_commutative(v->op) && v->b >= 0 && s->values[v->b].cls == v->cls && s->values[v->b].op != SO_CONST &&
                   s->values[v->b].op != SO_FRAME && !ssa_remat_sym(s, &s->values[v->b]) &&
                   live[v->b].end == live[id].start)
            live[id].hint = v->b;
          else if (((v->op == SO_MATH && ssa_aux(s, v) == DYN_MATH_INTRINSIC_FMA) ||
                    (v->op == SO_VOP && v->cls == SC_V128 && (ssa_aux2(s, v) & 0xff) == 64 + 9)) &&
                   v->c >= 0 && s->values[v->c].cls == v->cls && s->values[v->c].op != SO_CONST &&
                   s->values[v->c].op != SO_FRAME && !ssa_remat_sym(s, &s->values[v->c]) &&
                   live[v->c].end == live[id].start)
            live[id].hint = v->c;
        }
        break;
      case SO_SELECT:
        if (live[id].hint == -1) {
          if (v->c >= 0 && s->values[v->c].op != SO_CONST && s->values[v->c].op != SO_FRAME &&
              !ssa_remat_sym(s, &s->values[v->c]) && live[v->c].end == live[id].start)
            live[id].hint = v->c;
          else if (v->b >= 0 && s->values[v->b].op != SO_CONST && s->values[v->b].op != SO_FRAME &&
                   !ssa_remat_sym(s, &s->values[v->b]) && live[v->b].end == live[id].start)
            live[id].hint = v->b;
        }
        break;
      case SO_PARAM:
        live[id].hint = -2 - ssa_location_register(s->ctx, (int)ssa_aux(s, v));
        break;
      case SO_RESULT: if (ssa_aux(s, v) < X_X87) live[id].hint = -2 - ssa_result_register(s->ctx, ssa_aux(s, v)); break;
      case SO_ASM:
        for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
          int32_t op = (int32_t)s->lists[ssa_val_list(s, v) + p];
          SsaValue *o = &s->values[op];
          if (live[op].hint != -1 || live[op].end != live[id].start || o->op == SO_CONST || o->op == SO_FRAME || ssa_remat_sym(s, o)) continue;
          live[op].hint = -2 - (int32_t)s->asm_blocks[ssa_aux(s, v)].input_reg[p];
        }
        break;
      case SO_ASM_OUT: live[id].hint = -2 - (int32_t)ssa_aux(s, v); break;
      case SO_DIV: if (target->div_hint >= 0) live[id].hint = -2 - target->div_hint; break;
      case SO_MULH: if (target->rem_hint >= 0) live[id].hint = -2 - target->rem_hint; break;
      case SO_REM: if (target->rem_hint >= 0) live[id].hint = -2 - target->rem_hint; break;
      case SO_CALL:
        for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
          int32_t op = (int32_t)s->lists[ssa_val_list(s, v) + 3 * p], location = (int32_t)s->lists[ssa_val_list(s, v) + 3 * p + 1];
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
        live[block->control].hint = -2 - target->result_reg(r->cls == SC_F64 || r->cls == SC_F32 ? SSA_FP_BASE : 0);
    }
  }
  /* A phi's next value is often a short two-address chain, such as
     `at = (at + 1) & mask`: (at + 1) dies into the AND that the phi takes
     along its back edge. The whole chain prefers the phi's register, so the
     phi's hole may begin at the chain's first value (ssa_phi_chain). */
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    SSA_FOR_VAL(s, block, vid_i) {
      uint32_t id = (uint32_t)vid_i;
      SsaValue *p = &s->values[id];
      if (p->op != SO_PHI || p->dead) continue;
      for (uint32_t j = 0; j < ssa_val_count(s, p); ++j) {
        int32_t at = (int32_t)s->lists[ssa_val_list(s, p) + j];
        for (unsigned depth = 0; depth < 4 && at >= 0; ++depth) {
          SsaValue *v = &s->values[at];
          if (live[at].hint != (int32_t)id || !ssa_two_address(v)) break;
          int32_t prev = -1;
          if (v->a >= 0 && v->a != (int32_t)id && live[v->a].hint == -1 &&
              ssa_two_address(&s->values[v->a]) && live[v->a].end == live[at].start &&
              s->values[v->a].block == v->block)
            prev = v->a;
          else if (ssa_op_is_commutative(v->op) && v->b >= 0 && v->b != (int32_t)id && live[v->b].hint == -1 &&
                   ssa_two_address(&s->values[v->b]) && live[v->b].end == live[at].start &&
                   s->values[v->b].block == v->block)
            prev = v->b;
          if (prev < 0) break;
          live[prev].hint = (int32_t)id;
          at = prev;
        }
      }
      /* Conditional update inside a loop: `p = phi(init, q)` where `q = phi(p, upd)`.
         Hint `upd` to `p` so both `upd` and `q` can coalesce into `p`'s register. */
      for (uint32_t j = 0; j < ssa_val_count(s, p); ++j) {
        uint32_t qid = s->lists[ssa_val_list(s, p) + j];
        SsaValue *q = &s->values[qid];
        if (q->op != SO_PHI || q->dead || live[qid].hint != (int32_t)id) continue;
        for (uint32_t m = 0; m < ssa_val_count(s, q); ++m) {
          uint32_t op = s->lists[ssa_val_list(s, q) + m];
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
static inline bool ssa_allocatable_s(const Ssa *s, unsigned reg) {
  return ssa_target_allocatable(ssa_target_desc(s), reg);
}
static inline uint64_t ssa_callee_mask(const Ssa *s) {
  return ssa_target_desc(s)->callee_saved;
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
    SSA_FOR_VAL(s, b, vid_i) {
      const SsaValue *v = &s->values[vid_i];
      if (v->dead) continue;
      if (v->op == SO_VLOOP || v->op == SO_SUM || v->op == SO_AXPY ||
          v->op == SO_SVECTOR || v->op == SO_VECTOR)
        return false;
    }
  }
  return true;
}
/* qsort has no context argument in C11; emission is single-threaded per context. */
static DYN_THREAD_LOCAL SsaLive *ssa_sort_live;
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
       register when every incoming operand is either already in `p->reg` (zero
       moves), or arrives along an unconditional edge where `phi` is dead and
       not read by another phi in `v->block` (so the edge move into `p->reg`
       cannot clobber a live `phi`). */
    SsaBlock *vb = &s->blocks[v->block];
    if (vb->preds.count != ssa_val_count(s, v)) return false;
    bool any_same = false;
    for (uint32_t m = 0; m < ssa_val_count(s, v); ++m) {
      uint32_t op = s->lists[ssa_val_list(s, v) + m];
      if (op == phi) { any_same = true; continue; }
      if (ssa_reg(s, op) == ssa_reg(s, phi) && !(saved && saved[op])) {
        any_same = true;
        continue;
      }
      uint32_t pred_id = vb->preds.items[m];
      SsaBlock *pred = &s->blocks[pred_id];
      if (pred->kind != SB_PLAIN || pred->succ[0] != v->block) return false;
      bool other_reads_phi = false;
      SSA_FOR_VAL(s, vb, pid_i) {
        SsaValue *pv = &s->values[pid_i];
        if (pv->op != SO_PHI) break;
        if ((uint32_t)pid_i == id || pv->dead) continue;
        if (m < ssa_val_count(s, pv) && s->lists[ssa_val_list(s, pv) + m] == phi) {
          other_reads_phi = true;
          break;
        }
      }
      if (other_reads_phi) return false;
      if (!ssa_dead_over(a, phi, a->block_end[pred_id], a->block_end[pred_id])) return false;
    }
    if (!any_same) return false;
  }
  SsaBlock *header = &s->blocks[p->block];
  /* id is the back-edge operand, a two-address chain into it, or feeds a merge
     phi that is the back-edge operand (e.g. `if cond { x += 1 }`). */
  uint32_t operand = id;
  bool reached = false;
  for (unsigned depth = 0; depth < 4; ++depth) {
    for (uint32_t j = 0; j < ssa_val_count(s, p); ++j)
      if (s->lists[ssa_val_list(s, p) + j] == operand) { reached = true; break; }
    if (reached) break;
    SsaBlock *block = &s->blocks[s->values[operand].block];
    uint32_t next = UINT32_MAX;
    SSA_FOR_VAL(s, block, uk_i) {
      uint32_t uk = (uint32_t)uk_i;
      SsaValue *u = &s->values[uk];
      bool feeds = u->a == (int32_t)operand || (ssa_op_is_commutative(u->op) && u->b == (int32_t)operand);
      if (ssa_two_address(u) && feeds && a->live[uk].hint == (int32_t)phi && a->live[uk].start == a->live[operand].end) {
        next = uk;
        break;
      }
    }
    if (next == UINT32_MAX) {
      /* Check if `operand` feeds a merge SO_PHI `q` that is a back-edge operand of `phi`. */
      for (uint32_t j = 0; j < ssa_val_count(s, p) && next == UINT32_MAX; ++j) {
        uint32_t qid = s->lists[ssa_val_list(s, p) + j];
        SsaValue *q = &s->values[qid];
        if (q->op != SO_PHI || q->dead || a->live[qid].hint != (int32_t)phi) continue;
        for (uint32_t m = 0; m < ssa_val_count(s, q); ++m)
          if (s->lists[ssa_val_list(s, q) + m] == operand) { next = qid; break; }
      }
    }
    if (next == UINT32_MAX) return false;
    operand = next;
  }
  if (!reached) {
    for (uint32_t j = 0; j < ssa_val_count(s, p); ++j)
      if (s->lists[ssa_val_list(s, p) + j] == operand) { reached = true; break; }
    if (!reached) return false;
  }
  uint32_t latch = UINT32_MAX;
  for (uint32_t j = 0; j < ssa_val_count(s, p); ++j)
    if (s->lists[ssa_val_list(s, p) + j] == operand) {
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
    int32_t cur_v = block->first_val;
    for (bool term = false; !term; ) {
      int32_t operands[SSA_MAX_OPERANDS]; uint32_t count = 0; bool is_phi = false; uint32_t at = a->block_end[b];
      if (cur_v >= 0) {
        uint32_t user = (uint32_t)cur_v;
        cur_v = s->val_links[cur_v].next;
        SsaValue *u = &s->values[user];
        if (u->dead) continue;
        uint32_t c = ssa_operands(s, user, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t j = 0; j < c; ++j) operands[count++] = *ssa_slots[j];
        is_phi = u->op == SO_PHI;
        at = u->fused ? a->block_end[b] : a->live[user].start;
        if ((u->op == SO_CALL || u->op == SO_PANIC) && u->cond) at = a->live[user].start + 1;
      } else {
        term = true;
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
    if (ssa_clobber_hits(a, c, (unsigned)ssa_reg(s, phi), phi)) return false;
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
  uint32_t *max_pos = ssa_keep_zero(s, (size_t)(vc ? vc : 1) * sizeof(uint32_t));
  uint8_t *has_other_blk = ssa_keep_zero(s, (size_t)(vc ? vc : 1));
  uint32_t *used = ssa_keep_zero(s, (size_t)(bc + 1) * sizeof(uint32_t));
  uint32_t *seen = ssa_keep_zero(s, (size_t)(bc + 1) * sizeof(uint32_t));
  uint32_t *work = ssa_keep(s, (size_t)(bc + 1) * sizeof(uint32_t));
  if (!off || !max_pos || !has_other_blk || !used || !seen || !work) return false;
  for (uint32_t i = 0; i < a->n; ++i) {
    uint32_t b = a->order[i];
    SsaBlock *block = &s->blocks[b];
    SSA_FOR_VAL(s, block, vid_i) {
      uint32_t id = (uint32_t)vid_i;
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
    SSA_FOR_VAL(s, block, vid_i) {
      uint32_t id = (uint32_t)vid_i;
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
        if (position > max_pos[op]) max_pos[op] = position;
        if (user != s->values[op].block) has_other_blk[op] = 1;
      }
    }
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    uint32_t bend = a->block_end[b];
    for (unsigned j = 0; j < 4; ++j)
      if (controls[j] >= 0) {
        int32_t op = controls[j];
        uses[cur[op]++] = (SsaDeadUse){b, bend};
        if (bend > max_pos[op]) max_pos[op] = bend;
        if (b != s->values[op].block) has_other_blk[op] = 1;
      }
  }
  ssa_rewind(s, cur_mark);
  a->dead_use_off = off;
  a->dead_uses = uses;
  a->dead_max_pos = max_pos;
  a->dead_has_other_blk = has_other_blk;
  a->dead_used = used;
  a->dead_seen = seen;
  a->dead_work = work;
  a->dead_stamp = 0;
  a->dead_cached_w = UINT32_MAX;
  a->dead_has_other = false;
  return true;
}
static bool ssa_dead_over_at(SsaAlloc *a, uint32_t w, uint32_t from, uint32_t to, uint32_t hint_block) {
  Ssa *s = a->s;
  if (s->block_count > 4096) return false;
  if (!a->dead_indexed) ssa_dead_index(a);
  if (!a->dead_use_off) return false;
  const SsaDeadUse *uses = a->dead_uses;
  if (!a->dead_has_other_blk[w]) {
    if (from >= a->dead_max_pos[w]) return true;
    for (uint32_t k = a->dead_use_off[w], kend = a->dead_use_off[w + 1]; k < kend; ++k) {
      uint32_t user = uses[k].block, position = uses[k].pos;
      if (position > from && position <= to) return false;
      if (position > to && a->block_start[user] <= to) return false;
    }
    return true;
  }
  uint32_t *live_out = a->dead_used;
  uint32_t stamp = a->dead_stamp;
  if (a->dead_cached_w == w && hint_block != UINT32_MAX && live_out[hint_block] == stamp)
    return false;
  uint32_t home = s->values[w].block;
  for (uint32_t k = a->dead_use_off[w], kend = a->dead_use_off[w + 1]; k < kend; ++k) {
    uint32_t user = uses[k].block, position = uses[k].pos;
    /* The value itself may read w at its start, before it writes. */
    if (position > from && position <= to) return false;
    /* A use after the range, in a block the range covers, still reads w. */
    if (position > to && a->block_start[user] <= to) return false;
  }
  /* Backward DFS from w's non-home use blocks stopping at home computes
     exact live-out blocks for w once and caches them across queries for w. */
  if (a->dead_cached_w != w) {
    a->dead_cached_w = w;
    stamp = ++a->dead_stamp;
    if (!stamp) {
      memset(a->dead_used, 0, (size_t)(s->block_count + 1) * sizeof(uint32_t));
      memset(a->dead_seen, 0, (size_t)(s->block_count + 1) * sizeof(uint32_t));
      stamp = a->dead_stamp = 1;
    }
    uint32_t *reach_use = a->dead_seen, *work = a->dead_work;
    uint32_t top = 0;
    for (uint32_t k = a->dead_use_off[w], kend = a->dead_use_off[w + 1]; k < kend; ++k) {
      uint32_t user = uses[k].block;
      if (user != home && reach_use[user] != stamp) {
        reach_use[user] = stamp;
        work[top++] = user;
      }
    }
    a->dead_has_other = top > 0;
    while (top) {
      uint32_t x = work[--top];
      SsaBlock *xb = &s->blocks[x];
      for (uint32_t j = 0; j < xb->preds.count; ++j) {
        uint32_t p = xb->preds.items[j];
        if (p >= s->block_count) continue;
        live_out[p] = stamp;
        if (p != home && reach_use[p] != stamp) {
          reach_use[p] = stamp;
          work[top++] = p;
        }
      }
    }
  }
  /* If all uses of w live in home, no successor path can reach a non-home use. */
  if (!a->dead_has_other) return true;
  if (hint_block != UINT32_MAX) {
    return live_out[hint_block] != stamp;
  }
  uint32_t lo = 0, hi = a->n;
  while (lo < hi) {
    uint32_t mid = lo + (hi - lo) / 2;
    if (a->block_end[a->order[mid]] < from) lo = mid + 1; else hi = mid;
  }
  for (uint32_t i = lo; i < a->n; ++i) {
    uint32_t b = a->order[i];
    if (a->block_start[b] > to) break;
    if (live_out[b] == stamp) return false;
  }
  return true;
}
static bool ssa_dead_over(SsaAlloc *a, uint32_t w, uint32_t from, uint32_t to) {
  return ssa_dead_over_at(a, w, from, to, UINT32_MAX);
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
  if (!ssa_init_alloc_arrays(s)) return false;
  int8_t *vreg = s->val_reg;
  int32_t *vslot = s->val_slot;
  uint32_t *list = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t)), count = 0;
  uint32_t *active = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t)), actives = 0;
  uint64_t *weight = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(uint64_t)));
  bool *saved = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(bool)));
  bool *has_hot_use = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(bool)));
  /* shares[v]: the phi whose register v holds through that phi's hole, plus one. */
  uint32_t *shares = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(uint32_t)));
  bool *prefer_callee = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(bool)));
  if (!list || !active || !weight || !saved || !has_hot_use || !shares || !prefer_callee) {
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
    SSA_FOR_VAL(s, b, vid_i) {
      uint32_t id = (uint32_t)vid_i;
      const SsaValue *v = &s->values[id];
      if (v->dead) continue;
      uint8_t vop = v->op;
      if (ssa_op_has_no_args(vop)) continue;
      if (vop == SO_PHI || vop == SO_ASM) {
        const uint32_t *list = &s->lists[ssa_val_list(s, v)];
        for (uint32_t j = 0; j < ssa_val_count(s, v); ++j)
          if ((int32_t)list[j] >= 0) { weight[list[j]] += cost; if (bhot) has_hot_use[list[j]] = true; }
      } else if (vop == SO_CALL) {
        const uint32_t *list = &s->lists[ssa_val_list(s, v)];
        for (uint32_t j = 0; j < ssa_val_count(s, v); ++j)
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
    SSA_FOR_VAL(s, block, vid_i) {
      uint32_t id = (uint32_t)vid_i;
      SsaValue *v = &s->values[id];
      vreg[id] = -1; vslot[id] = -1;
      if (ssa_located(s, v)) list[count++] = id;
    }
  }
  SsaLive *live = a->live;
  /* A value that dies directly into a call-crossing phi prefers a callee-saved
     register so the phi inherits it with zero entry copy and no extra saves. */
  {
    const SsaTarget *t = ssa_target_desc(s);
    uint64_t caller_mask = t->caller_saved;
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t pid = list[i];
      SsaValue *pv = &s->values[pid];
      if (pv->op != SO_PHI || ssa_float_class(pv->cls)) continue;
      int32_t h = live[pid].hint;
      if (h < 0 || live[h].start >= live[pid].start || live[h].end > live[pid].start) continue;
      if (t->gp_count > 0 && ((caller_mask >> t->gp_order[0]) & 1) &&
          ssa_clobbered(a, t->gp_order[0], live[pid].start, live[pid].end, pid))
        prefer_callee[h] = true;
    }
  }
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
      if (live[aid].end < vl.start || (live[aid].end == vl.start && v->op != SO_PHI)) {
        int wr = vreg[aid];
        if (wr >= 0 && owner[wr] == aid) {
          /* The phi whose hole this value filled has the register back. */
          uint32_t back = shares[aid] ? shares[aid] - 1 : UINT32_MAX;
          while (back != UINT32_MAX && !(vreg[back] == wr && live[back].end > vl.start))
            back = shares[back] ? shares[back] - 1 : UINT32_MAX;
          owner[wr] = back;
        }
      }
      else active[kept++] = aid;
    }
    actives = kept;
    bool floating = ssa_float_class(v->cls);
    int chosen = -1;
    /* Hints: >= 0 another value's register, <= -2 register -2 - hint. */
    int want = vl.hint >= 0 ? (int)vreg[vl.hint] : vl.hint <= -2 ? -2 - vl.hint : -1;
    if (want >= 0 && !ssa_allocatable_s(s, (unsigned)want)) want = -1;
    if (want >= 0 && (want >= SSA_FP_BASE) == floating && owner[want] == UINT32_MAX &&
        !ssa_clobbered(a, (unsigned)want, vl.start, vl.end, id))
      chosen = want;
    /* The back-edge operand of a phi may fill the phi's hole. */
    if (chosen < 0 && want >= 0 && vl.hint >= 0 && owner[want] == (uint32_t)vl.hint && !saved[vl.hint] &&
        (want >= SSA_FP_BASE) == floating && !ssa_clobbered(a, (unsigned)want, vl.start, vl.end, id) &&
        ssa_phi_hole(a, (uint32_t)vl.hint, id, saved)) {
      chosen = want;
      shares[id] = (uint32_t)vl.hint + 1;
    }
    /* The register's owner (and any outer owners in a nested hole chain) may
       be dead where this value lives: share it, and hand it back when this
       value ends. A nested loop phi may also take the hole when every non-owner
       incoming operand comes from a backedge inside [vl.start, vl.end] (e.g.
       a shared accumulator threaded through nested loops). */
    if (chosen < 0 && want >= 0 && (want >= SSA_FP_BASE) == floating && owner[want] != UINT32_MAX &&
        owner[want] != id && !ssa_clobbered(a, (unsigned)want, vl.start, vl.end, id)) {
      uint32_t own = owner[want];
      bool ok = true;
      unsigned chain = 0;
      for (uint32_t anc = own; anc != UINT32_MAX; ) {
        if (++chain > 16 || anc == id || saved[anc] || vreg[anc] != want ||
            !ssa_dead_over(a, anc, vl.start, vl.end)) {
          ok = false;
          break;
        }
        anc = shares[anc] ? shares[anc] - 1 : UINT32_MAX;
      }
      if (ok && v->op == SO_PHI) {
        SsaBlock *vb = &s->blocks[v->block];
        bool has_own_edge = false;
        if (vb->preds.count != ssa_val_count(s, v)) ok = false;
        for (uint32_t m = 0; ok && m < ssa_val_count(s, v); ++m) {
          uint32_t op = s->lists[ssa_val_list(s, v) + m];
          if (op == own) { has_own_edge = true; continue; }
          uint32_t pred_id = vb->preds.items[m];
          if (a->block_end[pred_id] < vl.start || a->block_end[pred_id] > vl.end) ok = false;
        }
        if (ok && !has_own_edge) ok = false;
        if (ok) {
          SSA_FOR_VAL(s, vb, pid_i) {
            SsaValue *pv = &s->values[pid_i];
            if (pv->op != SO_PHI) break;
            if ((uint32_t)pid_i == id || pv->dead) continue;
            for (uint32_t m = 0; m < ssa_val_count(s, pv); ++m)
              if (s->lists[ssa_val_list(s, pv) + m] == own) { ok = false; break; }
            if (!ok) break;
          }
        }
      }
      if (ok) {
        chosen = want;
        shares[id] = own + 1;
      }
    }
    if (chosen >= 0) {}
    else if (floating) {
      const SsaTarget *t = ssa_target_desc(s);
      for (unsigned j = 0; j < t->fp_count && chosen < 0; ++j) {
        unsigned r = SSA_FP_BASE + t->fp_order[j];
        if (owner[r] == UINT32_MAX && !ssa_clobbered(a, r, vl.start, vl.end, id)) chosen = (int)r;
      }
    } else {
      const SsaTarget *t = ssa_target_desc(s);
      if (prefer_callee[id]) {
        uint64_t cm = t->callee_saved;
        for (unsigned j = 0; j < t->gp_count && chosen < 0; ++j) {
          unsigned r = t->gp_order[j];
          if (((cm >> r) & 1) && owner[r] == UINT32_MAX && !ssa_clobbered(a, r, vl.start, vl.end, id))
            chosen = (int)r;
        }
      }
      for (unsigned j = 0; j < t->gp_count && chosen < 0; ++j) {
        unsigned r = t->gp_order[j];
        if (owner[r] == UINT32_MAX && !ssa_clobbered(a, r, vl.start, vl.end, id)) chosen = (int)r;
      }
    }
    if (chosen < 0 && v->op != SO_PHI && a->block_start && a->block_end && a->n <= 512 && ssa_pass_on("hole_share")) {
      /* Generalized dead-hole sharing: reuse any register whose active owner
         is dead across [vl.start, vl.end] before paying call saves or spills. */
      const SsaTarget *t = ssa_target_desc(s);
      const unsigned char *regs = floating ? t->fp_order : t->gp_order;
      unsigned rcount = floating ? t->fp_count : t->gp_count;
      for (unsigned j = 0; j < rcount && chosen < 0; ++j) {
        unsigned r = floating ? (SSA_FP_BASE + regs[j]) : regs[j];
        uint32_t own = owner[r];
        if (own == UINT32_MAX || own == id || saved[own] || shares[own]) continue;
        if (vreg[own] != (int)r || ssa_clobbered(a, r, vl.start, vl.end, id)) continue;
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
        if (owner[r] != UINT32_MAX || (r >= SSA_FP_BASE) != floating || !ssa_allocatable_s(s, r)) continue;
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
      bool x64_remat = ssa_target_desc(s)->remat_symbols;
      bool v_hot = has_hot_use[id];
      bool v_remat = (v->op == SO_CONST && !(v->retain_constant && weight[id] >= 128)) ||
                     (x64_remat && v->op == SO_SYMBOL && ssa_aux2(s, v) != SYM_TLS);
      double v_density = (double)weight[id] / (double)(vl.end - vl.start + 1);
      double lowest = v_remat ? -1.0 - 1.0 / (1.0 + v_density)
                              : (!v_hot ? -1.0 / (1.0 + v_density) : v_density);
      for (uint32_t j = 0; j < actives; ++j) {
        uint32_t aid = active[j];
        SsaValue *w = &s->values[aid];
        int wr = vreg[aid];
        if (wr < 0 || (wr >= SSA_FP_BASE) != floating || ssa_clobbered(a, (unsigned)wr, vl.start, vl.end, id)) continue;
        /* A shared register stays with both of its values. */
        if (shares[aid] || owner[wr] != aid) continue;
        bool w_hot = has_hot_use[aid];
        bool w_remat = (w->op == SO_CONST && !(w->retain_constant && weight[aid] >= 128)) ||
                       (x64_remat && w->op == SO_SYMBOL && ssa_aux2(s, w) != SYM_TLS);
        double w_density = (double)weight[aid] / (double)(live[aid].end - live[aid].start + 1);
        double density = w_remat ? -1.0 - 1.0 / (1.0 + w_density)
                                 : (!w_hot ? -1.0 / (1.0 + w_density) : w_density);
        if (density < lowest || (density == lowest && victim >= 0 && live[aid].end > live[active[victim]].end)) {
          lowest = density; victim = (int)j;
        }
      }
      if (victim >= 0) {
        uint32_t vid = active[victim];
        chosen = vreg[vid];
        vreg[vid] = -1;
        active[victim] = active[--actives];
      } else if (v_hot && !v_remat) {
        /* Fallback: if a hot call-crossing value found no unclobbered victim,
           evict a lower-density active value from a caller-saved register when
           saving across its cold calls still beats spilling the hot value. */
        int save_victim = -1;
        double best_gain = 0.0;
        for (uint32_t j = 0; j < actives; ++j) {
          uint32_t aid = active[j];
          SsaValue *w = &s->values[aid];
          int wr = vreg[aid];
          if (wr < 0 || (wr >= SSA_FP_BASE) != floating || shares[aid] || owner[wr] != aid || saved[aid]) continue;
          uint64_t scost = ssa_save_cost(a, (unsigned)wr, vl.start, vl.end, id);
          if (scost >= weight[id]) continue;
          double net_density = (double)(weight[id] - scost) / (double)(vl.end - vl.start + 1);
          bool w_hot = has_hot_use[aid];
          bool w_remat = (w->op == SO_CONST && !(w->retain_constant && weight[aid] >= 128)) ||
                         (x64_remat && w->op == SO_SYMBOL && ssa_aux2(s, w) != SYM_TLS);
          double w_density = (double)weight[aid] / (double)(live[aid].end - live[aid].start + 1);
          double victim_score = w_remat ? -1.0 - 1.0 / (1.0 + w_density)
                                        : (!w_hot ? -1.0 / (1.0 + w_density) : w_density);
          double gain = net_density - victim_score;
          if (gain > best_gain && victim_score < net_density) {
            best_gain = gain;
            save_victim = (int)j;
          }
        }
        if (save_victim >= 0) {
          uint32_t vid = active[save_victim];
          chosen = vreg[vid];
          vreg[vid] = -1;
          active[save_victim] = active[--actives];
          saved[id] = true;
        }
      }
    }
    if (chosen >= 0) {
      vreg[id] = (int8_t)chosen;
      owner[chosen] = id;
      active[actives++] = id;
    }
  }
  /* Spill slots and callee-saved registers. */
  bool reuse_slots = ssa_pass_on("spill_reuse");
  uint32_t spilled_count = 0;
  uint64_t callee_mask = ssa_callee_mask(s);
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = list[i];
    SsaValue *v = &s->values[id];
    int r = vreg[id];
    bool remat_ok = v->op == SO_CONST ||
                    (ssa_target_desc(s)->remat_symbols &&
                     v->op == SO_SYMBOL && ssa_aux2(s, v) != SYM_TLS);
    if (r < 0 && remat_ok && v->retain_constant) v->retain_constant = false;
    else if (r < 0) {
      if (reuse_slots) { vslot[id] = -2; ++spilled_count; }
      else { vslot[id] = (int32_t)a->spill_slots; a->spill_slots += ssa_class_slots(v->cls); }
    } else if (callee_mask >> r & 1)
      a->used_callee |= UINT64_C(1) << r;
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
    if (!saved[id] || vreg[id] < 0) continue;
    int32_t slot = -1;
    if (!reuse_slots) { slot = (int32_t)a->spill_slots; a->spill_slots += ssa_class_slots(v->cls); }
    for (uint32_t c = ssa_first_clobber(a, live[id].start); c < a->clobber_count && a->clobbers[c].position < live[id].end; ++c) {
      if (!ssa_clobber_hits(a, c, (unsigned)vreg[id], id)) continue;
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
      if (vslot[id] != -2) continue;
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
      /* ssa_call_emit stores all trailing SO_RESULTs before reloading saves. */
      for (int32_t rid_i = s->val_links[call_id].next; rid_i >= 0; rid_i = s->val_links[rid_i].next) {
        uint32_t rid = (uint32_t)rid_i;
        SsaValue *r = &s->values[rid];
        if (r->op != SO_RESULT || r->a != (int32_t)call_id) break;
        if (live[rid].start > hi) hi = live[rid].start;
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
      if (items[i].kind == 0) vslot[items[i].index] = (int32_t)chosen_slot;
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
  if (!ssa_init_alloc_arrays(s)) return false;
  int8_t *vreg = s->val_reg;
  int32_t *vslot = s->val_slot;
  uint32_t *use_pos = ssa_temp_zero(s, (size_t)(s->value_count + 1) * sizeof(uint32_t));
  if (!use_pos) { ssa_out_of_memory(s); return false; }
  typedef struct { uint32_t pos; uint64_t mask; bool is_call; } SsaDbgClob;
  SsaDbgClob stack_clobs[256];
  SsaDbgClob *clobs = stack_clobs;
  uint32_t clob_count = 0, clob_cap = 256;
  uint32_t *clob_range = ssa_temp(s, (size_t)(a->n + 1) * sizeof(uint32_t));
  if (!clob_range) { ssa_out_of_memory(s); return false; }
  const SsaTarget *target = ssa_target_desc(s);
  uint64_t callee_mask = target->callee_saved;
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
    uint32_t m = block->val_count;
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
    int32_t cur_id = block->last_val;
    for (uint32_t k = m; k-- > 0; cur_id = s->val_links[cur_id].prev) {
      uint32_t id = (uint32_t)cur_id;
      SsaValue *v = &values[id];
      v->block = b;
      vreg[id] = -1; vslot[id] = -1;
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
        vslot[id] = (int32_t)cross_slots;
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
      if (ssa_op_has_no_args(vop)) continue;
      uint32_t pos = k + 1;
      if (vop == SO_PHI || vop == SO_ASM) {
        const uint32_t *list = &lists[ssa_val_list(s, v)];
        for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) {
          int32_t op = (int32_t)list[j];
          if (op < 0) continue;
          uint32_t u = use_pos[op];
          if (u == UINT32_MAX) continue;
          if (!single_block && values[op].block != b) use_pos[op] = UINT32_MAX;
          else if (u < pos) use_pos[op] = pos;
        }
      } else if (vop == SO_CALL) {
        const uint32_t *list = &lists[ssa_val_list(s, v)];
        for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) {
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
  const unsigned char *gp_order = target->gp_order;
  unsigned gp_count = target->gp_count;
  const unsigned char *fp_order = target->fp_order;
  unsigned fp_count = target->fp_count;
  uint32_t max_spills = cross_slots;
  /* Pass 2: single forward pass per block over local registers, reusing temp
     spill slots across blocks. Clobbers for block i sit at
     clobs[clob_range[i+1] .. clob_range[i]-1] in descending k order. */
  for (uint32_t i = 0; i < a->n; ++i) {
    SsaBlock *block = &s->blocks[a->order[i]];
    uint32_t c_lo = clob_range[i + 1], c_hi = clob_range[i];
    int64_t clob_cur = (int64_t)c_hi - 1;
    uint32_t reg_end[64];
    uint64_t live_regs = 0;
    uint32_t min_end = UINT32_MAX;
    uint32_t block_spills = cross_slots, k = 0;
    SSA_FOR_VAL_SAFE(s, block, vid_i, vnxt) {
      uint32_t id = (uint32_t)vid_i;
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
        if (v->op != SO_PARAM) ssa_block_unlink(s, a->order[i], (uint32_t)vid_i);
        ++k;
        continue;
      }
      if (!ssa_located(s, v) || vslot[id] >= 0) { ++k; continue; }
      uint32_t end_pos = use_pos[id] ? use_pos[id] : k + 1;
      uint64_t clob = 0;
      if (clob_cur >= (int64_t)c_lo && end_pos > k + 2) {
        while (clob_cur >= (int64_t)c_lo && clobs[clob_cur].pos <= k) --clob_cur;
        for (int64_t c = clob_cur; c >= (int64_t)c_lo && clobs[c].pos < end_pos - 1; --c) {
          clob |= clobs[c].mask;
          if (target->v256_call_clobber_mask && v->cls == SC_V256 && clobs[c].is_call)
            clob |= target->v256_call_clobber_mask;
        }
      }
      uint64_t avail = ~(live_regs | clob);
      bool floating = ssa_float_class(v->cls);
      int chosen = -1;
      if (v->op == SO_PARAM) {
        int arr = target->location_reg((int)ssa_aux(s, v));
        if (arr >= 0 && (arr >= SSA_FP_BASE) == floating && ssa_target_allocatable(target, (unsigned)arr) &&
            (avail >> arr & 1))
          chosen = arr;
      }
      if (chosen < 0 && floating) {
        if (target->fp_contiguous) {
          uint64_t fm = (avail >> SSA_FP_BASE) & ((UINT64_C(1) << fp_count) - 1);
          if (fm) chosen = (int)(SSA_FP_BASE + (unsigned)__builtin_ctzll(fm));
        } else {
          for (unsigned j = 0; j < fp_count; ++j) {
            unsigned r = SSA_FP_BASE + fp_order[j];
            if (avail >> r & 1) { chosen = (int)r; break; }
          }
        }
      } else if (chosen < 0) {
        if (target->fast_gp_caller_mask) {
          uint64_t c0 = avail & target->fast_gp_caller_mask;
          if (c0) chosen = (int)__builtin_ctzll(c0);
          else {
            uint64_t c1 = avail & target->fast_gp_callee_mask;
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
        vreg[id] = (int8_t)chosen;
        reg_end[chosen] = end_pos;
        live_regs |= UINT64_C(1) << chosen;
        if (end_pos < min_end) min_end = end_pos;
        if (callee_mask >> chosen & 1) a->used_callee |= UINT64_C(1) << chosen;
      } else {
        vslot[id] = (int32_t)block_spills;
        block_spills += ssa_class_slots(v->cls);
      }
      ++k;
    }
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
  /* Occupied spans per register, by start, with the largest end so far.
     Include loop-cached registers across every block of their loop so local
     splits can safely run inside loop-cached blocks without clobbering them. */
  uint32_t counts[64] = {0}, at[64] = {0};
  for (uint32_t id = 0; id < s->value_count; ++id) {
    SsaValue *v = &s->values[id];
    int r = ssa_reg(s, id);
    if (r >= 0 && r < 64 && !v->dead) ++counts[r];
  }
  for (uint32_t c = 0; c < a->cache_count; ++c) {
    int r = a->caches[c].reg;
    if (r < 0 || r >= 64) continue;
    for (uint32_t b = 0; b < s->block_count; ++b)
      if (a->cache_member[(size_t)c * s->block_count + b]) ++counts[r];
    if (a->caches[c].preheader < s->block_count) ++counts[r];
  }
  SsaSpan *spans[64];
  for (unsigned r = 0; r < 64; ++r) {
    spans[r] = counts[r] ? ssa_temp(s, counts[r] * sizeof(SsaSpan)) : NULL;
    if (counts[r] && !spans[r]) { ssa_out_of_memory(s); return; }
  }
  for (uint32_t id = 0; id < s->value_count; ++id) {
    SsaValue *v = &s->values[id];
    int r = ssa_reg(s, id);
    if (r >= 0 && r < 64 && !v->dead)
      spans[r][at[r]++] = (SsaSpan){a->live[id].start, a->live[id].end, a->live[id].end, id};
  }
  for (uint32_t c = 0; c < a->cache_count; ++c) {
    int r = a->caches[c].reg;
    if (r < 0 || r >= 64) continue;
    for (uint32_t b = 0; b < s->block_count; ++b)
      if (a->cache_member[(size_t)c * s->block_count + b])
        spans[r][at[r]++] = (SsaSpan){a->block_start[b], a->block_end[b], a->block_end[b], UINT32_MAX};
    uint32_t ph = a->caches[c].preheader;
    if (ph < s->block_count)
      spans[r][at[r]++] = (SsaSpan){a->block_start[ph], a->block_end[ph], a->block_end[ph], UINT32_MAX};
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
     register loaded in one of them is still there in the next. Never cross
     loop-cache entry/exit boundaries (`cache_mask[b]`). */
  uint32_t *cache_mask = ssa_temp_zero(s, (size_t)(s->block_count + 1) * sizeof(uint32_t));
  if (!cache_mask) { ssa_out_of_memory(s); return; }
  for (uint32_t c = 0; c < a->cache_count; ++c) {
    uint32_t bit = c < 31 ? (1u << c) : (1u << 31);
    for (uint32_t b = 0; b < s->block_count; ++b) {
      uint8_t m = a->cache_member[(size_t)c * s->block_count + b];
      if (m == 1) cache_mask[b] |= bit;
      else if (m == 2) cache_mask[b] = UINT32_MAX; /* exit restores evicted regs: isolate block */
    }
    if (a->caches[c].preheader < s->block_count) cache_mask[a->caches[c].preheader] = UINT32_MAX;
  }
  /* Loop caches set and clear their values' registers block by block. */
  bool *cache_value = ssa_temp_zero(s, (size_t)(s->value_count + 1) * sizeof(bool));
  if (!cache_value) { ssa_out_of_memory(s); return; }
  for (uint32_t c = 0; c < a->cache_count; ++c) {
    cache_value[a->caches[c].value] = true;
    if (a->caches[c].evicted != UINT32_MAX) cache_value[a->caches[c].evicted] = true;
  }
  for (uint32_t i = 0; i < a->n && !s->failed;) {
    if (cache_mask[a->order[i]] == UINT32_MAX) { ++i; continue; }
    uint32_t head_mask = cache_mask[a->order[i]];
    /* Loop rotation emits a header again at its latches, which then jump to
       the header's successors: a region must not continue past a loop
       header, nor past the comparison after a header of phis. */
    uint32_t end = i + 1;
    while (end < a->n && cache_mask[a->order[end]] == head_mask && s->blocks[a->order[end]].preds.count == 1 &&
           s->blocks[a->order[end]].preds.items[0] == a->order[end - 1] &&
           !ssa_loop_header(s, a->order[end - 1]) &&
           !(s->blocks[a->order[end - 1]].preds.count == 1 && ssa_loop_header(s, s->blocks[a->order[end - 1]].preds.items[0])))
      ++end;
    uint32_t head = a->order[i], region_start = a->block_start[head];
    uses_count = 0;
    for (uint32_t r_index = i; r_index < end; ++r_index) {
    uint32_t b = a->order[r_index];
    SsaBlock *block = &s->blocks[b];
    int32_t cur_v = block->first_val;
    for (bool term = false; !term; ) {
      int32_t operands[SSA_MAX_OPERANDS]; uint32_t count = 0, position;
      if (cur_v >= 0) {
        uint32_t uid = (uint32_t)cur_v;
        cur_v = s->val_links[cur_v].next;
        SsaValue *user = &s->values[uid];
        if (user->dead || user->op == SO_PHI) continue;
        uint32_t c = ssa_operands(s, uid, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t j = 0; j < c; ++j) operands[count++] = *ssa_slots[j];
        /* A fused value is emitted by its user, at the latest by the
           terminator: its operands count as used there. */
        position = user->fused ? a->block_end[b] : a->live[uid].start;
      } else {
        term = true;
        /* The terminator, including phi moves into the successors. */
        int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
        for (unsigned j = 0; j < 4; ++j) if (controls[j] >= 0) operands[count++] = controls[j];
        for (uint32_t j = 0; j < ssa_successors(s, block) && count < SSA_MAX_OPERANDS - 64; ++j) {
          SsaBlock *next = &s->blocks[ssa_successor(s, block, j)];
          for (uint32_t p = 0; p < next->preds.count; ++p) {
            if (next->preds.items[p] != b) continue;
            SSA_FOR_VAL(s, next, phi_id) {
              if (count >= SSA_MAX_OPERANDS) break;
              SsaValue *phi = &s->values[phi_id];
              if (phi->op == SO_PHI && p < ssa_val_count(s, phi)) operands[count++] = (int32_t)s->lists[ssa_val_list(s, phi) + p];
            }
          }
        }
        position = a->block_end[b];
      }
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = operands[j];
        if (op < 0) continue;
        SsaValue *v = &s->values[op];
        if (ssa_reg(s, (uint32_t)op) >= 0 || ssa_slot(s, (uint32_t)op) < 0 || v->dead || v->cls == SC_NONE || ssa_vec_class(v->cls) || v->op == SO_CONST || cache_value[op]) continue;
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
        bool result = v->op == SO_RESULT && v->a >= 0 && !s->values[v->a].cond && ssa_aux(s, v) < X_X87 &&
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
        const SsaTarget *t = ssa_target_desc(s);
        const unsigned char *regs = floating ? t->fp_order : t->gp_order;
        unsigned rcount = floating ? t->fp_count : t->gp_count;
        for (unsigned pass = 0; pass < 2 && chosen < 0; ++pass) {
          if (pass == 1 && (a->n > 2048 || !ssa_pass_on("hole_share"))) break;
          for (unsigned ri = 0; ri < rcount && chosen < 0; ++ri) {
            unsigned r = floating ? (SSA_FP_BASE + regs[ri]) : regs[ri];
            /* The first use may itself clobber (a call taking the value as an
               argument), unlike a definition there: include it. */
            if (ssa_clobbered(a, r, defined ? from : from - 1, to, id)) continue;
            /* Occupied when some span in r starts by `to` and ends at `from` or later. */
            uint32_t lo = 0, hi = counts[r];
            while (lo < hi) { uint32_t mid = (lo + hi) / 2; if (spans[r][mid].start <= to) lo = mid + 1; else hi = mid; }
            if (lo && spans[r][lo - 1].max_end >= from) {
              if (pass == 0) continue;
              bool all_dead = true;
              for (uint32_t q = lo; q-- > 0 && spans[r][q].max_end >= from;) {
                if (spans[r][q].end < from) continue;
                uint32_t w = spans[r][q].value;
                if (w == UINT32_MAX || w == id || cache_value[w] || (spans[r][q].start >= hole_from && spans[r][q].start <= to)) {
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
  const SsaTarget *target = ssa_target_desc(s);
  uint32_t cache_capacity = a->cache_count, member_capacity = a->cache_count;
  bool x86_remat = target->remat_symbols;
  if (target->is_32bit || (!a->spill_slots && !x86_remat) || !s->has_loops) return;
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
    int r = ssa_reg(s, id);
    if (!v->dead && r >= 0 && r < 64) { ++reg_count[(unsigned)r]; ++total_live; }
  }
  SsaRegLive *reg_live = ssa_temp(s, ((size_t)total_live + 1) * sizeof(SsaRegLive));
  if (!member || !work || !loop_blocks || !exit_blocks || !uses || !touched || !spill_cands ||
      !exit_block || !cold_seen || !cold_list || !cold_used || !cold_touched || !reg_live) { return; }
  reg_off[0] = 0;
  for (unsigned r = 0; r < 64; ++r) { reg_cur[r] = reg_off[r]; reg_off[r + 1] = reg_off[r] + reg_count[r]; }
  for (uint32_t id = 0; id < s->value_count; ++id) {
    const SsaValue *v = &s->values[id];
    int r = ssa_reg(s, id);
    if (!v->dead && r >= 0 && r < 64)
      reg_live[reg_cur[(unsigned)r]++] = (SsaRegLive){id, v->block, a->live[id].start, a->live[id].end};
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
        SSA_FOR_VAL(s, cblock, cvid) {
          uint32_t count = ssa_operands(s, (uint32_t)cvid, ssa_slots, SSA_MAX_OPERANDS);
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
        SSA_FOR_VAL(s, block, vid_i) {
          uint32_t vid = (uint32_t)vid_i;
          SsaValue *uv = &s->values[vid];
          uint32_t count = ssa_operands(s, vid, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t o = 0; o < count; ++o) {
            if (*ssa_slots[o] >= 0) {
              uint32_t u = (uint32_t)*ssa_slots[o];
              if (x86_remat && s->values[u].op == SO_CONST && s->values[u].cls == SC_INT &&
                  (uint64_t)ssa_aux(s, &s->values[u]) <= UINT32_MAX) {
                if ((uv->op == SO_CMP || uv->op == SO_CHECK) && uv->w32) continue;
                if (uv->op == SO_STORE && (ssa_aux2(s, uv) & 0xff) <= 32 && !(ssa_aux2(s, uv) >> 9 & 1) &&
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
        if (ssa_reg(s, id) >= 0 || v->dead || ssa_vec_class(v->cls)) continue;
        bool remat_cand = x86_remat && ssa_slot(s, id) < 0 &&
                          (ssa_remat_sym(s, v) ||
                           (v->op == SO_CONST && v->cls == SC_INT && !ssa_located(s, v) &&
                            (ssa_aux(s, v) < INT32_MIN || ssa_aux(s, v) > INT32_MAX)));
        if (!remat_cand && (ssa_slot(s, id) < 0 || !ssa_located(s, v))) continue;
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
          SSA_FOR_VAL(s, eb, wid_i) {
            uint32_t wid = (uint32_t)wid_i;
            SsaValue *w = &s->values[wid];
            if (w->op != SO_PHI) break;
            int wr = ssa_reg(s, wid);
            if (!w->dead && wr >= 0 && wr < 64) exit_phi_mask |= UINT64_C(1) << (unsigned)wr;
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
            bool remat_cand = ssa_slot(s, id) < 0;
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
          bool carried = member[v->block] && ssa_slot(s, (uint32_t)best) >= 0;
          int chosen = -1;
          uint32_t evicted = UINT32_MAX;
          const unsigned char *regs = floating ? target->fp_order : target->gp_order;
          unsigned rcount = floating ? target->fp_count : target->gp_count;
          for (unsigned ri = 0; ri < rcount && chosen < 0; ++ri) {
            unsigned r = floating ? (SSA_FP_BASE + regs[ri]) : regs[ri];
            if (carried && ((exit_phi_mask >> r) & 1)) continue;
            if (ssa_cache_free(a, r, member, loop_blocks, loop_block_count, preheader, from, to, UINT32_MAX,
                               reg_live, reg_off, loop_clobber_mask))
              chosen = (int)r;
          }
          /* Or take the register of a value live through the loop and unused
             in it, when every exit is entered only from the loop. */
          for (uint32_t j = 0; j < a->n && chosen < 0 && exits_closed; ++j) {
            SsaBlock *block = &s->blocks[a->order[j]];
            SSA_FOR_VAL(s, block, wid_i) {
              if (chosen >= 0) break;
              uint32_t id = (uint32_t)wid_i;
              SsaValue *w = &s->values[id];
              int wr = ssa_reg(s, id);
              if (w->dead || wr < 0 || (wr >= SSA_FP_BASE) != floating || uses[id] || cold_used[id] || w->cls != v->cls) continue;
              if (!(a->live[id].start < from && a->live[id].end > to) || member[w->block]) continue;
              if (carried && ((exit_phi_mask >> (unsigned)wr) & 1)) continue;
              if ((loop_clobber_mask >> (unsigned)wr) & 1) continue;
              bool busy = false;
              for (uint32_t c = 0; c < a->cache_count && !busy; ++c)
                busy = a->caches[c].value == id || a->caches[c].evicted == id;
              for (uint32_t q = 0; q < a->save_count && !busy; ++q) busy = a->saves[q].value == id;
              /* Nothing else may hold the register inside w's interval, as a
                 value filling a hole in it does (ssa_dead_over): the exits
                 restore w there. */
              for (uint32_t ri = reg_off[(unsigned)wr], re = reg_off[(unsigned)wr + 1]; ri < re && !busy; ++ri) {
                const SsaRegLive *x = &reg_live[ri];
                busy = x->id != id && x->start <= a->live[id].end && x->end >= a->live[id].start;
              }
              if (busy || !ssa_cache_free(a, (unsigned)wr, member, loop_blocks, loop_block_count, preheader, from, to, id,
                                          reg_live, reg_off, loop_clobber_mask)) continue;
              chosen = wr;
              evicted = id;
            }
          }
          uses[best] = 0;
          if (chosen < 0) continue;
          a->caches = ssa_grow(s, a->caches, &cache_capacity, a->cache_count + 1, sizeof(SsaCache));
          /* One row of block_count bytes per cache. */
          a->cache_member = ssa_grow(s, a->cache_member, &member_capacity, a->cache_count + 1, s->block_count);
          if (s->failed) break;
          int32_t evict_slot = -1;
          if (evicted != UINT32_MAX) {
            /* Reuse an existing loop-cache eviction slot from a strictly disjoint loop. */
            for (uint32_t pc = 0; pc < a->cache_count && evict_slot < 0; ++pc) {
              int32_t cand = a->caches[pc].evicted_slot;
              if (cand < 0) continue;
              bool conflict = false;
              for (uint32_t qc = 0; qc < a->cache_count && !conflict; ++qc) {
                if (a->caches[qc].evicted_slot != cand) continue;
                const uint8_t *qrow = &a->cache_member[(size_t)qc * s->block_count];
                if (a->caches[qc].preheader == preheader || qrow[preheader]) { conflict = true; break; }
                for (uint32_t mi = 0; mi < member_count && !conflict; ++mi)
                  if (qrow[work[mi]] || a->caches[qc].preheader == work[mi]) conflict = true;
                for (uint32_t ei = 0; ei < exit_block_count && !conflict; ++ei)
                  if (qrow[exit_blocks[ei]] || a->caches[qc].preheader == exit_blocks[ei]) conflict = true;
              }
              if (!conflict) evict_slot = cand;
            }
            if (evict_slot < 0) evict_slot = (int32_t)a->spill_slots++;
          }
          a->caches[a->cache_count] = (SsaCache){(uint32_t)best, preheader, evicted, chosen, evict_slot, carried};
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
