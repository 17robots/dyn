#include "ssa_internal.h"

/* ---- Accumulator recursion ----

   `return f(a) + x` in a function that only computes, where + is checked
   unsigned 64-bit addition, becomes a jump back to the start with the
   arguments as the new parameters and x added to an accumulator; every other
   return adds the accumulator. Fibonacci-style recursion then makes one call
   per level instead of two. Unsigned partial sums only grow, so the
   accumulated additions overflow exactly when the original ones do. The
   function's only checks are overflow checks, which all report the same
   message, so a different order among them cannot change the outcome.
   Without overflow checks, as in release builds, + wraps: wrapping addition
   of 64-bit integers, signed or not, regroups freely. */
bool ssa_accumulate(Ssa *s, const uint32_t *order, uint32_t n) {
  const DynIrProgram *ir = s->ir;
  const DynIrFunction *f = s->f;
  size_t index = (size_t)(f - ir->functions);
  DynType returned = index < ir->function_count ? storage_type(ir, f->return_type) : DYN_TYPE_VOID;
  if (f->is_main || index >= ir->function_count || (returned != DYN_TYPE_U64 && returned != DYN_TYPE_I64) || !n) return false;
  /* The addition the tails use: SO_ADDO with overflow checks, else SO_ADD. */
  int add_op = -1, add_signed = -1;
  unsigned self = s->ctx->function_symbols[index];
  uint32_t entry = order[0];
  int32_t params[16]; unsigned param_count = 0;
  int32_t tails[16]; unsigned tail_count = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    if (block->kind != SB_PLAIN && block->kind != SB_IF && block->kind != SB_RETURN) return false;
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      if (v->effect && ssa_check_origin(s, id) && ssa_check_origin(s, id) != index + 1) return false;
      switch (v->op) {
      case SO_PARAM:
        if (b != entry || param_count == 16 || ssa_aux(s, v) >= SSA_TARGET) return false;
        params[param_count++] = vid;
        break;
      case SO_CALL:
        if (ssa_aux2(s, v) || (unsigned)ssa_aux(s, v) != self || v->cond) return false;
        break;
      case SO_ADDO: case SO_SUBO: case SO_MULO: case SO_RESULT: case SO_LOAD: break;
      case SO_CHECK: if (ssa_aux(s, v) != GUARD_OVERFLOW) return false; break;
      case SO_PHI: return false; /* keeps the rewrite to straight-line returns */
      default: if (v->effect) return false;
      }
    }
    if (block->kind != SB_RETURN || block->control2 >= 0) continue;
    /* A tail: the block returns unsigned call result + other, the call is
       its last call, and nothing after the call uses the result. */
    uint32_t count = block->val_count;
    SsaValue *add = &s->values[block->control];
    if (!count || (add->op != SO_ADDO && add->op != SO_ADD) || add->cls != SC_INT ||
        (add->op == SO_ADD && ssa_aux2(s, add)) ||
        block->last_val != block->control) continue;
    /* Checked unsigned addition always preserves overflow order; checked signed
       addition does so when every recursive call passes non-negative arguments
       and every base return is non-negative (verified below). */
    int is_signed = add->op == SO_ADDO && ssa_aux2(s, add) ? 1 : 0;
    if ((add->op == SO_ADDO && !is_signed && returned != DYN_TYPE_U64) ||
        (add->op == SO_ADDO && is_signed && returned != DYN_TYPE_I64) ||
        (add_op >= 0 && (add->op != add_op || is_signed != add_signed))) return false;
    int32_t last = -1;
    SSA_FOR_VAL(s, block, vid)
      if (s->values[vid].op == SO_CALL) last = vid;
    int32_t result = add->b, other = add->a;
    if (s->values[result].op != SO_RESULT || s->values[result].a != last) { result = add->a; other = add->b; }
    SsaValue *r = &s->values[result];
    if (last < 0 || r->op != SO_RESULT || r->a != last || ssa_aux(s, r) || other == result) continue;
    bool after = false, tail = true;
    SSA_FOR_VAL(s, block, vid) {
      if (!tail) break;
      uint32_t id = (uint32_t)vid;
      if (vid == r->a) { after = true; continue; }
      if (!after || vid == block->control) continue;
      SsaValue *v = &s->values[id];
      if (v->op == SO_RESULT && v->a == r->a) continue;
      if (v->op == SO_CALL) tail = false;
      uint32_t operands = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < operands; ++o) if (*ssa_slots[o] == result || *ssa_slots[o] == r->a) tail = false;
    }
    if (tail && after && tail_count < 16) { tails[tail_count++] = (int32_t)b; add_op = add->op; add_signed = is_signed; }
  }
  if (!tail_count || !param_count) return false;
  if (add_signed > 0) {
    /* For checked signed i64 accumulation, prove every recursive call passes
       non-negative arguments and every non-tail return is non-negative (or a
       parameter, which is non-negative after any tail iteration and added to 0
       on direct base-case entry). */
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t b = order[i];
      SsaBlock *block = &s->blocks[b];
      SSA_FOR_VAL(s, block, vid) {
        SsaValue *v = &s->values[vid];
        if (v->dead || v->op != SO_CALL) continue;
        for (uint32_t a = 0; a < ssa_val_count(s, v); ++a) {
          int32_t arg = (int32_t)s->lists[ssa_val_list(s, v) + 3 * a];
          uint64_t alo, ahi;
          ssa_range(s, arg, b, &alo, &ahi, 0);
          if (ahi > UINT64_C(0x7fffffffffffffff)) return false;
        }
      }
      if (block->kind == SB_RETURN && block->control >= 0) {
        bool is_tail_b = false;
        for (unsigned t = 0; t < tail_count; ++t) if (tails[t] == (int32_t)b) is_tail_b = true;
        if (!is_tail_b) {
          uint64_t rlo, rhi;
          ssa_range(s, block->control, b, &rlo, &rhi, 0);
          if (rhi > UINT64_C(0x7fffffffffffffff)) {
            bool is_param = false;
            for (unsigned p = 0; p < param_count; ++p)
              if (params[p] == block->control) is_param = true;
            if (!is_param) return false;
          }
        }
      }
    }
  }
  /* Each tail call passes one register argument per parameter, and its
     result feeds only the addition. */
  int32_t calls[16];
  for (unsigned t = 0; t < tail_count; ++t) {
    SsaBlock *block = &s->blocks[tails[t]];
    int32_t last = -1;
    SSA_FOR_VAL(s, block, vid)
      if (s->values[vid].op == SO_CALL) last = vid;
    calls[t] = last;
    SsaValue *call = &s->values[calls[t]];
    if (ssa_val_count(s, call) != param_count) return false;
    for (uint32_t a = 0; a < ssa_val_count(s, call); ++a) {
      int32_t location = (int32_t)s->lists[ssa_val_list(s, call) + 3 * a + 1], bytes = (int32_t)s->lists[ssa_val_list(s, call) + 3 * a + 2];
      bool found = false;
      for (unsigned p = 0; p < param_count; ++p) found |= ssa_aux(s, &s->values[params[p]]) == location;
      if (!found || bytes) return false;
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, vid) {
      uint32_t count = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < count; ++o) {
        SsaValue *used = &s->values[*ssa_slots[o]];
        if (used->op == SO_RESULT && s->values[vid].op != add_op) return false;
      }
    }
  }
  /* The old entry's work moves to a loop header after the parameters. */
  uint32_t header = ssa_block(s);
  if (s->failed) return false;
  SsaBlock *e = &s->blocks[entry], *h = &s->blocks[header];
  h->kind = e->kind; h->control = e->control; h->control2 = e->control2;
  h->succ[0] = e->succ[0]; h->succ[1] = e->succ[1]; h->loop_depth = e->loop_depth; h->sealed = true;
  for (unsigned k = 0; k < 2; ++k) {
    if (h->succ[k] == UINT32_MAX) continue;
    SsaBlock *next = &s->blocks[h->succ[k]];
    for (uint32_t p = 0; p < next->preds.count; ++p) if (next->preds.items[p] == entry) next->preds.items[p] = header;
  }
  int32_t phis[17];
  for (unsigned p = 0; p <= param_count; ++p) {
    phis[p] = ssa_value(s, header, SO_PHI, p < param_count ? s->values[params[p]].cls : SC_INT, -1, -1, -1, 0, 0);
    if (s->failed) return false;
    ssa_block_append(s, header, (uint32_t)phis[p]);
  }
  int32_t zero = ssa_value(s, entry, SO_CONST, SC_INT, -1, -1, -1, 0, 0);
  if (s->failed) return false;
  e = &s->blocks[entry];
  SSA_FOR_VAL_SAFE(s, e, vid, nxt) {
    uint32_t id = (uint32_t)vid;
    if (s->values[id].op != SO_PARAM) {
      ssa_block_unlink(s, entry, id);
      ssa_block_append(s, header, id);
    }
  }
  ssa_block_append(s, entry, (uint32_t)zero);
  e = &s->blocks[entry];
  e->kind = SB_PLAIN; e->control = e->control2 = -1; e->succ[0] = e->succ[1] = UINT32_MAX;
  ssa_edge(s, entry, header);
  /* Parameters are read through the phis from here on. */
  for (uint32_t i = 0; i <= n; ++i) {
    SsaBlock *block = &s->blocks[i < n ? order[i] : header];
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      if (s->values[id].op == SO_PHI) continue;
      uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < count; ++o)
        for (unsigned p = 0; p < param_count; ++p) if (*ssa_slots[o] == params[p]) *ssa_slots[o] = phis[p];
    }
    int32_t *controls[4] = {&block->control, &block->control2, &block->control3, &block->control4};
    for (unsigned c = 0; c < 4; ++c)
      for (unsigned p = 0; p < param_count; ++p) if (*controls[c] == params[p]) *controls[c] = phis[p];
  }
  /* Incoming values: the parameters first, then one set per tail. */
  int32_t incoming[17][17];
  for (unsigned p = 0; p < param_count; ++p) incoming[p][0] = params[p];
  incoming[param_count][0] = zero;
  for (unsigned t = 0; t < tail_count; ++t) {
    uint32_t b = (uint32_t)tails[t];
    SsaBlock *block = &s->blocks[b];
    int32_t call_id = calls[t];
    SsaValue *add = &s->values[block->control];
    int32_t other = s->values[add->a].op == SO_RESULT && s->values[add->a].a == call_id ? add->b : add->a;
    if (other == add->b && s->values[add->b].op == SO_RESULT && s->values[add->b].a == call_id) other = add->a;
    SsaValue *call = &s->values[call_id];
    for (uint32_t a = 0; a < ssa_val_count(s, call); ++a) {
      int32_t value = (int32_t)s->lists[ssa_val_list(s, call) + 3 * a], location = (int32_t)s->lists[ssa_val_list(s, call) + 3 * a + 1];
      for (unsigned p = 0; p < param_count; ++p) if (ssa_aux(s, &s->values[params[p]]) == location) incoming[p][t + 1] = value;
    }
    /* The addition now takes the accumulator in place of the call. */
    int32_t sum = block->control;
    s->values[sum].a = phis[param_count]; s->values[sum].b = other;
    SSA_FOR_VAL_SAFE(s, block, vid, nxt) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      if (vid == call_id || (v->op == SO_RESULT && v->a == call_id)) {
        v->dead = true;
        ssa_block_unlink(s, b, id);
      }
    }
    block->kind = SB_PLAIN; block->control = -1;
    ssa_edge(s, b, header);
    incoming[param_count][t + 1] = sum;
  }
  for (unsigned p = 0; p <= param_count && !s->failed; ++p) {
    uint32_t at = ssa_list(s, incoming[p], tail_count + 1);
    ssa_set_val_list(s, &s->values[phis[p]], at); ssa_set_val_count(s, &s->values[phis[p]], tail_count + 1);
  }
  /* Every other return adds the accumulator. */
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (block->kind != SB_RETURN || block->control < 0) continue;
    int32_t sum = ssa_value(s, order[i], add_op, SC_INT, phis[param_count], block->control, -1, 0, add_signed > 0 ? 1 : 0);
    if (s->failed) break;
    if (add_op == SO_ADDO) s->values[sum].effect = true;
    ssa_block_append(s, order[i], (uint32_t)sum);
    s->blocks[order[i]].control = sum;
  }
  if (!s->failed && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: self-recursive tail additions accumulate in a loop\n", f->name);
  return !s->failed;
}
/* ---- Recursive inlining ----

   After ssa_accumulate a Fibonacci-style function is one loop with one
   self-call left in it:

     fib(n): acc = 0; while n >= 2 { acc += fib(n - 1); n -= 2 }; return acc + n

   That call becomes a copy of the loop, whose own call becomes another copy,
   and so on a few levels down, as GCC does with recursive inlining. Most
   calls of such a recursion land on the deepest levels, so each level takes
   out a call and return per call it replaces. The entry block holds only
   the parameters and constants, so a copy reads the call's arguments where
   the original reads its parameters. All copies come from the untouched
   loop before any call site is rewired. */
enum { SSA_SELF_INLINE_DEPTH = 6, SSA_SELF_INLINE_SHARED_DEPTH = 9, SSA_SELF_INLINE_VALUES = 192, SSA_SELF_INLINE_SHARED_VALUES = 384 };
bool ssa_self_inline(Ssa *s, const uint32_t *order, uint32_t n) {
  const DynIrProgram *ir = s->ir;
  size_t index = (size_t)(s->f - ir->functions);
  if (n < 2 || index >= ir->function_count || s->ctx->rv32 || s->ctx->t32) return false;
  unsigned self = s->ctx->function_symbols[index];
  uint32_t entry = order[0];
  int32_t call = -1, result = -1;
  uint32_t call_block = UINT32_MAX, values = 0, return_count = 0;
  SSA_FOR_VAL(s, &s->blocks[entry], vid) {
    uint8_t op = s->values[vid].op;
    if (op != SO_PARAM && op != SO_CONST) return false;
  }
  if (s->blocks[entry].kind != SB_PLAIN) return false;
  for (uint32_t i = 1; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (block->kind != SB_PLAIN && block->kind != SB_IF && block->kind != SB_RETURN) return false;
    if (block->kind == SB_RETURN) {
      if (block->control < 0 || block->control2 >= 0 || block->control3 >= 0 || block->control4 >= 0) return false;
      ++return_count;
    }
    values += block->val_count;
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->op == SO_PARAM || v->op == SO_FRAME) return false;
      if (v->op == SO_CALL) {
        const SsaCallAbi *abi = ssa_call_abi(s, (uint32_t)id);
        if (call >= 0 || ssa_aux2(s, v) || (unsigned)ssa_aux(s, v) != self || v->cond || (abi && abi->group_count) || v->x87 || v->al_count) return false;
        call = id; call_block = order[i];
      } else if (v->op == SO_RESULT && v->a == call && call >= 0) {
        if (result >= 0 || ssa_aux(s, v)) return false;
        result = id;
      } else if (v->op == SO_RESULT) return false;
    }
  }
  /* Wiring a copy reads the original blocks' kinds, so the split block stays plain or a branch. */
  if (call < 0 || result < 0 || !return_count || return_count > 16 || s->blocks[call_block].kind == SB_RETURN) return false;
  /* Each parameter is one register argument of the call. */
  SsaValue *c = &s->values[call];
  int32_t params[16], arguments[16];
  unsigned param_count = 0;
  SSA_FOR_VAL(s, &s->blocks[entry], id) {
    if (s->values[id].op != SO_PARAM) continue;
    if (param_count == 16 || ssa_aux(s, &s->values[id]) >= SSA_TARGET) return false;
    int32_t argument = -1;
    for (uint32_t a = 0; a < ssa_val_count(s, c); ++a)
      if ((int32_t)s->lists[ssa_val_list(s, c) + 3 * a + 1] == ssa_aux(s, &s->values[id]) && !s->lists[ssa_val_list(s, c) + 3 * a + 2])
        argument = (int32_t)s->lists[ssa_val_list(s, c) + 3 * a];
    if (argument < 0) return false;
    params[param_count] = id; arguments[param_count++] = argument;
  }
  if (param_count != ssa_val_count(s, c)) return false;
  /* Detect the shared accumulator created by ssa_accumulate: a header phi
     initialized to 0 from entry whose only use in call_block is
     `acc_add = add_op(acc_phi, result)`. Threading the outer accumulator
     directly into each inlined copy's accumulator phi eliminates every inner
     accumulator initialization, merge addition, and live-range overlap, cutting
     register pressure across nested recursive levels in half. */
  uint32_t header = s->blocks[entry].succ[0];
  int32_t acc_phi = -1, acc_add = -1;
  uint32_t header_entry_pred = UINT32_MAX;
  for (uint32_t p = 0; p < s->blocks[header].preds.count; ++p)
    if (s->blocks[header].preds.items[p] == entry) { header_entry_pred = p; break; }
  if (header_entry_pred != UINT32_MAX) {
    SSA_FOR_VAL(s, &s->blocks[header], vid) {
      SsaValue *v = &s->values[vid];
      if (v->op != SO_PHI) break;
      uint64_t init_c = 1;
      if (header_entry_pred < ssa_val_count(s, v) &&
          ssa_is_const(s, (int32_t)s->lists[ssa_val_list(s, v) + header_entry_pred], &init_c) &&
          init_c == 0) {
        acc_phi = vid;
      }
    }
    if (acc_phi >= 0) {
      uint32_t result_uses = 0, call_block_acc_uses = 0;
      for (uint32_t i = 0; i < n; ++i) {
        SsaBlock *blk = &s->blocks[order[i]];
        if (blk->control == result || blk->control2 == result || blk->control3 == result || blk->control4 == result)
          ++result_uses;
        SSA_FOR_VAL(s, blk, vid) {
          SsaValue *v = &s->values[vid];
          uint32_t oc = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t q = 0; q < oc; ++q) {
            if (*ssa_slots[q] == result) {
              ++result_uses;
              if (order[i] == call_block && (v->op == SO_ADD || v->op == SO_ADDO) && v->cls == SC_INT &&
                  ((v->a == acc_phi && v->b == result) || (v->b == acc_phi && v->a == result)))
                acc_add = vid;
            }
            if (order[i] == call_block && *ssa_slots[q] == acc_phi) ++call_block_acc_uses;
          }
        }
      }
      if (acc_add < 0 || result_uses != 1 || call_block_acc_uses != 1) {
        acc_phi = -1; acc_add = -1;
      }
    }
  }
  unsigned max_depth = acc_phi >= 0 ? SSA_SELF_INLINE_SHARED_DEPTH : SSA_SELF_INLINE_DEPTH;
  unsigned budget = acc_phi >= 0 ? SSA_SELF_INLINE_SHARED_VALUES : SSA_SELF_INLINE_VALUES;
  unsigned depth = budget / (values ? values : 1);
  if (depth > max_depth) depth = max_depth;
  if (!depth) return false;
  /* The original loop, copied depth times before anything changes. */
  uint32_t original_blocks = s->block_count, original_values = s->value_count;
  uint32_t *maps[SSA_SELF_INLINE_SHARED_DEPTH], *block_maps[SSA_SELF_INLINE_SHARED_DEPTH];
  for (unsigned d = 0; d < depth; ++d) {
    maps[d] = ssa_temp(s, ((size_t)original_values + 1) * sizeof(uint32_t));
    block_maps[d] = ssa_temp(s, ((size_t)original_blocks + 1) * sizeof(uint32_t));
    if (!maps[d] || !block_maps[d]) { ssa_out_of_memory(s); return false; }
    for (uint32_t v = 0; v < original_values; ++v) maps[d][v] = v;
    for (uint32_t b = 0; b < original_blocks; ++b) block_maps[d][b] = b;
    for (uint32_t i = 1; i < n && !s->failed; ++i) {
      uint32_t copy = ssa_block(s);
      if (s->failed) return false;
      SsaBlock *source = &s->blocks[order[i]], *target = &s->blocks[copy];
      SsaList none = {0};
      *target = *source;
      ssa_block_init_values(target); target->preds = none;
      block_maps[d][order[i]] = copy;
    }
    uint32_t base = s->value_count;
    for (uint32_t i = 1; i < n && !s->failed; ++i) {
      uint32_t b = order[i];
      SSA_FOR_VAL(s, &s->blocks[b], vid) {
        if (s->failed) break;
        uint32_t id = (uint32_t)vid;
        int32_t copy = ssa_value(s, block_maps[d][b], SO_CONST, SC_INT, -1, -1, -1, 0, 0);
        if (s->failed) return false;
        s->values[copy] = s->values[id];
        ssa_clone_extra(s, (uint32_t)copy);
        s->values[copy].block = block_maps[d][b];
        if (s->val_check_origin) ssa_set_check_origin(s, (uint32_t)copy, ssa_check_origin(s, id));
        uint32_t words = s->values[copy].op == SO_PHI || s->values[copy].op == SO_ASM ? ssa_val_count(s, &s->values[copy])
                         : s->values[copy].op == SO_CALL ? 3 * ssa_val_count(s, &s->values[copy]) : 0;
        if (s->values[copy].op == SO_ASM && !ssa_clone_asm(s, copy)) return false;
        if (words) {
          int32_t *items = ssa_temp(s, words * sizeof(int32_t));
          if (!items) { ssa_out_of_memory(s); return false; }
          for (uint32_t w = 0; w < words; ++w) items[w] = (int32_t)s->lists[ssa_val_list(s, &s->values[copy]) + w];
          ssa_set_val_list(s, &s->values[copy], ssa_list(s, items, words));
        }
        maps[d][id] = (uint32_t)copy;
        ssa_block_append(s, block_maps[d][b], (uint32_t)copy);
      }
    }
    if (s->failed) return false;
    /* Parameters read the arguments of the call this copy replaces: the
       original call for the first copy, the previous copy's call after. */
    for (unsigned p = 0; p < param_count; ++p)
      maps[d][params[p]] = d ? maps[d - 1][arguments[p]] : (uint32_t)arguments[p];
    for (uint32_t v = base; v < s->value_count; ++v) {
      uint32_t count = ssa_operands(s, v, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t q = 0; q < count; ++q)
        if (*ssa_slots[q] >= 0 && (uint32_t)*ssa_slots[q] < original_values) *ssa_slots[q] = (int32_t)maps[d][*ssa_slots[q]];
    }
    for (uint32_t i = 1; i < n; ++i) {
      SsaBlock *copy = &s->blocks[block_maps[d][order[i]]];
      int32_t *controls[4] = {&copy->control, &copy->control2, &copy->control3, &copy->control4};
      for (unsigned k = 0; k < 4; ++k) if (*controls[k] >= 0) *controls[k] = (int32_t)maps[d][*controls[k]];
      for (unsigned k = 0; k < 2; ++k) if (copy->succ[k] != UINT32_MAX) copy->succ[k] = block_maps[d][copy->succ[k]];
      SsaBlock *source = &s->blocks[order[i]];
      for (uint32_t p = 0; p < source->preds.count && !s->failed; ++p)
        ssa_push(s, &s->blocks[block_maps[d][order[i]]].preds, block_maps[d][source->preds.items[p]]);
    }
    if (s->failed) return false;
  }
  /* Each call site jumps into its copy; the copy's returns meet in the
     rest of the call's block. */
  for (unsigned d = 0; d < depth && !s->failed; ++d) {
    uint32_t site = d ? block_maps[d - 1][call_block] : call_block;
    int32_t site_call = d ? (int32_t)maps[d - 1][call] : call, site_result = d ? (int32_t)maps[d - 1][result] : result;
    int32_t site_add = acc_add >= 0 ? (d ? (int32_t)maps[d - 1][acc_add] : acc_add) : -1;
    uint32_t rest = ssa_block(s);
    if (s->failed) return false;
    SsaBlock *from = &s->blocks[site], *to = &s->blocks[rest];
    to->kind = from->kind; to->control = from->control; to->control2 = from->control2;
    to->control3 = from->control3; to->control4 = from->control4;
    to->succ[0] = from->succ[0]; to->succ[1] = from->succ[1];
    to->loop_depth = from->loop_depth; to->sealed = true; to->cold = from->cold;
    for (unsigned k = 0; k < 2; ++k) {
      if (to->succ[k] == UINT32_MAX) continue;
      SsaBlock *next = &s->blocks[to->succ[k]];
      for (uint32_t p = 0; p < next->preds.count; ++p) if (next->preds.items[p] == site) next->preds.items[p] = rest;
    }
    bool after_call = false;
    SSA_FOR_VAL_SAFE(s, &s->blocks[site], vid, nxt) {
      uint32_t id = (uint32_t)vid;
      if (vid == site_call) { after_call = true; ssa_block_unlink(s, site, id); continue; }
      if (vid == site_result || (site_add >= 0 && vid == site_add)) { ssa_block_unlink(s, site, id); continue; }
      if (!after_call) continue;
      ssa_block_unlink(s, site, id);
      ssa_block_append(s, rest, id);
    }
    from = &s->blocks[site];
    from->kind = SB_PLAIN; from->control = from->control2 = from->control3 = from->control4 = -1;
    from->succ[0] = block_maps[d][header]; from->succ[1] = UINT32_MAX;
    SsaBlock *copy_header = &s->blocks[block_maps[d][header]];
    for (uint32_t p = 0; p < copy_header->preds.count; ++p) {
      if (copy_header->preds.items[p] == entry) {
        copy_header->preds.items[p] = site;
        if (acc_phi >= 0) {
          SsaValue *cacc = &s->values[maps[d][acc_phi]];
          uint32_t outer_acc = d ? maps[d - 1][acc_phi] : (uint32_t)acc_phi;
          s->lists[ssa_val_list(s, cacc) + p] = outer_acc;
        }
      }
    }
    int32_t returned[16];
    uint32_t returns = 0;
    for (uint32_t i = 1; i < n; ++i) {
      if (s->blocks[order[i]].kind != SB_RETURN) continue;
      uint32_t b = block_maps[d][order[i]];
      SsaBlock *block = &s->blocks[b];
      returned[returns++] = block->control;
      block->kind = SB_PLAIN; block->control = -1; block->succ[0] = block->succ[1] = UINT32_MAX;
      ssa_edge(s, b, rest);
    }
    int32_t value = returned[0];
    if (returns > 1) {
      value = ssa_new_phi(s, rest, s->values[site_result].cls);
      if (s->failed) return false;
      ssa_set_val_list(s, &s->values[value], ssa_list(s, returned, returns));
      ssa_set_val_count(s, &s->values[value], returns);
    }
    s->values[site_call].dead = true;
    if (site_add >= 0) {
      ssa_replace(s, (uint32_t)site_add, value);
      s->values[site_add].dead = true;
    } else {
      ssa_replace(s, (uint32_t)site_result, value);
    }
    s->values[site_result].dead = true;
  }
  if (!s->failed && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: recursive call inlined %u levels deep\n", s->f->name, depth);
  return !s->failed;
}
/* ---- Unroll and jam ----

   A loop nest such as matrix multiply,

     for j in 0..n { sum := 0.0  for k in 0..m { sum += a[..k] * b[k..j] }  c[j] = sum }

   is bound by the latency of the floating add that carries `sum` across
   iterations of the inner loop. Unrolling the outer loop by two and fusing
   the copies of the inner loop runs two independent sums side by side and
   shares every value that does not depend on j. Each sum still adds the same
   terms in the same order, so results are bit-identical. This applies only
   when it is plainly safe: an even, constant trip count; no calls, checks or
   phis outside the inner loop header except ordered floating carries updated
   in the outer latch; no branch that depends on j or those carries; and
   stores only to globals the nest never loads from. */
static int32_t ssa_global_base(Ssa *s, int32_t address) {
  for (unsigned depth = 0; address >= 0 && depth < 16; ++depth) {
    SsaValue *v = &s->values[address];
    if (v->op == SO_COPY || v->op == SO_LEA) address = v->a;
    else if (v->op == SO_SYMBOL && ssa_aux2(s, v) == SYM_GLOBAL) return (int32_t)ssa_aux(s, v);
    else return -1;
  }
  return -1;
}
static bool ssa_jam_loop(Ssa *s, const uint32_t *order, uint32_t n, uint32_t index, uint32_t *stamp, uint32_t mark,
                         uint32_t *work, uint8_t *depends) {
  uint32_t header = order[index];
  SsaBlock *h = &s->blocks[header];
  if (h->kind != SB_IF || h->preds.count != 2) return false;
  uint32_t entry = h->preds.items[0], latch = h->preds.items[1];
  if (s->blocks[entry].order >= h->order) { uint32_t t = entry; entry = latch; latch = t; }
  if (s->blocks[latch].order < h->order || s->blocks[entry].order >= h->order) return false;
  /* The comparison identifies the counter; other header phis may carry
     ordered floating updates performed only after the inner loop. */
  int32_t compare = h->control;
  if (compare < 0 || s->values[compare].op != SO_CMP) return false;
  int32_t counter = s->values[compare].a;
  if (counter < 0 || s->values[counter].op != SO_PHI) return false;
  int32_t reductions[16], incoming[16]; unsigned reduction_count = 0;
  uint32_t reduction_block = UINT32_MAX;
  uint32_t back_input = h->preds.items[0] == latch ? 0 : 1;
  SSA_FOR_VAL(s, h, id) {
    SsaValue *v = &s->values[id];
    if (id == counter || id == compare) continue;
    if (v->op != SO_PHI || ssa_val_count(s, v) != 2 ||
        (v->cls != SC_F32 && v->cls != SC_F64) || reduction_count == 16) return false;
    int32_t update = (int32_t)s->lists[ssa_val_list(s, v) + back_input];
    if (update < 0 || s->values[update].cls != v->cls) return false;
    uint32_t tail = s->values[update].block;
    if (tail != latch && (s->blocks[tail].kind != SB_PLAIN || s->blocks[tail].succ[0] != latch ||
                          s->blocks[latch].preds.count != 1)) return false;
    if (reduction_block != UINT32_MAX && reduction_block != tail) return false;
    reduction_block = tail;
    reductions[reduction_count] = id;
    incoming[reduction_count++] = update;
  }
  if (counter < 0 || compare < 0) return false;
  SsaValue *c = &s->values[compare], *phi = &s->values[counter];
  uint64_t start, bound, inc;
  int32_t step = (int32_t)s->lists[ssa_val_list(s, phi) + (h->preds.items[0] == latch ? 0 : 1)];
  int32_t initial = (int32_t)s->lists[ssa_val_list(s, phi) + (h->preds.items[0] == latch ? 1 : 0)];
  SsaValue *increment = &s->values[step];
  if (increment->op != SO_ADD || increment->a != counter || !ssa_is_const(s, increment->b, &inc) ||
      (inc != 1 && inc != 2) || increment->block != latch) return false;
  if (inc == 2 && reduction_count > 0) return false;
  if (c->op != SO_CMP || (c->cond != CC_B && c->cond != CC_AE) || c->a != counter || !ssa_is_const(s, c->b, &bound) ||
      !ssa_is_const(s, initial, &start) || start >= bound || (bound - start) % (2 * inc)) return false;
  /* The body: blocks reaching the latch without passing the header. */
  uint32_t top = 0;
  stamp[header] = mark;
  stamp[latch] = mark; work[top++] = latch;
  while (top) {
    SsaBlock *x = &s->blocks[work[--top]];
    for (uint32_t p = 0; p < x->preds.count; ++p) {
      uint32_t pred = x->preds.items[p];
      if (stamp[pred] != mark) { stamp[pred] = mark; work[top++] = pred; }
    }
  }
  /* One inner loop whose header holds the only other phis, at least one of
     them a floating accumulator. */
  uint32_t inner = UINT32_MAX;
  int32_t stores = -1;
  int32_t loads[64]; unsigned load_count = 0;
  for (uint32_t i = index + 1; i < n; ++i) {
    uint32_t b = order[i];
    if (stamp[b] != mark) continue;
    SsaBlock *block = &s->blocks[b];
    bool back = false;
    for (uint32_t p = 0; p < block->preds.count; ++p) back |= s->blocks[block->preds.items[p]].order >= block->order;
    if (back) {
      if (inner != UINT32_MAX || block->kind != SB_IF) return false;
      inner = b;
    }
    if (block->kind == SB_RETURN || block->kind == SB_EXIT || block->kind == SB_SWITCH) return false;
    SSA_FOR_VAL(s, block, vid) {
      SsaValue *v = &s->values[vid];
      if (v->op == SO_PHI && b != inner) return false;
      if (v->op == SO_STORE) {
        int32_t base = ssa_global_base(s, v->a);
        if (base < 0 || (stores >= 0 && stores != base)) return false;
        stores = base;
      } else if (v->op == SO_LOAD) {
        int32_t base = ssa_global_base(s, v->a);
        int64_t offset;
        if (base < 0 && !ssa_frame_offset(s, v->a, &offset)) return false;
        if (base >= 0 && load_count < 64) loads[load_count++] = base;
        else if (base >= 0) return false;
      } else if (v->effect) return false;
    }
  }
  /* The body starts with a plain block of its own, where counter + 1 goes. */
  if (h->succ[0] == UINT32_MAX || h->succ[1] == UINT32_MAX || (stamp[h->succ[0]] == mark) == (stamp[h->succ[1]] == mark)) return false;
  uint32_t first = stamp[h->succ[0]] == mark ? h->succ[0] : h->succ[1];
  /* The body runs while counter < bound. */
  if ((first == h->succ[0]) != (c->cond == CC_B)) return false;
  if (inner == UINT32_MAX || first == inner || s->blocks[first].preds.count != 1) return false;
  if (reduction_count && (reduction_block == inner || stamp[reduction_block] != mark)) return false;
  for (unsigned i = 0; i < load_count; ++i) if (loads[i] == stores) return false;
  /* A reduction's first result must be available before second-copy uses.
     Restrict every use depending on these phis to the latch. In particular,
     no jammed inner computation, address, store or branch may depend on it. */
  memset(depends, 0, s->value_count);
  for (unsigned r = 0; r < reduction_count; ++r) depends[reductions[r]] = 1;
  bool reduction_grew = true;
  while (reduction_grew) {
    reduction_grew = false;
    for (uint32_t i = index + 1; i < n; ++i) {
      uint32_t b = order[i];
      if (stamp[b] != mark) continue;
      SsaBlock *block = &s->blocks[b];
      SSA_FOR_VAL(s, block, vid) {
        uint32_t id = (uint32_t)vid;
        if (depends[id]) continue;
        uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t o = 0; o < count; ++o) {
          if (*ssa_slots[o] < 0 || !depends[*ssa_slots[o]]) continue;
          SsaValue *v = &s->values[id];
          if (b != reduction_block || (v->op != SO_FADD && v->op != SO_FSUB &&
                            v->op != SO_FMUL && v->op != SO_FNEG)) return false;
          depends[id] = 1; reduction_grew = true; break;
        }
      }
    }
  }
  /* Values that depend on the counter, to a fixed point through the inner phis. */
  memset(depends, 0, s->value_count);
  depends[counter] = 1;
  for (unsigned r = 0; r < reduction_count; ++r) depends[reductions[r]] = 1;
  bool grew = true, floating = false;
  while (grew) {
    grew = false;
    for (uint32_t i = index + 1; i < n; ++i) {
      uint32_t b = order[i];
      if (stamp[b] != mark) continue;
      SsaBlock *block = &s->blocks[b];
      SSA_FOR_VAL(s, block, vid) {
        uint32_t id = (uint32_t)vid;
        if (depends[id] || vid == step) continue;
        uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t o = 0; o < count; ++o)
          if (*ssa_slots[o] >= 0 && depends[*ssa_slots[o]]) { depends[id] = 1; grew = true; break; }
      }
    }
  }
  for (unsigned r = 0; r < reduction_count; ++r)
    if (!depends[incoming[r]]) return false;
  uint32_t body_vals = 0, inner_phis = 0;
  for (uint32_t i = index + 1; i < n; ++i) {
    uint32_t b = order[i];
    if (stamp[b] != mark) continue;
    SsaBlock *block = &s->blocks[b];
    body_vals += block->val_count;
    int32_t controls[2] = {block->control, block->control2};
    for (unsigned k = 0; k < 2; ++k)
      if ((block->kind == SB_IF) && controls[k] >= 0 && depends[controls[k]]) return false;
    if (b != inner) continue;
    SSA_FOR_VAL(s, block, vid) {
      SsaValue *v = &s->values[vid];
      if (v->op == SO_PHI && depends[vid]) {
        ++inner_phis;
        if (v->cls == SC_F64 || v->cls == SC_F32) floating = true;
      }
    }
  }
  if (!floating) return false;
  if (inc == 2 && (body_vals > 48 || inner_phis > 4)) return false;
  /* The second copy reads counter + inc. */
  uint32_t value_limit = s->value_count;
  int32_t *map = ssa_temp(s, value_limit * sizeof(int32_t));
  if (!map) { ssa_out_of_memory(s); return false; }
  for (uint32_t i = 0; i < value_limit; ++i) map[i] = -1;
  int32_t next = ssa_value(s, first, SO_ADD, SC_INT, counter, -1, -1, 0, 0);
  int32_t constant = ssa_value(s, first, SO_CONST, SC_INT, -1, -1, -1, (int64_t)inc, 0);
  if (s->failed) { return false; }
  s->values[next].b = constant;
  map[counter] = next;
  for (unsigned r = 0; r < reduction_count; ++r) map[reductions[r]] = incoming[r];
  ssa_block_prepend(s, first, (uint32_t)next);
  ssa_block_prepend(s, first, (uint32_t)constant);
  /* Phi copies first, since the inner loop's back edges refer to them. */
  SsaBlock *ib = &s->blocks[inner];
  SSA_FOR_VAL(s, ib, vid) {
    uint32_t id = (uint32_t)vid;
    if (s->values[id].op != SO_PHI || !depends[id]) continue;
    int32_t copy = ssa_value(s, inner, SO_PHI, s->values[id].cls, -1, -1, -1, 0, 0);
    if (s->failed) { return false; }
    map[id] = copy;
  }
  for (uint32_t i = index + 1; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    if (stamp[b] != mark) continue;
    /* Ordered updates can read another phi's first-iteration result, even
       when that result occurs later in the original latch. Finish the whole
       first latch before appending any second-iteration instructions. */
    bool ordered_latch = reduction_count && b == reduction_block;
    int32_t orig_last = s->blocks[b].last_val;
    SSA_FOR_VAL_SAFE(s, &s->blocks[b], vid, nxt) {
      uint32_t id = (uint32_t)vid;
      bool is_last = (vid == orig_last);
      if (id < value_limit && depends[id] && vid != next && vid != constant) {
        if (s->values[id].op == SO_PHI) {
          if (ordered_latch) ssa_block_append(s, b, (uint32_t)map[id]);
          else ssa_block_insert_after(s, b, vid, (uint32_t)map[id]);
        } else {
          int32_t copy = ssa_value(s, b, (SsaOp)s->values[id].op, s->values[id].cls, -1, -1, -1, 0, 0);
          if (s->failed) break;
          SsaValue saved = s->values[id];
          s->values[copy] = saved;
          ssa_clone_extra(s, (uint32_t)copy);
          if (s->val_check_origin) ssa_set_check_origin(s, (uint32_t)copy, ssa_check_origin(s, id));
          if (s->value_pos) ssa_set_value_pos(s, (uint32_t)copy, ssa_value_pos(s, id));
          uint32_t operands = ssa_operands(s, (uint32_t)copy, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t o = 0; o < operands; ++o)
            if (*ssa_slots[o] >= 0 && (uint32_t)*ssa_slots[o] < value_limit && map[*ssa_slots[o]] >= 0) *ssa_slots[o] = map[*ssa_slots[o]];
          map[id] = copy;
          if (ordered_latch) ssa_block_append(s, b, (uint32_t)copy);
          else ssa_block_insert_after(s, b, vid, (uint32_t)copy);
        }
      }
      if (is_last) break;
    }
  }
  /* Phi copies take the copies of their incoming values. */
  SSA_FOR_VAL(s, &s->blocks[inner], vid) {
    if (s->failed) break;
    uint32_t id = (uint32_t)vid;
    if (id >= value_limit || s->values[id].op != SO_PHI || !depends[id]) continue;
    SsaValue *original = &s->values[id];
    int32_t operands[64];
    if (ssa_val_count(s, original) > 64) { s->failed = true; break; }
    for (uint32_t p = 0; p < ssa_val_count(s, original); ++p) {
      int32_t op = (int32_t)s->lists[ssa_val_list(s, original) + p];
      operands[p] = op >= 0 && (uint32_t)op < value_limit && map[op] >= 0 ? map[op] : op;
    }
    uint32_t at = ssa_list(s, operands, ssa_val_count(s, &s->values[id]));
    ssa_set_val_list(s, &s->values[map[id]], at); ssa_set_val_count(s, &s->values[map[id]], ssa_val_count(s, &s->values[id]));
  }
  if (!s->failed) {
    for (unsigned r = 0; r < reduction_count; ++r) {
      if (map[incoming[r]] < 0) { s->failed = true; break; }
      /* Entry inputs stay unchanged; the back edge now carries both updates. */
      s->lists[ssa_val_list(s, &s->values[reductions[r]]) + back_input] = map[incoming[r]];
    }
  }
  if (s->failed) return false;
  /* The counter now steps by 2 * inc. */
  int32_t new_step = ssa_value(s, latch, SO_CONST, SC_INT, -1, -1, -1, (int64_t)(2 * inc), 0);
  if (s->failed) return false;
  ssa_block_prepend(s, latch, (uint32_t)new_step);
  s->values[step].b = new_step;
  return true;
}
bool ssa_jam(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t *stamp = ssa_temp_zero(s, (size_t)(s->block_count) * (sizeof(uint32_t))), *work = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  uint32_t depends_size = s->value_count + 1;
  uint8_t *depends = ssa_temp(s, depends_size);
  uint8_t *jammed = ssa_temp_zero(s, (size_t)(n ? n : 1));
  bool changed = false;
  if (!stamp || !work || !depends || !jammed) { ssa_out_of_memory(s); goto done; }
  uint32_t mark = 1;
  for (unsigned round = 0; round < 2 && !s->failed; ++round) {
    bool round_changed = false;
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      if (s->value_count > 100000) break;
      if (depends_size < s->value_count + 1) {
        uint8_t *grown = ssa_temp(s, s->value_count + 1);
        if (!grown) break;
        memcpy(grown, depends, depends_size);
        depends = grown;
        depends_size = s->value_count + 1;
      }
      if (!ssa_jam_loop(s, order, n, i, stamp, mark++, work, depends)) continue;
      changed = true;
      round_changed = true;
      jammed[i] = jammed[i] ? (uint8_t)(jammed[i] * 2) : 2;
    }
    if (!round_changed) break;
  }
  if (s->ctx->optimization_remarks) {
    for (uint32_t i = 0; i < n; ++i)
      if (jammed[i])
        fprintf(stderr, "remark: %s: unrolled and jammed a loop nest by %u\n", s->f->name, (unsigned)jammed[i]);
  }
done:
  return changed;
}
/* Keeps the loop's wide constants (those no instruction takes as a 32-bit
   immediate) in registers instead of rebuilding each with a MOVABS at every
   use. Loop-invariant code motion then takes them to the preheader, and the
   allocator spills constants first: one left without a register is
   rematerialized at its uses again, as before. Copies with identical bits
   meet in the preheader and ordinary CSE merges them. */
bool ssa_remat_sym(const Ssa *s, const SsaValue *v) {
  return ssa_target_desc(s)->remat_symbols &&
         v->op == SO_SYMBOL && ssa_aux2(s, v) != SYM_TLS && !v->retain_constant;
}
static bool ssa_retain_loop_constant(Ssa *s, const uint32_t *order, uint32_t n,
                                     const uint32_t *stamp, uint32_t mark) {
  bool any = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (stamp[order[i]] != mark || block->cold) continue;
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op = *ssa_slots[j];
        if (op < 0) continue;
        SsaValue *v = &s->values[op];
        if (v->retain_constant) continue;
        if (v->op == SO_CONST && v->cls == SC_INT &&
            (ssa_aux(s, v) < INT32_MIN || ssa_aux(s, v) > INT32_MAX)) {
          for (uint32_t other = 0; other < s->value_count; ++other) {
            SsaValue *w = &s->values[other];
            if (w->op == SO_CONST && w->cls == SC_INT && ssa_aux(s, w) == ssa_aux(s, v)) w->retain_constant = true;
          }
          any = true;
        } else if (v->op == SO_SYMBOL && ssa_aux2(s, v) != SYM_TLS) {
          for (uint32_t other = 0; other < s->value_count; ++other) {
            SsaValue *w = &s->values[other];
            if (w->op == SO_SYMBOL && ssa_aux(s, w) == ssa_aux(s, v) && ssa_aux2(s, w) == ssa_aux2(s, v) && w->c == v->c) w->retain_constant = true;
          }
          any = true;
        }
      }
    }
  }
  return any;
}
/* Four-lane f32 loops, the loop vectorizer LLVM and GCC run at -O2/-O3.

   A counted loop `for i in a..b` whose body, after inlining and scalar
   replacement, only loads and stores f32 fields at [base + i*stride + k],
   does f32 arithmetic on them and adds results into running sums runs four
   iterations at a time first. Each lane computes exactly what its scalar
   iteration would; sums add the four lane results one by one in iteration
   order, so every float result matches the scalar loop bit for bit.

   Iterations touch disjoint elements of each array, so only different arrays
   can interfere. The vector part runs only when every stored array's range
   is disjoint from every other array's range, checked at run time as LLVM's
   loop versioning does; otherwise, and for the last few iterations, the
   original scalar loop runs, starting where the vector part stopped. */
typedef struct {
  Ssa *s;
  bool *in_loop;
  int32_t index, map_count;
  int32_t bases[VP_MAX_BASES]; uint32_t strides[VP_MAX_BASES], scales[VP_MAX_BASES], base_count;
  uint64_t step; /* the address index's increment; element stride = step * address scale */
  /* f32 lanes (4 per vector) or f64 lanes (2): every float in the loop. */
  uint8_t cls; uint32_t bytes;
  bool integer; /* i32/u32 lanes: wrapping, so only low 32 bits matter */
  bool avx2;    /* x86-64 AVX2: 256-bit YMM lanes (32 / bytes) */
  bool avx512;  /* x86-64 AVX-512: 512-bit ZMM lanes (64 / bytes) */
  bool u27_guard; /* 64-bit int: guard all loads in [0, 2^27) for exact 32-bit mul/rem & no overflow */
  bool w32_sum_guard; /* 64-bit int reduction of <=32-bit loads: O(1) pre-loop no-overflow guard */
  bool ovf_bail;  /* element-wise checked add/sub/mul: SIMD overflow check bails to scalar before stores */
  uint8_t base_wbits[VP_MAX_BASES]; /* 8/16/32 when base holds narrow elements widened to 64-bit lanes */
  uint64_t max_val[VP_MAX_OPS]; /* upper bound under u27_guard */
  /* The loop counter the test reads, and an address index stepping with it
     when strength reduction made one. */
  int32_t primary, second; uint64_t primary_step, second_step;
  /* Or an address index computed in the body as the counter times a
     constant, when the addressing mode cannot scale by the stride. */
  int32_t derived; uint64_t factor;
  int32_t inputs[VP_MAX_INPUTS]; uint32_t input_count;
  int32_t sums[VP_MAX_SUMS], sum_next[VP_MAX_SUMS]; uint32_t sum_count;
  /* Index checks against invariant lengths: the vector part runs only when
     its last index passes them all, so no check fails inside it. */
  int32_t lengths[VP_MAX_BASES]; uint32_t length_count;
  VpOp ops[VP_MAX_OPS]; uint32_t op_count;
  int32_t *map; /* SSA value -> op index + 1 */
  /* Field values known in this iteration: loaded or stored. Arrays are
     disjoint in the vector part, so only a store to the same array changes
     them. */
  struct { uint32_t base, off; int32_t op; } known[32]; uint32_t known_count;
} Vp;
static bool vp_invariant(Vp *p, int32_t id) {
  return id >= 0 && !p->in_loop[p->s->values[id].block];
}
static int32_t vp_push(Vp *p, VpOp op) {
  if (p->op_count == VP_MAX_OPS) return -1;
  p->ops[p->op_count] = op;
  return (int32_t)p->op_count++;
}
static int32_t vp_const_u64(Vp *p, uint64_t val) {
  uint32_t hi = (uint32_t)(val >> 32), lo = (uint32_t)val;
  for (uint32_t i = 0; i < p->op_count; ++i)
    if (p->ops[i].op == VP_CONST && p->ops[i].y == UINT32_MAX && p->ops[i].base == hi && p->ops[i].off == lo)
      return (int32_t)i;
  int32_t op = vp_push(p, (VpOp){VP_CONST, 0, 0, UINT32_MAX, hi, lo});
  if (op >= 0) p->max_val[op] = val <= UINT64_C(0x7fffffff) ? val : UINT64_MAX;
  return op;
}
/* The op computing SSA value id: a body value, an invariant f32 broadcast or
   an f32 constant. */
static int32_t vp_operand(Vp *p, int32_t id) {
  if (id < 0) return -1;
  if (p->map[id]) return p->map[id] - 1;
  SsaValue *v = &p->s->values[id];
  if (v->cls != p->cls || (v->op != SO_CONST && !vp_invariant(p, id))) return -1;
  if (p->integer && v->op == SO_CONST) {
    uint64_t val = (uint64_t)ssa_aux(p->s, v);
    int32_t op = p->bytes == 8 ? vp_const_u64(p, val)
                               : vp_push(p, (VpOp){VP_CONST, 0, 0, (uint32_t)id, 0, (uint32_t)val});
    if (op >= 0) {
      p->max_val[op] = val <= UINT64_C(0x7fffffff) ? val : UINT64_MAX;
      p->map[id] = op + 1;
    }
    return op;
  }
  int32_t op;
  if (v->op == SO_CONST) op = vp_push(p, (VpOp){VP_CONST, 0, 0, (uint32_t)id, 0, (uint32_t)ssa_aux(p->s, v)});
  else {
    if (p->input_count == VP_MAX_INPUTS) return -1;
    p->inputs[p->input_count] = id;
    op = vp_push(p, (VpOp){VP_BCAST, 0, 0, 0, p->input_count++, 0});
  }
  if (op >= 0) {
    p->max_val[op] = UINT64_MAX;
    p->map[id] = op + 1;
  }
  return op;
}
static int32_t vp_base(Vp *p, const SsaValue *v) {
  uint64_t stride = p->step * v->scale;
  int64_t mem = ssa_aux2(p->s, v);
  uint8_t wbits = 0;
  if (p->integer && p->bytes == 8 && v->op == SO_LOAD && ssa_aux(p->s, v) == 0) {
    int64_t m = mem & ~(int64_t)0x100;
    if (m == SSA_MEM(32, 0, 0) && stride == 4) wbits = 32;
    else if (m == SSA_MEM(16, 0, 0) && stride == 2) wbits = 16;
    else if (m == SSA_MEM(8, 0, 0) && stride == 1) wbits = 8;
  }
  if (!vp_invariant(p, v->a) || v->b != p->index) return -1;
  bool stride_ok = p->bytes < 4
                       ? (stride == p->bytes)
                       : (stride == p->bytes || stride == 2 * p->bytes || stride == 3 * p->bytes);
  if (!wbits &&
      (!stride_ok ||
       ssa_aux(p->s, v) < 0 || (uint64_t)ssa_aux(p->s, v) >= stride || ssa_aux(p->s, v) % p->bytes ||
       (p->integer ? (mem & ~(int64_t)0x100) != SSA_MEM(8 * p->bytes, 0, 0) : mem != SSA_MEM(8 * p->bytes, 0, 1))))
    return -1;
  for (uint32_t k = 0; k < p->base_count; ++k)
    if (p->bases[k] == v->a)
      return p->strides[k] == stride && p->scales[k] == v->scale && p->base_wbits[k] == wbits ? (int32_t)k : -1;
  if (p->base_count == VP_MAX_BASES) return -1;
  p->bases[p->base_count] = v->a; p->strides[p->base_count] = (uint32_t)stride;
  p->scales[p->base_count] = v->scale; p->base_wbits[p->base_count] = wbits;
  return (int32_t)p->base_count++;
}
static int32_t vp_known(Vp *p, uint32_t base, uint32_t off) {
  for (uint32_t k = 0; k < p->known_count; ++k)
    if (p->known[k].base == base && p->known[k].off == off) return p->known[k].op;
  return -1;
}
static void vp_learn(Vp *p, uint32_t base, uint32_t off, int32_t op) {
  for (uint32_t k = 0; k < p->known_count; ++k)
    if (p->known[k].base == base && p->known[k].off == off) { p->known[k].op = op; return; }
  if (p->known_count < 32) { p->known[p->known_count].base = base; p->known[p->known_count].off = off; p->known[p->known_count++].op = op; }
}
/* Exact unsigned magic `(v * m) >> (32 + sh) == v / d` for all 0 <= v <= 0x7fffffff.
   Succeeds for every non-power-of-2 d in [2, 2^30) because error < d < 2^(sh+1)
   gives error * 2^31 < 2^(32 + sh). */
static bool vp_magic31(uint64_t d, uint64_t *m, unsigned *shift) {
  if (d < 2 || d >= (UINT64_C(1) << 30)) return false;
  for (unsigned sh = 0; sh < 32; ++sh) {
    uint64_t power = UINT64_C(1) << (32 + sh);
    uint64_t magic = (power + d - 1) / d;
    if (magic >= (UINT64_C(1) << 32)) return false;
    uint64_t error = magic * d - power;
    if (error * UINT64_C(0x7fffffff) < power) { *m = magic; *shift = sh; return true; }
  }
  return false;
}
/* Match signed `x % d` lowered by ssa_divisions (d in [2, 2^30), non-power-of-2)
   so AVX2 64-bit integer vectorization can evaluate 4 lanes via vpmuludq. */
static bool vp_match_srem_const(Ssa *s, const bool *in_loop, int32_t sub_id,
                                int32_t *x_out, uint64_t *d_out,
                                int32_t inter[6], unsigned *inter_count) {
  SsaValue *sub = &s->values[sub_id];
  if (sub->op != SO_SUB || sub->a < 0 || sub->b < 0 || sub->cls != SC_INT) return false;
  int32_t x = sub->a, prod_id = sub->b;
  SsaValue *prod = &s->values[prod_id];
  if (prod->op != SO_MUL || !in_loop[prod->block]) return false;
  uint64_t d = 0;
  int32_t q_id = -1;
  if (ssa_is_const(s, prod->b, &d)) q_id = prod->a;
  else if (ssa_is_const(s, prod->a, &d)) q_id = prod->b;
  else return false;
  if (d < 2 || d >= (UINT64_C(1) << 30) || !(d & (d - 1)) || q_id < 0) return false;
  uint64_t m32 = 0; unsigned sh32 = 0;
  if (!vp_magic31(d, &m32, &sh32)) return false;

  /* Recompute ssa_divisions' exact signed magic to guarantee zero false matches. */
  unsigned log = 63 - (unsigned)__builtin_clzll(d);
  uint64_t r, m = ssa_divide_wide(UINT64_C(1) << (log - 1), d, &r), e = d - r;
  bool expect_add = e >= (UINT64_C(1) << log);
  unsigned expect_shift = log - 1;
  if (expect_add) { uint64_t twice = r + r; m += m; if (twice >= d || twice < r) m += 1; expect_shift = log; }
  uint64_t expect_m = m + 1;

  SsaValue *qv = &s->values[q_id];
  if (qv->op != SO_ADD || !in_loop[qv->block] || qv->a < 0 || qv->b < 0) return false;
  int32_t sh_id = qv->a, neg_id = qv->b;
  SsaValue *nv = &s->values[neg_id];
  uint64_t c63 = 0;
  if (nv->op != SO_SHR || nv->a != sh_id || !ssa_is_const(s, nv->b, &c63) || c63 != 63) {
    sh_id = qv->b; neg_id = qv->a; nv = &s->values[neg_id];
    if (nv->op != SO_SHR || nv->a != sh_id || !ssa_is_const(s, nv->b, &c63) || c63 != 63) return false;
  }
  if (!in_loop[nv->block] || !in_loop[s->values[sh_id].block]) return false;

  unsigned ic = 0;
  inter[ic++] = prod_id;
  inter[ic++] = q_id;
  inter[ic++] = neg_id;
  int32_t t_id = sh_id;
  if (expect_shift) {
    SsaValue *sv = &s->values[sh_id];
    uint64_t shc = 0;
    if (sv->op != SO_SAR || !ssa_is_const(s, sv->b, &shc) || shc != expect_shift) return false;
    inter[ic++] = sh_id;
    t_id = sv->a;
  }
  if (t_id < 0 || !in_loop[s->values[t_id].block]) return false;
  int32_t mulh_id = t_id;
  if (expect_add) {
    SsaValue *tv = &s->values[t_id];
    if (tv->op != SO_ADD || tv->a < 0 || tv->b < 0) return false;
    inter[ic++] = t_id;
    if (tv->b == x) mulh_id = tv->a;
    else if (tv->a == x) mulh_id = tv->b;
    else return false;
  }
  if (mulh_id < 0 || !in_loop[s->values[mulh_id].block]) return false;
  SsaValue *mv = &s->values[mulh_id];
  uint64_t mc = 0;
  if (mv->op != SO_MULH || !ssa_aux2(s, mv) || mv->a != x || !ssa_is_const(s, mv->b, &mc) || mc != expect_m) return false;
  inter[ic++] = mulh_id;
  *x_out = x; *d_out = d; *inter_count = ic;
  return true;
}
static inline bool vp_is_int_red_op(uint8_t op) {
  return op == SO_ADD || op == SO_SUB || op == SO_XOR || op == SO_OR || op == SO_AND;
}
static inline bool vp_is_int_red_or_checked_op(uint8_t op) {
  return vp_is_int_red_op(op) || op == SO_ADDO || op == SO_SUBO;
}
static inline uint32_t vp_int_red_flags(uint8_t op, bool zero_extend) {
  uint32_t rkind = op == SO_XOR ? 1u : op == SO_OR ? 2u : op == SO_AND ? 3u : 0u;
  bool is_sub = op == SO_SUB || op == SO_SUBO;
  return (is_sub ? 1u : 0u) | ((uint32_t)zero_extend << 1) | (rkind << 2);
}
static inline bool vp_int_red_uses_phi(const SsaValue *v, int32_t phi_id) {
  if (!vp_is_int_red_or_checked_op(v->op)) return false;
  if (v->a == phi_id) return true;
  return v->op != SO_SUB && v->op != SO_SUBO && v->b == phi_id;
}
static bool vp_int_bits_clean(const Ssa *s, int32_t id, uint32_t bits, bool signed_bits) {
  if (id < 0) return false;
  const SsaValue *v = &s->values[id];
  if (v->op == SO_LOAD) return ssa_aux2(s, v) == SSA_MEM(bits, signed_bits ? 1 : 0, 0);
  if (v->op == SO_EXT && (uint32_t)ssa_aux(s, v) == bits)
    return signed_bits ? (ssa_aux2(s, v) != 0) : (ssa_aux2(s, v) == 0);
  if (v->op == SO_CONST) {
    int64_t c = ssa_aux(s, v);
    if (signed_bits) {
      int64_t lo = -(INT64_C(1) << (bits - 1)), hi = (INT64_C(1) << (bits - 1)) - 1;
      return c >= lo && c <= hi;
    }
    uint64_t hi = (UINT64_C(1) << bits) - 1;
    return (uint64_t)c <= hi;
  }
  return false;
}
static inline bool vp_is_wload(uint32_t op) {
  return op == VP_LOAD_S8 || op == VP_LOAD_U8 || op == VP_LOAD_S16 ||
         op == VP_LOAD_U16 || op == VP_LOAD_S32 || op == VP_LOAD_U32;
}
static inline bool vp_is_wload_unsigned(uint32_t op) {
  return op == VP_LOAD_U8 || op == VP_LOAD_U16 || op == VP_LOAD_U32;
}
static bool vp_body(Vp *p, const uint32_t *body, uint32_t body_count, int32_t step) {
  Ssa *s = p->s;
  /* Pre-detect signed `x % const` expansions in 64-bit AVX2 integer loops. */
  uint8_t *rem_skip = NULL;
  int32_t rem_x[16]; uint64_t rem_d[16]; int32_t rem_sub[16]; unsigned rem_count = 0;
  bool allow_avx2_i64 = p->integer && p->bytes == 8 && s->ctx->avx2 && !s->ctx->a64 && !s->ctx->rv64;
  if (allow_avx2_i64) {
    for (uint32_t b = 0; b < body_count; ++b) {
      SsaBlock *block = &s->blocks[body[b]];
      SSA_FOR_VAL(s, block, id) {
        if (rem_count >= 16) break;
        if (s->values[id].dead || s->values[id].op != SO_SUB) continue;
        int32_t x_id = -1, inter[6]; uint64_t d = 0; unsigned ic = 0;
        if (!vp_match_srem_const(s, p->in_loop, id, &x_id, &d, inter, &ic)) continue;
        /* Verify none of the intermediates escape outside this rem sequence. */
        bool clean = true;
        for (uint32_t bi = 0; bi < s->block_count && clean; ++bi) {
          SsaBlock *ub = &s->blocks[bi];
          SSA_FOR_VAL(s, ub, uid) {
            if (!clean) break;
            if (s->values[uid].dead || uid == id) continue;
            bool internal = false;
            for (unsigned j = 0; j < ic; ++j) if (inter[j] == uid) internal = true;
            if (internal) continue;
            uint32_t oc = ssa_operands(s, (uint32_t)uid, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t o = 0; o < oc; ++o)
              for (unsigned j = 0; j < ic; ++j)
                if (*ssa_slots[o] == inter[j]) clean = false;
          }
          int32_t ctrls[4] = {ub->control, ub->control2, ub->control3, ub->control4};
          for (unsigned c = 0; c < 4 && clean; ++c)
            for (unsigned j = 0; j < ic; ++j)
              if (ctrls[c] == inter[j]) clean = false;
        }
        if (!clean) continue;
        if (!rem_skip) {
          rem_skip = ssa_temp_zero(s, (size_t)(s->value_count ? s->value_count : 1));
          if (!rem_skip) return false;
        }
        for (unsigned j = 0; j < ic; ++j) rem_skip[inter[j]] = 1;
        rem_sub[rem_count] = id; rem_x[rem_count] = x_id; rem_d[rem_count] = d;
        ++rem_count;
      }
    }
  }
  /* Pre-detect narrow (8/16/32-bit) checked add/sub (and 32-bit checked mul):
     full = ADD/SUB/MUL(x, y); ext = EXT(full, bits, sign);
     CHECK(ext, full, CC_E, GUARD_OVERFLOW) for SIMD overflow-bail vectorization. */
  uint8_t *ovf32_op = NULL;   /* 1 = unsigned checked, 2 = signed checked (on full op id) */
  uint8_t *ovf32_skip = NULL; /* 1 = skip SO_CHECK id (handled by VP_ADDO/VP_SUBO/VP_MULO) */
  if (p->integer && p->bytes <= 4 && !s->ctx->rv64 && !s->ctx->wasm && p->sum_count == 0) {
    uint32_t bits = 8u * p->bytes;
    bool allow_mulo = p->bytes == 4 && (s->ctx->a64 || s->ctx->sse41);
    for (uint32_t b = 0; b < body_count; ++b) {
      SsaBlock *block = &s->blocks[body[b]];
      SSA_FOR_VAL(s, block, id) {
        SsaValue *v = &s->values[id];
        if (v->dead || v->op != SO_CHECK || v->cond != CC_E || ssa_aux(s, v) != GUARD_OVERFLOW ||
            v->a < 0 || v->b < 0)
          continue;
        int32_t ext_id = -1, full_id = -1;
        SsaValue *va = &s->values[v->a], *vb = &s->values[v->b];
        if (va->op == SO_EXT && (uint32_t)ssa_aux(s, va) == bits && va->a == v->b) { ext_id = v->a; full_id = v->b; }
        else if (vb->op == SO_EXT && (uint32_t)ssa_aux(s, vb) == bits && vb->a == v->a) { ext_id = v->b; full_id = v->a; }
        else continue;
        SsaValue *fv = &s->values[full_id];
        bool ok_op = fv->op == SO_ADD || fv->op == SO_SUB || (allow_mulo && fv->op == SO_MUL);
        if (!p->in_loop[fv->block] || fv->cls != SC_INT || !ok_op) continue;
        bool signed_ovf = ssa_aux2(s, &s->values[ext_id]) != 0;
        if (!vp_int_bits_clean(s, fv->a, bits, signed_ovf) || !vp_int_bits_clean(s, fv->b, bits, signed_ovf)) continue;
        if (!ovf32_op) {
          size_t vc = s->value_count ? s->value_count : 1;
          ovf32_op = ssa_temp_zero(s, vc);
          ovf32_skip = ssa_temp_zero(s, vc);
          if (!ovf32_op || !ovf32_skip) return false;
        }
        ovf32_op[full_id] = signed_ovf ? 2u : 1u;
        ovf32_skip[id] = 1u;
      }
    }
  }
  bool seen_store = false;
  for (uint32_t b = 0; b < body_count; ++b) {
    SsaBlock *block = &s->blocks[body[b]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->dead || id == step || id == p->derived || (p->second >= 0 && s->values[id].op == SO_ADD &&
                                     (s->values[id].a == p->primary || s->values[id].a == p->second))) continue;
      if (rem_skip && rem_skip[id]) continue;
      if (ovf32_skip && ovf32_skip[id]) continue;
      if (v->op == SO_CONST) {
        if (v->cls == p->cls && !p->integer) { int32_t op = vp_operand(p, id); if (op < 0) return false; }
        continue; /* integer constants serve the step */
      }
      if (v->op == SO_CHECK && v->a == p->primary && v->cond == CC_B && p->primary_step == 1 && vp_invariant(p, v->b)) {
        uint32_t k = 0;
        while (k < p->length_count && p->lengths[k] != v->b) ++k;
        if (k == p->length_count) {
          if (k == VP_MAX_BASES) return false;
          p->lengths[p->length_count++] = v->b;
        }
        continue;
      }
      if (v->op == SO_LOAD) {
        if (seen_store && (p->u27_guard || p->ovf_bail)) return false;
        int32_t base = vp_base(p, v);
        if (base < 0) return false;
        if (p->base_wbits[base]) {
          uint32_t off = (uint32_t)ssa_aux(s, v);
          int32_t op = vp_known(p, (uint32_t)base, off);
          if (op < 0) {
            uint8_t wb = p->base_wbits[base];
            bool sgn = (ssa_aux2(s, v) & 0x100) != 0;
            uint32_t lop = wb == 32 ? (sgn ? VP_LOAD_S32 : VP_LOAD_U32)
                         : wb == 16 ? (sgn ? VP_LOAD_S16 : VP_LOAD_U16)
                                    : (sgn ? VP_LOAD_S8 : VP_LOAD_U8);
            op = vp_push(p, (VpOp){lop, 0, 0, 0, (uint32_t)base, off});
            if (op < 0) return false;
            p->max_val[op] = UINT64_MAX;
            vp_learn(p, (uint32_t)base, off, op);
          }
          p->map[id] = op + 1;
          continue;
        }
        uint32_t stride = p->strides[base], off = (uint32_t)ssa_aux(s, v);
        int32_t op = vp_known(p, (uint32_t)base, off);
        if (op < 0) {
          /* All fields of a stride-8 or stride-12 element come from the
             same loads, so they are loaded together, in field order. */
          for (uint32_t f = 0; f < stride / p->bytes && (stride > p->bytes || !f); ++f) {
            uint32_t at = stride == p->bytes ? off : p->bytes * f;
            if (vp_known(p, (uint32_t)base, at) >= 0) continue;
            int32_t field = vp_push(p, (VpOp){VP_LOAD, 0, 0, 0, (uint32_t)base, at});
            if (field < 0) return false;
            p->max_val[field] = (UINT64_C(1) << 27) - 1;
            vp_learn(p, (uint32_t)base, at, field);
          }
          op = vp_known(p, (uint32_t)base, off);
          if (op < 0) return false;
        }
        p->map[id] = op + 1;
        continue;
      }
      if (v->op == SO_STORE) {
        seen_store = true;
        int32_t base = vp_base(p, v), x = vp_operand(p, v->c);
        if (base < 0 || x < 0 || vp_push(p, (VpOp){VP_STORE, 0, (uint32_t)x, 0, (uint32_t)base, (uint32_t)ssa_aux(s, v)}) < 0) return false;
        /* A store changes only its own field of this element. */
        vp_learn(p, (uint32_t)base, (uint32_t)ssa_aux(s, v), x);
        continue;
      }
      if (v->op == SO_FCMP && !p->integer && v->a >= 0 && v->b >= 0 &&
          s->values[v->a].cls == p->cls && s->values[v->b].cls == p->cls) {
        unsigned fc = (unsigned)ssa_aux(s, v);
        if (fc > 5) return false;
        int32_t lhs_id = v->a, rhs_id = v->b;
        uint32_t imm = 0;
        if (fc == 0) imm = 0;      /* EQ */
        else if (fc == 1) imm = 4; /* NEQ (unordered) */
        else if (fc == 2) imm = 1; /* LT */
        else if (fc == 3) imm = 2; /* LE */
        else if (fc == 4) { int32_t t = lhs_id; lhs_id = rhs_id; rhs_id = t; imm = 1; } /* GT -> swapped LT */
        else { int32_t t = lhs_id; lhs_id = rhs_id; rhs_id = t; imm = 2; }              /* GE -> swapped LE */
        int32_t x = vp_operand(p, lhs_id), y = vp_operand(p, rhs_id);
        int32_t op = x < 0 || y < 0 ? -1 : vp_push(p, (VpOp){VP_CMP, 0, (uint32_t)x, (uint32_t)y, imm, 0});
        if (op < 0) return false;
        p->map[id] = op + 1;
        continue;
      }
      if (v->op == SO_CMP && p->integer && p->bytes == 4 && v->a >= 0 && v->b >= 0 &&
          s->values[v->a].cls == SC_INT && s->values[v->b].cls == SC_INT) {
        Cond cc = (Cond)v->cond;
        bool signed_cmp = cc == CC_G || cc == CC_L || cc == CC_GE || cc == CC_LE;
        if (cc != CC_E && cc != CC_NE && !signed_cmp) return false;
        if (signed_cmp) {
          /* Require both operands to be 32-bit sign-extended values so low 32-bit signed compare matches. */
          for (int k = 0; k < 2; ++k) {
            SsaValue *ov = &s->values[k ? v->b : v->a];
            bool ok32 = (ov->op == SO_LOAD && ssa_aux2(s, ov) == SSA_MEM(32, 1, 0)) ||
                        (ov->op == SO_EXT && ssa_aux(s, ov) == 32 && ssa_aux2(s, ov) != 0) ||
                        (ov->op == SO_CONST && ssa_aux(s, ov) >= INT32_MIN && ssa_aux(s, ov) <= INT32_MAX);
            if (!ok32) return false;
          }
        }
        int32_t lhs_id = v->a, rhs_id = v->b;
        uint32_t kind = 0, neg = 0; /* kind: 0 = EQ, 1 = GT */
        if (cc == CC_E) { kind = 0; neg = 0; }
        else if (cc == CC_NE) { kind = 0; neg = 1; }
        else if (cc == CC_G) { kind = 1; neg = 0; }
        else if (cc == CC_L) { int32_t t = lhs_id; lhs_id = rhs_id; rhs_id = t; kind = 1; neg = 0; }
        else if (cc == CC_LE) { kind = 1; neg = 1; }
        else { int32_t t = lhs_id; lhs_id = rhs_id; rhs_id = t; kind = 1; neg = 1; } /* GE -> !(rhs > lhs) */
        int32_t x = vp_operand(p, lhs_id), y = vp_operand(p, rhs_id);
        int32_t op = x < 0 || y < 0 ? -1 : vp_push(p, (VpOp){VP_CMP, 0, (uint32_t)x, (uint32_t)y, kind, neg});
        if (op < 0) return false;
        p->map[id] = op + 1;
        continue;
      }
      if (v->op == SO_SELECT && v->a >= 0 && v->b >= 0 && v->c >= 0 && p->map[v->a] > 0 &&
          p->ops[p->map[v->a] - 1].op == VP_CMP) {
        int32_t mask_op = p->map[v->a] - 1;
        bool neg = p->ops[mask_op].off != 0;
        /* Check conditional reduction: sum_next = select(cond, sum +/- term, sum) or reversed. */
        int32_t sum = -1;
        for (uint32_t r = 0; r < p->sum_count; ++r) {
          SsaValue *sn = &s->values[p->sum_next[r]];
          if (p->sum_next[r] == id || (sn->op == SO_EXT && sn->a == id)) sum = (int32_t)r;
        }
        if (sum >= 0) {
          int32_t sphi = p->sums[sum];
          int32_t t_id = neg ? v->c : v->b, f_id = neg ? v->b : v->c;
          bool update_on_true = (f_id == sphi);
          int32_t upd_id = update_on_true ? t_id : (t_id == sphi ? f_id : -1);
          if (upd_id < 0) return false;
          SsaValue *uv = &s->values[upd_id];
          if (p->integer && p->bytes == 4 && uv->op == SO_EXT && ssa_aux(s, uv) == 32) uv = &s->values[uv->a];
          bool is_sub = false;
          uint32_t rkind = 0;
          int32_t term_id = -1;
          if (!p->integer && (uv->op == SO_FADD || uv->op == SO_FSUB) && uv->cls == p->cls) {
            is_sub = uv->op == SO_FSUB;
            term_id = uv->a == sphi ? uv->b : (uv->op == SO_FADD && uv->b == sphi ? uv->a : -1);
          } else if (p->integer && vp_is_int_red_op(uv->op) && uv->cls == SC_INT) {
            is_sub = uv->op == SO_SUB;
            rkind = uv->op == SO_XOR ? 1u : uv->op == SO_OR ? 2u : uv->op == SO_AND ? 3u : 0u;
            term_id = uv->a == sphi ? uv->b : (uv->op != SO_SUB && uv->b == sphi ? uv->a : -1);
          }
          int32_t term = vp_operand(p, term_id);
          if (term < 0) return false;
          /* Exact identity: -0.0 for fadd, +0.0 for fsub, ~0 for int AND, 0 for int ADD/SUB/XOR/OR. */
          uint64_t ident = (!p->integer && !is_sub)
                               ? (p->bytes == 8 ? UINT64_C(0x8000000000000000) : UINT64_C(0x80000000))
                               : (p->integer && rkind == 3u) ? UINT64_MAX : 0;
          int32_t zop = vp_const_u64(p, ident);
          if (zop < 0) return false;
          int32_t sel = vp_push(p, (VpOp){VP_SELECT, 0,
                                          (uint32_t)(update_on_true ? term : zop),
                                          (uint32_t)(update_on_true ? zop : term),
                                          0, (uint32_t)mask_op});
          if (sel < 0) return false;
          uint32_t flags = (uint32_t)is_sub | (rkind << 2);
          if (p->integer && p->bytes == 4) {
            SsaValue *sn_ext = &s->values[p->sum_next[sum]];
            if (sn_ext->op == SO_SELECT) {
              int32_t arm = update_on_true ? t_id : f_id;
              if (arm >= 0 && s->values[arm].op == SO_EXT) sn_ext = &s->values[arm];
            }
            bool zero_extend = sn_ext->op == SO_EXT && !ssa_aux2(s, sn_ext);
            flags |= (uint32_t)zero_extend << 1;
          }
          if (vp_push(p, (VpOp){VP_SUM, 0, (uint32_t)sel, 0, (uint32_t)sum, flags}) < 0) return false;
          continue;
        }
        if (v->cls != p->cls) return false;
        int32_t t_id = neg ? v->c : v->b, f_id = neg ? v->b : v->c;
        int32_t x = vp_operand(p, t_id), y = vp_operand(p, f_id);
        int32_t op = x < 0 || y < 0 ? -1 : vp_push(p, (VpOp){VP_SELECT, 0, (uint32_t)x, (uint32_t)y, 0, (uint32_t)mask_op});
        if (op < 0) return false;
        p->map[id] = op + 1;
        continue;
      }
      if ((v->op == SO_FADD || v->op == SO_FSUB) && v->cls == p->cls) {
        /* Skip if this add/sub is only consumed by a conditional sum select. */
        bool cond_sum = false;
        for (uint32_t r = 0; r < p->sum_count; ++r) {
          SsaValue *sn = &s->values[p->sum_next[r]];
          if (sn->op == SO_SELECT && (sn->b == id || sn->c == id)) cond_sum = true;
        }
        if (cond_sum) continue;
        int32_t sum = -1;
        for (uint32_t r = 0; r < p->sum_count; ++r)
          if (p->sum_next[r] == id) sum = (int32_t)r;
        if (sum >= 0) {
          int32_t term = v->a == p->sums[sum] ? v->b : v->op == SO_FADD && v->b == p->sums[sum] ? v->a : -1;
          int32_t x = vp_operand(p, term);
          if (x < 0 || vp_push(p, (VpOp){VP_SUM, 0, (uint32_t)x, 0, (uint32_t)sum, v->op == SO_FSUB}) < 0) return false;
          continue;
        }
      }
      if (v->op == SO_ITOF && v->cls == SC_F32 && p->cls == SC_F32 && v->a == p->primary && p->index == p->primary && p->primary_step == 1) {
        /* f32(i) for four lanes: i + {0, 1, 2, 3}, converted while i < 2^31
           so the conversion is exact and matches the scalar one. */
        int32_t lanes = -1;
        for (uint32_t j = 0; j < p->op_count; ++j) if (p->ops[j].op == VP_LANES) lanes = (int32_t)j;
        if (lanes < 0) lanes = vp_push(p, (VpOp){VP_LANES, 0, 0, 0, 0, 0});
        int32_t op = lanes < 0 ? -1 : vp_push(p, (VpOp){VP_INDEX, 0, (uint32_t)lanes, 0, 0, 0});
        if (op < 0) return false;
        p->map[id] = op + 1;
        continue;
      }
      if (p->integer && p->bytes == 8 && v->op == SO_EXT) {
        /* Redundant narrow->64 extension of an already widened 8/16/32-bit load. */
        if (v->a >= 0 && p->map[v->a] > 0) {
          uint32_t src_op = p->ops[p->map[v->a] - 1].op;
          uint32_t ebits = (uint32_t)ssa_aux(s, v);
          bool ext_signed = ssa_aux2(s, v) != 0;
          bool match = (ebits == 32 && ((src_op == VP_LOAD_S32 && ext_signed) || (src_op == VP_LOAD_U32 && !ext_signed))) ||
                       (ebits == 16 && ((src_op == VP_LOAD_S16 && ext_signed) || (src_op == VP_LOAD_U16 && !ext_signed))) ||
                       (ebits == 8 && ((src_op == VP_LOAD_S8 && ext_signed) || (src_op == VP_LOAD_U8 && !ext_signed)));
          if (match) {
            p->map[id] = p->map[v->a];
            continue;
          }
        }
        return false;
      }
      if (p->integer && p->bytes <= 4 && v->op == SO_EXT && (uint32_t)ssa_aux(s, v) == 8u * p->bytes && v->cls == SC_INT) {
        /* Lanes hold the low 8/16/32 bits: extension changes nothing in them. */
        int32_t x = -1;
        for (uint32_t r = 0; r < p->sum_count; ++r) {
          SsaValue *sn = &s->values[p->sum_next[r]];
          if (p->sum_next[r] == id || (sn->op == SO_SELECT && (sn->b == id || sn->c == id))) x = -2;
        }
        if (x == -2) continue;
        x = vp_operand(p, v->a);
        if (x < 0) return false;
        p->map[id] = x + 1;
        continue;
      }
      if (p->integer && vp_is_int_red_or_checked_op(v->op) && v->cls == SC_INT) {
        bool cond_sum = false;
        for (uint32_t r = 0; r < p->sum_count; ++r) {
          SsaValue *sn = &s->values[p->sum_next[r]];
          if (sn->op == SO_EXT && sn->a >= 0) sn = &s->values[sn->a];
          if (sn->op == SO_SELECT) {
            int32_t ob = sn->b, oc = sn->c;
            if (ob >= 0 && s->values[ob].op == SO_EXT && s->values[ob].a >= 0) ob = s->values[ob].a;
            if (oc >= 0 && s->values[oc].op == SO_EXT && s->values[oc].a >= 0) oc = s->values[oc].a;
            if (ob == id || oc == id) cond_sum = true;
          }
        }
        if (cond_sum) continue;
        int32_t sum = -1;
        for (uint32_t r = 0; r < p->sum_count; ++r) {
          SsaValue *next = &s->values[p->sum_next[r]];
          if (p->sum_next[r] == id || (next->op == SO_EXT && next->a == id)) sum = (int32_t)r;
        }
        if (sum >= 0) {
          bool checked_red = (v->op == SO_ADDO || v->op == SO_SUBO);
          int32_t term = v->a == p->sums[sum] ? v->b : (v->op != SO_SUB && v->op != SO_SUBO) && v->b == p->sums[sum] ? v->a : -1;
          int32_t x = vp_operand(p, term);
          if (x < 0) return false;
          uint32_t flags = vp_int_red_flags(v->op, p->bytes == 4 && s->values[p->sum_next[sum]].op == SO_EXT && !ssa_aux2(s, &s->values[p->sum_next[sum]]));
          if (checked_red) {
            /* Checked 64-bit reduction of widened <=32-bit loads: O(1) pre-loop guard
               (N_vec < 2^30 and init_sum in safe range) proves zero overflow possible. */
            bool is_signed = ssa_aux2(s, v) != 0;
            uint32_t xop = p->ops[x].op;
            if (p->bytes != 8 || s->ctx->rv64 || s->ctx->wasm) return false;
            if (is_signed) {
              if (!vp_is_wload(xop)) return false;
              flags |= 16u;
            } else {
              if (v->op != SO_ADDO || !vp_is_wload_unsigned(xop)) return false;
              flags |= 32u;
            }
            p->w32_sum_guard = true;
          }
          if (vp_push(p, (VpOp){VP_SUM, 0, (uint32_t)x, 0, (uint32_t)sum, flags}) < 0) return false;
          continue;
        }
      }
      if (p->integer) {
        /* Matched signed `x % const_d` in AVX2 64-bit integer loop. */
        if (rem_count) {
          unsigned rm = 0;
          while (rm < rem_count && rem_sub[rm] != id) ++rm;
          if (rm < rem_count) {
            int32_t x = vp_operand(p, rem_x[rm]);
            uint64_t d = rem_d[rm], m32 = 0; unsigned sh32 = 0;
            if (x < 0 || p->max_val[x] > UINT64_C(0x7fffffff) || !vp_magic31(d, &m32, &sh32)) return false;
            int32_t mc = vp_const_u64(p, m32), dc = vp_const_u64(p, d);
            int32_t op = mc < 0 || dc < 0 ? -1 : vp_push(p, (VpOp){VP_SREM_C, 0, (uint32_t)x, (uint32_t)mc, (uint32_t)dc, 32u + sh32});
            if (op < 0) return false;
            p->max_val[op] = d - 1;
            p->u27_guard = true;
            p->map[id] = op + 1;
            continue;
          }
        }
        /* Element-wise checked 64-bit add/sub (VP_ADDO/VP_SUBO) with SIMD overflow bail before stores. */
        if (p->bytes == 8 && v->cls == SC_INT && (v->op == SO_ADDO || v->op == SO_SUBO) &&
            !seen_store && p->sum_count == 0 && !s->ctx->rv64 && !s->ctx->wasm && !rem_count) {
          bool signed_ovf = ssa_aux2(s, v) != 0;
          int32_t x = vp_operand(p, v->a), y = vp_operand(p, v->b);
          if (x < 0 || y < 0) return false;
          /* Prefer u27_guard path only if AVX2 signed addo with u27 operands is already needed by mul/rem. */
          uint32_t okind = v->op == SO_ADDO ? VP_ADDO : VP_SUBO;
          int32_t op = vp_push(p, (VpOp){okind, 0, (uint32_t)x, (uint32_t)y, 0, (uint32_t)signed_ovf});
          if (op < 0) return false;
          p->max_val[op] = UINT64_MAX;
          p->ovf_bail = true;
          p->map[id] = op + 1;
          continue;
        }
        /* Element-wise checked 8/16/32-bit add/sub/mul matched by ovf32_op pre-scan. */
        if (ovf32_op && ovf32_op[id]) {
          if (seen_store || p->sum_count != 0) return false;
          int32_t x = vp_operand(p, v->a), y = vp_operand(p, v->b);
          if (x < 0 || y < 0) return false;
          uint32_t okind = v->op == SO_ADD ? VP_ADDO : v->op == SO_SUB ? VP_SUBO : VP_MULO;
          uint32_t signed_ovf = ovf32_op[id] == 2u ? 1u : 0u;
          int32_t op = vp_push(p, (VpOp){okind, 0, (uint32_t)x, (uint32_t)y, 0, signed_ovf});
          if (op < 0) return false;
          p->max_val[op] = UINT64_MAX;
          p->ovf_bail = true;
          p->map[id] = op + 1;
          continue;
        }
        if (allow_avx2_i64 && v->cls == SC_INT && (v->op == SO_ADDO || v->op == SO_MULO || v->op == SO_MUL)) {
          if ((v->op == SO_ADDO || v->op == SO_MULO) && !ssa_aux2(s, v)) return false; /* signed checked only */
          int32_t x = vp_operand(p, v->a), y = vp_operand(p, v->b);
          if (x < 0 || y < 0) return false;
          uint64_t mx = p->max_val[x], my = p->max_val[y];
          if (mx > UINT64_C(0x7fffffff) || my > UINT64_C(0x7fffffff)) return false;
          uint64_t mres = 0;
          uint32_t ik = 0;
          if (v->op == SO_ADDO) {
            if (mx + my > UINT64_C(0x7fffffff)) return false;
            mres = mx + my; ik = VP_ADD;
          } else {
            if (my && mx > UINT64_C(0x7fffffff) / my) return false;
            mres = mx * my; ik = VP_MUL32;
          }
          int32_t op = vp_push(p, (VpOp){ik, 0, (uint32_t)x, (uint32_t)y, 0, 0});
          if (op < 0) return false;
          p->max_val[op] = mres;
          p->u27_guard = true;
          p->map[id] = op + 1;
          continue;
        }
        if ((v->op == SO_SHL || v->op == SO_SHR || v->op == SO_SAR) && v->cls == SC_INT) {
          uint64_t sh = 0;
          if (!ssa_is_const(s, v->b, &sh) || sh >= (uint64_t)(8u * p->bytes)) return false;
          if (p->bytes == 1 && !s->ctx->a64) return false;
          if (v->op == SO_SAR && p->bytes == 8 && !s->ctx->a64 && !s->ctx->wasm) return false;
          if (p->bytes <= 4 && v->op == SO_SHR && !vp_int_bits_clean(s, v->a, 8u * p->bytes, false)) return false;
          if (p->bytes <= 4 && v->op == SO_SAR && !vp_int_bits_clean(s, v->a, 8u * p->bytes, true)) return false;
          int32_t x = vp_operand(p, v->a);
          uint32_t sk = v->op == SO_SHL ? VP_SHL : v->op == SO_SHR ? VP_SHR : VP_SAR;
          int32_t op = x < 0 ? -1 : vp_push(p, (VpOp){sk, 0, (uint32_t)x, 0, 0, (uint32_t)sh});
          if (op < 0) return false;
          p->max_val[op] = UINT64_MAX;
          p->map[id] = op + 1;
          continue;
        }
        uint32_t ikind = v->cls != SC_INT ? 0 : v->op == SO_ADD ? VP_ADD : v->op == SO_SUB ? VP_SUB :
                         v->op == SO_MUL && ((p->bytes == 2 && !s->ctx->rv64 && !s->ctx->wasm) ||
                                             (p->bytes == 4 && (s->ctx->a64 || s->ctx->sse41 || s->ctx->wasm)) ||
                                             (p->bytes == 8 && s->ctx->wasm)) ? VP_MUL :
                         v->op == SO_AND ? VP_AND : v->op == SO_OR ? VP_OR : v->op == SO_XOR ? VP_XOR : 0;
        if (!ikind) return false;
        int32_t x = vp_operand(p, v->a), y = vp_operand(p, v->b);
        int32_t op = x < 0 || y < 0 ? -1 : vp_push(p, (VpOp){ikind, 0, (uint32_t)x, (uint32_t)y, 0, 0});
        if (op < 0) return false;
        if (ikind == VP_ADD && p->max_val[x] <= UINT64_C(0x7fffffff) && p->max_val[y] <= UINT64_C(0x7fffffff) &&
            p->max_val[x] + p->max_val[y] <= UINT64_C(0x7fffffff))
          p->max_val[op] = p->max_val[x] + p->max_val[y];
        else
          p->max_val[op] = UINT64_MAX;
        p->map[id] = op + 1;
        continue;
      }
      if (v->cls == p->cls && (v->op == SO_FNEG || (v->op == SO_MATH && ssa_aux(s, v) == (int64_t)DYN_MATH_INTRINSIC_SQRT))) {
        int32_t x = vp_operand(p, v->a);
        uint32_t ukind = v->op == SO_FNEG ? VP_FNEG : VP_SQRT;
        int32_t op = x < 0 ? -1 : vp_push(p, (VpOp){ukind, 0, (uint32_t)x, 0, 0, 0});
        if (op < 0) return false;
        p->map[id] = op + 1;
        continue;
      }
      uint32_t kind = v->cls != p->cls ? 0 : v->op == SO_FADD ? VP_ADD : v->op == SO_FSUB ? VP_SUB :
                      v->op == SO_FMUL ? VP_MUL : v->op == SO_FDIV ? VP_DIV : 0;
      if (!kind) return false;
      int32_t x = vp_operand(p, v->a), y = vp_operand(p, v->b);
      int32_t op = x < 0 || y < 0 ? -1 : vp_push(p, (VpOp){kind, 0, (uint32_t)x, (uint32_t)y, 0, 0});
      if (op < 0) return false;
      p->map[id] = op + 1;
    }
  }
  return true;
}
/* Stride-8 stores interleave both fields at once: each field-0 store meets
   the field-1 store of the same array with no access to it between. Stride
   12 stores all three fields in one group the same way. */
static bool vp_group_stores(Vp *p) {
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *a = &p->ops[i];
    if (a->op != VP_STORE || p->strides[a->base] != 3 * p->bytes) continue;
    uint32_t field[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX}, at[3] = {0}, j = i;
    unsigned seen = 0;
    for (; j < p->op_count && seen < 3; ++j) {
      VpOp *b = &p->ops[j];
      if (b->op == VP_LOAD && b->base == a->base) return false;
      if (b->op != VP_STORE || b->base != a->base) continue;
      uint32_t f = b->off / p->bytes;
      if (field[f] != UINT32_MAX) return false;
      field[f] = b->x; at[f] = j; ++seen;
    }
    if (seen != 3) return false;
    uint32_t end = at[0] > at[1] ? at[0] : at[1];
    if (at[2] > end) end = at[2];
    for (unsigned f = 0; f < 3; ++f) if (at[f] != end) p->ops[at[f]].op = 0;
    p->ops[end] = (VpOp){VP_STORE3, 0, field[0], field[1], a->base, field[2]};
  }
  return true;
}
static bool vp_pair_stores(Vp *p) {
  if (!vp_group_stores(p)) return false;
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *a = &p->ops[i];
    if (a->op != VP_STORE || p->strides[a->base] != 2 * p->bytes) continue;
    uint32_t j = i + 1;
    for (; j < p->op_count; ++j) {
      VpOp *b = &p->ops[j];
      if ((b->op == VP_LOAD || b->op == VP_STORE) && b->base == a->base) break;
    }
    if (j == p->op_count || p->ops[j].op != VP_STORE || p->ops[j].off == a->off) return false;
    VpOp *b = &p->ops[j];
    uint32_t first = a->off ? b->x : a->x, second = a->off ? a->x : b->x;
    *b = (VpOp){VP_STORE2, 0, first, second, a->base, 0};
    a->op = 0;
  }
  return true;
}
/* Registers xmm0-13: constants, broadcasts and sums for the whole loop, the
   rest freed after their last use. */
static bool vp_registers(Vp *p) {
  uint32_t last[VP_MAX_OPS] = {0};
  bool needed[VP_MAX_OPS] = {0};
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *o = &p->ops[i];
    bool two = (o->op >= VP_ADD && o->op <= VP_DIV) || (o->op >= VP_AND && o->op <= VP_XOR) ||
               o->op == VP_MUL32 || o->op == VP_CMP || o->op == VP_SELECT ||
               o->op == VP_ADDO || o->op == VP_SUBO || o->op == VP_MULO;
    bool one = (o->op >= VP_SHL && o->op <= VP_SQRT);
    if (o->op == VP_STORE || o->op == VP_STORE2 || o->op == VP_STORE3 || o->op == VP_SUM || o->op == VP_SREM_C || two || one) needed[o->x] = true;
    if (o->op == VP_STORE2 || o->op == VP_STORE3 || o->op == VP_SREM_C || two) needed[o->y] = true;
    if (o->op == VP_STORE3 || o->op == VP_SELECT) needed[o->off] = true;
    if (o->op == VP_SREM_C) needed[o->base] = true;
  }
  /* A three-field group loads together, so its unused fields stay. */
  for (uint32_t i = 0; i < p->op_count; ++i)
    if ((p->ops[i].op == VP_LOAD || vp_is_wload(p->ops[i].op)) &&
        !needed[i] && p->strides[p->ops[i].base] != 3 * p->bytes)
      p->ops[i].op = 0;
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *o = &p->ops[i];
    if (!o->op) continue;
    bool two = (o->op >= VP_ADD && o->op <= VP_DIV) || (o->op >= VP_AND && o->op <= VP_XOR) ||
               o->op == VP_MUL32 || o->op == VP_CMP || o->op == VP_SELECT ||
               o->op == VP_ADDO || o->op == VP_SUBO || o->op == VP_MULO;
    bool one = (o->op >= VP_SHL && o->op <= VP_SQRT);
    if (o->op == VP_STORE || o->op == VP_STORE2 || o->op == VP_STORE3 || o->op == VP_SUM || o->op == VP_SREM_C || two || one) last[o->x] = i;
    if (o->op == VP_STORE2 || o->op == VP_STORE3 || o->op == VP_SREM_C || two) last[o->y] = i;
    if (o->op == VP_STORE3 || o->op == VP_SELECT) last[o->off] = i;
    if (o->op == VP_SREM_C) last[o->base] = i;
  }
  bool used[VP_TEMP] = {0};
  uint32_t sum_regs[VP_MAX_SUMS];
  for (uint32_t r = 0; r < p->sum_count; ++r) {
    uint32_t reg = 0;
    while (reg < VP_TEMP && used[reg]) ++reg;
    if (reg == VP_TEMP) return false;
    used[reg] = true; sum_regs[r] = reg;
  }
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *o = &p->ops[i];
    if (o->op != VP_CONST && o->op != VP_BCAST && o->op != VP_LANES) continue;
    uint32_t reg = 0;
    while (reg < VP_TEMP && used[reg]) ++reg;
    if (reg == VP_TEMP) return false;
    used[reg] = true; o->dst = reg;
  }
  for (uint32_t i = 0; i < p->op_count; ++i) {
    VpOp *o = &p->ops[i];
    if (!o->op || o->op == VP_CONST || o->op == VP_BCAST || o->op == VP_LANES) continue;
    if (o->op == VP_SUM) { o->dst = sum_regs[o->base]; }
    bool two = (o->op >= VP_ADD && o->op <= VP_DIV) || (o->op >= VP_AND && o->op <= VP_XOR) ||
               o->op == VP_MUL32 || o->op == VP_CMP || o->op == VP_SELECT ||
               o->op == VP_ADDO || o->op == VP_SUBO || o->op == VP_MULO;
    bool one = (o->op >= VP_SHL && o->op <= VP_SQRT);
    bool keep_inputs = (o->op == VP_ADDO || o->op == VP_SUBO || o->op == VP_MULO);
    uint32_t prefer = UINT32_MAX, avoid = UINT32_MAX, avoid2 = UINT32_MAX;
    if (o->op == VP_STORE || o->op == VP_STORE2 || o->op == VP_STORE3 || o->op == VP_SUM || o->op == VP_SREM_C || two || one) {
      VpOp *x = &p->ops[o->x];
      if (keep_inputs) avoid2 = x->dst;
      if (last[o->x] == i && x->op != VP_CONST && x->op != VP_BCAST) {
        used[x->dst] = false;
        if (!keep_inputs) prefer = x->dst;
      }
    }
    if (o->op == VP_STORE2 || o->op == VP_STORE3 || two) {
      VpOp *y = &p->ops[o->y];
      avoid = y->dst;
      if (last[o->y] == i && o->y != o->x && y->op != VP_CONST && y->op != VP_BCAST) used[y->dst] = false;
    }
    if (o->op == VP_STORE3 || o->op == VP_SELECT) {
      VpOp *z = &p->ops[o->off];
      if (last[o->off] == i && o->off != o->x && o->off != o->y && z->op != VP_CONST && z->op != VP_BCAST) used[z->dst] = false;
    }
    if (o->op == VP_LOAD || vp_is_wload(o->op) || o->op == VP_INDEX || o->op == VP_SREM_C || two || one) {
      uint32_t reg = prefer != UINT32_MAX && !used[prefer] ? prefer : 0;
      if (reg != prefer) while (reg < VP_TEMP && (used[reg] || reg == avoid || reg == avoid2)) ++reg;
      if (reg == VP_TEMP) return false;
      used[reg] = true; o->dst = reg;
    }
  }
  return true;
}
bool ssa_vloops(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->no_float) return false; /* SIMD lowering */
  BackendContext *ctx = s->ctx;
  if (!ctx->vectorize || ctx->rv64 || ctx->rv32 || ctx->t32) return false;
  bool changed = false;
  bool *in_loop = ssa_temp_zero(s, (size_t)(s->block_count + n + 1) * (sizeof(bool)));
  int32_t *map = ssa_temp_zero(s, (size_t)(s->value_count ? s->value_count : 1) * (sizeof(int32_t)));
  uint32_t *body = ssa_temp(s, (s->block_count ? s->block_count : 1) * sizeof(uint32_t));
  if (!in_loop || !map || !body) { ssa_out_of_memory(s); return false; }
  uint32_t value_limit = s->value_count;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t h = order[i];
    SsaBlock *head = &s->blocks[h];
    if (head->kind != SB_IF || head->preds.count != 2 || head->control < 0) continue;
    SsaValue *test = &s->values[head->control];
    if (test->op != SO_CMP || test->cond != CC_AE || test->a < 0 || s->values[test->a].op != SO_PHI ||
        s->values[test->a].block != h) continue;
    /* The body: single-entry plain blocks from the stay edge back to the head. */
    uint32_t body_count = 0, at = head->succ[1], latch = UINT32_MAX;
    bool shape = true;
    while (shape) {
      SsaBlock *b = &s->blocks[at];
      if (b->kind != SB_PLAIN || b->preds.count != 1 || body_count == s->block_count) { shape = false; break; }
      body[body_count++] = at;
      if (b->succ[0] == h) { latch = at; break; }
      at = b->succ[0];
    }
    if (!shape || latch == UINT32_MAX) continue;
    uint32_t outside = head->preds.items[0] == latch ? 1 : 0, inside = 1 - outside;
    if (head->preds.items[inside] != latch) continue;
    uint32_t pre = head->preds.items[outside];
    SsaBlock *preheader = &s->blocks[pre];
    if (preheader->kind != SB_PLAIN && preheader->kind != SB_IF) continue;
    if (preheader->kind == SB_PLAIN && preheader->succ[0] != h) continue;
    if (preheader->kind == SB_IF && preheader->succ[0] != h && preheader->succ[1] != h) continue;
    memset(in_loop, 0, s->block_count * sizeof(bool));
    in_loop[h] = true;
    for (uint32_t b = 0; b < body_count; ++b) in_loop[body[b]] = true;
    Vp p = {.s = s, .in_loop = in_loop, .index = test->a, .primary = test->a, .second = -1, .derived = -1, .map = map};
    if (!vp_invariant(&p, test->b)) continue;
    /* Phis: the index stepping by one, and sums. */
    int32_t step = -1, second_step = -1;
    bool ok = true;
    SSA_FOR_VAL(s, head, id) {
      if (!ok) break;
      SsaValue *v = &s->values[id];
      if (v->dead || id == head->control) continue;
      if (v->op != SO_PHI || ssa_val_count(s, v) != 2) { ok = false; break; }
      int32_t next = (int32_t)s->lists[ssa_val_list(s, v) + inside];
      SsaValue *w = &s->values[next];
      uint64_t by = 0;
      bool counter = v->cls == SC_INT && w->op == SO_ADD && w->a == id && ssa_is_const(s, w->b, &by) &&
                     by >= 1 && by <= 24 && in_loop[w->block]; /* lanes * step fits an imm8 */
      if (id == p.primary) {
        ok = counter;
        p.primary_step = by;
        step = next;
      } else if (counter && p.second < 0) {
        p.second = id; p.second_step = by; second_step = next;
      } else if ((v->cls == SC_F32 || v->cls == SC_F64) && p.sum_count < VP_MAX_SUMS && in_loop[w->block] &&
                 (w->op == SO_FADD || w->op == SO_FSUB ||
                  (w->op == SO_SELECT && (w->b == id || w->c == id)))) {
        p.sums[p.sum_count] = id; p.sum_next[p.sum_count++] = next;
      } else if (v->cls == SC_INT && p.sum_count < VP_MAX_SUMS && in_loop[w->block] &&
                 ((w->op == SO_EXT && ssa_aux(s, w) == 32 && w->a >= 0 &&
                   (vp_int_red_uses_phi(&s->values[w->a], id) ||
                    (s->values[w->a].op == SO_SELECT && (s->values[w->a].b == id || s->values[w->a].c == id)))) ||
                  vp_int_red_uses_phi(w, id) ||
                  (w->op == SO_SELECT && (w->b == id || w->c == id)))) {
        /* A 32-bit or 64-bit wrapping sum/sub or bitwise xor/or/and reduction (unconditional or masked). */
        p.sums[p.sum_count] = id; p.sum_next[p.sum_count++] = next;
      } else ok = false;
    }
    if (!ok || step < 0) continue;
    /* Memory goes through one of the two counters. */
    p.index = -1;
    for (uint32_t b = 0; b < body_count && ok; ++b) {
      SsaBlock *block = &s->blocks[body[b]];
      SSA_FOR_VAL(s, block, vid) {
        if (!ok) break;
        SsaValue *v = &s->values[vid];
        if (v->dead || (v->op != SO_LOAD && v->op != SO_STORE)) continue;
        if (p.index < 0) {
          p.index = v->b;
          SsaValue *d = v->b >= 0 ? &s->values[v->b] : NULL;
          uint64_t c = 0;
          if (d && in_loop[d->block] && d->a == p.primary && ssa_is_const(s, d->b, &c) &&
              ((d->op == SO_SHL && c < 6) || (d->op == SO_MUL && c >= 1 && c <= 32))) {
            p.derived = v->b; p.factor = d->op == SO_SHL ? UINT64_C(1) << c : c;
          }
        }
        ok = v->b == p.index && (v->b == p.primary || v->b == p.second || v->b == p.derived);
      }
    }
    if (!ok || p.index < 0) continue;
    p.step = p.index == p.primary ? p.primary_step : p.index == p.derived ? p.primary_step * p.factor : p.second_step;
    if (p.step > 24) continue;
    /* The lane type: the first memory access's. */
    p.cls = SC_NONE;
    uint32_t int_bytes = 0;
    for (uint32_t b = 0; b < body_count && p.cls == SC_NONE; ++b) {
      SsaBlock *block = &s->blocks[body[b]];
      SSA_FOR_VAL(s, block, vid) {
        SsaValue *v = &s->values[vid];
        if (v->dead || (v->op != SO_LOAD && v->op != SO_STORE)) continue;
        int64_t m = ssa_aux2(s, v);
        int64_t mi = m & ~(int64_t)0x100;
        if (m == SSA_MEM(32, 0, 1)) p.cls = SC_F32;
        else if (m == SSA_MEM(64, 0, 1)) p.cls = SC_F64;
        else if (mi == SSA_MEM(8, 0, 0)) { p.cls = SC_INT; int_bytes = 1; }
        else if (mi == SSA_MEM(16, 0, 0)) { p.cls = SC_INT; int_bytes = 2; }
        else if (mi == SSA_MEM(32, 0, 0)) { p.cls = SC_INT; int_bytes = 4; }
        else if (mi == SSA_MEM(64, 0, 0)) { p.cls = SC_INT; int_bytes = 8; }
        break;
      }
    }
    if (p.cls == SC_NONE) continue;
    /* Widening 8/16/32-bit loads into 64-bit integer reductions (e.g. sum_i64 += a_u8[i]):
       promote lane width to 64-bit when every integer reduction is 64-bit (no SO_EXT 32)
       and no narrow store is present in the loop. */
    if (p.cls == SC_INT && int_bytes > 0 && int_bytes < 8 && p.sum_count > 0 && !ctx->rv64 && !ctx->wasm) {
      bool all_wide_sums = true, has_narrow_store = false;
      for (uint32_t r = 0; r < p.sum_count; ++r) {
        SsaValue *sn = &s->values[p.sum_next[r]];
        bool has_ext32 = (sn->op == SO_EXT && ssa_aux(s, sn) == 32);
        if (!has_ext32 && sn->op == SO_SELECT) {
          int32_t arm = sn->b == p.sums[r] ? sn->c : sn->b;
          has_ext32 = (arm >= 0 && s->values[arm].op == SO_EXT && ssa_aux(s, &s->values[arm]) == 32);
        }
        if (has_ext32) all_wide_sums = false;
      }
      for (uint32_t b = 0; b < body_count && !has_narrow_store; ++b) {
        SSA_FOR_VAL(s, &s->blocks[body[b]], vid) {
          SsaValue *v = &s->values[vid];
          if (!v->dead && v->op == SO_STORE) {
            int64_t mi = ssa_aux2(s, v) & ~(int64_t)0x100;
            if (mi == SSA_MEM(8, 0, 0) || mi == SSA_MEM(16, 0, 0) || mi == SSA_MEM(32, 0, 0))
              has_narrow_store = true;
          }
        }
      }
      if (all_wide_sums && !has_narrow_store) int_bytes = 8;
    }
    p.bytes = p.cls == SC_F64 ? 8 : p.cls == SC_F32 ? 4 : int_bytes;
    p.integer = p.cls == SC_INT;
    if (p.bytes < 4 && (p.sum_count > 0 || ctx->rv64 || ctx->wasm)) continue;
    bool wide_int = p.integer && p.bytes == 8;
    for (uint32_t r = 0; r < p.sum_count; ++r) {
      ok &= s->values[p.sums[r]].cls == p.cls;
      if (ok && p.integer) {
        /* Ensure reduction width matches lane width: 32-bit sums must have SO_EXT 32; 64-bit sums must not. */
        SsaValue *sn = &s->values[p.sum_next[r]];
        bool has_ext32 = (sn->op == SO_EXT && ssa_aux(s, sn) == 32);
        if (!has_ext32 && sn->op == SO_SELECT) {
          int32_t arm = sn->b == p.sums[r] ? sn->c : sn->b;
          has_ext32 = (arm >= 0 && s->values[arm].op == SO_EXT && ssa_aux(s, &s->values[arm]) == 32);
        }
        if (wide_int ? has_ext32 : !has_ext32) ok = false;
      }
    }
    if (!ok) continue;
    for (uint32_t j = 0; j < value_limit; ++j) map[j] = 0;
    if (!vp_body(&p, body, body_count, p.index == p.second ? second_step : step) || !vp_pair_stores(&p)) continue;
    /* The index feeds only addresses, its step and the test; a sum feeds only
       its own addition. */
    for (uint32_t b = 0; b < body_count && ok; ++b) {
      SsaBlock *block = &s->blocks[body[b]];
      SSA_FOR_VAL(s, block, self) {
        if (!ok) break;
        SsaValue *v = &s->values[self];
        if (v->dead) continue;
        int32_t operands[3] = {v->a, v->b, v->c};
        for (unsigned j = 0; j < 3; ++j) {
          if (operands[j] < 0) continue;
          bool address = j == 1 && (v->op == SO_LOAD || v->op == SO_STORE) && operands[j] == p.index;
          if (operands[j] == p.primary && !address && !(j == 0 && (v->op == SO_CHECK || v->op == SO_ITOF)) &&
              self != step && self != p.derived) ok = false;
          if (p.second >= 0 && operands[j] == p.second && !address && self != second_step) ok = false;
          for (uint32_t r = 0; r < p.sum_count; ++r) {
            if (operands[j] != p.sums[r]) continue;
            SsaValue *sn = &s->values[p.sum_next[r]];
            bool ok_sum_use = self == p.sum_next[r] || self == sn->a;
            if (!ok_sum_use && sn->op == SO_SELECT) {
              int32_t arm = sn->b == p.sums[r] ? sn->c : sn->b;
              if (arm == self || (arm >= 0 && s->values[arm].op == SO_EXT && s->values[arm].a == self))
                ok_sum_use = true;
            }
            if (!ok_sum_use && sn->op == SO_EXT && sn->a >= 0 && s->values[sn->a].op == SO_SELECT) {
              SsaValue *sel = &s->values[sn->a];
              int32_t arm = sel->b == p.sums[r] ? sel->c : sel->b;
              if (arm == self) ok_sum_use = true;
            }
            if (!ok_sum_use) ok = false;
          }
        }
      }
    }
    bool any_work = false;
    for (uint32_t j = 0; j < p.op_count; ++j) any_work |= p.ops[j].op >= VP_ADD;
    /* The emitter loads a 12-byte element's three fields as one group. */
    for (uint32_t j = 0; j < p.op_count && ok; ++j) {
      VpOp *o = &p.ops[j];
      if (o->op != VP_LOAD || p.strides[o->base] != 3 * p.bytes) continue;
      ok = o->off == 0 && j + 2 < p.op_count && p.ops[j + 1].op == VP_LOAD && p.ops[j + 1].base == o->base &&
           p.ops[j + 1].off == p.bytes && p.ops[j + 2].op == VP_LOAD && p.ops[j + 2].base == o->base &&
           p.ops[j + 2].off == 2 * p.bytes;
      j += 2;
    }
    if (!ok || !any_work || !vp_registers(&p)) continue;
    /* On Wasm32, skip stride-3 and x86-only ops; everything else lowers natively to v128. */
    if (ctx->wasm) {
      bool wasm_ok = true;
      for (uint32_t k = 0; k < p.base_count && wasm_ok; ++k)
        if (p.strides[k] != p.bytes && p.strides[k] != 2 * p.bytes) wasm_ok = false;
      for (uint32_t j = 0; j < p.op_count && wasm_ok; ++j)
        if (p.ops[j].op == VP_STORE3 || p.ops[j].op == VP_MUL32 || p.ops[j].op == VP_SREM_C ||
            vp_is_wload(p.ops[j].op) ||
            p.ops[j].op == VP_ADDO || p.ops[j].op == VP_SUBO || p.ops[j].op == VP_MULO)
          wasm_ok = false;
      if (!wasm_ok || p.u27_guard || p.w32_sum_guard || p.ovf_bail) continue;
    }
    /* Upgrade to 512-bit AVX-512 (contiguous 1x strides, bytes >= 4, no u27_guard/ovf_bail) or
       256-bit AVX2 (1x or 2x strides) on x86-64. */
    if (ctx->avx512 && !ctx->a64 && !ctx->rv64 && !ctx->wasm && p.bytes >= 4 && !p.u27_guard && !p.ovf_bail) {
      bool can_avx512 = true;
      for (uint32_t k = 0; k < p.base_count && can_avx512; ++k)
        if (p.strides[k] != p.bytes && !(p.base_wbits[k] && p.strides[k] == p.base_wbits[k] / 8u)) can_avx512 = false;
      for (uint32_t j = 0; j < p.op_count && can_avx512; ++j)
        if (p.ops[j].op == VP_INDEX || p.ops[j].op == VP_LANES || p.ops[j].op == VP_STORE2 ||
            p.ops[j].op == VP_STORE3)
          can_avx512 = false;
      if (can_avx512) p.avx512 = true;
    }
    if (!p.avx512 && ctx->avx2 && !ctx->a64 && !ctx->rv64 && !ctx->wasm) {
      bool float_sum = p.sum_count > 0 && !p.integer;
      bool can_avx2 = true;
      for (uint32_t k = 0; k < p.base_count && can_avx2; ++k) {
        if (p.base_wbits[k] && p.strides[k] == p.base_wbits[k] / 8u) continue;
        if (float_sum) {
          if (p.strides[k] != p.bytes) can_avx2 = false;
        } else if (p.strides[k] != p.bytes && p.strides[k] != 2 * p.bytes) {
          can_avx2 = false;
        }
      }
      for (uint32_t j = 0; j < p.op_count && can_avx2; ++j)
        if (p.ops[j].op == VP_INDEX || p.ops[j].op == VP_LANES || p.ops[j].op == VP_STORE3) can_avx2 = false;
      if (can_avx2) p.avx2 = true;
    }
    if (p.u27_guard && !p.avx2) continue;
    /* Frame: {i, end, bases, sums, inputs}; the vector part leaves i and the
       sums where the scalar loop resumes. */
    uint32_t sum_bytes = p.integer ? 8 : p.bytes;
    uint32_t sums_at = 24 + 8 * p.base_count, inputs_at = sums_at + sum_bytes * p.sum_count;
    uint32_t lengths_at = (inputs_at + p.bytes * p.input_count + 7) & ~7u;
    uint32_t size = lengths_at + 8 * p.length_count;
    /* Emitting below may move the value/block arrays: keep ids, not pointers. */
    int32_t bound = test->b;
    test = NULL;
    if (s->blocks[pre].kind != SB_PLAIN) {
      uint32_t new_pre = ssa_block(s);
      if (s->failed) break;
      SsaBlock *pb = &s->blocks[pre];
      if (pb->succ[0] == h) pb->succ[0] = new_pre;
      if (pb->succ[1] == h) pb->succ[1] = new_pre;
      ssa_push(s, &s->blocks[new_pre].preds, pre);
      s->blocks[new_pre].kind = SB_PLAIN;
      s->blocks[new_pre].succ[0] = h;
      s->blocks[new_pre].succ[1] = UINT32_MAX;
      s->blocks[new_pre].sealed = true;
      s->blocks[new_pre].loop_depth = s->blocks[h].loop_depth > 0 ? s->blocks[h].loop_depth - 1 : 0;
      s->blocks[h].preds.items[outside] = new_pre;
      pre = new_pre;
    }
    uint32_t saved = s->current;
    s->current = pre;
    int32_t frame = ssa_frame(s, ssa_reserve(s, size, 8));
    ssa_store(s, frame, -1, 1, 0, SSA_MEM(64, 0, 0), (int32_t)s->lists[ssa_val_list(s, &s->values[p.primary]) + outside]);
    ssa_store(s, frame, -1, 1, 8, SSA_MEM(64, 0, 0), bound);
    int32_t address_start;
    if (p.index == p.derived)
      address_start = ssa_emit(s, SO_MUL, SC_INT, (int32_t)s->lists[ssa_val_list(s, &s->values[p.primary]) + outside],
                               ssa_const(s, p.factor, SC_INT), -1, 0, 0);
    else address_start = (int32_t)s->lists[ssa_val_list(s, &s->values[p.index]) + outside];
    ssa_store(s, frame, -1, 1, 16, SSA_MEM(64, 0, 0), address_start);
    for (uint32_t k = 0; k < p.base_count; ++k) ssa_store(s, frame, -1, 1, 24 + 8 * k, SSA_MEM(64, 0, 0), p.bases[k]);
    for (uint32_t r = 0; r < p.sum_count; ++r)
      ssa_store(s, frame, -1, 1, sums_at + sum_bytes * r, p.integer ? SSA_MEM(64, 0, 0) : SSA_MEM(8 * p.bytes, 0, 1),
                (int32_t)s->lists[ssa_val_list(s, &s->values[p.sums[r]]) + outside]);
    for (uint32_t k = 0; k < p.input_count; ++k)
      ssa_store(s, frame, -1, 1, inputs_at + p.bytes * k, SSA_MEM(8 * p.bytes, 0, !p.integer), p.inputs[k]);
    for (uint32_t k = 0; k < p.length_count; ++k) ssa_store(s, frame, -1, 1, lengths_at + 8 * k, SSA_MEM(64, 0, 0), p.lengths[k]);
    uint32_t words[VP_HEADER + VP_WORDS * VP_MAX_OPS] = {p.base_count, p.sum_count, p.input_count, 0,
                                                         0, 0, 0, 0, sums_at, inputs_at, p.length_count, lengths_at,
                                                         0, 0, 0, 0, 0, 0, 0};
    uint32_t count = VP_HEADER;
    for (uint32_t k = 0; k < p.base_count; ++k) { words[4 + k] = p.strides[k]; words[12 + k] = p.scales[k]; }
    words[16] = (uint32_t)p.step; words[17] = (uint32_t)p.primary_step;
    words[18] = p.bytes | ((uint32_t)p.integer << 8) | ((uint32_t)p.avx2 << 9) |
                ((uint32_t)p.u27_guard << 10) | ((uint32_t)p.avx512 << 11) |
                ((uint32_t)p.w32_sum_guard << 12) | ((uint32_t)p.ovf_bail << 13);
    for (uint32_t j = 0; j < p.op_count; ++j) {
      VpOp *o = &p.ops[j];
      if (!o->op) continue;
      uint32_t x = o->x, y = o->y;
      /* Operands as registers. */
      uint32_t xr = x < p.op_count ? p.ops[x].dst : 0, yr = y < p.op_count ? p.ops[y].dst : 0;
      uint32_t w[VP_WORDS] = {o->op, o->dst, xr, yr,
                              o->op == VP_SREM_C ? p.ops[o->base].dst : o->base,
                              (o->op == VP_STORE3 || o->op == VP_SELECT) ? p.ops[o->off].dst : o->off};
      if (o->op == VP_CONST) {
        w[4] = 0;
        if (o->y == UINT32_MAX) { w[3] = o->base; w[5] = o->off; }
        else { w[3] = (uint32_t)((uint64_t)ssa_aux(s, &s->values[o->y]) >> 32); w[5] = (uint32_t)ssa_aux(s, &s->values[o->y]); }
      }
      memcpy(words + count, w, sizeof(w));
      count += VP_WORDS; ++words[3];
    }
    uint32_t list = ssa_list(s, (const int32_t *)words, count);
    int32_t loop = ssa_emit(s, SO_VLOOP, SC_NONE, frame, -1, -1, 0, 0);
    if (s->failed) break;
    ssa_set_val_list(s, &s->values[loop], list); ssa_set_val_count(s, &s->values[loop], count);
    int32_t resume = ssa_load(s, frame, -1, 1, 0, SSA_MEM(64, 0, 0));
    s->lists[ssa_val_list(s, &s->values[p.primary]) + outside] = (uint32_t)resume;
    if (p.index != p.primary && p.index != p.derived) {
      int32_t address = ssa_load(s, frame, -1, 1, 16, SSA_MEM(64, 0, 0));
      s->lists[ssa_val_list(s, &s->values[p.index]) + outside] = (uint32_t)address;
    }
    for (uint32_t r = 0; r < p.sum_count; ++r) {
      int32_t sum = ssa_load(s, frame, -1, 1, sums_at + sum_bytes * r, p.integer ? SSA_MEM(64, 0, 0) : SSA_MEM(8 * p.bytes, 0, 1));
      s->lists[ssa_val_list(s, &s->values[p.sums[r]]) + outside] = (uint32_t)sum;
    }
    s->current = saved;
    changed = true;
    ++s->vectorized;
    if (ctx->optimization_remarks)
      fprintf(stderr, "remark: %s: vectorized %s%u loop (%u lanes%s, %u ops, %u arrays)\n", s->f->name,
              p.integer ? "i" : "f", 8 * p.bytes, (p.avx512 ? 64u : p.avx2 ? 32u : 16u) / p.bytes,
              p.avx512 ? " avx512" : p.avx2 ? " avx2" : "", words[3], p.base_count);
  }
  return changed;
}
/* Pairs of f32 lanes, a small SLP vectorizer in the manner of LLVM's: two
   adjacent f32 stores whose values come from the same operations on
   adjacent loads become one 8-byte store of lanewise operations, which use
   the low half of a float register. Each lane computes exactly what its
   scalar did, and a + b over the two products of a pair adds them in the
   source's order, so results match the scalar code bit for bit. */
typedef struct { int32_t x, y, v; uint32_t block, anchor; } SsaPairMemo;
typedef struct { DynType vtype; uint32_t lanes; int32_t ids[4]; int32_t v; uint32_t block, anchor; } SsaSlpMemo;
typedef struct { int32_t id; uint32_t block, anchor; } SsaPairAdded;
typedef struct {
  Ssa *s; uint32_t block, at;
  SsaPairMemo memo[64]; uint32_t memo_count;
  SsaSlpMemo slp_memo[64]; uint32_t slp_memo_count;
  SsaPairAdded *added; uint32_t added_count, added_capacity;
  unsigned gains;
} SsaPairs;
static uint32_t ssa_pairs_index(Ssa *s, uint32_t block, int32_t id) {
  SsaBlock *b = &s->blocks[block];
  uint32_t k = 0;
  SSA_FOR_VAL(s, b, vid) {
    if (vid == id) return k;
    ++k;
  }
  return UINT32_MAX;
}
static int32_t ssa_pairs_add(SsaPairs *p, uint32_t block, uint32_t anchor, SsaOp op, uint8_t cls,
                             int32_t a, int32_t b, int64_t aux, int64_t aux2) {
  Ssa *s = p->s;
  int32_t id = ssa_value(s, block, op, cls, a, b, -1, aux, aux2);
  if (s->failed) return -1;
  p->added = ssa_grow_temp(s, p->added, &p->added_capacity, p->added_count + 1, sizeof(*p->added));
  if (s->failed) return -1;
  p->added[p->added_count++] = (SsaPairAdded){id, block, anchor};
  return id;
}
/* Whether a value exists before at: one of this block before it, or of a
   dominating block, as every operand reaching this block is. */
static bool ssa_pairs_before(SsaPairs *p, int32_t id) {
  Ssa *s = p->s;
  for (uint32_t j = 0; j < p->added_count; ++j)
    if (p->added[j].id == id)
      return !s->values[id].dead && (p->added[j].block != p->block || p->added[j].anchor <= p->at);
  if (s->values[id].block != p->block) return true;
  uint32_t k = ssa_pairs_index(s, p->block, id);
  return k != UINT32_MAX && k < p->at;
}
/* Whether nothing between loads x and y of one block writes memory they read. */
static bool ssa_pairs_loads(SsaPairs *p, int32_t x, int32_t y, uint32_t *block, uint32_t *anchor) {
  Ssa *s = p->s;
  uint32_t blk = s->values[x].block;
  if (s->values[y].block != blk) return false;
  uint32_t i = ssa_pairs_index(s, blk, x), j = ssa_pairs_index(s, blk, y);
  if (i == UINT32_MAX || j == UINT32_MAX) return false;
  if (blk == p->block && (i >= p->at || j >= p->at)) return false;
  int32_t low_id = i < j ? x : y, high_id = i < j ? y : x;
  uint32_t high = i < j ? j : i;
  if (low_id != high_id) {
    for (int32_t vid = s->val_links[low_id].next; vid >= 0 && vid != high_id; vid = s->val_links[vid].next) {
      SsaValue *w = &s->values[vid];
      if (w->dead || !w->effect || w->op == SO_LOAD || w->op == SO_CHECK || w->op == SO_CHECK_SHL ||
          w->op == SO_ADDO || w->op == SO_SUBO || w->op == SO_MULO || w->op == SO_DIV || w->op == SO_REM) continue;
      return false;
    }
  }
  *block = blk; *anchor = high;
  return true;
}
/* y reads the four bytes right after x's. */
static bool ssa_pairs_adjacent(Ssa *s, const SsaValue *x, const SsaValue *y) {
  SsaPlace a = ssa_place(s, x), b = ssa_place(s, y);
  return a.base == b.base && a.index == b.index && a.scale == b.scale && b.displacement == a.displacement + 4;
}
static int32_t ssa_pairs_pack(SsaPairs *p, int32_t x, int32_t y, unsigned depth, bool *free_pack) {
  Ssa *s = p->s;
  x = ssa_resolve(s, x); y = ssa_resolve(s, y);
  *free_pack = true;
  for (uint32_t i = 0; i < p->memo_count; ++i)
    if (p->memo[i].x == x && p->memo[i].y == y && (p->memo[i].block != p->block || p->memo[i].anchor <= p->at)) {
      *free_pack = s->values[p->memo[i].v].op != SO_VPACK;
      return p->memo[i].v;
    }
  SsaValue vx = s->values[x], vy = s->values[y];
  if (vx.cls != SC_F32 || vy.cls != SC_F32) return -1;
  int32_t v = -1;
  uint32_t blk = p->block, anchor = p->at;
  if (vx.op == SO_VLANE && vy.op == SO_VLANE && vx.a == vy.a && ssa_aux(s, &vx) == 0 && ssa_aux(s, &vy) == 1 &&
      ssa_pairs_before(p, vx.a)) v = vx.a;
  else if (x == y && vx.op == SO_CONST) {
    /* Beside the scalar constant, which hoisting may have moved out of a loop. */
    uint64_t bits = (uint64_t)ssa_aux(s, &vx) & 0xffffffffu;
    uint32_t k = ssa_pairs_index(s, vx.block, x);
    if (vx.block != p->block && k != UINT32_MAX) { blk = vx.block; anchor = k; }
    v = ssa_pairs_add(p, blk, anchor, SO_CONST, SC_F64, -1, -1, (int64_t)(bits | bits << 32), 0);
  } else if (vx.op == SO_LOAD && vy.op == SO_LOAD && ssa_aux2(s, &vx) == SSA_MEM(32, 0, 1) && ssa_aux2(s, &vy) == ssa_aux2(s, &vx) &&
             ssa_pairs_adjacent(s, &vx, &vy) && ssa_pairs_loads(p, x, y, &blk, &anchor)) {
    SsaPlace at = ssa_place(s, &vx);
    v = ssa_pairs_add(p, blk, anchor, SO_LOAD, SC_F64, at.base, at.index, at.displacement, SSA_MEM(64, 0, 1));
    if (v >= 0) { s->values[v].scale = (uint8_t)at.scale; s->values[v].effect = true; ++p->gains; }
  } else if (vx.op == vy.op && (vx.op == SO_FADD || vx.op == SO_FSUB || vx.op == SO_FMUL) && depth < 8) {
    bool free_a, free_b;
    int32_t a = ssa_pairs_pack(p, vx.a, vy.a, depth + 1, &free_a);
    int32_t b = a >= 0 ? ssa_pairs_pack(p, vx.b, vy.b, depth + 1, &free_b) : -1;
    if (a >= 0 && b >= 0) {
      v = ssa_pairs_add(p, p->block, p->at, SO_VPAIR, SC_F64, a, b, vx.op == SO_FADD ? 0x58 : vx.op == SO_FSUB ? 0x5c : 0x59, 0);
      if (v >= 0) ++p->gains;
    }
  }
  if (v < 0 && ssa_pairs_before(p, x) && ssa_pairs_before(p, y)) {
    v = ssa_pairs_add(p, p->block, p->at, SO_VPACK, SC_F64, x, y, 0, 0);
    *free_pack = false;
    blk = p->block; anchor = p->at;
  }
  if (v >= 0 && p->memo_count < 64) p->memo[p->memo_count++] = (SsaPairMemo){x, y, v, blk, anchor};
  return v;
}
/* Whether a value of this block before at reads id. */
static bool ssa_pairs_read_before(SsaPairs *p, int32_t id) {
  Ssa *s = p->s;
  SsaBlock *b = &s->blocks[p->block];
  uint32_t k = 0;
  SSA_FOR_VAL(s, b, vid) {
    if (k >= p->at) break;
    ++k;
    uint32_t n = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
    for (uint32_t j = 0; j < n; ++j) if (ssa_resolve(s, *ssa_slots[j]) == id) return true;
  }
  return false;
}
static void ssa_pairs_undo(SsaPairs *p, uint32_t mark, uint32_t memo_mark, uint32_t slp_memo_mark, unsigned gains) {
  for (uint32_t j = mark; j < p->added_count; ++j) p->s->values[p->added[j].id].dead = true;
  p->added_count = mark; p->memo_count = memo_mark; p->slp_memo_count = slp_memo_mark; p->gains = gains;
}
/* 128-bit SLP vectorization for 2xf64, 4xf32, 4xi32, and 2xi64 contiguous store trees
   using native SC_V128 (SO_VLOAD_VEC / SO_VOP / SO_VSTORE_VEC) across x86-64 and AArch64. */
typedef struct {
  SsaPairs *p;
  DynType vtype;
  unsigned lanes, ebytes;
  bool fl;
  uint8_t scls;
} Slp128;
static bool ssa_slp_loads_safe(SsaPairs *p, const int32_t *ids, unsigned lanes, uint32_t *out_blk, uint32_t *out_anchor) {
  Ssa *s = p->s;
  uint32_t blk = s->values[ids[0]].block;
  uint32_t lo = UINT32_MAX, hi = 0;
  int32_t lo_id = -1, hi_id = -1;
  uint32_t load_pos[4] = {0};
  SsaPlace load_p[4];
  uint64_t load_bytes = (uint64_t)(ssa_aux2(s, &s->values[ids[0]]) & 0xff) / 8u;
  for (unsigned i = 0; i < lanes; ++i) {
    if (s->values[ids[i]].block != blk) return false;
    uint32_t pos = ssa_pairs_index(s, blk, ids[i]);
    if (pos == UINT32_MAX || (blk == p->block && pos >= p->at)) return false;
    load_pos[i] = pos;
    load_p[i] = ssa_place(s, &s->values[ids[i]]);
    if (pos < lo) { lo = pos; lo_id = ids[i]; }
    if (pos >= hi) { hi = pos; hi_id = ids[i]; }
  }
  bool hoist_to_lo = false;
  if (lo_id != hi_id) {
    uint32_t cur_pos = lo + 1;
    for (int32_t vid = s->val_links[lo_id].next; vid >= 0 && vid != hi_id; vid = s->val_links[vid].next, ++cur_pos) {
      SsaValue *w = &s->values[vid];
      if (w->dead || !w->effect || w->op == SO_LOAD || w->op == SO_VLOAD_VEC || w->op == SO_CHECK ||
          w->op == SO_CHECK_SHL || w->op == SO_ADDO || w->op == SO_SUBO || w->op == SO_MULO ||
          w->op == SO_DIV || w->op == SO_REM) continue;
      if (w->op == SO_STORE) {
        SsaPlace wp = ssa_place(s, w);
        uint64_t wb = (uint64_t)(ssa_aux2(s, w) & 0xff) / 8u;
        bool safe = true;
        for (unsigned i = 0; i < lanes && safe; ++i) {
          if (load_pos[i] > cur_pos &&
              !ssa_places_disjoint(s, wp, wb, w->tbaa, load_p[i], load_bytes, s->values[ids[i]].tbaa))
            safe = false;
        }
        if (safe) { hoist_to_lo = true; continue; }
      }
      return false;
    }
  }
  if (hoist_to_lo) {
    /* Verify base/index of lane 0 are defined before lo (already true if lane 0 == lo_id). */
    SsaValue *v0 = &s->values[ids[0]];
    if (ids[0] != lo_id) {
      if (v0->a >= 0 && s->values[v0->a].block == blk && ssa_pairs_index(s, blk, v0->a) >= lo) return false;
      if (v0->b >= 0 && s->values[v0->b].block == blk && ssa_pairs_index(s, blk, v0->b) >= lo) return false;
    }
    *out_blk = blk; *out_anchor = lo;
    return true;
  }
  *out_blk = blk; *out_anchor = hi;
  return true;
}
static int32_t ssa_slp_unwrap(Ssa *s, const Slp128 *slp, int32_t id) {
  id = ssa_resolve(s, id);
  if (!slp->fl && slp->ebytes == 4 && id >= 0) {
    SsaValue *v = &s->values[id];
    if (v->op == SO_EXT && ssa_aux(s, v) == 32 && v->a >= 0) return ssa_resolve(s, v->a);
  }
  return id;
}
static int32_t ssa_slp_memo_find(const SsaPairs *p, DynType vtype, unsigned lanes, const int32_t *ids) {
  for (uint32_t i = 0; i < p->slp_memo_count; ++i) {
    const SsaSlpMemo *m = &p->slp_memo[i];
    if (m->vtype != vtype || m->lanes != lanes) continue;
    if (m->block == p->block && m->anchor > p->at) continue;
    bool eq = true;
    for (unsigned l = 0; l < lanes; ++l)
      if (m->ids[l] != ids[l]) { eq = false; break; }
    if (eq) return m->v;
  }
  return -1;
}
static void ssa_slp_memo_add(SsaPairs *p, DynType vtype, unsigned lanes, const int32_t *ids,
                             int32_t v, uint32_t blk, uint32_t anchor) {
  if (v < 0 || p->slp_memo_count >= 64) return;
  SsaSlpMemo m = {.vtype = vtype, .lanes = lanes, .v = v, .block = blk, .anchor = anchor};
  for (unsigned l = 0; l < lanes; ++l) m.ids[l] = ids[l];
  p->slp_memo[p->slp_memo_count++] = m;
}
static int32_t ssa_slp_splat(Slp128 *slp, int32_t scalar_id) {
  SsaPairs *p = slp->p;
  if (!ssa_pairs_before(p, scalar_id)) return -1;
  int32_t key[4] = {scalar_id, scalar_id, scalar_id, scalar_id};
  int32_t cached = ssa_slp_memo_find(p, slp->vtype, slp->lanes, key);
  if (cached >= 0) return cached;
  int32_t v = ssa_pairs_add(p, p->block, p->at, SO_VOP, SC_V128, scalar_id, -1, (int64_t)slp->vtype, -1);
  if (v >= 0) ssa_slp_memo_add(p, slp->vtype, slp->lanes, key, v, p->block, p->at);
  return v;
}
static bool ssa_slp_same_scalar(Ssa *s, const int32_t *ids, unsigned lanes) {
  int32_t id0 = ids[0];
  bool all_eq = true;
  for (unsigned i = 1; i < lanes; ++i)
    if (ids[i] != id0) { all_eq = false; break; }
  if (all_eq) return true;
  if (s->values[id0].op != SO_CONST) return false;
  int64_t c0 = ssa_aux(s, &s->values[id0]);
  for (unsigned i = 1; i < lanes; ++i)
    if (s->values[ids[i]].op != SO_CONST || ssa_aux(s, &s->values[ids[i]]) != c0) return false;
  return true;
}
static int32_t ssa_slp_pack(Slp128 *slp, const int32_t *raw_ids, unsigned depth) {
  SsaPairs *p = slp->p;
  Ssa *s = p->s;
  if (depth > 8) return -1;
  int32_t ids[4] = {0};
  for (unsigned i = 0; i < slp->lanes; ++i) {
    ids[i] = ssa_slp_unwrap(s, slp, raw_ids[i]);
    if (ids[i] < 0 || s->values[ids[i]].cls != slp->scls) return -1;
  }
  /* Base case 0: block-level memo hit for identical SSA lanes (deduplicates loads, ops, and splats across store groups). */
  int32_t memo_v = ssa_slp_memo_find(p, slp->vtype, slp->lanes, ids);
  if (memo_v >= 0) {
    if (s->values[memo_v].op != SO_VOP || ssa_aux2(s, &s->values[memo_v]) != -1) ++p->gains;
    return memo_v;
  }
  /* Base case 1: uniform scalar or constant across all lanes -> hardware register splat. */
  if (ssa_slp_same_scalar(s, ids, slp->lanes))
    return ssa_slp_splat(slp, ids[0]);
  /* Base case 2: contiguous loads of the same element size and floatness. */
  SsaValue v0 = s->values[ids[0]];
  if (v0.op == SO_LOAD) {
    int64_t want_mem = SSA_MEM(slp->ebytes * 8, 0, slp->fl ? 1 : 0);
    bool all_loads = (ssa_aux2(s, &v0) & ~(int64_t)0x100) == want_mem;
    SsaPlace p0 = ssa_place(s, &v0);
    for (unsigned i = 1; i < slp->lanes && all_loads; ++i) {
      SsaValue vi = s->values[ids[i]];
      if (vi.op != SO_LOAD || (ssa_aux2(s, &vi) & ~(int64_t)0x100) != want_mem) { all_loads = false; break; }
      SsaPlace pi = ssa_place(s, &vi);
      if (pi.base != p0.base || pi.index != p0.index || pi.scale != p0.scale ||
          pi.displacement != p0.displacement + (int64_t)(i * slp->ebytes)) all_loads = false;
    }
    uint32_t blk, anchor;
    if (all_loads && ssa_slp_loads_safe(p, ids, slp->lanes, &blk, &anchor)) {
      int32_t v = ssa_pairs_add(p, blk, anchor, SO_VLOAD_VEC, SC_V128, p0.base, p0.index, p0.displacement, 0);
      if (v >= 0) {
        s->values[v].scale = (uint8_t)p0.scale;
        s->values[v].effect = true;
        ++p->gains;
        ssa_slp_memo_add(p, slp->vtype, slp->lanes, ids, v, blk, anchor);
      }
      return v;
    }
    return -1;
  }
  /* Recursive case 1: unary elementwise ops (neg / bit-not). */
  if ((slp->fl && v0.op == SO_FNEG) || (!slp->fl && (v0.op == SO_NEG || v0.op == SO_NOT))) {
    int32_t arg[4];
    for (unsigned i = 0; i < slp->lanes; ++i) {
      SsaValue vi = s->values[ids[i]];
      if (vi.op != v0.op || vi.a < 0) return -1;
      arg[i] = vi.a;
    }
    int32_t a = ssa_slp_pack(slp, arg, depth + 1);
    if (a < 0) return -1;
    DynOperator uop = v0.op == SO_NOT ? DYN_OP_BIT_NOT : DYN_OP_NEG;
    int32_t v = ssa_pairs_add(p, p->block, p->at, SO_VOP, SC_V128, a, -1, (int64_t)slp->vtype, (int64_t)uop);
    if (v >= 0) {
      ++p->gains;
      ssa_slp_memo_add(p, slp->vtype, slp->lanes, ids, v, p->block, p->at);
    }
    return v;
  }
  /* Recursive case 2: isomorphic binary elementwise operations. */
  DynOperator dop = DYN_OP_NONE;
  bool commutes = false;
  if (slp->fl) {
    if (v0.op == SO_FADD) { dop = DYN_OP_ADD; commutes = true; }
    else if (v0.op == SO_FSUB) dop = DYN_OP_SUB;
    else if (v0.op == SO_FMUL) { dop = DYN_OP_MUL; commutes = true; }
    else if (v0.op == SO_FDIV) dop = DYN_OP_DIV;
  } else {
    if (v0.op == SO_ADD) { dop = DYN_OP_ADD; commutes = true; }
    else if (v0.op == SO_SUB) dop = DYN_OP_SUB;
    else if (v0.op == SO_AND) { dop = DYN_OP_BIT_AND; commutes = true; }
    else if (v0.op == SO_OR) { dop = DYN_OP_BIT_OR; commutes = true; }
    else if (v0.op == SO_XOR) { dop = DYN_OP_BIT_XOR; commutes = true; }
    else if (v0.op == SO_MUL &&
             ((slp->ebytes == 4 && (s->ctx->a64 || s->ctx->sse41 || s->ctx->wasm)) ||
              (slp->ebytes == 8 && s->ctx->wasm))) { dop = DYN_OP_MUL; commutes = true; }
  }
  if (dop == DYN_OP_NONE) return -1;
  int32_t lhs[4], rhs[4];
  for (unsigned i = 0; i < slp->lanes; ++i) {
    SsaValue vi = s->values[ids[i]];
    if (vi.op != v0.op || vi.a < 0 || vi.b < 0) return -1;
    lhs[i] = vi.a; rhs[i] = vi.b;
  }
  /* Align commutative operands across lanes when one side is a load/splat and swapped in another lane. */
  if (commutes) {
    int32_t l0 = ssa_slp_unwrap(s, slp, lhs[0]);
    int32_t r0 = ssa_slp_unwrap(s, slp, rhs[0]);
    bool l0_load = l0 >= 0 && s->values[l0].op == SO_LOAD;
    bool r0_load = r0 >= 0 && s->values[r0].op == SO_LOAD;
    SsaPlace lp0 = l0_load ? ssa_place(s, &s->values[l0]) : (SsaPlace){0};
    SsaPlace rp0 = r0_load ? ssa_place(s, &s->values[r0]) : (SsaPlace){0};
    for (unsigned i = 1; i < slp->lanes; ++i) {
      int32_t li = ssa_slp_unwrap(s, slp, lhs[i]);
      int32_t ri = ssa_slp_unwrap(s, slp, rhs[i]);
      bool swap = false;
      if (li == r0 && ri != r0) swap = true;
      else if (ri == l0 && li != l0) swap = true;
      else if (l0_load && ri >= 0 && s->values[ri].op == SO_LOAD) {
        SsaPlace rpi = ssa_place(s, &s->values[ri]);
        bool li_matches = li >= 0 && s->values[li].op == SO_LOAD &&
                          ssa_place(s, &s->values[li]).base == lp0.base &&
                          ssa_place(s, &s->values[li]).displacement == lp0.displacement + (int64_t)(i * slp->ebytes);
        if (!li_matches && rpi.base == lp0.base &&
            rpi.displacement == lp0.displacement + (int64_t)(i * slp->ebytes)) swap = true;
      } else if (r0_load && li >= 0 && s->values[li].op == SO_LOAD) {
        SsaPlace lpi = ssa_place(s, &s->values[li]);
        bool ri_matches = ri >= 0 && s->values[ri].op == SO_LOAD &&
                          ssa_place(s, &s->values[ri]).base == rp0.base &&
                          ssa_place(s, &s->values[ri]).displacement == rp0.displacement + (int64_t)(i * slp->ebytes);
        if (!ri_matches && lpi.base == rp0.base &&
            lpi.displacement == rp0.displacement + (int64_t)(i * slp->ebytes)) swap = true;
      }
      if (swap) { int32_t t = lhs[i]; lhs[i] = rhs[i]; rhs[i] = t; }
    }
  }
  int32_t a = ssa_slp_pack(slp, lhs, depth + 1);
  if (a < 0) return -1;
  int32_t b = ssa_slp_pack(slp, rhs, depth + 1);
  if (b < 0) return -1;
  int32_t v = ssa_pairs_add(p, p->block, p->at, SO_VOP, SC_V128, a, b, (int64_t)slp->vtype, (int64_t)dop);
  if (v >= 0) {
    ++p->gains;
    ssa_slp_memo_add(p, slp->vtype, slp->lanes, ids, v, p->block, p->at);
  }
  return v;
}
static unsigned ssa_slp128_block(SsaPairs *p, uint32_t block_id) {
  Ssa *s = p->s;
  unsigned packed = 0;
  uint32_t k = 0;
  for (int32_t first = s->blocks[block_id].first_val; first >= 0 && !s->failed;
       first = s->val_links[first].next, ++k) {
    SsaValue *s0 = &s->values[first];
    if (s0->dead || s0->op != SO_STORE) continue;
    int64_t mem0 = ssa_aux2(s, s0);
    unsigned bits = (unsigned)(mem0 & 0xff);
    bool fl = (mem0 >> 9 & 1) != 0;
    if (bits != 32 && bits != 64) continue;
    unsigned ebytes = bits / 8, lanes = 16 / ebytes;
    DynType vtype = fl ? (ebytes == 8 ? DYN_TYPE_F64X2 : DYN_TYPE_F32X4)
                       : (ebytes == 8 ? DYN_TYPE_I64X2 : DYN_TYPE_I32X4);
    uint8_t scls = fl ? (ebytes == 8 ? SC_F64 : SC_F32) : SC_INT;
    int32_t stores[4] = {first, -1, -1, -1};
    SsaPlace p0 = ssa_place(s, s0);
    int32_t cur = s->val_links[first].next;
    uint32_t cur_k = k + 1, last_k = k;
    bool ok = true;
    for (unsigned lane = 1; lane < lanes; ++lane) {
      while (cur >= 0) {
        SsaValue *w = &s->values[cur];
        if (w->dead || !w->effect) { cur = s->val_links[cur].next; ++cur_k; continue; }
        /* Allow skipping non-aliasing loads between contiguous stores (e.g., in-place struct
           updates `v.x = f(v.x); v.y = f(v.y); ...` or disjoint stack frames). */
        if (w->op == SO_LOAD) {
          SsaPlace wp = ssa_place(s, w);
          uint64_t wb = (uint64_t)(ssa_aux2(s, w) & 0xff) / 8u;
          bool disj = true;
          for (unsigned prev = 0; prev < lane && disj; ++prev) {
            SsaPlace sp = ssa_place(s, &s->values[stores[prev]]);
            if (!ssa_places_disjoint(s, sp, ebytes, s->values[stores[prev]].tbaa, wp, wb, w->tbaa))
              disj = false;
          }
          if (disj) { cur = s->val_links[cur].next; ++cur_k; continue; }
        }
        break;
      }
      if (cur < 0) { ok = false; break; }
      SsaValue *si = &s->values[cur];
      if (si->op != SO_STORE || (ssa_aux2(s, si) & ~(int64_t)0x100) != (mem0 & ~(int64_t)0x100)) { ok = false; break; }
      SsaPlace pi = ssa_place(s, si);
      if (pi.base != p0.base || pi.index != p0.index || pi.scale != p0.scale ||
          pi.displacement != p0.displacement + (int64_t)(lane * ebytes)) { ok = false; break; }
      stores[lane] = cur;
      last_k = cur_k;
      cur = s->val_links[cur].next;
      ++cur_k;
    }
    if (!ok) continue;
    int32_t vals[4];
    p->at = last_k;
    for (unsigned lane = 0; lane < lanes && ok; ++lane) {
      vals[lane] = ssa_resolve(s, s->values[stores[lane]].c);
      if (vals[lane] < 0 || !ssa_pairs_before(p, vals[lane])) ok = false;
    }
    if (!ok) continue;
    uint32_t mark = p->added_count, memo_mark = p->memo_count, slp_memo_mark = p->slp_memo_count; unsigned gains = p->gains;
    Slp128 slp = {.p = p, .vtype = vtype, .lanes = lanes, .ebytes = ebytes, .fl = fl, .scls = scls};
    int32_t vec = ssa_slp_pack(&slp, vals, 0);
    /* Require at least 2 gains (e.g., 1+ packed op and 1+ packed load) so SLP is strictly profitable. */
    if (vec < 0 || p->gains - gains < 2) { ssa_pairs_undo(p, mark, memo_mark, slp_memo_mark, gains); continue; }
    int32_t vst = ssa_pairs_add(p, block_id, last_k, SO_VSTORE_VEC, SC_NONE, p0.base, p0.index, p0.displacement, 0);
    if (vst < 0) { ssa_pairs_undo(p, mark, memo_mark, slp_memo_mark, gains); continue; }
    s->values[vst].c = vec;
    s->values[vst].scale = (uint8_t)p0.scale;
    s->values[vst].effect = true;
    for (unsigned lane = 0; lane < lanes; ++lane) s->values[stores[lane]].dead = true;
    ++packed;
  }
  return packed;
}
bool ssa_pairs(Ssa *s, const uint32_t *order, uint32_t n) {
  unsigned stores = 0, sums = 0, slp128 = 0;
  SsaPairs p = {.s = s};
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t block_id = order[i];
    if (s->blocks[block_id].val_count > 512) continue;
    p.block = block_id; p.memo_count = 0; p.slp_memo_count = 0;
    slp128 += ssa_slp128_block(&p, block_id);
    if (s->ctx->wasm) continue;
    uint32_t k = 0;
    for (int32_t first = s->blocks[block_id].first_val; first >= 0 && !s->failed;
         first = s->val_links[first].next, ++k) {
      int32_t second = s->val_links[first].next;
      if (second < 0) break;
      SsaValue *s1 = &s->values[first];
      if (s1->dead || s1->op != SO_STORE || ssa_aux2(s, s1) != SSA_MEM(32, 0, 1)) continue;
      /* The partner store follows with only pure values between. */
      while (second >= 0 && !s->values[second].effect) second = s->val_links[second].next;
      if (second < 0) continue;
      SsaValue *s2 = &s->values[second];
      if (s2->op != SO_STORE || ssa_aux2(s, s2) != ssa_aux2(s, s1)) continue;
      SsaPlace p1 = ssa_place(s, s1), p2 = ssa_place(s, s2);
      if (p1.base != p2.base || p1.index != p2.index || p1.scale != p2.scale ||
          p2.displacement != p1.displacement + 4) continue;
      int32_t x = ssa_resolve(s, s1->c), y = ssa_resolve(s, s2->c);
      p.at = k;
      if (!ssa_pairs_before(&p, y)) continue;
      uint32_t mark = p.added_count, memo_mark = p.memo_count; unsigned gains = p.gains;
      bool free_pack;
      int32_t v = ssa_pairs_pack(&p, x, y, 0, &free_pack);
      if (v < 0 || p.gains - gains < 2) { ssa_pairs_undo(&p, mark, memo_mark, p.slp_memo_count, gains); continue; }
      s1 = &s->values[first]; s2 = &s->values[second];
      s1->c = v; ssa_set_aux2(s, s1, SSA_MEM(64, 0, 1));
      s2->dead = true;
      ++stores;
      /* Later scalar reads of the stored values read their lanes. The lanes
         exist only from here on, so this needs every other read to come
         later: x and y made in this block (so no earlier block reads them)
         and not read in it before the store. */
      if (s->values[v].op == SO_VPAIR && x != y && s->values[x].block == block_id && s->values[y].block == block_id &&
          !ssa_pairs_read_before(&p, x) && !ssa_pairs_read_before(&p, y)) {
        int32_t lane0 = ssa_pairs_add(&p, block_id, k, SO_VLANE, SC_F32, v, -1, 0, 0);
        int32_t lane1 = ssa_pairs_add(&p, block_id, k, SO_VLANE, SC_F32, v, -1, 1, 0);
        if (lane0 >= 0 && lane1 >= 0) { ssa_replace(s, (uint32_t)x, lane0); ssa_replace(s, (uint32_t)y, lane1); }
      }
    }
    /* Dot products: a.x * b.x + a.y * b.y whose pairs come for free. */
    k = 0;
    for (int32_t id = s->blocks[block_id].first_val; id >= 0 && !s->failed;
         id = s->val_links[id].next, ++k) {
      SsaValue add = s->values[id];
      if (add.dead || add.op != SO_FADD || add.cls != SC_F32) continue;
      int32_t l = ssa_resolve(s, add.a), r = ssa_resolve(s, add.b);
      SsaValue lv = s->values[l], rv = s->values[r];
      if (lv.op != SO_FMUL || rv.op != SO_FMUL || lv.cls != SC_F32 || rv.cls != SC_F32) continue;
      p.at = k;
      uint32_t mark = p.added_count, memo_mark = p.memo_count; unsigned gains = p.gains;
      bool free_a = false, free_b = false;
      int32_t a = ssa_pairs_pack(&p, lv.a, rv.a, 1, &free_a);
      int32_t b = a >= 0 ? ssa_pairs_pack(&p, lv.b, rv.b, 1, &free_b) : -1;
      if (a < 0 || b < 0 || !free_a || !free_b) { ssa_pairs_undo(&p, mark, memo_mark, p.slp_memo_count, gains); continue; }
      int32_t product = ssa_pairs_add(&p, block_id, k, SO_VPAIR, SC_F64, a, b, 0x59, 0);
      int32_t sum = product >= 0 ? ssa_pairs_add(&p, block_id, k, SO_VHADD, SC_F32, product, -1, 0, 0) : -1;
      if (sum < 0) break;
      ssa_replace(s, (uint32_t)id, sum);
      ++sums;
    }
  }
  /* Splice the new values in before their anchors, block by block. */
  for (uint32_t i = 0; i < n && !s->failed && p.added_count; ++i) {
    uint32_t block_id = order[i], extra = 0;
    for (uint32_t j = 0; j < p.added_count; ++j) extra += p.added[j].block == block_id;
    if (!extra) continue;
    SsaBlock *b = &s->blocks[block_id];
    uint32_t orig_count = b->val_count, k = 0;
    SSA_FOR_VAL_SAFE(s, b, vid, nxt) {
      for (uint32_t j = 0; j < p.added_count; ++j)
        if (p.added[j].block == block_id && p.added[j].anchor == k && !s->values[p.added[j].id].dead)
          ssa_block_insert_before(s, block_id, vid, (uint32_t)p.added[j].id);
      if (s->values[vid].dead) ssa_block_unlink(s, block_id, (uint32_t)vid);
      ++k;
    }
    for (uint32_t j = 0; j < p.added_count; ++j)
      if (p.added[j].block == block_id && p.added[j].anchor == orig_count && !s->values[p.added[j].id].dead)
        ssa_block_append(s, block_id, (uint32_t)p.added[j].id);
  }
  if (s->ctx->optimization_remarks) {
    if (stores || sums)
      fprintf(stderr, "remark: %s: paired %u f32 stores and %u dot products\n", s->f->name, stores, sums);
    if (slp128)
      fprintf(stderr, "remark: %s: vectorized %u 128-bit SLP trees\n", s->f->name, slp128);
  }
  return stores || sums || slp128;
}
static bool ssa_is_frame_addr(Ssa *s, int32_t id, unsigned depth) {
  if (id < 0 || depth > 4) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_FRAME) return true;
  if (v->op == SO_COPY || v->op == SO_LEA) return ssa_is_frame_addr(s, v->a, depth + 1);
  return false;
}
/* Replaces a bounds-check-free counted loop `for i in 0..N` whose body only
   stores zero to 1 or 2 slices (`base[i] = 0`, element size 1/2/4/8) with
   hardware REP STOSB (`SO_FILLMEM`). Runs after `ssa_prove` when all bounds
   checks are already proven away and phis are sealed. */
bool ssa_zero_loops(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->debug_mode || !s->ctx->byte_fill || s->ctx->rv32 || s->ctx->t32)
    return false;
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t h_id = order[i];
    SsaBlock *h = &s->blocks[h_id];
    if (h->kind != SB_IF || h->control < 0 || h->preds.count != 2) continue;
    SsaValue *cmp = &s->values[h->control];
    if (cmp->dead || cmp->op != SO_CMP || cmp->block != h_id) continue;
    /* Match a straight-line body `body_id` (optionally followed by a single
       latch block `latch_id`) jumping back directly to `h_id`. */
    uint32_t body_id = UINT32_MAX, latch_id = UINT32_MAX, exit_id = UINT32_MAX;
    uint32_t entry_slot = UINT32_MAX, latch_slot = UINT32_MAX;
    for (unsigned s_idx = 0; s_idx < 2; ++s_idx) {
      uint32_t cand = h->succ[s_idx];
      if (cand == h_id || cand >= s->block_count) continue;
      SsaBlock *cb = &s->blocks[cand];
      if (cb->kind != SB_PLAIN || cb->preds.count != 1 || cb->preds.items[0] != h_id) continue;
      if (cb->succ[0] == h_id) {
        body_id = cand; latch_id = cand; exit_id = h->succ[1 - s_idx]; break;
      }
      uint32_t lcand = cb->succ[0];
      if (lcand != h_id && lcand != cand && lcand < s->block_count) {
        SsaBlock *lb = &s->blocks[lcand];
        if (lb->kind == SB_PLAIN && lb->succ[0] == h_id && lb->preds.count == 1 && lb->preds.items[0] == cand) {
          body_id = cand; latch_id = lcand; exit_id = h->succ[1 - s_idx]; break;
        }
      }
    }
    if (body_id == UINT32_MAX || exit_id == h_id || exit_id >= s->block_count) continue;
    if (h->preds.items[0] == latch_id) { latch_slot = 0; entry_slot = 1; }
    else if (h->preds.items[1] == latch_id) { latch_slot = 1; entry_slot = 0; }
    else continue;
    uint32_t entry_id = h->preds.items[entry_slot];
    if (entry_id >= s->block_count || s->blocks[entry_id].kind != SB_PLAIN) continue;
    /* Header must contain only one counter phi (0 -> i + 1) and the exit cmp. */
    int32_t iv_id = -1;
    bool h_ok = true;
    SSA_FOR_VAL(s, h, vid) {
      if (!h_ok) break;
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (v->op == SO_PHI) {
        if (iv_id >= 0) { h_ok = false; break; }
        iv_id = vid;
      } else if (vid != h->control && !(v->op == SO_CONST && v->cls == SC_INT)) h_ok = false;
    }
    if (!h_ok || iv_id < 0) continue;
    SsaValue *iv = &s->values[iv_id];
    uint64_t init_c = 0;
    if (ssa_val_count(s, iv) != 2 || !ssa_is_const(s, (int32_t)s->lists[ssa_val_list(s, iv) + entry_slot], &init_c) || init_c != 0) continue;
    int32_t step_id = (int32_t)s->lists[ssa_val_list(s, iv) + latch_slot];
    if (step_id < 0 || s->values[step_id].op != SO_ADD ||
        (s->values[step_id].block != body_id && s->values[step_id].block != latch_id)) continue;
    SsaValue *step = &s->values[step_id];
    uint64_t sc = 0;
    if (!((step->a == iv_id && ssa_is_const(s, step->b, &sc) && sc == 1) ||
          (step->b == iv_id && ssa_is_const(s, step->a, &sc) && sc == 1))) continue;
    /* Exit when iv >=u N (body runs while iv <u N). */
    bool body_on_yes = h->succ[0] == body_id;
    Cond body_cond = body_on_yes ? (Cond)cmp->cond : ssa_negate((Cond)cmp->cond);
    int32_t limit_id = -1;
    if (cmp->a == iv_id && body_cond == CC_B) limit_id = cmp->b;
    else if (cmp->b == iv_id && body_cond == CC_A) limit_id = cmp->a;
    if (limit_id < 0 || s->values[limit_id].block == h_id || s->values[limit_id].block == body_id ||
        s->values[limit_id].block == latch_id) continue;
    /* Body (+ optional latch) must contain only 1 or 2 zero stores to base[iv],
       the step, and pure address/const helpers. */
    int32_t bases[2] = {-1, -1};
    unsigned shifts[2] = {0, 0};
    unsigned store_count = 0;
    bool body_ok = true;
    uint32_t scan_blocks[2] = {body_id, latch_id};
    unsigned scan_n = body_id == latch_id ? 1 : 2;
    for (unsigned bi = 0; bi < scan_n && body_ok; ++bi) {
      SsaBlock *cur = &s->blocks[scan_blocks[bi]];
      SSA_FOR_VAL(s, cur, vid) {
        if (!body_ok) break;
        SsaValue *v = &s->values[vid];
        if (v->dead || vid == step_id || v->op == SO_CONST || v->op == SO_LEA || v->op == SO_COPY) continue;
        if (v->op == SO_STORE && store_count < 2 && v->c >= 0) {
          SsaValue *zv = &s->values[v->c];
          bool is_zero = (zv->op == SO_CONST && ssa_aux(s, zv) == 0);
          unsigned bits = (unsigned)(ssa_aux2(s, v) & 0xff);
          unsigned sh = bits == 8 ? 0 : bits == 16 ? 1 : bits == 32 ? 2 : bits == 64 ? 3 : 99;
          int32_t base = -1, idx = -1;
          uint8_t scale = 0;
          int64_t disp = ssa_aux(s, v);
          if (v->b >= 0) { base = v->a; idx = v->b; scale = v->scale; }
          else if (v->a >= 0 && s->values[v->a].op == SO_LEA) {
            SsaValue *lea = &s->values[v->a];
            base = lea->a; idx = lea->b; scale = lea->scale; disp += ssa_aux(s, lea);
          }
          if (is_zero && sh <= 3 && disp == 0 && idx == iv_id && scale == (1u << sh) &&
              base >= 0 && s->values[base].block != h_id && s->values[base].block != body_id &&
              s->values[base].block != latch_id) {
            bases[store_count] = base;
            shifts[store_count++] = sh;
            continue;
          }
        }
        body_ok = false;
      }
    }
    if (!body_ok || !store_count || !ssa_can_bypass_block(s, h_id, exit_id)) continue;
    /* Check exit_id has no phis referencing h_id's iv (can_bypass already guarantees no direct uses). */
    SsaBlock *eb = &s->blocks[exit_id];
    bool exit_ok = true;
    SSA_FOR_VAL(s, eb, vid) {
      SsaValue *ep = &s->values[vid];
      if (ep->op != SO_PHI) break;
      exit_ok = false;
      break;
    }
    if (!exit_ok) continue;
    /* Replace the loop in `entry_id` with dynamic SO_FILLMEM and jump to `exit_id`. */
    for (unsigned si = 0; si < store_count && !s->failed; ++si) {
      int32_t bytes = limit_id;
      if (shifts[si]) {
        int32_t sc_val = ssa_value(s, entry_id, SO_CONST, SC_INT, -1, -1, -1, shifts[si], 0);
        if (s->failed) return changed;
        ssa_block_append(s, entry_id, (uint32_t)sc_val);
        bytes = ssa_value(s, entry_id, SO_SHL, SC_INT, limit_id, sc_val, -1, 0, 0);
        if (s->failed) return changed;
        ssa_block_append(s, entry_id, (uint32_t)bytes);
      }
      int32_t fill = ssa_value(s, entry_id, SO_FILLMEM, SC_NONE, bases[si], bytes, -1, 0, 0);
      if (s->failed) return changed;
      s->has_zeromem = true;
      ssa_block_append(s, entry_id, (uint32_t)fill);
    }
    if (s->failed) return changed;
    s->blocks[entry_id].succ[0] = exit_id;
    eb = &s->blocks[exit_id];
    for (uint32_t ep = 0; ep < eb->preds.count; ++ep)
      if (eb->preds.items[ep] == h_id) eb->preds.items[ep] = entry_id;
    changed = true;
  }
  return changed;
}
/* An address operand with no operands of its own (a constant, frame or
   symbol address): a copy of it computes the same value anywhere. */
static bool ssa_rematerializable(const Ssa *s, const SsaValue *v) {
  return (v->op == SO_CONST && v->cls == SC_INT) || v->op == SO_FRAME || (v->op == SO_SYMBOL && ssa_aux2(s, v) != SYM_TLS);
}
static bool ssa_same_operand(Ssa *s, int32_t x, int32_t y) {
  if (x == y) return true;
  if (x < 0 || y < 0) return false;
  const SsaValue *a = &s->values[x], *b = &s->values[y];
  return ssa_rematerializable(s, a) && a->op == b->op && a->cls == b->cls && ssa_aux(s, a) == ssa_aux(s, b) && ssa_aux2(s, a) == ssa_aux2(s, b) &&
         a->c == b->c;
}
/* A load in `entry` (or along a straight single-predecessor dominator chain
   ending at `entry`) reading what load `id` reads, with no conflicting write
   after it, or -1. */
static int32_t ssa_entry_load(Ssa *s, uint32_t entry, uint32_t id) {
  const SsaValue *v = &s->values[id];
  SsaPlace vp = ssa_place(s, v);
  uint64_t vbytes = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
  uint32_t at = entry;
  for (unsigned hops = 0; hops < 16 && at < s->block_count; ++hops) {
    SsaBlock *e = &s->blocks[at];
    for (int32_t ov = e->last_val; ov >= 0; ov = s->val_links[ov].prev) {
      uint32_t other = (uint32_t)ov;
      const SsaValue *o = &s->values[other];
      if (o->dead) continue;
      if (ssa_value_writes(o)) {
        if (o->op != SO_STORE) return -1;
        SsaPlace op = ssa_place(s, o);
        uint64_t obytes = ((uint64_t)ssa_aux2(s, o) & 0xff) / 8;
        if (!ssa_places_disjoint(s, vp, vbytes, v->tbaa, op, obytes, o->tbaa)) return -1;
        continue;
      }
      if (o->op == SO_LOAD && other != id && o->cls == v->cls && ssa_aux2(s, o) == ssa_aux2(s, v)) {
        SsaPlace op = ssa_place(s, o);
        if (op.displacement == vp.displacement && op.scale == vp.scale &&
            ssa_same_operand(s, op.base, vp.base) && ssa_same_operand(s, op.index, vp.index))
          return (int32_t)other;
      }
    }
    if (e->preds.count != 1) break;
    uint32_t pred = e->preds.items[0];
    if (pred == at || pred >= s->block_count) break;
    at = pred;
  }
  return -1;
}
/* Whether *(base + off) (of `bytes` width) was already loaded or stored in a
   block `d` dominating `entry`, with no non-SO_STORE write (call/asm/clear/etc.)
   on any path from `d` to `entry` — proving the address is fault-free to access
   in `entry`. When `reuse_load` is non-NULL and no aliasing SO_STORE intervenes,
   also returns an identical dominating SO_LOAD to reuse directly. */
bool ssa_dom_pair(const Ssa *s, uint32_t a, uint32_t b);
static bool ssa_no_unknown_writes_between(const Ssa *s, uint32_t def_b, int32_t def_id, uint32_t entry) {
  if (def_b >= s->block_count || !ssa_dom_pair(s, def_b, entry)) return false;
  const SsaBlock *db = &s->blocks[def_b];
  bool after_def = (def_id < 0);
  SSA_FOR_VAL(s, db, uid) {
    if (uid == def_id) { after_def = true; continue; }
    if (!after_def) continue;
    const SsaValue *u = &s->values[uid];
    if (!u->dead && ssa_value_writes(u) && u->op != SO_STORE && u->op != SO_PARAM) return false;
  }
  if (def_b == entry) return true;
  uint32_t work[64], seen[64], top = 0, seen_n = 0, visits = 0;
  work[top++] = entry;
  seen[seen_n++] = entry;
  while (top) {
    uint32_t cur = work[--top];
    if (cur == def_b) continue;
    if (++visits > 48 || cur >= s->block_count) return false;
    const SsaBlock *cb = &s->blocks[cur];
    SSA_FOR_VAL(s, cb, uv) {
      const SsaValue *u = &s->values[uv];
      if (!u->dead && ssa_value_writes(u) && u->op != SO_STORE && u->op != SO_PARAM) return false;
    }
    if (!cb->preds.count) return false;
    for (uint32_t p = 0; p < cb->preds.count; ++p) {
      uint32_t pr = cb->preds.items[p];
      if (pr == def_b) continue;
      bool dup = false;
      for (uint32_t q = 0; q < seen_n; ++q) if (seen[q] == pr) { dup = true; break; }
      if (dup) continue;
      if (top >= 64 || seen_n >= 64) return false;
      seen[seen_n++] = pr;
      work[top++] = pr;
    }
  }
  return true;
}
/* Whether *(qbase + qoff) of `bytes` width addresses an element of a known
   slice/array `(base, length, stride)` whose index is already established `<u length`
   at `entry`, with no call/clear/asm between `base`'s definition and `entry`. */
static bool ssa_slice_access_safe(Ssa *s, uint32_t entry, int32_t qbase, int64_t qoff, uint64_t bytes) {
  if (!s->slice_bound_count || qbase < 0 || !bytes) return false;
  int64_t off = qoff;
  for (unsigned step = 0; step < 8 && qbase >= 0; ++step) {
    qbase = ssa_resolve(s, qbase);
    if (qbase < 0) return false;
    const SsaValue *qv = &s->values[qbase];
    uint64_t c = 0;
    if (qv->op == SO_COPY && qv->a >= 0) { qbase = qv->a; continue; }
    if (qv->op == SO_LEA && qv->a >= 0 && qv->b < 0) { off += ssa_aux(s, qv); qbase = qv->a; continue; }
    if (qv->op == SO_ADD && qv->cls == SC_INT && qv->a >= 0 && qv->b >= 0) {
      if (ssa_is_const(s, qv->b, &c)) { off += (int64_t)c; qbase = qv->a; continue; }
      if (ssa_is_const(s, qv->a, &c)) { off += (int64_t)c; qbase = qv->b; continue; }
    }
    break;
  }
  if (qbase < 0) return false;
  const SsaValue *qb = &s->values[qbase];
  if (qb->dead || (qb->op != SO_LEA && qb->op != SO_ADD) || qb->a < 0 || qb->b < 0) return false;
  off += (qb->op == SO_LEA ? ssa_aux(s, qb) : 0);
  if (off < 0) return false;
  uint8_t qscale = qb->op == SO_LEA ? qb->scale : 1;
  int32_t pairs[2][2] = {{qb->a, qb->b}, {qb->b, qb->a}};
  unsigned npairs = (qscale == 1) ? 2u : 1u;
  for (unsigned pi = 0; pi < npairs; ++pi) {
    int32_t ptr = ssa_resolve(s, pairs[pi][0]);
    int32_t idx_expr = ssa_resolve(s, pairs[pi][1]);
    if (ptr < 0 || idx_expr < 0 || s->values[ptr].dead) continue;
    for (uint32_t bi = 0; bi < s->slice_bound_count; ++bi) {
      int32_t sb_base = ssa_resolve(s, s->slice_bounds[bi].base);
      int32_t sb_len = ssa_resolve(s, s->slice_bounds[bi].length);
      uint32_t stride = s->slice_bounds[bi].stride;
      if (sb_base != ptr || sb_len < 0 || s->values[sb_len].dead) continue;
      if ((uint64_t)off + bytes > (uint64_t)stride) continue;
      int32_t index = -1;
      if (qscale == stride) {
        index = idx_expr;
      } else if (qscale == 1) {
        const SsaValue *iv = &s->values[idx_expr];
        uint64_t c = 0;
        if (iv->op == SO_MUL && iv->a >= 0 && iv->b >= 0) {
          if (ssa_is_const(s, iv->b, &c) && c == stride) index = ssa_resolve(s, iv->a);
          else if (ssa_is_const(s, iv->a, &c) && c == stride) index = ssa_resolve(s, iv->b);
        } else if (iv->op == SO_SHL && iv->a >= 0 && iv->b >= 0 &&
                   ssa_is_const(s, iv->b, &c) && c < 32 && (UINT64_C(1) << c) == stride) {
          index = ssa_resolve(s, iv->a);
        }
      }
      if (index < 0 || s->values[index].dead) continue;
      if (s->values[sb_base].block >= s->block_count || !ssa_dom_pair(s, s->values[sb_base].block, entry)) continue;
      if (!ssa_established(s, entry, UINT32_MAX, index, sb_len, CC_B)) continue;
      if (ssa_no_unknown_writes_between(s, s->values[sb_base].block, sb_base, entry))
        return true;
    }
  }
  return false;
}
static bool ssa_dom_access_safe(Ssa *s, uint32_t entry, int32_t base, int64_t off, uint64_t bytes,
                                uint8_t cls, int64_t aux2, uint8_t tbaa, bool need_store, int32_t *reuse_load) {
  if (reuse_load) *reuse_load = -1;
  if (!s->dom_valid || base < 0 || entry >= s->block_count) return false;
  int64_t root_off = 0;
  bool root_exact = true;
  int32_t root = ssa_ptr_root_off(s, base, &root_off, &root_exact);
  int32_t qbase = (root >= 0 && root_exact) ? root : ssa_resolve(s, base);
  int64_t qoff = (root >= 0 && root_exact) ? root_off + off : off;
  SsaPlace vp = {qbase, -1, 1, qoff};
  uint32_t d = entry;
  bool param_obj = qbase >= 0 && s->values[qbase].op == SO_PARAM && s->values[qbase].element_address && qoff >= 0;
  for (unsigned hop = 0; hop < 16 && d < s->block_count; ++hop) {
    SsaBlock *db = &s->blocks[d];
    int32_t match_id = -1;
    bool exact_off = false;
    for (int32_t ov = db->last_val; ov >= 0; ov = s->val_links[ov].prev) {
      const SsaValue *o = &s->values[ov];
      if (o->dead) continue;
      if (o->op != SO_STORE && (need_store || o->op != SO_LOAD)) continue;
      if (o->b >= 0) continue;
      uint64_t obytes = ((uint64_t)ssa_aux2(s, o) & 0xff) / 8;
      int64_t o_off = 0;
      bool o_exact = true;
      int32_t oroot = ssa_ptr_root_off(s, o->a, &o_off, &o_exact);
      int32_t obase = (oroot >= 0 && o_exact) ? oroot : ssa_resolve(s, o->a);
      int64_t ototal = (oroot >= 0 && o_exact) ? o_off + ssa_aux(s, o) : ssa_aux(s, o);
      if (obase != qbase) continue;
      if (ototal == qoff && obytes >= bytes) {
        match_id = ov;
        exact_off = true;
        break;
      }
      if (!need_store && param_obj && match_id < 0 && ototal >= qoff &&
          (uint64_t)ototal + obytes >= (uint64_t)qoff + bytes) {
        match_id = ov;
      }
    }
    if (match_id >= 0) {
      bool aliased = !exact_off, ok = true;
      for (int32_t uv = s->val_links[match_id].next; uv >= 0 && ok; uv = s->val_links[uv].next) {
        const SsaValue *u = &s->values[uv];
        if (u->dead || !ssa_value_writes(u)) continue;
        if (u->op != SO_STORE) { ok = false; break; }
        SsaPlace up = ssa_place(s, u);
        uint64_t ubytes = ((uint64_t)ssa_aux2(s, u) & 0xff) / 8;
        if (!ssa_places_disjoint(s, vp, bytes, tbaa, up, ubytes, u->tbaa)) aliased = true;
      }
      if (ok && d != entry) {
        uint32_t work[64], seen[64], top = 0, seen_n = 0, visits = 0;
        work[top++] = entry;
        seen[seen_n++] = entry;
        while (top && ok) {
          uint32_t cur = work[--top];
          if (cur == d) continue;
          if (++visits > 48 || cur >= s->block_count) { ok = false; break; }
          SsaBlock *cb = &s->blocks[cur];
          SSA_FOR_VAL(s, cb, uv) {
            const SsaValue *u = &s->values[uv];
            if (u->dead || !ssa_value_writes(u)) continue;
            if (u->op != SO_STORE) { ok = false; break; }
            SsaPlace up = ssa_place(s, u);
            uint64_t ubytes = ((uint64_t)ssa_aux2(s, u) & 0xff) / 8;
            if (!ssa_places_disjoint(s, vp, bytes, tbaa, up, ubytes, u->tbaa)) aliased = true;
          }
          if (!ok) break;
          if (!cb->preds.count) { ok = false; break; }
          for (uint32_t p = 0; p < cb->preds.count; ++p) {
            uint32_t pr = cb->preds.items[p];
            if (pr == d) continue;
            bool dup = false;
            for (uint32_t q = 0; q < seen_n; ++q) if (seen[q] == pr) { dup = true; break; }
            if (dup) continue;
            if (top >= 64 || seen_n >= 64) { ok = false; break; }
            seen[seen_n++] = pr;
            work[top++] = pr;
          }
        }
      }
      if (ok) {
        const SsaValue *mo = &s->values[match_id];
        if (!aliased && reuse_load && mo->op == SO_LOAD && mo->cls == cls && ssa_aux2(s, mo) == aux2)
          *reuse_load = match_id;
        return true;
      }
    }
    uint32_t nxt = db->idom;
    if (nxt == d) break;
    d = nxt;
  }
  /* A nonnull_params or nonnull_fields pointer points to a complete object of
     known size `deref_bytes[qbase]`; reading any offset inside [0, deref) is
     fault-free as long as no call/unknown write lies between its definition
     and `entry`. */
  uint32_t deref = (!need_store && qbase >= 0 && qoff >= 0) ? ssa_deref_bytes(s, qbase) : 0;
  if (deref && (uint64_t)qoff + bytes <= (uint64_t)deref &&
      ssa_no_unknown_writes_between(s, s->values[qbase].block, qbase, entry))
    return true;
  return false;
}
/* Loop-invariant loads. In a loop where nothing writes memory (no store,
   call, copy, fill, asm or volatile access), a load whose address comes from
   outside the loop reads the same bytes on every iteration. It moves to
   `entry` when that cannot add a memory access the program would not make:
   `entry` already reads the same place after its last write, so the loop's
   load takes that value; or the load is in the header with nothing before
   it there that can fail or read memory, so it runs on every entry before
   anything observable, and runs at the end of `entry` instead. Loads of
   `p.field`, `p.items.len` or a frame local in a probe loop then read memory
   once per loop instead of once per iteration. */
bool ssa_immutable_symbol(Ssa *s, int32_t id) {
  if (id < 0) return false;
  id = ssa_resolve(s, id);
  const SsaValue *v = &s->values[id];
  if (v->op != SO_SYMBOL || ssa_aux(s, v) < 0) return false;
  if (ssa_aux2(s, v) == SYM_LOCAL)
    return !s->ctx->profile_symbol || (uint64_t)ssa_aux(s, v) != s->ctx->profile_symbol;
  if (ssa_aux2(s, v) == SYM_GLOBAL) {
    for (size_t i = 0; i < s->ir->global_count; ++i)
      if ((uint64_t)ssa_aux(s, v) == s->ctx->global_symbols[i])
        return !s->ir->globals[i].foreign && s->ir->globals[i].is_const;
  }
  return false;
}
/* Loop-invariant 64-bit integer RMW scalar promotion: when a single-latch loop
   reads and writes one loop-invariant address *(base + off) whose every other
   memory op in the loop is proven TBAA/address-disjoint, promote *(base + off)
   into a loop-header phi register (loading in entry, storing back on each loop
   exit). Eliminates loop-carried store-to-load forwarding stalls like
   `*p.work_remaining -= 1` in finish_tree. */
bool ssa_dom_pair(const Ssa *s, uint32_t a, uint32_t b) {
  return s->dom_valid && a < s->block_count && b < s->block_count &&
         s->blocks[a].dom_in <= s->blocks[b].dom_in && s->blocks[b].dom_out <= s->blocks[a].dom_out;
}
/* Whether exit block `b` unconditionally overwrites `cp` (64-bit non-atomic)
   before any op that could read or observe `cp`. Also matches stores through a
   reloaded pointer that loads the exact same loop-invariant address as `cp.base`
   (e.g. `p.work_remaining.* = 0` after reloading `p.work_remaining` in a cold
   failure exit). */
static bool ssa_block_overwrites_place(Ssa *s, uint32_t b, SsaPlace cp, uint8_t tbaa) {
  if (b >= s->block_count) return false;
  bool cp_from_load = cp.base >= 0 && cp.index < 0 && s->values[cp.base].op == SO_LOAD &&
                      s->values[cp.base].b < 0 && !(ssa_aux2(s, &s->values[cp.base]) >> 9 & 1);
  SsaPlace cp_load_p = cp_from_load ? ssa_place(s, &s->values[cp.base]) : (SsaPlace){-1, -1, 1, 0};
  uint8_t cp_load_tbaa = cp_from_load ? s->values[cp.base].tbaa : TBAA_ANY;
  SsaBlock *blk = &s->blocks[b];
  SSA_FOR_VAL(s, blk, vid) {
    const SsaValue *v = &s->values[vid];
    if (v->dead || v->op == SO_PHI) continue;
    if (v->op == SO_STORE) {
      SsaPlace vp = ssa_place(s, v);
      bool same = ssa_same_place(s, cp, vp);
      if (!same && cp_from_load && vp.base >= 0 && vp.index < 0 && vp.displacement == cp.displacement &&
          s->values[vp.base].op == SO_LOAD && s->values[vp.base].b < 0 &&
          !(ssa_aux2(s, &s->values[vp.base]) >> 9 & 1) && ssa_aux2(s, &s->values[vp.base]) == ssa_aux2(s, &s->values[cp.base]) &&
          ssa_same_place(s, cp_load_p, ssa_place(s, &s->values[vp.base])))
        same = true;
      if (same && (ssa_aux2(s, v) & 0xff) == 64 && !(ssa_aux2(s, v) >> 9 & 1))
        return true;
      uint64_t vb = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
      if (!ssa_places_disjoint(s, cp, 8, tbaa, vp, vb, v->tbaa)) return false;
      if (cp_from_load && !ssa_places_disjoint(s, cp_load_p, 8, cp_load_tbaa, vp, vb, v->tbaa))
        cp_from_load = false;
      continue;
    }
    if (v->op == SO_LOAD) {
      SsaPlace vp = ssa_place(s, v);
      uint64_t vb = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
      if (!ssa_places_disjoint(s, cp, 8, tbaa, vp, vb, v->tbaa)) return false;
      continue;
    }
    if (v->effect) return false;
  }
  return false;
}
/* General loop-invariant 64-bit integer RMW scalar promotion (supports
   multi-latch and nested natural loops): when every memory op in a natural
   loop is either an exact 64-bit non-atomic access to `*(base + off)` or
   proven disjoint from it, promote `*(base + off)` into SSA phis inside the
   loop (loading once in `entry`, storing back only on dirty non-overwritten
   exit edges). Eliminates store-to-load forwarding stalls across nested loops
   such as `*p.work_remaining -= 1` in `finish_tree`. */
static bool ssa_promote_loop_mem(Ssa *s, const uint32_t *order, uint32_t n, uint32_t first,
                                 uint32_t header, uint32_t entry,
                                 const uint32_t *stamp, uint32_t mark) {
  if (!s->dom_valid) return false;
  if (s->blocks[entry].kind != SB_PLAIN || s->blocks[header].preds.count < 2) return false;
  uint32_t lblocks[64], lb_count = 0;
  uint32_t loads[128], stores[64], lc = 0, sc = 0;
  for (uint32_t j = first; j < n; ++j) {
    uint32_t b = order[j];
    if (stamp[b] != mark) continue;
    SsaBlock *blk = &s->blocks[b];
    if (blk->kind == SB_SWITCH || lb_count >= 64) return false;
    lblocks[lb_count++] = b;
    SSA_FOR_VAL(s, blk, vid) {
      uint32_t id = (uint32_t)vid;
      const SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if (v->op == SO_LOAD) {
        if (lc >= 128) return false;
        loads[lc++] = id;
      } else if (v->op == SO_STORE) {
        if (sc >= 64) return false;
        stores[sc++] = id;
      } else if (ssa_value_writes(v) || v->op == SO_CALL || v->op == SO_ASM) {
        return false;
      }
    }
  }
  if (!lc || !sc || !lb_count || lblocks[0] != header) return false;
  /* Verify single-entry natural loop: every non-header block has all preds inside the loop. */
  for (uint32_t li = 1; li < lb_count; ++li) {
    SsaBlock *blk = &s->blocks[lblocks[li]];
    if (!blk->preds.count) return false;
    for (uint32_t p = 0; p < blk->preds.count; ++p)
      if (stamp[blk->preds.items[p]] != mark) return false;
  }
  for (uint32_t si = 0; si < sc; ++si) {
    uint32_t st_id = stores[si];
    SsaValue *st = &s->values[st_id];
    SsaPlace cp = ssa_place(s, st);
    int32_t base = cp.base;
    int64_t off = cp.displacement;
    int32_t val_id = ssa_resolve(s, st->c);
    if (base < 0 || cp.index >= 0 || val_id < 0) continue;
    if ((ssa_aux2(s, st) & 0xff) != 64 || (ssa_aux2(s, st) >> 9 & 1)) continue;
    if (s->values[val_id].cls != SC_INT) continue;
    if (s->values[base].block < s->block_count && stamp[s->values[base].block] == mark) continue;
    uint8_t tbaa = st->tbaa;
    bool safe_r = s->values[base].op == SO_FRAME ||
                  ssa_dom_access_safe(s, entry, base, off, 8, SC_INT, ssa_aux2(s, st), tbaa, false, NULL);
    if (!safe_r) continue;
    bool safe_rw = s->values[base].op == SO_FRAME ||
                   ssa_dom_access_safe(s, entry, base, off, 8, SC_INT, ssa_aux2(s, st), tbaa, true, NULL);
    bool ok = true;
    bool match_store[64] = {0};
    uint32_t mlc = 0;
    int64_t load_mem = 0;
    for (uint32_t sj = 0; sj < sc && ok; ++sj) {
      const SsaValue *o = &s->values[stores[sj]];
      SsaPlace op = ssa_place(s, o);
      if (ssa_same_place(s, cp, op)) {
        int32_t oval = ssa_resolve(s, o->c);
        if ((ssa_aux2(s, o) & 0xff) != 64 || (ssa_aux2(s, o) >> 9 & 1) || oval < 0 || s->values[oval].cls != SC_INT) {
          ok = false; break;
        }
        match_store[sj] = true;
      } else {
        uint64_t ob = ((uint64_t)ssa_aux2(s, o) & 0xff) / 8;
        if (!ssa_places_disjoint(s, cp, 8, tbaa, op, ob, o->tbaa)) ok = false;
      }
    }
    for (uint32_t li = 0; li < lc && ok; ++li) {
      const SsaValue *o = &s->values[loads[li]];
      SsaPlace op = ssa_place(s, o);
      if (ssa_same_place(s, cp, op)) {
        if ((ssa_aux2(s, o) & 0xff) != 64 || (ssa_aux2(s, o) >> 9 & 1) || o->cls != SC_INT) { ok = false; break; }
        if (!mlc) load_mem = ssa_aux2(s, o);
        ++mlc;
      } else {
        uint64_t ob = ((uint64_t)ssa_aux2(s, o) & 0xff) / 8;
        if (!ssa_places_disjoint(s, cp, 8, tbaa, op, ob, o->tbaa)) ok = false;
      }
    }
    if (!ok || !mlc) continue;
    /* Compute may_out (some path executed a store) and must_out (every path executed a store). */
    bool blk_writes[64] = {0}, may_out[64] = {0}, must_out[64] = {0};
    for (uint32_t sj = 0; sj < sc; ++sj) {
      if (!match_store[sj]) continue;
      uint32_t sb = s->values[stores[sj]].block;
      for (uint32_t bi = 0; bi < lb_count; ++bi)
        if (lblocks[bi] == sb) { blk_writes[bi] = true; break; }
    }
    for (uint32_t bi = 0; bi < lb_count; ++bi) { may_out[bi] = blk_writes[bi]; must_out[bi] = true; }
    for (bool chg = true; chg;) {
      chg = false;
      for (uint32_t bi = 0; bi < lb_count; ++bi) {
        SsaBlock *blk = &s->blocks[lblocks[bi]];
        bool may_in = false;
        bool must_in = (bi != 0); /* entry pred of header has not written */
        for (uint32_t p = 0; p < blk->preds.count; ++p) {
          uint32_t pr = blk->preds.items[p];
          if (pr == entry) { must_in = false; continue; }
          uint32_t pi = UINT32_MAX;
          for (uint32_t q = 0; q < lb_count; ++q) if (lblocks[q] == pr) { pi = q; break; }
          if (pi == UINT32_MAX) { must_in = false; continue; }
          if (may_out[pi]) may_in = true;
          if (!must_out[pi]) must_in = false;
        }
        bool nm = may_in || blk_writes[bi];
        bool nu = must_in || blk_writes[bi];
        if (nm != may_out[bi]) { may_out[bi] = nm; chg = true; }
        if (nu != must_out[bi]) { must_out[bi] = nu; chg = true; }
      }
    }
    /* Check all loop exit edges. */
    struct { uint32_t from_idx, from, edge, to; bool need_wb; } exits[32];
    uint32_t ex_count = 0;
    for (uint32_t bi = 0; bi < lb_count && ok; ++bi) {
      uint32_t b = lblocks[bi];
      SsaBlock *blk = &s->blocks[b];
      unsigned ns = blk->kind == SB_IF ? 2 : blk->kind == SB_PLAIN ? 1 : 0;
      /* If `blk` branches on a loop-invariant condition and dominates every
         matching store in the loop (and executes no store itself before the
         branch), its exit edge can only ever be taken on iteration 0 before
         any store runs — never on iteration 1+! */
      bool inv_pre_store_exit = false;
      if (blk->kind == SB_IF && blk->control >= 0 && !blk_writes[bi]) {
        int32_t ctrl = ssa_resolve(s, blk->control);
        bool inv_ctrl = ctrl >= 0 && s->values[ctrl].block < s->block_count &&
                        stamp[s->values[ctrl].block] != mark;
        if (!inv_ctrl && ctrl >= 0 &&
            (s->values[ctrl].op == SO_CMP || s->values[ctrl].op == SO_EXT ||
             s->values[ctrl].op == SO_AND || s->values[ctrl].op == SO_XOR)) {
          int32_t ca = ssa_resolve(s, s->values[ctrl].a), cb = ssa_resolve(s, s->values[ctrl].b);
          bool oka = ca < 0 || (s->values[ca].block < s->block_count && stamp[s->values[ca].block] != mark);
          bool okb = cb < 0 || (s->values[cb].block < s->block_count && stamp[s->values[cb].block] != mark);
          inv_ctrl = (ca >= 0 || cb >= 0) && oka && okb;
        }
        if (inv_ctrl) {
          inv_pre_store_exit = true;
          for (uint32_t sj = 0; sj < sc && inv_pre_store_exit; ++sj)
            if (match_store[sj] && !ssa_dom_pair(s, b, s->values[stores[sj]].block))
              inv_pre_store_exit = false;
        }
      }
      for (unsigned e = 0; e < ns; ++e) {
        uint32_t to = blk->succ[e];
        if (to >= s->block_count || stamp[to] == mark) continue;
        if (ex_count >= 32) { ok = false; break; }
        bool need_wb = may_out[bi] && !inv_pre_store_exit && !ssa_block_overwrites_place(s, to, cp, tbaa);
        if (need_wb && !safe_rw && !must_out[bi]) { ok = false; break; }
        exits[ex_count].from_idx = bi; exits[ex_count].from = b; exits[ex_count].edge = e;
        exits[ex_count].to = to; exits[ex_count].need_wb = need_wb;
        ++ex_count;
      }
    }
    if (!ok || !ex_count) continue;
    /* Check single-pred ordering: any single-pred non-header block must follow its pred in RPO. */
    for (uint32_t bi = 1; bi < lb_count && ok; ++bi) {
      SsaBlock *blk = &s->blocks[lblocks[bi]];
      if (blk->preds.count == 1) {
        uint32_t pr = blk->preds.items[0];
        bool before = false;
        for (uint32_t q = 0; q < bi; ++q) if (lblocks[q] == pr) { before = true; break; }
        if (!before) ok = false;
      }
    }
    if (!ok) continue;
    /* Emit initial load in entry preheader. */
    int64_t store_mem = ssa_aux2(s, st);
    int32_t init = ssa_value(s, entry, SO_LOAD, SC_INT, base, -1, -1, off, load_mem);
    if (s->failed) return false;
    s->values[init].scale = 1;
    s->values[init].tbaa = tbaa;
    ssa_block_append(s, entry, (uint32_t)init);
    /* Create phis at header and every multi-predecessor block inside the loop. */
    int32_t phi_at[64], out_val[64];
    for (uint32_t bi = 0; bi < lb_count; ++bi) { phi_at[bi] = -1; out_val[bi] = -1; }
    for (uint32_t bi = 0; bi < lb_count; ++bi) {
      uint32_t b = lblocks[bi];
      if (bi != 0 && s->blocks[b].preds.count < 2) continue;
      int32_t phi = ssa_value(s, b, SO_PHI, SC_INT, -1, -1, -1, 0, 0);
      if (s->failed) return false;
      uint32_t pc = s->blocks[b].preds.count;
      int32_t zeros[64];
      if (pc > 64) return false;
      for (uint32_t p = 0; p < pc; ++p) zeros[p] = init;
      ssa_set_val_list(s, &s->values[phi], ssa_list(s, zeros, pc));
      ssa_set_val_count(s, &s->values[phi], pc);
      if (s->failed) return false;
      ssa_block_prepend(s, b, (uint32_t)phi);
      phi_at[bi] = phi;
    }
    /* Rewrite all matching loads & stores in RPO order across the loop. */
    for (uint32_t bi = 0; bi < lb_count; ++bi) {
      uint32_t b = lblocks[bi];
      SsaBlock *blk = &s->blocks[b];
      int32_t cur = phi_at[bi];
      if (cur < 0) {
        uint32_t pr = blk->preds.items[0];
        for (uint32_t q = 0; q < bi; ++q) if (lblocks[q] == pr) { cur = out_val[q]; break; }
      }
      SSA_FOR_VAL(s, blk, vid) {
        uint32_t id = (uint32_t)vid;
        SsaValue *v = &s->values[id];
        if (v->dead) continue;
        if (v->op == SO_LOAD && ssa_same_place(s, cp, ssa_place(s, v))) {
          ssa_replace(s, id, cur);
          v->dead = true;
        } else if (v->op == SO_STORE && ssa_same_place(s, cp, ssa_place(s, v))) {
          cur = ssa_resolve(s, v->c);
          v->dead = true;
        }
      }
      out_val[bi] = cur;
    }
    /* Wire all phi operands from predecessor out_vals (or `init` for `entry`). */
    for (uint32_t bi = 0; bi < lb_count; ++bi) {
      if (phi_at[bi] < 0) continue;
      SsaBlock *blk = &s->blocks[lblocks[bi]];
      SsaValue *phi = &s->values[phi_at[bi]];
      for (uint32_t p = 0; p < blk->preds.count; ++p) {
        uint32_t pr = blk->preds.items[p];
        int32_t pv = init;
        if (pr != entry) {
          for (uint32_t q = 0; q < lb_count; ++q)
            if (lblocks[q] == pr) { pv = out_val[q]; break; }
        }
        s->lists[ssa_val_list(s, phi) + p] = (uint32_t)pv;
      }
    }
    /* Collapse any trivial phis created above. */
    for (bool chg = true; chg;) {
      chg = false;
      for (uint32_t bi = 0; bi < lb_count; ++bi) {
        if (phi_at[bi] < 0) continue;
        int32_t pid = phi_at[bi];
        SsaValue *phi = &s->values[pid];
        if (phi->dead || phi->op != SO_PHI) continue;
        int32_t same = -1; bool unique = true;
        for (uint32_t p = 0; p < ssa_val_count(s, phi); ++p) {
          int32_t op = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, phi) + p]);
          if (op == pid || op == same) continue;
          if (same >= 0) { unique = false; break; }
          same = op;
        }
        if (unique && same >= 0) {
          ssa_replace(s, pid, same);
          s->values[pid].dead = true;
          chg = true;
        }
      }
    }
    /* Emit writeback store on each dirty non-overwritten loop exit edge. */
    for (uint32_t ei = 0; ei < ex_count; ++ei) {
      if (!exits[ei].need_wb) continue;
      uint32_t from = exits[ei].from, edge = exits[ei].edge, to = exits[ei].to;
      int32_t wval = ssa_resolve(s, out_val[exits[ei].from_idx]);
      if (s->blocks[to].preds.count == 1) {
        int32_t wb = ssa_value(s, to, SO_STORE, SC_NONE, base, -1, wval, off, store_mem);
        if (s->failed) return true;
        s->values[wb].scale = 1;
        s->values[wb].tbaa = tbaa;
        int32_t pos = s->blocks[to].first_val;
        while (pos >= 0 && s->values[pos].op == SO_PHI) pos = s->val_links[pos].next;
        ssa_block_insert_before(s, to, pos, (uint32_t)wb);
      } else {
        uint32_t split = ssa_block(s);
        if (s->failed) return true;
        s->blocks[split].kind = SB_PLAIN;
        s->blocks[split].succ[0] = to;
        s->blocks[split].succ[1] = UINT32_MAX;
        s->blocks[split].cold = s->blocks[to].cold;
        s->blocks[split].reachable = true;
        ssa_push(s, &s->blocks[split].preds, from);
        if (s->failed) return true;
        int32_t wb = ssa_value(s, split, SO_STORE, SC_NONE, base, -1, wval, off, store_mem);
        if (s->failed) return true;
        s->values[wb].scale = 1;
        s->values[wb].tbaa = tbaa;
        ssa_block_append(s, split, (uint32_t)wb);
        s->blocks[from].succ[edge] = split;
        SsaList *tp = &s->blocks[to].preds;
        for (uint32_t p = 0; p < tp->count; ++p)
          if (tp->items[p] == from) { tp->items[p] = split; break; }
        s->cfg_dirty = true;
      }
    }
    s->dom_valid = false;
    if (s->ctx->optimization_remarks)
      fprintf(stderr, "remark: %s: promoted loop-invariant memory slot to register phi\n", s->f->name);
    return true;
  }
  return false;
}
/* Loop-header bounds-check hoisting via min_u(limit, len):
   When a counted loop header tests `idx <u limit` (loop-invariant `limit`) and
   its first body block begins (before any other effect) with `SO_CHECK(idx <u len)`
   for loop-invariant `len`, clamp the loop trip limit in `entry` to
   `bound = min_u(limit, len)`, delete the in-body check, and check `idx >=u limit`
   once on the loop-exit edge (which fails iff `len < limit` and `idx` reached `len`). */
static bool ssa_hoist_bounds_min(Ssa *s, uint32_t header, uint32_t entry,
                                 const uint32_t *stamp, uint32_t mark) {
  if (s->ctx->debug_mode || s->ctx->rv32 || s->ctx->t32 || !ssa_pass_on("hoist_checks")) return false;
  if (s->blocks[entry].kind != SB_PLAIN) return false;
  SsaBlock *h = &s->blocks[header];
  if (h->kind != SB_IF || h->control < 0) return false;
  SsaValue *hcmp = &s->values[h->control];
  if (hcmp->dead || hcmp->op != SO_CMP || hcmp->block != header) return false;
  uint32_t body_id = UINT32_MAX, exit_id = UINT32_MAX;
  bool body_on_yes = true;
  /* Identify the `idx <u limit` body arm even when the header is shared with
     an enclosing outer loop (so `exit_id` may also be marked inside the outer loop). */
  for (unsigned side = 0; side < 2; ++side) {
    uint32_t cand_body = h->succ[side], cand_exit = h->succ[1 - side];
    if (cand_body == header || cand_exit == header ||
        cand_body >= s->block_count || cand_exit >= s->block_count) continue;
    if (stamp[cand_body] != mark) continue;
    if (s->blocks[cand_body].preds.count != 1 || s->blocks[cand_body].preds.items[0] != header) continue;
    Cond ec = (side == 0) ? (Cond)hcmp->cond : ssa_negate((Cond)hcmp->cond);
    if (ec != CC_B && ec != CC_A) continue;
    body_id = cand_body; exit_id = cand_exit; body_on_yes = (side == 0);
    break;
  }
  if (body_id == UINT32_MAX) return false;
  SsaBlock *body = &s->blocks[body_id];
  Cond enter_cond = body_on_yes ? (Cond)hcmp->cond : ssa_negate((Cond)hcmp->cond);
  int32_t idx = -1, limit = -1;
  if (enter_cond == CC_B) { idx = ssa_resolve(s, hcmp->a); limit = ssa_resolve(s, hcmp->b); }
  else if (enter_cond == CC_A) { idx = ssa_resolve(s, hcmp->b); limit = ssa_resolve(s, hcmp->a); }
  else return false;
  if (idx < 0 || limit < 0 || s->values[limit].block >= s->block_count || stamp[s->values[limit].block] == mark)
    return false;
  if (s->values[idx].block >= s->block_count ||
      (s->values[idx].block != header && stamp[s->values[idx].block] == mark))
    return false;
  int32_t chk_id = -1, len = -1;
  SSA_FOR_VAL(s, body, vid) {
    SsaValue *bv = &s->values[vid];
    if (bv->dead || ssa_pure(s, bv)) continue;
    if (bv->op == SO_CHECK) {
      int32_t ca = ssa_resolve(s, bv->a), cb = ssa_resolve(s, bv->b);
      int32_t cand_len = -1;
      if (bv->cond == CC_B && ca == idx && cb >= 0) cand_len = cb;
      else if (bv->cond == CC_A && cb == idx && ca >= 0) cand_len = ca;
      if (cand_len >= 0 && cand_len != limit &&
          s->values[cand_len].block < s->block_count && stamp[s->values[cand_len].block] != mark) {
        chk_id = vid;
        len = cand_len;
        break;
      }
      return false;
    }
    if (bv->effect) return false;
  }
  if (chk_id < 0 || len < 0) return false;
  int64_t chk_aux = ssa_aux(s, &s->values[chk_id]);
  uint32_t chk_origin = ssa_check_origin(s, (uint32_t)chk_id);
  uint32_t chk_pos = ssa_value_pos(s, (uint32_t)chk_id);
  int32_t min_cmp = ssa_value(s, entry, SO_CMP, SC_INT, limit, len, -1, 0, 0);
  if (s->failed) return false;
  s->values[min_cmp].cond = CC_B;
  int32_t bound = ssa_value(s, entry, SO_SELECT, SC_INT, min_cmp, limit, len, 0, 0);
  if (s->failed) return false;
  ssa_block_append(s, entry, (uint32_t)min_cmp);
  ssa_block_append(s, entry, (uint32_t)bound);
  int32_t new_cmp = ssa_value(s, header, SO_CMP, SC_INT, idx, bound, -1, 0, 0);
  if (s->failed) return false;
  s->values[new_cmp].cond = body_on_yes ? CC_B : CC_AE;
  ssa_block_append(s, header, (uint32_t)new_cmp);
  s->blocks[header].control = new_cmp;
  s->values[chk_id].dead = true;
  s->values[chk_id].effect = false;
  /* Guard the header-false exit edge: if idx < limit on exit, then len < limit
     and idx reached len, so the original loop would have entered body and panicked. */
  uint32_t exit_chk = ssa_block(s);
  if (s->failed) return true;
  s->blocks[exit_chk].kind = SB_PLAIN;
  s->blocks[exit_chk].succ[0] = exit_id;
  s->blocks[exit_chk].succ[1] = UINT32_MAX;
  s->blocks[exit_chk].cold = s->blocks[exit_id].cold;
  s->blocks[exit_chk].reachable = true;
  ssa_push(s, &s->blocks[exit_chk].preds, header);
  if (s->failed) return true;
  int32_t ec = ssa_value(s, exit_chk, SO_CHECK, SC_NONE, idx, limit, -1, chk_aux, 0);
  if (s->failed) return true;
  s->values[ec].cond = CC_AE;
  ssa_set_check_origin(s, (uint32_t)ec, chk_origin);
  if (chk_pos) ssa_set_value_pos(s, (uint32_t)ec, chk_pos);
  ssa_block_append(s, exit_chk, (uint32_t)ec);
  uint32_t exit_edge = body_on_yes ? 1 : 0;
  s->blocks[header].succ[exit_edge] = exit_chk;
  SsaList *ep = &s->blocks[exit_id].preds;
  for (uint32_t p = 0; p < ep->count; ++p)
    if (ep->items[p] == header) { ep->items[p] = exit_chk; break; }
  s->cfg_dirty = true;
  s->dom_valid = false;
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: hoisted loop bounds check via min(limit, len)\n", s->f->name);
  return true;
}
static bool ssa_hoist_loads(Ssa *s, const uint32_t *order, uint32_t n, uint32_t first, const uint32_t *chain,
                            uint32_t chain_count, uint32_t entry, const uint32_t *stamp, uint32_t mark) {
  /* Collect all writes in the loop. If only SO_STORE writes exist (up to 32),
     a loop-invariant load proven disjoint from every store can still hoist;
     reads from immutable const globals / literal pools can hoist even across
     calls and arbitrary writes. */
  uint32_t loop_stores[32], loop_store_count = 0;
  bool unknown_writes = false;
  for (uint32_t j = first; j < n && !unknown_writes; ++j) {
    uint32_t b = order[j];
    if (stamp[b] != mark) continue;
    SsaBlock *block = &s->blocks[b];
    SSA_FOR_VAL(s, block, wid) {
      const SsaValue *v = &s->values[wid];
      if (v->dead || !ssa_value_writes(v)) continue;
      if (v->op != SO_STORE || loop_store_count >= 32) { unknown_writes = true; break; }
      loop_stores[loop_store_count++] = (uint32_t)wid;
    }
  }
  uint32_t chain_at = 0;
  bool chain_ok = true;
  bool changed = false;
  for (uint32_t j = first; j < n && !s->failed; ++j) {
    uint32_t b = order[j];
    if (stamp[b] != mark) continue;
    /* On that path, the prefix before a load runs nothing that can fail
       or touch memory, except loads already moved. */
    bool clean = chain_ok && chain_at < chain_count && chain[chain_at] == b;
    bool in_chain = clean;
    SSA_FOR_VAL_SAFE(s, &s->blocks[b], vid, nxt) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if (v->op != SO_LOAD) {
        if (v->op != SO_PHI && !ssa_pure(s, v)) clean = false;
        continue;
      }
      bool invariant = true;
      int32_t operands[2] = {ssa_resolve(s, v->a), ssa_resolve(s, v->b)};
      v->a = operands[0];
      v->b = operands[1];
      bool imm = operands[0] >= 0 && operands[1] < 0 && ssa_immutable_symbol(s, operands[0]);
      if (!imm && unknown_writes) invariant = false;
      for (unsigned o = 0; o < 2 && invariant; ++o) {
        int32_t op = operands[o];
        if (op >= 0 && stamp[s->values[op].block] == mark &&
            !ssa_rematerializable(s, &s->values[op]) &&
            !(s->values[op].op == SO_SYMBOL && ssa_aux2(s, &s->values[op]) != SYM_TLS))
          invariant = false;
      }
      if (invariant && !imm && loop_store_count) {
        SsaPlace lp = ssa_place(s, v);
        uint64_t lbytes = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
        for (uint32_t si = 0; si < loop_store_count && invariant; ++si) {
          const SsaValue *st = &s->values[loop_stores[si]];
          SsaPlace sp = ssa_place(s, st);
          uint64_t sbytes = ((uint64_t)ssa_aux2(s, st) & 0xff) / 8;
          if (!ssa_places_disjoint(s, lp, lbytes, v->tbaa, sp, sbytes, st->tbaa)) invariant = false;
        }
      }
      int32_t same = invariant ? ssa_entry_load(s, entry, id) : -1;
      bool dom_safe = false;
      if (invariant && same < 0 && v->a >= 0 && v->b < 0) {
        uint64_t lbytes = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
        dom_safe = ssa_dom_access_safe(s, entry, v->a, ssa_aux(s, v), lbytes, v->cls, ssa_aux2(s, v), v->tbaa, false, &same);
      }
      if (same >= 0) {
        ssa_replace(s, id, same);
        s->values[id].dead = true;
        ssa_block_unlink(s, b, id);
        changed = true;
        continue;
      }
      bool safe_addr = dom_safe || (v->a >= 0 && v->b < 0 &&
                       (s->values[v->a].op == SO_FRAME ||
                        (s->values[v->a].op == SO_SYMBOL && ssa_aux2(s, &s->values[v->a]) != SYM_TLS)));
      if (invariant && !clean && !safe_addr && v->a >= 0 && v->b < 0 && s->slice_bound_count > 0 && s->dom_valid) {
        uint64_t lbytes = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
        safe_addr = ssa_slice_access_safe(s, entry, v->a, ssa_aux(s, v), lbytes);
      }
      if (!invariant || (!clean && !safe_addr)) {
        clean = false;
        continue;
      }
      /* Operands computed in the loop get copies in `entry`. */
      for (unsigned o = 0; o < 2 && !s->failed; ++o) {
        int32_t op = o ? s->values[id].b : s->values[id].a;
        if (op < 0 || stamp[s->values[op].block] != mark) continue;
        SsaValue original = s->values[op];
        int32_t copy = ssa_value(s, entry, (SsaOp)original.op, original.cls, original.a, original.b, original.c,
                                 ssa_aux(s, &original), ssa_aux2(s, &original));
        if (s->failed) return changed;
        s->values[copy].retain_constant = original.retain_constant;
        s->values[copy].defined_global = original.defined_global;
        ssa_block_append(s, entry, (uint32_t)copy);
        if (o) s->values[id].b = copy;
        else s->values[id].a = copy;
      }
      if (s->failed) return changed;
      ssa_block_unlink(s, b, id);
      ssa_block_append(s, entry, id);
      changed = true;
    }
    if (in_chain) { chain_ok = clean; ++chain_at; }
  }
  if (changed && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: loop-invariant loads moved out of a loop that writes no memory\n", s->f->name);
  return changed;
}
/* Loop-invariant code motion: pure values whose operands come from outside
   a loop move to the block that enters the loop. Loads move only from loops
   that write no memory (ssa_hoist_loads), and checks only where no other
   failure or memory effect can come first, so panics and memory effects
   keep their order. Calls stay where they are. */
bool ssa_hoist(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t stamp_cap = s->block_count + 64;
  uint32_t *stamp = ssa_temp_zero(s, (size_t)stamp_cap * sizeof(uint32_t)), *work = ssa_temp(s, ((size_t)stamp_cap + 1) * sizeof(uint32_t));
  if (!stamp || !work) { ssa_out_of_memory(s); return false; }
  bool changed = false;
  uint32_t mark = 0, guards_added = 0;
  for (uint32_t i = n; i-- > 0;) {
    uint32_t header = order[i];
    SsaBlock *h = &s->blocks[header];
    /* A header has one predecessor before it in the order and back edges. */
    uint32_t entry = UINT32_MAX, entries = 0, latches = 0;
    for (uint32_t p = 0; p < h->preds.count; ++p) {
      uint32_t pred = h->preds.items[p];
      if (s->blocks[pred].order >= h->order) ++latches;
      else { entry = pred; ++entries; }
    }
    if (!latches || !entries) continue;
    /* LoopSimplify: when a loop header has multiple outside entries (e.g. an
       early `if` that merges directly into the loop header), create a single
       SB_PLAIN preheader so LICM, load hoisting, and min(limit, len) bounds
       hoisting can fire on the loop. */
    if (entries > 1) {
      if (entries > 16 || s->block_count + 1 >= stamp_cap) continue;
      bool can_merge = true;
      for (uint32_t p = 0; p < h->preds.count && can_merge; ++p) {
        uint32_t pred = h->preds.items[p];
        if (s->blocks[pred].order >= h->order) continue;
        SsaBlock *pb = &s->blocks[pred];
        if (pb->kind != SB_PLAIN && pb->kind != SB_IF) can_merge = false;
      }
      if (!can_merge) continue;
      uint32_t pre_id = ssa_block(s);
      if (s->failed || pre_id >= stamp_cap) return changed;
      s->blocks[pre_id].kind = SB_PLAIN;
      s->blocks[pre_id].succ[0] = header;
      s->blocks[pre_id].succ[1] = UINT32_MAX;
      s->blocks[pre_id].order = s->blocks[header].order > 0 ? s->blocks[header].order - 1 : 0;
      s->blocks[pre_id].cold = s->blocks[header].cold;
      s->blocks[pre_id].reachable = true;
      uint32_t out_slots[16], out_preds[16], out_n = 0;
      uint32_t in_slots[64], in_preds[64], in_n = 0;
      h = &s->blocks[header];
      for (uint32_t p = 0; p < h->preds.count; ++p) {
        uint32_t pred = h->preds.items[p];
        if (s->blocks[pred].order < h->order) {
          out_slots[out_n] = p; out_preds[out_n] = pred; ++out_n;
        } else if (in_n < 64) {
          in_slots[in_n] = p; in_preds[in_n] = pred; ++in_n;
        } else { can_merge = false; break; }
      }
      if (!can_merge || out_n != entries) continue;
      for (uint32_t oi = 0; oi < out_n; ++oi) {
        uint32_t pred = out_preds[oi];
        ssa_push(s, &s->blocks[pre_id].preds, pred);
        SsaBlock *pb = &s->blocks[pred];
        unsigned ns = pb->kind == SB_IF ? 2 : 1;
        for (unsigned e = 0; e < ns; ++e)
          if (pb->succ[e] == header) pb->succ[e] = pre_id;
      }
      if (s->failed) return changed;
      /* Split each header phi into a preheader phi over outside entries + reduced header phi. */
      h = &s->blocks[header];
      SSA_FOR_VAL(s, h, vid) {
        if (s->failed) break;
        uint32_t pid = (uint32_t)vid;
        if (s->values[pid].op != SO_PHI) break;
        uint8_t cls = s->values[pid].cls;
        uint32_t old_list = ssa_val_list(s, &s->values[pid]);
        int32_t pre_ops[16], new_ops[65];
        for (uint32_t oi = 0; oi < out_n; ++oi) pre_ops[oi] = (int32_t)s->lists[old_list + out_slots[oi]];
        int32_t pre_phi = ssa_value(s, pre_id, SO_PHI, cls, -1, -1, -1, 0, 0);
        if (s->failed) return changed;
        ssa_set_val_list(s, &s->values[pre_phi], ssa_list(s, pre_ops, out_n));
        ssa_set_val_count(s, &s->values[pre_phi], out_n);
        if (s->failed) return changed;
        ssa_block_append(s, pre_id, (uint32_t)pre_phi);
        new_ops[0] = pre_phi;
        for (uint32_t ii = 0; ii < in_n; ++ii) new_ops[1 + ii] = (int32_t)s->lists[old_list + in_slots[ii]];
        uint32_t nlist = ssa_list(s, new_ops, 1 + in_n);
        if (s->failed) return changed;
        ssa_set_val_list(s, &s->values[pid], nlist);
        ssa_set_val_count(s, &s->values[pid], 1 + in_n);
      }
      h = &s->blocks[header];
      h->preds.count = 0;
      ssa_push(s, &h->preds, pre_id);
      for (uint32_t ii = 0; ii < in_n; ++ii) ssa_push(s, &h->preds, in_preds[ii]);
      s->cfg_dirty = true;
      s->dom_valid = false;
      entry = pre_id;
      changed = true;
    }
    /* Ensure loops entered from a branch (`SB_IF`, e.g. right after an early
       `if err { return }` guard) get a dedicated `SB_PLAIN` preheader so pure
       values, TBAA-invariant loads, and checks can hoist out of them. */
    if (s->blocks[entry].kind != SB_PLAIN) {
      if (s->blocks[entry].kind != SB_IF || s->block_count + 1 >= stamp_cap) continue;
      SsaBlock *eb = &s->blocks[entry];
      uint32_t edge = (eb->succ[0] == header) ? 0 : (eb->succ[1] == header) ? 1 : 2;
      if (edge == 2 || (eb->succ[0] == header && eb->succ[1] == header)) continue;
      uint32_t pre_id = ssa_block(s);
      if (s->failed || pre_id >= stamp_cap) return changed;
      s->blocks[pre_id].kind = SB_PLAIN;
      s->blocks[pre_id].succ[0] = header;
      s->blocks[pre_id].idom = entry;
      s->blocks[pre_id].order = s->blocks[entry].order;
      s->blocks[pre_id].cold = s->blocks[entry].cold;
      s->blocks[pre_id].reachable = true;
      ssa_push(s, &s->blocks[pre_id].preds, entry);
      if (s->failed) return changed;
      s->blocks[entry].succ[edge] = pre_id;
      h = &s->blocks[header];
      for (uint32_t p = 0; p < h->preds.count; ++p)
        if (h->preds.items[p] == entry) h->preds.items[p] = pre_id;
      h->idom = pre_id;
      s->cfg_dirty = true;
      s->dom_valid = false;
      entry = pre_id;
      changed = true;
    }
    /* The loop: blocks reaching a latch without passing the header. */
    ++mark;
    uint32_t top = 0;
    stamp[header] = mark;
    for (uint32_t p = 0; p < h->preds.count; ++p) {
      uint32_t pred = h->preds.items[p];
      if (s->blocks[pred].order >= h->order && stamp[pred] != mark) { stamp[pred] = mark; work[top++] = pred; }
    }
    while (top) {
      SsaBlock *x = &s->blocks[work[--top]];
      for (uint32_t p = 0; p < x->preds.count; ++p) {
        uint32_t pred = x->preds.items[p];
        if (stamp[pred] != mark) { stamp[pred] = mark; work[top++] = pred; }
      }
    }
    if (!s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32)
      (void)ssa_retain_loop_constant(s, order, n, stamp, mark);
    for (uint32_t j = i; j < n; ++j) {
      uint32_t b = order[j];
      if (stamp[b] != mark || s->blocks[b].cold) continue;
      SsaBlock *block = &s->blocks[b];
      SSA_FOR_VAL_SAFE(s, block, vid, nxt) {
        uint32_t id = (uint32_t)vid;
        SsaValue *v = &s->values[id];
        bool invariant = ssa_pure(s, v) && !(v->op == SO_CONST && v->cls == SC_INT && !v->retain_constant) &&
                         !ssa_remat_sym(s, v) && v->op != SO_FRAME;
        uint32_t count = 0, constants = 0;
        if (invariant) {
          count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t o = 0; o < count && invariant; ++o) {
            int32_t op = *ssa_slots[o];
            if (op < 0 || stamp[s->values[op].block] != mark) continue;
            /* A small integer constant or rematerializable symbol stays in the
               loop; the hoisted value takes a copy of it. */
            if ((s->values[op].op == SO_CONST && s->values[op].cls == SC_INT) ||
                ssa_remat_sym(s, &s->values[op])) ++constants;
            else invariant = false;
          }
        }
        if (!invariant) continue;
        for (uint32_t o = 0; o < count && constants; ++o) {
          ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
          int32_t op = *ssa_slots[o];
          if (op < 0 || stamp[s->values[op].block] != mark) continue;
          SsaValue original = s->values[op];
          int32_t copy = ssa_value(s, entry, (SsaOp)original.op, original.cls, original.a, original.b, original.c,
                                   ssa_aux(s, &original), ssa_aux2(s, &original));
          if (s->failed) return changed;
          s->values[copy].retain_constant = original.retain_constant;
          s->values[copy].defined_global = original.defined_global;
          ssa_block_append(s, entry, (uint32_t)copy);
          ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
          *ssa_slots[o] = copy;
          --constants;
        }
        ssa_block_unlink(s, b, id);
        ssa_block_append(s, entry, id);
        changed = true;
      }
    }
    /* The header and the blocks it falls straight into: they run on every
       entry, in this order. */
    uint32_t chain[8], chain_count = 0;
    for (uint32_t at = header; chain_count < 8;) {
      chain[chain_count++] = at;
      SsaBlock *x = &s->blocks[at];
      if (x->kind != SB_PLAIN || x->succ[0] >= s->block_count || stamp[x->succ[0]] != mark) break;
      at = x->succ[0];
      if (at == header || s->blocks[at].preds.count != 1) break;
    }
    if (ssa_pass_on("hoist_loads") && ssa_hoist_loads(s, order, n, i, chain, chain_count, entry, stamp, mark))
      changed = true;
    if (s->failed) return changed;
    if (s->block_count + 1 < stamp_cap && ssa_hoist_bounds_min(s, header, entry, stamp, mark)) changed = true;
    /* Hoist loop-invariant SO_CHECKs from `header` itself unconditionally into
       `entry`: a loop header always executes on entry from `entry`, so moving
       invariant checks before any side effect needs no trip guard. Past the
       header, along the blocks it falls straight into, only while nothing
       before the check can fail or read memory: then no other failure can
       come first. */
    bool hstop = false, effects = false;
    for (uint32_t ci = 0; ci < chain_count && !hstop && !(ci && effects) && !s->ctx->debug_mode &&
                          ssa_pass_on("hoist_checks"); ++ci) {
      uint32_t cb_id = chain[ci];
      h = &s->blocks[cb_id];
      SSA_FOR_VAL_SAFE(s, h, hvid, nxt) {
        uint32_t hid = (uint32_t)hvid;
        SsaValue *hv = &s->values[hid];
        if (!hstop && !hv->dead && hv->op != SO_CHECK && hv->effect) {
          effects = true;
          if (ci) hstop = true;
        }
        if (!hstop && !hv->dead) {
          if (hv->op == SO_CALL || hv->op == SO_PANIC || hv->op == SO_TRAP || hv->op == SO_VLOOP ||
              hv->op == SO_VLOAD || hv->op == SO_VSTORE ||
              (hv->op == SO_ASM && s->asm_blocks[ssa_aux(s, hv)].memory)) hstop = true;
          else if (hv->op == SO_STORE && !ssa_is_frame_addr(s, hv->a, 0)) hstop = true;
          else if (hv->op == SO_CHECK) {
            bool inv = true;
            uint32_t oc = ssa_operands(s, hid, ssa_slots, SSA_MAX_OPERANDS);
            for (uint32_t o = 0; o < oc && inv; ++o) {
              int32_t op = *ssa_slots[o];
              if (op >= 0 && stamp[s->values[op].block] == mark &&
                  !(s->values[op].op == SO_CONST && s->values[op].cls == SC_INT)) inv = false;
            }
            if (inv) {
              for (uint32_t o = 0; o < oc; ++o) {
                ssa_operands(s, hid, ssa_slots, SSA_MAX_OPERANDS);
                int32_t op = *ssa_slots[o];
                if (op >= 0 && stamp[s->values[op].block] == mark) {
                  SsaValue orig = s->values[op];
                  int32_t copy = ssa_value(s, entry, SO_CONST, orig.cls, -1, -1, -1, ssa_aux(s, &orig), ssa_aux2(s, &orig));
                  if (s->failed) return changed;
                  ssa_block_append(s, entry, (uint32_t)copy);
                  ssa_operands(s, hid, ssa_slots, SSA_MAX_OPERANDS);
                  *ssa_slots[o] = copy;
                }
              }
              ssa_block_unlink(s, cb_id, hid);
              ssa_block_append(s, entry, hid);
              changed = true;
              continue;
            }
            hstop = true;
          }
        }
      }
    }
    /* Hoist loop-invariant SO_CHECKs (e.g. non-zero divisor) from a counted
       loop's first body block into a guarded preheader so 0-trip loops never
       panic and >=1-trip loops check once before iteration 0. Runs after pure
       hoisting so invariant operand expressions are already in `entry`. */
    h = &s->blocks[header];
    if (!s->ctx->debug_mode && ssa_pass_on("hoist_checks") && guards_added < 32 && h->kind == SB_IF && h->control >= 0 &&
        h->preds.count == 2) {
      int32_t hcmp_id = h->control;
      SsaValue *hcmp = &s->values[hcmp_id];
      bool h_simple = !hcmp->dead && hcmp->op == SO_CMP && hcmp->block == header;
      SSA_FOR_VAL(s, h, hvid) {
        if (!h_simple) break;
        SsaValue *hv = &s->values[hvid];
        if (!hv->dead && hv->op != SO_PHI && hvid != hcmp_id &&
            !(hv->op == SO_CONST && hv->cls == SC_INT)) h_simple = false;
      }
      if (h_simple) {
        uint32_t entry_slot = h->preds.items[0] == entry ? 0 : h->preds.items[1] == entry ? 1 : UINT32_MAX;
        uint32_t body_id = UINT32_MAX, exit_id = UINT32_MAX;
        bool body_on_yes = true;
        if (stamp[h->succ[0]] == mark && stamp[h->succ[1]] != mark) { body_id = h->succ[0]; exit_id = h->succ[1]; body_on_yes = true; }
        else if (stamp[h->succ[1]] == mark && stamp[h->succ[0]] != mark) { body_id = h->succ[1]; exit_id = h->succ[0]; body_on_yes = false; }
        if (entry_slot != UINT32_MAX && body_id != UINT32_MAX && body_id != header && exit_id != header &&
            exit_id < s->block_count && s->blocks[body_id].preds.count == 1 &&
            s->blocks[body_id].preds.items[0] == header && ssa_can_bypass_block(s, header, exit_id)) {
          /* Find loop-invariant checks across the straight-line prefix of
             `body` (following single-predecessor SB_PLAIN blocks created by
             inlining) before any externally observable side effect. */
          uint32_t hoist_checks[8], hoist_blocks[8], hoist_count = 0;
          uint32_t cur_id = body_id;
          bool stop_scan = false;
          for (unsigned hops = 0; hops < 8 && !stop_scan && hoist_count < 8; ++hops) {
            SsaBlock *cur = &s->blocks[cur_id];
            SSA_FOR_VAL(s, cur, bvid) {
              if (hoist_count >= 8) break;
              uint32_t bid = (uint32_t)bvid;
              SsaValue *bv = &s->values[bid];
              if (bv->dead) continue;
              if (bv->op == SO_CALL || bv->op == SO_PANIC || bv->op == SO_TRAP || bv->op == SO_VLOOP ||
                  bv->op == SO_VLOAD || bv->op == SO_VSTORE ||
                  (bv->op == SO_ASM && s->asm_blocks[ssa_aux(s, bv)].memory)) { stop_scan = true; break; }
              if (bv->op == SO_STORE && !ssa_is_frame_addr(s, bv->a, 0)) { stop_scan = true; break; }
              if (bv->op == SO_CHECK) {
                bool inv = true;
                uint32_t oc = ssa_operands(s, bid, ssa_slots, SSA_MAX_OPERANDS);
                for (uint32_t o = 0; o < oc && inv; ++o) {
                  int32_t op = *ssa_slots[o];
                  if (op >= 0 && stamp[s->values[op].block] == mark &&
                      !(s->values[op].op == SO_CONST && s->values[op].cls == SC_INT)) inv = false;
                }
                if (inv) { hoist_checks[hoist_count] = bid; hoist_blocks[hoist_count++] = cur_id; }
                else { stop_scan = true; break; } /* preserve panic order vs loop-varying checks */
              }
            }
            if (stop_scan || cur->kind != SB_PLAIN) break;
            uint32_t next_id = cur->succ[0];
            if (next_id == header || next_id >= s->block_count || stamp[next_id] != mark ||
                s->blocks[next_id].preds.count != 1 || s->blocks[next_id].preds.items[0] != cur_id) break;
            cur_id = next_id;
          }
          /* Ensure exit's phis have room for the new edge from `entry`. */
          SsaBlock *eb = &s->blocks[exit_id];
          uint32_t exit_via = UINT32_MAX;
          for (uint32_t ep = 0; ep < eb->preds.count; ++ep)
            if (eb->preds.items[ep] == header) { exit_via = ep; break; }
          bool exit_ok = hoist_count > 0 && exit_via != UINT32_MAX;
          SSA_FOR_VAL(s, eb, evid) {
            if (!exit_ok) break;
            SsaValue *ep = &s->values[evid];
            if (ep->op != SO_PHI) break;
            if (ssa_val_count(s, ep) >= 255) exit_ok = false;
          }
          /* Both operands of header's compare must be available at `entry`. */
          int32_t init_a = hcmp->a, init_b = hcmp->b;
          if (init_a >= 0 && s->values[init_a].op == SO_PHI && s->values[init_a].block == header)
            init_a = (int32_t)s->lists[ssa_val_list(s, &s->values[init_a]) + entry_slot];
          else if (init_a >= 0 && stamp[s->values[init_a].block] == mark &&
                   !(s->values[init_a].op == SO_CONST && s->values[init_a].cls == SC_INT)) exit_ok = false;
          if (init_b >= 0 && s->values[init_b].op == SO_PHI && s->values[init_b].block == header)
            init_b = (int32_t)s->lists[ssa_val_list(s, &s->values[init_b]) + entry_slot];
          else if (init_b >= 0 && stamp[s->values[init_b].block] == mark &&
                   !(s->values[init_b].op == SO_CONST && s->values[init_b].cls == SC_INT)) exit_ok = false;
          if (exit_ok) {
            uint32_t guard = ssa_block(s);
            if (s->failed) return changed;
            if (init_a >= 0 && stamp[s->values[init_a].block] == mark) {
              SsaValue orig = s->values[init_a];
              init_a = ssa_value(s, entry, SO_CONST, orig.cls, -1, -1, -1, ssa_aux(s, &orig), ssa_aux2(s, &orig));
              if (s->failed) return changed;
              ssa_block_append(s, entry, (uint32_t)init_a);
            }
            if (init_b >= 0 && stamp[s->values[init_b].block] == mark) {
              SsaValue orig = s->values[init_b];
              init_b = ssa_value(s, entry, SO_CONST, orig.cls, -1, -1, -1, ssa_aux(s, &orig), ssa_aux2(s, &orig));
              if (s->failed) return changed;
              ssa_block_append(s, entry, (uint32_t)init_b);
            }
            int32_t init_cmp = ssa_value(s, entry, SO_CMP, SC_INT, init_a, init_b, -1, 0, 0);
            if (s->failed) return changed;
            s->values[init_cmp].cond = s->values[hcmp_id].cond;
            ssa_block_append(s, entry, (uint32_t)init_cmp);
            /* Move invariant checks from `body` into `guard`, copying any
               loop-local integer constant operands into `guard`. */
            for (uint32_t ci = 0; ci < hoist_count && !s->failed; ++ci) {
              uint32_t cid = hoist_checks[ci];
              uint32_t oc = ssa_operands(s, cid, ssa_slots, SSA_MAX_OPERANDS);
              for (uint32_t o = 0; o < oc; ++o) {
                ssa_operands(s, cid, ssa_slots, SSA_MAX_OPERANDS);
                int32_t op = *ssa_slots[o];
                if (op >= 0 && stamp[s->values[op].block] == mark) {
                  SsaValue orig = s->values[op];
                  int32_t copy = ssa_value(s, guard, SO_CONST, orig.cls, -1, -1, -1, ssa_aux(s, &orig), ssa_aux2(s, &orig));
                  if (s->failed) return changed;
                  ssa_block_append(s, guard, (uint32_t)copy);
                  ssa_operands(s, cid, ssa_slots, SSA_MAX_OPERANDS);
                  *ssa_slots[o] = copy;
                }
              }
              ssa_block_unlink(s, hoist_blocks[ci], cid);
              ssa_block_append(s, guard, cid);
            }
            if (s->failed) return changed;
            /* Wire entry -> (guard, exit), guard -> header, and update exit's phis. */
            s->blocks[guard].kind = SB_PLAIN;
            s->blocks[guard].succ[0] = header;
            s->cfg_dirty = true;
            s->dom_valid = false;
            ssa_push(s, &s->blocks[guard].preds, entry);
            s->blocks[entry].kind = SB_IF;
            s->blocks[entry].control = init_cmp;
            s->blocks[entry].succ[0] = body_on_yes ? guard : exit_id;
            s->blocks[entry].succ[1] = body_on_yes ? exit_id : guard;
            h = &s->blocks[header];
            h->preds.items[entry_slot] = guard;
            ssa_push(s, &s->blocks[exit_id].preds, entry);
            SSA_FOR_VAL(s, &s->blocks[exit_id], evid) {
              if (s->failed) break;
              SsaValue *ep = &s->values[evid];
              if (ep->op != SO_PHI) break;
              int32_t items[256];
              for (uint32_t p = 0; p < ssa_val_count(s, ep); ++p) items[p] = (int32_t)s->lists[ssa_val_list(s, ep) + p];
              int32_t val = items[exit_via];
              if (val >= 0 && s->values[val].op == SO_PHI && s->values[val].block == header)
                val = (int32_t)s->lists[ssa_val_list(s, &s->values[val]) + entry_slot];
              items[ssa_val_count(s, ep)] = val;
              uint32_t list = ssa_list(s, items, ssa_val_count(s, ep) + 1);
              if (s->failed) return changed;
              ep = &s->values[evid];
              ssa_set_val_list(s, ep, list); ssa_set_val_count(s, ep, ssa_val_count(s, ep) + 1);
            }
            ++guards_added;
            changed = true;
          }
        }
      }
    }
  }
  /* Outer-to-inner RMW scalar memory promotion: runs after pure/load hoisting
     so outer loops (e.g. finish_tree) promote invariant slots across inner loops. */
  if (!changed && !s->ctx->debug_mode && s->dom_valid && ssa_pass_on("hoist_loads")) {
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      uint32_t header = order[i];
      SsaBlock *h = &s->blocks[header];
      uint32_t entry = UINT32_MAX, entries = 0, latches = 0;
      for (uint32_t p = 0; p < h->preds.count; ++p) {
        uint32_t pred = h->preds.items[p];
        if (s->blocks[pred].order >= h->order) ++latches;
        else { entry = pred; ++entries; }
      }
      if (!latches || entries != 1 || s->blocks[entry].kind != SB_PLAIN) continue;
      ++mark;
      uint32_t top = 0;
      stamp[header] = mark;
      for (uint32_t p = 0; p < h->preds.count; ++p) {
        uint32_t pred = h->preds.items[p];
        if (s->blocks[pred].order >= h->order && stamp[pred] != mark) { stamp[pred] = mark; work[top++] = pred; }
      }
      while (top) {
        SsaBlock *x = &s->blocks[work[--top]];
        for (uint32_t p = 0; p < x->preds.count; ++p) {
          uint32_t pred = x->preds.items[p];
          if (stamp[pred] != mark) { stamp[pred] = mark; work[top++] = pred; }
        }
      }
      if (ssa_promote_loop_mem(s, order, n, i, header, entry, stamp, mark))
        return true;
    }
  }
  return changed;
}
/* Removes values nothing needs; counts the uses of the rest. */
void ssa_dce(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t *work = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t)), top = 0;
  ssa_ensure_uses(s, s->value_count + 1);
  if (!work || s->failed) { ssa_out_of_memory(s); return; }
  uint32_t *uses = s->val_uses;
  memset(uses, 0, (size_t)s->value_count * sizeof(uint32_t));
  for (uint32_t i = 0; i < s->value_count; ++i) s->values[i].dead = true;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      v->block = order[i];
      if ((v->effect && v->op != SO_RESULT && v->op != SO_PARAM && v->op != SO_DIV && v->op != SO_REM &&
           v->op != SO_LOAD) && v->dead) { v->dead = false; work[top++] = id; }
    }
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) {
      if (controls[c] < 0 || (block->kind != SB_IF && block->kind != SB_RETURN && block->kind != SB_SWITCH)) continue;
      ++uses[controls[c]];
      if (s->values[controls[c]].dead) { s->values[controls[c]].dead = false; work[top++] = (uint32_t)controls[c]; }
    }
  }
  while (top) {
    uint32_t id = work[--top];
    const SsaValue *v = &s->values[id];
    uint8_t kind = ssa_op_info[v->op].arg_kind;
    if (kind == SSA_OP_ARG_NONE) continue;
    if (kind == SSA_OP_ARG_LIST) {
      const uint32_t *list = &s->lists[ssa_val_list(s, v)];
      for (uint32_t k = 0; k < ssa_val_count(s, v); ++k) {
        int32_t op = (int32_t)list[k];
        if (op < 0) continue;
        ++uses[op];
        if (s->values[op].dead) { s->values[op].dead = false; work[top++] = (uint32_t)op; }
      }
    } else if (kind == SSA_OP_ARG_CALL) {
      const uint32_t *list = &s->lists[ssa_val_list(s, v)];
      for (uint32_t k = 0; k < ssa_val_count(s, v); ++k) {
        int32_t op = (int32_t)list[3 * k];
        if (op < 0) continue;
        ++uses[op];
        if (s->values[op].dead) { s->values[op].dead = false; work[top++] = (uint32_t)op; }
      }
    } else {
      int32_t ops[3] = {v->a, v->b, v->c};
      for (uint32_t k = 0; k < 3; ++k) {
        int32_t op = ops[k];
        if (op < 0) continue;
        ++uses[op];
        if (s->values[op].dead) { s->values[op].dead = false; work[top++] = (uint32_t)op; }
      }
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    SSA_FOR_VAL_SAFE(s, block, vid, nxt) {
      uint32_t id = (uint32_t)vid;
      /* A call stays for its effect; results and parameters follow it. */
      SsaValue *v = &s->values[id];
      if (v->dead && (v->op == SO_CALL || v->op == SO_PARAM || v->op == SO_RESULT)) v->dead = v->op != SO_CALL;
      if (v->dead && v->op != SO_PARAM) ssa_block_unlink(s, b, id);
    }
  }
}
/* Folds address arithmetic into loads and stores. */
bool ssa_addressing(Ssa *s, const uint32_t *order, uint32_t n) {
  /* Count non-address uses of each value so x86 index displacement folding
     only rewrites [base + (idx +/- c)*scale] when (idx +/- c) has no other
     live uses (e.g. a phi backedge or bounds check) that would extend idx's
     live range and cause interference copies. */
  bool x86_fold = !s->ctx->a64 && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32;
  bool shift_fold = !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32;
  bool any_fold_cand = false;
  if (shift_fold) {
    for (uint32_t i = 0; i < n && !any_fold_cand; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, vid) {
        const SsaValue *v = &s->values[vid];
        if (v->op != SO_LOAD && v->op != SO_STORE && v->op != SO_LEA &&
            v->op != SO_VLOAD_VEC && v->op != SO_VSTORE_VEC) continue;
        if (v->b >= 0 || (v->a >= 0 && s->values[v->a].op == SO_LEA && s->values[v->a].b >= 0)) {
          any_fold_cand = true;
          break;
        }
      }
    }
  }
  SsaMark addr_mark = ssa_mark(s);
  uint8_t *non_addr = any_fold_cand ? ssa_temp_zero(s, s->value_count + 1) : NULL;
  if (non_addr) {
    const SsaValue *values = s->values;
    const uint32_t *lists = s->lists;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->control >= 0 && (uint32_t)block->control < s->value_count) non_addr[block->control] = 1;
      if (block->control2 >= 0 && (uint32_t)block->control2 < s->value_count) non_addr[block->control2] = 1;
      if (block->control3 >= 0 && (uint32_t)block->control3 < s->value_count) non_addr[block->control3] = 1;
      if (block->control4 >= 0 && (uint32_t)block->control4 < s->value_count) non_addr[block->control4] = 1;
      SSA_FOR_VAL(s, block, vid) {
        const SsaValue *v = &values[vid];
        if (v->dead) continue;
        uint8_t op = v->op;
        uint8_t kind = ssa_op_info[op].arg_kind;
        if (kind == SSA_OP_ARG_NONE) continue;
        if (kind == SSA_OP_ARG_ABC) {
          bool is_addr = op == SO_LOAD || op == SO_STORE || op == SO_LEA || op == SO_VLOAD_VEC || op == SO_VSTORE_VEC;
          if (v->a >= 0 && (uint32_t)v->a < s->value_count) non_addr[v->a] = 1;
          if (v->b >= 0 && (uint32_t)v->b < s->value_count && !(is_addr && v->scale)) non_addr[v->b] = 1;
          if (v->c >= 0 && (uint32_t)v->c < s->value_count) non_addr[v->c] = 1;
        } else if (kind == SSA_OP_ARG_LIST) {
          const uint32_t *list = lists + ssa_val_list(s, v);
          for (uint32_t o = 0, cnt = ssa_val_count(s, v); o < cnt; ++o) {
            int32_t opnd = (int32_t)list[o];
            if (opnd >= 0 && (uint32_t)opnd < s->value_count) non_addr[opnd] = 1;
          }
        } else if (kind == SSA_OP_ARG_CALL) {
          const uint32_t *list = lists + ssa_val_list(s, v);
          for (uint32_t o = 0, cnt = ssa_val_count(s, v); o < cnt; ++o) {
            int32_t opnd = (int32_t)list[3 * o];
            if (opnd >= 0 && (uint32_t)opnd < s->value_count) non_addr[opnd] = 1;
          }
        }
      }
    }
  }
  bool changed = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, vid) {
      SsaValue *v = &s->values[vid];
      if (v->op != SO_LOAD && v->op != SO_STORE && v->op != SO_LEA && v->op != SO_VLOAD_VEC && v->op != SO_VSTORE_VEC) continue;
      if (v->b >= 0) {
        uint64_t kc = 0;
        if (ssa_is_const(s, v->b, &kc) && kc <= 0x10000000u) {
          int64_t disp = ssa_aux(s, v) + (int64_t)kc * (int64_t)v->scale;
          if (disp == (int32_t)disp) { v->b = -1; v->scale = 0; ssa_set_aux(s, v, disp); changed = true; }
        }
      }
      for (unsigned rounds = 0; rounds < 4 && v->a >= 0; ++rounds) {
        SsaValue *base = &s->values[v->a];
        if (base->op != SO_LEA) break;
        int64_t disp = ssa_aux(s, v) + ssa_aux(s, base);
        if (disp != (int32_t)disp) break;
        if (base->b >= 0 && v->b >= 0) break;
        if (base->b >= 0) { v->b = base->b; v->scale = base->scale; }
        v->a = base->a; ssa_set_aux(s, v, disp); changed = true;
      }
      /* x86-64: fold [base + (idx << k)*scale + disp] into
         [base + idx*(scale << k) + disp] when scale << k <= 8. */
      if (non_addr && v->b >= 0 && v->scale >= 1 && v->scale < 8 && (uint32_t)v->b < s->value_count && !non_addr[v->b]) {
        SsaValue *idx = &s->values[v->b];
        uint64_t sh = 0;
        if (idx->op == SO_SHL && idx->cls == SC_INT && !idx->w32 && !idx->rotate && idx->a >= 0 &&
            ssa_is_const(s, idx->b, &sh) && sh >= 1 && sh <= 3 && ((uint64_t)v->scale << sh) <= 8 &&
            s->values[idx->a].op != SO_CONST && s->values[idx->a].op != SO_FRAME) {
          v->b = idx->a;
          v->scale = (uint8_t)(v->scale << sh);
          changed = true;
        }
      }
      /* x86-64: fold [base + (idx +/- c) * scale + disp] into
         [base + idx * scale + (disp +/- c * scale)] when (idx +/- c) has no
         non-address uses (so folding eliminates it without extending idx). */
      if (x86_fold && non_addr && v->b >= 0 && v->scale && (uint32_t)v->b < s->value_count && !non_addr[v->b]) {
        SsaValue *idx = &s->values[v->b];
        uint64_t c = 0;
        int64_t sc = 0;
        int32_t base_idx = -1;
        if (idx->op == SO_ADD && idx->cls == SC_INT) {
          if (idx->a >= 0 && ssa_is_const(s, idx->b, &c)) { base_idx = idx->a; sc = (int64_t)c; }
          else if (idx->b >= 0 && ssa_is_const(s, idx->a, &c)) { base_idx = idx->b; sc = (int64_t)c; }
        } else if (idx->op == SO_SUB && idx->cls == SC_INT && idx->a >= 0 && ssa_is_const(s, idx->b, &c)) {
          base_idx = idx->a; sc = -(int64_t)c;
        }
        if (base_idx >= 0 && sc >= -1024 && sc <= 1024) {
          int64_t disp = ssa_aux(s, v) + sc * (int64_t)v->scale;
          if (disp == (int32_t)disp) { v->b = base_idx; ssa_set_aux(s, v, disp); changed = true; }
        }
      }
      /* LEA with no index and no displacement is its base. */
    }
  }
  if (non_addr) ssa_rewind(s, addr_mark);
  return changed;
}
/* After load/store combining collapses byte accesses into a single word access
   on x86-64, fold single-use or same-block base-only SO_LEA / SO_ADD operands
   into the combined memory operand so the slice base+offset addition disappears. */
void ssa_fold_combined_addresses(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32) return;
  bool a64 = s->ctx->a64;
  SsaMark mark = ssa_mark(s);
  uint8_t *info = ssa_temp_zero(s, s->value_count + 1);
  if (!info) return;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    int32_t ctrls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c)
      if (ctrls[c] >= 0 && (uint32_t)ctrls[c] < s->value_count)
        info[ctrls[c]] = (uint8_t)((info[ctrls[c]] | 2u) + ((info[ctrls[c]] & 12u) < 8u ? 4u : 0u));
    SSA_FOR_VAL(s, block, vid) {
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      bool is_addr = v->op == SO_LOAD || v->op == SO_STORE || v->op == SO_LEA ||
                     v->op == SO_VLOAD_VEC || v->op == SO_VSTORE_VEC;
      uint32_t oc = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < oc; ++o) {
        int32_t op = *ssa_slots[o];
        if (op < 0 || (uint32_t)op >= s->value_count) continue;
        uint8_t u = info[op];
        if ((u & 12u) < 8u) u = (uint8_t)(u + 4u);
        bool addr_op = is_addr && (ssa_slots[o] == &v->a || (v->b >= 0 && ssa_slots[o] == &v->b));
        if (!addr_op || s->values[op].block != order[i]) u |= 2u;
        info[op] = u;
      }
    }
  }
  bool folded = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, vid) {
      SsaValue *v = &s->values[vid];
      if (v->dead || (v->op != SO_LOAD && v->op != SO_STORE && v->op != SO_VLOAD_VEC && v->op != SO_VSTORE_VEC)) continue;
      for (unsigned rounds = 0; rounds < 4 && v->a >= 0; ++rounds) {
        SsaValue *base = &s->values[v->a];
        if (base->op == SO_LEA) {
          int64_t disp = ssa_aux(s, v) + ssa_aux(s, base);
          if (disp != (int32_t)disp || (base->b >= 0 && v->b >= 0)) break;
          if (a64 && ((base->b >= 0 || v->b >= 0) ? disp != 0 : (disp < -256 || disp >= 4096))) break;
          if (base->b >= 0 && (info[v->a] & 12u) > 4u && (base->block != order[i] || (info[v->a] & 2u))) break;
          if (base->b >= 0) { v->b = base->b; v->scale = base->scale; }
          v->a = base->a; ssa_set_aux(s, v, disp); folded = true;
          continue;
        }
        if (base->op == SO_ADD && base->cls == SC_INT && base->a >= 0 && base->b >= 0 &&
            ((info[v->a] & 12u) <= 4u || (base->block == order[i] && !(info[v->a] & 2u)))) {
          uint64_t c = 0;
          int32_t other = -1;
          if (ssa_is_const(s, base->b, &c)) other = base->a;
          else if (ssa_is_const(s, base->a, &c)) other = base->b;
          if (other >= 0) {
            int64_t disp = ssa_aux(s, v) + (int64_t)c;
            if (disp != (int32_t)disp || s->values[other].op == SO_CONST) break;
            if (a64 && (v->b >= 0 || disp < -256 || disp >= 4096)) break;
            if (s->values[other].op == SO_FRAME && (disp + ssa_aux(s, &s->values[other])) != (int32_t)(disp + ssa_aux(s, &s->values[other]))) break;
            v->a = other; ssa_set_aux(s, v, disp); folded = true;
            continue;
          }
          if (v->b >= 0 || (a64 && ssa_aux(s, v) != 0)) break;
          int32_t a = base->a, b = base->b;
          if (s->values[a].op == SO_CONST || s->values[b].op == SO_CONST) break;
          if (s->values[b].op == SO_FRAME && s->values[a].op != SO_FRAME) { int32_t t = a; a = b; b = t; }
          if (s->values[b].op == SO_FRAME) break;
          if (s->values[a].op == SO_FRAME && (ssa_aux(s, v) + ssa_aux(s, &s->values[a])) != (int32_t)(ssa_aux(s, v) + ssa_aux(s, &s->values[a]))) break;
          v->a = a; v->b = b; v->scale = 1; folded = true;
          continue;
        }
        break;
      }
      /* Fold [base + (idx << k)*scale + disp] into [base + idx*(scale << k) + disp]. */
      if (v->b >= 0 && v->scale >= 1 && v->scale < 8) {
        SsaValue *idx = &s->values[v->b];
        uint64_t sh = 0;
        if (idx->op == SO_SHL && idx->cls == SC_INT && !idx->w32 && !idx->rotate && idx->a >= 0 &&
            ssa_is_const(s, idx->b, &sh) && sh >= 1 && sh <= 3 && ((uint64_t)v->scale << sh) <= 8 &&
            s->values[idx->a].op != SO_CONST && s->values[idx->a].op != SO_FRAME) {
          v->b = idx->a;
          v->scale = (uint8_t)(v->scale << sh);
          folded = true;
        }
      }
      /* Also fold a constant offset out of the index operand: [base + (idx + c)*scale + disp]. */
      if (!a64 && v->b >= 0 && v->scale >= 1 && v->scale <= 8) {
        SsaValue *idx = &s->values[v->b];
        if (idx->op == SO_ADD && idx->cls == SC_INT && idx->a >= 0 && idx->b >= 0 &&
            ((info[v->b] & 12u) <= 4u || (idx->block == order[i] && !(info[v->b] & 2u)))) {
          uint64_t c = 0;
          int32_t other = -1;
          if (ssa_is_const(s, idx->b, &c)) other = idx->a;
          else if (ssa_is_const(s, idx->a, &c)) other = idx->b;
          if (other >= 0 && s->values[other].op != SO_CONST && s->values[other].op != SO_FRAME) {
            int64_t disp = ssa_aux(s, v) + (int64_t)c * (int64_t)v->scale;
            if (disp == (int32_t)disp &&
                (v->a < 0 || s->values[v->a].op != SO_FRAME ||
                 (disp + ssa_aux(s, &s->values[v->a])) == (int32_t)(disp + ssa_aux(s, &s->values[v->a])))) {
              v->b = other; ssa_set_aux(s, v, disp); folded = true;
            }
          }
        }
      }
    }
  }
  ssa_rewind(s, mark);
  if (folded) ssa_dce(s, order, n);
}

/* Reclaims dead stack-frame regions (after ssa_forward / ssa_dce) and colors
   non-overlapping non-escaping / sret-temporary stack regions so functions keep
   smaller stack frames and stay hot in L1d. Runs only in non-debug 64-bit builds. */
void ssa_compact_frame(Ssa *s, const uint32_t *order, uint32_t n) {
  if (!s->region_count || !s->frame || s->failed) return;
  SsaMark mark = ssa_mark(s);
  uint32_t R = s->region_count;
  int32_t *val_reg = ssa_temp(s, ((size_t)s->value_count + 1) * sizeof(int32_t));
  uint32_t *lo = ssa_temp_zero(s, (size_t)R * sizeof(uint32_t));
  uint32_t *hi = ssa_temp_zero(s, (size_t)R * sizeof(uint32_t));
  uint32_t *lo_blk = ssa_temp_zero(s, (size_t)R * sizeof(uint32_t));
  uint32_t *hi_blk = ssa_temp_zero(s, (size_t)R * sizeof(uint32_t));
  uint32_t *b_start = ssa_temp_zero(s, (size_t)(n + 1) * sizeof(uint32_t));
  uint32_t *b_end = ssa_temp_zero(s, (size_t)(n + 1) * sizeof(uint32_t));
  uint8_t *used = ssa_temp_zero(s, (size_t)R);
  uint8_t *escaped = ssa_temp_zero(s, (size_t)R);
  uint8_t *first_full_write = ssa_temp_zero(s, (size_t)R);
  uint32_t *p_off = ssa_temp_zero(s, (size_t)R * sizeof(uint32_t));
  uint32_t *p_end = ssa_temp_zero(s, (size_t)R * sizeof(uint32_t));
  uint32_t *live_ids = ssa_temp(s, (size_t)R * sizeof(uint32_t));
  if (!val_reg || !lo || !hi || !lo_blk || !hi_blk || !b_start || !b_end ||
      !used || !escaped || !first_full_write || !p_off || !p_end || !live_ids) {
    ssa_rewind(s, mark);
    return;
  }
  for (uint32_t i = 0; i < s->value_count; ++i) val_reg[i] = -1;
  /* Map SO_FRAME values to their SsaRegion first (blocks may reference a frame
     defined in an earlier block in RPO). */
  for (uint32_t bi = 0; bi < n; ++bi) {
    SsaBlock *block = &s->blocks[order[bi]];
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      const SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if (v->op == SO_FRAME) {
        int32_t r = ssa_region(s, (int32_t)ssa_aux(s, v));
        if (r < 0) { ssa_rewind(s, mark); return; }
        val_reg[id] = r;
      } else if (v->op == SO_LEA && v->a >= 0 && val_reg[v->a] >= 0) {
        val_reg[id] = val_reg[v->a];
      }
    }
  }
  /* Walk instructions in RPO to record real uses, live intervals, and escapes. */
  uint32_t pos = 1;
  for (uint32_t bi = 0; bi < n; ++bi) {
    SsaBlock *block = &s->blocks[order[bi]];
    b_start[bi] = pos;
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      uint32_t cur_pos = pos++;
      if (v->op == SO_FRAME) continue;
      if (v->op == SO_LEA) {
        if (v->b >= 0 && val_reg[v->b] >= 0) {
          int32_t rb = val_reg[v->b];
          used[rb] = 1; escaped[rb] = 1;
        }
        continue;
      }
      uint32_t count = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < count; ++j) {
        int32_t op_id = *ssa_slots[j];
        if (op_id < 0 || val_reg[op_id] < 0) continue;
        int32_t r = val_reg[op_id];
        used[r] = 1;
        bool is_first = (lo[r] == 0);
        if (is_first) { lo[r] = cur_pos; lo_blk[r] = bi; }
        hi[r] = cur_pos; hi_blk[r] = bi;
        bool safe = false;
        if (v->op == SO_LOAD && ssa_slots[j] == &v->a) {
          safe = true;
        } else if (v->op == SO_STORE && ssa_slots[j] == &v->a) {
          safe = true;
        } else if (v->op == SO_COPYMEM && (ssa_slots[j] == &v->a || ssa_slots[j] == &v->b)) {
          safe = true;
          if (is_first && ssa_slots[j] == &v->a && s->values[op_id].op == SO_FRAME &&
              (uint32_t)ssa_aux(s, v) == s->regions[r].size)
            first_full_write[r] = 1;
        } else if (v->op == SO_ZEROMEM && ssa_slots[j] == &v->a) {
          safe = true;
          if (is_first && s->values[op_id].op == SO_FRAME &&
              (uint32_t)ssa_aux(s, v) == s->regions[r].size)
            first_full_write[r] = 1;
        } else if (v->op == SO_FILLMEM && ssa_slots[j] == &v->a) {
          safe = true;
        } else if (v->op == SO_SIMD || (v->op == SO_SIMD_CMP && ssa_slots[j] != &v->c)) {
          safe = true;
        } else if (v->op == SO_CALL && j == 0 && s->regions[r].sret_temp &&
                   s->values[op_id].op == SO_FRAME) {
          safe = true;
          if (is_first) first_full_write[r] = 1;
        }
        if (!safe) escaped[r] = 1;
      }
      if (v->op == SO_CALL && v->c >= 0 && val_reg[v->c] >= 0) {
        used[val_reg[v->c]] = 1;
        escaped[val_reg[v->c]] = 1;
      }
    }
    int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) {
      if (controls[c] >= 0 && val_reg[controls[c]] >= 0) {
        int32_t r = val_reg[controls[c]];
        used[r] = 1; escaped[r] = 1;
      }
    }
    b_end[bi] = pos++;
  }
  int32_t x87_r = -1;
  if (s->x87_offset) {
    x87_r = ssa_region(s, (int32_t)s->x87_offset);
    if (x87_r < 0) { ssa_rewind(s, mark); return; }
    used[x87_r] = 1;
    escaped[x87_r] = 1;
  }
  if (s->has_canary) {
    int32_t canary_r = ssa_region(s, (int32_t)s->canary_offset);
    if (canary_r != 0) { ssa_rewind(s, mark); return; }
    used[0] = 1;
    escaped[0] = 1;
  }
  /* Conservatively extend intervals across any loop back-edge. */
  bool changed = true;
  for (unsigned iter = 0; iter < 8 && changed; ++iter) {
    changed = false;
    for (uint32_t bi = 0; bi < n; ++bi) {
      SsaBlock *b = &s->blocks[order[bi]];
      uint32_t le = 0;
      for (uint32_t p = 0; p < b->preds.count; ++p) {
        uint32_t pred = b->preds.items[p];
        if (s->blocks[pred].reachable && s->blocks[pred].order >= b->order) {
          uint32_t pe = b_end[s->blocks[pred].order];
          if (pe > le) le = pe;
        }
      }
      if (!le) continue;
      uint32_t ls = b_start[bi];
      for (uint32_t r = 0; r < R; ++r) {
        if (!used[r] || escaped[r]) continue;
        if (lo[r] < ls && hi[r] >= ls) {
          if (le > hi[r]) { hi[r] = le; changed = true; }
        } else if (lo[r] >= ls && lo[r] <= le && hi[r] > le) {
          if (ls < lo[r]) { lo[r] = ls; changed = true; }
        } else if (lo[r] >= ls && hi[r] <= le) {
          if (lo_blk[r] != hi_blk[r] || !first_full_write[r]) {
            if (ls < lo[r]) { lo[r] = ls; changed = true; }
            if (le > hi[r]) { hi[r] = le; changed = true; }
          }
        }
      }
    }
  }
  /* Place escaped live regions first at strictly disjoint offsets. */
  uint64_t escaped_end = 0;
  uint32_t color_count = 0;
  for (uint32_t r = 0; r < R; ++r) {
    if (!used[r]) continue;
    if (escaped[r]) {
      uint32_t align = s->regions[r].align < 8 ? 8 : s->regions[r].align;
      uint32_t sz = s->regions[r].size;
      uint64_t end = (escaped_end + sz + align - 1) / align * align;
      if (end > MAX_AGGREGATE) { ssa_rewind(s, mark); return; }
      p_off[r] = (uint32_t)(end - sz);
      p_end[r] = (uint32_t)end;
      escaped_end = end;
    } else {
      live_ids[color_count++] = r;
    }
  }
  /* Greedy largest-first interval packing for colorable live regions. */
  uint64_t new_frame = escaped_end;
  if (color_count <= 512) {
    for (uint32_t i = 1; i < color_count; ++i) {
      uint32_t key = live_ids[i];
      uint32_t ksz = s->regions[key].size;
      uint32_t j = i;
      while (j > 0 && s->regions[live_ids[j - 1]].size < ksz) { live_ids[j] = live_ids[j - 1]; --j; }
      live_ids[j] = key;
    }
    for (uint32_t i = 0; i < color_count; ++i) {
      uint32_t r = live_ids[i];
      uint32_t align = s->regions[r].align < 8 ? 8 : s->regions[r].align;
      uint32_t sz = s->regions[r].size;
      uint64_t end = (escaped_end + sz + align - 1) / align * align;
      uint64_t off = end - sz;
      for (;;) {
        bool clash = false;
        for (uint32_t j = 0; j < i; ++j) {
          uint32_t q = live_ids[j];
          if (lo[r] > hi[q] || lo[q] > hi[r]) continue;
          if (off < p_end[q] && p_off[q] < end) {
            end = ((uint64_t)p_end[q] + sz + align - 1) / align * align;
            off = end - sz;
            clash = true;
            break;
          }
        }
        if (!clash) break;
      }
      if (end > MAX_AGGREGATE) { ssa_rewind(s, mark); return; }
      p_off[r] = (uint32_t)off;
      p_end[r] = (uint32_t)end;
      if (end > new_frame) new_frame = end;
    }
  } else {
    for (uint32_t i = 0; i < color_count; ++i) {
      uint32_t r = live_ids[i];
      uint32_t align = s->regions[r].align < 8 ? 8 : s->regions[r].align;
      uint32_t sz = s->regions[r].size;
      uint64_t end = (new_frame + sz + align - 1) / align * align;
      if (end > MAX_AGGREGATE) { ssa_rewind(s, mark); return; }
      p_off[r] = (uint32_t)(end - sz);
      p_end[r] = (uint32_t)end;
      new_frame = end;
    }
  }
  if (new_frame >= s->frame) { ssa_rewind(s, mark); return; }
  /* Rewrite all live SO_FRAME offsets and s->x87_offset. */
  for (uint32_t bi = 0; bi < n; ++bi) {
    SsaBlock *block = &s->blocks[order[bi]];
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      if (v->dead || v->op != SO_FRAME) continue;
      int32_t r = val_reg[id];
      if (r < 0 || !used[r]) continue;
      int32_t rel = (int32_t)ssa_aux(s, v) - (int32_t)s->regions[r].offset;
      ssa_set_aux(s, v, (int32_t)(0u - p_end[r]) + rel);
    }
  }
  if (x87_r >= 0) {
    int32_t rel = (int32_t)s->x87_offset - (int32_t)s->regions[x87_r].offset;
    s->x87_offset = (0u - p_end[x87_r]) + (uint32_t)rel;
  }
  for (uint32_t r = 0; r < R; ++r)
    if (used[r]) s->regions[r].offset = 0u - p_end[r];
  s->frame = (uint32_t)new_frame;
  ssa_rewind(s, mark);
}

/* Runtime 4x scalar loop unrolling for compact single-body counted inner loops
   that were not vectorized (e.g. hash accumulators, sieves, byte scanners).
   Inserts a guarded 4x unrolled pre-loop feeding into the untouched scalar loop
   as its epilogue, preserving exact trap/overflow semantics and CFG dominance. */
static bool ssa_unroll_ok_op(const Ssa *s, const SsaValue *v) {
  if (ssa_val_count(s, v) > 0) return false;
  switch (v->op) {
  case SO_PHI: case SO_CALL: case SO_VLOOP: case SO_AXPY:
  case SO_SVECTOR: case SO_SUM: case SO_VECTOR: case SO_SIMD: case SO_SIMD_CMP:
  case SO_ASM: case SO_TRAP: case SO_PANIC: case SO_CHECK: case SO_CHECK_SHL:
  case SO_COPYMEM: case SO_COPYN: case SO_FILLMEM: case SO_ZEROMEM:
  case SO_DIV: case SO_REM: case SO_MULH: case SO_FDIV:
    return false;
  default:
    return true;
  }
}

static int32_t ssa_unroll_emit(Ssa *s, uint32_t block, SsaOp op, uint8_t cls,
                               int32_t a, int32_t b, int32_t c, int64_t aux, int64_t aux2) {
  int32_t v = ssa_value(s, block, op, cls, a, b, c, aux, aux2);
  if (!s->failed) ssa_block_append(s, block, (uint32_t)v);
  return v;
}

bool ssa_unroll_scalar(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->debug_mode || s->ctx->rv32 || s->ctx->t32) return false;
  bool changed = false;
  uint32_t orig_blocks = s->block_count;
  for (uint32_t bi = 0; bi < n && !s->failed; ++bi) {
    uint32_t h = order[bi];
    if (h >= orig_blocks) continue;
    SsaBlock *hb = &s->blocks[h];
    if (hb->kind != SB_IF || hb->preds.count != 2 || hb->profile_cold) continue;
    uint32_t s0 = hb->succ[0], s1 = hb->succ[1];
    uint32_t body_blocks[4];
    uint32_t nb = 0, latch = UINT32_MAX, exit_b = UINT32_MAX;
    bool inverted = false, self_loop = false;
    if (s0 == h && s1 != h) {
      body_blocks[0] = h; nb = 1; latch = h; exit_b = s1; inverted = false; self_loop = true;
    } else if (s1 == h && s0 != h) {
      body_blocks[0] = h; nb = 1; latch = h; exit_b = s0; inverted = true; self_loop = true;
    } else {
      for (int side = 0; side < 2 && latch == UINT32_MAX; ++side) {
        uint32_t at = side == 0 ? s0 : s1;
        uint32_t cand_exit = side == 0 ? s1 : s0;
        uint32_t chain[4], cn = 0;
        bool ok_chain = true;
        while (ok_chain && cn < 4 && at < orig_blocks) {
          SsaBlock *cb = &s->blocks[at];
          if (cb->kind != SB_PLAIN || cb->preds.count != 1 || cb->profile_cold) { ok_chain = false; break; }
          chain[cn++] = at;
          if (cb->succ[0] == h) {
            for (uint32_t ci = 0; ci < cn; ++ci) body_blocks[ci] = chain[ci];
            nb = cn; latch = at; exit_b = cand_exit; inverted = (side == 1);
            break;
          }
          at = cb->succ[0];
        }
      }
    }
    if (latch == UINT32_MAX || exit_b == h) continue;
    /* ssa_split_edges splits critical self-loop edges h -> h into h -> empty_latch -> h. */
    if (!self_loop && nb == 1) {
      bool latch_empty = true;
      SSA_FOR_VAL(s, &s->blocks[latch], lvid) {
        if (!s->values[lvid].dead) { latch_empty = false; break; }
      }
      if (latch_empty) { body_blocks[0] = h; nb = 1; self_loop = true; }
    }
    bool exit_in_body = false;
    for (uint32_t ci = 0; ci < nb; ++ci) if (body_blocks[ci] == exit_b) exit_in_body = true;
    if (exit_in_body) continue;
    uint32_t outside = hb->preds.items[0] == latch ? 1u : hb->preds.items[1] == latch ? 0u : UINT32_MAX;
    if (outside == UINT32_MAX) continue;
    uint32_t inside = 1u - outside;
    uint32_t pre = hb->preds.items[outside];
    if (pre >= orig_blocks || pre == h || pre == latch) continue;
    bool pre_in_body = false;
    for (uint32_t ci = 0; ci < nb; ++ci) if (body_blocks[ci] == pre) pre_in_body = true;
    if (pre_in_body) continue;
    SsaBlock *pb = &s->blocks[pre];
    if (pb->kind != SB_PLAIN && !(pb->kind == SB_IF && pb->succ[0] != pb->succ[1])) continue;
    /* Skip loops already preceded by a vector loop (scalar tail only). */
    bool has_vloop = false;
    SSA_FOR_VAL(s, pb, pvid) {
      if (!s->values[pvid].dead && s->values[pvid].op == SO_VLOOP) { has_vloop = true; break; }
    }
    if (has_vloop) continue;
    /* Inspect header phis and branch comparison. */
    int32_t cmp_id = ssa_resolve(s, hb->control);
    if (cmp_id < 0 || s->values[cmp_id].block != h || s->values[cmp_id].op != SO_CMP || s->values[cmp_id].dead)
      continue;
    int32_t phis[8], init_vals[8], next_vals[8];
    uint32_t phi_count = 0;
    bool hdr_ok = true;
    SSA_FOR_VAL(s, hb, hvid) {
      SsaValue *v = &s->values[hvid];
      if (v->dead) continue;
      if (v->op == SO_PHI) {
        if (phi_count >= 8 || ssa_val_count(s, v) != 2) { hdr_ok = false; break; }
        phis[phi_count] = hvid;
        init_vals[phi_count] = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + outside]);
        next_vals[phi_count] = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + inside]);
        ++phi_count;
      } else if (!self_loop && hvid != cmp_id && v->op != SO_CONST) {
        hdr_ok = false; break;
      }
    }
    if (!hdr_ok || phi_count == 0) continue;
    /* Normalize loop-continue condition to `tested < bound` or `tested <= bound`. */
    SsaValue *cmpv = &s->values[cmp_id];
    uint8_t cond = inverted ? (uint8_t)(cmpv->cond ^ 1u) : cmpv->cond;
    int32_t lhs = ssa_resolve(s, cmpv->a), rhs = ssa_resolve(s, cmpv->b);
    if (lhs < 0 || rhs < 0) continue;
    int32_t tested = -1, bound = -1;
    bool is_signed = false, is_inclusive = false;
    if (cond == CC_B || cond == CC_L) {
      tested = lhs; bound = rhs; is_signed = (cond == CC_L);
    } else if (cond == CC_A || cond == CC_G) {
      tested = rhs; bound = lhs; is_signed = (cond == CC_G);
    } else if (cond == CC_BE || cond == CC_LE) {
      tested = lhs; bound = rhs; is_signed = (cond == CC_LE); is_inclusive = true;
    } else if (cond == CC_AE || cond == CC_GE) {
      tested = rhs; bound = lhs; is_signed = (cond == CC_GE); is_inclusive = true;
    } else {
      continue;
    }
    uint32_t iv_idx = UINT32_MAX;
    if (self_loop) {
      for (uint32_t k = 0; k < phi_count; ++k) if (next_vals[k] == tested) { iv_idx = k; break; }
    } else {
      for (uint32_t k = 0; k < phi_count; ++k) if (phis[k] == tested) { iv_idx = k; break; }
    }
    if (iv_idx == UINT32_MAX) continue;
    int32_t iv = phis[iv_idx];
    uint64_t const_bound = 0;
    bool has_const_bound = ssa_is_const(s, bound, &const_bound);
    bool bound_in_loop = s->values[bound].block == h;
    for (uint32_t ci = 0; ci < nb; ++ci) if (s->values[bound].block == body_blocks[ci]) bound_in_loop = true;
    if (!has_const_bound && bound_in_loop) continue;
    /* Check induction step: iv_next = iv + step (in body). */
    int32_t iv_next = next_vals[iv_idx];
    if (iv_next < 0) continue;
    bool iv_next_in_body = false;
    for (uint32_t ci = 0; ci < nb; ++ci) if (s->values[iv_next].block == body_blocks[ci]) iv_next_in_body = true;
    if (!iv_next_in_body) continue;
    SsaValue *ivnv = &s->values[iv_next];
    bool iv_is_addo = ivnv->op == SO_ADDO && (ssa_aux2(s, ivnv) != 0) == is_signed;
    if (ivnv->op != SO_ADD && !iv_is_addo) continue;
    int32_t iv_a = ssa_resolve(s, ivnv->a), iv_b = ssa_resolve(s, ivnv->b);
    int32_t step_id = -1;
    if (iv_a == iv) step_id = iv_b;
    else if (iv_b == iv) step_id = iv_a;
    else continue;
    if (step_id < 0) continue;
    uint64_t const_step = 0;
    bool has_const_step = ssa_is_const(s, step_id, &const_step);
    if (has_const_step) {
      if (const_step < 1 || const_step > 4) continue;
      /* Don't unroll small-constant-bound loops (<= 64 trips). */
      if (has_const_bound && const_bound <= 64u * const_step) continue;
    } else {
      /* Invariant-step unrolling adds a 2-guard runtime prologue on every loop
         entry; skip nested inner loops (often short-trip, e.g. sieve) and
         store-only loops with no loop-carried accumulator. */
      if (hb->loop_depth > 1 || phi_count < 2 || s->values[step_id].cls != SC_INT) continue;
      bool step_in_loop = s->values[step_id].block == h;
      for (uint32_t ci = 0; ci < nb; ++ci)
        if (s->values[step_id].block == body_blocks[ci]) step_in_loop = true;
      if (step_in_loop) continue;
    }
    /* Inspect body: compact, check-free, no calls/nested control. */
    int32_t body_vals[24];
    uint32_t body_count = 0;
    bool body_ok = true;
    bool has_mem_or_alu = false;
    for (uint32_t ci = 0; ci < nb && body_ok; ++ci) {
      SSA_FOR_VAL(s, &s->blocks[body_blocks[ci]], bvid) {
        SsaValue *v = &s->values[bvid];
        if (v->dead) continue;
        if (self_loop && (v->op == SO_PHI || bvid == cmp_id)) continue;
        if (body_count >= 24 || !ssa_unroll_ok_op(s, v)) { body_ok = false; break; }
        if (v->op == SO_LOAD || v->op == SO_STORE || v->op == SO_MUL || v->op == SO_XOR ||
            v->op == SO_FMUL || v->op == SO_FADD || v->op == SO_VOP ||
            v->op == SO_VLOAD_VEC || v->op == SO_VSTORE_VEC || v->op == SO_MATH) has_mem_or_alu = true;
        body_vals[body_count++] = bvid;
      }
    }
    if (!body_ok || body_count < 2 || !has_mem_or_alu) continue;
    /* Ensure all other phi back-edge values come from body, header phis, or loop-invariant defs. */
    for (uint32_t k = 0; k < phi_count && body_ok; ++k) {
      int32_t nv = next_vals[k];
      if (nv < 0 || nv == cmp_id) { body_ok = false; break; }
      if (!self_loop && s->values[nv].block == h) {
        bool is_phi = false;
        for (uint32_t j = 0; j < phi_count; ++j) if (phis[j] == nv) is_phi = true;
        if (!is_phi && s->values[nv].op != SO_CONST) body_ok = false;
      }
    }
    if (!body_ok) continue;
    /* Ensure no body value references cmp_id (in self-loop) or non-phi header values. */
    for (uint32_t i = 0; i < body_count && body_ok; ++i) {
      SsaValue *v = &s->values[body_vals[i]];
      int32_t ops[3] = {v->a, v->b, v->c};
      for (int oi = 0; oi < 3; ++oi) {
        int32_t op = ssa_resolve(s, ops[oi]);
        if (op < 0) continue;
        if (op == cmp_id) { body_ok = false; break; }
        if (!self_loop && s->values[op].block == h) {
          bool is_phi = false;
          for (uint32_t k = 0; k < phi_count; ++k) if (phis[k] == op) is_phi = true;
          if (!is_phi) { body_ok = false; break; }
        }
      }
    }
    if (!body_ok) continue;

    /* Create CFG: pre -> guard1 [-> guard2] -> u_pre -> u_hdr -> (u_body -> u_hdr | merge) -> h. */
    uint32_t guard1 = ssa_block(s);
    uint32_t guard2 = has_const_step ? UINT32_MAX : ssa_block(s);
    uint32_t u_pre = ssa_block(s);
    uint32_t u_hdr = ssa_block(s);
    uint32_t u_body = ssa_block(s);
    uint32_t merge = ssa_block(s);
    if (s->failed) break;

    /* Redirect pre -> h to pre -> guard1. */
    if (s->blocks[pre].kind == SB_PLAIN) s->blocks[pre].succ[0] = guard1;
    else {
      if (s->blocks[pre].succ[0] == h) s->blocks[pre].succ[0] = guard1;
      else s->blocks[pre].succ[1] = guard1;
    }
    ssa_push(s, &s->blocks[guard1].preds, pre);
    s->blocks[guard1].sealed = true;

    int32_t bound_id = bound;
    int32_t step4_id = -1;
    uint32_t bound_guard = guard1;
    if (has_const_step) {
      if (has_const_bound)
        bound_id = ssa_unroll_emit(s, guard1, SO_CONST, SC_INT, -1, -1, -1, (int64_t)const_bound, 0);
      uint64_t c4 = 4u * const_step;
      step4_id = ssa_unroll_emit(s, guard1, SO_CONST, SC_INT, -1, -1, -1, (int64_t)c4, 0);
      int32_t min_bound = is_signed
          ? ssa_unroll_emit(s, guard1, SO_CONST, SC_INT, -1, -1, -1, (int64_t)(INT64_MIN + (int64_t)c4), 0)
          : step4_id;
      int32_t gcmp = ssa_unroll_emit(s, guard1, SO_CMP, SC_INT, bound_id, min_bound, -1, 0, 0);
      if (s->failed) break;
      s->values[gcmp].cond = is_signed ? CC_GE : CC_AE;
      s->blocks[guard1].kind = SB_IF;
      s->blocks[guard1].control = gcmp;
      s->blocks[guard1].succ[0] = u_pre;
      s->blocks[guard1].succ[1] = merge;
    } else {
      /* Guard1: ensure 1 <= step <= 2^58 so 4*step cannot overflow signed or unsigned 64-bit. */
      int32_t c1 = ssa_unroll_emit(s, guard1, SO_CONST, SC_INT, -1, -1, -1, 1, 0);
      int32_t step_m1 = ssa_unroll_emit(s, guard1, SO_SUB, SC_INT, step_id, c1, -1, 0, 0);
      int32_t max_step = ssa_unroll_emit(s, guard1, SO_CONST, SC_INT, -1, -1, -1, (int64_t)(UINT64_C(1) << 58), 0);
      int32_t scmp = ssa_unroll_emit(s, guard1, SO_CMP, SC_INT, step_m1, max_step, -1, 0, 0);
      if (s->failed) break;
      s->values[scmp].cond = CC_B;
      s->blocks[guard1].kind = SB_IF;
      s->blocks[guard1].control = scmp;
      s->blocks[guard1].succ[0] = guard2;
      s->blocks[guard1].succ[1] = merge;
      ssa_push(s, &s->blocks[guard2].preds, guard1);
      ssa_push(s, &s->blocks[merge].preds, guard1);
      s->blocks[guard2].sealed = true;

      /* Guard2: step4 = step << 2; ensure bound >= min_bound so bound - step4 cannot underflow. */
      if (has_const_bound)
        bound_id = ssa_unroll_emit(s, guard2, SO_CONST, SC_INT, -1, -1, -1, (int64_t)const_bound, 0);
      int32_t sh2 = ssa_unroll_emit(s, guard2, SO_CONST, SC_INT, -1, -1, -1, 2, 0);
      step4_id = ssa_unroll_emit(s, guard2, SO_SHL, SC_INT, step_id, sh2, -1, 0, 0);
      int32_t min_bound = step4_id;
      if (is_signed) {
        int32_t i64min = ssa_unroll_emit(s, guard2, SO_CONST, SC_INT, -1, -1, -1, INT64_MIN, 0);
        min_bound = ssa_unroll_emit(s, guard2, SO_ADD, SC_INT, i64min, step4_id, -1, 0, 0);
      }
      int32_t gcmp = ssa_unroll_emit(s, guard2, SO_CMP, SC_INT, bound_id, min_bound, -1, 0, 0);
      if (s->failed) break;
      s->values[gcmp].cond = is_signed ? CC_GE : CC_AE;
      s->blocks[guard2].kind = SB_IF;
      s->blocks[guard2].control = gcmp;
      s->blocks[guard2].succ[0] = u_pre;
      s->blocks[guard2].succ[1] = merge;
      bound_guard = guard2;
    }
    ssa_push(s, &s->blocks[u_pre].preds, bound_guard);
    ssa_push(s, &s->blocks[merge].preds, bound_guard);

    /* u_pre: limit = bound - step4 -> u_hdr. */
    s->blocks[u_pre].sealed = true;
    int32_t limit = ssa_unroll_emit(s, u_pre, SO_SUB, SC_INT, bound_id, step4_id, -1, 0, 0);
    if (s->failed) break;
    s->blocks[u_pre].kind = SB_PLAIN;
    s->blocks[u_pre].succ[0] = u_hdr;
    s->blocks[u_pre].succ[1] = UINT32_MAX;

    /* u_hdr: phis + test u_iv <= limit -> u_body / merge. */
    ssa_push(s, &s->blocks[u_hdr].preds, u_pre);
    ssa_push(s, &s->blocks[u_hdr].preds, u_body);
    s->blocks[u_hdr].sealed = true;
    int32_t u_phis[8];
    for (uint32_t k = 0; k < phi_count; ++k) {
      int32_t in2[2] = {init_vals[k], init_vals[k]};
      uint32_t lst = ssa_list(s, in2, 2);
      u_phis[k] = ssa_unroll_emit(s, u_hdr, SO_PHI, s->values[phis[k]].cls, -1, -1, -1, 0, 0);
      if (s->failed) break;
      ssa_set_val_list(s, &s->values[u_phis[k]], lst);
      ssa_set_val_count(s, &s->values[u_phis[k]], 2);
    }
    if (s->failed) break;
    int32_t u_cmp = ssa_unroll_emit(s, u_hdr, SO_CMP, SC_INT, u_phis[iv_idx], limit, -1, 0, 0);
    if (s->failed) break;
    /* Bottom-tested strict `<` self-loops always run >= 1 scalar iteration on
       entry to h, so require strict `<` (u_iv + 4*step < bound); for inclusive
       `<=` or top-tested loops, `<=` (u_iv + 4*step <= bound) leaves the final
       iteration (and any boundary overflow check) to the scalar tail. */
    s->values[u_cmp].cond = (self_loop && !is_inclusive) ? (is_signed ? CC_L : CC_B) : (is_signed ? CC_LE : CC_BE);
    s->blocks[u_hdr].kind = SB_IF;
    s->blocks[u_hdr].control = u_cmp;
    s->blocks[u_hdr].succ[0] = u_body;
    s->blocks[u_hdr].succ[1] = merge;

    /* u_body: clone body 4 times sequentially. */
    ssa_push(s, &s->blocks[u_body].preds, u_hdr);
    s->blocks[u_body].sealed = true;
    int32_t cur[8];
    for (uint32_t k = 0; k < phi_count; ++k) cur[k] = u_phis[k];
    for (unsigned copy = 0; copy < 4 && !s->failed; ++copy) {
      int32_t cmap[24];
      for (uint32_t i = 0; i < body_count; ++i) {
        int32_t orig_id = body_vals[i];
        SsaValue orig = s->values[orig_id];
        int64_t aux = ssa_aux(s, &orig), aux2 = ssa_aux2(s, &orig);
        int32_t ops[3] = {orig.a, orig.b, orig.c};
        for (int oi = 0; oi < 3; ++oi) {
          int32_t op = ssa_resolve(s, ops[oi]);
          if (op < 0) { ops[oi] = -1; continue; }
          bool mapped = false;
          for (uint32_t k = 0; k < phi_count; ++k)
            if (phis[k] == op) { ops[oi] = cur[k]; mapped = true; break; }
          if (!mapped) {
            for (uint32_t j = 0; j < i; ++j)
              if (body_vals[j] == op) { ops[oi] = cmap[j]; mapped = true; break; }
          }
          if (!mapped) ops[oi] = op;
        }
        uint8_t new_op = (orig_id == iv_next && orig.op == SO_ADDO) ? SO_ADD : orig.op;
        int64_t new_aux = (orig_id == iv_next && orig.op == SO_ADDO) ? 0 : aux;
        int64_t new_aux2 = (orig_id == iv_next && orig.op == SO_ADDO) ? 0 : aux2;
        int32_t nid = ssa_unroll_emit(s, u_body, new_op, orig.cls, ops[0], ops[1], ops[2], new_aux, new_aux2);
        if (s->failed) break;
        SsaValue *nv = &s->values[nid];
        nv->cond = orig.cond;
        nv->w32 = orig.w32;
        nv->scale = orig.scale;
        nv->tbaa = orig.tbaa;
        nv->element_align = orig.element_align;
        nv->effect = (new_op == SO_ADD && orig.op == SO_ADDO) ? 0u : orig.effect;
        nv->element_address = orig.element_address;
        nv->defined_global = orig.defined_global;
        nv->index_load = orig.index_load;
        cmap[i] = nid;
      }
      if (s->failed) break;
      int32_t next_cur[8];
      for (uint32_t k = 0; k < phi_count; ++k) {
        int32_t nv = next_vals[k];
        int32_t mapped = nv;
        for (uint32_t j = 0; j < phi_count; ++j) if (phis[j] == nv) mapped = cur[j];
        for (uint32_t j = 0; j < body_count; ++j) if (body_vals[j] == nv) mapped = cmap[j];
        next_cur[k] = mapped;
      }
      for (uint32_t k = 0; k < phi_count; ++k) cur[k] = next_cur[k];
    }
    if (s->failed) break;
    for (uint32_t k = 0; k < phi_count; ++k)
      s->lists[ssa_val_list(s, &s->values[u_phis[k]]) + 1] = (uint32_t)cur[k];
    s->blocks[u_body].kind = SB_PLAIN;
    s->blocks[u_body].succ[0] = u_hdr;
    s->blocks[u_body].succ[1] = UINT32_MAX;

    /* merge: join guard-fail path(s) and u_hdr exit -> h. */
    ssa_push(s, &s->blocks[merge].preds, u_hdr);
    s->blocks[merge].sealed = true;
    uint32_t m_preds = s->blocks[merge].preds.count;
    for (uint32_t k = 0; k < phi_count; ++k) {
      int32_t min_vals[3];
      for (uint32_t pi = 0; pi + 1 < m_preds; ++pi) min_vals[pi] = init_vals[k];
      min_vals[m_preds - 1] = u_phis[k];
      uint32_t lst = ssa_list(s, min_vals, m_preds);
      int32_t mp = ssa_unroll_emit(s, merge, SO_PHI, s->values[phis[k]].cls, -1, -1, -1, 0, 0);
      if (s->failed) break;
      ssa_set_val_list(s, &s->values[mp], lst);
      ssa_set_val_count(s, &s->values[mp], m_preds);
      s->lists[ssa_val_list(s, &s->values[phis[k]]) + outside] = (uint32_t)mp;
    }
    if (s->failed) break;
    s->blocks[merge].kind = SB_PLAIN;
    s->blocks[merge].succ[0] = h;
    s->blocks[merge].succ[1] = UINT32_MAX;
    s->blocks[h].preds.items[outside] = merge;

    s->cfg_dirty = true;
    s->dom_valid = false;
    changed = true;
    if (s->ctx->optimization_remarks)
      fprintf(stderr, "remark: %s: unrolled scalar inner loop by 4\n", s->f->name);
  }
  return changed;
}

/* Runtime alias-check loop versioning for general counted inner loops:
   When a counted loop has indexed stores dst[i] and also reads invariant pointer
   loads (e.g. cfg.scale) or updates invariant pointer accumulators (e.g. stats.total += ...)
   whose static aliasing against dst blocked LICM / loop-memory promotion, clone
   a fast loop guarded by an O(1) runtime disjoint-range check. In the fast loop,
   invariant loads hoist to the fast preheader and invariant read-modify-write
   accumulators promote to SSA phis (stored back once on fast loop exit).
   Runs on both native (x86-64/AArch64/RV64) and WebAssembly before ssa_vloops
   and ssa_unroll_scalar, unlocking vectorization and unrolling on real stateful loops. */
typedef struct {
  int32_t base;
  uint64_t stride;
  int64_t min_disp;
  int64_t max_end_disp;
  int32_t sample_store;
} VerStoreRange;

typedef struct {
  int32_t base;
  int32_t index;
  uint8_t scale;
  int64_t disp;
  int64_t mem_type;
  uint64_t bytes;
  uint8_t cls;
  uint8_t tbaa;
  bool written;
  bool blocked;
  bool safe_pre;
} VerInvSlot;

static bool ssa_ver_in_blocks(uint32_t b, uint32_t h, const uint32_t *body, uint32_t nb) {
  if (b == h) return true;
  for (uint32_t i = 0; i < nb; ++i) if (body[i] == b) return true;
  return false;
}

static bool ssa_ver_may_trap(const SsaValue *v) {
  switch (v->op) {
  case SO_CHECK: case SO_CHECK_SHL: case SO_TRAP: case SO_PANIC:
  case SO_DIV: case SO_REM: case SO_ADDO: case SO_SUBO: case SO_MULO:
    return true;
  default:
    return false;
  }
}

static bool ssa_ver_ok_op(const Ssa *s, const SsaValue *v) {
  if (ssa_val_count(s, v) > 0) return false;
  switch (v->op) {
  case SO_PHI: case SO_CALL: case SO_VLOOP: case SO_AXPY:
  case SO_SVECTOR: case SO_SUM: case SO_VECTOR: case SO_SIMD: case SO_SIMD_CMP:
  case SO_VLOAD_VEC: case SO_VSTORE_VEC: case SO_VOP:
  case SO_ASM: case SO_COPYMEM: case SO_COPYN: case SO_FILLMEM: case SO_ZEROMEM:
    return false;
  default:
    return true;
  }
}

/* Match an indexed store/load address `base + iv * stride + disp` with loop-invariant base,
   including strength-reduced derived header phis `p = iv * derived_stride[k]`. */
static bool ssa_ver_match_indexed_store(Ssa *s, const SsaValue *st, int32_t iv,
                                        const int32_t *phis, const uint64_t *derived_stride, uint32_t phi_count,
                                        uint32_t h, const uint32_t *body, uint32_t nb,
                                        int32_t *out_base, uint64_t *out_stride, int64_t *out_disp) {
  SsaPlace sp = ssa_place(s, st);
  if (sp.base < 0) return false;
  if (sp.index >= 0) {
    if (ssa_ver_in_blocks(s->values[sp.base].block, h, body, nb)) return false;
    int32_t idx = ssa_resolve(s, sp.index);
    uint64_t mult = sp.scale ? (uint64_t)sp.scale : 1u;
    if (idx == iv) {
      *out_base = sp.base; *out_stride = mult; *out_disp = sp.displacement;
      return true;
    }
    for (uint32_t k = 0; k < phi_count; ++k) {
      if (derived_stride[k] && idx == phis[k] && mult * derived_stride[k] <= 64) {
        *out_base = sp.base; *out_stride = mult * derived_stride[k]; *out_disp = sp.displacement;
        return true;
      }
    }
    if (idx >= 0) {
      const SsaValue *iv_expr = &s->values[idx];
      uint64_t c = 0;
      if (iv_expr->op == SO_SHL && !iv_expr->rotate && ssa_resolve(s, iv_expr->a) == iv &&
          ssa_is_const(s, iv_expr->b, &c) && c <= 5) {
        *out_base = sp.base; *out_stride = mult * (UINT64_C(1) << c); *out_disp = sp.displacement;
        return *out_stride <= 64;
      }
      if (iv_expr->op == SO_MUL && ssa_resolve(s, iv_expr->a) == iv &&
          ssa_is_const(s, iv_expr->b, &c) && c >= 1 && c <= 64) {
        *out_base = sp.base; *out_stride = mult * c; *out_disp = sp.displacement;
        return *out_stride <= 64;
      }
    }
    return false;
  }
  /* Unindexed SO_STORE whose base is SO_ADD/SO_LEA(inv_base, iv * stride). */
  int32_t b = ssa_resolve(s, sp.base);
  if (b < 0 || !ssa_ver_in_blocks(s->values[b].block, h, body, nb)) return false;
  const SsaValue *bv = &s->values[b];
  if (bv->op != SO_ADD && bv->op != SO_LEA) return false;
  int32_t a0 = ssa_resolve(s, bv->a), a1 = ssa_resolve(s, bv->b);
  int64_t extra_disp = bv->op == SO_LEA ? ssa_aux(s, bv) : 0;
  if (bv->op == SO_LEA && a0 >= 0 && !ssa_ver_in_blocks(s->values[a0].block, h, body, nb)) {
    uint64_t mult = bv->scale ? (uint64_t)bv->scale : 1u;
    if (a1 == iv) {
      *out_base = a0; *out_stride = mult; *out_disp = sp.displacement + extra_disp;
      return true;
    }
    for (uint32_t k = 0; k < phi_count; ++k) {
      if (derived_stride[k] && a1 == phis[k] && mult * derived_stride[k] <= 64) {
        *out_base = a0; *out_stride = mult * derived_stride[k]; *out_disp = sp.displacement + extra_disp;
        return true;
      }
    }
  }
  if (bv->op == SO_ADD && a0 >= 0 && a1 >= 0) {
    int32_t inv_b = -1, vary = -1;
    if (!ssa_ver_in_blocks(s->values[a0].block, h, body, nb) &&
        ssa_ver_in_blocks(s->values[a1].block, h, body, nb)) {
      inv_b = a0; vary = a1;
    } else if (!ssa_ver_in_blocks(s->values[a1].block, h, body, nb) &&
               ssa_ver_in_blocks(s->values[a0].block, h, body, nb)) {
      inv_b = a1; vary = a0;
    }
    if (inv_b >= 0 && vary >= 0) {
      if (vary == iv) {
        *out_base = inv_b; *out_stride = 1; *out_disp = sp.displacement;
        return true;
      }
      for (uint32_t k = 0; k < phi_count; ++k) {
        if (derived_stride[k] && vary == phis[k] && derived_stride[k] <= 64) {
          *out_base = inv_b; *out_stride = derived_stride[k]; *out_disp = sp.displacement;
          return true;
        }
      }
      const SsaValue *vv = &s->values[vary];
      uint64_t c = 0;
      if (vv->op == SO_SHL && !vv->rotate && ssa_resolve(s, vv->a) == iv &&
          ssa_is_const(s, vv->b, &c) && c <= 6) {
        *out_base = inv_b; *out_stride = UINT64_C(1) << c; *out_disp = sp.displacement;
        return *out_stride <= 64;
      }
      if (vv->op == SO_MUL && ssa_resolve(s, vv->a) == iv &&
          ssa_is_const(s, vv->b, &c) && c >= 1 && c <= 64) {
        *out_base = inv_b; *out_stride = c; *out_disp = sp.displacement;
        return true;
      }
    }
  }
  return false;
}

bool ssa_version_alias_loops(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->debug_mode || s->ctx->rv32 || s->ctx->t32) return false;
  if (!s->dom_valid) ssa_dominators(s, order, n);
  bool changed = false;
  uint32_t orig_blocks = s->block_count;
  uint32_t versioned_count = 0;

  for (uint32_t bi = 0; bi < n && !s->failed && versioned_count < 4; ++bi) {
    uint32_t h = order[bi];
    if (h >= orig_blocks) continue;
    SsaBlock *hb = &s->blocks[h];
    if (hb->kind != SB_IF || hb->preds.count != 2 || hb->profile_cold) continue;
    uint32_t s0 = hb->succ[0], s1 = hb->succ[1];
    if (s0 == h || s1 == h || s0 == s1) continue;

    /* Match header-tested single-entry natural loop: h -> body[0..nb-1] -> h, h -> exit_b. */
    uint32_t body_blocks[4];
    uint32_t nb = 0, latch = UINT32_MAX, exit_b = UINT32_MAX;
    bool inverted = false;
    for (int side = 0; side < 2 && latch == UINT32_MAX; ++side) {
      uint32_t at = side == 0 ? s0 : s1;
      uint32_t cand_exit = side == 0 ? s1 : s0;
      uint32_t chain[4], cn = 0;
      bool ok_chain = true;
      while (ok_chain && cn < 4 && at < orig_blocks) {
        SsaBlock *cb = &s->blocks[at];
        if (cb->kind != SB_PLAIN || cb->preds.count != 1 || cb->profile_cold) { ok_chain = false; break; }
        chain[cn++] = at;
        if (cb->succ[0] == h) {
          for (uint32_t ci = 0; ci < cn; ++ci) body_blocks[ci] = chain[ci];
          nb = cn; latch = at; exit_b = cand_exit; inverted = (side == 1);
          break;
        }
        at = cb->succ[0];
      }
    }
    if (latch == UINT32_MAX || exit_b == h || exit_b >= orig_blocks) continue;
    if (ssa_ver_in_blocks(exit_b, h, body_blocks, nb)) continue;

    uint32_t outside = hb->preds.items[0] == latch ? 1u : hb->preds.items[1] == latch ? 0u : UINT32_MAX;
    if (outside == UINT32_MAX) continue;
    uint32_t inside = 1u - outside;
    uint32_t pre = hb->preds.items[outside];
    if (pre >= orig_blocks || ssa_ver_in_blocks(pre, h, body_blocks, nb)) continue;
    SsaBlock *pb = &s->blocks[pre];
    if (pb->kind != SB_PLAIN && !(pb->kind == SB_IF && pb->succ[0] != pb->succ[1])) continue;
    bool has_vloop = false;
    SSA_FOR_VAL(s, pb, pvid) {
      if (!s->values[pvid].dead && s->values[pvid].op == SO_VLOOP) { has_vloop = true; break; }
    }
    if (has_vloop) continue;

    /* Inspect header phis and loop compare. */
    int32_t cmp_id = ssa_resolve(s, hb->control);
    if (cmp_id < 0 || s->values[cmp_id].block != h || s->values[cmp_id].op != SO_CMP || s->values[cmp_id].dead)
      continue;
    int32_t phis[12], init_vals[12], next_vals[12];
    uint32_t phi_count = 0;
    bool hdr_ok = true;
    SSA_FOR_VAL(s, hb, hvid) {
      SsaValue *v = &s->values[hvid];
      if (v->dead) continue;
      if (v->op == SO_PHI) {
        if (phi_count >= 12 || ssa_val_count(s, v) != 2) { hdr_ok = false; break; }
        phis[phi_count] = hvid;
        init_vals[phi_count] = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + outside]);
        next_vals[phi_count] = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + inside]);
        ++phi_count;
      } else if (hvid != cmp_id && v->op != SO_CONST) {
        hdr_ok = false; break;
      }
    }
    if (!hdr_ok || phi_count == 0) continue;

    /* Normalize continue condition to `iv < bound` (unsigned CC_B or signed CC_L). */
    SsaValue *cmpv = &s->values[cmp_id];
    uint8_t cond = inverted ? (uint8_t)(cmpv->cond ^ 1u) : cmpv->cond;
    int32_t lhs = ssa_resolve(s, cmpv->a), rhs = ssa_resolve(s, cmpv->b);
    if (lhs < 0 || rhs < 0) continue;
    int32_t tested = -1, bound = -1;
    bool is_signed = false;
    if (cond == CC_B || cond == CC_L) { tested = lhs; bound = rhs; is_signed = (cond == CC_L); }
    else if (cond == CC_A || cond == CC_G) { tested = rhs; bound = lhs; is_signed = (cond == CC_G); }
    else continue;

    uint32_t iv_idx = UINT32_MAX;
    for (uint32_t k = 0; k < phi_count; ++k) if (phis[k] == tested) { iv_idx = k; break; }
    if (iv_idx == UINT32_MAX) continue;
    int32_t iv = phis[iv_idx], iv_init = init_vals[iv_idx], iv_next = next_vals[iv_idx];
    if (iv_init < 0 || iv_next < 0) continue;
    if (ssa_ver_in_blocks(s->values[bound].block, h, body_blocks, nb) && s->values[bound].op != SO_CONST)
      continue;
    if (!ssa_ver_in_blocks(s->values[iv_next].block, h, body_blocks, nb)) continue;
    SsaValue *ivnv = &s->values[iv_next];
    bool iv_is_addo = ivnv->op == SO_ADDO && (ssa_aux2(s, ivnv) != 0) == is_signed;
    if (ivnv->op != SO_ADD && !iv_is_addo) continue;
    int32_t iv_a = ssa_resolve(s, ivnv->a), iv_b = ssa_resolve(s, ivnv->b);
    int32_t step_id = iv_a == iv ? iv_b : iv_b == iv ? iv_a : -1;
    uint64_t const_step = 0;
    if (step_id < 0 || !ssa_is_const(s, step_id, &const_step) || const_step < 1 || const_step > 8)
      continue;
    /* Signed iv must be non-negative so `iv * stride` stays non-negative. */
    if (is_signed) {
      uint64_t ilo = 0, ihi = UINT64_MAX;
      ssa_range(s, iv_init, pre, &ilo, &ihi, 0);
      if (ihi > (uint64_t)INT64_MAX) continue;
    }

    /* Detect strength-reduced derived header phis: `p = phi(iv_init * stride, p + const_step * stride)`. */
    uint64_t derived_stride[12] = {0};
    for (uint32_t k = 0; k < phi_count; ++k) {
      if (phis[k] == iv) continue;
      int32_t nv_id = next_vals[k];
      if (nv_id < 0) continue;
      const SsaValue *nv = &s->values[nv_id];
      if (nv->op != SO_ADD && nv->op != SO_ADDO) continue;
      uint64_t step_k = 0;
      if (ssa_resolve(s, nv->a) == phis[k] && ssa_is_const(s, nv->b, &step_k)) {}
      else if (ssa_resolve(s, nv->b) == phis[k] && ssa_is_const(s, nv->a, &step_k)) {}
      else continue;
      if (!step_k || (step_k % const_step) != 0) continue;
      uint64_t st = step_k / const_step;
      if (st < 1 || st > 64) continue;
      int32_t ik = init_vals[k];
      if (ik < 0) continue;
      const SsaValue *ivk = &s->values[ik];
      uint64_t c0 = 0, ci = 0;
      bool init_ok = false;
      if (ssa_is_const(s, iv_init, &c0) && ssa_is_const(s, ik, &ci) && c0 * st == ci)
        init_ok = true;
      else if (ivk->op == SO_MUL &&
               ((ssa_resolve(s, ivk->a) == iv_init && ssa_is_const(s, ivk->b, &ci) && ci == st) ||
                (ssa_resolve(s, ivk->b) == iv_init && ssa_is_const(s, ivk->a, &ci) && ci == st)))
        init_ok = true;
      else if (ivk->op == SO_SHL && !ivk->rotate && ssa_resolve(s, ivk->a) == iv_init &&
               ssa_is_const(s, ivk->b, &ci) && ci <= 6 && (UINT64_C(1) << ci) == st)
        init_ok = true;
      if (init_ok) derived_stride[k] = st;
    }

    /* Collect all body values, indexed store/load ranges, and candidate invariant accesses. */
    int32_t body_vals[96];
    uint32_t body_count = 0;
    bool inv_check_mask[96] = {0};
    VerStoreRange ranges[4], lranges[4];
    uint32_t range_count = 0, lrange_count = 0;
    VerInvSlot slots[6];
    uint32_t slot_count = 0;
    bool body_ok = true;
    bool seen_trap = false;

    for (uint32_t ci = 0; ci < nb && body_ok; ++ci) {
      SSA_FOR_VAL(s, &s->blocks[body_blocks[ci]], bvid) {
        SsaValue *v = &s->values[bvid];
        if (v->dead) continue;
        if (body_count >= 96 || !ssa_ver_ok_op(s, v)) { body_ok = false; break; }
        uint32_t cur_idx = body_count++;
        body_vals[cur_idx] = bvid;
        /* Loop-invariant SO_CHECK (e.g. pointer null/align checks on invariant params)
           can hoist safely into fast_pre (which only runs when iv_init < bound) as
           long as no non-invariant trap preceded it. */
        if (v->op == SO_CHECK && !seen_trap) {
          int32_t ca = ssa_resolve(s, v->a), cb = ssa_resolve(s, v->b);
          bool a_inv = ca < 0 || !ssa_ver_in_blocks(s->values[ca].block, h, body_blocks, nb) || s->values[ca].op == SO_CONST;
          bool b_inv = cb < 0 || !ssa_ver_in_blocks(s->values[cb].block, h, body_blocks, nb) || s->values[cb].op == SO_CONST;
          if (a_inv && b_inv) {
            inv_check_mask[cur_idx] = true;
            continue;
          }
        }
        if (v->op == SO_STORE) {
          int32_t sbase = -1;
          uint64_t sstride = 0;
          int64_t sdisp = 0;
          uint64_t sbytes = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
          if (ssa_ver_match_indexed_store(s, v, iv, phis, derived_stride, phi_count, h, body_blocks, nb, &sbase, &sstride, &sdisp)) {
            if (sdisp < 0 || !sbytes) { body_ok = false; break; }
            uint32_t ri = UINT32_MAX;
            for (uint32_t r = 0; r < range_count; ++r) {
              if (ranges[r].base == sbase && ranges[r].stride == sstride) { ri = r; break; }
            }
            if (ri == UINT32_MAX) {
              if (range_count >= 4) { body_ok = false; break; }
              ri = range_count++;
              ranges[ri] = (VerStoreRange){sbase, sstride, sdisp, sdisp + (int64_t)sbytes, bvid};
            } else {
              if (sdisp < ranges[ri].min_disp) ranges[ri].min_disp = sdisp;
              if (sdisp + (int64_t)sbytes > ranges[ri].max_end_disp)
                ranges[ri].max_end_disp = sdisp + (int64_t)sbytes;
            }
          } else {
            /* Check if it is an invariant store candidate for accumulator promotion. */
            SsaPlace sp = ssa_place(s, v);
            int32_t sv = ssa_resolve(s, v->c);
            uint8_t sscale = sp.index >= 0 ? (sp.scale ? sp.scale : 1) : 1;
            if (sp.base < 0 || sp.displacement < 0 || sv < 0 ||
                ssa_ver_in_blocks(s->values[sp.base].block, h, body_blocks, nb) ||
                (sp.index >= 0 && ssa_ver_in_blocks(s->values[sp.index].block, h, body_blocks, nb)) ||
                !sbytes || (sbytes != 4 && sbytes != 8)) {
              body_ok = false; break;
            }
            /* Only promote if the store value matches the load class (int/f32/f64). */
            int64_t mt = ssa_aux2(s, v);
            uint8_t cls = (mt >> 9 & 1) ? (sbytes == 8 ? SC_F64 : SC_F32) : SC_INT;
            if (s->values[sv].cls != cls) { body_ok = false; break; }
            uint32_t si = UINT32_MAX;
            for (uint32_t k = 0; k < slot_count; ++k) {
              if (slots[k].base == sp.base && slots[k].index == sp.index &&
                  slots[k].scale == sscale && slots[k].disp == sp.displacement) { si = k; break; }
            }
            if (si == UINT32_MAX) {
              if (slot_count >= 6) { body_ok = false; break; }
              si = slot_count++;
              bool safe_p = !seen_trap || (sp.index < 0 && (s->values[sp.base].op == SO_FRAME ||
                            s->values[sp.base].op == SO_SYMBOL ||
                            ssa_dom_access_safe(s, pre, sp.base, sp.displacement, sbytes, cls, mt, v->tbaa, false, NULL)));
              slots[si] = (VerInvSlot){sp.base, sp.index, sscale, sp.displacement, mt, sbytes, cls, v->tbaa, true, false, safe_p};
            } else {
              if ((slots[si].mem_type & ~(int64_t)0x100) != (mt & ~(int64_t)0x100) || slots[si].cls != cls) {
                body_ok = false; break;
              }
              slots[si].written = true;
            }
          }
        } else if (v->op == SO_LOAD) {
          SsaPlace sp = ssa_place(s, v);
          uint64_t lbytes = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
          int32_t lbase = -1;
          uint64_t lstride = 0;
          int64_t ldisp = 0;
          uint8_t lscale = sp.index >= 0 ? (sp.scale ? sp.scale : 1) : 1;
          if (sp.base >= 0 && sp.displacement >= 0 && lbytes &&
              !ssa_ver_in_blocks(s->values[sp.base].block, h, body_blocks, nb) &&
              (sp.index < 0 || !ssa_ver_in_blocks(s->values[sp.index].block, h, body_blocks, nb)) &&
              !ssa_immutable_symbol(s, sp.base)) {
            int64_t mt = ssa_aux2(s, v);
            uint32_t si = UINT32_MAX;
            for (uint32_t k = 0; k < slot_count; ++k) {
              if (slots[k].base == sp.base && slots[k].index == sp.index &&
                  slots[k].scale == lscale && slots[k].disp == sp.displacement) { si = k; break; }
            }
            if (si == UINT32_MAX) {
              if (slot_count < 6) {
                si = slot_count++;
                bool safe_p = !seen_trap || (sp.index < 0 && (s->values[sp.base].op == SO_FRAME ||
                              s->values[sp.base].op == SO_SYMBOL ||
                              ssa_dom_access_safe(s, pre, sp.base, sp.displacement, lbytes, v->cls, mt, v->tbaa, false, NULL)));
                slots[si] = (VerInvSlot){sp.base, sp.index, lscale, sp.displacement, mt, lbytes, v->cls, v->tbaa, false, false, safe_p};
              }
            } else if (slots[si].mem_type != mt || slots[si].cls != v->cls) {
              /* Conflicting load width/sign at same offset: disqualify. */
              slots[si].safe_pre = false;
            }
          } else if (lbytes && ssa_ver_match_indexed_store(s, v, iv, phis, derived_stride, phi_count, h, body_blocks, nb, &lbase, &lstride, &ldisp) &&
                     ldisp >= 0) {
            uint32_t li = UINT32_MAX;
            for (uint32_t r = 0; r < lrange_count; ++r) {
              if (lranges[r].base == lbase && lranges[r].stride == lstride) { li = r; break; }
            }
            if (li == UINT32_MAX) {
              if (lrange_count < 4) {
                lranges[lrange_count++] = (VerStoreRange){lbase, lstride, ldisp, ldisp + (int64_t)lbytes, bvid};
              }
            } else {
              if (ldisp < lranges[li].min_disp) lranges[li].min_disp = ldisp;
              if (ldisp + (int64_t)lbytes > lranges[li].max_end_disp)
                lranges[li].max_end_disp = ldisp + (int64_t)lbytes;
            }
          }
        }
        if (ssa_ver_may_trap(v)) seen_trap = true;
      }
    }
    if (!body_ok || range_count == 0 || slot_count == 0) continue;

    /* Merge any indexed load ranges into ranges[] (up to 6 total) so written
       accumulators can runtime-check disjointness against indexed loads too. */
    VerStoreRange all_ranges[6];
    uint32_t store_range_count = range_count;
    uint32_t total_ranges = range_count;
    for (uint32_t r = 0; r < range_count; ++r) all_ranges[r] = ranges[r];
    for (uint32_t lr = 0; lr < lrange_count; ++lr) {
      uint32_t ri = UINT32_MAX;
      for (uint32_t r = 0; r < total_ranges; ++r) {
        if (all_ranges[r].base == lranges[lr].base && all_ranges[r].stride == lranges[lr].stride) { ri = r; break; }
      }
      if (ri != UINT32_MAX) {
        if (lranges[lr].min_disp < all_ranges[ri].min_disp) all_ranges[ri].min_disp = lranges[lr].min_disp;
        if (lranges[lr].max_end_disp > all_ranges[ri].max_end_disp)
          all_ranges[ri].max_end_disp = lranges[lr].max_end_disp;
      } else if (total_ranges < 6) {
        all_ranges[total_ranges++] = lranges[lr];
      }
    }

    /* Filter invariant slots: keep only those safe to pre-load, compatible with
       any non-indexed loads/stores, and actually blocked by >= 1 indexed range. */
    typedef struct { uint32_t kind; uint32_t a, b; } VerCheck; /* kind 0: all_ranges[a] vs slot b; kind 1: slot a vs slot b */
    VerCheck checks[12];
    uint32_t check_count = 0;
    bool slot_use[6] = {0};
    bool range_used[6] = {0};
    uint32_t usable_slots = 0;

    for (uint32_t si = 0; si < slot_count; ++si) {
      if (!slots[si].safe_pre) continue;
      bool ok_slot = true;
      SsaPlace ip = {slots[si].base, slots[si].index, slots[si].scale, slots[si].disp};
      if (slots[si].written) {
        /* Ensure no trap can abort after accumulator writes, and every other load
           in the loop is either disjoint, another invariant slot, or in all_ranges[]. */
        if (seen_trap) ok_slot = false;
        for (uint32_t i = 0; i < body_count && ok_slot; ++i) {
          const SsaValue *v = &s->values[body_vals[i]];
          if (v->op != SO_LOAD) continue;
          SsaPlace lp = ssa_place(s, v);
          uint8_t lscale = lp.index >= 0 ? (lp.scale ? lp.scale : 1) : 1;
          if (lp.base == slots[si].base && lp.index == slots[si].index &&
              lscale == slots[si].scale && lp.displacement == slots[si].disp) continue;
          uint64_t lb = ((uint64_t)ssa_aux2(s, v) & 0xff) / 8;
          if (!ssa_places_disjoint(s, ip, slots[si].bytes, slots[si].tbaa, lp, lb, v->tbaa)) {
            int32_t lbase = -1; uint64_t lstride = 0; int64_t ldisp = 0;
            if (ssa_ver_match_indexed_store(s, v, iv, phis, derived_stride, phi_count, h, body_blocks, nb, &lbase, &lstride, &ldisp) && ldisp >= 0) {
              bool found_r = false;
              for (uint32_t r = 0; r < total_ranges; ++r) {
                if (all_ranges[r].base == lbase && all_ranges[r].stride == lstride) { found_r = true; break; }
              }
              if (!found_r) ok_slot = false;
            } else if (lp.base < 0 || ssa_ver_in_blocks(s->values[lp.base].block, h, body_blocks, nb) ||
                       (lp.index >= 0 && ssa_ver_in_blocks(s->values[lp.index].block, h, body_blocks, nb))) {
              ok_slot = false;
            }
          }
        }
      }
      if (!ok_slot) continue;
      bool needs_check = false;
      uint32_t max_r = slots[si].written ? total_ranges : store_range_count;
      for (uint32_t r = 0; r < max_r && ok_slot; ++r) {
        const SsaValue *st = &s->values[all_ranges[r].sample_store];
        SsaPlace sp = ssa_place(s, st);
        uint64_t sb = ((uint64_t)ssa_aux2(s, st) & 0xff) / 8;
        uint64_t rspan = (uint64_t)(all_ranges[r].max_end_disp - all_ranges[r].min_disp);
        bool single = (rspan == sb && all_ranges[r].min_disp == sp.displacement);
        if (!single || !ssa_places_disjoint(s, ip, slots[si].bytes, slots[si].tbaa, sp, sb, st->tbaa)) {
          needs_check = true;
          if (check_count >= 12) { ok_slot = false; break; }
          checks[check_count++] = (VerCheck){0, r, si};
          range_used[r] = true;
        }
      }
      /* For written slots, also check against other invariant slots. */
      if (ok_slot && slots[si].written) {
        for (uint32_t sj = 0; sj < slot_count && ok_slot; ++sj) {
          if (sj == si) continue;
          SsaPlace jp = {slots[sj].base, slots[sj].index, slots[sj].scale, slots[sj].disp};
          if (slots[si].base == slots[sj].base && slots[si].index == slots[sj].index &&
              slots[si].scale == slots[sj].scale) {
            int64_t a0 = slots[si].disp, a1 = a0 + (int64_t)slots[si].bytes;
            int64_t b0 = slots[sj].disp, b1 = b0 + (int64_t)slots[sj].bytes;
            if (a0 < b1 && b0 < a1) ok_slot = false;
          } else if (!ssa_places_disjoint(s, ip, slots[si].bytes, slots[si].tbaa, jp, slots[sj].bytes, slots[sj].tbaa)) {
            if (check_count >= 12) { ok_slot = false; break; }
            checks[check_count++] = (VerCheck){1, si, sj};
          }
        }
      }
      if (ok_slot && (needs_check || slots[si].written)) {
        slot_use[si] = true;
        ++usable_slots;
      }
    }
    if (!usable_slots || !check_count) continue;
    /* Also verify every written invariant store in the body is actually promoted (none left unpromoted). */
    bool all_written_ok = true;
    for (uint32_t si = 0; si < slot_count; ++si)
      if (slots[si].written && !slot_use[si]) all_written_ok = false;
    if (!all_written_ok) continue;

    /* Ensure all loop values used outside {h, body_blocks} are header phis (or header defs). */
    int32_t out_vals[16];
    uint32_t out_count = 0;
    bool out_ok = true;
    for (uint32_t b = 0; b < s->block_count && out_ok; ++b) {
      if (ssa_ver_in_blocks(b, h, body_blocks, nb)) continue;
      SsaBlock *blk = &s->blocks[b];
      int32_t ctrls[4] = {blk->control, blk->control2, blk->control3, blk->control4};
      for (int ci = 0; ci < 4; ++ci) {
        int32_t op = ssa_resolve(s, ctrls[ci]);
        if (op >= 0 && ssa_ver_in_blocks(s->values[op].block, h, body_blocks, nb)) {
          bool found = false;
          for (uint32_t k = 0; k < out_count; ++k) if (out_vals[k] == op) { found = true; break; }
          if (!found) {
            if (s->values[op].block != h || out_count >= 16) { out_ok = false; break; }
            out_vals[out_count++] = op;
          }
        }
      }
      SSA_FOR_VAL(s, blk, vid) {
        if (s->values[vid].dead) continue;
        uint32_t ops = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
        for (uint32_t oi = 0; oi < ops; ++oi) {
          int32_t op = ssa_resolve(s, *ssa_slots[oi]);
          if (op >= 0 && ssa_ver_in_blocks(s->values[op].block, h, body_blocks, nb)) {
            bool found = false;
            for (uint32_t k = 0; k < out_count; ++k) if (out_vals[k] == op) { found = true; break; }
            if (!found) {
              if (s->values[op].block != h || out_count >= 16) { out_ok = false; break; }
              out_vals[out_count++] = op;
            }
          }
        }
      }
    }
    if (!out_ok) continue;

    /* ---- Build Versioned CFG ----
       pre -> guard0 -> ... -> fast_pre -> fast_h -> fast_body[0..nb-1] -> fast_h
                 |                               |
                 +----(any check fails)----> h   +---> fast_exit -> join_exit -> exit_b
                                             |                         ^
                                             +-------------------------+ */
    uint32_t guard0 = ssa_block(s);
    uint32_t fast_pre = ssa_block(s);
    uint32_t fast_h = ssa_block(s);
    uint32_t fast_body[4];
    for (uint32_t ci = 0; ci < nb; ++ci) fast_body[ci] = ssa_block(s);
    uint32_t fast_exit = ssa_block(s);
    uint32_t join_exit = ssa_block(s);
    if (s->failed) break;

    /* Redirect pre -> h to pre -> guard0. */
    if (s->blocks[pre].kind == SB_PLAIN) s->blocks[pre].succ[0] = guard0;
    else {
      if (s->blocks[pre].succ[0] == h) s->blocks[pre].succ[0] = guard0;
      else s->blocks[pre].succ[1] = guard0;
    }
    ssa_push(s, &s->blocks[guard0].preds, pre);
    s->blocks[guard0].sealed = true;

    /* Redirect h's exit edge (exit_b) -> join_exit, and replace h with join_exit in exit_b.preds. */
    if (s->blocks[h].succ[0] == exit_b) s->blocks[h].succ[0] = join_exit;
    else s->blocks[h].succ[1] = join_exit;
    ssa_push(s, &s->blocks[join_exit].preds, h);
    ssa_push(s, &s->blocks[join_exit].preds, fast_exit);
    s->blocks[join_exit].sealed = true;
    s->blocks[join_exit].kind = SB_PLAIN;
    s->blocks[join_exit].succ[0] = exit_b;
    s->blocks[join_exit].succ[1] = UINT32_MAX;
    for (uint32_t pi = 0; pi < s->blocks[exit_b].preds.count; ++pi) {
      if (s->blocks[exit_b].preds.items[pi] == h) {
        s->blocks[exit_b].preds.items[pi] = join_exit;
        break;
      }
    }

    /* Emit a slow_merge block so all guard-fail edges converge cleanly into h's single outside pred! */
    uint32_t slow_merge = ssa_block(s);
    if (s->failed) break;
    s->blocks[slow_merge].sealed = true;
    s->blocks[slow_merge].kind = SB_PLAIN;
    s->blocks[slow_merge].succ[0] = h;
    s->blocks[slow_merge].succ[1] = UINT32_MAX;
    s->blocks[h].preds.items[outside] = slow_merge;

    /* Guard chain starting at guard0. */
    uint32_t cur_g = guard0;
    int32_t bound_val = s->values[bound].op == SO_CONST
        ? ssa_unroll_emit(s, cur_g, SO_CONST, SC_INT, -1, -1, -1, ssa_aux(s, &s->values[bound]), 0)
        : bound;
    /* Guard 1: iv_init < bound (so loop runs >= 1 iteration). */
    int32_t c_nonempty = ssa_unroll_emit(s, cur_g, SO_CMP, SC_INT, iv_init, bound_val, -1, 0, 0);
    if (s->failed) break;
    s->values[c_nonempty].cond = is_signed ? CC_L : CC_B;
    uint32_t next_g = ssa_block(s);
    if (s->failed) break;
    s->blocks[cur_g].kind = SB_IF;
    s->blocks[cur_g].control = c_nonempty;
    s->blocks[cur_g].succ[0] = next_g;
    s->blocks[cur_g].succ[1] = slow_merge;
    ssa_push(s, &s->blocks[next_g].preds, cur_g);
    ssa_push(s, &s->blocks[slow_merge].preds, cur_g);
    s->blocks[next_g].sealed = true;
    cur_g = next_g;

    /* Guard 2: count = bound - iv_init <= max_safe_count (prevents count * stride overflow). */
    int32_t cnt = ssa_unroll_emit(s, cur_g, SO_SUB, SC_INT, bound_val, iv_init, -1, 0, 0);
    uint64_t max_cnt = s->ctx->wasm ? (UINT64_C(1) << 24) : (UINT64_C(1) << 50);
    int32_t c_max = ssa_unroll_emit(s, cur_g, SO_CONST, SC_INT, -1, -1, -1, (int64_t)max_cnt, 0);
    int32_t c_bound_ok = ssa_unroll_emit(s, cur_g, SO_CMP, SC_INT, cnt, c_max, -1, 0, 0);
    if (s->failed) break;
    s->values[c_bound_ok].cond = CC_BE;
    next_g = ssa_block(s);
    if (s->failed) break;
    s->blocks[cur_g].kind = SB_IF;
    s->blocks[cur_g].control = c_bound_ok;
    s->blocks[cur_g].succ[0] = next_g;
    s->blocks[cur_g].succ[1] = slow_merge;
    ssa_push(s, &s->blocks[next_g].preds, cur_g);
    ssa_push(s, &s->blocks[slow_merge].preds, cur_g);
    s->blocks[next_g].sealed = true;
    cur_g = next_g;

    /* Compute [r_start, r_end) for each used indexed range and guard r_end >= r_start (no wrap). */
    int32_t r_start[6], r_end[6];
    for (uint32_t r = 0; r < total_ranges && !s->failed; ++r) {
      if (!range_used[r]) { r_start[r] = r_end[r] = -1; continue; }
      int32_t stride_c = ssa_unroll_emit(s, cur_g, SO_CONST, SC_INT, -1, -1, -1, (int64_t)all_ranges[r].stride, 0);
      int32_t off0 = ssa_unroll_emit(s, cur_g, SO_MUL, SC_INT, iv_init, stride_c, -1, 0, 0);
      int32_t span = ssa_unroll_emit(s, cur_g, SO_MUL, SC_INT, cnt, stride_c, -1, 0, 0);
      int32_t b_lo = ssa_unroll_emit(s, cur_g, SO_ADD, SC_INT, all_ranges[r].base, off0, -1, 0, 0);
      if (all_ranges[r].min_disp > 0) {
        int32_t md = ssa_unroll_emit(s, cur_g, SO_CONST, SC_INT, -1, -1, -1, all_ranges[r].min_disp, 0);
        b_lo = ssa_unroll_emit(s, cur_g, SO_ADD, SC_INT, b_lo, md, -1, 0, 0);
      }
      int64_t extra = all_ranges[r].max_end_disp - all_ranges[r].min_disp;
      int32_t b_hi = ssa_unroll_emit(s, cur_g, SO_ADD, SC_INT, b_lo, span, -1, 0, 0);
      if (extra > 0) {
        int32_t ex = ssa_unroll_emit(s, cur_g, SO_CONST, SC_INT, -1, -1, -1, extra, 0);
        b_hi = ssa_unroll_emit(s, cur_g, SO_ADD, SC_INT, b_hi, ex, -1, 0, 0);
      }
      r_start[r] = b_lo; r_end[r] = b_hi;
      int32_t no_wrap = ssa_unroll_emit(s, cur_g, SO_CMP, SC_INT, b_hi, b_lo, -1, 0, 0);
      if (s->failed) break;
      s->values[no_wrap].cond = CC_AE;
      next_g = ssa_block(s);
      if (s->failed) break;
      s->blocks[cur_g].kind = SB_IF;
      s->blocks[cur_g].control = no_wrap;
      s->blocks[cur_g].succ[0] = next_g;
      s->blocks[cur_g].succ[1] = slow_merge;
      ssa_push(s, &s->blocks[next_g].preds, cur_g);
      ssa_push(s, &s->blocks[slow_merge].preds, cur_g);
      s->blocks[next_g].sealed = true;
      cur_g = next_g;
    }
    if (s->failed) break;

    /* Compute [s_start, s_end) for each invariant slot referenced in checks[]. */
    bool slot_checked[6] = {0};
    for (uint32_t ci = 0; ci < check_count; ++ci) {
      slot_checked[checks[ci].b] = true;
      if (checks[ci].kind == 1) slot_checked[checks[ci].a] = true;
    }
    int32_t s_start[6], s_end[6];
    for (uint32_t si = 0; si < slot_count && !s->failed; ++si) {
      if (!slot_checked[si]) { s_start[si] = s_end[si] = -1; continue; }
      int32_t lo = slots[si].base;
      if (slots[si].index >= 0) {
        lo = ssa_unroll_emit(s, cur_g, SO_LEA, SC_INT, slots[si].base, slots[si].index, -1, slots[si].disp, 0);
        if (s->failed) break;
        s->values[lo].scale = slots[si].scale;
      } else if (slots[si].disp > 0) {
        int32_t dc = ssa_unroll_emit(s, cur_g, SO_CONST, SC_INT, -1, -1, -1, slots[si].disp, 0);
        lo = ssa_unroll_emit(s, cur_g, SO_ADD, SC_INT, lo, dc, -1, 0, 0);
      }
      int32_t szc = ssa_unroll_emit(s, cur_g, SO_CONST, SC_INT, -1, -1, -1, (int64_t)slots[si].bytes, 0);
      int32_t hi = ssa_unroll_emit(s, cur_g, SO_ADD, SC_INT, lo, szc, -1, 0, 0);
      s_start[si] = lo; s_end[si] = hi;
    }
    if (s->failed) break;

    /* Emit disjointness checks: (a_end <= b_start) | (b_end <= a_start). */
    for (uint32_t ci = 0; ci < check_count && !s->failed; ++ci) {
      int32_t a0 = checks[ci].kind == 0 ? r_start[checks[ci].a] : s_start[checks[ci].a];
      int32_t a1 = checks[ci].kind == 0 ? r_end[checks[ci].a]   : s_end[checks[ci].a];
      int32_t b0 = s_start[checks[ci].b];
      int32_t b1 = s_end[checks[ci].b];
      int32_t c1 = ssa_unroll_emit(s, cur_g, SO_CMP, SC_INT, a1, b0, -1, 0, 0);
      int32_t c2 = ssa_unroll_emit(s, cur_g, SO_CMP, SC_INT, b1, a0, -1, 0, 0);
      if (s->failed) break;
      s->values[c1].cond = CC_BE;
      s->values[c2].cond = CC_BE;
      int32_t disj = ssa_unroll_emit(s, cur_g, SO_OR, SC_INT, c1, c2, -1, 0, 0);
      if (s->failed) break;
      uint32_t target_ok = (ci + 1 == check_count) ? fast_pre : ssa_block(s);
      if (s->failed) break;
      s->blocks[cur_g].kind = SB_IF;
      s->blocks[cur_g].control = disj;
      s->blocks[cur_g].succ[0] = target_ok;
      s->blocks[cur_g].succ[1] = slow_merge;
      ssa_push(s, &s->blocks[target_ok].preds, cur_g);
      ssa_push(s, &s->blocks[slow_merge].preds, cur_g);
      s->blocks[target_ok].sealed = true;
      cur_g = target_ok;
    }
    if (s->failed) break;

    /* fast_pre: hoist loop-invariant checks (since iv_init < bound guarantees iter 0
       executes) before preloading invariant loads and initial accumulator values. */
    for (uint32_t i = 0; i < body_count && !s->failed; ++i) {
      if (!inv_check_mask[i]) continue;
      SsaValue orig = s->values[body_vals[i]];
      int32_t ca = ssa_resolve(s, orig.a), cb = ssa_resolve(s, orig.b);
      if (ca >= 0 && ssa_ver_in_blocks(s->values[ca].block, h, body_blocks, nb) && s->values[ca].op == SO_CONST)
        ca = ssa_unroll_emit(s, fast_pre, SO_CONST, s->values[ca].cls, -1, -1, -1, ssa_aux(s, &s->values[ca]), 0);
      if (cb >= 0 && ssa_ver_in_blocks(s->values[cb].block, h, body_blocks, nb) && s->values[cb].op == SO_CONST)
        cb = ssa_unroll_emit(s, fast_pre, SO_CONST, s->values[cb].cls, -1, -1, -1, ssa_aux(s, &s->values[cb]), 0);
      int32_t chk = ssa_unroll_emit(s, fast_pre, SO_CHECK, SC_NONE, ca, cb, -1,
                                    ssa_aux(s, &orig), ssa_aux2(s, &orig));
      if (s->failed) break;
      s->values[chk].cond = orig.cond;
      s->values[chk].w32 = orig.w32;
      s->values[chk].effect = 1;
    }
    int32_t pre_vals[6];
    for (uint32_t si = 0; si < slot_count && !s->failed; ++si) {
      if (!slot_use[si]) { pre_vals[si] = -1; continue; }
      int32_t ld = ssa_unroll_emit(s, fast_pre, SO_LOAD, slots[si].cls, slots[si].base, slots[si].index, -1,
                                   slots[si].disp, slots[si].mem_type);
      if (s->failed) break;
      s->values[ld].scale = slots[si].scale;
      s->values[ld].tbaa = slots[si].tbaa;
      pre_vals[si] = ld;
    }
    if (s->failed) break;
    s->blocks[fast_pre].kind = SB_PLAIN;
    s->blocks[fast_pre].succ[0] = fast_h;
    s->blocks[fast_pre].succ[1] = UINT32_MAX;

    /* fast_h: clone original header phis + add accumulator phis. */
    ssa_push(s, &s->blocks[fast_h].preds, fast_pre);
    ssa_push(s, &s->blocks[fast_h].preds, fast_body[nb - 1]);
    s->blocks[fast_h].sealed = true;
    int32_t f_phis[12], acc_phis[6];
    for (uint32_t k = 0; k < phi_count && !s->failed; ++k) {
      int32_t in2[2] = {init_vals[k], init_vals[k]};
      uint32_t lst = ssa_list(s, in2, 2);
      f_phis[k] = ssa_unroll_emit(s, fast_h, SO_PHI, s->values[phis[k]].cls, -1, -1, -1, 0, 0);
      if (s->failed) break;
      ssa_set_val_list(s, &s->values[f_phis[k]], lst);
      ssa_set_val_count(s, &s->values[f_phis[k]], 2);
    }
    for (uint32_t si = 0; si < slot_count && !s->failed; ++si) {
      if (!slot_use[si] || !slots[si].written) { acc_phis[si] = -1; continue; }
      int32_t in2[2] = {pre_vals[si], pre_vals[si]};
      uint32_t lst = ssa_list(s, in2, 2);
      acc_phis[si] = ssa_unroll_emit(s, fast_h, SO_PHI, slots[si].cls, -1, -1, -1, 0, 0);
      if (s->failed) break;
      ssa_set_val_list(s, &s->values[acc_phis[si]], lst);
      ssa_set_val_count(s, &s->values[acc_phis[si]], 2);
    }
    if (s->failed) break;

    /* Clone header compare in fast_h. */
    SsaValue orig_cmp = s->values[cmp_id];
    int32_t f_ca = ssa_resolve(s, orig_cmp.a), f_cb = ssa_resolve(s, orig_cmp.b);
    for (uint32_t k = 0; k < phi_count; ++k) {
      if (phis[k] == f_ca) f_ca = f_phis[k];
      if (phis[k] == f_cb) f_cb = f_phis[k];
    }
    if (f_ca >= 0 && s->values[f_ca].block == h && s->values[f_ca].op == SO_CONST)
      f_ca = ssa_unroll_emit(s, fast_h, SO_CONST, s->values[f_ca].cls, -1, -1, -1, ssa_aux(s, &s->values[f_ca]), 0);
    if (f_cb >= 0 && s->values[f_cb].block == h && s->values[f_cb].op == SO_CONST)
      f_cb = ssa_unroll_emit(s, fast_h, SO_CONST, s->values[f_cb].cls, -1, -1, -1, ssa_aux(s, &s->values[f_cb]), 0);
    int32_t f_cmp = ssa_unroll_emit(s, fast_h, SO_CMP, SC_INT, f_ca, f_cb, -1, 0, 0);
    if (s->failed) break;
    s->values[f_cmp].cond = orig_cmp.cond;
    s->values[f_cmp].w32 = orig_cmp.w32;
    s->blocks[fast_h].kind = SB_IF;
    s->blocks[fast_h].control = f_cmp;
    s->blocks[fast_h].succ[0] = inverted ? fast_exit : fast_body[0];
    s->blocks[fast_h].succ[1] = inverted ? fast_body[0] : fast_exit;

    /* Clone fast_body[0..nb-1], substituting hoisted loads and accumulator state. */
    int32_t acc_cur[6];
    for (uint32_t si = 0; si < slot_count; ++si) acc_cur[si] = acc_phis[si];
    int32_t body_map[96];
    uint32_t bidx = 0;
    for (uint32_t ci = 0; ci < nb && !s->failed; ++ci) {
      uint32_t fb = fast_body[ci];
      ssa_push(s, &s->blocks[fb].preds, ci == 0 ? fast_h : fast_body[ci - 1]);
      s->blocks[fb].sealed = true;
      s->blocks[fb].kind = SB_PLAIN;
      s->blocks[fb].succ[0] = (ci + 1 < nb) ? fast_body[ci + 1] : fast_h;
      s->blocks[fb].succ[1] = UINT32_MAX;
      SSA_FOR_VAL(s, &s->blocks[body_blocks[ci]], bvid) {
        SsaValue orig = s->values[bvid];
        if (orig.dead) continue;
        uint32_t my_idx = bidx++;
        if (inv_check_mask[my_idx]) { body_map[my_idx] = -1; continue; }
        /* Check if this is a promoted invariant load or store. */
        if (orig.op == SO_LOAD || orig.op == SO_STORE) {
          SsaPlace sp = ssa_place(s, &orig);
          uint8_t sscale = sp.index >= 0 ? (sp.scale ? sp.scale : 1) : 1;
          int match_si = -1;
          if (sp.base >= 0) {
            for (uint32_t si = 0; si < slot_count; ++si) {
              if (slot_use[si] && slots[si].base == sp.base && slots[si].index == sp.index &&
                  slots[si].scale == sscale && slots[si].disp == sp.displacement) {
                match_si = (int)si;
                break;
              }
            }
          }
          if (match_si >= 0) {
            if (orig.op == SO_LOAD) {
              body_map[my_idx] = slots[match_si].written ? acc_cur[match_si] : pre_vals[match_si];
              continue;
            } else {
              int32_t sv = ssa_resolve(s, orig.c);
              int32_t mapped = sv;
              for (uint32_t k = 0; k < phi_count; ++k) if (phis[k] == sv) { mapped = f_phis[k]; break; }
              for (uint32_t j = 0; j < my_idx; ++j) if (body_vals[j] == sv) { mapped = body_map[j]; break; }
              acc_cur[match_si] = mapped;
              body_map[my_idx] = -1;
              continue;
            }
          }
        }
        int64_t aux = ssa_aux(s, &orig), aux2 = ssa_aux2(s, &orig);
        int32_t ops[3] = {orig.a, orig.b, orig.c};
        for (int oi = 0; oi < 3; ++oi) {
          int32_t op = ssa_resolve(s, ops[oi]);
          if (op < 0) { ops[oi] = -1; continue; }
          bool mapped = false;
          for (uint32_t k = 0; k < phi_count; ++k)
            if (phis[k] == op) { ops[oi] = f_phis[k]; mapped = true; break; }
          if (!mapped) {
            for (uint32_t j = 0; j < my_idx; ++j)
              if (body_vals[j] == op) { ops[oi] = body_map[j]; mapped = true; break; }
          }
          if (!mapped) ops[oi] = op;
        }
        int32_t nid = ssa_unroll_emit(s, fb, orig.op, orig.cls, ops[0], ops[1], ops[2], aux, aux2);
        if (s->failed) break;
        SsaValue *nv = &s->values[nid];
        nv->cond = orig.cond;
        nv->w32 = orig.w32;
        nv->scale = orig.scale;
        nv->tbaa = orig.tbaa;
        nv->w32 = orig.w32;
        nv->rotate = orig.rotate;
        nv->element_align = orig.element_align;
        nv->effect = orig.effect;
        nv->element_address = orig.element_address;
        nv->defined_global = orig.defined_global;
        nv->index_load = orig.index_load;
        body_map[my_idx] = nid;
      }
    }
    if (s->failed) break;

    /* Patch back-edge phi inputs in fast_h. */
    for (uint32_t k = 0; k < phi_count; ++k) {
      int32_t nv = next_vals[k];
      int32_t mapped = nv;
      for (uint32_t j = 0; j < phi_count; ++j) if (phis[j] == nv) mapped = f_phis[j];
      for (uint32_t j = 0; j < body_count; ++j) if (body_vals[j] == nv) mapped = body_map[j];
      s->lists[ssa_val_list(s, &s->values[f_phis[k]]) + 1] = (uint32_t)mapped;
    }
    for (uint32_t si = 0; si < slot_count; ++si) {
      if (acc_phis[si] >= 0)
        s->lists[ssa_val_list(s, &s->values[acc_phis[si]]) + 1] = (uint32_t)acc_cur[si];
    }

    /* fast_exit: write back promoted accumulators once on loop exit -> join_exit. */
    ssa_push(s, &s->blocks[fast_exit].preds, fast_h);
    s->blocks[fast_exit].sealed = true;
    for (uint32_t si = 0; si < slot_count && !s->failed; ++si) {
      if (acc_phis[si] < 0) continue;
      int32_t st = ssa_unroll_emit(s, fast_exit, SO_STORE, SC_NONE, slots[si].base, slots[si].index, acc_phis[si],
                                   slots[si].disp, slots[si].mem_type);
      if (s->failed) break;
      s->values[st].scale = slots[si].scale;
      s->values[st].tbaa = slots[si].tbaa;
      s->values[st].effect = 1;
    }
    if (s->failed) break;
    s->blocks[fast_exit].kind = SB_PLAIN;
    s->blocks[fast_exit].succ[0] = join_exit;
    s->blocks[fast_exit].succ[1] = UINT32_MAX;

    /* join_exit: create join phis for any header values used outside the loop and rewrite outside uses. */
    int32_t join_phis[16];
    for (uint32_t oi = 0; oi < out_count && !s->failed; ++oi) {
      int32_t ov = out_vals[oi];
      int32_t fv = -1;
      for (uint32_t k = 0; k < phi_count; ++k) if (phis[k] == ov) { fv = f_phis[k]; break; }
      if (fv < 0 && ov == cmp_id) fv = f_cmp;
      if (fv < 0 && s->values[ov].op == SO_CONST)
        fv = ssa_unroll_emit(s, fast_exit, SO_CONST, s->values[ov].cls, -1, -1, -1, ssa_aux(s, &s->values[ov]), 0);
      if (fv < 0) { s->failed = true; break; }
      int32_t in2[2] = {ov, fv};
      uint32_t lst = ssa_list(s, in2, 2);
      join_phis[oi] = ssa_unroll_emit(s, join_exit, SO_PHI, s->values[ov].cls, -1, -1, -1, 0, 0);
      if (s->failed) break;
      ssa_set_val_list(s, &s->values[join_phis[oi]], lst);
      ssa_set_val_count(s, &s->values[join_phis[oi]], 2);
    }
    if (s->failed) break;
    if (out_count) {
      for (uint32_t b = 0; b < guard0; ++b) {
        if (ssa_ver_in_blocks(b, h, body_blocks, nb)) continue;
        SsaBlock *blk = &s->blocks[b];
        int32_t *cptr[4] = {&blk->control, &blk->control2, &blk->control3, &blk->control4};
        for (int ci = 0; ci < 4; ++ci) {
          int32_t op = ssa_resolve(s, *cptr[ci]);
          for (uint32_t oi = 0; oi < out_count; ++oi)
            if (op == out_vals[oi]) { *cptr[ci] = join_phis[oi]; break; }
        }
        SSA_FOR_VAL(s, blk, vid) {
          if (s->values[vid].dead) continue;
          uint32_t ops = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t ui = 0; ui < ops; ++ui) {
            int32_t op = ssa_resolve(s, *ssa_slots[ui]);
            for (uint32_t oi = 0; oi < out_count; ++oi)
              if (op == out_vals[oi]) { *ssa_slots[ui] = join_phis[oi]; break; }
          }
        }
      }
    }

    s->cfg_dirty = true;
    s->dom_valid = false;
    changed = true;
    ++versioned_count;
    if (s->ctx->optimization_remarks)
      fprintf(stderr, "remark: %s: versioned loop with %u runtime alias check(s) (%u invariant slot(s))\n",
              s->f->name, check_count, usable_slots);
  }
  return changed;
}

