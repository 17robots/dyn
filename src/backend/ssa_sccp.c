#include "ssa_internal.h"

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
  if (v->op == SO_NEG || v->op == SO_NOT || v->op == SO_BSWAP || v->op == SO_BITOP || v->op == SO_EXT) {
    if (v->a < 0 || (uint32_t)v->a >= st->vc) { sccp_set(st, id, SCCP_OVERDEF, 0); return; }
    uint8_t la = st->lat[v->a];
    if (la == SCCP_TOP) return;
    if (la == SCCP_OVERDEF) { sccp_set(st, id, SCCP_OVERDEF, 0); return; }
    uint64_t x = st->cval[v->a], r = 0;
    if (v->op == SO_NEG) r = 0 - x;
    else if (v->op == SO_NOT) r = ~x;
    else if (v->op == SO_BSWAP) r = ssa_aux(s, v) == 64 ? __builtin_bswap64(x) : (uint64_t)__builtin_bswap32((uint32_t)x);
    else if (v->op == SO_BITOP) {
      uint32_t kind = (uint32_t)ssa_aux(s, v);
      unsigned bw = (unsigned)ssa_aux2(s, v);
      uint64_t mx = bw < 64 ? (x & ((UINT64_C(1) << bw) - 1)) : x;
      if (kind == DYN_MATH_INTRINSIC_CLZ) r = mx ? (uint64_t)(__builtin_clzll(mx) - (64 - (int)bw)) : (uint64_t)bw;
      else if (kind == DYN_MATH_INTRINSIC_CTZ) r = mx ? (uint64_t)__builtin_ctzll(mx) : (uint64_t)bw;
      else r = (uint64_t)__builtin_popcountll(mx);
    } else r = ssa_extend(x, (unsigned)ssa_aux(s, v), ssa_aux2(s, v) != 0);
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
