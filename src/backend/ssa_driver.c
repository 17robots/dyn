#include "ssa_internal.h"

/* ---- Entry point ---- */

static bool ssa_enabled(BackendContext *ctx, const DynSource *source) {
  (void)ctx;
  (void)source;
  return true;
}
/* SSA work before emission: construction, optimization and register
   allocation. It reads the context but writes only the function's own state,
   except for string literals: with defer_literals they become placeholder
   symbols, interned in encounter order by ssa_finish. Preparation can then
   run on worker threads while emission stays serial, in function order. */
/* DYN_SKIP=hoist,fold turns those optional SSA passes off, and with them
   the IR optimizer's "inline" and "propagate". tools/bisect-passes.py uses
   it to find the pass behind a release build that differs from debug. */
bool ssa_pass_on(const char *name) {
  return dyn_optimization_pass_on(name);
}
static bool ssa_verify_enabled(void) {
  static _Atomic(const char *) slot;
  const char *v = dyn_env_once(&slot, "DYN_VERIFY_SSA");
  return v && *v && strcmp(v, "0") != 0;
}
static void ssa_check_invariants(Ssa *s, const uint32_t *order, uint32_t n, const char *stage) {
  if (!ssa_verify_enabled() || s->failed || s->unsupported) return;
  if (!ssa_verify(s, order, n, stage)) abort();
}
/* Coalesce single-predecessor SB_PLAIN chains (such as diamonds flattened by
   ssa_selects) into one block so check coalescing and CMP/SELECT fusion see
   the whole straight-line sequence together. */
static bool ssa_merge_plain(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t a = order[i];
    for (;;) {
      SsaBlock *ab = &s->blocks[a];
      if (ab->kind != SB_PLAIN || ab->succ[0] >= s->block_count || ab->succ[0] == a) break;
      uint32_t b = ab->succ[0];
      SsaBlock *bb = &s->blocks[b];
      if (bb->preds.count != 1 || bb->preds.items[0] != a) break;
      bool has_phi = false;
      SSA_FOR_VAL(s, bb, id) {
        if (s->values[id].op == SO_PHI) { has_phi = true; break; }
      }
      if (has_phi) break;
      ssa_block_splice_append(s, a, b);
      ab = &s->blocks[a];
      bb = &s->blocks[b];
      ab->kind = bb->kind;
      ab->control = bb->control;
      ab->control2 = bb->control2;
      ab->control3 = bb->control3;
      ab->control4 = bb->control4;
      ab->succ[0] = bb->succ[0];
      ab->succ[1] = bb->succ[1];
      ab->table = bb->table;
      uint32_t sc = ssa_successors(s, ab);
      for (uint32_t si = 0; si < sc; ++si) {
        uint32_t succ = ssa_successor(s, ab, si);
        if (succ >= s->block_count) continue;
        SsaBlock *sb = &s->blocks[succ];
        for (uint32_t p = 0; p < sb->preds.count; ++p)
          if (sb->preds.items[p] == b) sb->preds.items[p] = a;
      }
      bb->preds.count = 0;
      bb->kind = SB_EXIT;
      bb->succ[0] = bb->succ[1] = UINT32_MAX;
      changed = true;
    }
  }
  return changed;
}
/* Whether knowing `have` (a op b) determines `want` (a op' b). */
static bool ssa_cond_implies(Cond have, Cond want, bool *out) {
  if (have == want) { *out = true; return true; }
  if (have == ssa_negate(want)) { *out = false; return true; }
  switch (have) {
  case CC_E:
    if (want == CC_BE || want == CC_AE || want == CC_LE || want == CC_GE) { *out = true; return true; }
    if (want == CC_B || want == CC_A || want == CC_L || want == CC_G) { *out = false; return true; }
    return false;
  case CC_B:
    if (want == CC_BE || want == CC_NE) { *out = true; return true; }
    if (want == CC_E || want == CC_A || want == CC_AE) { *out = false; return true; }
    return false;
  case CC_A:
    if (want == CC_AE || want == CC_NE) { *out = true; return true; }
    if (want == CC_E || want == CC_B || want == CC_BE) { *out = false; return true; }
    return false;
  case CC_L:
    if (want == CC_LE || want == CC_NE) { *out = true; return true; }
    if (want == CC_E || want == CC_G || want == CC_GE) { *out = false; return true; }
    return false;
  case CC_G:
    if (want == CC_GE || want == CC_NE) { *out = true; return true; }
    if (want == CC_E || want == CC_L || want == CC_LE) { *out = false; return true; }
    return false;
  default: return false;
  }
}
static bool ssa_same_pure_expr(Ssa *s, int32_t a, int32_t b) {
  a = ssa_resolve(s, a); b = ssa_resolve(s, b);
  if (a == b) return true;
  if (a < 0 || b < 0) return false;
  const SsaValue *va = &s->values[a], *vb = &s->values[b];
  if (va->op == SO_CONST && vb->op == SO_CONST && va->cls == vb->cls) return ssa_aux(s, va) == ssa_aux(s, vb);
  if (va->op == SO_SUB && vb->op == SO_SUB && va->cls == SC_INT && vb->cls == SC_INT)
    return ssa_resolve(s, va->a) == ssa_resolve(s, vb->a) && ssa_resolve(s, va->b) == ssa_resolve(s, vb->b);
  if (va->op == SO_ADD && vb->op == SO_ADD && va->cls == SC_INT && vb->cls == SC_INT) {
    int32_t a1 = ssa_resolve(s, va->a), a2 = ssa_resolve(s, va->b);
    int32_t b1 = ssa_resolve(s, vb->a), b2 = ssa_resolve(s, vb->b);
    return (a1 == b1 && a2 == b2) || (a1 == b2 && a2 == b1);
  }
  return false;
}
/* Resolve a value used in `b` along incoming edge `pred_idx` (mapping any
   SO_PHI of `b` to its incoming operand). Rejects any value still defined in `b`
   (other than SO_CONST), preventing loop back-edges from equating next-iteration
   values with previous-iteration ones. */
static int32_t ssa_edge_value(Ssa *s, uint32_t b, uint32_t pred_idx, int32_t id) {
  id = ssa_resolve(s, id);
  if (id < 0) return -1;
  const SsaValue *v = &s->values[id];
  if (v->op == SO_CONST || v->block != b) return id;
  if (v->op == SO_PHI && pred_idx < ssa_val_count(s, v)) {
    id = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + pred_idx]);
    if (id < 0) return -1;
    if (s->values[id].op == SO_CONST || s->values[id].block != b) return id;
  }
  return -1;
}
static bool ssa_same_pure_expr_on_edge(Ssa *s, uint32_t b, uint32_t pred_idx, int32_t a, int32_t p) {
  a = ssa_resolve(s, a); p = ssa_resolve(s, p);
  if (a < 0 || p < 0) return false;
  int32_t ea = ssa_edge_value(s, b, pred_idx, a);
  if (ea >= 0) return ssa_same_pure_expr(s, ea, p);
  const SsaValue *va = &s->values[a], *vp = &s->values[p];
  if (va->op == SO_SUB && vp->op == SO_SUB && va->cls == SC_INT && vp->cls == SC_INT) {
    int32_t a1 = ssa_edge_value(s, b, pred_idx, va->a);
    int32_t a2 = ssa_edge_value(s, b, pred_idx, va->b);
    return a1 >= 0 && a2 >= 0 && a1 == ssa_resolve(s, vp->a) && a2 == ssa_resolve(s, vp->b);
  }
  if (va->op == SO_ADD && vp->op == SO_ADD && va->cls == SC_INT && vp->cls == SC_INT) {
    int32_t a1 = ssa_edge_value(s, b, pred_idx, va->a);
    int32_t a2 = ssa_edge_value(s, b, pred_idx, va->b);
    int32_t p1 = ssa_resolve(s, vp->a), p2 = ssa_resolve(s, vp->b);
    return a1 >= 0 && a2 >= 0 && ((a1 == p1 && a2 == p2) || (a1 == p2 && a2 == p1));
  }
  return false;
}
/* Thread incoming edges into a pure SB_IF(SO_CMP) join block when the edge's
   predecessor or its dominating facts/ranges already prove the branch outcome. */
static bool ssa_thread_edge_facts(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->debug_mode || !s->dom_valid || n < 3 || s->block_count > 2048) return false;
  bool changed = false;
  bool range_ctx = false;
  SsaMark ef_mark = ssa_mark(s);
  for (uint32_t i = 0; i < n && !s->failed && !changed; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    if (!block->reachable || block->kind != SB_IF || block->preds.count < 2 || block->control < 0) continue;
    uint32_t yes = block->succ[0], no = block->succ[1];
    if (yes == no || yes == b || no == b || yes >= s->block_count || no >= s->block_count) continue;
    int32_t cmp_id = ssa_resolve(s, block->control);
    if (cmp_id < 0) continue;
    SsaValue *cmp = &s->values[cmp_id];
    if (cmp->dead || cmp->op != SO_CMP || cmp->cls != SC_INT || cmp->a < 0 || cmp->b < 0) continue;
    bool pure_ok = true;
    uint32_t non_phis = 0;
    SSA_FOR_VAL(s, block, vid) {
      const SsaValue *v = &s->values[vid];
      if (v->dead || v->op == SO_PHI) continue;
      if (!ssa_pure(s, v) || ++non_phis > 4) { pure_ok = false; break; }
    }
    if (!pure_ok) continue;
    bool b_changed = false;
    bool can_yes = false, can_no = false, checked_yes = false, checked_no = false;
    for (uint32_t j = block->preds.count; j-- > 0 && !s->failed;) {
      block = &s->blocks[b];
      if (block->preds.count < 2) break;
      uint32_t from = block->preds.items[j];
      if (from == b || from >= s->block_count || !s->blocks[from].reachable) continue;
      SsaBlock *pred = &s->blocks[from];
      unsigned edge = 0;
      if (pred->kind == SB_PLAIN) {
        if (pred->succ[0] != b) continue;
        edge = 0;
      } else if (pred->kind == SB_IF) {
        if (pred->succ[0] == pred->succ[1]) continue;
        if (pred->succ[0] == b) edge = 0;
        else if (pred->succ[1] == b) edge = 1;
        else continue;
      } else continue;
      cmp = &s->values[cmp_id];
      int32_t raw_a = ssa_resolve(s, cmp->a), raw_b = ssa_resolve(s, cmp->b);
      if (raw_a < 0 || raw_b < 0) continue;
      int32_t ca = ssa_edge_value(s, b, j, raw_a), cb = ssa_edge_value(s, b, j, raw_b);
      Cond want = (Cond)cmp->cond;
      int outcome = -1;
      /* 1. Direct implication from predecessor's own SB_IF comparison. */
      if (pred->kind == SB_IF && pred->control >= 0) {
        int32_t pc_id = ssa_resolve(s, pred->control);
        if (pc_id >= 0 && !s->values[pc_id].dead && s->values[pc_id].op == SO_CMP &&
            s->values[pc_id].cls == SC_INT && s->values[pc_id].a >= 0 && s->values[pc_id].b >= 0) {
          Cond pcond = edge == 0 ? (Cond)s->values[pc_id].cond : ssa_negate((Cond)s->values[pc_id].cond);
          int32_t pa = s->values[pc_id].a, pb = s->values[pc_id].b;
          bool res = false;
          if (ssa_same_pure_expr_on_edge(s, b, j, raw_a, pa) && ssa_same_pure_expr_on_edge(s, b, j, raw_b, pb) &&
              ssa_cond_implies(pcond, want, &res))
            outcome = res ? 1 : 0;
          else if (ssa_same_pure_expr_on_edge(s, b, j, raw_a, pb) && ssa_same_pure_expr_on_edge(s, b, j, raw_b, pa) &&
                   ssa_cond_implies(ssa_swap(pcond), want, &res))
            outcome = res ? 1 : 0;
        }
      }
      /* 2. Dominating established fact or range at `from` (only while dom_valid is fresh). */
      if (outcome < 0 && !b_changed && ca >= 0 && cb >= 0) {
        if (!range_ctx) {
          ssa_range_ctx_begin(s, order, n);
          range_ctx = true;
        }
        if (ssa_established(s, from, UINT32_MAX, ca, cb, want)) outcome = 1;
        else if (ssa_established(s, from, UINT32_MAX, ca, cb, ssa_negate(want))) outcome = 0;
      }
      if (outcome < 0 && !b_changed && ca >= 0 && cb >= 0 &&
          (want == CC_E || want == CC_NE || want == CC_B || want == CC_BE || want == CC_A || want == CC_AE)) {
        uint64_t alo = 0, ahi = UINT64_MAX, blo = 0, bhi = UINT64_MAX;
        ssa_range(s, ca, from, &alo, &ahi, 0);
        ssa_range(s, cb, from, &blo, &bhi, 0);
        if (want == CC_E) {
          if (ahi < blo || bhi < alo) outcome = 0;
          else if (alo == ahi && blo == bhi && alo == blo) outcome = 1;
        } else if (want == CC_NE) {
          if (ahi < blo || bhi < alo) outcome = 1;
          else if (alo == ahi && blo == bhi && alo == blo) outcome = 0;
        } else if (want == CC_B) {
          if (ahi < blo) outcome = 1;
          else if (alo >= bhi) outcome = 0;
        } else if (want == CC_BE) {
          if (ahi <= blo) outcome = 1;
          else if (alo > bhi) outcome = 0;
        } else if (want == CC_A) {
          if (alo > bhi) outcome = 1;
          else if (ahi <= blo) outcome = 0;
        } else if (want == CC_AE) {
          if (alo >= bhi) outcome = 1;
          else if (ahi < blo) outcome = 0;
        }
      }
      if (outcome < 0) continue;
      uint32_t to = outcome ? yes : no;
      if (to == from) continue;
      if (pred->kind == SB_IF && pred->succ[1 - edge] == to) continue;
      SsaBlock *tb = &s->blocks[to];
      if (tb->preds.count >= 255) continue;
      uint32_t b_slot = UINT32_MAX, b_hits = 0;
      bool from_dup = false;
      for (uint32_t p = 0; p < tb->preds.count; ++p) {
        if (tb->preds.items[p] == b) { b_slot = p; ++b_hits; }
        if (tb->preds.items[p] == from) from_dup = true;
      }
      if (b_hits != 1 || from_dup) continue;
      bool phi_ok = true;
      SSA_FOR_VAL(s, tb, tpid) {
        SsaValue *tp = &s->values[tpid];
        if (tp->op != SO_PHI) break;
        if (tp->dead || b_slot >= ssa_val_count(s, tp)) continue;
        int32_t tv = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, tp) + b_slot]);
        if (tv >= 0 && s->values[tv].block == b &&
            (s->values[tv].op != SO_PHI || j >= ssa_val_count(s, &s->values[tv])))
          phi_ok = false;
        if (!phi_ok) break;
      }
      bool bypass;
      if (outcome) { if (!checked_yes) { can_yes = ssa_can_bypass_block(s, b, yes); checked_yes = true; } bypass = can_yes; }
      else { if (!checked_no) { can_no = ssa_can_bypass_block(s, b, no); checked_no = true; } bypass = can_no; }
      if (!phi_ok || !bypass) continue;
      SSA_FOR_VAL(s, &s->blocks[to], tpid) {
        SsaValue *tp = &s->values[tpid];
        if (tp->op != SO_PHI) break;
        if (tp->dead) continue;
        int32_t tv = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, tp) + b_slot]);
        int32_t mapped = (tv >= 0 && s->values[tv].op == SO_PHI && s->values[tv].block == b)
                             ? (int32_t)s->lists[ssa_val_list(s, &s->values[tv]) + j]
                             : tv;
        int32_t items[256];
        for (uint32_t p = 0; p < ssa_val_count(s, tp); ++p) items[p] = (int32_t)s->lists[ssa_val_list(s, tp) + p];
        items[ssa_val_count(s, tp)] = mapped;
        uint32_t list = ssa_list(s, items, ssa_val_count(s, tp) + 1);
        if (s->failed) { if (range_ctx) { ssa_range_ctx_end(s); ssa_rewind(s, ef_mark); } return true; }
        tp = &s->values[tpid];
        ssa_set_list(s, tp, list, ssa_val_count(s, tp) + 1);
      }
      ssa_push(s, &s->blocks[to].preds, from);
      if (s->failed) { if (range_ctx) { ssa_range_ctx_end(s); ssa_rewind(s, ef_mark); } return true; }
      s->blocks[from].succ[edge] = to;
      ssa_drop_pred_edge(s, b, j);
      b_changed = true;
      changed = true;
    }
    if (b_changed && s->blocks[b].preds.count == 1) ssa_collapse_single_phis(s, b);
  }
  if (range_ctx) {
    ssa_range_ctx_end(s);
    ssa_rewind(s, ef_mark);
  }
  if (changed) {
    s->dom_valid = false;
    ssa_resolve_all(s);
  }
  return changed;
}
static void ssa_prepare_built(SsaPrepared *p, BackendContext *ctx, const DynSource *source,
                              struct timespec *phase, SsaMark base, bool defer_literals, bool lightweight) {
  Ssa *s = &p->s;
  uint32_t *order = NULL, n = 0;
  /* Construction state, in the scratch arena; a prepared function may wait a
     while for emission. */
  ssa_rewind(s, base);
  s->defs = NULL; s->pending = NULL; s->captures = NULL; s->debug_var_slots = NULL;
  s->def_capacity = s->def_count = s->pending_count = s->pending_capacity = 0;
  s->capture_count = s->capture_capacity = s->debug_var_cap = 0;
  if (s->unsupported && ctx->optimization_remarks && !(ctx->rv32 || ctx->t32))
    fprintf(stderr, "remark: %s: tree emitter (SSA stopped at ssa.inc:%u)\n", s->f->name, s->reason);
  if (s->unsupported || s->failed) goto done;
  if ((ctx->rv32 || ctx->t32) && !ssa32_boundary(s, false)) goto done;
  ssa_resolve_all(s);
  /* Up to six rounds of five passes. A pass that reported no change and saw
     no change from the others since would report none again, so the rounds
     stop once five passes in a row are quiet, and the last round runs only
     the passes before the final change. */
  enum { SSA_PASSES = 5, SSA_ROUNDS = 6 };
  /* Debug builds keep the program as written: no optimizing passes, zero phis,
     and block-local register allocation over the same SSA emitter. */
  if (ctx->debug_mode) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_check_invariants(s, order, n, "debug");
    p->optimize_ms += backend_timing(&source->context, phase);
    if (ctx->rv32 || ctx->t32) {
      p->ready = true;
      goto done;
    }
    p->alloc.order = order; p->alloc.n = n;
    ssa_rewind(s, base);
    if (!ssa_debug_allocate(&p->alloc) || s->failed) goto done;
    p->allocate_ms += backend_timing(&source->context, phase);
    p->ready = true;
    goto done;
  }
  bool opt_o1 = lightweight || (source->context.optimization && source->context.optimization->level == 1);
  /* Jump tables on a phi with constant arms thread before the rounds, so
     CSE and the prover see the arms with the paths that reach them. */
  bool switches = false;
  for (uint32_t i = 0; !opt_o1 && i < s->block_count && !switches; ++i) switches = s->blocks[i].kind == SB_SWITCH;
  if (switches && ssa_pass_on("thread_switches")) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    bool threaded = false;
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      if (s->blocks[order[i]].kind == SB_SWITCH && ssa_thread_switch(s, order[i])) threaded = true;
    }
    if (threaded) ssa_resolve_all(s);
  }
  if (!opt_o1 && s->block_count > 1 && ssa_pass_on("sccp")) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    if (ssa_sccp(s, order, n)) {
      ssa_resolve_all(s);
      if (s->cfg_dirty) {
        order = ssa_order(s, &n);
        if (!order || s->failed) goto done;
      }
    }
  }
  unsigned rounds = opt_o1 ? 1 : SSA_ROUNDS;
  uint8_t needed = (s->region_count ? 1u : 0u) | 0x1eu;
  if (!order) s->cfg_dirty = true;
  for (unsigned step = 0; step < SSA_PASSES * rounds && needed && !s->failed; ++step) {
    unsigned pass = step % SSA_PASSES;
    if (!(needed & (1u << pass))) continue;
    needed &= (uint8_t)~(1u << pass);
    ssa_rewind(s, base);
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order) goto done;
      ssa_dominators(s, order, n);
    } else if (!s->dom_valid) {
      ssa_dominators(s, order, n);
    }
    bool changed = false;
    switch (pass) {
    case 0: changed = ssa_pass_on("forward") && ssa_forward(s, order, n); break;
    case 1: changed = ssa_pass_on("fold") && ssa_fold(s, order, n); break;
    case 2: changed = ssa_pass_on("cse") && ssa_cse(s, order, n); break;
    case 3: changed = ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n); break;
    default: changed = ssa_pass_on("prove") && ssa_prove(s, order, n); break;
    }
    /* A pass that changed nothing left every operand resolved. */
    if (changed) {
      if (pass != 4) ssa_resolve_all(s);
      uint8_t fwd_bit = s->region_count ? 1u : 0u;
      if (pass <= 1) needed = fwd_bit | 0x1eu;
      else if (pass == 2) needed |= (1u << 1) | (1u << 3) | (1u << 4);
      else if (pass == 3) needed |= fwd_bit | (1u << 1) | (1u << 2) | (1u << 4);
      else needed |= (1u << 1) | (1u << 2);
    }
  }
  if (s->cfg_dirty) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
  }
  ssa_check_invariants(s, order, n, "post-rounds");
  bool sroa_ran = false;
  if (!opt_o1 && s->region_count && n > 1 && ssa_pass_on("sroa") && ssa_sroa(s, order, n)) {
    ssa_resolve_all(s);
    sroa_ran = true;
  }
  if (!opt_o1 && ssa_pass_on("small_copies") && ssa_small_copies(s, order, n)) {
    /* The bytes a literal holds fold, and loads after the stores reuse. */
    if (s->region_count && n > 1 && ssa_pass_on("sroa") && ssa_sroa(s, order, n)) {
      ssa_resolve_all(s);
      sroa_ran = true;
    }
    if (!s->dom_valid) ssa_dominators(s, order, n);
    if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
      ssa_dominators(s, order, n);
    }
  }
  if (sroa_ran && !s->failed) {
    if (!s->dom_valid) ssa_dominators(s, order, n);
    if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    if (ssa_pass_on("cse") && ssa_cse(s, order, n)) ssa_resolve_all(s);
    if (ssa_pass_on("prove") && ssa_prove(s, order, n)) {
      ssa_resolve_all(s);
      if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    }
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
      ssa_dominators(s, order, n);
    }
  }
  if (!opt_o1 && n > 1 && ssa_pass_on("accumulate") && ssa_accumulate(s, order, n)) {
    ssa_resolve_all(s);
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
    if (ssa_pass_on("self_inline") && ssa_self_inline(s, order, n)) {
      ssa_resolve_all(s);
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
      ssa_dominators(s, order, n);
    }
  }
  for (unsigned i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) s->values[id].block = order[i];
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("jam") && ssa_jam(s, order, n)) ssa_resolve_all(s);
  ssa_divisions(s, order, n);
  ssa_resolve_all(s);
  if (n > 1) ssa_mark_cold(s, order, n);
  if (!opt_o1 && s->has_loops && ssa_pass_on("hoist") && ssa_hoist(s, order, n)) {
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
    }
    /* Hoisted copies of one computation meet in the same preheader. */
    if (!s->dom_valid) ssa_dominators(s, order, n);
    if (ssa_cse(s, order, n)) ssa_resolve_all(s);
  }
  if (!opt_o1 && s->has_loops && ssa_zero_loops(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("unswitch") && ssa_unswitch(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    /* The copy's untaken side is unreachable now; a phi that lost its
       other edges is the value on the one left. */
    for (unsigned i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->preds.count != 1) continue;
      SSA_FOR_VAL(s, block, id) {
        if (s->values[id].op != SO_PHI) break;
        ssa_replace(s, (uint32_t)id, (int32_t)s->lists[ssa_val_list(s, &s->values[id])]);
      }
    }
    ssa_resolve_all(s);
    ssa_dominators(s, order, n);
    for (unsigned i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, id) s->values[id].block = order[i];
    }
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("strength") && ssa_strength(s, order, n)) ssa_resolve_all(s);
  if (!opt_o1 && n > 1 && ssa_pass_on("thread_conditions")) {
    bool threaded = false;
    for (unsigned tr = 0; tr < 4 && !s->failed; ++tr) {
      if (!ssa_thread_conditions(s, order, n)) break;
      threaded = true;
      ssa_resolve_all(s);
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
    }
    if (threaded || !s->dom_valid) ssa_dominators(s, order, n);
    bool ef_proved = false;
    for (unsigned round = 0; round < 2 && !s->failed; ++round) {
      bool ef_changed = false;
      for (unsigned ef = 0; ef < 16 && !s->failed; ++ef) {
        if (!ssa_thread_edge_facts(s, order, n)) break;
        ef_changed = true;
        threaded = true;
        order = ssa_order(s, &n);
        if (!order || s->failed) goto done;
        ssa_dominators(s, order, n);
      }
      if (!ef_changed) break;
      if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
      if (ssa_pass_on("prove") && ssa_prove(s, order, n)) {
        ssa_resolve_all(s);
        if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
        if (s->cfg_dirty) {
          order = ssa_order(s, &n);
          if (!order || s->failed) goto done;
          ssa_dominators(s, order, n);
        }
      }
      ef_proved = true;
    }
    if (threaded) {
      if (!s->dom_valid) ssa_dominators(s, order, n);
      bool post_cse = ssa_cse(s, order, n);
      if (post_cse) ssa_resolve_all(s);
      bool post_fold = ssa_pass_on("fold") && ssa_fold(s, order, n);
      if (post_fold) ssa_resolve_all(s);
      if ((!ef_proved || post_cse || post_fold) && ssa_pass_on("prove") && ssa_prove(s, order, n)) {
        ssa_resolve_all(s);
        if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
        if (s->cfg_dirty) {
          order = ssa_order(s, &n);
          if (!order || s->failed) goto done;
          ssa_dominators(s, order, n);
        }
      }
    /* Threading disconnects inlined cold error returns from loop latches,
       exposing TBAA-invariant loads and checks that couldn't hoist earlier.
       Run up to 3 hoist rounds so chained loads (e.g. p.tree -> p.tree.failed)
       all hoist out of nested loops and simplify via prove. */
    if (s->has_loops) ssa_mark_cold(s, order, n);
    if (ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n)) ssa_resolve_all(s);
    for (unsigned hr = 0; hr < 5 && s->has_loops && !s->failed && ssa_pass_on("hoist"); ++hr) {
      if (!ssa_hoist(s, order, n)) break;
      ssa_resolve_all(s);
      if (s->cfg_dirty) {
        order = ssa_order(s, &n);
        if (!order || s->failed) goto done;
      }
      if (!s->dom_valid) ssa_dominators(s, order, n);
      if (ssa_cse(s, order, n)) ssa_resolve_all(s);
      if (ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n)) ssa_resolve_all(s);
      if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
      if (ssa_pass_on("prove") && ssa_prove(s, order, n)) {
        ssa_resolve_all(s);
        if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
        if (s->cfg_dirty) {
          order = ssa_order(s, &n);
          if (!order || s->failed) goto done;
          ssa_dominators(s, order, n);
        }
      }
      if (s->has_loops) ssa_mark_cold(s, order, n);
    }
    if (ssa_pass_on("forward") && ssa_forward(s, order, n)) ssa_resolve_all(s);
    if (ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n)) ssa_resolve_all(s);
    }
  }
  bool post_cfg_changed = false;
  if (!opt_o1 && n > 1 && ssa_split_bool_branches(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
    post_cfg_changed = true;
  }
  if (!opt_o1 && n > 2 && ssa_bitmask_chain(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
    post_cfg_changed = true;
  }
  if (!opt_o1 && n > 1 && ssa_pass_on("selects") && ssa_selects(s, order, n)) {
    ssa_resolve_all(s);
    if (ssa_pass_on("merge_plain") && ssa_merge_plain(s, order, n)) {
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
      bool collapsed = false;
      for (uint32_t i = 0; i < n; ++i) {
        SsaBlock *block = &s->blocks[order[i]];
        if (block->preds.count != 1) continue;
        SSA_FOR_VAL(s, block, id) {
          if (s->values[id].op != SO_PHI || ssa_val_count(s, &s->values[id]) != 1) continue;
          ssa_replace(s, (uint32_t)id, (int32_t)s->lists[ssa_val_list(s, &s->values[id])]);
          collapsed = true;
        }
      }
      if (collapsed) ssa_resolve_all(s);
      ssa_dominators(s, order, n);
      post_cfg_changed = true;
    }
  }
  if (!opt_o1 && post_cfg_changed && ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n))
    ssa_resolve_all(s);
  if (!opt_o1 && ssa_coalesce_checks(s, order, n)) ssa_resolve_all(s);
  if (s->failed) goto done;
  if (n > 1) {
    for (uint32_t i = 0; i < n; ++i)
      if (s->blocks[order[i]].preds.count == 1) ssa_collapse_single_phis(s, order[i]);
    ssa_resolve_all(s);
    ssa_split_edges(s);
    if (s->cfg_dirty) {
      s->dom_valid = false;
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
    }
  }
  /* AArch64 addressing makes element addresses values of their own. */
  if (ssa_addressing(s, order, n)) ssa_addressing(s, order, n);
  ssa_dead_zeromem(s, order, n);
  if (!opt_o1 && ssa_pass_on("dse")) ssa_dse(s, order, n);
  if (s->cfg_dirty) {
    s->dom_valid = false;
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_resolve_all(s);
  }
  ssa_dce(s, order, n);
  ssa_check_invariants(s, order, n, "post-dce");
  if (!opt_o1 && ssa_pass_on("promote_simd") && ssa_promote_simd(s, order, n)) {
    if (s->has_loops && ssa_pass_on("hoist")) ssa_hoist(s, order, n);
    if (ssa_pass_on("cse")) ssa_cse(s, order, n);
    ssa_resolve_all(s);
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && ssa_pass_on("prove") && ssa_coalesce_bounds_checks(s, order, n)) {
    ssa_resolve_all(s);
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
  }
  /* After dce: dead frame stores no longer stand between load and use. */
  if (!ctx->rv32 && !ctx->t32 && ssa_pass_on("float_loads") && ssa_float_loads(s, order, n)) {
    ssa_resolve_all(s);
    ssa_dce(s, order, n);
  }
  if (ctx->rv32 || ctx->t32) {
    p->optimize_ms += backend_timing(&source->context, phase);
    p->ready = true;
    goto done;
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("version_alias") && ssa_version_alias_loops(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
    if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
      ssa_dominators(s, order, n);
    }
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("vloops") && ssa_vloops(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("unroll_scalar") && ssa_unroll_scalar(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    ssa_dominators(s, order, n);
    if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
    }
    for (uint32_t i = 0; i < n; ++i)
      if (s->blocks[order[i]].preds.count == 1) ssa_collapse_single_phis(s, order[i]);
    ssa_resolve_all(s);
    ssa_split_edges(s);
    if (s->cfg_dirty) {
      s->dom_valid = false;
      order = ssa_order(s, &n);
      if (!order || s->failed) goto done;
    }
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && ctx->vectorize && !ctx->rv64 && ssa_pass_on("pairs") && ssa_pairs(s, order, n)) {
    ssa_resolve_all(s);
    /* Two trees may load the same pair. */
    if (ssa_reuse_loads(s, order, n)) ssa_resolve_all(s);
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && ssa_pass_on("combine_loads") && ssa_combine_byte_cmps(s, order, n)) {
    ssa_resolve_all(s);
    order = ssa_order(s, &n);
    if (!order || s->failed) goto done;
    for (uint32_t i = 0; i < n; ++i)
      if (s->blocks[order[i]].preds.count == 1) ssa_collapse_single_phis(s, order[i]);
    ssa_resolve_all(s);
    if (n > 1 && ssa_pass_on("selects") && ssa_selects(s, order, n)) {
      ssa_resolve_all(s);
      if (ssa_pass_on("merge_plain") && ssa_merge_plain(s, order, n)) {
        order = ssa_order(s, &n);
        if (!order || s->failed) goto done;
        for (uint32_t i = 0; i < n; ++i)
          if (s->blocks[order[i]].preds.count == 1) ssa_collapse_single_phis(s, order[i]);
        ssa_resolve_all(s);
      }
      if (ssa_pass_on("fold") && ssa_fold(s, order, n)) {
        ssa_resolve_all(s);
        if (s->cfg_dirty) {
          order = ssa_order(s, &n);
          if (!order || s->failed) goto done;
        }
      }
      ssa_split_edges(s);
      if (s->cfg_dirty) {
        s->dom_valid = false;
        order = ssa_order(s, &n);
        if (!order || s->failed) goto done;
      }
    }
    ssa_dce(s, order, n);
  }
  bool combined = false;
  if (!opt_o1 && ssa_pass_on("combine_loads")) combined |= ssa_combine_loads(s, order, n);
  if (!opt_o1 && ssa_pass_on("combine_stores")) combined |= ssa_combine_stores(s, order, n);
  if (combined) ssa_fold_combined_addresses(s, order, n);
  if (!opt_o1 && n > 1 && ssa_pass_on("hoist_loads")) ssa_sink_cold(s, order, n);
  if (!opt_o1 && !ctx->rv64 && !ctx->rv32 && !ctx->t32) {
    if (ssa_pass_on("narrow32")) ssa_narrow32(s, order, n);
    if (ssa_pass_on("rotate64")) ssa_rotate64(s, order, n);
    if (ssa_pass_on("late_lea")) ssa_late_lea(s, order, n);
  }
  ssa_drop_extensions(s, order, n);
  if (!opt_o1 && !ctx->debug_mode && !ctx->dwarf && !ctx->rv32 && !ctx->t32 && s->region_count && ssa_pass_on("compact_frame"))
    ssa_compact_frame(s, order, n);
  if (!opt_o1 && ctx->fp_contract && ssa_contract_fma(s, order, n)) ssa_dce(s, order, n);
  ssa_fuse(s, order, n);
  ssa_check_invariants(s, order, n, "pre-regalloc");
  if (s->has_loops) ssa_loop_depths(s, order, n);
  else for (uint32_t i = 0; i < n; ++i) s->blocks[order[i]].loop_depth = 0;
  /* Split edges have no dominators yet; profile coldness follows them. */
  for (uint32_t i = 0; i < n; ++i)
    if (s->blocks[order[i]].profile_cold) {
      ssa_dominators(s, order, n);
      break;
    }
  if (n > 1) ssa_mark_cold(s, order, n);
  s->use_rsp = ssa_can_use_rsp(s, order, n);
  p->optimize_ms += backend_timing(&source->context, phase);
  p->alloc.order = order; p->alloc.n = n;
  ssa_rewind(s, base);
  if (!ssa_intervals(&p->alloc) || s->failed) goto done;
  ssa_hints(&p->alloc);
  if (!ssa_allocate(&p->alloc) || s->failed) goto done;
  if (!opt_o1) {
    ssa_cache_loops(&p->alloc);
    if (s->failed) goto done;
    ssa_local_splits(&p->alloc);
    if (s->failed) goto done;
  }
  p->allocate_ms += backend_timing(&source->context, phase);
  p->ready = true;
done:
  ssa_rewind(s, base);
  /* A worker's pool stays with the worker; the emitting thread frees the
     rest of the function to the heap. */
  if (defer_literals) s->pool = NULL;
  p->order = order; p->n = n;
}
/* Build and optimize a single function for the WebAssembly SSA emitter.
   Runs the target-neutral SSA optimization pipeline (SCCP, GVN/CSE, prove,
   SROA, LICM, unswitching, strength reduction, jump threading, branchless
   selects, DSE, SIMD promotion, scalar loop unrolling, narrow32/rotate64,
   frame compaction) without native register allocation or x86/AArch64 passes. */
bool ssa_prepare_wasm(Ssa *s, const DynSource *source, uint32_t **order_out, uint32_t *n_out) {
  *order_out = NULL; *n_out = 0;
  BackendContext *ctx = s->ctx;
  SsaMark base = ssa_mark(s);
  ssa_build(s);
  ssa_rewind(s, base);
  s->defs = NULL; s->pending = NULL; s->captures = NULL; s->debug_var_slots = NULL;
  s->def_capacity = s->def_count = s->pending_count = s->pending_capacity = 0;
  s->capture_count = s->capture_capacity = s->debug_var_cap = 0;
  if (s->unsupported || s->failed) return false;
  uint32_t *order = NULL, n = 0;
  ssa_resolve_all(s);
  if (ctx->debug_mode) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dominators(s, order, n);
    ssa_check_invariants(s, order, n, "wasm-debug");
    *order_out = order; *n_out = n;
    return true;
  }
  enum { SSA_PASSES = 5, SSA_ROUNDS = 6 };
  bool opt_o1 = source->context.optimization && source->context.optimization->level == 1;
  bool switches = false;
  for (uint32_t i = 0; !opt_o1 && i < s->block_count && !switches; ++i)
    switches = s->blocks[i].kind == SB_SWITCH;
  if (switches && ssa_pass_on("thread_switches")) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    bool threaded = false;
    for (uint32_t i = 0; i < n && !s->failed; ++i)
      if (s->blocks[order[i]].kind == SB_SWITCH && ssa_thread_switch(s, order[i])) threaded = true;
    if (threaded) ssa_resolve_all(s);
  }
  if (!opt_o1 && s->block_count > 1 && ssa_pass_on("sccp")) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    if (ssa_sccp(s, order, n)) {
      ssa_resolve_all(s);
      if (s->cfg_dirty) {
        order = ssa_order(s, &n);
        if (!order || s->failed) return false;
      }
    }
  }
  unsigned rounds = opt_o1 ? 1 : SSA_ROUNDS;
  uint8_t needed = (s->region_count ? 1u : 0u) | 0x1eu;
  if (!order) s->cfg_dirty = true;
  for (unsigned step = 0; step < SSA_PASSES * rounds && needed && !s->failed; ++step) {
    unsigned pass = step % SSA_PASSES;
    if (!(needed & (1u << pass))) continue;
    needed &= (uint8_t)~(1u << pass);
    ssa_rewind(s, base);
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order) return false;
      ssa_dominators(s, order, n);
    } else if (!s->dom_valid) {
      ssa_dominators(s, order, n);
    }
    bool changed = false;
    switch (pass) {
    case 0: changed = ssa_pass_on("forward") && ssa_forward(s, order, n); break;
    case 1: changed = ssa_pass_on("fold") && ssa_fold(s, order, n); break;
    case 2: changed = ssa_pass_on("cse") && ssa_cse(s, order, n); break;
    case 3: changed = ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n); break;
    default: changed = ssa_pass_on("prove") && ssa_prove(s, order, n); break;
    }
    if (changed) {
      if (pass != 4) ssa_resolve_all(s);
      uint8_t fwd_bit = s->region_count ? 1u : 0u;
      if (pass <= 1) needed = fwd_bit | 0x1eu;
      else if (pass == 2) needed |= (1u << 1) | (1u << 3) | (1u << 4);
      else if (pass == 3) needed |= fwd_bit | (1u << 1) | (1u << 2) | (1u << 4);
      else needed |= (1u << 1) | (1u << 2);
    }
  }
  if (s->cfg_dirty) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dominators(s, order, n);
  }
  ssa_check_invariants(s, order, n, "wasm-post-rounds");
  bool sroa_ran = false;
  if (!opt_o1 && s->region_count && n > 1 && ssa_pass_on("sroa") && ssa_sroa(s, order, n)) {
    ssa_resolve_all(s);
    sroa_ran = true;
  }
  if (!opt_o1 && ssa_pass_on("small_copies") && ssa_small_copies(s, order, n)) {
    if (s->region_count && n > 1 && ssa_pass_on("sroa") && ssa_sroa(s, order, n)) {
      ssa_resolve_all(s);
      sroa_ran = true;
    }
    ssa_dominators(s, order, n);
    if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order || s->failed) return false;
      ssa_dominators(s, order, n);
    }
  }
  if (sroa_ran && !s->failed) {
    ssa_dominators(s, order, n);
    if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    if (ssa_pass_on("cse") && ssa_cse(s, order, n)) ssa_resolve_all(s);
    if (ssa_pass_on("prove") && ssa_prove(s, order, n)) {
      ssa_resolve_all(s);
      if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    }
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order || s->failed) return false;
      ssa_dominators(s, order, n);
    }
  }
  if (!opt_o1 && n > 1 && ssa_pass_on("accumulate") && ssa_accumulate(s, order, n)) {
    ssa_resolve_all(s);
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dominators(s, order, n);
    if (ssa_pass_on("self_inline") && ssa_self_inline(s, order, n)) {
      ssa_resolve_all(s);
      order = ssa_order(s, &n);
      if (!order || s->failed) return false;
      ssa_dominators(s, order, n);
    }
  }
  for (unsigned i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) s->values[id].block = order[i];
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("jam") && ssa_jam(s, order, n)) ssa_resolve_all(s);
  ssa_divisions(s, order, n);
  ssa_resolve_all(s);
  if (n > 1) ssa_mark_cold(s, order, n);
  if (!opt_o1 && s->has_loops && ssa_pass_on("hoist") && ssa_hoist(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dominators(s, order, n);
    ssa_cse(s, order, n);
    ssa_resolve_all(s);
  }
  if (!opt_o1 && s->has_loops && ssa_zero_loops(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dominators(s, order, n);
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("unswitch") && ssa_unswitch(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    for (unsigned i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->preds.count != 1) continue;
      SSA_FOR_VAL(s, block, id) {
        if (s->values[id].op != SO_PHI) break;
        ssa_replace(s, (uint32_t)id, (int32_t)s->lists[ssa_val_list(s, &s->values[id])]);
      }
    }
    ssa_resolve_all(s);
    ssa_dominators(s, order, n);
    for (unsigned i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, id) s->values[id].block = order[i];
    }
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("strength") && ssa_strength(s, order, n)) ssa_resolve_all(s);
  if (!opt_o1 && n > 1 && ssa_pass_on("thread_conditions")) {
    bool threaded = false;
    for (unsigned tr = 0; tr < 4 && !s->failed; ++tr) {
      if (!ssa_thread_conditions(s, order, n)) break;
      threaded = true;
      ssa_resolve_all(s);
      order = ssa_order(s, &n);
      if (!order || s->failed) return false;
    }
    if (threaded || !s->dom_valid) ssa_dominators(s, order, n);
    bool ef_proved = false;
    for (unsigned round = 0; round < 2 && !s->failed; ++round) {
      bool ef_changed = false;
      for (unsigned ef = 0; ef < 16 && !s->failed; ++ef) {
        if (!ssa_thread_edge_facts(s, order, n)) break;
        ef_changed = true;
        threaded = true;
        order = ssa_order(s, &n);
        if (!order || s->failed) return false;
        ssa_dominators(s, order, n);
      }
      if (!ef_changed) break;
      if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
      if (ssa_pass_on("prove") && ssa_prove(s, order, n)) {
        ssa_resolve_all(s);
        if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
        if (s->cfg_dirty) {
          order = ssa_order(s, &n);
          if (!order || s->failed) return false;
          ssa_dominators(s, order, n);
        }
      }
      ef_proved = true;
    }
    if (threaded) {
      if (!s->dom_valid) ssa_dominators(s, order, n);
      bool post_cse = ssa_cse(s, order, n);
      if (post_cse) ssa_resolve_all(s);
      bool post_fold = ssa_pass_on("fold") && ssa_fold(s, order, n);
      if (post_fold) ssa_resolve_all(s);
      if ((!ef_proved || post_cse || post_fold) && ssa_pass_on("prove") && ssa_prove(s, order, n)) {
        ssa_resolve_all(s);
        if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
        if (s->cfg_dirty) {
          order = ssa_order(s, &n);
          if (!order || s->failed) return false;
          ssa_dominators(s, order, n);
        }
      }
      if (s->has_loops) ssa_mark_cold(s, order, n);
      if (ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n)) ssa_resolve_all(s);
      for (unsigned hr = 0; hr < 5 && s->has_loops && !s->failed && ssa_pass_on("hoist"); ++hr) {
        if (!ssa_hoist(s, order, n)) break;
        ssa_resolve_all(s);
        order = ssa_order(s, &n);
        if (!order || s->failed) return false;
        ssa_dominators(s, order, n);
        ssa_cse(s, order, n);
        ssa_resolve_all(s);
        if (ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n)) ssa_resolve_all(s);
        if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
        if (ssa_pass_on("prove") && ssa_prove(s, order, n)) {
          ssa_resolve_all(s);
          if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
          if (s->cfg_dirty) {
            order = ssa_order(s, &n);
            if (!order || s->failed) return false;
            ssa_dominators(s, order, n);
          }
        }
        if (s->has_loops) ssa_mark_cold(s, order, n);
      }
      if (ssa_pass_on("forward") && ssa_forward(s, order, n)) ssa_resolve_all(s);
      if (ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n)) ssa_resolve_all(s);
    }
  }
  bool post_cfg_changed = false;
  if (!opt_o1 && n > 1 && ssa_split_bool_branches(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dominators(s, order, n);
    post_cfg_changed = true;
  }
  if (!opt_o1 && n > 2 && ssa_bitmask_chain(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dominators(s, order, n);
    post_cfg_changed = true;
  }
  if (!opt_o1 && n > 1 && ssa_pass_on("selects") && ssa_selects(s, order, n)) {
    ssa_resolve_all(s);
    if (ssa_pass_on("merge_plain") && ssa_merge_plain(s, order, n)) {
      order = ssa_order(s, &n);
      if (!order || s->failed) return false;
      bool collapsed = false;
      for (uint32_t i = 0; i < n; ++i) {
        SsaBlock *block = &s->blocks[order[i]];
        if (block->preds.count != 1) continue;
        SSA_FOR_VAL(s, block, id) {
          if (s->values[id].op != SO_PHI || ssa_val_count(s, &s->values[id]) != 1) continue;
          ssa_replace(s, (uint32_t)id, (int32_t)s->lists[ssa_val_list(s, &s->values[id])]);
          collapsed = true;
        }
      }
      if (collapsed) ssa_resolve_all(s);
      ssa_dominators(s, order, n);
      post_cfg_changed = true;
    }
  }
  if (!opt_o1 && post_cfg_changed && ssa_pass_on("reuse_loads") && ssa_reuse_loads(s, order, n))
    ssa_resolve_all(s);
  if (!opt_o1 && ssa_coalesce_checks(s, order, n)) ssa_resolve_all(s);
  if (s->failed) return false;
  if (n > 1) {
    for (uint32_t i = 0; i < n; ++i)
      if (s->blocks[order[i]].preds.count == 1) ssa_collapse_single_phis(s, order[i]);
    ssa_resolve_all(s);
    ssa_split_edges(s);
    if (s->cfg_dirty) {
      s->dom_valid = false;
      order = ssa_order(s, &n);
      if (!order || s->failed) return false;
    }
  }
  ssa_addressing(s, order, n);
  ssa_dead_zeromem(s, order, n);
  if (!opt_o1 && ssa_pass_on("dse")) ssa_dse(s, order, n);
  if (s->cfg_dirty) {
    s->dom_valid = false;
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_resolve_all(s);
  }
  ssa_dce(s, order, n);
  ssa_check_invariants(s, order, n, "wasm-post-dce");
  if (!opt_o1 && ssa_pass_on("promote_simd") && ssa_promote_simd(s, order, n)) {
    if (s->has_loops && ssa_pass_on("hoist")) ssa_hoist(s, order, n);
    if (ssa_pass_on("cse")) ssa_cse(s, order, n);
    ssa_resolve_all(s);
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && ssa_pass_on("prove") && ssa_coalesce_bounds_checks(s, order, n)) {
    ssa_resolve_all(s);
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
  }
  if (ssa_pass_on("float_loads") && ssa_float_loads(s, order, n)) {
    ssa_resolve_all(s);
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("version_alias") && ssa_version_alias_loops(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dominators(s, order, n);
    if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order || s->failed) return false;
      ssa_dominators(s, order, n);
    }
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("vloops") && ssa_vloops(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && s->has_loops && ssa_pass_on("unroll_scalar") && ssa_unroll_scalar(s, order, n)) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    ssa_dominators(s, order, n);
    if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    if (s->cfg_dirty) {
      order = ssa_order(s, &n);
      if (!order || s->failed) return false;
    }
    for (uint32_t i = 0; i < n; ++i)
      if (s->blocks[order[i]].preds.count == 1) ssa_collapse_single_phis(s, order[i]);
    ssa_resolve_all(s);
    ssa_split_edges(s);
    if (s->cfg_dirty) {
      s->dom_valid = false;
      order = ssa_order(s, &n);
      if (!order || s->failed) return false;
    }
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && ssa_pass_on("pairs") && ssa_pairs(s, order, n)) {
    ssa_resolve_all(s);
    ssa_dce(s, order, n);
  }
  if (!opt_o1 && ssa_pass_on("combine_loads") && ssa_combine_byte_cmps(s, order, n)) {
    ssa_resolve_all(s);
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
    for (uint32_t i = 0; i < n; ++i)
      if (s->blocks[order[i]].preds.count == 1) ssa_collapse_single_phis(s, order[i]);
    ssa_resolve_all(s);
    if (n > 1 && ssa_pass_on("selects") && ssa_selects(s, order, n)) {
      ssa_resolve_all(s);
      if (ssa_pass_on("merge_plain") && ssa_merge_plain(s, order, n)) {
        order = ssa_order(s, &n);
        if (!order || s->failed) return false;
        for (uint32_t i = 0; i < n; ++i)
          if (s->blocks[order[i]].preds.count == 1) ssa_collapse_single_phis(s, order[i]);
        ssa_resolve_all(s);
      }
      if (ssa_pass_on("fold") && ssa_fold(s, order, n)) {
        ssa_resolve_all(s);
        if (s->cfg_dirty) {
          order = ssa_order(s, &n);
          if (!order || s->failed) return false;
        }
      }
      ssa_split_edges(s);
      if (s->cfg_dirty) {
        s->dom_valid = false;
        order = ssa_order(s, &n);
        if (!order || s->failed) return false;
      }
    }
    ssa_dce(s, order, n);
  }
  bool combined = false;
  if (!opt_o1 && ssa_pass_on("combine_loads")) combined |= ssa_combine_loads(s, order, n);
  if (!opt_o1 && ssa_pass_on("combine_stores")) combined |= ssa_combine_stores(s, order, n);
  if (combined) ssa_fold_combined_addresses(s, order, n);
  if (!opt_o1) {
    if (!s->dom_valid) ssa_dominators(s, order, n);
    if (ssa_pass_on("narrow32")) {
      ssa_narrow32(s, order, n);
      if (ssa_pass_on("fold") && ssa_fold(s, order, n)) ssa_resolve_all(s);
    }
    if (ssa_pass_on("rotate64")) ssa_rotate64(s, order, n);
  }
  ssa_drop_extensions(s, order, n);
  if (!opt_o1 && s->region_count && ssa_pass_on("compact_frame"))
    ssa_compact_frame(s, order, n);
  ssa_dce(s, order, n);
  if (s->cfg_dirty) {
    order = ssa_order(s, &n);
    if (!order || s->failed) return false;
  }
  if (!s->dom_valid) ssa_dominators(s, order, n);
  ssa_check_invariants(s, order, n, "pre-wasm");
  ssa_rewind(s, base);
  if (s->failed) return false;
  *order_out = order; *n_out = n;
  return true;
}
static void ssa_prepare(SsaPrepared *p, BackendContext *ctx, const DynSource *source, const DynIrProgram *ir,
                        const DynIrFunction *f, bool defer_literals, SsaPool *pool) {
  p->s = (Ssa){.ctx = ctx, .ir = ir, .f = f, .current = UINT32_MAX, .defer_literals = defer_literals, .pool = pool};
  if (pool) {
    p->s.values = pool->values; p->s.val_links = pool->val_links; p->s.value_capacity = pool->value_cap; pool->values = NULL; pool->val_links = NULL; pool->value_cap = 0;
    p->s.extra = pool->extra; p->s.extra_capacity = pool->extra_cap; pool->extra = NULL; pool->extra_cap = 0;
    p->s.blocks = pool->blocks; p->s.block_capacity = pool->block_cap; pool->blocks = NULL; pool->block_cap = 0;
    p->s.lists = pool->lists; p->s.list_capacity = pool->list_cap; pool->lists = NULL; pool->list_cap = 0;
  }
  p->alloc = (SsaAlloc){.s = &p->s};
  p->order = NULL; p->n = 0; p->ready = false; p->used = false; p->emitted = NULL;
  p->build_ms = p->optimize_ms = p->allocate_ms = 0;
  struct timespec phase = dyn_timing_start(&source->context);
  SsaMark base = ssa_mark(&p->s);
  ssa_build(&p->s);
  p->build_ms += backend_timing(&source->context, &phase);
  ssa_prepare_built(p, ctx, source, &phase, base, defer_literals, false);
}
static void ssa_prepared_free(SsaPrepared *p) {
  ssa_free(&p->s);
  p->order = NULL; p->alloc.block_start = p->alloc.block_end = NULL; p->alloc.live = NULL; p->alloc.clobbers = NULL; p->alloc.saves = NULL; p->alloc.save_count = 0;
  p->alloc.caches = NULL; p->alloc.cache_member = NULL; p->alloc.cache_count = 0;
  p->alloc.splits = NULL; p->alloc.split_count = 0;
  p->s.literal_uses = NULL;
}
/* Interns deferred literals exactly as ssa_build would have, then gives
   their placeholder symbols the real section offsets. */
static bool ssa_finish_literals(Ssa *s) {
  if (!s->defer_literals) return true;
  BackendContext *ctx = s->ctx;
  for (uint32_t i = 0; i < s->literal_use_count; ++i) {
    const DynIrString *string = &s->ir->strings[s->literal_uses[i]];
    literal(ctx, (const char *)string->data, string->length);
    if (ctx->rodata.failed) return false;
  }
  for (uint32_t i = 0; i < s->value_count; ++i) {
    SsaValue *v = &s->values[i];
    if (v->op != SO_SYMBOL || ssa_aux(s, v) != SSA_PENDING_LITERAL) continue;
    const DynIrString *string = &s->ir->strings[v->c];
    size_t at = literal(ctx, (const char *)string->data, string->length);
    if (ctx->rodata.failed) return false;
    /* In a shard the piece is a symbol of its own: offsets do not fit c. */
    if (ctx->shard) { ssa_set_aux(s, v, SHARD_LITERAL_SYMBOL + ctx->shard->piece_count - 1); v->c = 0; continue; }
    ssa_set_aux(s, v, 1);
    v->c = (int32_t)at;
  }
  return true;
}
/* x86-64: the boundary each loop header starts on. A header is a block a
   later block in the layout branches back to. An innermost loop, with no
   other header between its header and its last back edge in the layout,
   starts on 32 bytes, so a loop body up to 32 bytes sits in one fetch
   block and up to 64 in one line wherever earlier code ends (a 16-byte
   shift of a formatting loop cost it 10%); outer loops start on 16. With
   --profile-use, a loop whose back edges never ran in training (cold) gets
   no padding. NULL when nothing is aligned. */
static uint8_t *ssa_loop_alignment(const BackendContext *ctx, Ssa *s, const uint32_t *order, uint32_t n) {
  if (ctx->debug_mode || ctx->rv32 || ctx->t32 || !n || !s->has_loops) return NULL;
  uint8_t *align = ssa_keep_zero(s, s->block_count + 1);
  SsaMark mark = ssa_mark(s);
  uint32_t *position = ssa_temp(s, (s->block_count + 1) * sizeof(uint32_t));
  uint32_t *last = ssa_temp(s, (n + 1) * sizeof(uint32_t));
  if (!align || !position || !last) { ssa_rewind(s, mark); return NULL; }
  for (uint32_t b = 0; b <= s->block_count; ++b) position[b] = UINT32_MAX;
  for (uint32_t i = 0; i < n; ++i) position[order[i]] = i;
  bool any = false;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    const SsaBlock *block = &s->blocks[b];
    last[i] = UINT32_MAX;
    bool hot = false, all_rotate = ssa_is_rotatable_header(s, block);
    uint32_t back_count = 0, single_back = UINT32_MAX;
    for (uint32_t p = 0; p < block->preds.count; ++p) {
      uint32_t pred = block->preds.items[p];
      if (pred >= s->block_count || position[pred] == UINT32_MAX) continue;
      const SsaBlock *from = &s->blocks[pred];
      /* A real loop back-edge (both RPO back-edge and backward in layout). */
      if (position[pred] < i || from->order < block->order) continue;
      if (last[i] == UINT32_MAX || position[pred] > last[i]) last[i] = position[pred];
      if (!from->cold) hot = true;
      ++back_count;
      single_back = pred;
      if (from->order <= block->order || from->kind != SB_PLAIN || from->succ[0] != b)
        all_rotate = false;
    }
    if (last[i] == UINT32_MAX || !hot) continue;
    if (all_rotate && back_count > 0) {
      /* All back-edges repeat `block`'s compare and branch directly to its
         in-loop successor `body` — never to `block` itself. Align `body`
         instead (unless `single_back` falls straight through into `body`,
         in which case `single_back` is the backward jump target). */
      uint32_t body = UINT32_MAX;
      for (unsigned e = 0; e < 2; ++e) {
        uint32_t succ = block->succ[e];
        if (succ < s->block_count && position[succ] > i &&
            (position[succ] <= last[i] ||
             (back_count == 1 && position[single_back] + 1 == position[succ] &&
              s->blocks[succ].loop_depth >= block->loop_depth)))
          body = succ;
      }
      if (body != UINT32_MAX) {
        bool falls_through = back_count == 1 && position[single_back] + 1 == position[body];
        uint32_t target = falls_through ? single_back : body;
        if (falls_through) {
          /* If an in-loop fallthrough merge block sits right before single_back
             and receives backward jumps from the loop body, align that block so
             padding lands before the jump target rather than inside the loop. */
          while (position[target] > 0) {
            uint32_t prev = order[position[target] - 1];
            const SsaBlock *pb = &s->blocks[prev];
            if (prev == b || pb->kind != SB_PLAIN || pb->succ[0] != target ||
                pb->loop_depth < block->loop_depth)
              break;
            bool has_back_jump = false;
            for (uint32_t p = 0; p < pb->preds.count; ++p) {
              uint32_t pp = pb->preds.items[p];
              if (pp < s->block_count && position[pp] != UINT32_MAX && position[pp] > position[prev]) {
                has_back_jump = true;
                break;
              }
            }
            if (!has_back_jump) break;
            target = prev;
          }
        }
        align[target] = SSA_LOOP_HEADER_ALIGN;
        any = true;
        continue;
      }
    }
    align[b] = SSA_LOOP_HEADER_ALIGN;
    any = true;
  }
  bool promote = !ctx->debug_mode && !ctx->dwarf && !ctx->trace_table;
  for (uint32_t i = 0; i < n && any && promote; ++i) {
    uint32_t b = order[i];
    if (align[b] != SSA_LOOP_HEADER_ALIGN) continue;
    /* Find the furthest backward-jumping predecessor of `b` (or of a rotated
       header whose in-loop successor is `b`). */
    uint32_t loop_end = last[i];
    if (loop_end == UINT32_MAX && i > 0) {
      const SsaBlock *prev = &s->blocks[order[i - 1]];
      if (ssa_is_rotatable_header(s, prev) && (prev->succ[0] == b || prev->succ[1] == b))
        loop_end = last[i - 1];
    }
    if (loop_end == UINT32_MAX || loop_end < i) continue;
    bool inner = true;
    for (uint32_t j = i + 1; j <= loop_end && j < n && inner; ++j)
      inner = last[j] == UINT32_MAX && align[order[j]] == 0;
    if (inner) align[b] = SSA_LOOP_INNER_ALIGN;
  }
  ssa_rewind(s, mark);
  return any ? align : NULL;
}
/* x86-64 release builds start a function with a loop on a 64-byte boundary,
   a whole fetch line, so its loops sit at the same place in their lines
   whatever the linker put before it (and match in a worker shard and the final
   object). */
static bool ssa_aligned_entry(const BackendContext *ctx, const uint8_t *header_align) {
  return header_align && !ctx->debug_mode && !ctx->dwarf && !ctx->trace_table;
}
static void ssa_pad_entry(BackendContext *ctx) {
  if (ctx->a64) {
    while (ctx->text.n & (SSA_LOOP_ENTRY_ALIGN - 1)) { a64_word(ctx, 0xd503201fu); ctx->ssa_entry_pad += 4; }
  } else if (ctx->rv64) {
    while (ctx->text.n & (SSA_LOOP_ENTRY_ALIGN - 1)) { word(ctx, 0x00000013u); ctx->ssa_entry_pad += 4; }
  } else {
    while (ctx->text.n & (SSA_LOOP_ENTRY_ALIGN - 1)) { byte(ctx, 0xcc); ++ctx->ssa_entry_pad; }
  }
}
/* A worker's DWARF for one function, kept in its shard for the driver. */
static bool ssa_shard_dwarf(SsaShard *shard, const SsaEmit *emit) {
  if (emit->row_count > shard->row_capacity) {
    void *grown = realloc(shard->rows, emit->row_count * sizeof(*shard->rows));
    if (!grown) return false;
    shard->rows = grown; shard->row_capacity = emit->row_count;
  }
  if (emit->epilogue_count > shard->epilogue_capacity) {
    void *grown = realloc(shard->epilogues, emit->epilogue_count * sizeof(*shard->epilogues));
    if (!grown) return false;
    shard->epilogues = grown; shard->epilogue_capacity = emit->epilogue_count;
  }
  shard->prologue_pc = (uint32_t)emit->prologue_pc;
  for (uint32_t i = 0; i < emit->row_count; ++i)
    shard->rows[i] = (struct SsaShardRow){(uint32_t)emit->rows[i].pc, emit->rows[i].line, emit->rows[i].column,
                                          emit->rows[i].prologue_end, emit->rows[i].path};
  for (uint32_t i = 0; i < emit->epilogue_count; ++i) shard->epilogues[i] = (uint32_t)emit->epilogues[i];
  shard->row_count = emit->row_count;
  shard->epilogue_count = emit->epilogue_count;
  return true;
}
/* Emits a prepared function into ctx (the driver's, or a worker's shard)
   and releases its SSA. */
static bool ssa_push_cold_patch(BackendContext *ctx, struct SsaColdPatch cp) {
  if (ctx->cold_patch_count == ctx->cold_patch_capacity) {
    size_t cap = ctx->cold_patch_capacity ? 2 * ctx->cold_patch_capacity : 64;
    void *grown = realloc(ctx->cold_patches, cap * sizeof(*ctx->cold_patches));
    if (!grown) { ctx->text.failed = true; return false; }
    ctx->cold_patches = grown; ctx->cold_patch_capacity = cap;
  }
  ctx->cold_patches[ctx->cold_patch_count++] = cp;
  return true;
}
static bool ssa_push_cold_reloc(BackendContext *ctx, Elf64_Rela r) {
  if (ctx->cold_relocation_count == ctx->cold_relocation_capacity &&
      !grow_relocations(&ctx->cold_relocations, &ctx->cold_relocation_capacity)) {
    ctx->relocation_failed = true;
    return false;
  }
  ctx->cold_relocations[ctx->cold_relocation_count++] = r;
  return true;
}
/* Moves [emit->cold_start .. ctx->text.n) into ctx->cold_text (or records the
   split boundary on ctx->shard for parallel emission). */
static void ssa_split_cold_tail(BackendContext *ctx, Ssa *s, const SsaEmit *emit, size_t reloc_start) {
  if (!ssa_cold_split_enabled(ctx) || !s->f || !s->f->profile_weight ||
      emit->cold_start == SIZE_MAX || emit->cold_start <= emit->start || emit->cold_start >= ctx->text.n)
    return;
  size_t hot_len = emit->cold_start - emit->start;
  size_t cold_len = ctx->text.n - emit->cold_start;
  if (hot_len < 64 || cold_len < 48) return;
  size_t table_entries = 0;
  for (uint32_t i = 0; i < emit->table_count; ++i)
    table_entries += s->lists[s->blocks[emit->tables[i].block].table + 1];
  size_t max_patches = (size_t)emit->jump_count + emit->stub_use_count + emit->canary_fail_count + table_entries;
  struct SsaColdPatch *patches = max_patches ? malloc(max_patches * sizeof(*patches)) : NULL;
  if (max_patches && !patches) return;
  uint32_t pc = 0;
  bool ok = true;
  for (uint32_t i = 0; i < emit->jump_count && ok; ++i) {
    size_t at = emit->jumps[i].at, tgt = s->blocks[emit->jumps[i].block].at;
    bool ac = at >= emit->cold_start, tc = tgt >= emit->cold_start;
    if (ac == tc) continue;
    if (emit->jumps[i].short_branch) { ok = false; break; }
    patches[pc++] = (struct SsaColdPatch){
        .at = (uint32_t)(ac ? at - emit->cold_start : at - emit->start),
        .target = (uint32_t)(tc ? tgt - emit->cold_start : tgt - emit->start),
        .from_cold = ac ? 1u : 0u};
  }
  for (uint32_t i = 0; i < emit->stub_use_count && ok; ++i) {
    size_t at = emit->stub_uses[i].at, tgt = emit->stub_uses[i].target;
    bool ac = at >= emit->cold_start, tc = tgt >= emit->cold_start;
    if (ac == tc) continue;
    patches[pc++] = (struct SsaColdPatch){
        .at = (uint32_t)(ac ? at - emit->cold_start : at - emit->start),
        .target = (uint32_t)(tc ? tgt - emit->cold_start : tgt - emit->start),
        .from_cold = ac ? 1u : 0u};
  }
  if (emit->canary_fail_pc != SIZE_MAX) {
    for (uint32_t i = 0; i < emit->canary_fail_count && ok; ++i) {
      size_t at = emit->canary_fails[i], tgt = emit->canary_fail_pc;
      bool ac = at >= emit->cold_start, tc = tgt >= emit->cold_start;
      if (ac == tc) continue;
      patches[pc++] = (struct SsaColdPatch){
          .at = (uint32_t)(ac ? at - emit->cold_start : at - emit->start),
          .target = (uint32_t)(tc ? tgt - emit->cold_start : tgt - emit->start),
          .from_cold = ac ? 1u : 0u};
    }
  }
  for (uint32_t i = 0; i < emit->table_count && ok; ++i) {
    SsaBlock *tb = &s->blocks[emit->tables[i].block];
    uint32_t entries = s->lists[tb->table + 1];
    size_t anchor = emit->tables[i].anchor;
    bool ac = anchor >= emit->cold_start;
    for (uint32_t k = 0; k < entries; ++k) {
      size_t tgt = s->blocks[s->lists[tb->table + 3 + k]].at;
      bool tc = tgt >= emit->cold_start;
      if (ac == tc) continue;
      patches[pc++] = (struct SsaColdPatch){
          .at = (uint32_t)(ctx->shard ? 4u * k : emit->tables[i].rodata + 4u * k),
          .target = (uint32_t)(tc ? tgt - emit->cold_start : tgt - emit->start),
          .anchor = (uint32_t)(ac ? anchor - emit->cold_start : anchor - emit->start),
          .piece = emit->tables[i].piece,
          .from_cold = ac ? 3u : 2u};
    }
  }
  if (!ok) { free(patches); return; }
  if (ctx->shard) {
    SsaShard *sh = ctx->shard;
    if (pc > sh->cold_patch_capacity) {
      void *grown = realloc(sh->cold_patches, pc * sizeof(*sh->cold_patches));
      if (!grown) { free(patches); return; }
      sh->cold_patches = grown; sh->cold_patch_capacity = pc;
    }
    if (pc) memcpy(sh->cold_patches, patches, pc * sizeof(*patches));
    sh->cold_patch_count = pc;
    sh->hot_length = (uint32_t)hot_len;
    free(patches);
    return;
  }
  size_t cold_base = ctx->cold_text.n;
  if (!reserve(&ctx->cold_text, cold_base + cold_len)) { free(patches); return; }
  memcpy(ctx->cold_text.data + cold_base, ctx->text.data + emit->cold_start, cold_len);
  ctx->cold_text.n = cold_base + cold_len;
  ctx->text.n = emit->cold_start;
  size_t kept = reloc_start;
  for (size_t i = reloc_start; i < ctx->relocation_count; ++i) {
    Elf64_Rela r = ctx->relocations[i];
    if (r.r_offset >= emit->cold_start) {
      r.r_offset = cold_base + (r.r_offset - emit->cold_start);
      if (!ssa_push_cold_reloc(ctx, r)) break;
    } else {
      ctx->relocations[kept++] = r;
    }
  }
  ctx->relocation_count = kept;
  for (uint32_t i = 0; i < pc; ++i) {
    struct SsaColdPatch cp = patches[i];
    if (cp.from_cold == 0) cp = (struct SsaColdPatch){(uint32_t)(emit->start + cp.at), (uint32_t)(cold_base + cp.target), 0, 0, 0};
    else if (cp.from_cold == 1) cp = (struct SsaColdPatch){(uint32_t)(cold_base + cp.at), (uint32_t)(emit->start + cp.target), 0, 0, 1};
    else if (cp.from_cold == 2) cp = (struct SsaColdPatch){cp.at, (uint32_t)(cold_base + cp.target), (uint32_t)(emit->start + cp.anchor), 0, 2};
    else cp = (struct SsaColdPatch){cp.at, (uint32_t)(emit->start + cp.target), (uint32_t)(cold_base + cp.anchor), 0, 3};
    if (!ssa_push_cold_patch(ctx, cp)) break;
  }
  free(patches);
}
/* Appends ctx->cold_text after all hot functions in ctx->text and patches
   hot<->cold rel32 branches, rodata switch entries, and cold relocations. */
bool ssa_finalize_cold_text(BackendContext *ctx) {
  if (!ctx->cold_text.n) return true;
  while (ctx->text.n & 15) byte(ctx, 0xcc);
  size_t cold_origin = ctx->text.n;
  if (ctx->cold_text.n > LIMIT - cold_origin || !reserve(&ctx->text, cold_origin + ctx->cold_text.n)) {
    ctx->text.failed = true;
    return false;
  }
  memcpy(ctx->text.data + cold_origin, ctx->cold_text.data, ctx->cold_text.n);
  ctx->text.n = cold_origin + ctx->cold_text.n;
  for (size_t i = 0; i < ctx->cold_relocation_count; ++i) {
    Elf64_Rela r = ctx->cold_relocations[i];
    r.r_offset += cold_origin;
    if (ctx->relocation_count == ctx->relocation_capacity &&
        !grow_relocations(&ctx->relocations, &ctx->relocation_capacity)) {
      ctx->relocation_failed = true;
      return false;
    }
    ctx->relocations[ctx->relocation_count++] = r;
  }
  for (size_t i = 0; i < ctx->cold_patch_count; ++i) {
    struct SsaColdPatch cp = ctx->cold_patches[i];
    if (cp.from_cold == 0) isa_patch(ctx, cp.at, cold_origin + cp.target);
    else if (cp.from_cold == 1) isa_patch(ctx, cold_origin + cp.at, cp.target);
    else {
      if (cp.at > ctx->rodata.n || ctx->rodata.n - cp.at < 4) { ctx->rodata.failed = true; return false; }
      int64_t delta = cp.from_cold == 2
                          ? (int64_t)(cold_origin + cp.target) - (int64_t)cp.anchor
                          : (int64_t)cp.target - (int64_t)(cold_origin + cp.anchor);
      uint32_t w = (uint32_t)(int32_t)delta;
      for (unsigned j = 0; j < 4; ++j) ctx->rodata.data[cp.at + j] = (unsigned char)(w >> (8 * j));
    }
  }
  return !ctx->text.failed && !ctx->rodata.failed && !ctx->relocation_failed;
}

static int ssa_emit_prepared(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, const DynIrFunction *f,
                             SsaPrepared *p) {
  (void)ir;
  size_t text = ctx->text.n, relocations = ctx->relocation_count, rodata = ctx->rodata.n;
  unsigned unwind_frames = ctx->unwind_frame_count, arm_epilogues = ctx->arm_epilogue_count;
  uint32_t pieces = ctx->shard ? ctx->shard->piece_count : 0;
  size_t piece_bytes = ctx->shard ? ctx->shard->byte_count : 0;
  /* RISC-V pc-relative pairs name their auipc by anchor symbols, which a
     repeated or abandoned emission must not leave behind. */
  unsigned anchors = ctx->rv_anchor_count;
  ctx->ssa_build_ms += p->build_ms;
  ctx->ssa_optimize_ms += p->optimize_ms;
  ctx->ssa_allocate_ms += p->allocate_ms;
  Ssa *s = &p->s;
  SsaAlloc *alloc = &p->alloc;
  SsaEmit emit = {.alloc = alloc, .s = s, .ctx = ctx};
  uint32_t *order = p->order, n = p->n;
  p->order = NULL;
  int result = SSA_UNSUPPORTED;
  struct timespec phase = dyn_timing_start(&source->context);
  if (!ssa_finish_literals(s)) ssa_out_of_memory(s);
  if (!p->ready || s->failed) goto done;
  bool measured = false;
  if (ctx->rv32 || ctx->t32) {
    int r32 = ssa32_function(&emit, order, n);
    ctx->ssa_emit_ms += backend_timing(&source->context, &phase);
    if (r32 != SSA_EMITTED) { result = r32; goto done; }
    measured = true;
  } else {
  /* Emit blocks that can only end in a failure exit after all others, so
     each passing check falls through instead of jumping over cold code. */
  emit.rpo = order;
  if (!ctx->debug_mode) {
    uint32_t *layout = ssa_cold_layout(s, alloc, order, n);
    if (!layout) goto done;
    order = layout;
  }
  emit.header_align = ssa_loop_alignment(ctx, s, order, n);
  if (ssa_aligned_entry(ctx, emit.header_align)) {
    ctx->text_aligned_64 = true;
    if (ctx->shard) ctx->shard->aligned_entry = true;
    ssa_pad_entry(ctx);
  }
  /* Measure, then emit again with short branches. */
  emit.start = ctx->text.n;
  size_t built_rodata = ctx->rodata.n;
  uint32_t built_pieces = ctx->shard ? ctx->shard->piece_count : 0;
  size_t built_piece_bytes = ctx->shard ? ctx->shard->byte_count : 0;
  measured = ssa_emit_function(&emit, order, n);
  /* Debug builds favor compile time: one emission, with long branches. */
  if (measured && !ctx->debug_mode) {
    emit.measured_blocks = ssa_keep(s, s->block_count * sizeof(size_t));
    emit.measured_jumps = ssa_keep(s, (emit.jump_count + 1) * sizeof(size_t));
    if (emit.measured_blocks && emit.measured_jumps) {
      for (uint32_t i = 0; i < n; ++i) emit.measured_blocks[order[i]] = s->blocks[order[i]].at;
      for (uint32_t i = 0; i < emit.jump_count; ++i) emit.measured_jumps[i] = emit.jumps[i].at;
      emit.measured_jump_count = emit.jump_count;
      ctx->text.n = emit.start; ctx->relocation_count = relocations; ctx->rodata.n = built_rodata;
      ctx->unwind_frame_count = unwind_frames; ctx->arm_epilogue_count = arm_epilogues; ctx->rv_anchor_count = anchors;
      if (ctx->shard) { ctx->shard->piece_count = built_pieces; ctx->shard->byte_count = built_piece_bytes; }
      emit.jump_count = emit.stub_use_count = emit.table_count = 0;
      measured = ssa_emit_function(&emit, order, n);
    }
  }
  if (measured && !ctx->rv32 && !ctx->t32) ssa_split_cold_tail(ctx, s, &emit, relocations);
  ctx->ssa_emit_ms += backend_timing(&source->context, &phase);
  }
  if (measured && ctx->dwarf) {
    /* Rows come in emission order, so their addresses only grow. */
    if (ctx->shard) measured = ssa_shard_dwarf(ctx->shard, &emit);
    else {
      if (!ctx->rv32 && !ctx->t32) measured = backend_dwarf_prologue(ctx->dwarf, emit.prologue_pc);
      for (uint32_t i = 0; i < emit.row_count && measured; ++i)
        measured = backend_dwarf_line(ctx->dwarf, emit.rows[i].pc, emit.rows[i].path, emit.rows[i].line,
                                      emit.rows[i].column, emit.rows[i].prologue_end);
      for (uint32_t i = 0; i < emit.epilogue_count && measured; ++i)
        measured = backend_dwarf_epilogue(ctx->dwarf, emit.epilogues[i]);
    }
    /* Locals in frame memory are where the debugger finds them; others
       (offset 0) have no fixed location and get no variable record. */
    for (uint32_t i = 0; i < f->local_count && i < ctx->local_capacity && measured; ++i) {
      ctx->local_offsets[i] = s->memory_local[i] && s->alias[i] < 0 ? s->local_offset[i] : 0;
      ctx->local_scope_begin[i] = ctx->local_scope_end[i] = 0;
      if (!s->scope_low || !s->scope_low[i]) continue;
      /* The scope's code: from its first statement row to the first later
         row outside it. Debug code keeps statements in source order; the
         out-of-line failure paths of checked operations come after the
         function's other code and stay outside, so sibling scopes, such as
         an if and its else, never overlap. */
      uint32_t low = s->scope_low[i], high = s->scope_high[i];
      uint32_t want_unroll = s->scope_unroll ? s->scope_unroll[i] : 0;
      size_t begin = SIZE_MAX, end = ctx->text.n;
      for (uint32_t r = 0; r < emit.row_count; ++r) {
        uint32_t pos = emit.rows[r].pos;
        if (pos < low || pos > high) continue;
        if (want_unroll && emit.rows[r].unroll_scope != want_unroll) continue;
        if (emit.rows[r].pc < begin) begin = emit.rows[r].pc;
      }
      if (begin == SIZE_MAX) { ctx->local_scope_begin[i] = ctx->local_scope_end[i] = ctx->text.n; continue; }
      for (uint32_t r = 0; r < emit.row_count; ++r) {
        uint32_t pos = emit.rows[r].pos;
        bool outside = (pos < low || pos > high) || (want_unroll && emit.rows[r].unroll_scope != want_unroll);
        if (emit.rows[r].pc > begin && emit.rows[r].pc < end && outside) end = emit.rows[r].pc;
      }
      ctx->local_scope_begin[i] = begin;
      ctx->local_scope_end[i] = end;
    }
    if (measured && !ctx->debug_mode && !ctx->shard && !ctx->rv32 && !ctx->t32 && f->local_count <= ctx->local_capacity) {
      for (uint32_t i = 0; i < f->local_count; ++i)
        ctx->local_loc_first[i] = ctx->local_loc_count[i] = 0;
      for (uint32_t j = 0; j < emit.dwarf_loc_count; ++j)
        if (emit.dwarf_locs[j].local < f->local_count)
          ++ctx->local_loc_count[emit.dwarf_locs[j].local];
      size_t total_locs = 0;
      for (uint32_t i = 0; i < f->local_count; ++i) {
        ctx->local_loc_first[i] = (uint32_t)total_locs;
        total_locs += ctx->local_loc_count[i];
      }
      if (total_locs > ctx->local_loc_cap) {
        size_t ncap = ctx->local_loc_cap ? ctx->local_loc_cap * 2 : 64;
        while (ncap < total_locs) ncap *= 2;
        BackendDwarfLoc *grown = realloc(ctx->local_locs, ncap * sizeof(*grown));
        if (!grown) { measured = false; }
        else { ctx->local_locs = grown; ctx->local_loc_cap = ncap; }
      }
      if (measured) {
        for (uint32_t i = 0; i < f->local_count; ++i) ctx->local_loc_count[i] = 0;
        for (uint32_t j = 0; j < emit.dwarf_loc_count; ++j) {
          uint32_t li = emit.dwarf_locs[j].local;
          if (li >= f->local_count) continue;
          ctx->local_locs[ctx->local_loc_first[li] + ctx->local_loc_count[li]++] = emit.dwarf_locs[j].loc;
        }
        ctx->local_loc_used = total_locs;
        ctx->local_locs_active = true;
      }
    }
    if (!measured) ctx->text.failed = true;
  }
  if (measured && ctx->trace_table) {
    /* Stack trace rows: the function's own line from its first byte, then
       each statement's. */
    const char *path; unsigned line = 0, column;
    if (ctx->debug_locations) dyn_location_get(ctx->debug_locations, ctx->debug_source, f->source_offset, &path, &line, &column);
    ctx->trace_row_count = ctx->trace_row_mark;
    measured = trace_row(ctx, text, line);
    for (uint32_t i = 0; i < emit.row_count && measured; ++i) measured = trace_row(ctx, emit.rows[i].pc, emit.rows[i].line);
    if (!measured) ctx->text.failed = true;
  }
  if (measured) {
    result = SSA_EMITTED;
  } else {
    /* Roll back; the tree emitter takes the function instead. */
    ctx->text.n = text; ctx->relocation_count = relocations; ctx->rodata.n = rodata;
    ctx->unwind_frame_count = unwind_frames; ctx->arm_epilogue_count = arm_epilogues; ctx->rv_anchor_count = anchors;
    ctx->text.failed = ctx->rodata.failed = ctx->relocation_failed = false;
    ctx->ssa_entry_pad = 0;
    if (ctx->shard) { ctx->shard->piece_count = pieces; ctx->shard->byte_count = piece_bytes; ctx->shard->aligned_entry = false; }
  }
  if (result == SSA_EMITTED && !ctx->rv32 && !ctx->t32 && source->context.optimization && source->context.optimization->remarks)
    fprintf(stderr, "remark: %s: SSA code generation, %u spill slots, %u loop-cached values\n", f->name, alloc->spill_slots, alloc->cache_count);
done:
  /* Memory ran out: the object fails, as the tree emitter's would. */
  if (s->out_of_memory) result = SSA_FAILED;
  /* Paired-target preflight emits no instructions. Keep any literals interned
     during SSA construction, just as on the normal build-time fallback path. */
  if ((ctx->rv32 || ctx->t32) && result == SSA_UNSUPPORTED && ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: tree emitter (paired SSA boundary)\n", f->name);
  ssa_prepared_free(p);
  return result;
}
/* A function a worker emitted into its shard, copied out for the driver. */
/* The record and its arrays are one allocation. */
static void ssa_emitted_free(SsaEmitted *m) { if (m && !m->retry) free(m); }
/* Copies count items into the record's block at *at, 8-byte aligned. */
void *ssa_copy_out(char *block, size_t *at, const void *from, size_t count, size_t size) {
  if (!count) return NULL;
  void *copy = block + *at;
  memcpy(copy, from, count * size);
  *at += (count * size + 7) & ~(size_t)7;
  return copy;
}
static SsaEmitted *ssa_shard_pack(BackendContext *shard, const DynIrFunction *f, int result) {
  bool emitted = result == SSA_EMITTED;
  SsaShard *pieces = shard->shard;
  bool dwarf = emitted && shard->dwarf;
  uint32_t locals = f->local_count < shard->local_capacity ? f->local_count : (uint32_t)shard->local_capacity;
  size_t sizes[] = {emitted ? shard->text.n : 0, emitted ? shard->relocation_count * sizeof(Elf64_Rela) : 0,
                    emitted ? pieces->cold_patch_count * sizeof(*pieces->cold_patches) : 0,
                    emitted ? pieces->piece_count * sizeof(*pieces->pieces) : 0, emitted ? pieces->byte_count : 0,
                    emitted ? shard->rv_anchor_count * sizeof(uint32_t) : 0,
                    emitted ? shard->unwind_frame_count * sizeof(shard->unwind_frames[0]) : 0,
                    emitted ? shard->arm_epilogue_count * sizeof(shard->arm_epilogues[0]) : 0,
                    emitted ? shard->trace_row_count * sizeof(*shard->trace_rows) : 0,
                    dwarf ? pieces->row_count * sizeof(*pieces->rows) : 0,
                    dwarf ? pieces->epilogue_count * sizeof(uint32_t) : 0,
                    dwarf ? locals * sizeof(uint32_t) : 0, dwarf ? locals * sizeof(size_t) : 0,
                    dwarf ? locals * sizeof(size_t) : 0};
  size_t total = (sizeof(SsaEmitted) + 7) & ~(size_t)7;
  for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) total += (sizes[i] + 7) & ~(size_t)7;
  char *block = malloc(total);
  SsaEmitted *m = (SsaEmitted *)block;
  if (!m) return NULL;
  *m = (SsaEmitted){.result = result};
  size_t at = (sizeof(SsaEmitted) + 7) & ~(size_t)7;
  if (emitted) {
    m->aligned_entry = pieces->aligned_entry;
    m->text = ssa_copy_out(block, &at, shard->text.data, m->text_length = shard->text.n, 1);
    m->hot_length = pieces->hot_length;
    m->relocations = ssa_copy_out(block, &at, shard->relocations, m->relocation_count = shard->relocation_count, sizeof(Elf64_Rela));
    m->cold_patches = ssa_copy_out(block, &at, pieces->cold_patches, m->cold_patch_count = pieces->cold_patch_count, sizeof(*pieces->cold_patches));
    m->pieces.pieces = ssa_copy_out(block, &at, pieces->pieces, m->pieces.piece_count = pieces->piece_count, sizeof(*pieces->pieces));
    m->pieces.bytes = ssa_copy_out(block, &at, pieces->bytes, m->pieces.byte_count = pieces->byte_count, 1);
    m->anchors = ssa_copy_out(block, &at, shard->rv_anchors, m->anchor_count = shard->rv_anchor_count, sizeof(uint32_t));
    m->unwind_frames = ssa_copy_out(block, &at, shard->unwind_frames, m->unwind_frame_count = shard->unwind_frame_count,
                                    sizeof(shard->unwind_frames[0]));
    m->arm_epilogues = ssa_copy_out(block, &at, shard->arm_epilogues, m->arm_epilogue_count = shard->arm_epilogue_count,
                                    sizeof(shard->arm_epilogues[0]));
    m->trace_rows = ssa_copy_out(block, &at, shard->trace_rows, m->trace_row_count = shard->trace_row_count,
                                 sizeof(*shard->trace_rows));
  }
  if (dwarf) {
    m->dwarf = true;
    m->prologue_pc = pieces->prologue_pc;
    m->dwarf_rows = ssa_copy_out(block, &at, pieces->rows, m->dwarf_row_count = pieces->row_count, sizeof(*pieces->rows));
    m->epilogues = ssa_copy_out(block, &at, pieces->epilogues, m->epilogue_count = pieces->epilogue_count, sizeof(uint32_t));
    m->local_count = locals;
    m->local_offsets = ssa_copy_out(block, &at, shard->local_offsets, locals, sizeof(uint32_t));
    m->scope_begin = ssa_copy_out(block, &at, shard->local_scope_begin, locals, sizeof(size_t));
    m->scope_end = ssa_copy_out(block, &at, shard->local_scope_end, locals, sizeof(size_t));
  }
  m->build_ms = shard->ssa_build_ms; m->optimize_ms = shard->ssa_optimize_ms;
  m->allocate_ms = shard->ssa_allocate_ms; m->emit_ms = shard->ssa_emit_ms;
  return m;
}
/* Worker side: emits p into the worker's shard and keeps the result for
   the driver. */
static void ssa_shard_emit(BackendContext *shard, const DynSource *source, const DynIrProgram *ir, const DynIrFunction *f,
                          SsaPrepared *p, SsaPool *pool) {
  shard->text.n = shard->rodata.n = 0; shard->text.failed = shard->rodata.failed = false;
  shard->relocation_count = 0; shard->relocation_failed = false;
  shard->shard->piece_count = 0; shard->shard->byte_count = 0; shard->shard->aligned_entry = false;
  shard->shard->hot_length = 0; shard->shard->cold_patch_count = 0;
  shard->rv_anchor_count = shard->unwind_frame_count = shard->arm_epilogue_count = 0;
  shard->ssa_entry_pad = 0;
  shard->trace_row_count = shard->trace_row_mark = 0;
  shard->shard->row_count = shard->shard->epilogue_count = 0; shard->shard->prologue_pc = 0;
  shard->ssa_build_ms = shard->ssa_optimize_ms = shard->ssa_allocate_ms = shard->ssa_emit_ms = 0;
  p->s.ctx = shard;
  /* Emission runs on this worker too, so its chunks come from and return to the worker's pool. */
  p->s.pool = pool;
  p->used = true;
  int result = ssa_emit_prepared(shard, source, ir, f, p);
  SsaEmitted *m = ssa_shard_pack(shard, f, result);
  if (!m) {
    /* The SSA is gone: the driver prepares the function again. */
    static SsaEmitted retry = {.retry = true};
    p->emitted = &retry;
    return;
  }
  p->emitted = m;
}
/* Driver side: places a shard's function at the end of the text, as if the
   driver had emitted it there. */
static int ssa_shard_merge(BackendContext *ctx, const SsaEmitted *m) {
  ctx->ssa_build_ms += m->build_ms; ctx->ssa_optimize_ms += m->optimize_ms;
  ctx->ssa_allocate_ms += m->allocate_ms; ctx->ssa_emit_ms += m->emit_ms;
  if (m->result != SSA_EMITTED) return m->result;
  if (m->aligned_entry) {
    ctx->text_aligned_64 = true;
    ssa_pad_entry(ctx);
  }
  size_t base = ctx->text.n;
  bool split = ssa_cold_split_enabled(ctx) && m->hot_length > 0 && m->hot_length < m->text_length;
  size_t hot_len = split ? m->hot_length : m->text_length;
  size_t cold_len = split ? m->text_length - m->hot_length : 0;
  size_t cold_base = ctx->cold_text.n;
  if (!reserve(&ctx->text, base + hot_len)) return SSA_FAILED;
  if (hot_len) memcpy(ctx->text.data + base, m->text, hot_len);
  ctx->text.n = base + hot_len;
  if (split) {
    if (!reserve(&ctx->cold_text, cold_base + cold_len)) return SSA_FAILED;
    memcpy(ctx->cold_text.data + cold_base, m->text + hot_len, cold_len);
    ctx->cold_text.n = cold_base + cold_len;
  }
  /* Read-only data in the order the shard stored it. */
  size_t stack_offsets[256];
  size_t *offsets = m->pieces.piece_count <= 256 ? stack_offsets : malloc(m->pieces.piece_count * sizeof(size_t));
  if (m->pieces.piece_count > 256 && !offsets) return SSA_FAILED;
  for (uint32_t i = 0; i < m->pieces.piece_count; ++i) {
    const struct SsaShardPiece *piece = &m->pieces.pieces[i];
    const char *bytes = m->pieces.bytes + piece->at;
    if (!piece->raw) { offsets[i] = literal_hashed(ctx, bytes, piece->length, piece->hash); continue; }
    static const char zeros[16] = {0};
    if (ctx->rodata.n % piece->align) literal_store(ctx, zeros, piece->align - ctx->rodata.n % piece->align);
    offsets[i] = literal_store(ctx, bytes, piece->length);
    rodata_record_chunk(ctx, offsets[i], piece->length, piece->align);
  }
  if (split) {
    for (uint32_t i = 0; i < m->cold_patch_count; ++i) {
      struct SsaColdPatch cp = m->cold_patches[i];
      if (cp.from_cold == 0) cp = (struct SsaColdPatch){(uint32_t)(base + cp.at), (uint32_t)(cold_base + cp.target), 0, 0, 0};
      else if (cp.from_cold == 1) cp = (struct SsaColdPatch){(uint32_t)(cold_base + cp.at), (uint32_t)(base + cp.target), 0, 0, 1};
      else if (cp.from_cold == 2) cp = (struct SsaColdPatch){(uint32_t)(offsets[cp.piece] + cp.at), (uint32_t)(cold_base + cp.target), (uint32_t)(base + cp.anchor), 0, 2};
      else cp = (struct SsaColdPatch){(uint32_t)(offsets[cp.piece] + cp.at), (uint32_t)(base + cp.target), (uint32_t)(cold_base + cp.anchor), 0, 3};
      if (!ssa_push_cold_patch(ctx, cp)) { if (offsets != stack_offsets) free(offsets); return SSA_FAILED; }
    }
  }
  unsigned anchor_base = ctx->rv_anchor_count, frame_base = ctx->unwind_frame_count;
  for (size_t i = 0; i < m->relocation_count && !ctx->relocation_failed; ++i) {
    Elf64_Rela r = m->relocations[i];
    unsigned symbol = (unsigned)ELF64_R_SYM(r.r_info), type = (unsigned)ELF64_R_TYPE(r.r_info);
    if (symbol & 0x80000000u) symbol = 0x80000000u | ((symbol & 0x7fffffffu) + anchor_base);
    else if (symbol >= SHARD_LITERAL_SYMBOL) {
      r.r_addend += (int64_t)offsets[symbol - SHARD_LITERAL_SYMBOL];
      symbol = 1;
    } else if (symbol >= SHARD_RUNTIME_SYMBOL) {
      unsigned runtime = symbol - SHARD_RUNTIME_SYMBOL;
      if (!ctx->runtime_index[runtime]) ctx->runtime_index[runtime] = (unsigned)(ctx->runtime_base + ctx->runtime_count++);
      symbol = ctx->runtime_index[runtime];
    } else if (symbol == 1 && r.r_addend >= SHARD_TAG / 2) {
      uint32_t piece = (uint32_t)((uint64_t)(r.r_addend - SHARD_TAG + (INT64_C(1) << 31)) >> 32);
      r.r_addend = (int64_t)offsets[piece] + (r.r_addend - shard_tag(piece));
    }
    r.r_info = ELF64_R_INFO(symbol, type);
    if (split && r.r_offset >= hot_len) {
      r.r_offset = cold_base + (r.r_offset - hot_len);
      if (!ssa_push_cold_reloc(ctx, r)) break;
    } else {
      if (ctx->relocation_count == ctx->relocation_capacity &&
          !grow_relocations(&ctx->relocations, &ctx->relocation_capacity)) { ctx->relocation_failed = true; break; }
      r.r_offset += base;
      ctx->relocations[ctx->relocation_count++] = r;
    }
  }
  if (offsets != stack_offsets) free(offsets);
  if (anchor_base + m->anchor_count > MAX_NODES ||
      frame_base + m->unwind_frame_count > ctx->symbol_capacity ||
      ctx->arm_epilogue_count + m->arm_epilogue_count > 8 * ctx->symbol_capacity)
    return SSA_FAILED;
  for (unsigned i = 0; i < m->anchor_count; ++i) ctx->rv_anchors[ctx->rv_anchor_count++] = m->anchors[i] + (uint32_t)base;
  for (unsigned i = 0; i < m->unwind_frame_count; ++i) {
    uint32_t *frame = ctx->unwind_frames[ctx->unwind_frame_count++];
    memcpy(frame, m->unwind_frames[i], sizeof(m->unwind_frames[i]));
    frame[0] += (uint32_t)base;
  }
  for (unsigned i = 0; i < m->arm_epilogue_count; ++i) {
    uint32_t *epilogue = ctx->arm_epilogues[ctx->arm_epilogue_count++];
    epilogue[0] = m->arm_epilogues[i][0] + frame_base; epilogue[1] = m->arm_epilogues[i][1] + (uint32_t)base;
  }
  if (m->dwarf) {
    bool ok = backend_dwarf_prologue(ctx->dwarf, base + m->prologue_pc);
    for (uint32_t i = 0; i < m->dwarf_row_count && ok; ++i)
      ok = backend_dwarf_line(ctx->dwarf, base + m->dwarf_rows[i].pc, m->dwarf_rows[i].path, m->dwarf_rows[i].line,
                              m->dwarf_rows[i].column, m->dwarf_rows[i].prologue_end);
    for (uint32_t i = 0; i < m->epilogue_count && ok; ++i) ok = backend_dwarf_epilogue(ctx->dwarf, base + m->epilogues[i]);
    if (!ok) return SSA_FAILED;
    for (uint32_t i = 0; i < m->local_count; ++i) {
      bool scoped = m->scope_begin[i] || m->scope_end[i];
      ctx->local_offsets[i] = m->local_offsets[i];
      ctx->local_scope_begin[i] = scoped ? base + m->scope_begin[i] : 0;
      ctx->local_scope_end[i] = scoped ? base + m->scope_end[i] : 0;
    }
  }
  /* The shard made the rows as the driver would have, from its own start:
     only their addresses move. */
  if (m->trace_row_count) {
    ctx->trace_row_count = ctx->trace_row_mark;
    size_t needed = ctx->trace_row_count + m->trace_row_count;
    if (needed > ctx->trace_row_capacity) {
      size_t capacity = ctx->trace_row_capacity ? 2 * ctx->trace_row_capacity : 1024;
      while (capacity < needed) capacity *= 2;
      void *grown = realloc(ctx->trace_rows, capacity * sizeof(*ctx->trace_rows));
      if (!grown) return SSA_FAILED;
      ctx->trace_rows = grown; ctx->trace_row_capacity = capacity;
    }
    for (size_t i = 0; i < m->trace_row_count; ++i)
      ctx->trace_rows[ctx->trace_row_count++] = (struct TraceRow){m->trace_rows[i].pc + (uint32_t)base, m->trace_rows[i].line};
  }
  if (ctx->text.failed || ctx->rodata.failed || ctx->relocation_failed) return SSA_FAILED;
  return SSA_EMITTED;
}
static BackendContext *ssa_shard_new(const BackendContext *ctx);
static SsaEmitted *ssa_pipeline_emitted(BackendContext *ctx, size_t index);
int ssa_function(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir, const DynIrFunction *f) {
  if (!ssa_enabled(ctx, source)) return SSA_UNSUPPORTED;
  size_t index = (size_t)(f - ir->functions);
  SsaEmitted *emitted = ssa_pipeline_emitted(ctx, index);
  if (emitted && !emitted->retry) return ssa_shard_merge(ctx, emitted);
  SsaPrepared local, *p = ctx->ssa_prepared && index < ctx->ssa_prepared_count && ctx->ssa_prepared[index]
                          ? ctx->ssa_prepared[index] : NULL;
  if (p && p->emitted && !p->emitted->retry) return ssa_shard_merge(ctx, p->emitted);
  if (p && !p->emitted) p->used = true;
  else { p = &local; ssa_prepare(p, ctx, source, ir, f, false, ctx->ssa_pool); }
  return ssa_emit_prepared(ctx, source, ir, f, p);
}
bool ssa_global_initializer(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir) {
  DynIrFunction f = {.name = "__dyn_init_root", .symbol = "__dyn_init_root", .return_type = DYN_TYPE_VOID};
  SsaPrepared p;
  p.s = (Ssa){.ctx = ctx, .ir = ir, .f = &f, .current = UINT32_MAX, .pool = ctx->ssa_pool};
  p.alloc = (SsaAlloc){.s = &p.s};
  p.order = NULL; p.n = 0; p.ready = false; p.used = false; p.emitted = NULL;
  p.build_ms = p.optimize_ms = p.allocate_ms = 0;
  Ssa *s = &p.s;
  struct timespec phase = dyn_timing_start(&source->context);
  SsaMark base = ssa_mark(s);
  s->memory_local = ssa_keep_zero(s, sizeof(bool));
  s->address_exposed = ssa_keep_zero(s, sizeof(bool));
  s->local_offset = ssa_keep_zero(s, sizeof(uint32_t));
  s->alias = ssa_keep(s, sizeof(int32_t));
  if (!s->memory_local || !s->address_exposed || !s->local_offset || !s->alias) {
    ssa_prepared_free(&p);
    return false;
  }
  s->alias[0] = -1;
  s->return_slot = UINT32_MAX;
  s->return_param = -1;
  uint32_t entry = ssa_block(s), body = ssa_block(s), done = ssa_block(s);
  if (!s->failed) {
    s->blocks[entry].sealed = true;
    s->current = entry;
    int32_t flag_addr = ssa_symbol(s, ctx->initializer_flag_symbol, SYM_GLOBAL, 0);
    int32_t flag = ssa_load(s, flag_addr, -1, 1, 0, SSA_MEM(8, 0, 0));
    int32_t is_init = ssa_emit(s, SO_CMP, SC_INT, flag, ssa_const(s, 0, SC_INT), -1, 0, 0);
    if (!s->failed) s->values[is_init].cond = CC_NE;
    ssa_branch(s, is_init, done, body);
    ssa_seal(s, body);
    s->current = body;
    ssa_store(s, flag_addr, -1, 1, 0, SSA_MEM(8, 0, 0), ssa_const(s, 1, SC_INT));
    for (size_t i = 0; i < ir->global_init_count && !s->unsupported && !s->failed; ++i) {
      uint32_t id = ir->global_init_order[i];
      if (id >= ir->global_count) { SSA_GIVE_UP(s); break; }
      const DynIrGlobal *g = &ir->globals[id];
      if (!ctx->global_live[id] || g->foreign || ctx->global_static[id] || g->initializer == DYN_NO_EXPR) continue;
      int32_t address = ssa_global_symbol(s, id);
      if (!value_type(ir, g->type)) {
        ssa_initialize(s, address, g->type, g->initializer, 0);
      } else {
        int32_t second = -1;
        int32_t value = ssa_expr(s, g->initializer, &second, 0);
        ssa_store_value(s, address, g->type, value, second);
      }
    }
    if (s->current != UINT32_MAX) ssa_jump(s, done);
    ssa_seal(s, done);
    s->current = done;
    ssa_return_value(s, -1, -1);
    s->build_value_count = s->value_count;
  }
  p.build_ms += backend_timing(&source->context, &phase);
  ssa_prepare_built(&p, ctx, source, &phase, base, false, true);
  bool saved_trace = ctx->trace_table;
  ctx->trace_table = false;
  int r = ssa_emit_prepared(ctx, source, ir, &f, &p);
  ctx->trace_table = saved_trace;
  return r == SSA_EMITTED;
}

/* Workers also emit, each into a shard, unless the object needs what only
   serial emission records: Windows ARM64 rodata offsets in instruction
   immediates, or loop headers aligned from wherever the function lands
   (optimized code with DWARF, whose entries ssa_aligned_entry leaves
   unaligned). A debug build's stack trace rows and DWARF rows travel with
   the shard, and the driver replays them. DYN_SERIAL_EMISSION=1 keeps emission on the
   driver's thread, for comparison. */
static bool ssa_shards_enabled(const BackendContext *ctx) {
  const char *serial = getenv("DYN_SERIAL_EMISSION");
  return (!ctx->dwarf || ctx->debug_mode) && !ctx->winarm64 && !ctx->rv32 && !ctx->t32 && !(serial && *serial == '1');
}
static unsigned ssa_parallel_workers(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir) {
  if (!ssa_enabled(ctx, source) || ctx->rv32 || ctx->t32 || ctx->optimization_remarks) return 1;
  const char *setting = getenv("DYN_BACKEND_JOBS");
#ifdef _WIN32
  /* Like the frontend pools, Windows stays serial unless asked. */
  long workers = setting && *setting ? strtol(setting, NULL, 10) : 1;
#else
  long workers = setting && *setting ? strtol(setting, NULL, 10) : sysconf(_SC_NPROCESSORS_ONLN);
#endif
  /* Serial emission bounds the speedup at about six workers. Workers that
     emit in shards scale further on large programs: 3874 live functions
     build in 199 ms with 12 instead of 209 with 6. Smaller programs gain
     nothing, and each worker adds its own memory. */
  size_t live = 0;
  for (size_t i = 0; i < ir->function_count; ++i) live += ctx->function_live[i];
  long cap = ssa_shards_enabled(ctx) ? (ctx->debug_mode ? (live >= 256 ? 11 : 8) : (live >= 256 ? 16 : 8)) : (ctx->debug_mode ? 2 : 6);
  if (!(setting && *setting) && workers > cap) workers = cap;
  if (workers < 1) workers = 1;
  if (workers > 64) workers = 64;
  if (ir->function_count < 16) return 1;
  return (unsigned)workers;
}
/* Interned literals are keyed by contents, so equal strings must also share
   a placeholder. */
static bool ssa_literal_canonical(BackendContext *ctx, const DynIrProgram *ir) {
  size_t capacity = 16;
  while (capacity < 2 * ir->string_count) capacity *= 2;
  uint32_t *table = malloc(capacity * sizeof(uint32_t));
  ctx->literal_canonical = malloc((ir->string_count ? ir->string_count : 1) * sizeof(uint32_t));
  if (!table || !ctx->literal_canonical) { free(table); free(ctx->literal_canonical); ctx->literal_canonical = NULL; return false; }
  for (size_t i = 0; i < capacity; ++i) table[i] = UINT32_MAX;
  for (size_t i = 0; i < ir->string_count; ++i) {
    const DynIrString *string = &ir->strings[i];
    size_t j = bytes_hash((const char *)string->data, string->length) & (capacity - 1);
    for (; table[j] != UINT32_MAX; j = (j + 1) & (capacity - 1)) {
      const DynIrString *other = &ir->strings[table[j]];
      if (other->length == string->length && (!string->length || !memcmp(other->data, string->data, string->length))) break;
    }
    if (table[j] == UINT32_MAX) table[j] = (uint32_t)i;
    ctx->literal_canonical[i] = table[j];
  }
  free(table);
  return true;
}
/* A worker's emission context: the driver's fields above its arrays, with
   empty outputs of its own, and placeholder runtime symbols. */
static void ssa_shard_free(BackendContext *shard);
static BackendContext *ssa_shard_new(const BackendContext *ctx) {
  BackendContext *shard = calloc(1, sizeof(*shard));
  SsaShard *pieces = calloc(1, sizeof(*pieces));
  if (!shard || !pieces) { free(shard); free(pieces); return NULL; }
  memcpy(shard, ctx, offsetof(BackendContext, symbol_remap));
  shard->text = shard->rodata = shard->globals_data = shard->constants_data = (Bytes){0};
  shard->constant_relocations = NULL; shard->constant_relocation_count = shard->constant_relocation_capacity = 0;
  shard->relocations = NULL; shard->relocation_capacity = shard->relocation_count = 0;
  shard->strings = NULL; shard->string_capacity = shard->string_count = 0;
  shard->trace_rows = NULL; shard->trace_row_count = shard->trace_row_capacity = shard->trace_row_mark = 0;
  shard->trace_functions = NULL; shard->trace_function_count = shard->trace_function_capacity = 0;
  shard->trace_names = NULL; shard->trace_names_size = shard->trace_names_capacity = 0;
  /* The driver's DWARF pointer stays so code is chosen the same way; only
     the driver writes through it (ssa_shard_dwarf records instead). */
  shard->dwarf_types = NULL; shard->dwarf_type_cap = shard->dwarf_type_count = 0;
  shard->ssa_prepared = NULL; shard->ssa_prepared_count = 0; shard->ssa_pipeline = NULL; shard->ssa_pool = NULL;
  shard->rv_anchor_count = shard->unwind_frame_count = shard->arm_epilogue_count = 0;
  for (unsigned r = 0; r < RUNTIME_COUNT; ++r) shard->runtime_index[r] = SHARD_RUNTIME_SYMBOL + r;
  shard->shard = pieces;
  shard->literal_offsets = ctx->literal_offsets;
  shard->node_capacity = ctx->node_capacity;
  /* The per-symbol inputs are the driver's; these outputs are the shard's. */
  shard->local_offsets = calloc(ctx->local_capacity, sizeof(*shard->local_offsets));
  if (!shard->local_offsets) { ssa_shard_free(shard); return NULL; }
  if (ctx->dwarf) {
    shard->local_scope_begin = calloc(ctx->local_capacity, sizeof(*shard->local_scope_begin));
    shard->local_scope_end = calloc(ctx->local_capacity, sizeof(*shard->local_scope_end));
    if (!shard->local_scope_begin || !shard->local_scope_end) { ssa_shard_free(shard); return NULL; }
  }
  if (ctx->rv64 || ctx->rv32) {
    shard->rv_anchors = calloc(MAX_NODES, sizeof(*shard->rv_anchors));
    if (!shard->rv_anchors) { ssa_shard_free(shard); return NULL; }
  }
  if (ctx->win64 || ctx->winarm64) {
    shard->unwind_frames = calloc(ctx->symbol_capacity, sizeof(*shard->unwind_frames));
    if (!shard->unwind_frames) { ssa_shard_free(shard); return NULL; }
  }
  if (ctx->winarm64) {
    shard->arm_epilogues = calloc(8 * ctx->symbol_capacity, sizeof(*shard->arm_epilogues));
    if (!shard->arm_epilogues) { ssa_shard_free(shard); return NULL; }
  }
  return shard;
}
static void ssa_shard_free(BackendContext *shard) {
  if (!shard) return;
  free(shard->text.data); free(shard->rodata.data); free(shard->relocations);
  free(shard->shard->pieces); free(shard->shard->bytes); free(shard->shard->rows); free(shard->shard->epilogues);
  free(shard->shard->cold_patches);
  free(shard->shard);
  free(shard->local_offsets); free(shard->local_scope_begin); free(shard->local_scope_end);
  free(shard->rv_anchors);
  free(shard->unwind_frames); free(shard->arm_epilogues); free(shard->trace_rows);
  free(shard);
}
typedef struct SsaDispatch {
  size_t place;
  uint32_t weight;
} SsaDispatch;
static int ssa_dispatch_order(const void *x, const void *y) {
  const SsaDispatch *a = x, *b = y;
  if (a->weight != b->weight) return a->weight > b->weight ? -1 : 1;
  return a->place < b->place ? -1 : a->place > b->place ? 1 : 0;
}
static uint32_t ssa_function_weight(const DynIrProgram *ir, const DynIrFunction *f) {
  uint32_t w = f->body_count + f->local_count * 2;
  if ((uint64_t)f->body_start + f->body_count > ir->child_count) return w;
  for (uint32_t k = 0; k < f->body_count; ++k) {
    uint32_t sid = ir->children[f->body_start + k];
    if (sid >= ir->statement_count) continue;
    const DynIrStmt *st = &ir->statements[sid];
    w += st->body_count * 2 + st->else_count * 2 + st->case_arm_count * 6;
  }
  return w;
}
/* Prepares live functions on worker threads. With shards enabled, workers
   steal functions dynamically largest-first without locking and release each
   SsaPrepared right after emission. Without shards, workers stay at most
   `window` ahead of serial emission. */
typedef struct SsaPipeline {
  BackendContext *ctx;
  const DynSource *source;
  const DynIrProgram *ir;
  size_t *functions, count; /* function indexes in emission order */
  size_t *position;          /* by function index: place in functions, or SIZE_MAX */
  size_t *dispatch;          /* sharded mode: heavy functions first, then emission order */
  size_t dispatch_count;     /* number of missed functions to compile */
  size_t heavy_count;        /* prefix of dispatch that runs unthrottled */
  SsaEmitted **emitted;      /* sharded mode: by place, owned until merged */
  atomic_bool *ready;        /* by place */
  FnCache *fn_cache;         /* optional per-function disk cache */
  size_t consumed, window;
  unsigned workers;
  bool sharded;
  bool stop;
  atomic_bool stop_flag;
  atomic_size_t next_job;
  atomic_size_t waiting_place;
  atomic_size_t consumed_atomic;
  atomic_size_t throttled;
  pthread_mutex_t lock;
  pthread_cond_t changed;
  pthread_cond_t throttle_cond;
  pthread_t threads[64]; unsigned started;
  struct SsaWorker { struct SsaPipeline *pipeline; unsigned id; } starts[64];
  unsigned pointer_bits;
  const DynIrProgram *layout_program;
  LayoutEntry *layout_structs;
  uint32_t *layout_offsets;
  /* Per worker, when workers also emit: its shard of the context. */
  BackendContext *shards[64];
} SsaPipeline;
static void ssa_pipeline_work(SsaPipeline *pipeline, unsigned id, unsigned worker_count) {
  SsaPool pool = {0};
  backend_pointer_bits = pipeline->pointer_bits;
  backend_rv_variadic = false;
  backend_winarm_variadic = false;
  layout_program = pipeline->layout_program;
  layout_structs = pipeline->layout_structs;
  layout_offsets = pipeline->layout_offsets;
  if (pipeline->sharded) {
    BackendContext *shard = pipeline->shards[id];
    SsaPrepared *p = malloc(sizeof(*p));
    for (;;) {
      if (atomic_load_explicit(&pipeline->stop_flag, memory_order_relaxed)) break;
      size_t slot = atomic_fetch_add_explicit(&pipeline->next_job, 1, memory_order_relaxed);
      if (slot >= pipeline->dispatch_count) break;
      size_t place = pipeline->dispatch[slot];
      if (worker_count > 1 && pipeline->dispatch_count > 64 &&
          slot >= pipeline->heavy_count &&
          place >= atomic_load_explicit(&pipeline->consumed_atomic, memory_order_acquire) + pipeline->window) {
        pthread_mutex_lock(&pipeline->lock);
        atomic_fetch_add_explicit(&pipeline->throttled, 1, memory_order_relaxed);
        atomic_thread_fence(memory_order_seq_cst);
        while (!atomic_load_explicit(&pipeline->stop_flag, memory_order_relaxed) &&
               place >= atomic_load_explicit(&pipeline->consumed_atomic, memory_order_acquire) + pipeline->window)
          pthread_cond_wait(&pipeline->throttle_cond, &pipeline->lock);
        atomic_fetch_sub_explicit(&pipeline->throttled, 1, memory_order_relaxed);
        pthread_mutex_unlock(&pipeline->lock);
        if (atomic_load_explicit(&pipeline->stop_flag, memory_order_relaxed)) break;
      }
      size_t index = pipeline->functions[place];
      const DynIrFunction *fn = &pipeline->ir->functions[index];
      SsaEmitted *m = NULL;
      if (p) {
        ssa_prepare(p, pipeline->ctx, pipeline->source, pipeline->ir, fn, true, &pool);
        ssa_shard_emit(shard, pipeline->source, pipeline->ir, fn, p, &pool);
        m = p->emitted;
      }
      pipeline->emitted[place] = m;
      atomic_store_explicit(&pipeline->ready[place], true, memory_order_release);
      atomic_thread_fence(memory_order_seq_cst);
      if (atomic_load_explicit(&pipeline->waiting_place, memory_order_relaxed) == place) {
        pthread_mutex_lock(&pipeline->lock);
        pthread_cond_signal(&pipeline->changed);
        pthread_mutex_unlock(&pipeline->lock);
      }
    }
    free(p);
    ssa_pool_drain(&pool);
    return;
  }
  pthread_mutex_lock(&pipeline->lock);
  for (size_t place = id;; place += worker_count) {
    while (!pipeline->stop && place < pipeline->count && place >= pipeline->consumed + pipeline->window)
      pthread_cond_wait(&pipeline->changed, &pipeline->lock);
    if (pipeline->stop || place >= pipeline->count) break;
    pthread_mutex_unlock(&pipeline->lock);
    size_t index = pipeline->functions[place];
    /* Allocated here, not up front: each holds fixed per-function arrays,
       so only the window's worth is live at once. */
    SsaPrepared *p = malloc(sizeof(*p));
    if (p) ssa_prepare(p, pipeline->ctx, pipeline->source, pipeline->ir, &pipeline->ir->functions[index], true, &pool);
    pthread_mutex_lock(&pipeline->lock);
    pipeline->ctx->ssa_prepared[index] = p;
    atomic_store_explicit(&pipeline->ready[place], true, memory_order_release);
    pthread_cond_broadcast(&pipeline->changed);
  }
  pthread_mutex_unlock(&pipeline->lock);
  ssa_pool_drain(&pool);
}
static void *ssa_pipeline_worker(void *argument) {
  const struct SsaWorker *start = argument;
  ssa_pipeline_work(start->pipeline, start->id, start->pipeline->workers);
  return NULL;
}
static void ssa_pipeline_signal_stop(SsaPipeline *pipeline) {
  if (!pipeline) return;
  atomic_store_explicit(&pipeline->stop_flag, true, memory_order_relaxed);
  pthread_mutex_lock(&pipeline->lock);
  pipeline->stop = true;
  pthread_cond_broadcast(&pipeline->changed);
  pthread_cond_broadcast(&pipeline->throttle_cond);
  pthread_mutex_unlock(&pipeline->lock);
}
void ssa_pipeline_stop(BackendContext *ctx) {
  if (ctx->ssa_pool) {
    ssa_pool_drain(ctx->ssa_pool);
    free(ctx->ssa_pool);
    ctx->ssa_pool = NULL;
  }
  SsaPipeline *pipeline = ctx->ssa_pipeline;
  if (!pipeline) return;
  atomic_store_explicit(&pipeline->stop_flag, true, memory_order_relaxed);
  pthread_mutex_lock(&pipeline->lock);
  pipeline->stop = true;
  pthread_cond_broadcast(&pipeline->changed);
  pthread_cond_broadcast(&pipeline->throttle_cond);
  pthread_mutex_unlock(&pipeline->lock);
  for (unsigned i = 0; i < pipeline->started; ++i) pthread_join(pipeline->threads[i], NULL);
  /* Whatever emission did not consume. */
  for (size_t i = 0; i < pipeline->count; ++i) {
    bool ready = atomic_load_explicit(&pipeline->ready[i], memory_order_acquire);
    if (pipeline->emitted && ready && pipeline->emitted[i]) {
      ssa_emitted_free(pipeline->emitted[i]);
      pipeline->emitted[i] = NULL;
    }
    SsaPrepared *p = ctx->ssa_prepared[pipeline->functions[i]];
    if (!p) continue;
    if (ready && !p->used) ssa_prepared_free(p);
    if (ready) ssa_emitted_free(p->emitted);
    free(p);
    ctx->ssa_prepared[pipeline->functions[i]] = NULL;
  }
  pthread_mutex_destroy(&pipeline->lock);
  pthread_cond_destroy(&pipeline->changed);
  pthread_cond_destroy(&pipeline->throttle_cond);
  for (unsigned i = 0; i < 64; ++i) ssa_shard_free(pipeline->shards[i]);
  fn_cache_free(pipeline->fn_cache);
  free(pipeline->functions); free(pipeline->position); free(pipeline->dispatch); free(pipeline->emitted); free(pipeline->ready);
  free(pipeline);
  ctx->ssa_pipeline = NULL;
  free(ctx->ssa_prepared); free(ctx->literal_canonical);
  ctx->ssa_prepared = NULL; ctx->ssa_prepared_count = 0; ctx->literal_canonical = NULL;
}
/* Prepares the pipeline structure without starting threads yet. Returns the
   worker count if ready for pooled or dedicated threads, or 0 for serial. */
static unsigned ssa_pipeline_start(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir) {
  if (!ctx->debug_mode && !ctx->region_queries_live)
    ctx->region_queries_live = ssa_compute_region_queries_live(ir);
  /* The emitting thread's pool, for functions it prepares itself. */
  ctx->ssa_pool = calloc(1, sizeof(SsaPool));
  unsigned workers = ssa_parallel_workers(ctx, source, ir);
  if (workers < 2) return 0;
  SsaPipeline *pipeline = calloc(1, sizeof(*pipeline));
  ctx->ssa_prepared = calloc(ir->function_count, sizeof(*ctx->ssa_prepared));
  if (!pipeline || !ctx->ssa_prepared) { free(pipeline); free(ctx->ssa_prepared); ctx->ssa_prepared = NULL; return 0; }
  ctx->ssa_prepared_count = ir->function_count;
  *pipeline = (SsaPipeline){.ctx = ctx, .source = source, .ir = ir, .pointer_bits = backend_pointer_bits,
                            .layout_program = layout_program, .layout_structs = layout_structs,
                            .layout_offsets = layout_offsets, .window = 4 * (size_t)workers};
  atomic_init(&pipeline->stop_flag, false);
  atomic_init(&pipeline->next_job, 0);
  atomic_init(&pipeline->waiting_place, SIZE_MAX);
  atomic_init(&pipeline->consumed_atomic, 0);
  atomic_init(&pipeline->throttled, 0);
  pipeline->functions = malloc(ir->function_count * sizeof(size_t));
  pipeline->position = malloc(ir->function_count * sizeof(size_t));
  pipeline->ready = calloc(ir->function_count, sizeof(*pipeline->ready));
  bool ok = pipeline->functions && pipeline->position && pipeline->ready && ssa_literal_canonical(ctx, ir) &&
            !pthread_mutex_init(&pipeline->lock, NULL);
  if (ok && pthread_cond_init(&pipeline->changed, NULL)) { pthread_mutex_destroy(&pipeline->lock); ok = false; }
  if (ok && pthread_cond_init(&pipeline->throttle_cond, NULL)) {
    pthread_cond_destroy(&pipeline->changed); pthread_mutex_destroy(&pipeline->lock); ok = false;
  }

  for (size_t i = 0; ok && i < ir->function_count; ++i) pipeline->position[i] = SIZE_MAX;
  for (size_t ord = 0; ok && ord < ctx->function_order_count; ++ord) {
    size_t i = ctx->function_order[ord];
    const DynIrFunction *f = &ir->functions[i];
    if (!ctx->function_live[i] || f->foreign || f->generic) continue;
    pipeline->position[i] = pipeline->count;
    pipeline->functions[pipeline->count++] = i;
  }
  for (size_t i = 0; ok && i < pipeline->count; ++i) atomic_init(&pipeline->ready[i], false);
  if (!ok) {
    free(ctx->ssa_prepared); free(ctx->literal_canonical);
    ctx->ssa_prepared = NULL; ctx->ssa_prepared_count = 0; ctx->literal_canonical = NULL;
    free(pipeline->functions); free(pipeline->position); free(pipeline->ready); free(pipeline);
    return 0;
  }
  ctx->ssa_pipeline = pipeline;
  pipeline->workers = workers;
  if (ssa_shards_enabled(ctx) && pipeline->count) {
    pipeline->emitted = calloc(pipeline->count, sizeof(*pipeline->emitted));
    if (pipeline->emitted) {
      pipeline->fn_cache = fn_cache_open(ctx, source, ir, pipeline->functions, pipeline->count,
                                         pipeline->emitted, pipeline->ready);
      size_t miss_count = 0;
      for (size_t i = 0; i < pipeline->count; ++i)
        if (!atomic_load_explicit(&pipeline->ready[i], memory_order_relaxed)) ++miss_count;
      pipeline->dispatch_count = miss_count;
      unsigned active_workers = workers;
      if (miss_count < active_workers) active_workers = (unsigned)miss_count;
      pipeline->workers = active_workers;
      bool shards_ok = true;
      for (unsigned w = 0; w < active_workers; ++w)
        if (!(pipeline->shards[w] = ssa_shard_new(ctx))) {
          for (unsigned k = 0; k < w; ++k) { ssa_shard_free(pipeline->shards[k]); pipeline->shards[k] = NULL; }
          shards_ok = false;
          break;
        }
      if (shards_ok && miss_count == 0) {
        pipeline->sharded = true;
      } else if (shards_ok) {
        SsaDispatch *order = malloc(miss_count * sizeof(*order));
        bool *is_heavy = calloc(pipeline->count, sizeof(bool));
        pipeline->dispatch = malloc(miss_count * sizeof(size_t));
        if (order && is_heavy && pipeline->dispatch) {
          size_t m = 0;
          for (size_t i = 0; i < pipeline->count; ++i) {
            if (atomic_load_explicit(&pipeline->ready[i], memory_order_relaxed)) continue;
            order[m++] = (SsaDispatch){i, ssa_function_weight(ir, &ir->functions[pipeline->functions[i]])};
          }
          qsort(order, miss_count, sizeof(*order), ssa_dispatch_order);
          size_t max_heavy = miss_count < 128 ? miss_count : 128;
          size_t heavy = 0;
          while (heavy < max_heavy && order[heavy].weight >= 64) {
            pipeline->dispatch[heavy] = order[heavy].place;
            is_heavy[order[heavy].place] = true;
            ++heavy;
          }
          pipeline->heavy_count = heavy;
          size_t at = heavy;
          for (size_t i = 0; i < pipeline->count; ++i) {
            if (atomic_load_explicit(&pipeline->ready[i], memory_order_relaxed)) continue;
            if (!is_heavy[i]) pipeline->dispatch[at++] = i;
          }
          pipeline->window = 32 * (size_t)(active_workers ? active_workers : 1);
          pipeline->sharded = true;
        } else {
          free(pipeline->dispatch);
          pipeline->dispatch = NULL;
          for (unsigned w = 0; w < active_workers; ++w) { ssa_shard_free(pipeline->shards[w]); pipeline->shards[w] = NULL; }
        }
        free(is_heavy);
        free(order);
      }
      if (!pipeline->sharded) {
        for (size_t i = 0; i < pipeline->count; ++i) {
          ssa_emitted_free(pipeline->emitted[i]);
          pipeline->emitted[i] = NULL;
          atomic_store_explicit(&pipeline->ready[i], false, memory_order_relaxed);
        }
        free(pipeline->emitted);
        pipeline->emitted = NULL;
        fn_cache_free(pipeline->fn_cache);
        pipeline->fn_cache = NULL;
        pipeline->workers = workers;
      }
    }
  }
  return pipeline->workers;
}
typedef struct {
  BackendContext *ctx;
  SsaDriverLoopFn drive;
  void *arg;
  bool ok;
} SsaPoolRun;
static void ssa_pipeline_pool_fn(void *raw, unsigned id, unsigned total) {
  SsaPoolRun *run = raw;
  if (id > 0) {
    ssa_pipeline_work(run->ctx->ssa_pipeline, id - 1, total - 1);
    return;
  }
  if (total < 2) {
    /* Pool was busy (reentrant emission): drop pipeline and prepare serially. */
    SsaPool *saved = run->ctx->ssa_pool;
    run->ctx->ssa_pool = NULL;
    ssa_pipeline_stop(run->ctx);
    run->ctx->ssa_pool = saved;
  }
  run->ok = run->drive(run->arg);
  if (total >= 2) ssa_pipeline_signal_stop(run->ctx->ssa_pipeline);
}
bool ssa_pipeline_run(BackendContext *ctx, const DynSource *source, const DynIrProgram *ir,
                             SsaDriverLoopFn drive, void *arg) {
  unsigned workers = ssa_pipeline_start(ctx, source, ir);
  SsaPipeline *pipeline = ctx->ssa_pipeline;
  bool ok = false;
  if (workers == 0) {
    /* Either serial mode, or 100% FnCache hit with all functions already ready. */
    ok = drive(arg);
  } else if (workers == 1 && pipeline && pipeline->sharded) {
    /* Only 1 missed function: compile it in-place on this thread before merging, avoiding pool launch overhead. */
    ssa_pipeline_work(pipeline, 0, 1);
    ok = drive(arg);
  } else if (workers < 2) {
    ok = drive(arg);
  } else if (workers <= 16) {
    SsaPoolRun run = {.ctx = ctx, .drive = drive, .arg = arg, .ok = false};
    dyn_pool_run(ssa_pipeline_pool_fn, &run, workers + 1);
    ok = run.ok;
  } else {
    for (; pipeline->started < workers; ++pipeline->started) {
      pipeline->starts[pipeline->started] = (struct SsaWorker){pipeline, pipeline->started};
      if (pthread_create(&pipeline->threads[pipeline->started], NULL, ssa_pipeline_worker, &pipeline->starts[pipeline->started])) break;
    }
    if (pipeline->started < workers && (!pipeline->sharded || !pipeline->started)) {
      SsaPool *pool = ctx->ssa_pool;
      ctx->ssa_pool = NULL;
      ssa_pipeline_stop(ctx);
      ctx->ssa_pool = pool;
    }
    ok = drive(arg);
  }
  if (ok && ctx->ssa_pipeline && ctx->ssa_pipeline->fn_cache &&
      !ctx->text.failed && !ctx->rodata.failed && !ctx->relocation_failed)
    fn_cache_flush(ctx->ssa_pipeline->fn_cache);
  return ok;
}
static SsaEmitted *ssa_pipeline_emitted(BackendContext *ctx, size_t index) {
  SsaPipeline *pipeline = ctx->ssa_pipeline;
  if (!pipeline || !pipeline->sharded || index >= ctx->ssa_prepared_count || pipeline->position[index] == SIZE_MAX)
    return NULL;
  return pipeline->emitted[pipeline->position[index]];
}
/* Waits until function `index` is prepared, if it is in the pipeline. */
void ssa_pipeline_wait(BackendContext *ctx, size_t index) {
  SsaPipeline *pipeline = ctx->ssa_pipeline;
  if (!pipeline || index >= ctx->ssa_prepared_count || pipeline->position[index] == SIZE_MAX) return;
  size_t place = pipeline->position[index];
  if (pipeline->sharded) {
    if (atomic_load_explicit(&pipeline->ready[place], memory_order_acquire)) return;
    pthread_mutex_lock(&pipeline->lock);
    atomic_store_explicit(&pipeline->waiting_place, place, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    while (!atomic_load_explicit(&pipeline->ready[place], memory_order_acquire))
      pthread_cond_wait(&pipeline->changed, &pipeline->lock);
    atomic_store_explicit(&pipeline->waiting_place, SIZE_MAX, memory_order_relaxed);
    pthread_mutex_unlock(&pipeline->lock);
    return;
  }
  pthread_mutex_lock(&pipeline->lock);
  while (!atomic_load_explicit(&pipeline->ready[place], memory_order_acquire))
    pthread_cond_wait(&pipeline->changed, &pipeline->lock);
  pthread_mutex_unlock(&pipeline->lock);
}
/* Emission of function `index` is over: release its preparation and let
   the workers move the window forward. */
void ssa_pipeline_done(BackendContext *ctx, size_t index) {
  SsaPipeline *pipeline = ctx->ssa_pipeline;
  if (!pipeline || index >= ctx->ssa_prepared_count || pipeline->position[index] == SIZE_MAX) return;
  if (pipeline->sharded) {
    size_t place = pipeline->position[index];
    if (pipeline->fn_cache && pipeline->emitted[place])
      fn_cache_record_emitted(pipeline->fn_cache, place, pipeline->emitted[place]);
    ssa_emitted_free(pipeline->emitted[place]);
    pipeline->emitted[place] = NULL;
    atomic_store_explicit(&pipeline->consumed_atomic, place + 1, memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&pipeline->throttled, memory_order_relaxed) > 0) {
      pthread_mutex_lock(&pipeline->lock);
      pthread_cond_signal(&pipeline->throttle_cond);
      pthread_mutex_unlock(&pipeline->lock);
    }
    return;
  }
  SsaPrepared *p = ctx->ssa_prepared[index];
  if (p && !p->used) ssa_prepared_free(p);
  if (p) ssa_emitted_free(p->emitted);
  free(p);
  ctx->ssa_prepared[index] = NULL;
  pthread_mutex_lock(&pipeline->lock);
  pipeline->consumed = pipeline->position[index] + 1;
  pthread_cond_broadcast(&pipeline->changed);
  pthread_mutex_unlock(&pipeline->lock);
}
