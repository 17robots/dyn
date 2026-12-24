#include "ssa_internal.h"

/* Single source of truth for per-SsaOp structural and semantic metadata. */
const SsaOpInfo ssa_op_info[SO_COUNT] = {
  [SO_CONST]        = {"const",        SSA_OP_ARG_NONE, SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_PARAM]        = {"param",        SSA_OP_ARG_NONE, SSA_OP_EFFECT | SSA_OP_WRITES_MEM},
  [SO_PHI]          = {"phi",          SSA_OP_ARG_LIST, 0},
  [SO_COPY]         = {"copy",         SSA_OP_ARG_ABC,  SSA_OP_CLONEABLE},
  [SO_ADD]          = {"add",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_COMMUTATIVE | SSA_OP_CLONEABLE},
  [SO_SUB]          = {"sub",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_MUL]          = {"mul",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_COMMUTATIVE | SSA_OP_CLONEABLE},
  [SO_AND]          = {"and",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_COMMUTATIVE | SSA_OP_CLONEABLE},
  [SO_OR]           = {"or",           SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_COMMUTATIVE | SSA_OP_CLONEABLE},
  [SO_XOR]          = {"xor",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_COMMUTATIVE | SSA_OP_CLONEABLE},
  [SO_SHL]          = {"shl",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_MAY_CLOBBER | SSA_OP_CLONEABLE},
  [SO_SHR]          = {"shr",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_MAY_CLOBBER | SSA_OP_CLONEABLE},
  [SO_SAR]          = {"sar",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_MAY_CLOBBER | SSA_OP_CLONEABLE},
  [SO_DIV]          = {"div",          SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_MAY_CLOBBER | SSA_OP_CLONEABLE | SSA_OP_CSE_EFFECT},
  [SO_REM]          = {"rem",          SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_MAY_CLOBBER | SSA_OP_CLONEABLE | SSA_OP_CSE_EFFECT},
  [SO_NEG]          = {"neg",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_NOT]          = {"not",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_BSWAP]        = {"bswap",        SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_EXT]          = {"ext",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_CMP]          = {"cmp",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_FCMP]         = {"fcmp",         SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_FADD]         = {"fadd",         SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_FSUB]         = {"fsub",         SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_FMUL]         = {"fmul",         SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_FDIV]         = {"fdiv",         SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_FNEG]         = {"fneg",         SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_MATH]         = {"math",         SSA_OP_ARG_ABC,  SSA_OP_PURE},
  [SO_ITOF]         = {"itof",         SSA_OP_ARG_ABC,  SSA_OP_PURE},
  [SO_FTOI]         = {"ftoi",         SSA_OP_ARG_ABC,  SSA_OP_PURE},
  [SO_FCVT]         = {"fcvt",         SSA_OP_ARG_ABC,  SSA_OP_PURE},
  [SO_BITS]         = {"bits",         SSA_OP_ARG_ABC,  SSA_OP_PURE},
  [SO_ADDO]         = {"addo",         SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_CLONEABLE | SSA_OP_CSE_EFFECT},
  [SO_SUBO]         = {"subo",         SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_CLONEABLE | SSA_OP_CSE_EFFECT},
  [SO_MULO]         = {"mulo",         SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_MAY_CLOBBER | SSA_OP_CLONEABLE | SSA_OP_CSE_EFFECT},
  [SO_CHECK]        = {"check",        SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_CLONEABLE | SSA_OP_CSE_EFFECT},
  [SO_CHECK_SHL]    = {"check_shl",    SSA_OP_ARG_ABC,  SSA_OP_EFFECT},
  [SO_LOAD]         = {"load",         SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_CLONEABLE},
  [SO_STORE]        = {"store",        SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_CLONEABLE},
  [SO_FRAME]        = {"frame",        SSA_OP_ARG_NONE, SSA_OP_PURE},
  [SO_SYMBOL]       = {"symbol",       SSA_OP_ARG_NONE, SSA_OP_PURE},
  [SO_LEA]          = {"lea",          SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_CALL]         = {"call",         SSA_OP_ARG_CALL, SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_RESULT]       = {"result",       SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM},
  [SO_COPYMEM]      = {"copymem",      SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_ZEROMEM]      = {"zeromem",      SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_FILLMEM]      = {"fillmem",      SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_BYTE_COUNT]   = {"byte_count",   SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_AXPY]         = {"axpy",         SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_SVECTOR]      = {"svector",      SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_SUM]          = {"sum",          SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_COPYN]        = {"copyn",        SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_PANIC]        = {"panic",        SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_VECTOR]       = {"vector",       SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM},
  [SO_SIMD]         = {"simd",         SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_SIMD_CMP]     = {"simd_cmp",     SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_VLOAD_VEC]    = {"vload_vec",    SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM},
  [SO_VSTORE_VEC]   = {"vstore_vec",   SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM},
  [SO_VOP]          = {"vop",          SSA_OP_ARG_ABC,  SSA_OP_MAY_CLOBBER},
  [SO_MULOK32]      = {"mulok32",      SSA_OP_ARG_ABC,  0},
  [SO_MULH]         = {"mulh",         SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_COMMUTATIVE | SSA_OP_MAY_CLOBBER},
  [SO_TRAP]         = {"trap",         SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM},
  [SO_VPAIR]        = {"vpair",        SSA_OP_ARG_ABC,  0},
  [SO_VPACK]        = {"vpack",        SSA_OP_ARG_ABC,  0},
  [SO_VLANE]        = {"vlane",        SSA_OP_ARG_ABC,  0},
  [SO_VHADD]        = {"vhadd",        SSA_OP_ARG_ABC,  0},
  [SO_VLOOP]        = {"vloop",        SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_SELECT]       = {"select",       SSA_OP_ARG_ABC,  SSA_OP_PURE | SSA_OP_CLONEABLE},
  [SO_VLOAD]        = {"vload",        SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM},
  [SO_VSTORE]       = {"vstore",       SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM},
  [SO_ASM]          = {"asm",          SSA_OP_ARG_LIST, SSA_OP_EFFECT | SSA_OP_WRITES_MEM | SSA_OP_MAY_CLOBBER},
  [SO_ASM_OUT]      = {"asm_out",      SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM},
  [SO_THREAD_PTR]   = {"thread_ptr",   SSA_OP_ARG_NONE, 0},
  [SO_ATOMIC_ADD32] = {"atomic_add32", SSA_OP_ARG_ABC,  SSA_OP_EFFECT | SSA_OP_WRITES_MEM},
};

/* ---- Passes ---- */

/* Operand slots of a value, including phi and call list entries. */
static uint32_t ssa_operands_list(Ssa *s, SsaValue *v, int32_t **slots, uint32_t capacity) {
  if (ssa_val_count(s, v) > capacity) { SSA_GIVE_UP(s); return 0; }
  uint32_t *list = &s->lists[ssa_val_list(s, v)];
  if (ssa_op_info[v->op].arg_kind == SSA_OP_ARG_CALL) {
    for (uint32_t i = 0; i < ssa_val_count(s, v); ++i) slots[i] = (int32_t *)&list[3 * i];
  } else {
    for (uint32_t i = 0; i < ssa_val_count(s, v); ++i) slots[i] = (int32_t *)&list[i];
  }
  return ssa_val_count(s, v);
}
uint32_t ssa_operands(Ssa *s, uint32_t id, int32_t **slots, uint32_t capacity) {
  SsaValue *v = &s->values[id];
  uint8_t kind = ssa_op_info[v->op].arg_kind;
  if (kind == SSA_OP_ARG_NONE) return 0;
  if (kind >= SSA_OP_ARG_LIST) return ssa_operands_list(s, v, slots, capacity);
  uint32_t n = 0;
  if (v->a >= 0) slots[n++] = &v->a;
  if (v->b >= 0) slots[n++] = &v->b;
  if (v->c >= 0) slots[n++] = &v->c;
  if (n > capacity) { SSA_GIVE_UP(s); return 0; }
  return n;
}
_Thread_local int32_t *ssa_slots[SSA_MAX_OPERANDS];
int32_t ssa_resolve_fast(const SsaValue *values, int32_t v) {
  if (v >= 0 && values[v].op == SO_COPY) {
    do { v = values[v].a; } while (v >= 0 && values[v].op == SO_COPY);
  }
  return v;
}
void ssa_resolve_all(Ssa *s) {
  if (!s->has_copies) return;
  s->has_copies = false;
  SsaValue *values = s->values;
  uint32_t *lists = s->lists;
  for (uint32_t b = 0; b < s->block_count; ++b) {
    SsaBlock *block = &s->blocks[b];
    if (!block->val_count && block->kind == SB_EXIT) continue;
    SSA_FOR_VAL_SAFE(s, block, vid, nxt) {
      SsaValue *v = &values[vid];
      uint8_t op = v->op;
      if (op == SO_COPY) {
        v->dead = true;
        ssa_block_unlink(s, b, (uint32_t)vid);
        continue;
      }
      uint8_t kind = ssa_op_info[op].arg_kind;
      if (kind == SSA_OP_ARG_LIST) {
        uint32_t *list = lists + ssa_val_list(s, v);
        for (uint32_t k = 0; k < ssa_val_count(s, v); ++k) list[k] = (uint32_t)ssa_resolve_fast(values, (int32_t)list[k]);
      } else if (kind == SSA_OP_ARG_CALL) {
        uint32_t *list = lists + ssa_val_list(s, v);
        for (uint32_t k = 0; k < ssa_val_count(s, v); ++k) list[3 * k] = (uint32_t)ssa_resolve_fast(values, (int32_t)list[3 * k]);
      } else if (kind == SSA_OP_ARG_ABC) {
        v->a = ssa_resolve_fast(values, v->a);
        v->b = ssa_resolve_fast(values, v->b);
        v->c = ssa_resolve_fast(values, v->c);
      }
    }
    if (block->kind == SB_IF || block->kind == SB_RETURN || block->kind == SB_SWITCH) {
      block->control = ssa_resolve_fast(values, block->control);
      block->control2 = ssa_resolve_fast(values, block->control2);
      block->control3 = ssa_resolve_fast(values, block->control3);
      block->control4 = ssa_resolve_fast(values, block->control4);
    }
  }
}
/* Reverse postorder of reachable blocks; drops unreachable predecessors. */
uint32_t ssa_successors(const Ssa *s, const SsaBlock *b) {
  switch (b->kind) {
  case SB_PLAIN: return 1;
  case SB_IF: return 2;
  case SB_SWITCH: return 1 + s->lists[b->table + 1];
  default: return 0;
  }
}
uint32_t ssa_successor(const Ssa *s, const SsaBlock *b, uint32_t i) {
  if (b->kind == SB_SWITCH) return s->lists[b->table + 2 + i];
  return b->succ[i];
}
static uint32_t *ssa_order_into(Ssa *s, uint32_t *order, uint32_t *count) {
  if (!order) { ssa_out_of_memory(s); return NULL; }
  if (s->block_count == 1 && ssa_successors(s, &s->blocks[0]) == 0) {
    order[0] = 0;
    s->blocks[0].reachable = true;
    s->blocks[0].order = 0;
    s->blocks[0].preds.count = 0;
    s->has_loops = false;
    s->cfg_dirty = false;
    *count = 1;
    return order;
  }
  /* The DFS stack (two words per entry) and the postorder share one block. */
  uint32_t *stack = ssa_temp(s, (s->block_count + 1) * 3 * sizeof(uint32_t));
  if (!stack) { ssa_out_of_memory(s); return NULL; }
  for (uint32_t i = 0; i < s->block_count; ++i) { s->blocks[i].reachable = false; s->blocks[i].order = UINT32_MAX; }
  uint32_t top = 0, n = 0;
  stack[top++] = 0; stack[top++] = 0;
  s->blocks[0].reachable = true;
  uint32_t *post = stack + 2 * (s->block_count + 1), posts = 0;
  while (top) {
    uint32_t b = stack[top - 2], next = stack[top - 1];
    SsaBlock *block = &s->blocks[b];
    if (next < ssa_successors(s, block)) {
      stack[top - 1] = next + 1;
      /* Visit a loop's exit before its body, so the body precedes the exit
         and the join after it in reverse postorder. Live intervals then end
         before the join instead of spanning it. */
      uint32_t pick = next;
      if (ssa_successors(s, block) == 2 && block->kind == SB_IF) {
        uint32_t first = ssa_successor(s, block, 0), second = ssa_successor(s, block, 1);
        if (first != UINT32_MAX && second != UINT32_MAX &&
            s->blocks[first].loop_depth > s->blocks[second].loop_depth) pick = 1 - next;
      }
      uint32_t succ = ssa_successor(s, block, pick);
      if (succ != UINT32_MAX && !s->blocks[succ].reachable) { s->blocks[succ].reachable = true; stack[top++] = succ; stack[top++] = 0; }
      continue;
    }
    post[posts++] = b;
    top -= 2;
  }
  for (uint32_t i = 0; i < posts; ++i) { order[n] = post[posts - 1 - i]; s->blocks[order[n]].order = n; ++n; }
  if (n < s->block_count) {
    for (uint32_t b = 0; b < s->block_count; ++b) {
      if (!s->blocks[b].reachable) {
        ssa_block_clear(s, b);
        s->blocks[b].preds.count = 0;
        s->blocks[b].kind = SB_EXIT;
      }
    }
  }
  /* Remove unreachable predecessors together with their phi operands, and detect back-edges. */
  bool has_loops = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    uint32_t kept = 0;
    for (uint32_t p = 0; p < block->preds.count; ++p) {
      uint32_t pred = block->preds.items[p];
      if (!s->blocks[pred].reachable) continue;
      if (s->blocks[pred].order >= i) has_loops = true;
      if (kept != p) {
        SSA_FOR_VAL(s, block, vid) {
          SsaValue *v = &s->values[vid];
          if (v->op != SO_PHI) break;
          s->lists[ssa_val_list(s, v) + kept] = s->lists[ssa_val_list(s, v) + p];
        }
        block->preds.items[kept] = pred;
      }
      ++kept;
    }
    if (kept != block->preds.count) {
      SSA_FOR_VAL(s, block, vid) {
        SsaValue *v = &s->values[vid];
        if (v->op != SO_PHI) break;
        ssa_set_val_count(s, v, kept);
      }
      block->preds.count = kept;
    }
  }
  s->has_loops = has_loops;
  s->cfg_dirty = false;
  *count = n;
  return order;
}
uint32_t *ssa_order(Ssa *s, uint32_t *count) {
  if (s->block_count + 1 > s->order_cap) {
    uint32_t cap = s->order_cap ? s->order_cap : 64;
    while (cap < s->block_count + 1) cap *= 2;
    uint32_t *buf = ssa_keep(s, (size_t)cap * sizeof(uint32_t));
    if (!buf) { ssa_out_of_memory(s); return NULL; }
    s->order_buf = buf;
    s->order_cap = cap;
  }
  return ssa_order_into(s, s->order_buf, count);
}
static uint32_t *ssa_order_temp(Ssa *s, uint32_t *count) {
  uint32_t *buf = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  return ssa_order_into(s, buf, count);
}
/* Jump threading for a block that only branches on a phi of its own: a
   predecessor whose incoming value is a constant goes straight to the
   successor it selects, and any other branches on its incoming value
   itself, which is available at its end. A comparison used only there
   then fuses into the branch instead of being materialized and tested. */
void ssa_replace(Ssa *s, uint32_t id, int32_t with);
/* Removes pred `from` of block b with its phi operands. A phi left with
   one incoming value becomes that value: an edge from a branch moves no
   phis. */
void ssa_drop_pred(Ssa *s, uint32_t b, uint32_t from) {
  SsaBlock *block = &s->blocks[b];
  for (uint32_t j = 0; j < block->preds.count; ++j) {
    if (block->preds.items[j] != from) continue;
    SSA_FOR_VAL(s, block, vid) {
      SsaValue *phi = &s->values[vid];
      if (phi->op != SO_PHI) break;
      for (uint32_t p = j; p + 1 < ssa_val_count(s, phi); ++p) s->lists[ssa_val_list(s, phi) + p] = s->lists[ssa_val_list(s, phi) + p + 1];
      ssa_set_val_count(s, phi, ssa_val_count(s, phi) - 1);
    }
    for (uint32_t p = j; p + 1 < block->preds.count; ++p) block->preds.items[p] = block->preds.items[p + 1];
    --block->preds.count;
    break;
  }
  if (block->preds.count != 1) return;
  SSA_FOR_VAL(s, block, vid) {
    uint32_t id = (uint32_t)vid;
    if (s->values[id].op != SO_PHI) break;
    ssa_replace(s, id, (int32_t)s->lists[ssa_val_list(s, &s->values[id])]);
  }
}
/* Loop unswitching, as LLVM's does without a profile: a loop that branches
   on a value computed before it runs as two copies, one per outcome, after
   a single test in the preheader. Only one small loop per function, whose
   exits are reached from the loop alone and see its values only through
   their phis, so no new phis are needed. */
bool ssa_dominates(Ssa *s, uint32_t a, uint32_t b);
/* One use of a loop value after the loop: operand `index` of value `id`,
   or control `index` of block `id` when `control`; `at` is where it is used
   (a phi's predecessor). */
typedef struct { uint32_t id, index, at; bool control; } SsaOutsideUse;
/* LCSSA for one loop value: a phi in every exit, and one in a join whose
   predecessors each lie below an exit, then each use after the loop reads
   the phi that dominates it. False, changing nothing, when some use is
   below neither. */
static bool ssa_close_value(Ssa *s, const uint32_t *order, uint32_t n, const bool *inside, int32_t value,
                            const uint32_t *exits, uint32_t exit_count, bool apply) {
  SsaOutsideUse uses[64]; uint32_t count = 0;
  for (uint32_t q = 0; q < n; ++q) {
    uint32_t ob = order[q];
    if (inside[ob]) continue;
    SsaBlock *block = &s->blocks[ob];
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) {
      if (controls[c] != value) continue;
      if (count == 64) return false;
      uses[count++] = (SsaOutsideUse){ob, c, ob, true};
    }
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      uint32_t operands = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < operands; ++o) {
        if (*ssa_slots[o] != value) continue;
        uint32_t at = v->op == SO_PHI ? block->preds.items[o] : ob;
        if (inside[at]) continue;
        if (count == 64) return false;
        uses[count++] = (SsaOutsideUse){id, o, at, false};
      }
    }
  }
  if (!count) return true;
  /* Each use lies below one exit, or below the join. */
  uint32_t join = UINT32_MAX;
  for (uint32_t u = 0; u < count; ++u) {
    bool below = false;
    for (uint32_t e = 0; e < exit_count && !below; ++e) below = ssa_dominates(s, exits[e], uses[u].at);
    if (below) continue;
    uint32_t candidate = uses[u].at;
    for (unsigned depth = 0; depth < 64; ++depth) {
      SsaBlock *c = &s->blocks[candidate];
      bool fed = c->preds.count > 1;
      for (uint32_t p = 0; p < c->preds.count && fed; ++p) {
        bool from_exit = false;
        for (uint32_t e = 0; e < exit_count && !from_exit; ++e) from_exit = ssa_dominates(s, exits[e], c->preds.items[p]);
        fed = from_exit;
      }
      if (fed) break;
      if (c->idom == candidate || c->idom == UINT32_MAX) { candidate = UINT32_MAX; break; }
      candidate = c->idom;
    }
    if (candidate == UINT32_MAX || (join != UINT32_MAX && join != candidate)) return false;
    join = candidate;
  }
  if (exit_count > 16 || (join != UINT32_MAX && s->blocks[join].preds.count > 64)) return false;
  for (uint32_t e = 0; e < exit_count; ++e) if (s->blocks[exits[e]].preds.count > 64) return false;
  if (!apply) return true;
  /* The phis, then the rewrite. */
  int32_t exit_phis[16];
  uint8_t cls = s->values[value].cls;
  for (uint32_t e = 0; e < exit_count; ++e) {
    int32_t items[64];
    uint32_t preds = s->blocks[exits[e]].preds.count;
    if (preds > 64) return false;
    for (uint32_t p = 0; p < preds; ++p) items[p] = value;
    exit_phis[e] = ssa_new_phi(s, exits[e], cls);
    if (s->failed) return false;
    ssa_set_val_list(s, &s->values[exit_phis[e]], ssa_list(s, items, preds));
    ssa_set_val_count(s, &s->values[exit_phis[e]], preds);
  }
  int32_t join_phi = -1;
  if (join != UINT32_MAX) {
    int32_t items[64];
    uint32_t preds = s->blocks[join].preds.count;
    if (preds > 64) return false;
    for (uint32_t p = 0; p < preds; ++p)
      for (uint32_t e = 0; e < exit_count; ++e)
        if (ssa_dominates(s, exits[e], s->blocks[join].preds.items[p])) { items[p] = exit_phis[e]; break; }
    join_phi = ssa_new_phi(s, join, cls);
    if (s->failed) return false;
    ssa_set_val_list(s, &s->values[join_phi], ssa_list(s, items, preds));
    ssa_set_val_count(s, &s->values[join_phi], preds);
  }
  for (uint32_t u = 0; u < count; ++u) {
    int32_t with = -1;
    if (join != UINT32_MAX && ssa_dominates(s, join, uses[u].at)) with = join_phi;
    for (uint32_t e = 0; e < exit_count && with < 0; ++e)
      if (ssa_dominates(s, exits[e], uses[u].at)) with = exit_phis[e];
    if (with < 0) { s->failed = true; return false; }
    if (uses[u].control) {
      SsaBlock *block = &s->blocks[uses[u].id];
      int32_t *controls[4] = {&block->control, &block->control2, &block->control3, &block->control4};
      *controls[uses[u].index] = with;
    } else {
      ssa_operands(s, uses[u].id, ssa_slots, SSA_MAX_OPERANDS);
      *ssa_slots[uses[u].index] = with;
    }
  }
  return true;
}
/* A cloned #asm gets its own record: ssa_asm_assign may choose its
   registers differently from the original's. */
bool ssa_clone_asm(Ssa *s, int32_t copy) {
  s->asm_blocks = ssa_grow(s, s->asm_blocks, &s->asm_capacity, s->asm_count + 1, sizeof(*s->asm_blocks));
  if (s->failed) return false;
  s->asm_blocks[s->asm_count] = s->asm_blocks[ssa_aux(s, &s->values[copy])];
  ssa_set_aux(s, &s->values[copy], s->asm_count++);
  return true;
}
bool ssa_unswitch(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->rv32 || s->ctx->t32) return false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, vid) s->values[vid].block = order[i];
  }
  enum { UNSWITCH_VALUES = 192 };
  bool *inside = ssa_temp_zero(s, (size_t)(s->block_count + 1) * (sizeof(bool)));
  uint32_t *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  if (!inside || !work) { ssa_out_of_memory(s); return false; }
  bool done = false;
  for (uint32_t i = 0; i < n && !done && !s->failed; ++i) {
    uint32_t header = order[i];
    SsaBlock *h = &s->blocks[header];
    /* One entry from a plain preheader; the rest are back edges. */
    uint32_t preheader = UINT32_MAX, entries = 0, latches = 0;
    for (uint32_t p = 0; p < h->preds.count; ++p) {
      uint32_t pred = h->preds.items[p];
      if (s->blocks[pred].order < h->order) { preheader = pred; ++entries; }
      else ++latches;
    }
    if (entries != 1 || !latches || s->blocks[preheader].kind != SB_PLAIN) continue;
    /* The loop: blocks that reach a back edge without passing the header. */
    for (uint32_t b = 0; b < s->block_count; ++b) inside[b] = false;
    uint32_t top = 0, blocks = 0, values = 0;
    inside[header] = true;
    for (uint32_t p = 0; p < h->preds.count; ++p) {
      uint32_t pred = h->preds.items[p];
      if (pred != preheader && !inside[pred]) { inside[pred] = true; work[top++] = pred; }
    }
    bool fits = true;
    while (top && fits) {
      uint32_t x = work[--top];
      if (!ssa_dominates(s, header, x)) fits = false;
      SsaBlock *xb = &s->blocks[x];
      for (uint32_t p = 0; p < xb->preds.count; ++p) {
        uint32_t pred = xb->preds.items[p];
        if (!inside[pred]) { inside[pred] = true; work[top++] = pred; }
      }
    }
    int32_t condition = -1;
    uint32_t branch = UINT32_MAX;
    for (uint32_t j = 0; j < n && fits; ++j) {
      uint32_t b = order[j];
      if (!inside[b]) continue;
      SsaBlock *block = &s->blocks[b];
      ++blocks; values += block->val_count;
      if (block->kind == SB_SWITCH || block->kind == SB_RETURN) fits = false;
      SSA_FOR_VAL(s, block, v_it) {
        if (!fits) break;
        uint32_t vid = (uint32_t)v_it;
        SsaValue *v = &s->values[vid];
        const SsaCallAbi *abi = v->op == SO_CALL ? ssa_call_abi(s, vid) : NULL;
        if (abi && abi->group_count) fits = false;
        if (v->op == SO_CALL && v->cond) fits = false;
      }
      uint64_t constant;
      if (branch == UINT32_MAX && block->kind == SB_IF && block->control >= 0 && !ssa_is_const(s, block->control, &constant) &&
          !inside[s->values[block->control].block] && block->succ[0] != block->succ[1]) {
        branch = b; condition = block->control;
      }
    }
    if (!fits || branch == UINT32_MAX || values > UNSWITCH_VALUES) continue;
    /* Exits come only from the loop. */
    for (uint32_t j = 0; j < n && fits; ++j) {
      uint32_t b = order[j];
      SsaBlock *block = &s->blocks[b];
      if (!inside[b]) continue;
      for (unsigned k = 0; k < ssa_successors(s, block); ++k) {
        uint32_t succ = ssa_successor(s, block, k);
        if (succ == UINT32_MAX || inside[succ]) continue;
        SsaBlock *exit = &s->blocks[succ];
        for (uint32_t p = 0; p < exit->preds.count; ++p) if (!inside[exit->preds.items[p]]) fits = false;
      }
    }
    /* Loop values leave only through exit phis (LCSSA). */
    uint32_t exits[16], exit_count = 0;
    for (uint32_t j = 0; j < n && fits; ++j) {
      uint32_t b = order[j];
      SsaBlock *block = &s->blocks[b];
      if (inside[b] || !block->preds.count || !inside[block->preds.items[0]]) continue;
      if (exit_count == 16) fits = false;
      else exits[exit_count++] = b;
    }
    /* Check every value first: phis go in only once the loop will be cloned. */
    for (unsigned apply = 0; apply < 2 && fits && !s->failed; ++apply)
      for (uint32_t j = 0; j < n && fits && !s->failed; ++j) {
        uint32_t b = order[j];
        if (!inside[b]) continue;
        for (int32_t value = s->blocks[b].first_val; value >= 0 && fits && !s->failed; value = s->val_links[value].next) {
          if (s->values[value].cls != SC_NONE &&
              !ssa_close_value(s, order, n, inside, value, exits, exit_count, apply != 0)) fits = false;
        }
      }
    if (s->failed) break;
    if (!fits) continue;
    /* Clone blocks, then values, then remap operands, preds and successors. */
    uint32_t *block_map = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
    uint32_t value_base = s->value_count;
    uint32_t *value_map = ssa_temp(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
    if (!block_map || !value_map) { ssa_out_of_memory(s); break; }
    uint32_t original_blocks = s->block_count;
    for (uint32_t b = 0; b < original_blocks; ++b) block_map[b] = b;
    for (uint32_t v = 0; v < value_base; ++v) value_map[v] = v;
    for (uint32_t j = 0; j < n && !s->failed; ++j) {
      uint32_t b = order[j];
      if (!inside[b]) continue;
      uint32_t copy = ssa_block(s);
      if (s->failed) break;
      SsaBlock *source = &s->blocks[b], *target = &s->blocks[copy];
      SsaList kept_preds = {0};
      *target = *source;
      ssa_block_init_values(target);
      target->preds = kept_preds;
      block_map[b] = copy;
    }
    for (uint32_t j = 0; j < n && !s->failed; ++j) {
      uint32_t b = order[j];
      if (!inside[b]) continue;
      for (int32_t vid = s->blocks[b].first_val; vid >= 0 && !s->failed; vid = s->val_links[vid].next) {
        uint32_t id = (uint32_t)vid;
        int32_t copy = ssa_value(s, block_map[b], SO_CONST, SC_INT, -1, -1, -1, 0, 0);
        if (s->failed) break;
        s->values[copy] = s->values[id];
        ssa_clone_extra(s, (uint32_t)copy);
        s->values[copy].block = block_map[b];
        if (s->val_check_origin) ssa_set_check_origin(s, (uint32_t)copy, ssa_check_origin(s, id));
        SsaValue *v = &s->values[copy];
        uint32_t words = v->op == SO_PHI || v->op == SO_ASM ? ssa_val_count(s, v) : v->op == SO_CALL ? 3 * ssa_val_count(s, v) : 0;
        if (v->op == SO_ASM && !ssa_clone_asm(s, copy)) break;
        if (words) {
          int32_t *items = ssa_temp(s, words * sizeof(int32_t));
          if (!items) { ssa_out_of_memory(s); break; }
          for (uint32_t w = 0; w < words; ++w) items[w] = (int32_t)s->lists[ssa_val_list(s, &s->values[copy]) + w];
          uint32_t list = ssa_list(s, items, words);
          ssa_set_val_list(s, &s->values[copy], list);
        }
        value_map[id] = (uint32_t)copy;
        ssa_block_append(s, block_map[b], (uint32_t)copy);
      }
    }
    if (s->failed) { break; }
    for (uint32_t v = value_base; v < s->value_count; ++v) {
      uint32_t count = ssa_operands(s, v, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t q = 0; q < count; ++q)
        if (*ssa_slots[q] >= 0 && (uint32_t)*ssa_slots[q] < value_base) *ssa_slots[q] = (int32_t)value_map[*ssa_slots[q]];
    }
    for (uint32_t j = 0; j < n && !s->failed; ++j) {
      uint32_t b = order[j];
      SsaBlock *source = &s->blocks[b];
      if (inside[b]) {
        SsaBlock *copy = &s->blocks[block_map[b]];
        int32_t *controls[4] = {&copy->control, &copy->control2, &copy->control3, &copy->control4};
        for (unsigned c = 0; c < 4; ++c) if (*controls[c] >= 0) *controls[c] = (int32_t)value_map[*controls[c]];
        for (unsigned k = 0; k < 2; ++k) if (copy->succ[k] != UINT32_MAX) copy->succ[k] = block_map[copy->succ[k]];
        for (uint32_t p = 0; p < source->preds.count; ++p) {
          uint32_t pred = source->preds.items[p];
          ssa_push(s, &s->blocks[block_map[b]].preds, block_map[pred]);
        }
        continue;
      }
      /* An exit gains the copy's edges, with the copy's incoming values. */
      uint32_t preds = source->preds.count;
      bool exit = false;
      for (uint32_t p = 0; p < preds; ++p) if (inside[source->preds.items[p]]) exit = true;
      if (!exit) continue;
      for (uint32_t p = 0; p < preds && !s->failed; ++p) {
        uint32_t pred = s->blocks[b].preds.items[p];
        ssa_push(s, &s->blocks[b].preds, block_map[pred]);
      }
      for (int32_t vid = s->blocks[b].first_val; vid >= 0 && !s->failed; vid = s->val_links[vid].next) {
        SsaValue *phi = &s->values[vid];
        if (phi->op != SO_PHI) break;
        int32_t *items = ssa_temp(s, 2 * preds * sizeof(int32_t));
        if (!items) { ssa_out_of_memory(s); break; }
        for (uint32_t p = 0; p < preds; ++p) {
          int32_t op = (int32_t)s->lists[ssa_val_list(s, phi) + p];
          items[p] = op;
          items[preds + p] = op >= 0 && (uint32_t)op < value_base ? (int32_t)value_map[op] : op;
        }
        uint32_t list = ssa_list(s, items, 2 * preds);
        phi = &s->values[vid];
        ssa_set_val_list(s, phi, list); ssa_set_val_count(s, phi, 2 * preds);
      }
    }
    /* The preheader tests once: the original loop takes the true side. */
    uint32_t copy_header = block_map[header], copy_branch = block_map[branch];
    SsaBlock *pre = &s->blocks[preheader];
    pre->kind = SB_IF; pre->control = condition;
    pre->succ[0] = header; pre->succ[1] = copy_header;
    SsaBlock *ch = &s->blocks[copy_header];
    for (uint32_t p = 0; p < ch->preds.count; ++p) if (ch->preds.items[p] == block_map[preheader]) ch->preds.items[p] = preheader;
    uint32_t yes = s->blocks[branch].succ[0], no = s->blocks[branch].succ[1];
    s->blocks[branch].kind = SB_PLAIN; s->blocks[branch].control = -1;
    ssa_drop_pred(s, no, branch);
    uint32_t copy_yes = s->blocks[copy_branch].succ[0];
    s->blocks[copy_branch].kind = SB_PLAIN; s->blocks[copy_branch].control = -1;
    s->blocks[copy_branch].succ[0] = s->blocks[copy_branch].succ[1];
    ssa_drop_pred(s, copy_yes, copy_branch);
    (void)yes;
    done = true;
    if (s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: loop unswitched (%u blocks)\n", s->f->name, blocks);
  }
  return done;
}
/* Counter replacement, as LLVM's loop strength reduction does: when the
   counter i (step 1, from a start no greater than the bound) is otherwise
   only compared unsigned against a constant bound N, and the header tests
   it on every iteration, i < N becomes j < N * c for the reduced j = i * c.
   No value of i reaches past N, and N * c does not wrap, so the order of
   every compared pair is kept; i itself then dies. */
static void ssa_replace_counter(Ssa *s, const uint32_t *order, uint32_t n, uint32_t header, uint32_t entry_block,
                                int32_t phi, int32_t next, int32_t reduced, int32_t advanced, int32_t start,
                                uint64_t step, uint64_t factor) {
  uint64_t first, bound = 0, scaled;
  if (step != 1 || !ssa_is_const(s, start, &first)) return;
  uint32_t compares[16], count = 0;
  bool tested = false, have_bound = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) if (controls[c] == phi || controls[c] == next) return;
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      if (v->dead || vid == next || vid == phi) continue;
      uint32_t operands = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      bool uses = false;
      for (uint32_t o = 0; o < operands; ++o) uses |= *ssa_slots[o] == phi || *ssa_slots[o] == next;
      if (!uses) continue;
      uint64_t limit;
      if (v->op != SO_CMP || (v->cond != CC_B && v->cond != CC_AE) || (v->a != phi && v->a != next) ||
          !ssa_is_const(s, v->b, &limit) || count == 16) return;
      if (have_bound && limit != bound) return;
      bound = limit; have_bound = true;
      compares[count++] = id;
      if (order[i] == header) tested = true;
    }
  }
  /* The phi's own operands are next and the start; next feeds only the phi. */
  if (!count || !tested || first > bound || __builtin_mul_overflow(bound, factor, &scaled)) return;
  int32_t limit = ssa_value(s, entry_block, SO_CONST, SC_INT, -1, -1, -1, (int64_t)scaled, 0);
  if (s->failed) return;
  ssa_block_append(s, entry_block, (uint32_t)limit);
  for (uint32_t i = 0; i < count; ++i) {
    SsaValue *v = &s->values[compares[i]];
    v->a = v->a == phi ? reduced : advanced;
    v->b = limit;
  }
}
/* Strength reduction: in a loop whose header carries i = phi(start, i + step),
   each i * c with a constant c that is no power of two becomes a phi of its
   own, j = phi(start * c, j + step * c). Wrapping arithmetic keeps j equal to
   i * c at every point the header dominates, so a multiply per iteration
   becomes an add. */
bool ssa_strength(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t header = order[i];
    if (s->blocks[header].preds.count != 2) continue;
    for (int32_t phi = s->blocks[header].first_val; phi >= 0 && !s->failed; phi = s->val_links[phi].next) {
      SsaBlock *h = &s->blocks[header];
      SsaValue *v = &s->values[phi];
      if (v->op != SO_PHI) break;
      if (v->dead || v->cls != SC_INT || ssa_val_count(s, v) != 2) continue;
      unsigned back = s->blocks[h->preds.items[0]].order >= h->order ? 0 : 1;
      uint32_t entry_block = h->preds.items[1 - back], back_block = h->preds.items[back];
      if (s->blocks[entry_block].order >= h->order || s->blocks[back_block].order < h->order) continue;
      int32_t start = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + 1 - back]);
      int32_t next = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + back]);
      uint64_t step, c, first;
      if (next < 0 || s->values[next].op != SO_ADD) continue;
      if (!(s->values[next].a == phi && ssa_is_const(s, s->values[next].b, &step)) &&
          !(s->values[next].b == phi && ssa_is_const(s, s->values[next].a, &step))) continue;
      uint32_t next_block = s->values[next].block;
      int32_t reduced = -1, advanced = -1;
      uint64_t factor = 0;
      for (uint32_t b = 0; b < n && !s->failed; ++b) {
        uint32_t bb = order[b];
        for (int32_t vid = s->blocks[bb].first_val; vid >= 0 && !s->failed; vid = s->val_links[vid].next) {
          uint32_t id = (uint32_t)vid;
          SsaValue *m = &s->values[id];
          if (m->dead || m->op != SO_MUL || m->cls != SC_INT) continue;
          if (!(m->a == phi && ssa_is_const(s, m->b, &c)) && !(m->b == phi && ssa_is_const(s, m->a, &c))) continue;
          if (c < 3 || !(c & (c - 1)) || (reduced >= 0 && c != factor)) continue;
          if (reduced < 0) {
            /* j's start in the entry block, its step after i's. */
            int32_t initial;
            if (ssa_is_const(s, start, &first)) initial = ssa_value(s, entry_block, SO_CONST, SC_INT, -1, -1, -1, (int64_t)(first * c), 0);
            else {
              int32_t multiplier = ssa_value(s, entry_block, SO_CONST, SC_INT, -1, -1, -1, (int64_t)c, 0);
              if (!s->failed) ssa_block_append(s, entry_block, (uint32_t)multiplier);
              initial = ssa_value(s, entry_block, SO_MUL, SC_INT, start, multiplier, -1, 0, 0);
            }
            if (!s->failed) ssa_block_append(s, entry_block, (uint32_t)initial);
            reduced = ssa_new_phi(s, header, SC_INT);
            int32_t increment = ssa_value(s, next_block, SO_CONST, SC_INT, -1, -1, -1, (int64_t)(step * c), 0);
            if (!s->failed) ssa_block_append(s, next_block, (uint32_t)increment);
            advanced = ssa_value(s, next_block, SO_ADD, SC_INT, reduced, increment, -1, 0, 0);
            if (!s->failed) ssa_block_append(s, next_block, (uint32_t)advanced);
            if (s->failed) return changed;
            int32_t items[2];
            items[1 - back] = initial; items[back] = advanced;
            ssa_set_val_list(s, &s->values[reduced], ssa_list(s, items, 2));
            ssa_set_val_count(s, &s->values[reduced], 2);
            factor = c;
          }
          ssa_replace(s, id, reduced);
          changed = true;
        }
      }
      if (reduced >= 0) ssa_replace_counter(s, order, n, header, entry_block, phi, next, reduced, advanced, start, step, factor);
    }
  }
  if (changed && s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: loop multiplies strength-reduced\n", s->f->name);
  return changed;
}
static void ssa_thread_edge(Ssa *s, uint32_t from, uint32_t via, uint32_t to) {
  SsaBlock *target = &s->blocks[to];
  uint32_t index = UINT32_MAX;
  for (uint32_t p = 0; p < target->preds.count; ++p) if (target->preds.items[p] == via) { index = p; break; }
  ssa_push(s, &target->preds, from);
  if (s->failed || index == UINT32_MAX) { s->failed = true; return; }
  for (int32_t vid = s->blocks[to].first_val; vid >= 0; vid = s->val_links[vid].next) {
    SsaValue *phi = &s->values[vid];
    if (phi->op != SO_PHI) break;
    int32_t items[256];
    if (ssa_val_count(s, phi) >= 256) { s->failed = true; return; }
    for (uint32_t p = 0; p < ssa_val_count(s, phi); ++p) items[p] = (int32_t)s->lists[ssa_val_list(s, phi) + p];
    items[ssa_val_count(s, phi)] = items[index];
    uint32_t list = ssa_list(s, items, ssa_val_count(s, phi) + 1);
    if (s->failed) return;
    phi = &s->values[vid];
    ssa_set_val_list(s, phi, list); ssa_set_val_count(s, phi, ssa_val_count(s, phi) + 1);
  }
}
void ssa_drop_pred_edge(Ssa *s, uint32_t block_id, uint32_t pred_index) {
  SsaBlock *block = &s->blocks[block_id];
  if (pred_index >= block->preds.count) return;
  for (uint32_t p = pred_index; p + 1 < block->preds.count; ++p)
    block->preds.items[p] = block->preds.items[p + 1];
  --block->preds.count;
  SSA_FOR_VAL(s, block, vid) {
    SsaValue *phi = &s->values[vid];
    if (phi->op != SO_PHI) break;
    if (pred_index < ssa_val_count(s, phi)) {
      for (uint32_t p = pred_index; p + 1 < ssa_val_count(s, phi); ++p)
        s->lists[ssa_val_list(s, phi) + p] = s->lists[ssa_val_list(s, phi) + p + 1];
      ssa_set_val_count(s, phi, ssa_val_count(s, phi) - 1);
    }
  }
}
void ssa_collapse_single_phis(Ssa *s, uint32_t block_id) {
  SsaBlock *block = &s->blocks[block_id];
  if (block->preds.count != 1) return;
  SSA_FOR_VAL(s, block, vid) {
    uint32_t id = (uint32_t)vid;
    if (s->values[id].op == SO_COPY) continue;
    if (s->values[id].op != SO_PHI) break;
    if (!s->values[id].dead && ssa_val_count(s, &s->values[id]) == 1)
      ssa_replace(s, id, (int32_t)s->lists[ssa_val_list(s, &s->values[id])]);
  }
}
static bool ssa_condition_holds(Cond cond, uint64_t a, uint64_t b);
static inline bool ssa_cloneable_op(uint8_t op) {
  return ssa_op_is_cloneable(op);
}
/* Whether redirecting an edge from `from -> b` directly to `to` (with `to`'s
   own phis updated via `map`) leaves no direct use of any value defined in `b`
   reachable from `to` without first re-entering `b`. */
bool ssa_can_bypass_block(Ssa *s, uint32_t b, uint32_t to) {
  SsaMark mark = ssa_mark(s);
  uint8_t *seen = ssa_temp_zero(s, s->block_count + 1);
  uint32_t *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  if (!seen || !work) { ssa_rewind(s, mark); return false; }
  uint32_t top = 0;
  seen[to] = 1;
  work[top++] = to;
  bool ok = true;
  while (top && ok) {
    uint32_t x = work[--top];
    if (x == b) continue;
    SsaBlock *xb = &s->blocks[x];
    int32_t controls[4] = {xb->control, xb->control2, xb->control3, xb->control4};
    for (unsigned c = 0; c < 4 && ok; ++c) {
      int32_t op = ssa_resolve(s, controls[c]);
      if (op >= 0 && !s->values[op].dead && s->values[op].block == b) ok = false;
    }
    SSA_FOR_VAL(s, xb, v_it) {
      if (!ok) break;
      uint32_t uid = (uint32_t)v_it;
      SsaValue *u = &s->values[uid];
      if (u->dead) continue;
      if (u->op == SO_PHI) {
        for (uint32_t p = 0; p < ssa_val_count(s, u) && p < xb->preds.count && ok; ++p) {
          if (x == to && xb->preds.items[p] == b) continue;
          int32_t op = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, u) + p]);
          if (op >= 0 && !s->values[op].dead && s->values[op].block == b) ok = false;
        }
      } else {
        uint32_t c = ssa_operands(s, uid, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t q = 0; q < c && ok; ++q) {
          int32_t op = ssa_resolve(s, *ssa_slots[q]);
          if (op >= 0 && !s->values[op].dead && s->values[op].block == b) ok = false;
        }
      }
    }
    uint32_t sc = ssa_successors(s, xb);
    for (uint32_t si = 0; si < sc && ok; ++si) {
      uint32_t next = ssa_successor(s, xb, si);
      if (next < s->block_count && next != b && !seen[next]) {
        seen[next] = 1;
        work[top++] = next;
      }
    }
  }
  ssa_rewind(s, mark);
  return ok;
}
/* A jump table on a phi of its own block, as `case kind(value)` has once
   `kind` expands to `if value == nil { .Missing } else { value.kind }`:
   each predecessor whose incoming value is a constant goes straight to the
   arm that constant selects. The other arms then have only the predecessors
   that read the field, so the nil test and the alignment check before that
   read dominate them and their own checks of `value` fold away. The block
   may hold only phis and constants, and the arm may use nothing else of it
   (ssa_can_bypass_block); its phis take the value the bypassed edge brought. */
bool ssa_thread_switch(Ssa *s, uint32_t b) {
  SsaBlock *block = &s->blocks[b];
  if (!block->reachable || block->kind != SB_SWITCH || block->preds.count < 2) return false;
  int32_t phi_id = ssa_resolve(s, block->control);
  if (phi_id < 0 || s->values[phi_id].dead || s->values[phi_id].op != SO_PHI || s->values[phi_id].block != b ||
      ssa_val_count(s, &s->values[phi_id]) != block->preds.count)
    return false;
  SSA_FOR_VAL(s, block, vid) {
    SsaValue *v = &s->values[vid];
    if (!v->dead && v->op != SO_PHI && v->op != SO_CONST) return false;
  }
  uint64_t minimum_bits = 0;
  if (!ssa_is_const(s, ssa_resolve(s, block->control2), &minimum_bits)) return false;
  bool changed = false;
  for (uint32_t j = block->preds.count; j-- > 0 && !s->failed;) {
    block = &s->blocks[b];
    if (block->preds.count <= 1) break;
    uint32_t from = block->preds.items[j];
    if (from == b) continue;
    SsaBlock *pred = &s->blocks[from];
    unsigned edge;
    if (pred->kind == SB_PLAIN && pred->succ[0] == b) edge = 0;
    else if (pred->kind == SB_IF && pred->succ[0] != pred->succ[1] && (pred->succ[0] == b || pred->succ[1] == b))
      edge = pred->succ[0] == b ? 0 : 1;
    else continue;
    uint64_t value;
    if (!ssa_is_const(s, ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, &s->values[phi_id]) + j]), &value)) continue;
    uint64_t slot = value - minimum_bits;
    uint32_t entries = s->lists[block->table + 1];
    uint32_t to = slot < entries ? s->lists[block->table + 3 + slot] : s->lists[block->table + 2];
    if (to == b || to == from || to >= s->block_count) continue;
    SsaBlock *tb = &s->blocks[to];
    uint32_t via = UINT32_MAX;
    bool already = false;
    for (uint32_t p = 0; p < tb->preds.count; ++p) {
      if (tb->preds.items[p] == b && via == UINT32_MAX) via = p;
      if (tb->preds.items[p] == from) already = true;
    }
    if (via == UINT32_MAX || already || !ssa_can_bypass_block(s, b, to)) continue;
    /* The arm's phis take what the edge from b carried: a phi of b gives
       its incoming value from `from`; a value of b, other than a phi, cannot
       be carried. */
    bool carried = true;
    SSA_FOR_VAL(s, tb, vid) {
      if (!carried) break;
      SsaValue *tp = &s->values[vid];
      if (tp->op != SO_PHI) break;
      if (tp->dead) continue;
      int32_t in = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, tp) + via]);
      if (ssa_val_count(s, tp) >= 255 || (in >= 0 && s->values[in].block == b && s->values[in].op != SO_PHI && !s->values[in].dead))
        carried = false;
    }
    if (!carried) continue;
    for (int32_t vid = s->blocks[to].first_val; vid >= 0 && !s->failed; vid = s->val_links[vid].next) {
      SsaValue *tp = &s->values[vid];
      if (tp->op != SO_PHI) break;
      if (tp->dead) continue;
      uint32_t tpc = ssa_val_count(s, tp), tpl = ssa_val_list(s, tp);
      if (via >= tpc || tpc >= 255) continue;
      int32_t items[256];
      for (uint32_t p = 0; p < tpc; ++p) items[p] = (int32_t)s->lists[tpl + p];
      int32_t in = ssa_resolve(s, items[via]);
      if (in >= 0 && s->values[in].block == b && s->values[in].op == SO_PHI && !s->values[in].dead)
        in = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, &s->values[in]) + j]);
      items[tpc] = in;
      uint32_t list = ssa_list(s, items, tpc + 1);
      if (s->failed) return changed;
      tp = &s->values[vid];
      ssa_set_list(s, tp, list, tpc + 1);
    }
    ssa_push(s, &s->blocks[to].preds, from);
    if (s->failed) return changed;
    s->blocks[from].succ[edge] = to;
    ssa_drop_pred_edge(s, b, j);
    changed = true;
  }
  if (changed && s->blocks[b].preds.count == 1) ssa_collapse_single_phis(s, b);
  return changed;
}
/* Thread and specialize branches on constant-set phis (e.g. state machines and
   unrolled short loops whose count comes from a multi-way if/else chain). */
static bool ssa_thread_const_phis(Ssa *s, const uint32_t *initial_order, uint32_t initial_n) {
  if (s->ctx->debug_mode || !ssa_pass_on("thread_const_phis") || s->block_count > 2048 ||
      (initial_order && initial_n < 2)) return false;
  bool any_changed = false;
  uint32_t total_cloned = 0;
  for (unsigned iter = 0; iter < 24 && !s->failed; ++iter) {
    uint32_t n = 0;
    const uint32_t *order;
    if (iter == 0 && initial_order) {
      order = initial_order;
      n = initial_n;
    } else {
      order = ssa_order_temp(s, &n);
      if (!order || s->failed || n < 2) break;
    }
    bool changed = false;
    /* Collapse trivial single-predecessor plain edges a -> b so cascaded
       constant-phi branches expose the next test in the same block. */
    if (iter > 0) {
      for (uint32_t i = 0; i < n && !s->failed; ++i) {
        uint32_t a = order[i];
        SsaBlock *ab = &s->blocks[a];
        if (!ab->reachable || ab->kind != SB_PLAIN) continue;
        uint32_t b = ab->succ[0];
        if (b == a || b >= s->block_count) continue;
        SsaBlock *bb = &s->blocks[b];
        if (bb->preds.count != 1 || bb->preds.items[0] != a || bb->kind == SB_SWITCH) continue;
        if (bb->kind == SB_IF && bb->succ[0] == bb->succ[1]) continue;
        ssa_collapse_single_phis(s, b);
        SSA_FOR_VAL_SAFE(s, bb, vid, nxt) {
          if (s->values[vid].dead || s->values[vid].op == SO_PHI)
            ssa_block_unlink(s, b, (uint32_t)vid);
        }
        ssa_block_splice_append(s, a, b);
        if (s->failed) break;
        ab = &s->blocks[a]; bb = &s->blocks[b];
        ab->kind = bb->kind;
        ab->succ[0] = bb->succ[0]; ab->succ[1] = bb->succ[1];
        ab->control = bb->control; ab->control2 = bb->control2;
        ab->control3 = bb->control3; ab->control4 = bb->control4;
        ab->table = bb->table;
        uint32_t sc = ssa_successors(s, ab);
        for (uint32_t si = 0; si < sc; ++si) {
          uint32_t succ = ssa_successor(s, ab, si);
          if (succ >= s->block_count) continue;
          SsaBlock *sb = &s->blocks[succ];
          for (uint32_t p = 0; p < sb->preds.count; ++p)
            if (sb->preds.items[p] == b) sb->preds.items[p] = a;
        }
        ssa_block_clear(s, b); bb->preds.count = 0;
        bb->kind = SB_EXIT; bb->control = -1; bb->reachable = false;
        changed = true;
      }
      if (changed) {
        ssa_resolve_all(s);
        any_changed = true;
        continue;
      }
    }
    /* Fast pre-scan: skip value->block walk and full-function use counting when
       no block can flatten a multi-pred phi-only join or fold/thread a constant-phi branch. */
    {
      bool has_candidate = false;
      for (uint32_t i = 0; i < n; ++i) {
        uint32_t b = order[i];
        SsaBlock *bl = &s->blocks[b];
        if (!bl->reachable) continue;
        if (bl->kind == SB_PLAIN && bl->preds.count >= 2) {
          uint32_t succ = bl->succ[0];
          if (succ != b && succ < s->block_count && s->blocks[succ].reachable &&
              s->blocks[succ].preds.count >= 2 &&
              s->blocks[succ].preds.count - 1 + bl->preds.count <= 255) {
            SsaBlock *sb = &s->blocks[succ];
            bool phis_only = true;
            SSA_FOR_VAL(s, bl, vid) {
              SsaValue *v = &s->values[vid];
              if (!v->dead && v->op != SO_PHI) { phis_only = false; break; }
            }
            if (phis_only) {
              uint32_t via_hits = 0;
              for (uint32_t p = 0; p < sb->preds.count; ++p)
                if (sb->preds.items[p] == b) ++via_hits;
              bool preds_ok = via_hits == 1;
              for (uint32_t p = 0; p < bl->preds.count && preds_ok; ++p) {
                uint32_t mp = bl->preds.items[p];
                if (mp == b || mp == succ || s->blocks[mp].kind == SB_SWITCH) { preds_ok = false; break; }
                for (uint32_t q = 0; q < sb->preds.count; ++q)
                  if (sb->preds.items[q] == mp) { preds_ok = false; break; }
              }
              if (preds_ok) {
                has_candidate = true;
                break;
              }
            }
          }
        } else if (bl->kind == SB_IF && bl->control >= 0 && bl->succ[0] != bl->succ[1] &&
                   bl->succ[0] != b && bl->succ[1] != b) {
          int32_t ctrl = ssa_resolve(s, bl->control);
          if (ctrl >= 0 && !s->values[ctrl].dead) {
            uint8_t op = s->values[ctrl].op;
            if (op == SO_CONST) {
              has_candidate = true;
              break;
            }
            if (bl->preds.count >= 2 && op == SO_PHI) {
              SsaValue *pv = &s->values[ctrl];
              for (uint32_t p = 0; p < ssa_val_count(s, pv); ++p) {
                int32_t inc = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, pv) + p]);
                if (inc >= 0 && s->values[inc].op == SO_CONST && s->values[inc].cls == SC_INT) {
                  has_candidate = true;
                  break;
                }
              }
              if (has_candidate) break;
            }
            if (op == SO_CMP) {
              int32_t ca = ssa_resolve(s, s->values[ctrl].a), cb = ssa_resolve(s, s->values[ctrl].b);
              if (ca >= 0 && cb >= 0) {
                uint8_t oa = s->values[ca].op, ob = s->values[cb].op;
                if (oa == SO_CONST && ob == SO_CONST) {
                  has_candidate = true;
                  break;
                }
                if (bl->preds.count >= 2 &&
                    ((oa == SO_PHI && ob == SO_CONST) || (ob == SO_PHI && oa == SO_CONST))) {
                  SsaValue *pv = &s->values[oa == SO_PHI ? ca : cb];
                  for (uint32_t p = 0; p < ssa_val_count(s, pv); ++p) {
                    int32_t inc = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, pv) + p]);
                    if (inc >= 0 && s->values[inc].op == SO_CONST && s->values[inc].cls == SC_INT) {
                      has_candidate = true;
                      break;
                    }
                  }
                  if (has_candidate) break;
                }
              }
            }
          }
        }
      }
      if (!has_candidate) break;
    }
    /* Keep value->block accurate on first real work iteration (subsequent
       iterations maintain it incrementally on moved/cloned values). */
    if (!any_changed) {
      for (uint32_t i = 0; i < n; ++i) {
        SsaBlock *block = &s->blocks[order[i]];
        SSA_FOR_VAL(s, block, vid)
          s->values[vid].block = order[i];
      }
    }
    uint32_t *uses = ssa_temp_zero(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
    if (!uses) { ssa_out_of_memory(s); break; }
    const bool has_cp = s->has_copies;
    const SsaValue *vals = s->values;
    const uint32_t *lists = s->lists;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->kind == SB_IF || block->kind == SB_RETURN || block->kind == SB_SWITCH) {
        int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
        for (unsigned c = 0; c < 4; ++c) {
          int32_t r = has_cp ? ssa_resolve_fast(vals, controls[c]) : controls[c];
          if (r >= 0) ++uses[r];
        }
      }
      SSA_FOR_VAL(s, block, vid) {
        const SsaValue *v = &vals[vid];
        if (v->dead) continue;
        uint8_t vkind = ssa_op_info[v->op].arg_kind;
        if (vkind == SSA_OP_ARG_NONE) continue;
        if (vkind == SSA_OP_ARG_LIST) {
          const uint32_t *list = lists + ssa_val_list(s, v);
          for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) {
            int32_t r = has_cp ? ssa_resolve_fast(vals, (int32_t)list[j]) : (int32_t)list[j];
            if (r >= 0) ++uses[r];
          }
        } else if (vkind == SSA_OP_ARG_CALL) {
          const uint32_t *list = lists + ssa_val_list(s, v);
          for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) {
            int32_t r = has_cp ? ssa_resolve_fast(vals, (int32_t)list[3 * j]) : (int32_t)list[3 * j];
            if (r >= 0) ++uses[r];
          }
        } else {
          int32_t a = has_cp ? ssa_resolve_fast(vals, v->a) : v->a;
          int32_t b = has_cp ? ssa_resolve_fast(vals, v->b) : v->b;
          int32_t c = has_cp ? ssa_resolve_fast(vals, v->c) : v->c;
          if (a >= 0) ++uses[a];
          if (b >= 0) ++uses[b];
          if (c >= 0) ++uses[c];
        }
      }
    }
    /* Flatten phi-only plain join blocks m -> b (from nested if/else-if chains)
       directly into b so all constant incoming arms meet at b's branch. */
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      uint32_t m = order[i];
      SsaBlock *mb = &s->blocks[m];
      if (!mb->reachable || mb->kind != SB_PLAIN || mb->preds.count < 2) continue;
      uint32_t b = mb->succ[0];
      if (b == m || b >= s->block_count) continue;
      SsaBlock *bb = &s->blocks[b];
      if (!bb->reachable || bb->preds.count < 2) continue;
      if (bb->preds.count - 1 + mb->preds.count > 255) continue;
      /* Check m holds only phis and has a single edge to b. */
      bool phis_only = true;
      SSA_FOR_VAL(s, mb, vid) {
        SsaValue *v = &s->values[vid];
        if (!v->dead && v->op != SO_PHI) { phis_only = false; break; }
      }
      if (!phis_only) continue;
      uint32_t via_idx = UINT32_MAX, via_hits = 0;
      for (uint32_t p = 0; p < bb->preds.count; ++p)
        if (bb->preds.items[p] == m) { via_idx = p; ++via_hits; }
      if (via_hits != 1) continue;
      /* Ensure no pred of m is m, b, SB_SWITCH, or already a pred of b. */
      bool preds_ok = true;
      for (uint32_t p = 0; p < mb->preds.count && preds_ok; ++p) {
        uint32_t mp = mb->preds.items[p];
        if (mp == m || mp == b || s->blocks[mp].kind == SB_SWITCH) { preds_ok = false; break; }
        for (uint32_t q = 0; q < bb->preds.count; ++q)
          if (bb->preds.items[q] == mp) { preds_ok = false; break; }
      }
      if (!preds_ok) continue;
      /* Every phi in m must only be used by b's phis at via_idx. */
      bool phi_uses_ok = true;
      SSA_FOR_VAL(s, mb, qvid) {
        if (!phi_uses_ok) break;
        uint32_t qid = (uint32_t)qvid;
        SsaValue *qv = &s->values[qid];
        if (qv->dead) continue;
        if (ssa_val_count(s, qv) != mb->preds.count) { phi_uses_ok = false; break; }
        uint32_t b_uses = 0;
        SSA_FOR_VAL(s, bb, bvid) {
          SsaValue *bp = &s->values[bvid];
          if (bp->op != SO_PHI) break;
          if (!bp->dead && via_idx < ssa_val_count(s, bp) && ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, bp) + via_idx]) == (int32_t)qid)
            ++b_uses;
        }
        if (b_uses != uses[qid]) phi_uses_ok = false;
      }
      if (!phi_uses_ok) continue;
      /* Redirect m's predecessors to b and splice m's phis into b's phis. */
      uint32_t m_preds = mb->preds.count;
      for (uint32_t p = 0; p < m_preds; ++p) {
        SsaBlock *pb = &s->blocks[mb->preds.items[p]];
        if (pb->kind == SB_PLAIN && pb->succ[0] == m) pb->succ[0] = b;
        else if (pb->kind == SB_IF) {
          if (pb->succ[0] == m) pb->succ[0] = b;
          if (pb->succ[1] == m) pb->succ[1] = b;
        }
      }
      bb->preds.items[via_idx] = mb->preds.items[0];
      for (uint32_t p = 1; p < m_preds && !s->failed; ++p)
        ssa_push(s, &s->blocks[b].preds, mb->preds.items[p]);
      if (s->failed) break;
      bb = &s->blocks[b]; mb = &s->blocks[m];
      for (int32_t bvid = bb->first_val; bvid >= 0 && !s->failed; bvid = s->val_links[bvid].next) {
        SsaValue *bp = &s->values[bvid];
        if (bp->op != SO_PHI) break;
        int32_t items[256];
        uint32_t old_count = ssa_val_count(s, bp);
        for (uint32_t p = 0; p < old_count; ++p) items[p] = (int32_t)s->lists[ssa_val_list(s, bp) + p];
        int32_t orig = ssa_resolve(s, items[via_idx]);
        bool from_m = orig >= 0 && !s->values[orig].dead && s->values[orig].op == SO_PHI && s->values[orig].block == m;
        items[via_idx] = from_m ? ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, &s->values[orig])]) : orig;
        for (uint32_t p = 1; p < m_preds; ++p)
          items[old_count + p - 1] = from_m ? ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, &s->values[orig]) + p]) : orig;
        uint32_t list = ssa_list(s, items, old_count + m_preds - 1);
        if (s->failed) break;
        bp = &s->values[bvid];
        ssa_set_val_list(s, bp, list); ssa_set_val_count(s, bp, old_count + m_preds - 1);
      }
      mb = &s->blocks[m];
      SSA_FOR_VAL(s, mb, vid) s->values[vid].dead = true;
      ssa_block_clear(s, m); mb->preds.count = 0;
      mb->kind = SB_EXIT; mb->control = -1; mb->reachable = false;
      changed = true;
    }
    if (changed) {
      ssa_resolve_all(s);
      any_changed = true;
      continue;
    }
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      uint32_t b = order[i];
      SsaBlock *block = &s->blocks[b];
      if (!block->reachable || block->kind != SB_IF || block->control < 0) continue;
      uint32_t yes = block->succ[0], no = block->succ[1];
      if (yes == no || yes == b || no == b) continue;
      int32_t ctrl = ssa_resolve(s, block->control);
      if (ctrl < 0 || s->values[ctrl].dead) continue;
      /* Fold branches whose condition became constant after collapsing phis. */
      uint64_t cv0, cv1;
      bool folded = false, fold_res = false;
      if (ssa_is_const(s, ctrl, &cv0)) {
        folded = true; fold_res = cv0 != 0;
      } else if (s->values[ctrl].op == SO_CMP &&
                 ssa_is_const(s, ssa_resolve(s, s->values[ctrl].a), &cv0) &&
                 ssa_is_const(s, ssa_resolve(s, s->values[ctrl].b), &cv1)) {
        folded = true; fold_res = ssa_condition_holds(s->values[ctrl].cond, cv0, cv1);
      }
      if (folded) {
        uint32_t keep = fold_res ? yes : no, drop = fold_res ? no : yes;
        block->kind = SB_PLAIN; block->succ[0] = keep; block->succ[1] = UINT32_MAX; block->control = -1;
        SsaBlock *db = &s->blocks[drop];
        for (uint32_t p = db->preds.count; p-- > 0;)
          if (db->preds.items[p] == b) { ssa_drop_pred_edge(s, drop, p); break; }
        if (db->preds.count == 1) ssa_collapse_single_phis(s, drop);
        changed = true;
        continue;
      }
      if (block->preds.count < 2 || s->values[ctrl].block != b) continue;
      int32_t phi_id = -1, cmp_id = -1;
      bool phi_is_a = true;
      uint64_t cmp_const = 0;
      uint8_t cmp_cond = 0;
      if (s->values[ctrl].op == SO_PHI) {
        phi_id = ctrl;
      } else if (s->values[ctrl].op == SO_CMP && uses[ctrl] == 1) {
        SsaValue *cv = &s->values[ctrl];
        int32_t ca = ssa_resolve(s, cv->a), cb = ssa_resolve(s, cv->b);
        if (ca >= 0 && !s->values[ca].dead && s->values[ca].op == SO_PHI && s->values[ca].block == b &&
            ssa_is_const(s, cb, &cmp_const)) {
          phi_id = ca; cmp_id = ctrl; phi_is_a = true; cmp_cond = cv->cond;
        } else if (cb >= 0 && !s->values[cb].dead && s->values[cb].op == SO_PHI && s->values[cb].block == b &&
                   ssa_is_const(s, ca, &cmp_const)) {
          phi_id = cb; cmp_id = ctrl; phi_is_a = false; cmp_cond = cv->cond;
        } else continue;
      } else continue;
      if (ssa_val_count(s, &s->values[phi_id]) != block->preds.count) continue;
      /* Check A: if every incoming constant evaluates to the same branch target,
         fold the branch directly. */
      bool all_same = true, first_res = false;
      for (uint32_t p = 0; p < block->preds.count; ++p) {
        int32_t inc = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, &s->values[phi_id]) + p]);
        uint64_t cval;
        if (!ssa_is_const(s, inc, &cval)) { all_same = false; break; }
        bool res = cmp_id < 0 ? (cval != 0)
                              : ssa_condition_holds(cmp_cond, phi_is_a ? cval : cmp_const, phi_is_a ? cmp_const : cval);
        if (p == 0) first_res = res;
        else if (res != first_res) { all_same = false; break; }
      }
      if (all_same) {
        uint32_t keep = first_res ? yes : no, drop = first_res ? no : yes;
        block->kind = SB_PLAIN; block->succ[0] = keep; block->succ[1] = UINT32_MAX; block->control = -1;
        SsaBlock *db = &s->blocks[drop];
        for (uint32_t p = db->preds.count; p-- > 0;)
          if (db->preds.items[p] == b) { ssa_drop_pred_edge(s, drop, p); break; }
        if (db->preds.count == 1) ssa_collapse_single_phis(s, drop);
        changed = true;
        continue;
      }
      /* Check B: thread/specialize constant incoming edges whose target does not
         directly use values defined in `b`. */
      uint32_t body_ops = 0;
      bool body_ok = true;
      SSA_FOR_VAL(s, block, v_it) {
        uint32_t vid = (uint32_t)v_it;
        SsaValue *v = &s->values[vid];
        if (v->dead || v->op == SO_PHI || (int32_t)vid == cmp_id) continue;
        if (!ssa_cloneable_op(v->op)) { body_ok = false; break; }
        ++body_ops;
      }
      if (!body_ok || body_ops > 24) continue;
      bool can_yes = false, can_no = false, checked_yes = false, checked_no = false;
      for (uint32_t j = block->preds.count; j-- > 0 && !s->failed;) {
        block = &s->blocks[b];
        if (block->preds.count <= 1 || total_cloned + body_ops > 96) break;
        uint32_t from = block->preds.items[j];
        SsaBlock *pred = &s->blocks[from];
        int edge_slot = -1;
        if (from != b && pred->kind == SB_PLAIN && pred->succ[0] == b) {
          edge_slot = 0;
        } else if (from != b && body_ops == 0 && pred->kind == SB_IF && pred->succ[0] != pred->succ[1]) {
          if (pred->succ[0] == b) edge_slot = 0;
          else if (pred->succ[1] == b) edge_slot = 1;
        }
        if (edge_slot < 0) continue;
        int32_t inc = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, &s->values[phi_id]) + j]);
        uint64_t cval;
        if (!ssa_is_const(s, inc, &cval)) continue;
        bool res = cmp_id < 0 ? (cval != 0)
                              : ssa_condition_holds(cmp_cond, phi_is_a ? cval : cmp_const, phi_is_a ? cmp_const : cval);
        uint32_t to = res ? yes : no;
        if (to == b || to == from) continue;
        /* Avoid creating a duplicate predecessor edge from `from` into `to`. */
        {
          SsaBlock *tb_chk = &s->blocks[to];
          bool dup = false;
          for (uint32_t p = 0; p < tb_chk->preds.count; ++p)
            if (tb_chk->preds.items[p] == from) { dup = true; break; }
          if (dup) continue;
        }
        bool bypass;
        if (res) { if (!checked_yes) { can_yes = ssa_can_bypass_block(s, b, yes); checked_yes = true; } bypass = can_yes; }
        else { if (!checked_no) { can_no = ssa_can_bypass_block(s, b, no); checked_no = true; } bypass = can_no; }
        if (!bypass) continue;
        /* Check `to` has room in its phis. */
        SsaBlock *tb = &s->blocks[to];
        uint32_t via_idx = UINT32_MAX;
        for (uint32_t p = 0; p < tb->preds.count; ++p)
          if (tb->preds.items[p] == b) { via_idx = p; break; }
        if (via_idx == UINT32_MAX) continue;
        bool phi_room = true;
        SSA_FOR_VAL(s, tb, vid) {
          SsaValue *tp = &s->values[vid];
          if (tp->op != SO_PHI) break;
          if (ssa_val_count(s, tp) >= 255) { phi_room = false; break; }
        }
        if (!phi_room) continue;
        /* Map every value in `b`: phis -> incoming from `from`, body ops -> cloned into `from`. */
        uint32_t bcount = block->val_count;
        int32_t map_orig[64], map_new[64];
        uint32_t map_n = 0;
        if (bcount > 64) continue;
        for (int32_t v_it = s->blocks[b].first_val; v_it >= 0 && !s->failed; v_it = s->val_links[v_it].next) {
          uint32_t vid = (uint32_t)v_it;
          SsaValue *v = &s->values[vid];
          if (v->dead || (int32_t)vid == cmp_id) continue;
          if (v->op == SO_PHI) {
            map_orig[map_n] = (int32_t)vid;
            map_new[map_n] = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + j]);
            ++map_n;
          } else {
            int32_t copy = ssa_value(s, from, SO_CONST, SC_INT, -1, -1, -1, 0, 0);
            if (s->failed) break;
            s->values[copy] = s->values[vid];
            ssa_clone_extra(s, (uint32_t)copy);
            if (s->val_check_origin) ssa_set_check_origin(s, (uint32_t)copy, ssa_check_origin(s, vid));
            s->values[copy].block = from;
            uint32_t oc = ssa_operands(s, (uint32_t)copy, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t q = 0; q < oc; ++q) {
              int32_t op = ssa_resolve(s, *ssa_slots[q]);
              for (uint32_t m = 0; m < map_n; ++m)
                if (map_orig[m] == op) { op = map_new[m]; break; }
              *ssa_slots[q] = op;
            }
            ssa_block_append(s, from, (uint32_t)copy);
            map_orig[map_n] = (int32_t)vid;
            map_new[map_n] = copy;
            ++map_n;
            ++total_cloned;
          }
        }
        if (s->failed) break;
        s->blocks[from].succ[edge_slot] = to;
        /* Append `from` to `to->preds` and mapped incoming values to `to`'s phis. */
        ssa_push(s, &s->blocks[to].preds, from);
        if (s->failed) break;
        for (int32_t tv = s->blocks[to].first_val; tv >= 0 && !s->failed; tv = s->val_links[tv].next) {
          SsaValue *tp = &s->values[tv];
          if (tp->op != SO_PHI) break;
          int32_t items[256];
          for (uint32_t p = 0; p < ssa_val_count(s, tp); ++p) items[p] = (int32_t)s->lists[ssa_val_list(s, tp) + p];
          int32_t val = ssa_resolve(s, items[via_idx]);
          for (uint32_t m = 0; m < map_n; ++m)
            if (map_orig[m] == val) { val = map_new[m]; break; }
          items[ssa_val_count(s, tp)] = val;
          uint32_t list = ssa_list(s, items, ssa_val_count(s, tp) + 1);
          if (s->failed) break;
          tp = &s->values[tv];
          ssa_set_val_list(s, tp, list); ssa_set_val_count(s, tp, ssa_val_count(s, tp) + 1);
        }
        ssa_drop_pred_edge(s, b, j);
        changed = true;
      }
      if (s->blocks[b].preds.count == 1) {
        ssa_collapse_single_phis(s, b);
        changed = true;
      }
    }
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      if (ssa_thread_switch(s, order[i])) changed = true;
    }
    if (!changed) break;
    ssa_resolve_all(s);
    any_changed = true;
  }
  return any_changed;
}
void ssa_dominators(Ssa *s, const uint32_t *order, uint32_t n);
static bool ssa_thread_diamond(Ssa *s, const uint32_t *order, uint32_t n) {
  /* Diamond re-threading: H: if c goto T else F; T -> J; F -> J; J (phis only):
     if c goto Y else N, where Y and N have sole pred J. Redirects T -> Y and
     F -> N, rewriting J's phis (inserting a join phi at M when a use is reached
     from both Y and N). Eliminates redundant condition re-tests like `at_end || peek == ...`. */
  if (s->ctx->debug_mode || !ssa_pass_on("thread_diamond")) return false;
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    SsaBlock *jb = &s->blocks[b];
    if (jb->kind != SB_IF || jb->control < 0 || jb->preds.count != 2) continue;
    uint32_t yes = jb->succ[0], no = jb->succ[1];
    if (yes == no || yes == b || no == b || yes >= s->block_count || no >= s->block_count) continue;
    bool yes_sole = s->blocks[yes].preds.count == 1 && s->blocks[yes].preds.items[0] == b;
    bool no_sole = s->blocks[no].preds.count == 1 && s->blocks[no].preds.items[0] == b;
    if (!yes_sole && !no_sole) continue;
    /* Find b's pred slot in yes and no. */
    uint32_t yes_slot = UINT32_MAX, no_slot = UINT32_MAX;
    for (uint32_t p = 0; p < s->blocks[yes].preds.count; ++p)
      if (s->blocks[yes].preds.items[p] == b) { yes_slot = p; break; }
    for (uint32_t p = 0; p < s->blocks[no].preds.count; ++p)
      if (s->blocks[no].preds.items[p] == b) { no_slot = p; break; }
    if (yes_slot == UINT32_MAX || no_slot == UINT32_MAX) continue;
    /* If one target has other predecessors, ensure neither t_blk nor f_blk is already one. */
    int32_t ctrl = ssa_resolve(s, jb->control);
    if (ctrl < 0 || s->values[ctrl].block == b) continue;
    bool phis_only = true;
    uint32_t phi_ids[16], phi_count = 0;
    SSA_FOR_VAL(s, jb, v_it) {
      uint32_t vid = (uint32_t)v_it;
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (v->op != SO_PHI || ssa_val_count(s, v) != 2 || phi_count >= 16) { phis_only = false; break; }
      phi_ids[phi_count++] = vid;
    }
    if (!phis_only) continue;
    uint32_t p0 = jb->preds.items[0], p1 = jb->preds.items[1];
    if (p0 == p1 || p0 == b || p1 == b) continue;
    SsaBlock *b0 = &s->blocks[p0], *b1 = &s->blocks[p1];
    if (b0->kind != SB_PLAIN || b0->succ[0] != b || b0->preds.count != 1) continue;
    if (b1->kind != SB_PLAIN || b1->succ[0] != b || b1->preds.count != 1) continue;
    uint32_t h = b0->preds.items[0];
    if (h != b1->preds.items[0] || h == b || h >= s->block_count) continue;
    SsaBlock *hb = &s->blocks[h];
    if (hb->kind != SB_IF || hb->control < 0 || ssa_resolve(s, hb->control) != ctrl) continue;
    if (!((hb->succ[0] == p0 && hb->succ[1] == p1) || (hb->succ[0] == p1 && hb->succ[1] == p0))) continue;
    uint32_t t_slot = hb->succ[0] == p0 ? 0 : 1, f_slot = 1 - t_slot;
    uint32_t t_blk = jb->preds.items[t_slot], f_blk = jb->preds.items[f_slot];
    bool dup_pred = false;
    for (uint32_t p = 0; p < s->blocks[yes].preds.count; ++p)
      if (s->blocks[yes].preds.items[p] == t_blk) dup_pred = true;
    for (uint32_t p = 0; p < s->blocks[no].preds.count; ++p)
      if (s->blocks[no].preds.items[p] == f_blk) dup_pred = true;
    if (dup_pred) continue;
    /* Verify every phi in J can be cleanly rewritten. If a target is not sole-pred,
       only allow phis whose uses are all dominated by the sole-pred target! */
    uint32_t join_blk[16];
    bool all_ok = true;
    for (uint32_t pi = 0; pi < phi_count && all_ok; ++pi) {
      int32_t pid = (int32_t)phi_ids[pi];
      uint32_t m_cand = UINT32_MAX;
      for (uint32_t u = 0; u < n && all_ok; ++u) {
        uint32_t ub = order[u];
        if (ub == b) continue;
        SsaBlock *blk = &s->blocks[ub];
        bool used_here = (ssa_resolve(s, blk->control) == pid || ssa_resolve(s, blk->control2) == pid ||
                          ssa_resolve(s, blk->control3) == pid || ssa_resolve(s, blk->control4) == pid);
        SSA_FOR_VAL(s, blk, v_it) {
          if (!all_ok) break;
          uint32_t vid = (uint32_t)v_it;
          SsaValue *v = &s->values[vid];
          if (v->dead) continue;
          if (v->op == SO_PHI) {
            for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
              if (ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + p]) != pid) continue;
              uint32_t pred = blk->preds.items[p];
              bool in_y = yes_sole && ssa_dominates(s, yes, pred);
              bool in_n = no_sole && ssa_dominates(s, no, pred);
              if (!in_y && !in_n) {
                if (!yes_sole || !no_sole) { all_ok = false; break; }
                if (m_cand == UINT32_MAX) m_cand = pred;
                else if (!ssa_dominates(s, m_cand, pred)) {
                  if (ssa_dominates(s, pred, m_cand)) m_cand = pred;
                  else all_ok = false;
                }
              }
            }
          } else if (!used_here) {
            uint32_t oc = ssa_operands(s, vid, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t q = 0; q < oc; ++q)
              if (ssa_resolve(s, *ssa_slots[q]) == pid) { used_here = true; break; }
          }
        }
        if (used_here) {
          bool in_y = yes_sole && ssa_dominates(s, yes, ub);
          bool in_n = no_sole && ssa_dominates(s, no, ub);
          if (!in_y && !in_n) {
            if (!yes_sole || !no_sole) { all_ok = false; break; }
            if (m_cand == UINT32_MAX) m_cand = ub;
            else if (!ssa_dominates(s, m_cand, ub)) {
              if (ssa_dominates(s, ub, m_cand)) m_cand = ub;
              else all_ok = false;
            }
          }
        }
      }
      if (all_ok && m_cand != UINT32_MAX) {
        SsaBlock *mb = &s->blocks[m_cand];
        if (mb->preds.count < 2 || mb->preds.count > 16) all_ok = false;
        for (uint32_t p = 0; p < mb->preds.count && all_ok; ++p) {
          uint32_t mp = mb->preds.items[p];
          if (!ssa_dominates(s, yes, mp) && !ssa_dominates(s, no, mp)) all_ok = false;
        }
      }
      join_blk[pi] = m_cand;
    }
    if (!all_ok) continue;
    /* Rewrite every phi in J. */
    for (uint32_t pi = 0; pi < phi_count && !s->failed; ++pi) {
      int32_t pid = (int32_t)phi_ids[pi];
      SsaValue *pv = &s->values[pid];
      int32_t val_t = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, pv) + t_slot]);
      int32_t val_f = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, pv) + f_slot]);
      uint8_t pcls = pv->cls;
      int32_t m_phi = -1;
      uint32_t m = join_blk[pi];
      if (m != UINT32_MAX) {
        SsaBlock *mb = &s->blocks[m];
        int32_t items[16];
        for (uint32_t p = 0; p < mb->preds.count; ++p)
          items[p] = ssa_dominates(s, yes, mb->preds.items[p]) ? val_t : val_f;
        uint32_t list = ssa_list(s, items, mb->preds.count);
        if (s->failed) break;
        m_phi = ssa_value(s, m, SO_PHI, pcls, -1, -1, -1, 0, 0);
        if (s->failed) break;
        ssa_set_val_list(s, &s->values[m_phi], list);
        ssa_set_val_count(s, &s->values[m_phi], mb->preds.count);
        ssa_block_prepend(s, m, (uint32_t)m_phi);
      }
      for (uint32_t u = 0; u < n; ++u) {
        uint32_t ub = order[u];
        if (ub == b) continue;
        SsaBlock *blk = &s->blocks[ub];
        int32_t repl = (yes_sole && ssa_dominates(s, yes, ub)) ? val_t
                     : (no_sole && ssa_dominates(s, no, ub)) ? val_f : m_phi;
        if (repl >= 0) {
          if (ssa_resolve(s, blk->control) == pid) blk->control = repl;
          if (ssa_resolve(s, blk->control2) == pid) blk->control2 = repl;
          if (ssa_resolve(s, blk->control3) == pid) blk->control3 = repl;
          if (ssa_resolve(s, blk->control4) == pid) blk->control4 = repl;
        }
        SSA_FOR_VAL(s, blk, v_it) {
          uint32_t vid = (uint32_t)v_it;
          SsaValue *v = &s->values[vid];
          if (v->dead || (int32_t)vid == m_phi) continue;
          if (v->op == SO_PHI) {
            for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
              if (ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + p]) != pid) continue;
              uint32_t pred = blk->preds.items[p];
              int32_t pr = (yes_sole && ssa_dominates(s, yes, pred)) ? val_t
                         : (no_sole && ssa_dominates(s, no, pred)) ? val_f : m_phi;
              if (pr >= 0) s->lists[ssa_val_list(s, v) + p] = (uint32_t)pr;
            }
          } else if (repl >= 0) {
            uint32_t oc = ssa_operands(s, vid, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t q = 0; q < oc; ++q)
              if (ssa_resolve(s, *ssa_slots[q]) == pid) *ssa_slots[q] = repl;
          }
        }
      }
      s->values[pid].dead = true;
    }
    if (s->failed) break;
    s->blocks[t_blk].succ[0] = yes;
    s->blocks[f_blk].succ[0] = no;
    s->blocks[yes].preds.items[yes_slot] = t_blk;
    s->blocks[no].preds.items[no_slot] = f_blk;
    jb = &s->blocks[b];
    jb->preds.count = 0; ssa_block_clear(s, b); jb->kind = SB_EXIT; jb->control = -1; jb->reachable = false;
    changed = true;
    break; /* Recompute dominators before handling another diamond. */
  }
  return changed;
}
bool ssa_thread_conditions(Ssa *s, const uint32_t *order, uint32_t n) {
  bool has_candidate = false;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    if (block->kind == SB_IF && block->control >= 0 && block->val_count == 1 &&
        block->first_val == block->control &&
        block->succ[0] != block->succ[1] && block->succ[0] != b && block->succ[1] != b &&
        s->values[block->control].op == SO_PHI) {
      has_candidate = true;
      break;
    }
  }
  bool changed = false;
  if (has_candidate) {
  uint32_t *uses = ssa_temp_zero(s, (size_t)((size_t)s->value_count + 1) * (sizeof(uint32_t)));
  if (!uses) { ssa_out_of_memory(s); return false; }
  const SsaValue *vals = s->values;
  const uint32_t *lists = s->lists;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (block->kind == SB_IF || block->kind == SB_RETURN || block->kind == SB_SWITCH) {
      int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
      for (unsigned c = 0; c < 4; ++c) if (controls[c] >= 0) ++uses[controls[c]];
    }
    SSA_FOR_VAL(s, block, vid) {
      const SsaValue *v = &vals[vid];
      uint8_t kind = ssa_op_info[v->op].arg_kind;
      if (kind == SSA_OP_ARG_NONE) continue;
      if (kind == SSA_OP_ARG_LIST) {
        const uint32_t *list = lists + ssa_val_list(s, v);
        for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) {
          int32_t r = (int32_t)list[j];
          if (r >= 0) ++uses[r];
        }
      } else if (kind == SSA_OP_ARG_CALL) {
        const uint32_t *list = lists + ssa_val_list(s, v);
        for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) {
          int32_t r = (int32_t)list[3 * j];
          if (r >= 0) ++uses[r];
        }
      } else {
        if (v->a >= 0) ++uses[v->a];
        if (v->b >= 0) ++uses[v->b];
        if (v->c >= 0) ++uses[v->c];
      }
    }
  }
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    if (block->kind != SB_IF || block->control < 0 || block->val_count != 1 ||
        block->first_val != block->control) continue;
    uint32_t yes = block->succ[0], no = block->succ[1];
    if (yes == no || yes == b || no == b) continue;
    int32_t phi_id = block->control;
    if (s->values[phi_id].op != SO_PHI || uses[phi_id] != 1) continue;
    for (uint32_t j = block->preds.count; j-- > 0 && !s->failed;) {
      block = &s->blocks[b];
      SsaValue *phi = &s->values[phi_id];
      uint32_t from = block->preds.items[j];
      SsaBlock *pred = &s->blocks[from];
      int32_t incoming = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, phi) + j]);
      /* A branch on the incoming value itself knows it on each edge, as
         `t := a; if t { t = b }; if t { ... }` has it (the inliner's
         short circuits): the edge goes straight to the side it picks. */
      if (pred->kind == SB_IF && from != b && pred->succ[0] != pred->succ[1] && pred->control >= 0 &&
          ssa_resolve(s, pred->control) == incoming && incoming >= 0) {
        unsigned edge = pred->succ[0] == b ? 0 : 1;
        uint32_t to = edge == 0 ? yes : no;
        if (pred->succ[edge] != b || pred->succ[1 - edge] == to) continue;
        pred->succ[edge] = to;
        ssa_thread_edge(s, from, b, to);
        block = &s->blocks[b];
        phi = &s->values[phi_id];
        for (uint32_t p = j; p + 1 < block->preds.count; ++p) {
          block->preds.items[p] = block->preds.items[p + 1];
          s->lists[ssa_val_list(s, phi) + p] = s->lists[ssa_val_list(s, phi) + p + 1];
        }
        --block->preds.count; ssa_set_val_count(s, phi, ssa_val_count(s, phi) - 1);
        changed = true;
        continue;
      }
      if (pred->kind != SB_PLAIN || pred->succ[0] != b || from == b) continue;
      uint64_t constant;
      bool known = ssa_is_const(s, incoming, &constant);
      /* So does an empty block on one edge of such a branch. */
      if (!known && incoming >= 0 && pred->val_count == 0 && pred->preds.count == 1) {
        const SsaBlock *test = &s->blocks[pred->preds.items[0]];
        if (test->kind == SB_IF && test->control >= 0 && test->succ[0] != test->succ[1] &&
            ssa_resolve(s, test->control) == incoming) {
          known = true;
          constant = test->succ[0] == from;
        }
      }
      if (known) {
        uint32_t to = constant ? yes : no;
        pred->succ[0] = to;
        ssa_thread_edge(s, from, b, to);
      } else if (incoming >= 0) {
        pred->kind = SB_IF;
        pred->control = incoming;
        pred->succ[0] = yes; pred->succ[1] = no;
        ssa_thread_edge(s, from, b, yes);
        ssa_thread_edge(s, from, b, no);
      } else continue;
      /* The block no longer has this predecessor. */
      block = &s->blocks[b];
      phi = &s->values[phi_id];
      for (uint32_t p = j; p + 1 < block->preds.count; ++p) {
        block->preds.items[p] = block->preds.items[p + 1];
        s->lists[ssa_val_list(s, phi) + p] = s->lists[ssa_val_list(s, phi) + p + 1];
      }
      --block->preds.count; ssa_set_val_count(s, phi, ssa_val_count(s, phi) - 1);
      changed = true;
    }
    /* A phi left with one incoming value is that value: an edge from a
       branch moves no phis. */
    block = &s->blocks[b];
    if (block->preds.count == 1 && s->values[phi_id].op == SO_PHI)
      ssa_replace(s, (uint32_t)phi_id, (int32_t)s->lists[ssa_val_list(s, &s->values[phi_id])]);
  }
  if (changed) ssa_resolve_all(s);
  }
  if (!s->failed && ssa_thread_const_phis(s, changed ? NULL : order, changed ? 0 : n)) changed = true;
  if (!s->failed && !s->ctx->debug_mode && n >= 4 && ssa_pass_on("thread_diamond")) {
    for (unsigned d = 0; d < 8 && !s->failed; ++d) {
      uint32_t dn = 0;
      const uint32_t *dorder;
      if (d == 0 && !changed) {
        dorder = order;
        dn = n;
      } else {
        dorder = ssa_order_temp(s, &dn);
        if (!dorder || s->failed) break;
      }
      /* Cheap structural pre-check before computing dominators. */
      bool has_diamond = false;
      for (uint32_t i = 0; i < dn; ++i) {
        uint32_t b = dorder[i];
        SsaBlock *jb = &s->blocks[b];
        if (jb->kind != SB_IF || jb->control < 0 || jb->preds.count != 2) continue;
        uint32_t p0 = jb->preds.items[0], p1 = jb->preds.items[1];
        if (p0 == p1 || p0 == b || p1 == b) continue;
        SsaBlock *b0 = &s->blocks[p0], *b1 = &s->blocks[p1];
        if (b0->kind == SB_PLAIN && b1->kind == SB_PLAIN && b0->preds.count == 1 && b1->preds.count == 1 &&
            b0->preds.items[0] == b1->preds.items[0]) {
          has_diamond = true;
          break;
        }
      }
      if (!has_diamond) break;
      if (!(d == 0 && !changed && s->dom_valid)) ssa_dominators(s, dorder, dn);
      if (!ssa_thread_diamond(s, dorder, dn)) break;
      changed = true;
    }
  }
  if (changed && s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: branches threaded past phis\n", s->f->name);
  return changed;
}
/* Short-circuit compound boolean trees feeding SB_IF (e.g. an inlined helper
   returning `(b < 0x20 && b != 9) || b == 0x7f` evaluated as branchless
   SO_OR(SO_AND(SO_CMP, SO_CMP), SO_CMP)). Sinking the RHS sub-expression into
   the new block avoids executing cold comparisons on the hot path. */
static bool ssa_is_bool_tree(const Ssa *s, int32_t id, unsigned depth) {
  if (id < 0 || depth > 8) return false;
  const SsaValue *v = &s->values[id];
  if (v->dead) return false;
  if (v->op == SO_CMP) return true;
  if ((v->op == SO_OR || v->op == SO_AND) && v->cls == SC_INT)
    return ssa_is_bool_tree(s, v->a, depth + 1) && ssa_is_bool_tree(s, v->b, depth + 1);
  return false;
}
static bool ssa_block_is_cold_exit(const Ssa *s, uint32_t b) {
  if (b >= s->block_count) return false;
  const SsaBlock *blk = &s->blocks[b];
  if (blk->kind == SB_RETURN) return true;
  SSA_FOR_VAL(s, blk, vid) {
    const SsaValue *v = &s->values[vid];
    if (!v->dead && (v->op == SO_CALL || v->op == SO_PANIC || v->op == SO_TRAP)) return true;
  }
  return false;
}
static void ssa_mark_sink_tree(Ssa *s, uint32_t b, int32_t id, const uint32_t *uses, uint8_t *sink, unsigned depth) {
  if (id < 0 || depth > 16) return;
  SsaValue *v = &s->values[id];
  if (v->dead || v->block != b || uses[id] != 1) return;
  if (v->op != SO_CMP && v->op != SO_AND && v->op != SO_OR && v->op != SO_XOR &&
      v->op != SO_ADD && v->op != SO_SUB && v->op != SO_EXT) return;
  sink[id] = 1;
  ssa_mark_sink_tree(s, b, v->a, uses, sink, depth + 1);
  ssa_mark_sink_tree(s, b, v->b, uses, sink, depth + 1);
}
bool ssa_split_bool_branches(Ssa *s, const uint32_t *initial_order, uint32_t initial_n) {
  if (s->ctx->debug_mode || !ssa_pass_on("split_bool_branches") || s->block_count > 2048) return false;
  bool any = false;
  for (unsigned round = 0; round < 8 && !s->failed; ++round) {
    uint32_t n = 0;
    const uint32_t *order;
    if (round == 0 && initial_order) {
      order = initial_order;
      n = initial_n;
    } else {
      order = ssa_order_temp(s, &n);
      if (!order || s->failed) break;
    }
    /* Fast pre-scan: skip value->block walk and use counting if no branch
       tests an AND/OR boolean expression. */
    bool has_bool_if = false;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->kind != SB_IF || block->control < 0) continue;
      uint32_t yes = block->succ[0], no = block->succ[1];
      if (yes == no || yes == order[i] || no == order[i] || yes >= s->block_count || no >= s->block_count) continue;
      uint8_t op = s->values[block->control].op;
      if ((op == SO_OR || op == SO_AND) && !s->values[block->control].dead) {
        has_bool_if = true;
        break;
      }
    }
    if (!has_bool_if) break;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, vid) s->values[vid].block = order[i];
    }
    uint32_t *uses = ssa_temp_zero(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
    uint8_t *sink = ssa_temp_zero(s, (size_t)s->value_count + 1);
    if (!uses || !sink) { ssa_out_of_memory(s); break; }
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
      for (unsigned c = 0; c < 4; ++c) if (controls[c] >= 0) ++uses[controls[c]];
      SSA_FOR_VAL(s, block, vid) {
        if (s->values[vid].dead) continue;
        uint32_t c = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t j = 0; j < c; ++j) if (*ssa_slots[j] >= 0) ++uses[*ssa_slots[j]];
      }
    }
    bool changed = false;
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      uint32_t b = order[i];
      SsaBlock *block = &s->blocks[b];
      if (block->kind != SB_IF || block->control < 0) continue;
      uint32_t yes = block->succ[0], no = block->succ[1];
      if (yes == no || yes == b || no == b || yes >= s->block_count || no >= s->block_count) continue;
      int32_t ctrl = block->control;
      SsaValue *cv = &s->values[ctrl];
      if (cv->dead || cv->block != b || uses[ctrl] != 1 || cv->cls != SC_INT) continue;
      if (cv->op != SO_OR && cv->op != SO_AND) continue;
      if (!ssa_is_bool_tree(s, cv->a, 0) || !ssa_is_bool_tree(s, cv->b, 0)) continue;
      bool nested = s->values[cv->a].op != SO_CMP || s->values[cv->b].op != SO_CMP;
      bool cold_side = ssa_block_is_cold_exit(s, yes) || ssa_block_is_cold_exit(s, no);
      if (!nested && !cold_side) continue;
      uint32_t shared_target = cv->op == SO_OR ? yes : no;
      uint32_t replaced_target = cv->op == SO_OR ? no : yes;
      SsaBlock *sb = &s->blocks[shared_target];
      uint32_t shared_slot = UINT32_MAX;
      for (uint32_t p = 0; p < sb->preds.count; ++p)
        if (sb->preds.items[p] == b) { shared_slot = p; break; }
      if (shared_slot == UINT32_MAX || sb->preds.count >= 255) continue;
      bool phi_room = true;
      SSA_FOR_VAL(s, sb, vid) {
        SsaValue *tp = &s->values[vid];
        if (tp->op != SO_PHI) break;
        if (ssa_val_count(s, tp) >= 255) { phi_room = false; break; }
      }
      if (!phi_room) continue;
      bool is_or = cv->op == SO_OR;
      int32_t lhs = cv->a, rhs_val = cv->b;
      /* Mark single-use RHS values in `b` to sink into the new RHS block. */
      ssa_mark_sink_tree(s, b, rhs_val, uses, sink, 0);
      uint32_t rhs_blk = ssa_block(s);
      if (s->failed) break;
      block = &s->blocks[b];
      SsaBlock *rb = &s->blocks[rhs_blk];
      /* Move sunk RHS values out of `b` into `rhs_blk`, dropping dead `ctrl`. */
      SSA_FOR_VAL_SAFE(s, block, vid, nxt) {
        if (vid == ctrl) {
          s->values[vid].dead = true;
          ssa_block_unlink(s, b, (uint32_t)vid);
          continue;
        }
        if ((uint32_t)vid < s->value_count && sink[vid]) {
          ssa_block_unlink(s, b, (uint32_t)vid);
          ssa_block_append(s, rhs_blk, (uint32_t)vid);
          sink[vid] = 0;
        }
      }
      if (s->failed) break;
      ssa_push(s, &rb->preds, b);
      block = &s->blocks[b];
      rb = &s->blocks[rhs_blk];
      block->control = lhs;
      rb->kind = SB_IF;
      rb->control = rhs_val;
      rb->succ[0] = yes;
      rb->succ[1] = no;
      if (is_or) block->succ[1] = rhs_blk;
      else block->succ[0] = rhs_blk;
      /* Replace `b` with `rhs_blk` in `replaced_target->preds`. */
      SsaBlock *repb = &s->blocks[replaced_target];
      for (uint32_t p = 0; p < repb->preds.count; ++p)
        if (repb->preds.items[p] == b) { repb->preds.items[p] = rhs_blk; break; }
      /* Append `rhs_blk` to `shared_target->preds` and duplicate `b`'s phi slot. */
      ssa_push(s, &s->blocks[shared_target].preds, rhs_blk);
      if (s->failed) break;
      for (int32_t vid = s->blocks[shared_target].first_val; vid >= 0 && !s->failed; vid = s->val_links[vid].next) {
        SsaValue *tp = &s->values[vid];
        if (tp->op != SO_PHI) break;
        uint32_t tpc = ssa_val_count(s, tp), tpl = ssa_val_list(s, tp);
        if (shared_slot >= tpc || tpc >= 255) continue;
        int32_t items[256];
        for (uint32_t p = 0; p < tpc; ++p) items[p] = (int32_t)s->lists[tpl + p];
        items[tpc] = items[shared_slot];
        uint32_t list = ssa_list(s, items, tpc + 1);
        if (s->failed) break;
        tp = &s->values[vid];
        ssa_set_list(s, tp, list, tpc + 1);
      }
      changed = true;
      any = true;
    }
    if (!changed) break;
  }
  return any;
}
/* If-conversion, as GCC and LLVM do at -O2: a branch around one or two cheap
   instructions that only feed phis becomes selects (CMOV on x86-64, CSEL on
   AArch64), so an unpredictable condition costs no misprediction. Shapes:
   a diamond H -> T, F -> J or a triangle H -> T -> J with H -> J, where the
   arms hold at most two pure, non-trapping integer values, are entered from
   H alone and J has no other predecessors. RISC-V has no conditional move
   in its base ISA and keeps the branch. */
static bool ssa_eq_const_branch(Ssa *s, uint32_t b, int32_t *x_out, uint64_t *c_out,
                                uint32_t *match_out, uint32_t *miss_out) {
  SsaBlock *bb = &s->blocks[b];
  if (!bb->reachable || bb->kind != SB_IF || bb->control < 0 || bb->succ[0] == bb->succ[1]) return false;
  int32_t ctrl = ssa_resolve(s, bb->control);
  if (ctrl < 0 || s->values[ctrl].dead) return false;
  SsaValue *cv = &s->values[ctrl];
  if (cv->op != SO_CMP || cv->cls != SC_INT || (cv->cond != CC_E && cv->cond != CC_NE) ||
      cv->a < 0 || cv->b < 0)
    return false;
  uint64_t c = 0;
  int32_t x = -1;
  if (ssa_is_const(s, cv->b, &c) && !ssa_is_const(s, cv->a, &c)) {
    ssa_is_const(s, cv->b, &c);
    x = ssa_resolve(s, cv->a);
  } else if (ssa_is_const(s, cv->a, &c) && !ssa_is_const(s, cv->b, &c)) {
    ssa_is_const(s, cv->a, &c);
    x = ssa_resolve(s, cv->b);
  } else return false;
  if (x < 0 || s->values[x].cls != SC_INT) return false;
  uint32_t match = cv->cond == CC_E ? bb->succ[0] : bb->succ[1];
  uint32_t miss = cv->cond == CC_E ? bb->succ[1] : bb->succ[0];
  if (match == b || miss == b || match >= s->block_count || miss >= s->block_count) return false;
  *x_out = x; *c_out = c; *match_out = match; *miss_out = miss;
  return true;
}
static void ssa_bitmask_add_pred(Ssa *s, uint32_t to, uint32_t from, const int32_t *phi_vals, uint32_t phi_n) {
  ssa_push(s, &s->blocks[to].preds, from);
  if (s->failed) return;
  uint32_t k = 0;
  for (int32_t vid = s->blocks[to].first_val; vid >= 0 && k < phi_n && !s->failed; vid = s->val_links[vid].next, ++k) {
    uint32_t pid = (uint32_t)vid;
    SsaValue *tp = &s->values[pid];
    if (tp->op != SO_PHI) break;
    int32_t items[256];
    for (uint32_t p = 0; p < ssa_val_count(s, tp); ++p) items[p] = (int32_t)s->lists[ssa_val_list(s, tp) + p];
    items[ssa_val_count(s, tp)] = phi_vals[k];
    uint32_t list = ssa_list(s, items, ssa_val_count(s, tp) + 1);
    if (s->failed) return;
    tp = &s->values[pid];
    ssa_set_val_list(s, tp, list);
    ssa_set_val_count(s, tp, ssa_val_count(s, tp) + 1);
  }
}
/* Collapse chains of `x == c0 || x == c1 || ... || x == ck` branches (k >= 3)
   into 64-bit bitmask tests (`(x - lo) <=u span && ((mask >> (x - lo)) & 1)`)
   or contiguous range tests (`(x - lo) <=u span`). The bitmask form fuses
   straight into x86-64 `btq d, mask; jc` via ssa_fuse. */
bool ssa_bitmask_chain(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->debug_mode || s->ctx->rv32 || s->ctx->t32 || n < 3) return false;
  SsaMark mark = ssa_mark(s);
  uint32_t *uses = ssa_temp_zero(s, ((size_t)s->value_count + 1) * sizeof(uint32_t));
  if (!uses) return false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    int32_t ctrls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c)
      if (ctrls[c] >= 0 && (uint32_t)ctrls[c] < s->value_count) ++uses[ctrls[c]];
    SSA_FOR_VAL(s, block, vid) {
      if (s->values[vid].dead) continue;
      uint32_t oc = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < oc; ++j)
        if (*ssa_slots[j] >= 0 && (uint32_t)*ssa_slots[j] < s->value_count) ++uses[*ssa_slots[j]];
    }
  }
  bool any = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b0 = order[i];
    int32_t x = -1;
    uint64_t c0 = 0;
    uint32_t target = UINT32_MAX, next = UINT32_MAX;
    if (!ssa_eq_const_branch(s, b0, &x, &c0, &target, &next)) continue;
    uint32_t chain[64];
    uint64_t vals[64];
    uint32_t k = 0;
    chain[k] = b0; vals[k] = c0; ++k;
    uint32_t cur = next;
    while (k < 64 && cur != target && cur != b0 && cur < s->block_count) {
      SsaBlock *cb = &s->blocks[cur];
      if (!cb->reachable || cb->preds.count != 1 || cb->preds.items[0] != chain[k - 1]) break;
      int32_t cx = -1; uint64_t cc = 0; uint32_t cm = UINT32_MAX, cn = UINT32_MAX;
      if (!ssa_eq_const_branch(s, cur, &cx, &cc, &cm, &cn) || cx != x || cm != target || cn == cur) break;
      bool simple = true;
      int32_t cctrl = ssa_resolve(s, cb->control);
      SSA_FOR_VAL(s, cb, vid) {
        SsaValue *v = &s->values[vid];
        if (v->dead) continue;
        if (v->op == SO_PHI || v->effect) { simple = false; break; }
        if (v->op == SO_CONST) continue;
        if (vid == cctrl && (uint32_t)vid < s->value_count && uses[vid] == 1) continue;
        simple = false; break;
      }
      if (!simple) break;
      chain[k] = cur; vals[k] = cc; ++k;
      cur = cn;
    }
    if (k < 3) continue;
    uint32_t miss_final = cur;
    if (miss_final == target || miss_final == b0 || miss_final >= s->block_count) continue;
    /* Verify target's phis receive identical values from every chain block,
       and record both target's and miss_final's incoming phi operands. */
    SsaBlock *tb = &s->blocks[target], *fb = &s->blocks[miss_final];
    uint32_t t_phi_n = 0, f_phi_n = 0;
    int32_t t_phi_vals[32], f_phi_vals[32];
    SSA_FOR_VAL(s, tb, vid) { if (s->values[vid].op != SO_PHI) break; ++t_phi_n; }
    SSA_FOR_VAL(s, fb, vid) { if (s->values[vid].op != SO_PHI) break; ++f_phi_n; }
    if (t_phi_n > 32 || f_phi_n > 32) continue;
    bool edges_ok = true;
    uint32_t t_slots[64];
    for (uint32_t m = 0; m < k && edges_ok; ++m) {
      uint32_t hits = 0, slot = UINT32_MAX;
      for (uint32_t p = 0; p < tb->preds.count; ++p)
        if (tb->preds.items[p] == chain[m]) { slot = p; ++hits; }
      if (hits != 1) { edges_ok = false; break; }
      t_slots[m] = slot;
    }
    if (!edges_ok) continue;
    uint32_t pi = 0;
    SSA_FOR_VAL(s, tb, vid) {
      if (pi >= t_phi_n || !edges_ok) break;
      SsaValue *tp = &s->values[vid];
      int32_t ref = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, tp) + t_slots[0]]);
      t_phi_vals[pi] = ref;
      for (uint32_t m = 1; m < k; ++m)
        if (ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, tp) + t_slots[m]]) != ref) { edges_ok = false; break; }
      ++pi;
    }
    if (!edges_ok) continue;
    uint32_t f_hits = 0, f_slot = UINT32_MAX;
    for (uint32_t p = 0; p < fb->preds.count; ++p)
      if (fb->preds.items[p] == chain[k - 1]) { f_slot = p; ++f_hits; }
    if (f_hits != 1) continue;
    /* b0 must not already be a predecessor of miss_final. */
    for (uint32_t p = 0; p < fb->preds.count; ++p)
      if (fb->preds.items[p] == b0) { edges_ok = false; break; }
    if (!edges_ok) continue;
    pi = 0;
    SSA_FOR_VAL(s, fb, vid) {
      if (pi >= f_phi_n) break;
      SsaValue *fp = &s->values[vid];
      f_phi_vals[pi++] = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, fp) + f_slot]);
    }
    /* Sort and deduplicate constant values. */
    uint64_t uvals[64];
    for (uint32_t m = 0; m < k; ++m) uvals[m] = vals[m];
    for (uint32_t a = 1; a < k; ++a) {
      uint64_t v = uvals[a]; uint32_t b = a;
      while (b > 0 && uvals[b - 1] > v) { uvals[b] = uvals[b - 1]; --b; }
      uvals[b] = v;
    }
    uint32_t u = 0;
    for (uint32_t m = 0; m < k; ++m)
      if (!u || uvals[m] != uvals[u - 1]) uvals[u++] = uvals[m];
    /* Partition sorted constants into greedy 64-bit windows [lo, hi] (hi - lo < 64). */
    struct { uint64_t lo, hi, mask; uint32_t cnt; bool contiguous; } win[64];
    uint32_t nw = 0, new_branches = 0;
    for (uint32_t j = 0; j < u;) {
      uint64_t lo = uvals[j], hi = lo, mask = 1;
      uint32_t cnt = 1;
      ++j;
      while (j < u && uvals[j] - lo < 64) {
        hi = uvals[j];
        mask |= UINT64_C(1) << (uvals[j] - lo);
        ++cnt; ++j;
      }
      uint64_t span = hi - lo;
      uint64_t full = span == 63 ? UINT64_MAX : ((UINT64_C(1) << (span + 1)) - 1);
      bool contig = (cnt >= 2 && mask == full);
      win[nw].lo = lo; win[nw].hi = hi; win[nw].mask = mask;
      win[nw].cnt = cnt; win[nw].contiguous = contig;
      ++nw;
      new_branches += (cnt == 1 || contig) ? 1u : 2u;
    }
    if (new_branches >= k) continue;
    /* Check phi capacity room on target and miss_final. */
    if (tb->preds.count - k + nw * 2 > 255 || fb->preds.count + 2 > 255) continue;
    /* Disconnect old chain edges from target and miss_final. */
    for (uint32_t m = 0; m < k; ++m) {
      SsaBlock *t = &s->blocks[target];
      for (uint32_t p = t->preds.count; p-- > 0;)
        if (t->preds.items[p] == chain[m]) { ssa_drop_pred_edge(s, target, p); break; }
    }
    {
      SsaBlock *f = &s->blocks[miss_final];
      for (uint32_t p = f->preds.count; p-- > 0;)
        if (f->preds.items[p] == chain[k - 1]) { ssa_drop_pred_edge(s, miss_final, p); break; }
    }
    for (uint32_t m = 1; m < k; ++m) {
      SsaBlock *cb = &s->blocks[chain[m]];
      cb->reachable = false; cb->preds.count = 0; ssa_block_clear(s, chain[m]);
      cb->kind = SB_EXIT; cb->control = -1;
    }
    /* Emit compact range/bitmask checks starting in b0. */
    uint32_t cur_blk = b0;
    for (uint32_t wi = 0; wi < nw && !s->failed; ++wi) {
      bool is_last = (wi + 1 == nw);
      uint32_t next_miss = is_last ? miss_final : ssa_block(s);
      if (s->failed) break;
      if (!is_last) s->blocks[next_miss].reachable = true;
      uint64_t lo = win[wi].lo, hi = win[wi].hi, mask = win[wi].mask;
      if (win[wi].cnt == 1) {
        int32_t kc = ssa_value(s, cur_blk, SO_CONST, SC_INT, -1, -1, -1, (int64_t)lo, 0);
        int32_t cmp = ssa_value(s, cur_blk, SO_CMP, SC_INT, x, kc, -1, 0, 0);
        if (s->failed) break;
        s->values[cmp].cond = CC_E;
        ssa_block_append(s, cur_blk, (uint32_t)kc);
        ssa_block_append(s, cur_blk, (uint32_t)cmp);
        s->blocks[cur_blk].kind = SB_IF; s->blocks[cur_blk].control = cmp;
        s->blocks[cur_blk].succ[0] = target; s->blocks[cur_blk].succ[1] = next_miss;
        ssa_bitmask_add_pred(s, target, cur_blk, t_phi_vals, t_phi_n);
        if (is_last) ssa_bitmask_add_pred(s, miss_final, cur_blk, f_phi_vals, f_phi_n);
        else ssa_push(s, &s->blocks[next_miss].preds, cur_blk);
      } else if (win[wi].cnt == 2 && !win[wi].contiguous) {
        uint32_t b2 = ssa_block(s);
        if (s->failed) break;
        s->blocks[b2].reachable = true;
        int32_t k1 = ssa_value(s, cur_blk, SO_CONST, SC_INT, -1, -1, -1, (int64_t)lo, 0);
        int32_t c1 = ssa_value(s, cur_blk, SO_CMP, SC_INT, x, k1, -1, 0, 0);
        if (s->failed) break;
        s->values[c1].cond = CC_E;
        ssa_block_append(s, cur_blk, (uint32_t)k1);
        ssa_block_append(s, cur_blk, (uint32_t)c1);
        s->blocks[cur_blk].kind = SB_IF; s->blocks[cur_blk].control = c1;
        s->blocks[cur_blk].succ[0] = target; s->blocks[cur_blk].succ[1] = b2;
        ssa_bitmask_add_pred(s, target, cur_blk, t_phi_vals, t_phi_n);
        ssa_push(s, &s->blocks[b2].preds, cur_blk);

        int32_t k2 = ssa_value(s, b2, SO_CONST, SC_INT, -1, -1, -1, (int64_t)hi, 0);
        int32_t c2 = ssa_value(s, b2, SO_CMP, SC_INT, x, k2, -1, 0, 0);
        if (s->failed) break;
        s->values[c2].cond = CC_E;
        ssa_block_append(s, b2, (uint32_t)k2);
        ssa_block_append(s, b2, (uint32_t)c2);
        s->blocks[b2].kind = SB_IF; s->blocks[b2].control = c2;
        s->blocks[b2].succ[0] = target; s->blocks[b2].succ[1] = next_miss;
        ssa_bitmask_add_pred(s, target, b2, t_phi_vals, t_phi_n);
        if (is_last) ssa_bitmask_add_pred(s, miss_final, b2, f_phi_vals, f_phi_n);
        else ssa_push(s, &s->blocks[next_miss].preds, b2);
      } else {
        int32_t d = x;
        if (lo != 0) {
          int32_t loc = ssa_value(s, cur_blk, SO_CONST, SC_INT, -1, -1, -1, (int64_t)lo, 0);
          d = ssa_value(s, cur_blk, SO_SUB, SC_INT, x, loc, -1, 0, 0);
          if (s->failed) break;
          ssa_block_append(s, cur_blk, (uint32_t)loc);
          ssa_block_append(s, cur_blk, (uint32_t)d);
        }
        int32_t spc = ssa_value(s, cur_blk, SO_CONST, SC_INT, -1, -1, -1, (int64_t)(hi - lo), 0);
        int32_t inr = ssa_value(s, cur_blk, SO_CMP, SC_INT, d, spc, -1, 0, 0);
        if (s->failed) break;
        s->values[inr].cond = CC_BE;
        ssa_block_append(s, cur_blk, (uint32_t)spc);
        ssa_block_append(s, cur_blk, (uint32_t)inr);
        if (win[wi].contiguous) {
          s->blocks[cur_blk].kind = SB_IF; s->blocks[cur_blk].control = inr;
          s->blocks[cur_blk].succ[0] = target; s->blocks[cur_blk].succ[1] = next_miss;
          ssa_bitmask_add_pred(s, target, cur_blk, t_phi_vals, t_phi_n);
          if (is_last) ssa_bitmask_add_pred(s, miss_final, cur_blk, f_phi_vals, f_phi_n);
          else ssa_push(s, &s->blocks[next_miss].preds, cur_blk);
        } else {
          uint32_t bt_blk = ssa_block(s);
          if (s->failed) break;
          s->blocks[bt_blk].reachable = true;
          s->blocks[cur_blk].kind = SB_IF; s->blocks[cur_blk].control = inr;
          s->blocks[cur_blk].succ[0] = bt_blk; s->blocks[cur_blk].succ[1] = next_miss;
          ssa_push(s, &s->blocks[bt_blk].preds, cur_blk);
          if (is_last) ssa_bitmask_add_pred(s, miss_final, cur_blk, f_phi_vals, f_phi_n);
          else ssa_push(s, &s->blocks[next_miss].preds, cur_blk);

          int32_t mc = ssa_value(s, bt_blk, SO_CONST, SC_INT, -1, -1, -1, (int64_t)mask, 0);
          int32_t sh = ssa_value(s, bt_blk, SO_SHR, SC_INT, mc, d, -1, 0, 0);
          int32_t one = ssa_value(s, bt_blk, SO_CONST, SC_INT, -1, -1, -1, 1, 0);
          int32_t bit = ssa_value(s, bt_blk, SO_AND, SC_INT, sh, one, -1, 0, 0);
          if (s->failed) break;
          ssa_block_append(s, bt_blk, (uint32_t)mc);
          ssa_block_append(s, bt_blk, (uint32_t)sh);
          ssa_block_append(s, bt_blk, (uint32_t)one);
          ssa_block_append(s, bt_blk, (uint32_t)bit);
          s->blocks[bt_blk].kind = SB_IF; s->blocks[bt_blk].control = bit;
          s->blocks[bt_blk].succ[0] = target; s->blocks[bt_blk].succ[1] = next_miss;
          ssa_bitmask_add_pred(s, target, bt_blk, t_phi_vals, t_phi_n);
          if (is_last) ssa_bitmask_add_pred(s, miss_final, bt_blk, f_phi_vals, f_phi_n);
          else ssa_push(s, &s->blocks[next_miss].preds, bt_blk);
        }
      }
      if (!is_last) cur_blk = next_miss;
    }
    any = true;
    s->cfg_dirty = true;
  }
  ssa_rewind(s, mark);
  return any;
}
/* Whether `id` is provably a 0/1 boolean value, handling cyclic loop phis
   like `saw_newline = false; for ... { if c == '\n' { saw_newline = true } }`. */
static bool ssa_is_bool_val(Ssa *s, int32_t id, int32_t *seen, unsigned *nseen) {
  if (id < 0) return false;
  id = ssa_resolve(s, id);
  if (id < 0) return false;
  for (unsigned i = 0; i < *nseen; ++i) if (seen[i] == id) return true;
  if (*nseen >= 16) return false;
  seen[(*nseen)++] = id;
  const SsaValue *v = &s->values[id];
  uint64_t kc = 0;
  if (ssa_is_const(s, id, &kc)) return kc <= 1;
  if (v->op == SO_CMP || v->op == SO_FCMP) return true;
  if (v->op == SO_EXT && !ssa_aux2(s, v) && ssa_aux(s, v) == 1) return true;
  if (v->op == SO_LOAD && !(ssa_aux2(s, v) >> 9 & 1) && !(ssa_aux2(s, v) >> 8 & 1) && (ssa_aux2(s, v) & 0xff) == 1) return true;
  if (v->op == SO_OR || v->op == SO_AND || v->op == SO_XOR)
    return ssa_is_bool_val(s, v->a, seen, nseen) && ssa_is_bool_val(s, v->b, seen, nseen);
  if (v->op == SO_SELECT)
    return ssa_is_bool_val(s, v->b, seen, nseen) && ssa_is_bool_val(s, v->c, seen, nseen);
  if (v->op == SO_PHI && ssa_val_count(s, v) > 0 && ssa_val_count(s, v) <= 8) {
    for (uint32_t p = 0; p < ssa_val_count(s, v); ++p)
      if (!ssa_is_bool_val(s, (int32_t)s->lists[ssa_val_list(s, v) + p], seen, nseen)) return false;
    return true;
  }
  return false;
}
static bool ssa_select_arm(Ssa *s, uint32_t arm, uint32_t head, uint32_t join) {
  SsaBlock *block = &s->blocks[arm];
  if (block->kind != SB_PLAIN || block->succ[0] != join || block->preds.count != 1 || block->preds.items[0] != head ||
      block->val_count > 2) return false;
  SSA_FOR_VAL(s, block, vid) {
    SsaValue *v = &s->values[vid];
    if (v->dead) continue;
    if (v->cls != SC_INT && v->cls != SC_NONE) return false;
    switch (v->op) {
    case SO_CONST: case SO_ADD: case SO_SUB: case SO_AND: case SO_OR: case SO_XOR: case SO_NOT: case SO_NEG:
    case SO_EXT: case SO_CMP: case SO_COPY: break;
    case SO_SHL: case SO_SHR: case SO_SAR: { uint64_t c; if (!ssa_is_const(s, v->b, &c)) return false; break; }
    default: return false;
    }
  }
  return true;
}
bool ssa_selects(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 || s->ctx->debug_mode) return false;
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t h = order[i];
    SsaBlock *head = &s->blocks[h];
    if (head->kind != SB_IF || head->control < 0 || s->values[head->control].cls != SC_INT) continue;
    uint32_t yes = head->succ[0], no = head->succ[1], join, arms[2] = {UINT32_MAX, UINT32_MAX};
    if (yes == no || yes == h || no == h) continue;
    /* Don't if-convert a profile-cold branch into cmov: a well-predicted
       branch beats a serial data dependency on the loop variable. */
    if (s->blocks[yes].profile_cold || s->blocks[no].profile_cold) continue;
    if (s->blocks[yes].kind == SB_PLAIN && s->blocks[no].kind == SB_PLAIN && s->blocks[yes].succ[0] == s->blocks[no].succ[0] &&
        ssa_select_arm(s, yes, h, s->blocks[yes].succ[0]) && ssa_select_arm(s, no, h, s->blocks[yes].succ[0])) {
      join = s->blocks[yes].succ[0]; arms[0] = yes; arms[1] = no;
    } else if (ssa_select_arm(s, yes, h, no)) { join = no; arms[0] = yes; }
    else if (ssa_select_arm(s, no, h, yes)) { join = yes; arms[1] = no; }
    else continue;
    SsaBlock *j = &s->blocks[join];
    if (join == h || j->preds.count != 2) continue;
    /* Which predecessor of the join stands for the true side. */
    uint32_t true_pred = arms[0] != UINT32_MAX ? arms[0] : h, false_pred = arms[1] != UINT32_MAX ? arms[1] : h;
    int true_index = j->preds.items[0] == true_pred ? 0 : j->preds.items[1] == true_pred ? 1 : -1;
    int false_index = j->preds.items[0] == false_pred ? 0 : j->preds.items[1] == false_pred ? 1 : -1;
    if (true_index < 0 || false_index < 0 || true_index == false_index) continue;
    unsigned phis = 0; bool ok = true;
    int32_t single_phi = -1;
    SSA_FOR_VAL(s, j, vid) {
      if (!ok) break;
      SsaValue *phi = &s->values[vid];
      if (phi->op != SO_PHI) break;
      ok = phi->cls == SC_INT && ssa_val_count(s, phi) == 2;
      single_phi = vid;
      ++phis;
    }
    if (!ok || !phis || phis > 3) continue;
    /* A one-sided equality guard against a nonzero constant (such as `if b == '\\' { i += 1 }`)
       is almost always not-taken; a predicted branch beats a serial cmov dependency.
       Exception: a monotonic boolean flag update (`flag = flag || (x == k)`, e.g.
       `if text[i] == '\n' { saw_newline = true }`), which compiles to branchless
       `cmp; sete; or` with no branch misprediction or cmov critical-path stall. */
    bool one_sided = arms[0] == UINT32_MAX || arms[1] == UINT32_MAX ||
                     s->blocks[arms[0]].val_count == 0 || s->blocks[arms[1]].val_count == 0;
    int bool_or_flag = 0; /* 1: wt==1 -> wf | cond; 2: wf==1 -> wt | !cond */
    if (phis == 1 && single_phi >= 0 && s->values[head->control].op == SO_CMP) {
      int32_t wt = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, &s->values[single_phi]) + (uint32_t)true_index]);
      int32_t wf = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, &s->values[single_phi]) + (uint32_t)false_index]);
      uint64_t kc = 0;
      if (ssa_is_const(s, wt, &kc) && kc == 1 && wf >= 0 && wf != head->control) {
        int32_t seen[16]; unsigned nseen = 0;
        if (ssa_is_bool_val(s, wf, seen, &nseen)) bool_or_flag = 1;
      } else if (ssa_is_const(s, wf, &kc) && kc == 1 && wt >= 0 && wt != head->control) {
        int32_t seen[16]; unsigned nseen = 0;
        if (ssa_is_bool_val(s, wt, seen, &nseen)) bool_or_flag = 2;
      }
    }
    if (one_sided && !bool_or_flag) {
      SsaValue *cv = &s->values[head->control];
      uint64_t kc = 0;
      if (cv->op == SO_CMP && (cv->cond == CC_E || cv->cond == CC_NE) &&
          ((ssa_is_const(s, cv->b, &kc) && kc != 0) || (ssa_is_const(s, cv->a, &kc) && kc != 0)))
        continue;
    }
    /* Do not flatten short-circuit boolean `a || b` / `a && b` diamonds into
       setcc+movzbl+cmov chains; keeping branches lets the hot LHS short-circuit
       and fuse directly with jumps. */
    if (phis == 1 && single_phi >= 0 && !bool_or_flag) {
      int32_t wt = (int32_t)s->lists[ssa_val_list(s, &s->values[single_phi]) + (uint32_t)true_index];
      int32_t wf = (int32_t)s->lists[ssa_val_list(s, &s->values[single_phi]) + (uint32_t)false_index];
      uint64_t kc = 0;
      bool wt_true = wt == head->control || (ssa_is_const(s, wt, &kc) && kc == 1);
      bool wf_false = wf == head->control || (ssa_is_const(s, wf, &kc) && kc == 0);
      if ((wt_true && wf >= 0 &&
           (s->values[wf].op == SO_CMP || s->values[wf].op == SO_FCMP || s->values[wf].op == SO_SELECT ||
            s->values[wf].op == SO_OR || s->values[wf].op == SO_AND || s->values[wf].op == SO_PHI)) ||
          (wf_false && wt >= 0 &&
           (s->values[wt].op == SO_CMP || s->values[wt].op == SO_FCMP || s->values[wt].op == SO_SELECT ||
            s->values[wt].op == SO_OR || s->values[wt].op == SO_AND || s->values[wt].op == SO_PHI)))
        continue;
    }
    /* The arms' values move into the head, before its branch. */
    for (unsigned side = 0; side < 2; ++side) {
      if (arms[side] == UINT32_MAX) continue;
      ssa_block_splice_append(s, h, arms[side]);
      s->blocks[arms[side]].preds.count = 0;
    }
    if (s->failed) return changed;
    head = &s->blocks[h]; j = &s->blocks[join];
    int32_t condition = head->control;
    for (int32_t vid = j->first_val; vid >= 0 && !s->failed; vid = s->val_links[vid].next) {
      uint32_t id = (uint32_t)vid;
      if (s->values[id].op != SO_PHI) break;
      int32_t when_true = (int32_t)s->lists[ssa_val_list(s, &s->values[id]) + (uint32_t)true_index];
      int32_t when_false = (int32_t)s->lists[ssa_val_list(s, &s->values[id]) + (uint32_t)false_index];
      int32_t select;
      uint64_t kc_t = 0, kc_f = 0;
      if (bool_or_flag == 1) {
        select = ssa_value(s, h, SO_OR, SC_INT, when_false, condition, -1, 0, 0);
      } else if (bool_or_flag == 2) {
        SsaValue *cv = &s->values[condition];
        int32_t neg_cmp = ssa_value(s, h, SO_CMP, SC_INT, cv->a, cv->b, -1, 0, 0);
        if (s->failed) return changed;
        s->values[neg_cmp].cond = ssa_negate((Cond)cv->cond);
        ssa_block_append(s, h, (uint32_t)neg_cmp);
        select = ssa_value(s, h, SO_OR, SC_INT, when_true, neg_cmp, -1, 0, 0);
      } else if (ssa_is_const(s, when_true, &kc_t) && kc_t == 1 &&
                 ssa_is_const(s, when_false, &kc_f) && kc_f == 0 &&
                 (s->values[condition].op == SO_CMP || s->values[condition].op == SO_FCMP ||
                  (s->values[condition].op == SO_EXT && !ssa_aux2(s, &s->values[condition]) && ssa_aux(s, &s->values[condition]) == 1))) {
        ssa_replace(s, id, condition);
        j = &s->blocks[join];
        continue;
      } else {
        select = ssa_value(s, h, SO_SELECT, SC_INT, condition, when_true, when_false, 0, 0);
      }
      if (s->failed) return changed;
      ssa_block_append(s, h, (uint32_t)select);
      ssa_replace(s, id, select);
      j = &s->blocks[join];
    }
    head = &s->blocks[h]; j = &s->blocks[join];
    head->kind = SB_PLAIN; head->control = -1;
    head->succ[0] = join; head->succ[1] = UINT32_MAX;
    j->preds.items[0] = h; j->preds.count = 1;
    changed = true;
  }
  if (changed && s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: branches became selects\n", s->f->name);
  return changed;
}
/* Splits edges from a branch into a block with several predecessors, so phi
   moves have a block of their own. */
void ssa_split_edges(Ssa *s) {
  uint32_t blocks = s->block_count;
  for (uint32_t b = 0; b < blocks; ++b) {
    if (!s->blocks[b].reachable || s->blocks[b].kind != SB_IF) continue;
    for (unsigned k = 0; k < 2; ++k) {
      uint32_t to = s->blocks[b].succ[k];
      if (s->blocks[to].preds.count < 2) continue;
      uint32_t middle = ssa_block(s);
      if (s->failed) return;
      SsaBlock *m = &s->blocks[middle];
      m->reachable = m->sealed = true;
      m->loop_depth = s->blocks[to].loop_depth < s->blocks[b].loop_depth ? s->blocks[to].loop_depth : s->blocks[b].loop_depth;
      m->succ[0] = to; m->kind = SB_PLAIN;
      ssa_push(s, &m->preds, b);
      s->blocks[b].succ[k] = middle;
      SsaBlock *t = &s->blocks[to];
      for (uint32_t p = 0; p < t->preds.count; ++p) if (t->preds.items[p] == b) { t->preds.items[p] = middle; break; }
    }
  }
}
/* Cooper, Harvey and Kennedy's iterative dominators over the RPO. */
void ssa_dominators(Ssa *s, const uint32_t *order, uint32_t n) {
  s->dom_valid = false;
  if (n <= 2) {
    for (uint32_t b = 0; b < s->block_count; ++b) {
      s->blocks[b].dom_in = UINT32_MAX;
      s->blocks[b].dom_out = 0;
    }
    if (n >= 1) {
      SsaBlock *b0 = &s->blocks[order[0]];
      b0->idom = order[0]; b0->depth = 0;
      b0->dom_in = 0; b0->dom_out = n;
      if (n == 2) {
        SsaBlock *b1 = &s->blocks[order[1]];
        b1->idom = order[0]; b1->depth = 1;
        b1->dom_in = 1; b1->dom_out = 2;
      }
      s->dom_valid = true;
    }
    return;
  }
  for (uint32_t i = 0; i < n; ++i) s->blocks[order[i]].idom = UINT32_MAX;
  s->blocks[order[0]].idom = order[0];
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t i = 1; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      uint32_t idom = UINT32_MAX;
      for (uint32_t p = 0; p < block->preds.count; ++p) {
        uint32_t pred = block->preds.items[p];
        if (s->blocks[pred].idom == UINT32_MAX) continue;
        if (idom == UINT32_MAX) { idom = pred; continue; }
        uint32_t x = pred, y = idom;
        while (x != y) {
          while (s->blocks[x].order > s->blocks[y].order) x = s->blocks[x].idom;
          while (s->blocks[y].order > s->blocks[x].order) y = s->blocks[y].idom;
        }
        idom = x;
      }
      if (idom != block->idom) { block->idom = idom; changed = true; }
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    s->blocks[b].depth = i ? s->blocks[s->blocks[b].idom].depth + 1 : 0;
  }
  /* Number the dominator tree once so ssa_dominates, ssa_cse and ssa_prove
     answer dominance queries in O(1) without recomputing DFS intervals. */
  size_t bc = s->block_count;
  SsaMark mark = ssa_mark(s);
  uint32_t *scratch = ssa_temp(s, 3 * bc * sizeof(uint32_t));
  if (scratch) {
    uint32_t *child = scratch, *sibling = scratch + bc, *stack = scratch + 2 * bc;
    for (uint32_t b = 0; b < bc; ++b) {
      s->blocks[b].dom_in = UINT32_MAX;
      s->blocks[b].dom_out = 0;
      child[b] = UINT32_MAX;
    }
    for (uint32_t i = n; i-- > 1;) {
      uint32_t b = order[i], parent = s->blocks[b].idom;
      if (parent >= bc) continue;
      sibling[b] = child[parent];
      child[parent] = b;
    }
    uint32_t clock = 0, top = 0;
    stack[top++] = order[0];
    s->blocks[order[0]].dom_in = clock++;
    while (top) {
      uint32_t b = stack[top - 1], next = child[b];
      if (next != UINT32_MAX) {
        child[b] = sibling[next];
        s->blocks[next].dom_in = clock++;
        stack[top++] = next;
      } else {
        s->blocks[b].dom_out = clock++;
        --top;
      }
    }
    s->dom_valid = true;
    ssa_rewind(s, mark);
  }
}
bool ssa_dominates(Ssa *s, uint32_t a, uint32_t b) {
  if (s->dom_valid)
    return s->blocks[a].dom_in <= s->blocks[b].dom_in && s->blocks[b].dom_out <= s->blocks[a].dom_out;
  while (s->blocks[b].depth > s->blocks[a].depth) b = s->blocks[b].idom;
  return a == b;
}
void ssa_replace(Ssa *s, uint32_t id, int32_t with) {
  with = ssa_resolve(s, with);
  if (with == (int32_t)id) return;
  SsaValue *v = &s->values[id];
  if (v->retain_constant && with >= 0 && v->op == s->values[with].op &&
      ((v->op == SO_CONST && v->cls == s->values[with].cls && ssa_aux(s, v) == ssa_aux(s, &s->values[with])) ||
       (v->op == SO_SYMBOL && ssa_aux(s, v) == ssa_aux(s, &s->values[with]) && ssa_aux2(s, v) == ssa_aux2(s, &s->values[with]) &&
        v->c == s->values[with].c)))
    s->values[with].retain_constant = true;
  v->op = SO_COPY; v->a = with; v->b = v->c = -1; v->effect = false; ssa_set_val_count(s, v, 0);
  s->has_copies = true;
}
bool ssa_is_const(Ssa *s, int32_t id, uint64_t *value) {
  if (id < 0 || s->values[id].op != SO_CONST || s->values[id].cls != SC_INT) return false;
  *value = (uint64_t)ssa_aux(s, &s->values[id]);
  return true;
}
static uint64_t ssa_extend(uint64_t x, unsigned bits, bool sign) {
  if (bits >= 64) return x;
  uint64_t mask = (UINT64_C(1) << bits) - 1;
  x &= mask;
  if (sign && (x >> (bits - 1) & 1)) x |= ~mask;
  return x;
}
static bool ssa_condition_holds(Cond cond, uint64_t a, uint64_t b) {
  switch (cond) {
  case CC_E: return a == b;
  case CC_NE: return a != b;
  case CC_B: return a < b;
  case CC_BE: return a <= b;
  case CC_A: return a > b;
  case CC_AE: return a >= b;
  case CC_L: return (int64_t)a < (int64_t)b;
  case CC_LE: return (int64_t)a <= (int64_t)b;
  case CC_G: return (int64_t)a > (int64_t)b;
  case CC_GE: return (int64_t)a >= (int64_t)b;
  default: return false;
  }
}
/* Replaces values computable now. Returns whether anything changed. */
bool x86_lea_target(const Ssa *s) {
  return !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32;
}
bool ssa_fold(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    for (int32_t vid = block->first_val; vid >= 0; vid = s->val_links[vid].next) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      uint64_t x = 0, y = 0, r = 0;
      bool ca = ssa_is_const(s, v->a, &x), cb = ssa_is_const(s, v->b, &y);
      /* Commutative operations keep a constant on the right, where the rules
         below and instruction selection look for it. */
      if (ca && !cb && v->a >= 0 && v->b >= 0 && v->cls == SC_INT && ssa_op_is_commutative(v->op)) {
        int32_t t = v->a; v->a = v->b; v->b = t;
        uint64_t u = x; x = y; y = u;
        ca = false; cb = true;
        changed = true;
      }
      int32_t replacement = -1;
      bool constant = false;
      switch (v->op) {
      case SO_ADD: {
        if (ca && cb) { r = x + y; constant = true; break; }
        if (cb && !y) { replacement = v->a; break; }
        if (ca && !x) { replacement = v->b; break; }
        /* (base + c1) + c2 -> base + (c1 + c2), shortening serial increment
           chains and letting x86 addressing fold base + idx + disp. */
        if (cb && v->cls == SC_INT && !ssa_aux2(s, v) && v->a >= 0) {
          SsaValue *inner = &s->values[v->a];
          uint64_t c1;
          if (inner->op == SO_ADD && inner->cls == SC_INT && !ssa_aux2(s, inner) && inner->a >= 0 &&
              ssa_is_const(s, inner->b, &c1)) {
            uint64_t combined = c1 + y;
            if (!combined) { replacement = inner->a; break; }
            int32_t base_v = inner->a;
            int32_t sum_c = ssa_value(s, order[i], SO_CONST, SC_INT, -1, -1, -1, (int64_t)combined, 0);
            if (s->failed) return false;
            v = &s->values[id];
            v->a = base_v; v->b = sum_c;
            ssa_block_insert_before(s, b, vid, (uint32_t)sum_c);
            changed = true;
            break;
          }
        }
        break;
      }
      case SO_SUB: {
        if (ca && cb) { r = x - y; constant = true; break; }
        if (cb && !y) { replacement = v->a; break; }
        /* (b + c) - b is c: the length of xs[b..b + c]. */
        SsaValue *sum = v->a >= 0 ? &s->values[v->a] : NULL;
        uint64_t c;
        if (sum && (sum->op == SO_ADD || sum->op == SO_ADDO) && sum->cls == SC_INT && v->b >= 0 && sum->a == v->b && ssa_is_const(s, sum->b, &c)) {
          r = c; constant = true;
        } else if (sum && (sum->op == SO_ADD || sum->op == SO_ADDO) && sum->cls == SC_INT && v->b >= 0 && sum->b == v->b && ssa_is_const(s, sum->a, &c)) {
          r = c; constant = true;
        } else if (sum && (sum->op == SO_ADD || sum->op == SO_ADDO) && sum->cls == SC_INT && v->b >= 0 && sum->a == v->b && sum->b >= 0) {
          /* Wrapping arithmetic: (b + x) - b is x, and (x + b) - b is x. */
          replacement = sum->b;
        } else if (sum && (sum->op == SO_ADD || sum->op == SO_ADDO) && sum->cls == SC_INT && v->b >= 0 && sum->b == v->b && sum->a >= 0) {
          replacement = sum->a;
        } else if (sum && (sum->op == SO_ADD || sum->op == SO_ADDO) && sum->cls == SC_INT && v->b >= 0) {
          /* (x + c1) - (x + c2) is c1 - c2 in wrapping arithmetic: e.g.
             slice length of xs[i + 8 .. i + 16]. */
          SsaValue *sub = &s->values[v->b];
          uint64_t c1 = 0, c2 = 0;
          if ((sub->op == SO_ADD || sub->op == SO_ADDO) && sub->cls == SC_INT) {
            int32_t b1 = ssa_is_const(s, sum->b, &c1) ? sum->a : ssa_is_const(s, sum->a, &c1) ? sum->b : -1;
            int32_t b2 = ssa_is_const(s, sub->b, &c2) ? sub->a : ssa_is_const(s, sub->a, &c2) ? sub->b : -1;
            if (b1 >= 0 && b1 == b2) { r = c1 - c2; constant = true; }
          }
        }
        if (!constant && replacement < 0 && v->a >= 0 && v->b >= 0) {
          /* Wrapping arithmetic: ((x + c1) * s) - ((x + c2) * s) == (c1 - c2) * s,
             and ((x + c1) * s) - (x * s) == c1 * s. Simplifies tiled slice lengths
             like `w[i * nv .. (i + 1) * nv]` straight to `nv`. */
          SsaValue *ma = &s->values[v->a], *mb = &s->values[v->b];
          if ((ma->op == SO_MUL || ma->op == SO_MULO) && (mb->op == SO_MUL || mb->op == SO_MULO) &&
              ma->cls == SC_INT && mb->cls == SC_INT && ma->a >= 0 && ma->b >= 0 && mb->a >= 0 && mb->b >= 0) {
            int32_t shared = -1, f1 = -1, f2 = -1;
            if (ma->b == mb->b) { shared = ma->b; f1 = ma->a; f2 = mb->a; }
            else if (ma->a == mb->a) { shared = ma->a; f1 = ma->b; f2 = mb->b; }
            else if (ma->b == mb->a) { shared = ma->b; f1 = ma->a; f2 = mb->b; }
            else if (ma->a == mb->b) { shared = ma->a; f1 = ma->b; f2 = mb->a; }
            if (shared >= 0 && f1 >= 0 && f2 >= 0) {
              bool have_diff = false;
              uint64_t diff = 0;
              if (f1 == f2) { diff = 0; have_diff = true; }
              else {
                SsaValue *vf1 = &s->values[f1], *vf2 = &s->values[f2];
                int32_t base1 = f1, base2 = f2;
                uint64_t c1 = 0, c2 = 0;
                if ((vf1->op == SO_ADD || vf1->op == SO_ADDO) && vf1->cls == SC_INT) {
                  if (vf1->a >= 0 && ssa_is_const(s, vf1->b, &c1)) base1 = vf1->a;
                  else if (vf1->b >= 0 && ssa_is_const(s, vf1->a, &c1)) base1 = vf1->b;
                }
                if ((vf2->op == SO_ADD || vf2->op == SO_ADDO) && vf2->cls == SC_INT) {
                  if (vf2->a >= 0 && ssa_is_const(s, vf2->b, &c2)) base2 = vf2->a;
                  else if (vf2->b >= 0 && ssa_is_const(s, vf2->a, &c2)) base2 = vf2->b;
                }
                if (base1 == base2) { diff = c1 - c2; have_diff = true; }
              }
              if (have_diff) {
                if (diff == 0) { r = 0; constant = true; }
                else if (diff == 1) { replacement = shared; }
                else if (diff <= 64) {
                  int32_t dc = ssa_value(s, order[i], SO_CONST, SC_INT, -1, -1, -1, (int64_t)diff, 0);
                  if (s->failed) return false;
                  v = &s->values[id];
                  v->op = SO_MUL; v->a = shared; v->b = dc;
                  ssa_block_insert_before(s, b, vid, (uint32_t)dc);
                  changed = true;
                  break;
                }
              }
            }
          }
          /* Wrapping arithmetic: a - (a - x) is x (e.g. slice length of xs[len - 4..]),
             and (a + x) - a is x (e.g. slice length of xs[start..start + len]). */
          SsaValue *sub = &s->values[v->b];
          if (!constant && replacement < 0 && (sub->op == SO_SUB || (sub->op == SO_SUBO && !ssa_aux2(s, sub))) &&
              sub->cls == SC_INT && sub->a == v->a && sub->b >= 0) {
            replacement = sub->b;
          }
          SsaValue *add = &s->values[v->a];
          if (!constant && replacement < 0 && (add->op == SO_ADD || add->op == SO_ADDO) && add->cls == SC_INT) {
            if (add->a == v->b && add->b >= 0) replacement = add->b;
            else if (add->b == v->b && add->a >= 0) replacement = add->a;
          }
        }
        break;
      }
      case SO_MUL:
        if (!ca && !cb && v->cls == SC_INT && v->a >= 0 && v->b >= 0) {
          /* (p << k) * q is (p * q) << k: the shift leaves the multiply's
             dependency chain, and can fold into a following add. */
          for (unsigned side = 0; side < 2; ++side) {
            int32_t shifted = side ? v->b : v->a, other = side ? v->a : v->b;
            SsaValue *sh = &s->values[shifted];
            uint64_t bits;
            if (sh->op != SO_SHL || sh->cls != SC_INT || sh->a < 0 || !ssa_is_const(s, sh->b, &bits) || bits >= 64) continue;
            int32_t amount = sh->b, base = sh->a;
            int32_t product = ssa_value(s, order[i], SO_MUL, SC_INT, base, other, -1, 0, 0);
            if (s->failed) return false;
            v = &s->values[id];
            v->op = SO_SHL; v->a = product; v->b = amount;
            ssa_block_insert_before(s, b, vid, (uint32_t)product);
            changed = true;
            break;
          }
          break;
        }
        if (ca && cb) { r = x * y; constant = true; }
        else if (cb && y == 1) replacement = v->a;
        else if (cb && y && !(y & (y - 1))) {
          unsigned shift = 0; while (!(y >> shift & 1)) ++shift;
          int32_t amount = ssa_value(s, order[i], SO_CONST, SC_INT, -1, -1, -1, shift, 0);
          if (s->failed) return false;
          v = &s->values[id];
          v->op = SO_SHL; v->b = amount;
          ssa_block_insert_before(s, b, vid, (uint32_t)amount);
          changed = true;
        }
        break;
      case SO_MULH:
        if (!ssa_aux2(s, v)) {
          if (cb && (y == 0 || y == 1)) { r = 0; constant = true; }
          else if (cb && y && !(y & (y - 1))) {
            unsigned shift = 0; while (!(y >> shift & 1)) ++shift;
            int32_t amount = ssa_value(s, order[i], SO_CONST, SC_INT, -1, -1, -1, 64 - shift, 0);
            if (s->failed) return false;
            v = &s->values[id];
            v->op = SO_SHR; v->b = amount; ssa_set_aux2(s, v, 0);
            ssa_block_insert_before(s, b, vid, (uint32_t)amount);
            changed = true;
          }
        }
        break;
      case SO_AND:
        if (ca && cb) { r = x & y; constant = true; }
        else if (cb && y == UINT64_MAX) replacement = v->a;
        else if (v->a == v->b) replacement = v->a;
        else if (cb && y == 1 && v->a >= 0 &&
                 (s->values[v->a].op == SO_CMP || s->values[v->a].op == SO_FCMP ||
                  (s->values[v->a].op == SO_EXT && !ssa_aux2(s, &s->values[v->a]) && ssa_aux(s, &s->values[v->a]) == 1)))
          replacement = v->a;
        else if (cb && v->a >= 0 && s->values[v->a].op == SO_EXT && s->values[v->a].a >= 0 &&
                 ssa_aux(s, &s->values[v->a]) > 0 && ssa_aux(s, &s->values[v->a]) < 64 &&
                 y <= ((UINT64_C(1) << ssa_aux(s, &s->values[v->a])) - 1)) {
          /* SO_EXT preserves the low `bits` bits; masking within them makes the extension dead. */
          v->a = s->values[v->a].a;
          changed = true;
        }
        break;
      case SO_OR: if (ca && cb) { r = x | y; constant = true; } else if (cb && !y) replacement = v->a; else if (v->a == v->b) replacement = v->a; break;
      case SO_XOR: if (ca && cb) { r = x ^ y; constant = true; } else if (cb && !y) replacement = v->a; break;
      case SO_SHL:
        if (ca && cb && y < 64) { r = x << y; constant = true; }
        else if (cb && !y) replacement = v->a;
        else if (cb && y >= 1 && y <= 6 && v->cls == SC_INT && v->a >= 0) {
          /* Distribute (base + c) << k -> (base << k) + (c << k) so indexed
             accesses like arr[j + 1] share (j << k) with arr[j] and fold
             (c << k) into the x86 memory displacement. */
          SsaValue *inner = &s->values[v->a];
          uint64_t c1 = 0;
          int32_t other = -1;
          if (inner->op == SO_ADD && inner->cls == SC_INT && !ssa_aux2(s, inner) && inner->a >= 0 && inner->b >= 0) {
            if (ssa_is_const(s, inner->b, &c1)) other = inner->a;
            else if (ssa_is_const(s, inner->a, &c1)) other = inner->b;
          }
          if (other >= 0 && c1 != 0) {
            int64_t scaled = (int64_t)(c1 << y);
            if (scaled == (int32_t)scaled) {
              int32_t shift_amt = v->b;
              int32_t sh = ssa_value(s, order[i], SO_SHL, SC_INT, other, shift_amt, -1, 0, 0);
              int32_t sc = ssa_value(s, order[i], SO_CONST, SC_INT, -1, -1, -1, scaled, 0);
              if (s->failed) return false;
              v = &s->values[id];
              v->op = SO_ADD; v->a = sh; v->b = sc;
              ssa_block_insert_before(s, b, vid, (uint32_t)sh);
              ssa_block_insert_before(s, b, vid, (uint32_t)sc);
              changed = true;
            }
          }
        }
        break;
      case SO_SHR: if (ca && cb && y < 64) { r = x >> y; constant = true; } else if (cb && !y) replacement = v->a; break;
      case SO_SAR: if (ca && cb && y < 64) { r = (uint64_t)((int64_t)x >> y); constant = true; } else if (cb && !y) replacement = v->a; break;
      case SO_NEG: if (ca) { r = 0 - x; constant = true; } break;
      case SO_NOT: if (ca) { r = ~x; constant = true; } break;
      case SO_BSWAP: if (ca) { r = ssa_aux(s, v) == 64 ? __builtin_bswap64(x) : (uint64_t)__builtin_bswap32((uint32_t)x); constant = true; } break;
      case SO_FNEG: {
        /* -constant is a constant with the sign bit flipped. */
        SsaValue *operand = v->a >= 0 ? &s->values[v->a] : NULL;
        if (operand && operand->op == SO_CONST && (operand->cls == SC_F64 || operand->cls == SC_F32) && operand->cls == v->cls) {
          uint64_t bits = (uint64_t)ssa_aux(s, operand) ^ (v->cls == SC_F64 ? UINT64_C(0x8000000000000000) : UINT64_C(0x80000000));
          v->op = SO_CONST; ssa_set_aux(s, v, (int64_t)bits); v->a = v->b = v->c = -1; v->effect = false;
          changed = true;
        }
        break;
      }
      case SO_FMUL: {
        /* IEEE-754 exact for all values (including +-0, subnormals, inf, NaN):
           2.0 * x == x + x, saving a multiplier latency cycle and constant reg. */
        if ((v->cls == SC_F64 || v->cls == SC_F32) && v->a >= 0 && v->b >= 0) {
          uint64_t two = v->cls == SC_F64 ? UINT64_C(0x4000000000000000) : UINT64_C(0x40000000);
          SsaValue *va = &s->values[v->a], *vb = &s->values[v->b];
          if (vb->op == SO_CONST && vb->cls == v->cls && (uint64_t)ssa_aux(s, vb) == two) {
            v->op = SO_FADD; v->b = v->a; changed = true;
          } else if (va->op == SO_CONST && va->cls == v->cls && (uint64_t)ssa_aux(s, va) == two) {
            v->op = SO_FADD; v->a = v->b; changed = true;
          }
        }
        break;
      }
      case SO_EXT: {
        if (ca) { r = ssa_extend(x, (unsigned)ssa_aux(s, v), ssa_aux2(s, v) != 0); constant = true; break; }
        SsaValue *inner = &s->values[v->a];
        /* Values already normalized to a range the outer extension keeps. */
        if (inner->op == SO_EXT && ((ssa_aux2(s, inner) == ssa_aux2(s, v) && ssa_aux(s, inner) <= ssa_aux(s, v)) || (!ssa_aux2(s, inner) && ssa_aux2(s, v) && ssa_aux(s, inner) < ssa_aux(s, v))))
          replacement = v->a;
        else if (inner->op == SO_AND && ssa_aux(s, v) >= 1 && ssa_aux(s, v) <= 64) {
          uint64_t mask;
          unsigned kept = (unsigned)ssa_aux(s, v) - (ssa_aux2(s, v) != 0);
          /* An AND mask bounds every result bit. Signed extension is an
             identity only when the sign bit is also known clear. */
          if ((ssa_is_const(s, inner->a, &mask) || ssa_is_const(s, inner->b, &mask)) &&
              (kept == 64 || mask <= ((UINT64_C(1) << kept) - 1))) replacement = v->a;
        }
        else if ((inner->op == SO_CMP || inner->op == SO_FCMP) && ssa_aux(s, v) >= 1) replacement = v->a;
        else if (inner->op == SO_LOAD && !(ssa_aux2(s, inner) >> 9 & 1) && ssa_aux(s, v) != 1) {
          int64_t bits = ssa_aux2(s, inner) & 0xff, sign = ssa_aux2(s, inner) >> 8 & 1;
          if ((sign == ssa_aux2(s, v) && bits <= ssa_aux(s, v)) || (!sign && ssa_aux2(s, v) && bits < ssa_aux(s, v))) replacement = v->a;
        }
        else if (!s->ctx->rv32 && !s->ctx->t32 && inner->op == SO_RESULT && ssa_aux2(s, inner)) {
          int64_t bits = ssa_aux2(s, inner) & 0xff, sign = ssa_aux2(s, inner) >> 8 & 1;
          if ((sign == ssa_aux2(s, v) && bits <= ssa_aux(s, v)) || (!sign && ssa_aux2(s, v) && bits < ssa_aux(s, v))) replacement = v->a;
        }
        break;
      }
      case SO_CMP:
        if (ca && cb) { r = ssa_condition_holds(v->cond, x, y); constant = true; }
        /* Integer identity only: SO_FCMP must retain NaN behavior. */
        else if (v->a >= 0 && v->a == v->b) { r = ssa_condition_holds(v->cond, 0, 0); constant = true; }
        else if (cb) {
          if (y == UINT64_MAX && (v->cond == CC_A || v->cond == CC_BE)) { r = v->cond == CC_BE; constant = true; }
          else if (y == 0 && (v->cond == CC_B || v->cond == CC_AE)) { r = v->cond == CC_AE; constant = true; }
          else if ((int64_t)y == INT64_MAX && (v->cond == CC_G || v->cond == CC_LE)) { r = v->cond == CC_LE; constant = true; }
          else if ((int64_t)y == INT64_MIN && (v->cond == CC_L || v->cond == CC_GE)) { r = v->cond == CC_GE; constant = true; }
          else if ((v->cond == CC_E || v->cond == CC_NE) && v->a >= 0) {
            const SsaValue *av = &s->values[v->a];
            uint64_t k = 0;
            if (av->op == SO_OR && av->cls == SC_INT &&
                ((ssa_is_const(s, av->b, &k) && (k & ~y) != 0) ||
                 (ssa_is_const(s, av->a, &k) && (k & ~y) != 0))) {
              r = v->cond == CC_NE; constant = true;
            } else if (av->op == SO_AND && av->cls == SC_INT &&
                       ((ssa_is_const(s, av->b, &k) && (y & ~k) != 0) ||
                        (ssa_is_const(s, av->a, &k) && (y & ~k) != 0))) {
              r = v->cond == CC_NE; constant = true;
            }
          }
        } else if (ca) {
          if (x == UINT64_MAX && (v->cond == CC_B || v->cond == CC_AE)) { r = v->cond == CC_AE; constant = true; }
          else if (x == 0 && (v->cond == CC_A || v->cond == CC_BE)) { r = v->cond == CC_BE; constant = true; }
          else if ((int64_t)x == INT64_MAX && (v->cond == CC_L || v->cond == CC_GE)) { r = v->cond == CC_GE; constant = true; }
          else if ((int64_t)x == INT64_MIN && (v->cond == CC_G || v->cond == CC_LE)) { r = v->cond == CC_LE; constant = true; }
          else if ((v->cond == CC_E || v->cond == CC_NE) && v->b >= 0) {
            const SsaValue *bv = &s->values[v->b];
            uint64_t k = 0;
            if (bv->op == SO_OR && bv->cls == SC_INT &&
                ((ssa_is_const(s, bv->b, &k) && (k & ~x) != 0) ||
                 (ssa_is_const(s, bv->a, &k) && (k & ~x) != 0))) {
              r = v->cond == CC_NE; constant = true;
            } else if (bv->op == SO_AND && bv->cls == SC_INT &&
                       ((ssa_is_const(s, bv->b, &k) && (x & ~k) != 0) ||
                        (ssa_is_const(s, bv->a, &k) && (x & ~k) != 0))) {
              r = v->cond == CC_NE; constant = true;
            }
          }
        }
        break;
      case SO_SELECT: {
        if (v->b >= 0 && v->b == v->c) { replacement = v->b; break; }
        if (ca) { replacement = x ? v->b : v->c; break; }
        uint64_t z = 0;
        if (cb && y == 1 && ssa_is_const(s, v->c, &z) && z == 0 && v->a >= 0 && v->cls == SC_INT) {
          SsaValue *cond = &s->values[v->a];
          uint64_t m = 0;
          bool is_bool = cond->op == SO_CMP || cond->op == SO_FCMP ||
                         (cond->op == SO_EXT && !ssa_aux2(s, cond) && ssa_aux(s, cond) == 1) ||
                         (cond->op == SO_AND && ((ssa_is_const(s, cond->b, &m) && m == 1) ||
                                                 (ssa_is_const(s, cond->a, &m) && m == 1)));
          if (is_bool) replacement = v->a;
        }
        break;
      }
      case SO_ADDO: case SO_SUBO: case SO_MULO:
        if (ca && cb) {
          bool overflow;
          if (v->op == SO_ADDO) {
            r = x + y;
            overflow = ssa_aux2(s, v) ? ((~(x ^ y) & (x ^ r)) >> 63) != 0 : r < x;
          } else if (v->op == SO_SUBO) {
            r = x - y;
            overflow = ssa_aux2(s, v) ? (((x ^ y) & (x ^ r)) >> 63) != 0 : x < y;
          } else {
            if (ssa_aux2(s, v)) { int64_t product; overflow = __builtin_mul_overflow((int64_t)x, (int64_t)y, &product); r = (uint64_t)product; }
            else overflow = __builtin_mul_overflow(x, y, &r);
          }
          if (!overflow) constant = true;
        } else if (cb && !y && v->op != SO_MULO) replacement = v->a;
        else if (cb && y == 1 && v->op == SO_MULO) replacement = v->a;
        else if (v->op == SO_SUBO && !ssa_aux2(s, v) && v->a >= 0 && v->b >= 0) {
          /* Unsigned (b + x) - b where b + x already checked no-overflow equals x,
             and unsigned a - (a - x) where a - x already checked no-underflow equals x. */
          SsaValue *sum = &s->values[v->a];
          SsaValue *sub = &s->values[v->b];
          if (sum->op == SO_ADDO && !ssa_aux2(s, sum) && sum->cls == SC_INT) {
            if (sum->a == v->b && sum->b >= 0) replacement = sum->b;
            else if (sum->b == v->b && sum->a >= 0) replacement = sum->a;
          } else if (sub->op == SO_SUBO && !ssa_aux2(s, sub) && sub->cls == SC_INT && sub->a == v->a && sub->b >= 0) {
            replacement = sub->b;
          }
        }
        break;
      case SO_LOAD: {
        /* Constant-fold non-atomic integer loads at known offsets inside immutable
           string literals (e.g. unrolled `at(p, i, "//")` / `token_is(p, "if")`). */
        if (v->cls != SC_INT || (ssa_aux2(s, v) >> 9 & 1)) break;
        unsigned bits = (unsigned)(ssa_aux2(s, v) & 0xff), bytes = bits / 8;
        if (!bytes || bytes > 8 || (bits & 7)) break;
        int64_t off = ssa_aux(s, v);
        bool ok = true;
        if (v->b >= 0) {
          uint64_t idx = 0;
          if (!ssa_is_const(s, v->b, &idx) || idx > (UINT64_C(1) << 30) || v->scale > 8) ok = false;
          else off += (int64_t)(idx * (uint64_t)v->scale);
        }
        int32_t base = v->a;
        for (unsigned hop = 0; ok && hop < 4 && base >= 0; ++hop) {
          SsaValue *bv = &s->values[base];
          uint64_t c = 0;
          if (bv->op == SO_COPY) { base = bv->a; }
          else if ((bv->op == SO_ADD || (bv->op == SO_ADDO && !ssa_aux2(s, bv))) && bv->cls == SC_INT) {
            if (bv->a >= 0 && ssa_is_const(s, bv->b, &c) && c <= (UINT64_C(1) << 30)) { off += (int64_t)c; base = bv->a; }
            else if (bv->b >= 0 && ssa_is_const(s, bv->a, &c) && c <= (UINT64_C(1) << 30)) { off += (int64_t)c; base = bv->b; }
            else break;
          } else if (bv->op == SO_LEA) {
            if (bv->b >= 0) {
              if (!ssa_is_const(s, bv->b, &c) || c > (UINT64_C(1) << 30) || bv->scale > 8) { ok = false; break; }
              off += (int64_t)(c * (uint64_t)bv->scale);
            }
            off += ssa_aux(s, bv);
            base = bv->a;
          } else break;
        }
        if (!ok || off < 0 || base < 0) break;
        SsaValue *sym = &s->values[base];
        if (sym->op != SO_SYMBOL || ssa_aux2(s, sym) != SYM_LOCAL) break;
        const uint8_t *src = NULL;
        if (s->defer_literals && ssa_aux(s, sym) == SSA_PENDING_LITERAL && (uint32_t)sym->c < s->ir->string_count) {
          const DynIrString *str = &s->ir->strings[sym->c];
          if ((uint64_t)off + bytes <= str->length) src = str->data + off;
        } else if (!s->defer_literals && ssa_aux(s, sym) == 1 && sym->c >= 0) {
          uint64_t pos = (uint64_t)sym->c + (uint64_t)off;
          if (pos + bytes <= s->ctx->rodata.n) src = s->ctx->rodata.data + pos;
        }
        if (src) {
          uint64_t val = 0;
          for (unsigned bi = 0; bi < bytes; ++bi) val |= (uint64_t)src[bi] << (bi * 8);
          r = ssa_extend(val, bits, (ssa_aux2(s, v) >> 8 & 1) != 0);
          constant = true;
        }
        break;
      }
      case SO_CHECK:
        if (ca && cb && ssa_condition_holds(v->cond, x, y)) { v->dead = true; changed = true; }
        else if (v->a == v->b && (v->cond == CC_E || v->cond == CC_BE || v->cond == CC_AE || v->cond == CC_LE || v->cond == CC_GE)) {
          v->dead = true; changed = true;
        }
        break;
      default: break;
      }
      if (constant) {
        v = &s->values[id];
        v->op = SO_CONST; ssa_set_aux(s, v, (int64_t)r); v->a = v->b = v->c = -1; v->effect = false; v->cls = SC_INT;
        changed = true;
      } else if (replacement >= 0) { ssa_replace(s, id, replacement); changed = true; }
    }
    /* Remove dead checks from the block. */
    SSA_FOR_VAL_SAFE(s, block, vid, nxt) {
      if (s->values[vid].dead) ssa_block_unlink(s, b, (uint32_t)vid);
    }
    /* Branches on constants become jumps; branches on `bool ^ 1` flip arms
       directly so `!cond` never emits `xor $1; test; jcc` and lets `cond` fuse. */
    uint64_t c;
    if (block->kind == SB_IF && block->control >= 0) {
      SsaValue *cv = &s->values[block->control];
      if (cv->op == SO_XOR && cv->cls == SC_INT && cv->a >= 0 && cv->b >= 0) {
        int32_t inner = -1;
        uint64_t xc = 0;
        if (ssa_is_const(s, cv->b, &xc) && xc == 1) inner = cv->a;
        else if (ssa_is_const(s, cv->a, &xc) && xc == 1) inner = cv->b;
        if (inner >= 0) {
          const SsaValue *iv = &s->values[inner];
          bool is_bool = iv->op == SO_CMP || iv->op == SO_FCMP ||
                         (iv->op == SO_EXT && !ssa_aux2(s, iv) && ssa_aux(s, iv) == 1);
          if (!is_bool && iv->op == SO_PHI && ssa_val_count(s, iv) > 0 && ssa_val_count(s, iv) <= 4) {
            is_bool = true;
            for (uint32_t p = 0; p < ssa_val_count(s, iv) && is_bool; ++p) {
              int32_t op = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, iv) + p]);
              uint64_t pk = 0;
              if (op == inner) continue;
              if (op < 0) { is_bool = false; break; }
              const SsaValue *ov = &s->values[op];
              is_bool = (ssa_is_const(s, op, &pk) && pk <= 1) ||
                        ov->op == SO_CMP || ov->op == SO_FCMP ||
                        (ov->op == SO_EXT && !ssa_aux2(s, ov) && ssa_aux(s, ov) == 1);
            }
          }
          if (is_bool) {
            uint32_t tmp = block->succ[0];
            block->succ[0] = block->succ[1];
            block->succ[1] = tmp;
            block->control = inner;
            changed = true;
          }
        }
      }
    }
    if (block->kind == SB_IF && ssa_is_const(s, block->control, &c)) {
      uint32_t keep = block->succ[c ? 0 : 1], drop = block->succ[c ? 1 : 0];
      block->kind = SB_PLAIN; block->succ[0] = keep; block->succ[1] = UINT32_MAX;
      s->cfg_dirty = true;
      if (drop != keep) {
        SsaBlock *t = &s->blocks[drop];
        for (uint32_t p = 0; p < t->preds.count; ++p) {
          if (t->preds.items[p] != order[i]) continue;
          SSA_FOR_VAL(s, t, qid) {
            SsaValue *phi = &s->values[qid];
            if (phi->op != SO_PHI) break;
            memmove(&s->lists[ssa_val_list(s, phi) + p], &s->lists[ssa_val_list(s, phi) + p + 1], (ssa_val_count(s, phi) - p - 1) * sizeof(uint32_t));
            ssa_set_val_count(s, phi, ssa_val_count(s, phi) - 1);
          }
          memmove(&t->preds.items[p], &t->preds.items[p + 1], (t->preds.count - p - 1) * sizeof(uint32_t));
          --t->preds.count;
          break;
        }
      } else {
        /* Both edges reached the same block: drop the duplicate predecessor. */
        SsaBlock *t = &s->blocks[keep];
        for (uint32_t p = t->preds.count; p-- > 0;) {
          if (t->preds.items[p] != order[i]) continue;
          SSA_FOR_VAL(s, t, qid) {
            SsaValue *phi = &s->values[qid];
            if (phi->op != SO_PHI) break;
            memmove(&s->lists[ssa_val_list(s, phi) + p], &s->lists[ssa_val_list(s, phi) + p + 1], (ssa_val_count(s, phi) - p - 1) * sizeof(uint32_t));
            ssa_set_val_count(s, phi, ssa_val_count(s, phi) - 1);
          }
          memmove(&t->preds.items[p], &t->preds.items[p + 1], (t->preds.count - p - 1) * sizeof(uint32_t));
          --t->preds.count;
          break;
        }
      }
      changed = true;
    }
  }
  /* Phis whose operands agree are that operand. */
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      if (v->op != SO_PHI) break;
      int32_t same = -1; bool unique = true;
      for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
        int32_t op = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + p]);
        if (op == (int32_t)id || op == same) continue;
        if (same >= 0) { unique = false; break; }
        same = op;
      }
      if (unique && same >= 0) { ssa_replace(s, id, same); changed = true; }
    }
  }
  return changed;
}
/* Values without side effects, or whose effect (a check) repeats harmlessly. */
bool ssa_pure(const Ssa *s, const SsaValue *v) {
  return (ssa_op_info[v->op].flags & SSA_OP_PURE) != 0 &&
         (v->op != SO_SYMBOL || ssa_aux2(s, v) != SYM_TLS);
}
static uint64_t ssa_key(const Ssa *s, const SsaValue *v) {
  uint64_t h = v->op * UINT64_C(0x100000001b3) ^ v->cls;
  h = (h ^ (uint64_t)(uint32_t)v->a) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)(uint32_t)v->b) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)(uint32_t)v->c) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)ssa_aux(s, v)) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)ssa_aux2(s, v) ^ (uint64_t)v->cond << 40 ^ (uint64_t)v->scale << 48) * UINT64_C(0x100000001b3);
  return h;
}
static bool ssa_same(const Ssa *s, const SsaValue *x, const SsaValue *y) {
  return x->op == y->op && x->cls == y->cls && x->a == y->a && x->b == y->b && x->c == y->c &&
         ssa_aux(s, x) == ssa_aux(s, y) && ssa_aux2(s, x) == ssa_aux2(s, y) && x->cond == y->cond && x->scale == y->scale;
}
/* A memory operand as base + index*scale + displacement, looking through
   constant-offset LEAs of the base so equal addresses compare equal. */
SsaPlace ssa_place(Ssa *s, const SsaValue *v) {
  SsaPlace p = {ssa_resolve(s, v->a), ssa_resolve(s, v->b), v->scale, ssa_aux(s, v)};
  uint64_t ic = 0;
  if (p.index >= 0 && ssa_is_const(s, p.index, &ic)) {
    p.displacement += (int64_t)(ic * (uint64_t)p.scale);
    p.index = -1;
    p.scale = 1;
  }
  for (unsigned depth = 0; p.base >= 0 && depth < 8; ++depth) {
    const SsaValue *u = &s->values[p.base];
    if (u->op == SO_LEA && u->b < 0) {
      p.displacement += ssa_aux(s, u);
      p.base = ssa_resolve(s, u->a);
      continue;
    }
    if (u->op == SO_ADD && u->cls == SC_INT) {
      uint64_t c = 0;
      if (ssa_is_const(s, u->b, &c)) {
        p.displacement += (int64_t)c;
        p.base = ssa_resolve(s, u->a);
        continue;
      }
      if (ssa_is_const(s, u->a, &c)) {
        p.displacement += (int64_t)c;
        p.base = ssa_resolve(s, u->b);
        continue;
      }
    }
    break;
  }
  return p;
}
bool ssa_same_place(const Ssa *s, SsaPlace x, SsaPlace y) {
  if (x.index != y.index || (x.index >= 0 && x.scale != y.scale)) return false;
  if (x.base == y.base) return x.displacement == y.displacement;
  if (x.base >= 0 && y.base >= 0 && s->values[x.base].op == SO_FRAME && s->values[y.base].op == SO_FRAME)
    return ssa_aux(s, &s->values[x.base]) + x.displacement == ssa_aux(s, &s->values[y.base]) + y.displacement;
  return false;
}
/* Cached symbol id for dyn_region_alloc (0=unchecked, UINT32_MAX=absent). */
uint32_t ssa_region_alloc_sym(Ssa *s) {
  if (s->alloc_sym) return s->alloc_sym;
  s->alloc_sym = UINT32_MAX;
  for (size_t i = 0; i < s->ir->function_count; ++i) {
    const DynIrFunction *f = &s->ir->functions[i];
    const char *nm = f->link_name && f->link_name[0] ? f->link_name : f->name;
    if (nm && !strcmp(nm, "dyn_region_alloc") && s->ctx->function_symbols && s->ctx->function_symbols[i]) {
      s->alloc_sym = s->ctx->function_symbols[i];
      break;
    }
  }
  return s->alloc_sym;
}
/* Strip constant offsets/copies to find the underlying pointer provenance.
   When `offset`/`exact` are provided, accumulates the exact byte offset from
   the returned root (setting `*exact = false` if a non-constant index or
   out-of-range offset was stripped). */
int32_t ssa_ptr_root_off(Ssa *s, int32_t id, int64_t *offset, bool *exact) {
  int64_t off = 0;
  bool ex = true;
  for (unsigned d = 0; id >= 0 && d < 8; ++d) {
    id = ssa_resolve(s, id);
    if (id < 0) break;
    const SsaValue *v = &s->values[id];
    if (v->op == SO_COPY) { id = v->a; continue; }
    if (v->op == SO_LEA && v->a >= 0) {
      int64_t step = ssa_aux(s, v);
      if (v->b >= 0) {
        uint64_t ic = 0;
        if (ssa_is_const(s, v->b, &ic) && ic <= (uint64_t)INT32_MAX && v->scale <= 64) {
          step += (int64_t)ic * v->scale;
        } else {
          ex = false;
        }
      }
      if (ex && step >= INT32_MIN && step <= INT32_MAX && off >= INT32_MIN && off <= INT32_MAX) off += step;
      else ex = false;
      id = v->a;
      continue;
    }
    if (v->op == SO_ADD && v->a >= 0 && v->b >= 0) {
      uint64_t c;
      int32_t next = -1;
      if (ssa_is_const(s, v->b, &c)) next = v->a;
      else if (ssa_is_const(s, v->a, &c)) next = v->b;
      if (next >= 0) {
        int64_t sc = (int64_t)c;
        if (ex && sc >= INT32_MIN && sc <= INT32_MAX && off >= INT32_MIN && off <= INT32_MAX) off += sc;
        else ex = false;
        id = next;
        continue;
      }
    }
    break;
  }
  if (offset) *offset = off;
  if (exact) *exact = ex;
  return id;
}
int32_t ssa_ptr_root(Ssa *s, int32_t id) {
  return ssa_ptr_root_off(s, id, NULL, NULL);
}
/* Whether `id` is a freshly allocated pointer from dyn_region_alloc whose
   region parameter came from outside the stack (cannot alias SO_PARAM). */
static bool ssa_is_fresh_region_alloc_call(Ssa *s, int32_t id) {
  if (id < 0) return false;
  const SsaValue *v = &s->values[id];
  if (v->op != SO_RESULT || v->a < 0) return false;
  const SsaValue *call = &s->values[v->a];
  uint32_t asym = ssa_region_alloc_sym(s);
  if (call->op != SO_CALL || ssa_aux2(s, call) != 0 || asym == UINT32_MAX || (uint32_t)ssa_aux(s, call) != asym) return false;
  return true;
}
bool ssa_is_fresh_region_alloc(Ssa *s, int32_t id) {
  if (id < 0) return false;
  const SsaValue *v = &s->values[id];
  if (v->op == SO_PHI) {
    uint32_t cnt = ssa_val_count(s, v);
    if (cnt == 2 || cnt == 3) {
      for (uint32_t k = 0; k < cnt; ++k)
        if (ssa_is_fresh_region_alloc_call(s, (int32_t)s->lists[ssa_val_list(s, v) + k])) return true;
    }
    return false;
  }
  return ssa_is_fresh_region_alloc_call(s, id);
}
/* Extract a positive constant stride (> 1) of an index expression `idx * scale`, or 0. */
static int64_t ssa_index_stride(Ssa *s, int32_t idx, int64_t scale) {
  if (idx < 0 || scale <= 0 || scale > 4096) return 0;
  idx = ssa_resolve(s, idx);
  if (idx < 0) return 0;
  const SsaValue *v = &s->values[idx];
  uint64_t c = 0;
  if ((v->op == SO_MUL || v->op == SO_MULO) && v->cls == SC_INT) {
    if (ssa_is_const(s, v->b, &c) && c >= 1 && c <= 4096) {
      int64_t st = (int64_t)c * scale;
      return st >= 2 && st <= 4096 ? st : 0;
    }
    if (ssa_is_const(s, v->a, &c) && c >= 1 && c <= 4096) {
      int64_t st = (int64_t)c * scale;
      return st >= 2 && st <= 4096 ? st : 0;
    }
  } else if (v->op == SO_SHL && v->cls == SC_INT && ssa_is_const(s, v->b, &c) && c >= 1 && c <= 12) {
    int64_t st = (INT64_C(1) << c) * scale;
    return st >= 2 && st <= 4096 ? st : 0;
  }
  return scale >= 2 ? scale : 0;
}
/* Decompose a memory place into `root + k*stride + off` where `stride == 0`
   means no variable index was seen. Returns false if an unstrided variable
   index is present or offsets exceed int32 range. */
static bool ssa_place_strided_root(Ssa *s, SsaPlace p, int32_t *root_out, int64_t *off_out, int64_t *stride_out) {
  int64_t off = p.displacement, stride = 0;
  if (p.index >= 0) {
    uint64_t ic = 0;
    if (ssa_is_const(s, p.index, &ic) && ic <= (uint64_t)INT32_MAX && p.scale >= 1 && p.scale <= 64) {
      off += (int64_t)ic * p.scale;
    } else {
      stride = ssa_index_stride(s, p.index, p.scale);
      if (!stride) return false;
    }
  }
  int32_t id = p.base;
  for (unsigned d = 0; id >= 0 && d < 8; ++d) {
    id = ssa_resolve(s, id);
    if (id < 0) return false;
    const SsaValue *v = &s->values[id];
    if (v->op == SO_COPY) { id = v->a; continue; }
    if (v->op == SO_LEA && v->a >= 0) {
      int64_t step = ssa_aux(s, v);
      if (v->b >= 0) {
        uint64_t ic = 0;
        if (ssa_is_const(s, v->b, &ic) && ic <= (uint64_t)INT32_MAX && v->scale >= 1 && v->scale <= 64) {
          step += (int64_t)ic * v->scale;
        } else {
          int64_t st = ssa_index_stride(s, v->b, v->scale);
          if (!st || (stride && stride != st)) return false;
          stride = st;
        }
      }
      if (step < INT32_MIN || step > INT32_MAX || off < INT32_MIN || off > INT32_MAX) return false;
      off += step;
      id = v->a;
      continue;
    }
    if (v->op == SO_ADD && v->cls == SC_INT && v->a >= 0 && v->b >= 0) {
      uint64_t c = 0;
      if (ssa_is_const(s, v->b, &c)) {
        int64_t sc = (int64_t)c;
        if (sc < INT32_MIN || sc > INT32_MAX || off < INT32_MIN || off > INT32_MAX) return false;
        off += sc; id = v->a; continue;
      }
      if (ssa_is_const(s, v->a, &c)) {
        int64_t sc = (int64_t)c;
        if (sc < INT32_MIN || sc > INT32_MAX || off < INT32_MIN || off > INT32_MAX) return false;
        off += sc; id = v->b; continue;
      }
      int64_t sb = ssa_index_stride(s, v->b, 1);
      if (sb && (!stride || stride == sb)) { stride = sb; id = v->a; continue; }
      int64_t sa = ssa_index_stride(s, v->a, 1);
      if (sa && (!stride || stride == sa)) { stride = sa; id = v->b; continue; }
    }
    break;
  }
  if (id < 0) return false;
  *root_out = id;
  *off_out = off;
  *stride_out = stride;
  return true;
}
/* Conservative proof that two memory accesses cannot overlap. */
bool ssa_places_disjoint(Ssa *s, SsaPlace a, uint64_t a_bytes, uint8_t a_tbaa,
                                SsaPlace b, uint64_t b_bytes, uint8_t b_tbaa) {
  if (!a_bytes || !b_bytes) return false;
  if (!s->has_ptr_cast && a_tbaa != TBAA_ANY && b_tbaa != TBAA_ANY && a_tbaa != b_tbaa)
    return true;
  if (a.base == b.base && a.index == b.index && a.scale == b.scale &&
      (a.displacement + (int64_t)a_bytes <= b.displacement ||
       b.displacement + (int64_t)b_bytes <= a.displacement))
    return true;
  int64_t off_a = 0, off_b = 0;
  bool exact_a = true, exact_b = true;
  int32_t ra = ssa_ptr_root_off(s, a.base, &off_a, &exact_a);
  int32_t rb = ssa_ptr_root_off(s, b.base, &off_b, &exact_b);
  if (ra < 0 || rb < 0) return false;
  const SsaValue *va = &s->values[ra], *vb = &s->values[rb];
  /* A local stack frame slot cannot alias a caller-passed SO_PARAM or a global. */
  if (va->op == SO_FRAME && (vb->op == SO_PARAM || (vb->op == SO_SYMBOL && ssa_aux2(s, vb) == SYM_GLOBAL))) return true;
  if (vb->op == SO_FRAME && (va->op == SO_PARAM || (va->op == SO_SYMBOL && ssa_aux2(s, va) == SYM_GLOBAL))) return true;
  /* Two distinct global symbols cannot overlap. */
  if (va->op == SO_SYMBOL && ssa_aux2(s, va) == SYM_GLOBAL && vb->op == SO_SYMBOL && ssa_aux2(s, vb) == SYM_GLOBAL &&
      ssa_aux(s, va) != ssa_aux(s, vb))
    return true;
  /* Non-overlapping constant offsets from the same root pointer (any root,
     including SO_PARAM/SO_PHI/SO_LOAD after inlining) with identical index. */
  if (ra == rb && exact_a && exact_b && a.index == b.index && a.scale == b.scale) {
    int64_t a0 = off_a + a.displacement, b0 = off_b + b.displacement;
    if (a0 + (int64_t)a_bytes <= b0 || b0 + (int64_t)b_bytes <= a0) return true;
  }
  /* Distinct non-overlapping frame slots (when no variable index is involved). */
  if (va->op == SO_FRAME && vb->op == SO_FRAME && exact_a && exact_b && a.index < 0 && b.index < 0) {
    int64_t a0 = (int32_t)ssa_aux(s, va) + off_a + a.displacement;
    int64_t b0 = (int32_t)ssa_aux(s, vb) + off_b + b.displacement;
    if (a0 + (int64_t)a_bytes <= b0 || b0 + (int64_t)b_bytes <= a0) return true;
  }
  /* Disjoint struct fields in the same strided array (`nodes[n].first_child`
     at +8 vs `nodes[c].parent` at +16 with stride 24): non-overlapping byte
     intervals modulo stride S cannot intersect for any indices n, c. */
  int32_t sra = -1, srb = -1;
  int64_t soa = 0, sob = 0, sta = 0, stb = 0;
  if (ssa_place_strided_root(s, a, &sra, &soa, &sta) &&
      ssa_place_strided_root(s, b, &srb, &sob, &stb) && sra == srb) {
    int64_t st = sta ? sta : stb;
    if (st >= 2 && (!sta || !stb || sta == stb) && ((st & (st - 1)) == 0 || !s->has_ptr_cast)) {
      int64_t ma = ((soa % st) + st) % st;
      int64_t mb = ((sob % st) + st) % st;
      if (ma + (int64_t)a_bytes <= st && mb + (int64_t)b_bytes <= st &&
          (ma + (int64_t)a_bytes <= mb || mb + (int64_t)b_bytes <= ma))
        return true;
    }
  }
  /* A fresh dyn_region_alloc result cannot alias a pre-existing SO_PARAM pointer
     or another distinct dyn_region_alloc result. */
  bool fa = ssa_is_fresh_region_alloc(s, ra), fb = ssa_is_fresh_region_alloc(s, rb);
  if (fa && (vb->op == SO_PARAM || (fb && ra != rb))) return true;
  if (fb && va->op == SO_PARAM) return true;
  return false;
}
/* An integer load whose bits go straight to a float register loads the float
   directly when no memory effect lies between; the integer load then dies. */
bool ssa_float_loads(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL_SAFE(s, block, self_id, nxt) {
      uint32_t self = (uint32_t)self_id;
      SsaValue *v = &s->values[self];
      if (v->op != SO_BITS || (v->cls != SC_F32 && v->cls != SC_F64)) continue;
      int32_t load = ssa_resolve(s, v->a);
      /* Bits out of a float and straight back are that float. */
      if (load >= 0 && s->values[load].op == SO_BITS) {
        int32_t origin = ssa_resolve(s, s->values[load].a);
        if (origin >= 0 && s->values[origin].cls == v->cls) {
          ssa_replace(s, self, origin);
          v->dead = true;
          ssa_block_unlink(s, order[i], self);
          changed = true;
        }
        continue;
      }
      if (load < 0 || s->values[load].op != SO_LOAD || s->values[load].cls != SC_INT) continue;
      unsigned bits = v->cls == SC_F32 ? 32 : 64;
      if (ssa_aux2(s, &s->values[load]) != SSA_MEM(bits, 0, 0)) continue;
      /* Walk backwards through live values preceding v; plain fall-through
         blocks left by proven checks count as this block. */
      const SsaBlock *at = block;
      int32_t back = s->val_links[self_id].prev;
      uint32_t steps = 0;
      bool searching = true;
      while (searching && steps < 64) {
        while (back >= 0 && searching && steps++ < 64) {
          int32_t id = back;
          back = s->val_links[back].prev;
          const SsaValue *between = &s->values[id];
          if (id == load) {
            SsaValue copy = *between;
            uint8_t cls = v->cls;
            uint32_t vid = self;
            *v = copy;
            ssa_clone_extra(s, vid);
            v = &s->values[vid];
            v->cls = cls;
            v->block = order[i];
            ssa_set_aux2(s, v, SSA_MEM(bits, 0, 1));
            if (s->value_pos) ssa_set_value_pos(s, vid, ssa_value_pos(s, (uint32_t)id));
            if (s->val_check_origin) ssa_set_check_origin(s, vid, ssa_check_origin(s, (uint32_t)id));
            changed = true;
            searching = false;
          } else if (between->effect && between->op != SO_LOAD && between->op != SO_CHECK && between->op != SO_CHECK_SHL)
            searching = false;
        }
        if (!searching || steps >= 64 || at->preds.count != 1) break;
        at = &s->blocks[at->preds.items[0]];
        if (at->kind != SB_PLAIN) break;
        back = at->last_val;
      }
    }
  }
  return changed;
}
/* A memory effect for load reuse: anything that may write memory. Checks
   may fail, but cannot change memory on the path that continues. */
bool ssa_value_writes(const SsaValue *v) {
  if (!v->effect) return false;
  if (v->op == SO_CALL && v->readonly_call) return false;
  return (ssa_op_info[v->op].flags & SSA_OP_WRITES_MEM) != 0;
}
/* Whether block sees the memory its immediate dominator had at its end:
   no block on a path between them writes memory. The walk goes back from
   the predecessors and stops at the dominator; a long walk gives up.
   Reaching block again is a loop through it: then block itself is on such
   a path, so it must not write either (a loop header whose loop writes
   nothing sees the memory it was entered with). */
static bool ssa_quiet_since_idom(Ssa *s, uint32_t block, uint32_t *work, uint32_t *seen, uint32_t stamp) {
  uint32_t dominator = s->blocks[block].idom, top = 0, visits = 0;
  if (dominator == UINT32_MAX || dominator == block) return false;
  SsaBlock *b = &s->blocks[block];
  if (b->preds.count > 64) return false;
  for (uint32_t p = 0; p < b->preds.count; ++p) work[top++] = b->preds.items[p];
  bool looped = false;
  while (top) {
    uint32_t at = work[--top];
    if (at == dominator) continue;
    if (at == block) {
      if (looped) continue;
      looped = true;
      SSA_FOR_VAL(s, b, vid)
        if (ssa_value_writes(&s->values[vid])) return false;
      continue;
    }
    if (at >= s->block_count || ++visits > 32) return false;
    if (seen[at] == stamp) continue;
    seen[at] = stamp;
    SsaBlock *x = &s->blocks[at];
    if (!x->preds.count) return false;
    SSA_FOR_VAL(s, x, vid)
      if (ssa_value_writes(&s->values[vid])) return false;
    if (top + x->preds.count > 64) return false;
    for (uint32_t p = 0; p < x->preds.count; ++p) work[top++] = x->preds.items[p];
  }
  return true;
}
/* Reuse exact loads only along a chain of blocks and between memory effects.
   An exact full-width store also supplies subsequent loads until a barrier.
   Every store/call/copy is a barrier, including stores through const aliases,
   except that consecutive stores through one base and index at disjoint
   constant offsets cannot overwrite each other, so each still supplies loads,
   and a store leaves the loads of the chain through the same base and index
   whose bytes it cannot reach (`state.at += 1` keeps `state.source`): the
   addresses differ by constants, whatever the types.
   Both carry into a block whose only predecessor is the previous one.
   Checks may fail, but cannot change memory on the path that continues here.
   A join, such as a loop exit, also reuses the loads of blocks that
   dominate it when no path from its immediate dominator writes memory. */
/* Whether an integer value is already zero-extended to `bits` (< 64) at `block`. */
static bool ssa_fits_unsigned_bits(Ssa *s, int32_t id, unsigned bits, uint32_t block) {
  if (id < 0 || s->values[id].cls != SC_INT) return false;
  if (bits >= 64) return true;
  uint64_t limit = (UINT64_C(1) << bits) - 1;
  const SsaValue *v = &s->values[id];
  if (bits == 32 && v->w32) return true;
  switch (v->op) {
  case SO_CONST: return (uint64_t)ssa_aux(s, v) <= limit;
  case SO_EXT: return !ssa_aux2(s, v) && (uint64_t)ssa_aux(s, v) <= bits;
  case SO_LOAD: return !(ssa_aux2(s, v) & 512) && !(ssa_aux2(s, v) & 256) && (uint64_t)(ssa_aux2(s, v) & 0xff) <= bits;
  case SO_RESULT: return !s->ctx->rv32 && !s->ctx->t32 && ssa_aux2(s, v) && !(ssa_aux2(s, v) & 256) && (uint64_t)(ssa_aux2(s, v) & 0xff) <= bits;
  case SO_CMP: case SO_FCMP: return true;
  case SO_AND: {
    uint64_t c;
    if ((ssa_is_const(s, v->a, &c) && c <= limit) || (ssa_is_const(s, v->b, &c) && c <= limit)) return true;
    break;
  }
  default: break;
  }
  if (s->dom_valid && block < s->block_count) {
    uint64_t lo = 0, hi = UINT64_MAX;
    ssa_range(s, id, block, &lo, &hi, 0);
    if (hi <= limit) return true;
  }
  return false;
}
bool ssa_reuse_loads(Ssa *s, const uint32_t *order, uint32_t n) {
  /* One epoch can span many blocks (a reused dominator epoch, or blocks that
     continue their predecessor), so every load of the function may share the
     table. Size it by all loads, not the largest block, so it stays at most
     half full and the probe below always reaches a free slot. */
  uint32_t loads = 0, store_ops = 0, capacity = 64, reused = 0, forwarded = 0;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, vid) {
      uint8_t op = s->values[vid].op;
      loads += op == SO_LOAD;
      store_ops += op == SO_STORE;
    }
  }
  if (!loads || (loads == 1 && !store_ops)) return false;
  while (capacity < (uint64_t)loads * 2) {
    if (capacity > UINT32_MAX / 2) { s->failed = true; return false; }
    capacity *= 2;
  }
  typedef struct { uint32_t epoch, hash; int32_t value; uint32_t block; } LoadEntry;
  LoadEntry *table = ssa_temp_zero(s, (size_t)(capacity) * (sizeof(*table)));
  /* By block: the epoch at its end, or 0 before it is visited. */
  uint32_t *end_epoch = n > 1 ? ssa_temp_zero(s, (size_t)s->block_count * sizeof(uint32_t)) : NULL;
  uint32_t *work = n > 1 ? ssa_temp(s, 64 * sizeof(uint32_t)) : NULL;
  uint32_t *seen = n > 1 ? ssa_temp_zero(s, (size_t)s->block_count * sizeof(uint32_t)) : NULL;
  if (!table || (n > 1 && (!end_epoch || !work || !seen))) { ssa_out_of_memory(s); return false; }
  /* epoch names the memory state; top is the last one handed out. Entries
     of a reused epoch may come from blocks that do not dominate the one
     looking, so then a hit must also dominate. */
  uint32_t epoch = 0, top = 0;
  bool dominated = false;
  enum { STORE_RUN = 8, LIVE_LOADS = 32 };
  typedef struct { int32_t id; SsaPlace place; uint64_t bytes; } TrackedStore;
  typedef struct { int32_t id; SsaPlace place; uint64_t bytes; uint64_t key; } TrackedLoad;
  TrackedStore stores[STORE_RUN]; uint32_t store_count = 0;
  /* Loads of this chain of blocks in the table, which a store at other
     bytes of the same base and index keeps. */
  TrackedLoad live[LIVE_LOADS]; uint32_t live_count = 0;
  /* By block: its live loads at its end, for a join that takes over its
     immediate dominator's memory. They dominate the join. */
  uint32_t saved_capacity = 2 * loads + 64, saved_count = 0;
  TrackedLoad *saved = n > 1 ? ssa_temp(s, (size_t)saved_capacity * sizeof(*saved)) : NULL;
  uint32_t *saved_at = n > 1 ? ssa_temp_zero(s, (size_t)s->block_count * sizeof(uint32_t)) : NULL;
  uint8_t *saved_n = n > 1 ? ssa_temp_zero(s, (size_t)s->block_count) : NULL;
  uint32_t saved_st_capacity = store_ops ? 2 * store_ops + 64 : 0, saved_st_count = 0;
  TrackedStore *saved_st = (n > 1 && saved_st_capacity) ? ssa_temp(s, (size_t)saved_st_capacity * sizeof(*saved_st)) : NULL;
  uint32_t *saved_st_at = (n > 1 && saved_st_capacity) ? ssa_temp_zero(s, (size_t)s->block_count * sizeof(uint32_t)) : NULL;
  uint8_t *saved_st_n = (n > 1 && saved_st_capacity) ? ssa_temp_zero(s, (size_t)s->block_count) : NULL;
  if (n > 1 && (!saved || !saved_at || !saved_n || (saved_st_capacity && (!saved_st || !saved_st_at || !saved_st_n)))) {
    ssa_out_of_memory(s); return false;
  }

  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    /* A block whose only predecessor is the previous one, a plain block or
       a branch, sees exactly that block's memory at its end. */
    SsaBlock *previous = i ? &s->blocks[order[i - 1]] : NULL;
    bool continues = previous && block->preds.count == 1 && block->preds.items[0] == order[i - 1] &&
                     (previous->kind == SB_PLAIN || previous->kind == SB_IF);
    if (!continues) {
      store_count = live_count = 0;
      uint32_t idom = block->idom;
      /* A block whose only predecessor came earlier, but not just before
         it, sees that block's memory at its end; a join, its immediate
         dominator's when no path between them writes. */
      if (end_epoch && idom < s->block_count && end_epoch[idom] &&
          (block->preds.count == 1 ? block->preds.items[0] == idom
                                   : ssa_quiet_since_idom(s, order[i], work, seen, 2 * i + 1))) {
        epoch = end_epoch[idom];
        dominated = true;
        live_count = saved_n[idom];
        memcpy(live, &saved[saved_at[idom]], live_count * sizeof(*live));
        if (saved_st && saved_st_n[idom]) {
          store_count = saved_st_n[idom];
          memcpy(stores, &saved_st[saved_st_at[idom]], store_count * sizeof(*stores));
        }
      } else {
        epoch = ++top;
        dominated = false;
        /* Join with writes between idom and block: carry any idom loads and
           idom stores proven disjoint from every intervening store (when no
           non-store write intervenes). */
        if (end_epoch && idom < s->block_count && idom != order[i] &&
            (saved_n[idom] || (saved_st && saved_st_n[idom])) &&
            block->preds.count > 1 && block->preds.count <= 64) {
          const TrackedLoad *dloads = saved_n[idom] ? &saved[saved_at[idom]] : NULL;
          uint32_t dn = saved_n[idom];
          uint32_t mask = dn ? (dn >= 32 ? UINT32_MAX : ((UINT32_C(1) << dn) - 1)) : 0;
          const TrackedStore *dstores = (saved_st && saved_st_n[idom]) ? &saved_st[saved_st_at[idom]] : NULL;
          uint32_t dsn = dstores ? saved_st_n[idom] : 0;
          uint32_t smask = dsn ? (dsn >= 32 ? UINT32_MAX : ((UINT32_C(1) << dsn) - 1)) : 0;
          uint32_t wtop = 0, visits = 0, stamp = 2 * i + 2;
          for (uint32_t p = 0; p < block->preds.count; ++p) work[wtop++] = block->preds.items[p];
          bool looped = false;
          while (wtop && (mask || smask)) {
            uint32_t at = work[--wtop];
            if (at == idom) continue;
            if (at == order[i]) {
              if (looped) continue;
              looped = true;
              SSA_FOR_VAL(s, block, vid) {
                if (!mask && !smask) break;
                const SsaValue *u = &s->values[vid];
                if (u->dead || !ssa_value_writes(u)) continue;
                if (u->op != SO_STORE) { mask = 0; smask = 0; break; }
                SsaPlace sp = ssa_place(s, u);
                uint64_t sb = ((uint64_t)ssa_aux2(s, u) & 0xff) / 8;
                for (uint32_t r = 0; r < dn; ++r) {
                  if (!(mask >> r & 1)) continue;
                  const SsaValue *ld = &s->values[dloads[r].id];
                  if (ld->dead || ld->op != SO_LOAD ||
                      !ssa_places_disjoint(s, sp, sb, u->tbaa, dloads[r].place, dloads[r].bytes, ld->tbaa))
                    mask &= ~(UINT32_C(1) << r);
                }
                for (uint32_t r = 0; r < dsn; ++r) {
                  if (!(smask >> r & 1)) continue;
                  const SsaValue *st = &s->values[dstores[r].id];
                  if (st->dead || st->op != SO_STORE ||
                      !ssa_places_disjoint(s, sp, sb, u->tbaa, dstores[r].place, dstores[r].bytes, st->tbaa))
                    smask &= ~(UINT32_C(1) << r);
                }
              }
              continue;
            }
            if (at >= s->block_count || ++visits > 32) { mask = 0; smask = 0; break; }
            if (seen[at] == stamp) continue;
            seen[at] = stamp;
            SsaBlock *xb = &s->blocks[at];
            if (!xb->preds.count || wtop + xb->preds.count > 64) { mask = 0; smask = 0; break; }
            SSA_FOR_VAL(s, xb, vid) {
              if (!mask && !smask) break;
              const SsaValue *u = &s->values[vid];
              if (u->dead || !ssa_value_writes(u)) continue;
              if (u->op != SO_STORE) { mask = 0; smask = 0; break; }
              SsaPlace sp = ssa_place(s, u);
              uint64_t sb = ((uint64_t)ssa_aux2(s, u) & 0xff) / 8;
              for (uint32_t r = 0; r < dn; ++r) {
                if (!(mask >> r & 1)) continue;
                const SsaValue *ld = &s->values[dloads[r].id];
                if (ld->dead || ld->op != SO_LOAD ||
                    !ssa_places_disjoint(s, sp, sb, u->tbaa, dloads[r].place, dloads[r].bytes, ld->tbaa))
                  mask &= ~(UINT32_C(1) << r);
              }
              for (uint32_t r = 0; r < dsn; ++r) {
                if (!(smask >> r & 1)) continue;
                const SsaValue *st = &s->values[dstores[r].id];
                if (st->dead || st->op != SO_STORE ||
                    !ssa_places_disjoint(s, sp, sb, u->tbaa, dstores[r].place, dstores[r].bytes, st->tbaa))
                  smask &= ~(UINT32_C(1) << r);
              }
            }
            if (!mask && !smask) break;
            for (uint32_t p = 0; p < xb->preds.count; ++p) work[wtop++] = xb->preds.items[p];
          }
          for (uint32_t r = 0; r < dn && live_count < LIVE_LOADS; ++r) {
            if (!(mask >> r & 1)) continue;
            const SsaValue *ld = &s->values[dloads[r].id];
            if (ld->dead || ld->op != SO_LOAD) continue;
            uint64_t lk = dloads[r].key;
            uint32_t lh32 = (uint32_t)(lk ^ (lk >> 32));
            uint32_t slot = (uint32_t)lk & (capacity - 1);
            while (table[slot].epoch == epoch) slot = (slot + 1) & (capacity - 1);
            table[slot] = (LoadEntry){epoch, lh32, dloads[r].id, ld->block};
            live[live_count++] = dloads[r];
          }
          for (uint32_t r = 0; r < dsn && store_count < STORE_RUN; ++r) {
            if (!(smask >> r & 1)) continue;
            const SsaValue *st = &s->values[dstores[r].id];
            if (st->dead || st->op != SO_STORE) continue;
            stores[store_count++] = dstores[r];
          }
        }
      }
    }
    SSA_FOR_VAL_SAFE(s, block, vid, nxt) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      if (v->op == SO_LOAD) {
        bool replaced = false;
        SsaPlace load_place = {0};
        bool have_place = false;
        if (store_count) {
          load_place = ssa_place(s, v);
          have_place = true;
          for (uint32_t r = store_count; r-- > 0 && !replaced;) {
            SsaValue *store = &s->values[stores[r].id];
            int32_t value = ssa_resolve(s, store->c);
            /* A 32-bit word of a float store is its bits; a struct copy reads
               float fields this way. */
            if (value >= 0 && s->values[value].cls == SC_F32 && v->cls == SC_INT && !s->ctx->rv32 && !s->ctx->t32 &&
                ssa_aux2(s, store) == SSA_MEM(32, 0, 1) && ssa_aux2(s, v) == SSA_MEM(32, 0, 0) &&
                ssa_same_place(s, stores[r].place, load_place)) {
              v->op = SO_BITS; v->a = value; v->b = v->c = -1; ssa_set_aux(s, v, 0); ssa_set_aux2(s, v, 0); v->scale = 1; v->effect = false;
              ++forwarded;
              replaced = true;
              continue;
            }
            /* Forward matching 64-bit stores, and narrow unsigned stores whose
               stored value is already proven to fit in the load's bit width. */
            unsigned lbits = (unsigned)(ssa_aux2(s, v) & 0xff);
            bool int_ok = v->cls == SC_INT && !(ssa_aux2(s, v) & 512) &&
                          ((ssa_aux2(s, store) ^ ssa_aux2(s, v)) & ~(int64_t)256) == 0 &&
                          (lbits == 64 || (!(ssa_aux2(s, v) & 256) && (lbits == 8 || lbits == 16 || lbits == 32) &&
                                           ssa_fits_unsigned_bits(s, value, lbits, order[i])));
            bool f64_ok = v->cls == SC_F64 && ssa_aux2(s, v) == SSA_MEM(64, 0, 1) && ssa_aux2(s, store) == ssa_aux2(s, v);
            if (value >= 0 && s->values[value].cls == v->cls && (int_ok || f64_ok) &&
                ssa_same_place(s, stores[r].place, load_place)) {
              ssa_replace(s, id, value);
              v->dead = true;
              ssa_block_unlink(s, order[i], id);
              ++forwarded;
              replaced = true;
            }
          }
        }
        if (replaced) continue;
        uint64_t key = ssa_key(s, v);
        uint32_t h32 = (uint32_t)(key ^ (key >> 32));
        uint32_t slot = (uint32_t)key & (capacity - 1);
        while (table[slot].epoch == epoch &&
               (table[slot].hash != h32 || !ssa_same(s, &s->values[table[slot].value], v)))
          slot = (slot + 1) & (capacity - 1);
        if (table[slot].epoch == epoch &&
            (!dominated || ssa_dominates(s, table[slot].block, order[i]))) {
          ssa_replace(s, id, table[slot].value);
          v->dead = true;
          ssa_block_unlink(s, order[i], id);
          ++reused;
          continue;
        }
        table[slot] = (LoadEntry){epoch, h32, (int32_t)id, order[i]};
        if (live_count < LIVE_LOADS) {
          if (!have_place) load_place = ssa_place(s, v);
          live[live_count++] = (TrackedLoad){(int32_t)id, load_place, ((uint64_t)ssa_aux2(s, v) & 0xff) / 8, key};
        }
      } else if (v->effect && ssa_value_writes(v)) {
        epoch = ++top;
        dominated = false;
        if (v->op != SO_STORE) store_count = live_count = 0;
        else {
          /* Carry the loads this store cannot overwrite into its epoch. */
          SsaPlace place = ssa_place(s, v);
          uint64_t bytes = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
          uint32_t carried = 0;
          for (uint32_t r = 0; r < live_count; ++r) {
            SsaValue *load = &s->values[live[r].id];
            if (load->dead || load->op != SO_LOAD ||
                !ssa_places_disjoint(s, place, bytes, v->tbaa, live[r].place, live[r].bytes, load->tbaa))
              continue;
            uint64_t lk = live[r].key;
            uint32_t lh32 = (uint32_t)(lk ^ (lk >> 32));
            uint32_t slot = (uint32_t)lk & (capacity - 1);
            while (table[slot].epoch == epoch) slot = (slot + 1) & (capacity - 1);
            table[slot] = (LoadEntry){epoch, lh32, live[r].id, load->block};
            live[carried++] = live[r];
          }
          live_count = carried;
          /* Join the run only when no earlier store in it can overlap. */
          bool disjoint = store_count < STORE_RUN;
          for (uint32_t r = 0; r < store_count && disjoint; ++r)
            disjoint = ssa_places_disjoint(s, place, bytes, v->tbaa, stores[r].place, stores[r].bytes,
                                           s->values[stores[r].id].tbaa);
          if (!disjoint) store_count = 0;
          stores[store_count++] = (TrackedStore){(int32_t)id, place, bytes};
        }
      }
    }
    if (end_epoch) {
      end_epoch[order[i]] = epoch;
      if (live_count && saved_count + live_count <= saved_capacity) {
        saved_at[order[i]] = saved_count;
        saved_n[order[i]] = (uint8_t)live_count;
        memcpy(&saved[saved_count], live, live_count * sizeof(*live));
        saved_count += live_count;
      }
      if (store_count && saved_st && saved_st_count + store_count <= saved_st_capacity) {
        saved_st_at[order[i]] = saved_st_count;
        saved_st_n[order[i]] = (uint8_t)store_count;
        memcpy(&saved_st[saved_st_count], stores, store_count * sizeof(*stores));
        saved_st_count += store_count;
      }
    }
  }
  if (reused && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: %u repeated loads reused within basic blocks\n", s->f->name, reused);
  if (forwarded && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: %u exact store loads forwarded within basic blocks\n", s->f->name, forwarded);
  return reused != 0 || forwarded != 0;
}
/* Common subexpressions: a later value equal to a dominating one reuses it.
   Checks and overflow-checked arithmetic qualify too: once a check passed,
   an identical one cannot fail. */
/* Numbers the dominator tree depth first: block a dominates block b exactly
   when enter[a] <= enter[b] and leave[b] <= leave[a]. Blocks outside `order`
   get an interval that contains nothing. The last three arrays are scratch,
   each with room for every block. */
void ssa_dominator_numbers(Ssa *s, const uint32_t *order, uint32_t n, uint32_t *enter, uint32_t *leave,
                                  uint32_t *child, uint32_t *sibling, uint32_t *stack) {
  /* Unreached blocks get an empty interval that contains nothing. */
  for (uint32_t b = 0; b < s->block_count; ++b) { enter[b] = UINT32_MAX; leave[b] = 0; child[b] = UINT32_MAX; }
  for (uint32_t i = n; i-- > 1;) {
    uint32_t b = order[i], parent = s->blocks[b].idom;
    if (parent >= s->block_count) continue;
    sibling[b] = child[parent]; child[parent] = b;
  }
  uint32_t clock = 0, top = 0;
  stack[top++] = order[0]; enter[order[0]] = clock++;
  while (top) {
    uint32_t b = stack[top - 1], next = child[b];
    if (next != UINT32_MAX) {
      child[b] = sibling[next];
      enter[next] = clock++;
      stack[top++] = next;
    } else {
      leave[b] = clock++;
      --top;
    }
  }
}
/* Canonicalize commutative integer operations, swapped comparisons/checks,
   and scale-1 LEAs so equivalent expressions hash and compare identically. */
static inline void ssa_gvn_canon(const SsaValue *v, int32_t *a_out, int32_t *b_out, uint8_t *cond_out) {
  int32_t a = v->a, b = v->b;
  uint8_t cond = v->cond;
  if (v->op == SO_CMP || v->op == SO_CHECK) {
    if (a > b) { int32_t t = a; a = b; b = t; cond = (uint8_t)ssa_swap((Cond)cond); }
  } else if (v->cls == SC_INT && ssa_op_is_commutative(v->op)) {
    if (a > b) { int32_t t = a; a = b; b = t; }
  } else if (v->op == SO_LEA && v->scale == 1 && b >= 0 && a > b) {
    int32_t t = a; a = b; b = t;
  }
  *a_out = a; *b_out = b; *cond_out = cond;
}
static uint64_t ssa_cse_key(const Ssa *s, const SsaValue *v) {
  if (v->op == SO_PHI) {
    uint32_t cnt = ssa_val_count(s, v);
    const uint32_t *list = s->lists + ssa_val_list(s, v);
    uint64_t h = (SO_PHI * UINT64_C(0x100000001b3) ^ v->cls ^ ((uint64_t)v->block << 16)) * UINT64_C(0x100000001b3);
    h = (h ^ cnt) * UINT64_C(0x100000001b3);
    for (uint32_t j = 0; j < cnt; ++j)
      h = (h ^ list[j]) * UINT64_C(0x100000001b3);
    return h;
  }
  uint8_t op = v->op, cond;
  int32_t a, b;
  ssa_gvn_canon(v, &a, &b, &cond);
  int64_t aux2 = ssa_aux2(s, v);
  if (op == SO_ADDO) { op = SO_ADD; aux2 = 0; }
  else if (op == SO_SUBO) { op = SO_SUB; aux2 = 0; }
  else if (op == SO_MULO) { op = SO_MUL; aux2 = 0; }
  uint64_t h = op * UINT64_C(0x100000001b3) ^ v->cls;
  h = (h ^ (uint64_t)(uint32_t)a) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)(uint32_t)b) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)(uint32_t)v->c) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)ssa_aux(s, v)) * UINT64_C(0x100000001b3);
  h = (h ^ (uint64_t)aux2 ^ (uint64_t)cond << 40 ^ (uint64_t)v->scale << 48) * UINT64_C(0x100000001b3);
  return h;
}
static bool ssa_gvn_match(const Ssa *s, const SsaValue *other, const SsaValue *v) {
  uint8_t vop = v->op;
  if (vop == SO_PHI) {
    if (other->op != SO_PHI || other->block != v->block || other->cls != v->cls) return false;
    uint32_t cnt = ssa_val_count(s, v);
    if (ssa_val_count(s, other) != cnt) return false;
    const uint32_t *lx = s->lists + ssa_val_list(s, other);
    const uint32_t *ly = s->lists + ssa_val_list(s, v);
    return !cnt || memcmp(lx, ly, cnt * sizeof(uint32_t)) == 0;
  }
  int32_t oa, ob, va, vb;
  uint8_t ocond, vcond;
  ssa_gvn_canon(other, &oa, &ob, &ocond);
  ssa_gvn_canon(v, &va, &vb, &vcond);
  if (other->op == vop) {
    return other->cls == v->cls && oa == va && ob == vb && other->c == v->c &&
           ssa_aux(s, other) == ssa_aux(s, v) && ssa_aux2(s, other) == ssa_aux2(s, v) &&
           ocond == vcond && other->scale == v->scale;
  }
  /* Unchecked arithmetic can reuse a dominating checked version of the
     same operation (never the reverse). */
  return ((vop == SO_ADD && other->op == SO_ADDO) ||
          (vop == SO_SUB && other->op == SO_SUBO) ||
          (vop == SO_MUL && other->op == SO_MULO)) &&
         other->cls == v->cls && oa == va && ob == vb;
}
/* Dominator-tree scoped Global Value Numbering (GVN): walks the dominator
   tree in DFS preorder with a LIFO-scoped chained hash table so every lookup
   is guaranteed to dominate the current block in O(1) without sibling hash
   pollution. Canonicalizes commutative integer ops, swapped comparisons and
   checks, scale-1 LEAs, and identical same-block phis. */
bool ssa_cse(Ssa *s, const uint32_t *order, uint32_t n) {
  if (!n) return false;
  if (!s->dom_valid) ssa_dominators(s, order, n);
  typedef struct { uint32_t hash; uint32_t id; uint32_t bucket; uint32_t prev; } GvnEntry;
  typedef struct { uint32_t block; uint32_t next_child; uint32_t mark; } GvnFrame;
  uint32_t live_values = 0;
  for (uint32_t i = 0; i < n; ++i) live_values += s->blocks[order[i]].val_count;
  uint32_t capacity = 64;
  while (capacity < 2 * live_values) capacity *= 2;
  SsaMark gvn_mark = ssa_mark(s);
  uint32_t *buckets = ssa_temp_zero(s, (size_t)capacity * sizeof(uint32_t));
  GvnEntry *entries = ssa_temp(s, ((size_t)live_values + 1) * sizeof(*entries));
  uint32_t *child = ssa_temp(s, (size_t)s->block_count * sizeof(uint32_t));
  uint32_t *sibling = ssa_temp(s, (size_t)s->block_count * sizeof(uint32_t));
  GvnFrame *stack = ssa_temp(s, ((size_t)n + 1) * sizeof(*stack));
  if (!buckets || !entries || !child || !sibling || !stack) {
    ssa_rewind(s, gvn_mark);
    ssa_out_of_memory(s);
    return false;
  }
  for (uint32_t b = 0; b < s->block_count; ++b) child[b] = UINT32_MAX;
  for (uint32_t i = n; i-- > 1;) {
    uint32_t b = order[i], parent = s->blocks[b].idom;
    if (parent >= s->block_count) continue;
    sibling[b] = child[parent];
    child[parent] = b;
  }
  uint32_t mask = capacity - 1, entry_count = 0, top = 0;
  bool changed = false;
  SsaValue *values = s->values;
  uint32_t *lists = s->lists;
  /* Push root block onto DFS stack. */
  uint32_t root = order[0];
  stack[top++] = (GvnFrame){root, child[root], 0};
  bool entering = true;
  while (top) {
    GvnFrame *fr = &stack[top - 1];
    if (entering) {
      uint32_t b = fr->block;
      SsaBlock *block = &s->blocks[b];
      SSA_FOR_VAL_SAFE(s, block, vid, nxt) {
        uint32_t id = (uint32_t)vid;
        SsaValue *v = &values[id];
        if (s->has_copies) {
          uint8_t kind = ssa_op_info[v->op].arg_kind;
          if (kind == SSA_OP_ARG_LIST) {
            uint32_t *list = lists + ssa_val_list(s, v);
            for (uint32_t o = 0; o < ssa_val_count(s, v); ++o) list[o] = (uint32_t)ssa_resolve_fast(values, (int32_t)list[o]);
          } else if (kind == SSA_OP_ARG_CALL) {
            uint32_t *list = lists + ssa_val_list(s, v);
            for (uint32_t o = 0; o < ssa_val_count(s, v); ++o) list[3 * o] = (uint32_t)ssa_resolve_fast(values, (int32_t)list[3 * o]);
          } else if (kind == SSA_OP_ARG_ABC) {
            v->a = ssa_resolve_fast(values, v->a);
            v->b = ssa_resolve_fast(values, v->b);
            v->c = ssa_resolve_fast(values, v->c);
          }
        }
        uint8_t vop = v->op;
        bool candidate = ssa_pure(s, v) || ssa_op_cse_effect(vop) ||
                         (vop == SO_PHI && ssa_val_count(s, v) > 0 && ssa_val_count(s, v) <= 64);
        if (!candidate) continue;
        uint64_t key = ssa_cse_key(s, v);
        uint32_t h32 = (uint32_t)(key ^ (key >> 32));
        uint32_t bkt = (uint32_t)key & mask;
        int32_t found = -1;
        for (uint32_t eidx = buckets[bkt]; eidx; eidx = entries[eidx - 1].prev) {
          const GvnEntry *ent = &entries[eidx - 1];
          if (ent->hash == h32 && ssa_gvn_match(s, &values[ent->id], v)) {
            found = (int32_t)ent->id;
            break;
          }
        }
        if (found >= 0) {
          if (vop == SO_CHECK) v->dead = true;
          else { ssa_replace(s, id, found); v->dead = true; }
          ssa_block_unlink(s, b, id);
          changed = true;
          continue;
        }
        uint32_t e = entry_count++;
        entries[e] = (GvnEntry){h32, id, bkt, buckets[bkt]};
        buckets[bkt] = e + 1;
      }
      entering = false;
    }
    if (fr->next_child != UINT32_MAX) {
      uint32_t next = fr->next_child;
      fr->next_child = sibling[next];
      stack[top++] = (GvnFrame){next, child[next], entry_count};
      entering = true;
    } else {
      uint32_t mark = fr->mark;
      while (entry_count > mark) {
        --entry_count;
        buckets[entries[entry_count].bucket] = entries[entry_count].prev;
      }
      --top;
    }
  }
  ssa_rewind(s, gvn_mark);
  return changed;
}

/* ---- Sparse Conditional Constant Propagation (Wegman-Zadeck) ----
 * Lattice: 0 = TOP (unreachable/unevaluated), 1 = CONST(cval), 2 = OVERDEF.
 * Propagates conditional constants simultaneously across executable CFG edges
 * and SSA def-use edges, folding constant phis, checks, and branches across
 * loops and conditional diamonds before the main optimization rounds. */
enum { SCCP_TOP = 0, SCCP_CONST = 1, SCCP_OVERDEF = 2 };

typedef struct {
  Ssa *s;
  uint32_t vc;
  uint8_t *lat;
  uint64_t *cval;
  uint8_t *block_exec;
  uint32_t *pred_base;
  uint8_t *edge_exec;
  uint32_t *cfg_work;
  uint32_t cfg_head, cfg_tail;
  uint32_t *ssa_work;
  uint32_t ssa_head, ssa_tail;
  uint8_t *in_ssa_work;
} Sccp;

static inline void sccp_push_ssa(Sccp *st, uint32_t id) {
  if (!st->in_ssa_work[id]) {
    st->in_ssa_work[id] = 1;
    st->ssa_work[st->ssa_tail++] = id;
  }
}
static inline void sccp_set(Sccp *st, uint32_t id, uint8_t nl, uint64_t nv) {
  uint8_t ol = st->lat[id];
  if (ol == SCCP_OVERDEF || nl == SCCP_TOP) return;
  if (ol == SCCP_CONST) {
    if (nl == SCCP_CONST && st->cval[id] == nv) return;
    st->lat[id] = SCCP_OVERDEF;
    sccp_push_ssa(st, id);
    return;
  }
  st->lat[id] = nl;
  st->cval[id] = nv;
  sccp_push_ssa(st, id);
}
static void sccp_eval_phi(Sccp *st, uint32_t b, uint32_t id) {
  Ssa *s = st->s;
  const SsaValue *v = &s->values[id];
  if (v->dead || v->cls != SC_INT) { sccp_set(st, id, SCCP_OVERDEF, 0); return; }
  const SsaBlock *blk = &s->blocks[b];
  uint32_t cnt = ssa_val_count(s, v);
  if (cnt != blk->preds.count) { sccp_set(st, id, SCCP_OVERDEF, 0); return; }
  const uint32_t *list = s->lists + ssa_val_list(s, v);
  uint32_t pb = st->pred_base[b];
  uint8_t acc = SCCP_TOP;
  uint64_t av = 0;
  for (uint32_t p = 0; p < cnt; ++p) {
    if (!st->edge_exec[pb + p]) continue;
    int32_t op = (int32_t)list[p];
    if (op == (int32_t)id) continue;
    if (op < 0 || (uint32_t)op >= st->vc) { acc = SCCP_OVERDEF; break; }
    uint8_t ol = st->lat[op];
    if (ol == SCCP_TOP) continue;
    if (ol == SCCP_OVERDEF) { acc = SCCP_OVERDEF; break; }
    if (acc == SCCP_TOP) { acc = SCCP_CONST; av = st->cval[op]; }
    else if (av != st->cval[op]) { acc = SCCP_OVERDEF; break; }
  }
  if (acc != SCCP_TOP) sccp_set(st, id, acc, av);
}
static void sccp_eval_val(Sccp *st, uint32_t b, uint32_t id) {
  Ssa *s = st->s;
  const SsaValue *v = &s->values[id];
  if (v->dead) return;
  if (v->op == SO_PHI) { sccp_eval_phi(st, b, id); return; }
  if (v->cls != SC_INT) { sccp_set(st, id, SCCP_OVERDEF, 0); return; }
  if (v->op == SO_CONST) { sccp_set(st, id, SCCP_CONST, (uint64_t)ssa_aux(s, v)); return; }
  if (v->op == SO_COPY) {
    if (v->a >= 0 && (uint32_t)v->a < st->vc) {
      if (st->lat[v->a] != SCCP_TOP) sccp_set(st, id, st->lat[v->a], st->cval[v->a]);
    } else sccp_set(st, id, SCCP_OVERDEF, 0);
    return;
  }
  if (v->op == SO_SELECT) {
    int32_t a = v->a, b_id = v->b, c_id = v->c;
    if (a < 0 || b_id < 0 || c_id < 0 || (uint32_t)a >= st->vc || (uint32_t)b_id >= st->vc || (uint32_t)c_id >= st->vc) {
      sccp_set(st, id, SCCP_OVERDEF, 0); return;
    }
    if (b_id == c_id) {
      if (st->lat[b_id] != SCCP_TOP) sccp_set(st, id, st->lat[b_id], st->cval[b_id]);
      return;
    }
    uint8_t la = st->lat[a];
    if (la == SCCP_CONST) {
      int32_t pick = st->cval[a] ? b_id : c_id;
      if (st->lat[pick] != SCCP_TOP) sccp_set(st, id, st->lat[pick], st->cval[pick]);
      return;
    }
    if (la == SCCP_OVERDEF) {
      uint8_t lb = st->lat[b_id], lc = st->lat[c_id];
      if (lb == SCCP_CONST && lc == SCCP_CONST && st->cval[b_id] == st->cval[c_id])
        sccp_set(st, id, SCCP_CONST, st->cval[b_id]);
      else if (lb == SCCP_OVERDEF || lc == SCCP_OVERDEF || (lb == SCCP_CONST && lc == SCCP_CONST))
        sccp_set(st, id, SCCP_OVERDEF, 0);
    }
    return;
  }
  /* Unary integer ops */
  if (v->op == SO_NEG || v->op == SO_NOT || v->op == SO_BSWAP || v->op == SO_EXT) {
    if (v->a < 0 || (uint32_t)v->a >= st->vc) { sccp_set(st, id, SCCP_OVERDEF, 0); return; }
    uint8_t la = st->lat[v->a];
    if (la == SCCP_TOP) return;
    if (la == SCCP_OVERDEF) { sccp_set(st, id, SCCP_OVERDEF, 0); return; }
    uint64_t x = st->cval[v->a], r = 0;
    if (v->op == SO_NEG) r = 0 - x;
    else if (v->op == SO_NOT) r = ~x;
    else if (v->op == SO_BSWAP) r = ssa_aux(s, v) == 64 ? __builtin_bswap64(x) : (uint64_t)__builtin_bswap32((uint32_t)x);
    else r = ssa_extend(x, (unsigned)ssa_aux(s, v), ssa_aux2(s, v) != 0);
    sccp_set(st, id, SCCP_CONST, r);
    return;
  }
  /* Binary integer ops */
  switch (v->op) {
  case SO_ADD: case SO_SUB: case SO_MUL: case SO_AND: case SO_OR: case SO_XOR:
  case SO_SHL: case SO_SHR: case SO_SAR: case SO_CMP:
  case SO_ADDO: case SO_SUBO: case SO_MULO: case SO_DIV: case SO_REM: {
    if (v->a < 0 || v->b < 0 || (uint32_t)v->a >= st->vc || (uint32_t)v->b >= st->vc) {
      sccp_set(st, id, SCCP_OVERDEF, 0); return;
    }
    uint8_t la = st->lat[v->a], lb = st->lat[v->b];
    /* Absorbing / identity laws for pure ops */
    if (v->op == SO_AND && ((la == SCCP_CONST && st->cval[v->a] == 0) || (lb == SCCP_CONST && st->cval[v->b] == 0))) {
      sccp_set(st, id, SCCP_CONST, 0); return;
    }
    if (v->op == SO_MUL && ((la == SCCP_CONST && st->cval[v->a] == 0) || (lb == SCCP_CONST && st->cval[v->b] == 0))) {
      sccp_set(st, id, SCCP_CONST, 0); return;
    }
    if (v->op == SO_OR && ((la == SCCP_CONST && st->cval[v->a] == UINT64_MAX) || (lb == SCCP_CONST && st->cval[v->b] == UINT64_MAX))) {
      sccp_set(st, id, SCCP_CONST, UINT64_MAX); return;
    }
    if (v->a == v->b && (v->op == SO_SUB || v->op == SO_XOR)) {
      sccp_set(st, id, SCCP_CONST, 0); return;
    }
    if (v->a == v->b && v->op == SO_CMP) {
      sccp_set(st, id, SCCP_CONST, ssa_condition_holds((Cond)v->cond, 0, 0)); return;
    }
    if (la == SCCP_OVERDEF || lb == SCCP_OVERDEF) { sccp_set(st, id, SCCP_OVERDEF, 0); return; }
    if (la == SCCP_TOP || lb == SCCP_TOP) return;
    uint64_t x = st->cval[v->a], y = st->cval[v->b], r = 0;
    bool ok = true;
    switch (v->op) {
    case SO_ADD: r = x + y; break;
    case SO_SUB: r = x - y; break;
    case SO_MUL: r = x * y; break;
    case SO_AND: r = x & y; break;
    case SO_OR: r = x | y; break;
    case SO_XOR: r = x ^ y; break;
    case SO_SHL: if (y < 64) r = x << y; else ok = false; break;
    case SO_SHR: if (y < 64) r = x >> y; else ok = false; break;
    case SO_SAR: if (y < 64) r = (uint64_t)((int64_t)x >> y); else ok = false; break;
    case SO_CMP: r = ssa_condition_holds((Cond)v->cond, x, y); break;
    case SO_ADDO: {
      if (ssa_aux2(s, v)) {
        int64_t sr;
        if (!__builtin_add_overflow((int64_t)x, (int64_t)y, &sr)) r = (uint64_t)sr;
        else ok = false;
      } else {
        if (!__builtin_add_overflow(x, y, &r)) {} else ok = false;
      }
      break;
    }
    case SO_SUBO: {
      if (ssa_aux2(s, v)) {
        int64_t sr;
        if (!__builtin_sub_overflow((int64_t)x, (int64_t)y, &sr)) r = (uint64_t)sr;
        else ok = false;
      } else {
        if (!__builtin_sub_overflow(x, y, &r)) {} else ok = false;
      }
      break;
    }
    case SO_MULO: {
      if (ssa_aux2(s, v)) {
        int64_t sr;
        if (!__builtin_mul_overflow((int64_t)x, (int64_t)y, &sr)) r = (uint64_t)sr;
        else ok = false;
      } else {
        if (!__builtin_mul_overflow(x, y, &r)) {} else ok = false;
      }
      break;
    }
    case SO_DIV:
      if (!y || (ssa_aux2(s, v) && (int64_t)x == INT64_MIN && (int64_t)y == -1)) ok = false;
      else r = ssa_aux2(s, v) ? (uint64_t)((int64_t)x / (int64_t)y) : x / y;
      break;
    case SO_REM:
      if (!y || (ssa_aux2(s, v) && (int64_t)x == INT64_MIN && (int64_t)y == -1)) ok = false;
      else r = ssa_aux2(s, v) ? (uint64_t)((int64_t)x % (int64_t)y) : x % y;
      break;
    default: ok = false; break;
    }
    sccp_set(st, id, ok ? SCCP_CONST : SCCP_OVERDEF, r);
    return;
  }
  default:
    sccp_set(st, id, SCCP_OVERDEF, 0);
    return;
  }
}
static void sccp_mark_edge(Sccp *st, uint32_t from, uint32_t to) {
  Ssa *s = st->s;
  if (to >= s->block_count) return;
  SsaBlock *tb = &s->blocks[to];
  if (!tb->reachable) return;
  uint32_t pb = st->pred_base[to];
  bool newly_exec = false;
  for (uint32_t p = 0; p < tb->preds.count; ++p) {
    if (tb->preds.items[p] == from && !st->edge_exec[pb + p]) {
      st->edge_exec[pb + p] = 1;
      newly_exec = true;
    }
  }
  if (!st->block_exec[to]) {
    st->block_exec[to] = 1;
    st->cfg_work[st->cfg_tail++] = to;
  } else if (newly_exec) {
    SSA_FOR_VAL(s, tb, vid) {
      if (s->values[vid].op != SO_PHI) break;
      sccp_eval_phi(st, to, (uint32_t)vid);
    }
  }
}
static void sccp_visit_term(Sccp *st, uint32_t b) {
  Ssa *s = st->s;
  SsaBlock *blk = &s->blocks[b];
  if (blk->kind == SB_PLAIN) {
    sccp_mark_edge(st, b, blk->succ[0]);
  } else if (blk->kind == SB_IF) {
    int32_t ctrl = blk->control;
    if (ctrl >= 0 && (uint32_t)ctrl < st->vc) {
      uint8_t lc = st->lat[ctrl];
      if (lc == SCCP_CONST) {
        sccp_mark_edge(st, b, blk->succ[st->cval[ctrl] ? 0 : 1]);
        return;
      }
      if (lc == SCCP_TOP) return;
    }
    sccp_mark_edge(st, b, blk->succ[0]);
    sccp_mark_edge(st, b, blk->succ[1]);
  } else if (blk->kind == SB_SWITCH) {
    int32_t ctrl = blk->control;
    uint64_t min_bits = 0;
    if (ctrl >= 0 && (uint32_t)ctrl < st->vc) {
      uint8_t lc = st->lat[ctrl];
      if (lc == SCCP_TOP) return;
      if (lc == SCCP_CONST && blk->control2 >= 0 && ssa_is_const(s, blk->control2, &min_bits)) {
        uint64_t slot = st->cval[ctrl] - min_bits;
        uint32_t entries = s->lists[blk->table + 1];
        uint32_t target = slot < entries ? s->lists[blk->table + 3 + slot] : s->lists[blk->table + 2];
        sccp_mark_edge(st, b, target);
        return;
      }
    }
    uint32_t ns = ssa_successors(s, blk);
    for (uint32_t k = 0; k < ns; ++k) sccp_mark_edge(st, b, ssa_successor(s, blk, k));
  }
}
bool ssa_sccp(Ssa *s, const uint32_t *order, uint32_t n) {
  if (n <= 1 || !s->value_count) return false;
  SsaMark mark = ssa_mark(s);
  uint32_t vc = s->value_count, bc = s->block_count;
  uint32_t total_preds = 0;
  for (uint32_t i = 0; i < n; ++i) total_preds += s->blocks[order[i]].preds.count;
  uint32_t *pred_base = ssa_temp_zero(s, (size_t)bc * sizeof(uint32_t));
  uint8_t *edge_exec = ssa_temp_zero(s, (size_t)(total_preds ? total_preds : 1));
  uint8_t *block_exec = ssa_temp_zero(s, (size_t)bc);
  uint8_t *lat = ssa_temp_zero(s, (size_t)vc);
  uint64_t *cval = ssa_temp(s, (size_t)vc * sizeof(uint64_t));
  uint32_t *cfg_work = ssa_temp(s, ((size_t)n + 1) * sizeof(uint32_t));
  uint32_t *ssa_work = ssa_temp(s, ((size_t)vc * 2 + 2) * sizeof(uint32_t));
  uint8_t *in_ssa_work = ssa_temp_zero(s, (size_t)vc);
  uint32_t *use_off = ssa_temp_zero(s, ((size_t)vc + 1) * sizeof(uint32_t));
  if (!pred_base || !edge_exec || !block_exec || !lat || !cval || !cfg_work || !ssa_work || !in_ssa_work || !use_off) {
    ssa_rewind(s, mark);
    return false;
  }
  /* Build predecessor offsets and sparse def-use graph in two linear passes. */
  uint32_t pcur = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *blk = &s->blocks[b];
    pred_base[b] = pcur;
    pcur += blk->preds.count;
    SSA_FOR_VAL(s, blk, vid) {
      SsaValue *v = &s->values[vid];
      v->block = b;
      if (v->dead) continue;
      if (v->op == SO_PHI) {
        const uint32_t *list = s->lists + ssa_val_list(s, v);
        for (uint32_t p = 0; p < ssa_val_count(s, v); ++p)
          if (list[p] < vc && list[p] != (uint32_t)vid) ++use_off[list[p] + 1];
      } else if (v->cls == SC_INT && ssa_op_info[v->op].arg_kind == SSA_OP_ARG_ABC) {
        if (v->a >= 0 && (uint32_t)v->a < vc) ++use_off[v->a + 1];
        if (v->b >= 0 && (uint32_t)v->b < vc) ++use_off[v->b + 1];
        if (v->c >= 0 && (uint32_t)v->c < vc) ++use_off[v->c + 1];
      }
    }
    if ((blk->kind == SB_IF || blk->kind == SB_SWITCH) && blk->control >= 0 && (uint32_t)blk->control < vc)
      ++use_off[blk->control + 1];
  }
  for (uint32_t v = 0; v < vc; ++v) use_off[v + 1] += use_off[v];
  uint32_t total_uses = use_off[vc];
  uint32_t *uses = ssa_temp(s, ((size_t)total_uses + 1) * sizeof(uint32_t));
  uint32_t *use_cur = ssa_temp(s, ((size_t)vc + 1) * sizeof(uint32_t));
  if (!uses || !use_cur) { ssa_rewind(s, mark); return false; }
  memcpy(use_cur, use_off, ((size_t)vc + 1) * sizeof(uint32_t));
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *blk = &s->blocks[b];
    SSA_FOR_VAL(s, blk, vid) {
      SsaValue *v = &s->values[vid];
      v->block = b;
      if (v->dead) continue;
      if (v->op == SO_PHI) {
        const uint32_t *list = s->lists + ssa_val_list(s, v);
        for (uint32_t p = 0; p < ssa_val_count(s, v); ++p)
          if (list[p] < vc && list[p] != (uint32_t)vid) uses[use_cur[list[p]]++] = (uint32_t)vid;
      } else if (v->cls == SC_INT && ssa_op_info[v->op].arg_kind == SSA_OP_ARG_ABC) {
        if (v->a >= 0 && (uint32_t)v->a < vc) uses[use_cur[v->a]++] = (uint32_t)vid;
        if (v->b >= 0 && (uint32_t)v->b < vc) uses[use_cur[v->b]++] = (uint32_t)vid;
        if (v->c >= 0 && (uint32_t)v->c < vc) uses[use_cur[v->c]++] = (uint32_t)vid;
      }
    }
    if ((blk->kind == SB_IF || blk->kind == SB_SWITCH) && blk->control >= 0 && (uint32_t)blk->control < vc)
      uses[use_cur[blk->control]++] = vc + b;
  }
  Sccp st = {
    .s = s, .vc = vc, .lat = lat, .cval = cval,
    .block_exec = block_exec, .pred_base = pred_base, .edge_exec = edge_exec,
    .cfg_work = cfg_work, .cfg_head = 0, .cfg_tail = 0,
    .ssa_work = ssa_work, .ssa_head = 0, .ssa_tail = 0, .in_ssa_work = in_ssa_work
  };
  block_exec[order[0]] = 1;
  cfg_work[st.cfg_tail++] = order[0];
  while (st.cfg_head < st.cfg_tail || st.ssa_head < st.ssa_tail) {
    while (st.cfg_head < st.cfg_tail) {
      uint32_t b = cfg_work[st.cfg_head++];
      SsaBlock *blk = &s->blocks[b];
      SSA_FOR_VAL(s, blk, vid) sccp_eval_val(&st, b, (uint32_t)vid);
      sccp_visit_term(&st, b);
    }
    while (st.ssa_head < st.ssa_tail) {
      uint32_t id = ssa_work[st.ssa_head++];
      in_ssa_work[id] = 0;
      for (uint32_t u = use_off[id], ue = use_off[id + 1]; u < ue; ++u) {
        uint32_t target = uses[u];
        if (target >= vc) {
          uint32_t tb = target - vc;
          if (block_exec[tb]) sccp_visit_term(&st, tb);
        } else {
          uint32_t tb = s->values[target].block;
          if (tb < bc && block_exec[tb]) sccp_eval_val(&st, tb, target);
        }
      }
    }
  }
  /* Materialize folded constants, dead proven checks, and constant branches. */
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    if (!block_exec[b]) continue;
    SsaBlock *blk = &s->blocks[b];
    /* Find insertion point right after all surviving SO_PHIs so any folded
       SO_PHI converted to SO_CONST never sits before a remaining SO_PHI. */
    int32_t first_non_phi = blk->first_val;
    while (first_non_phi >= 0 && s->values[first_non_phi].op == SO_PHI)
      first_non_phi = s->val_links[first_non_phi].next;
    SSA_FOR_VAL_SAFE(s, blk, vid, nxt) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if (v->op == SO_CHECK && v->a >= 0 && v->b >= 0 &&
          (uint32_t)v->a < vc && (uint32_t)v->b < vc &&
          lat[v->a] == SCCP_CONST && lat[v->b] == SCCP_CONST &&
          ssa_condition_holds((Cond)v->cond, cval[v->a], cval[v->b])) {
        v->dead = true;
        ssa_block_unlink(s, b, id);
        changed = true;
        continue;
      }
      if (lat[id] != SCCP_CONST || v->op == SO_CONST) continue;
      bool was_phi = v->op == SO_PHI;
      v->op = SO_CONST;
      v->cls = SC_INT;
      v->a = v->b = v->c = -1;
      v->effect = false;
      ssa_set_val_count(s, v, 0);
      ssa_set_aux(s, v, (int64_t)cval[id]);
      ssa_set_aux2(s, v, 0);
      if (was_phi) {
        ssa_block_unlink(s, b, id);
        if (first_non_phi >= 0) ssa_block_insert_before(s, b, first_non_phi, id);
        else ssa_block_append(s, b, id);
      }
      changed = true;
    }
    if (blk->kind == SB_IF && blk->control >= 0 && (uint32_t)blk->control < vc && lat[blk->control] == SCCP_CONST) {
      uint32_t keep = blk->succ[cval[blk->control] ? 0 : 1];
      uint32_t drop = blk->succ[cval[blk->control] ? 1 : 0];
      blk->kind = SB_PLAIN; blk->succ[0] = keep; blk->succ[1] = UINT32_MAX; blk->control = -1;
      s->cfg_dirty = true;
      if (drop != keep) ssa_drop_pred(s, drop, b);
      else {
        /* Both edges reached keep: remove one duplicate predecessor entry. */
        SsaBlock *tb = &s->blocks[keep];
        for (uint32_t p = tb->preds.count; p-- > 0;) {
          if (tb->preds.items[p] != b) continue;
          ssa_drop_pred_edge(s, keep, p);
          break;
        }
      }
      changed = true;
    } else if (blk->kind == SB_SWITCH && blk->control >= 0 && (uint32_t)blk->control < vc && lat[blk->control] == SCCP_CONST) {
      uint64_t min_bits = 0;
      if (blk->control2 >= 0 && ssa_is_const(s, blk->control2, &min_bits)) {
        uint64_t slot = cval[blk->control] - min_bits;
        uint32_t entries = s->lists[blk->table + 1];
        uint32_t keep = slot < entries ? s->lists[blk->table + 3 + slot] : s->lists[blk->table + 2];
        uint32_t ns = ssa_successors(s, blk);
        for (uint32_t k = 0; k < ns; ++k) {
          uint32_t t = ssa_successor(s, blk, k);
          if (t != keep) ssa_drop_pred(s, t, b);
        }
        blk->kind = SB_PLAIN; blk->succ[0] = keep; blk->succ[1] = UINT32_MAX;
        blk->control = blk->control2 = -1;
        s->cfg_dirty = true;
        changed = true;
      }
    }
  }
  ssa_rewind(s, mark);
  return changed;
}

static bool ssa_verify_fail(const Ssa *s, const char *stage, uint32_t block, int32_t val, const char *msg) {
  fprintf(stderr, "ssa_verify failed [%s] in %s (b%u, v%d): %s\n",
          stage ? stage : "?", s->f && s->f->name ? s->f->name : "?", block, val, msg);
  return false;
}

static bool ssa_verify_use(Ssa *s, const char *stage, uint32_t use_b, uint32_t use_pos, bool is_phi,
                           uint32_t pred_b, int32_t user_id, int32_t op_id,
                           const uint32_t *val_block, const uint32_t *val_pos) {
  if (op_id < 0 || (uint32_t)op_id >= s->value_count)
    return ssa_verify_fail(s, stage, use_b, user_id, "operand out of range");
  const SsaValue *def = &s->values[op_id];
  if (def->dead)
    return ssa_verify_fail(s, stage, use_b, user_id, "operand is marked dead");
  if (!s->has_copies && def->op == SO_COPY)
    return ssa_verify_fail(s, stage, use_b, user_id, "unresolved SO_COPY operand");
  uint32_t def_b = val_block[op_id];
  if (def_b == UINT32_MAX)
    return ssa_verify_fail(s, stage, use_b, user_id, "operand not defined in any reachable block");
  if (s->dom_valid) {
    if (is_phi) {
      if (!ssa_dominates(s, def_b, pred_b))
        return ssa_verify_fail(s, stage, use_b, user_id, "phi operand does not dominate predecessor");
    } else {
      if (!ssa_dominates(s, def_b, use_b))
        return ssa_verify_fail(s, stage, use_b, user_id, "operand does not dominate use block");
      if (def_b == use_b && val_pos[op_id] >= use_pos)
        return ssa_verify_fail(s, stage, use_b, user_id, "operand used before definition in same block");
    }
  }
  return true;
}

/* Verify structural SSA invariants: reachable CFG consistency, phi placement
   and predecessor arity, operand liveness, and (when dom_valid) dominance. */
bool ssa_verify(Ssa *s, const uint32_t *order, uint32_t n, const char *stage) {
  if (!order || n == 0 || n > s->block_count || order[0] != 0)
    return ssa_verify_fail(s, stage, 0, -1, "invalid block order");
  SsaMark mark = ssa_mark(s);
  uint8_t *seen = ssa_temp(s, s->block_count);
  uint32_t *val_block = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t));
  uint32_t *val_pos = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t));
  uint8_t *extra_used = s->extra_count ? ssa_temp_zero(s, s->extra_count) : NULL;
  if (!seen || !val_block || !val_pos || (s->extra_count && !extra_used)) { ssa_rewind(s, mark); return true; }
  memset(seen, 0, s->block_count);
  for (uint32_t i = 0; i < s->value_count; ++i) val_block[i] = UINT32_MAX;

  bool ok = true;
  for (uint32_t i = 0; i < n && ok; ++i) {
    uint32_t b = order[i];
    if (b >= s->block_count) { ok = ssa_verify_fail(s, stage, b, -1, "block id out of range"); break; }
    if (seen[b]) { ok = ssa_verify_fail(s, stage, b, -1, "duplicate block in order"); break; }
    seen[b] = 1;
    const SsaBlock *block = &s->blocks[b];
    if (!block->reachable || block->order != i) {
      ok = ssa_verify_fail(s, stage, b, -1, "block reachable/order mismatch");
      break;
    }
    if (block->val_count == 0) {
      if (block->first_val != -1 || block->last_val != -1) {
        ok = ssa_verify_fail(s, stage, b, -1, "empty block has non-empty first_val/last_val");
        break;
      }
    } else if (block->first_val < 0 || block->last_val < 0) {
      ok = ssa_verify_fail(s, stage, b, -1, "non-empty block has invalid first_val/last_val");
      break;
    }
    bool seen_non_phi = false;
    int32_t cur = block->first_val, prev = -1;
    uint32_t k = 0;
    while (cur >= 0 && ok) {
      if (k >= block->val_count) {
        ok = ssa_verify_fail(s, stage, b, cur, "val_links list longer than val_count");
        break;
      }
      uint32_t id = (uint32_t)cur;
      if (id >= s->value_count) { ok = ssa_verify_fail(s, stage, b, cur, "value id out of range"); break; }
      if (s->val_links[id].prev != prev) {
        ok = ssa_verify_fail(s, stage, b, cur, "val_links prev pointer mismatch");
        break;
      }
      const SsaValue *v = &s->values[id];
      if (!v->dead) {
        if (v->has_extra) {
          uint32_t eidx = (uint32_t)v->aux32;
          if (eidx >= s->extra_count) {
            ok = ssa_verify_fail(s, stage, b, (int32_t)id, "extra index out of bounds");
            break;
          }
          if (extra_used[eidx]) {
            ok = ssa_verify_fail(s, stage, b, (int32_t)id, "aliased SsaExtra slot");
            break;
          }
          extra_used[eidx] = 1;
        }
        if (!s->has_copies && v->op == SO_COPY) {
          ok = ssa_verify_fail(s, stage, b, (int32_t)id, "live SO_COPY after resolve");
          break;
        }
        if (val_block[id] != UINT32_MAX) {
          ok = ssa_verify_fail(s, stage, b, (int32_t)id, "value defined in multiple positions");
          break;
        }
        val_block[id] = b;
        val_pos[id] = k;
        if (v->op == SO_PHI) {
          if (seen_non_phi) { ok = ssa_verify_fail(s, stage, b, (int32_t)id, "SO_PHI after non-phi value"); break; }
          if (ssa_val_count(s, v) != block->preds.count) {
            ok = ssa_verify_fail(s, stage, b, (int32_t)id, "SO_PHI operand count != predecessor count");
            break;
          }
          if ((uint64_t)ssa_val_list(s, v) + ssa_val_count(s, v) > s->list_count) {
            ok = ssa_verify_fail(s, stage, b, (int32_t)id, "SO_PHI list out of bounds");
            break;
          }
        } else {
          seen_non_phi = true;
        }
      }
      prev = cur;
      cur = s->val_links[id].next;
      ++k;
    }
    if (ok) {
      if (cur != -1) {
        ok = ssa_verify_fail(s, stage, b, prev, "val_links next terminator != -1");
        break;
      }
      if (k != block->val_count) {
        ok = ssa_verify_fail(s, stage, b, -1, "val_links count != val_count");
        break;
      }
      if (prev != block->last_val) {
        ok = ssa_verify_fail(s, stage, b, prev, "val_links tail != last_val");
        break;
      }
      if (block->last_val >= 0 && s->val_links[block->last_val].next != -1) {
        ok = ssa_verify_fail(s, stage, b, block->last_val, "val_links[last_val].next != -1");
        break;
      }
    }
  }

  for (uint32_t i = 0; i < n && ok; ++i) {
    uint32_t b = order[i];
    const SsaBlock *block = &s->blocks[b];
    uint32_t sc = ssa_successors(s, block);
    for (uint32_t si = 0; si < sc && ok; ++si) {
      uint32_t succ = ssa_successor(s, block, si);
      if (succ == UINT32_MAX) continue;
      if (succ >= s->block_count || !seen[succ]) {
        ok = ssa_verify_fail(s, stage, b, -1, "successor out of range or unreachable");
        break;
      }
      bool in_preds = false;
      const SsaBlock *sb = &s->blocks[succ];
      for (uint32_t p = 0; p < sb->preds.count; ++p)
        if (sb->preds.items[p] == b) { in_preds = true; break; }
      if (!in_preds) {
        ok = ssa_verify_fail(s, stage, b, -1, "successor missing block in preds");
        break;
      }
    }
    for (uint32_t p = 0; p < block->preds.count && ok; ++p) {
      uint32_t pred = block->preds.items[p];
      if (pred >= s->block_count || !seen[pred]) {
        ok = ssa_verify_fail(s, stage, b, -1, "predecessor out of range or unreachable");
        break;
      }
      bool in_succs = false;
      const SsaBlock *pb = &s->blocks[pred];
      uint32_t psc = ssa_successors(s, pb);
      for (uint32_t si = 0; si < psc; ++si)
        if (ssa_successor(s, pb, si) == b) { in_succs = true; break; }
      if (!in_succs) {
        ok = ssa_verify_fail(s, stage, b, -1, "predecessor does not branch to block");
        break;
      }
    }
  }

  for (uint32_t i = 0; i < n && ok; ++i) {
    uint32_t b = order[i];
    const SsaBlock *block = &s->blocks[b];
    uint32_t k = 0;
    for (int32_t vid = block->first_val; vid >= 0 && ok; vid = s->val_links[vid].next, ++k) {
      uint32_t id = (uint32_t)vid;
      const SsaValue *v = &s->values[id];
      if (v->dead) continue;
      uint8_t op = v->op;
      if (ssa_op_has_no_args(op))
        continue;
      if (op == SO_PHI) {
        for (uint32_t j = 0; j < ssa_val_count(s, v) && ok; ++j) {
          int32_t arg = (int32_t)s->lists[ssa_val_list(s, v) + j];
          ok = ssa_verify_use(s, stage, b, k, true, block->preds.items[j], (int32_t)id, arg, val_block, val_pos);
        }
      } else if (op == SO_ASM) {
        if ((uint64_t)ssa_val_list(s, v) + ssa_val_count(s, v) > s->list_count) {
          ok = ssa_verify_fail(s, stage, b, (int32_t)id, "SO_ASM list out of bounds");
          break;
        }
        for (uint32_t j = 0; j < ssa_val_count(s, v) && ok; ++j) {
          int32_t arg = (int32_t)s->lists[ssa_val_list(s, v) + j];
          if (arg >= 0) ok = ssa_verify_use(s, stage, b, k, false, 0, (int32_t)id, arg, val_block, val_pos);
        }
      } else if (op == SO_CALL) {
        if ((uint64_t)ssa_val_list(s, v) + 3 * (uint64_t)ssa_val_count(s, v) > s->list_count) {
          ok = ssa_verify_fail(s, stage, b, (int32_t)id, "SO_CALL list out of bounds");
          break;
        }
        for (uint32_t j = 0; j < ssa_val_count(s, v) && ok; ++j) {
          int32_t arg = (int32_t)s->lists[ssa_val_list(s, v) + 3 * j];
          if (arg >= 0) ok = ssa_verify_use(s, stage, b, k, false, 0, (int32_t)id, arg, val_block, val_pos);
        }
      } else {
        if (v->a >= 0) ok = ssa_verify_use(s, stage, b, k, false, 0, (int32_t)id, v->a, val_block, val_pos);
        if (ok && v->b >= 0) ok = ssa_verify_use(s, stage, b, k, false, 0, (int32_t)id, v->b, val_block, val_pos);
        if (ok && v->c >= 0) ok = ssa_verify_use(s, stage, b, k, false, 0, (int32_t)id, v->c, val_block, val_pos);
      }
    }
    if (!ok) break;
    uint32_t end_pos = block->val_count;
    if (block->kind == SB_IF || block->kind == SB_SWITCH) {
      ok = ssa_verify_use(s, stage, b, end_pos, false, 0, -1, block->control, val_block, val_pos);
    } else if (block->kind == SB_RETURN) {
      if (block->control >= 0) ok = ssa_verify_use(s, stage, b, end_pos, false, 0, -1, block->control, val_block, val_pos);
      if (ok && block->control2 >= 0) ok = ssa_verify_use(s, stage, b, end_pos, false, 0, -1, block->control2, val_block, val_pos);
      if (ok && block->control3 >= 0) ok = ssa_verify_use(s, stage, b, end_pos, false, 0, -1, block->control3, val_block, val_pos);
      if (ok && block->control4 >= 0) ok = ssa_verify_use(s, stage, b, end_pos, false, 0, -1, block->control4, val_block, val_pos);
    }
  }

  ssa_rewind(s, mark);
  return ok;
}
