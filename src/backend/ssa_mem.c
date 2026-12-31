#include "ssa_internal.h"

/* ---- Frame memory forwarding ----

   Struct literals, call results and by-value parameters live in frame
   regions. A region whose address never escapes is touched only by loads,
   stores, copies and zeroing at known offsets. Within a block a load from
   such a region takes the value last stored to the same bytes, a copy out of
   a fully known region becomes plain stores to the destination, and stores to
   a region nobody reads are removed. Go's compiler gets the same effect by
   decomposing small structs into SSA values (decompose.go). */
enum { SSA_TRACKED = 64, SSA_UNKNOWN = -1, SSA_ZERO = -2 };
enum { REGION_ESCAPED = SSA_REGION_ESCAPED, REGION_READ = SSA_REGION_READ, REGION_SIMD = SSA_REGION_SIMD };
typedef struct { int32_t value; uint32_t offset, width; int64_t type; } SsaKnown;
/* Frame offset an address points at, through copies and constant LEAs. */
static bool ssa_frame_offset_slow(Ssa *s, int32_t id, int64_t *offset) {
  int64_t disp = 0;
  for (unsigned depth = 0; id >= 0 && depth < 16; ++depth) {
    SsaValue *v = &s->values[id];
    if (v->op == SO_COPY) id = v->a;
    else if (v->op == SO_LEA && v->b < 0) { disp += ssa_aux(s, v); id = v->a; }
    else if (v->op == SO_FRAME) { *offset = (int32_t)ssa_aux(s, v) + disp; return true; }
    else return false;
  }
  return false;
}
bool ssa_frame_offset(Ssa *s, int32_t id, int64_t *offset) {
  if (id < 0) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_FRAME) { *offset = (int32_t)ssa_aux(s, v); return true; }
  if (v->op != SO_LEA && v->op != SO_COPY) return false;
  return ssa_frame_offset_slow(s, id, offset);
}
/* Eliminate SO_ZEROMEM of a small frame object when subsequent stores in the
   same basic block completely overwrite every byte before any read. */
bool ssa_dead_zeromem(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  bool any_small = false;
  if (s->has_zeromem) {
  /* Pass 1: eliminate redundant nested SO_ZEROMEMs and zero-constant SO_STOREs
     subsumed by an earlier SO_ZEROMEM in the same block (e.g. error-union +
     struct-literal double-zeroing in `return FrameResult{ ... }`), and split
     large SO_ZEROMEMs around an overwriting SO_COPYMEM (>= 64 B) with no
     intervening read of the overwritten range. */
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    for (int32_t zid = block->first_val; zid >= 0 && !s->failed; zid = s->val_links[zid].next) {
      SsaValue *z = &s->values[zid];
      if (z->dead || z->op != SO_ZEROMEM || ssa_aux(s, z) <= 0) continue;
      int64_t zoff = 0;
      bool zexact = false;
      int32_t zroot = ssa_ptr_root_off(s, z->a, &zoff, &zexact);
      if (zroot < 0 || !zexact) continue;
      uint8_t zrop = s->values[zroot].op;
      if (zrop != SO_FRAME && zrop != SO_PARAM) continue;
      int64_t zsize = ssa_aux(s, z);
      if (zsize <= 64) any_small = true;
      int64_t clo = zoff, chi = zoff + zsize;
      /* Sub-pass 1a: kill subsumed SO_ZEROMEMs and zero SO_STOREs. */
      for (int32_t uid = s->val_links[zid].next; uid >= 0 && clo < chi; uid = s->val_links[uid].next) {
        SsaValue *u = &s->values[uid];
        if (u->dead) continue;
        if (u->op == SO_ZEROMEM && ssa_aux(s, u) > 0) {
          int64_t uoff = 0; bool uex = false;
          int32_t ur = ssa_ptr_root_off(s, u->a, &uoff, &uex);
          if (ur == zroot && uex && uoff >= clo && uoff + ssa_aux(s, u) <= chi) {
            u->dead = true; u->effect = false; changed = true;
            continue;
          }
          if (ur >= 0 && uex && ((s->values[ur].op == SO_FRAME && zrop == SO_PARAM) ||
                                 (s->values[ur].op == SO_PARAM && zrop == SO_FRAME) ||
                                 (ur == zroot && (uoff + ssa_aux(s, u) <= clo || uoff >= chi))))
            continue;
          break;
        }
        if (u->op == SO_STORE) {
          int64_t uoff = 0, ioff = 0; bool uex = false;
          unsigned uw = (unsigned)((ssa_aux2(s, u) & 0xff) / 8);
          bool idx_ok = u->b < 0;
          if (!idx_ok) {
            uint64_t ic = 0;
            if (ssa_is_const(s, u->b, &ic)) { ioff = (int64_t)ic * u->scale; idx_ok = true; }
          }
          int32_t ur = idx_ok ? ssa_ptr_root_off(s, u->a, &uoff, &uex) : -1;
          if (ur == zroot && uex && uw > 0) {
            int64_t pos = uoff + ssa_aux(s, u) + ioff;
            if (pos + (int64_t)uw <= clo || pos >= chi) continue;
            uint64_t cv = 0;
            if (!(ssa_aux2(s, u) >> 9 & 1) && u->c >= 0 && s->values[u->c].cls == SC_INT &&
                ssa_is_const(s, u->c, &cv) && cv == 0 && pos >= clo && pos + (int64_t)uw <= chi) {
              u->dead = true; u->effect = false; changed = true;
              continue;
            }
            if (pos <= clo && pos + (int64_t)uw > clo) { clo = pos + (int64_t)uw; continue; }
            if (pos < chi && pos + (int64_t)uw >= chi) { chi = pos; continue; }
            break;
          }
          if (ur >= 0 && uex && ((s->values[ur].op == SO_FRAME && zrop == SO_PARAM) ||
                                 (s->values[ur].op == SO_PARAM && zrop == SO_FRAME)))
            continue;
          break;
        }
        if (u->op == SO_LOAD || ssa_pure(s, u) || u->op == SO_CHECK || u->op == SO_CHECK_SHL ||
            u->op == SO_ADDO || u->op == SO_SUBO || u->op == SO_MULO || u->op == SO_DIV || u->op == SO_REM)
          continue;
        break;
      }
      /* Sub-pass 1b: if a large SO_ZEROMEM (> 64 B) is followed by a large
         SO_COPYMEM (>= 64 B) overwriting a middle/head/tail slice of it with
         no intervening read of that slice, split the zero around the copy. */
      z = &s->values[zid];
      if (!z->dead && zsize > 64) {
        for (int32_t uid = s->val_links[zid].next; uid >= 0; uid = s->val_links[uid].next) {
          SsaValue *u = &s->values[uid];
          if (u->dead) continue;
          if (u->op == SO_COPYMEM && ssa_aux(s, u) >= 64) {
            int64_t doff = 0, soff = 0; bool dex = false, sex = false;
            int32_t dr = ssa_ptr_root_off(s, u->a, &doff, &dex);
            int32_t sr = ssa_ptr_root_off(s, u->b, &soff, &sex);
            bool src_disjoint = sr >= 0 && sex &&
                ((s->values[sr].op == SO_FRAME && zrop == SO_PARAM) ||
                 (s->values[sr].op == SO_PARAM && zrop == SO_FRAME) ||
                 (sr == zroot && (soff + ssa_aux(s, u) <= zoff || soff >= zoff + zsize)));
            if (dr == zroot && dex && src_disjoint && doff >= zoff && doff + ssa_aux(s, u) <= zoff + zsize) {
              int64_t pre = doff - zoff;
              int64_t suf_off = doff + ssa_aux(s, u);
              int64_t suf = (zoff + zsize) - suf_off;
              if (pre == 0 && suf == 0) {
                z->dead = true; z->effect = false; changed = true;
              } else if (pre > 0 && suf == 0) {
                ssa_set_aux(s, z, pre); changed = true;
                if (pre <= 64) any_small = true;
              } else if (pre == 0 && suf > 0) {
                int32_t addr = ssa_value(s, b, SO_LEA, SC_INT, z->a, -1, -1, suf_off - zoff, 0);
                if (!s->failed) {
                  s->values[addr].scale = 1;
                  s->values[zid].a = addr;
                  ssa_set_aux(s, &s->values[zid], suf);
                  ssa_block_insert_before(s, b, zid, (uint32_t)addr);
                  changed = true;
                  if (suf <= 64) any_small = true;
                }
              } else {
                /* Both prefix and suffix remain: shrink z to prefix and insert
                   suffix SO_ZEROMEM right after z (before any subsequent stores). */
                int32_t base_a = z->a;
                ssa_set_aux(s, z, pre);
                int32_t addr = ssa_value(s, b, SO_LEA, SC_INT, base_a, -1, -1, suf_off - zoff, 0);
                int32_t sz2 = s->failed ? -1 : ssa_value(s, b, SO_ZEROMEM, SC_NONE, addr, -1, -1, suf, 0);
                if (!s->failed && sz2 >= 0) {
                  s->values[addr].scale = 1;
                  s->values[sz2].effect = true;
                  ssa_block_insert_after(s, b, zid, (uint32_t)addr);
                  ssa_block_insert_after(s, b, addr, (uint32_t)sz2);
                  changed = true;
                  if (pre <= 64 || suf <= 64) any_small = true;
                }
              }
              block = &s->blocks[b];
              break;
            }
            break;
          }
          if (u->op == SO_STORE) {
            int64_t uoff = 0; bool uex = false;
            int32_t ur = u->b < 0 ? ssa_ptr_root_off(s, u->a, &uoff, &uex) : -1;
            if (ur == zroot && uex) continue;
            if (ur >= 0 && uex && ((s->values[ur].op == SO_FRAME && zrop == SO_PARAM) ||
                                   (s->values[ur].op == SO_PARAM && zrop == SO_FRAME)))
              continue;
            break;
          }
          if (u->op == SO_LOAD) {
            int64_t loff = 0; bool lex = false;
            unsigned lw = (unsigned)((ssa_aux2(s, u) & 0xff) / 8);
            int32_t lr = u->b < 0 ? ssa_ptr_root_off(s, u->a, &loff, &lex) : -1;
            if (lr >= 0 && lex &&
                ((lr == zroot && (loff + ssa_aux(s, u) + (int64_t)lw <= zoff || loff + ssa_aux(s, u) >= zoff + zsize)) ||
                 (s->values[lr].op == SO_FRAME && zrop == SO_PARAM) ||
                 (s->values[lr].op == SO_PARAM && zrop == SO_FRAME)))
              continue;
            break;
          }
          if (ssa_pure(s, u) || u->op == SO_CHECK || u->op == SO_CHECK_SHL || u->op == SO_ADDO ||
              u->op == SO_SUBO || u->op == SO_MULO || u->op == SO_DIV || u->op == SO_REM)
            continue;
          break;
        }
      }
    }
  }
  if (any_small) {
  /* Pass 2: delete small SO_ZEROMEMs (<= 64 B) completely covered by stores,
     and trim leading/trailing overwritten bytes on any remaining <= 64 B zero. */
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    for (int32_t zid = block->first_val; zid >= 0 && !s->failed; zid = s->val_links[zid].next) {
      SsaValue *v = &s->values[zid];
      if (v->dead || v->op != SO_ZEROMEM || ssa_aux(s, v) <= 0 || ssa_aux(s, v) > 64) continue;
      int64_t zoff = 0; bool zex = false;
      int32_t zroot = ssa_ptr_root_off(s, v->a, &zoff, &zex);
      if (zroot < 0 || !zex) continue;
      uint8_t zrop = s->values[zroot].op;
      if (zrop != SO_FRAME && zrop != SO_PARAM) continue;
      int64_t zsize = ssa_aux(s, v);
      uint64_t full = zsize == 64 ? ~UINT64_C(0) : ((UINT64_C(1) << (unsigned)zsize) - 1);
      uint64_t covered = 0;
      for (int32_t uid = s->val_links[zid].next; uid >= 0; uid = s->val_links[uid].next) {
        SsaValue *u = &s->values[uid];
        if (u->dead) continue;
        if (u->op == SO_STORE) {
          int64_t soff = 0, idx_off = 0; bool sex = false;
          unsigned w = (unsigned)((ssa_aux2(s, u) & 0xff) / 8);
          bool idx_ok = u->b < 0;
          if (!idx_ok) {
            uint64_t ic = 0;
            if (ssa_is_const(s, u->b, &ic)) { idx_off = (int64_t)ic * u->scale; idx_ok = true; }
          }
          int32_t sr = idx_ok ? ssa_ptr_root_off(s, u->a, &soff, &sex) : -1;
          if (sr == zroot && sex && w > 0 && w <= 8) {
            int64_t pos = soff + ssa_aux(s, u) + idx_off;
            if (pos >= zoff && pos + (int64_t)w <= zoff + zsize) {
              uint64_t mask = (w == 8 ? UINT64_C(0xff) : ((UINT64_C(1) << w) - 1)) << (unsigned)(pos - zoff);
              covered |= mask;
              if (covered == full) { v->dead = true; v->effect = false; changed = true; break; }
            }
          }
          continue;
        }
        if (u->op == SO_LOAD) {
          int64_t loff = 0; bool lex = false;
          unsigned lw = (unsigned)((ssa_aux2(s, u) & 0xff) / 8);
          int32_t lr = u->b < 0 ? ssa_ptr_root_off(s, u->a, &loff, &lex) : -1;
          if (lr == zroot && lex && lw > 0) {
            int64_t lpos = loff + ssa_aux(s, u);
            if (lpos + (int64_t)lw <= zoff || lpos >= zoff + zsize) continue;
            if (lpos >= zoff && lpos + (int64_t)lw <= zoff + zsize) {
              uint64_t lmask = (lw == 8 ? UINT64_C(0xff) : ((UINT64_C(1) << lw) - 1)) << (unsigned)(lpos - zoff);
              if ((covered & lmask) == lmask) continue;
            }
            break;
          }
          if (lr >= 0 && lex &&
              ((s->values[lr].op == SO_PARAM && zrop == SO_FRAME) ||
               (s->values[lr].op == SO_FRAME && zrop == SO_PARAM) ||
               (s->values[lr].op == SO_SYMBOL && ssa_aux2(s, &s->values[lr]) == SYM_GLOBAL)))
            continue;
          break;
        }
        if (u->op == SO_COPYMEM) {
          /* A disjoint copy (e.g. frame -> sret at another offset) does not touch z. */
          int64_t doff = 0, soff = 0; bool dex = false, sex = false;
          int32_t dr = ssa_ptr_root_off(s, u->a, &doff, &dex);
          int32_t sr = ssa_ptr_root_off(s, u->b, &soff, &sex);
          bool src_ok = sr >= 0 && sex &&
              ((s->values[sr].op == SO_FRAME && zrop == SO_PARAM) ||
               (s->values[sr].op == SO_PARAM && zrop == SO_FRAME) ||
               (sr == zroot && (soff + ssa_aux(s, u) <= zoff || soff >= zoff + zsize)));
          bool dst_ok = dr >= 0 && dex &&
              ((s->values[dr].op == SO_FRAME && zrop == SO_PARAM) ||
               (s->values[dr].op == SO_PARAM && zrop == SO_FRAME) ||
               (dr == zroot && (doff + ssa_aux(s, u) <= zoff || doff >= zoff + zsize)));
          if (src_ok && dst_ok) continue;
          break;
        }
        if (ssa_pure(s, u) || u->op == SO_CHECK || u->op == SO_CHECK_SHL || u->op == SO_ADDO || u->op == SO_SUBO ||
            u->op == SO_MULO || u->op == SO_DIV || u->op == SO_REM)
          continue;
        break;
      }
      v = &s->values[zid];
      if (!v->dead && covered) {
        uint64_t rem = full & ~covered;
        unsigned lead = 0, trail = (unsigned)zsize;
        while (lead < (unsigned)zsize && !((rem >> lead) & 1)) ++lead;
        while (trail > lead && !((rem >> (trail - 1)) & 1)) --trail;
        if (trail < (unsigned)zsize) { ssa_set_aux(s, v, (int64_t)trail); changed = true; }
        if (lead >= 8 && lead < trail) {
          int32_t base_a = v->a;
          int64_t disp = (int64_t)lead;
          if (base_a >= 0 && s->values[base_a].op == SO_LEA && s->values[base_a].b < 0 &&
              ssa_aux(s, &s->values[base_a]) + disp == (int32_t)(ssa_aux(s, &s->values[base_a]) + disp)) {
            disp += ssa_aux(s, &s->values[base_a]);
            base_a = s->values[base_a].a;
          }
          int32_t addr = ssa_value(s, b, SO_LEA, SC_INT, base_a, -1, -1, disp, 0);
          if (!s->failed) {
            s->values[addr].scale = 1;
            s->values[zid].a = addr;
            ssa_set_aux(s, &s->values[zid], (int64_t)(trail - lead));
            ssa_block_insert_before(s, b, zid, (uint32_t)addr);
            block = &s->blocks[b];
            changed = true;
          }
        }
      }
    }
  }
  } /* any_small */
  } /* s->has_zeromem */
  /* Pass 3: eliminate dead SO_STORE / SO_ZEROMEM / SO_COPYMEM writes to frame
     regions that are never read and whose addresses never escape. */
  if (s->region_count && !s->failed) {
    SsaMark dmark = ssa_mark(s);
    uint8_t *reg_used = ssa_temp_zero(s, s->region_count);
    int32_t *val_reg = ssa_temp(s, ((size_t)s->value_count + 1) * sizeof(int32_t));
    if (reg_used && val_reg) {
      for (uint32_t v_i = 0; v_i <= s->value_count; ++v_i) val_reg[v_i] = -1;
      if (s->return_slot != UINT32_MAX) {
        int32_t rr = ssa_region(s, (int32_t)s->return_slot);
        if (rr >= 0) reg_used[rr] = 1;
      }
      if (s->has_canary) {
        int32_t cr = ssa_region(s, (int32_t)s->canary_offset);
        if (cr >= 0) reg_used[cr] = 1;
      }
      for (uint32_t i = 0; i < n; ++i) {
        SsaBlock *block = &s->blocks[order[i]];
        SSA_FOR_VAL(s, block, id) {
          const SsaValue *u = &s->values[id];
          if (u->dead) continue;
          if (u->op == SO_FRAME) {
            val_reg[id] = ssa_region(s, ssa_aux(s, u));
          } else if (u->op == SO_COPY && u->a >= 0) {
            val_reg[id] = val_reg[u->a];
          } else if (u->op == SO_LEA && u->a >= 0 && val_reg[u->a] >= 0) {
            val_reg[id] = val_reg[u->a];
          } else if ((u->op == SO_ADD || u->op == SO_SUB) && u->cls == SC_INT) {
            int32_t ra = u->a >= 0 ? val_reg[u->a] : -1;
            int32_t rb = u->b >= 0 ? val_reg[u->b] : -1;
            if (ra >= 0 && rb < 0) val_reg[id] = ra;
            else if (u->op == SO_ADD && rb >= 0 && ra < 0) val_reg[id] = rb;
            else {
              if (ra >= 0) reg_used[ra] = 1;
              if (rb >= 0) reg_used[rb] = 1;
            }
          }
        }
      }
      for (uint32_t i = 0; i < n; ++i) {
        SsaBlock *block = &s->blocks[order[i]];
        int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
        for (unsigned c = 0; c < 4; ++c)
          if (controls[c] >= 0 && val_reg[controls[c]] >= 0) reg_used[val_reg[controls[c]]] = 1;
        SSA_FOR_VAL(s, block, id) {
          const SsaValue *u = &s->values[id];
          if (u->dead) continue;
          if (u->op == SO_STORE) {
            if (u->b >= 0 && val_reg[u->b] >= 0) reg_used[val_reg[u->b]] = 1;
            if (u->c >= 0 && val_reg[u->c] >= 0) reg_used[val_reg[u->c]] = 1;
            continue;
          }
          if (u->op == SO_ZEROMEM) continue;
          if (u->op == SO_COPYMEM) {
            if (u->b >= 0 && val_reg[u->b] >= 0) reg_used[val_reg[u->b]] = 1;
            continue;
          }
          if (u->op == SO_LEA || u->op == SO_ADD || u->op == SO_SUB || u->op == SO_COPY) continue;
          uint32_t oc = ssa_operands(s, (uint32_t)id, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t q = 0; q < oc; ++q) {
            int32_t op = *ssa_slots[q];
            if (op >= 0 && val_reg[op] >= 0) reg_used[val_reg[op]] = 1;
          }
        }
      }
      for (uint32_t i = 0; i < n; ++i) {
        SsaBlock *block = &s->blocks[order[i]];
        SSA_FOR_VAL(s, block, id) {
          SsaValue *u = &s->values[id];
          if (u->dead) continue;
          if ((u->op == SO_STORE || u->op == SO_ZEROMEM || u->op == SO_COPYMEM) &&
              u->a >= 0 && val_reg[u->a] >= 0 && !reg_used[val_reg[u->a]]) {
            u->dead = true;
            u->effect = false;
            changed = true;
          }
        }
      }
    }
    ssa_rewind(s, dmark);
  }
  /* Pass 4: cross-block dead SO_FILLMEM / SO_ZEROMEM elimination for freshly
     bump-allocated fixed-region buffers that are completely overwritten by an
     immediate SO_COPYN / SO_COPYMEM in the post-alloc merge block. */
  if (s->has_zeromem && !s->failed) {
    for (uint32_t i = 0; i < n && !s->failed; ++i) {
      uint32_t zb_id = order[i];
      SsaBlock *zb = &s->blocks[zb_id];
      if (zb->kind != SB_PLAIN || zb->preds.count != 1) continue;
      uint32_t db_id = zb->succ[0];
      if (db_id == zb_id || db_id >= s->block_count) continue;
      int32_t fill_id = -1;
      bool sole = true;
      SSA_FOR_VAL(s, zb, vid) {
        if (s->values[vid].dead) continue;
        if (fill_id >= 0) { sole = false; break; }
        fill_id = vid;
      }
      if (!sole || fill_id < 0) continue;
      SsaValue *fill = &s->values[fill_id];
      bool is_fill = fill->op == SO_FILLMEM && fill->a >= 0 && fill->b >= 0;
      bool is_zero = fill->op == SO_ZEROMEM && fill->a >= 0 && ssa_aux(s, fill) > 0;
      if (!is_fill && !is_zero) continue;
      int32_t aligned = fill->a;
      int32_t size_v = is_fill ? fill->b : -1;
      int64_t zero_sz = is_zero ? ssa_aux(s, fill) : 0;
      SsaBlock *db = &s->blocks[db_id];
      uint32_t zb_pred_idx = UINT32_MAX;
      for (uint32_t p = 0; p < db->preds.count; ++p)
        if (db->preds.items[p] == zb_id) { zb_pred_idx = p; break; }
      if (zb_pred_idx == UINT32_MAX) continue;
      int32_t phi_id = -1;
      SSA_FOR_VAL(s, db, vid) {
        SsaValue *pv = &s->values[vid];
        if (pv->op != SO_PHI) break;
        if (pv->dead || zb_pred_idx >= ssa_val_count(s, pv)) continue;
        if ((int32_t)s->lists[ssa_val_list(s, pv) + zb_pred_idx] == aligned &&
            ssa_is_fresh_region_alloc(s, vid)) {
          phi_id = vid;
          break;
        }
      }
      if (phi_id < 0) continue;
      /* Scan `db` along control-flow chains (including `phi_id != 0` nil-check,
         fallible Result tag-check after `phi_id != 0`, and `size_v != 0` branch)
         for an exact full overwrite of [phi_id, phi_id + size) before any read or
         escape of `phi_id` or any address derived from it. */
      bool overwritten = false;
      uint32_t scan_b = db_id;
      uint32_t prev_b = zb_id;
      int32_t cur_ptr = phi_id;
      int32_t derived[16];
      uint32_t derived_n = 0;
      derived[derived_n++] = phi_id;
      if (aligned != phi_id) derived[derived_n++] = aligned;
      bool used_nz_branch = false;
      bool used_nonnull_branch = false;
      for (unsigned hop = 0; hop < 24 && !overwritten; ++hop) {
        SsaBlock *sb = &s->blocks[scan_b];
        int32_t pred_idx = -1;
        if (hop > 0) {
          for (uint32_t p = 0; p < sb->preds.count; ++p)
            if (sb->preds.items[p] == prev_b) { pred_idx = (int32_t)p; break; }
          if (pred_idx < 0) break;
          /* Track phi forwarding of `cur_ptr` (or a zero-offset LEA/COPY of it) across a merge block. */
          SSA_FOR_VAL(s, sb, pid) {
            SsaValue *pv = &s->values[pid];
            if (pv->op != SO_PHI) break;
            if (pv->dead || (uint32_t)pred_idx >= ssa_val_count(s, pv)) continue;
            int32_t in_v = (int32_t)s->lists[ssa_val_list(s, pv) + pred_idx];
            int32_t base_v = in_v;
            for (int st = 0; st < 4 && base_v >= 0; ++st) {
              SsaValue *bv = &s->values[base_v];
              if (bv->op == SO_COPY) { base_v = bv->a; continue; }
              if (bv->op == SO_LEA && ssa_aux(s, bv) == 0) {
                uint64_t ic = 1;
                if (bv->b < 0 || (ssa_is_const(s, bv->b, &ic) && ic == 0)) {
                  base_v = bv->a;
                  continue;
                }
              }
              break;
            }
            if (in_v == cur_ptr || base_v == cur_ptr || base_v == phi_id) {
              cur_ptr = pid;
              if (derived_n < 16) derived[derived_n++] = pid;
              break;
            }
          }
        }
        bool blocked = false;
        SSA_FOR_VAL(s, sb, uid) {
          SsaValue *u = &s->values[uid];
          if (u->dead || u->op == SO_PHI) continue;
          bool dst_matches = (u->a == cur_ptr || u->a == phi_id);
          if (!dst_matches && u->a >= 0 && s->values[u->a].op == SO_LEA &&
              (s->values[u->a].a == cur_ptr || s->values[u->a].a == phi_id) &&
              ssa_aux(s, &s->values[u->a]) == 0) {
            uint64_t ic = 1;
            if (s->values[u->a].b < 0 || (ssa_is_const(s, s->values[u->a].b, &ic) && ic == 0))
              dst_matches = true;
          }
          bool src_is_derived = false;
          if (dst_matches) {
            for (uint32_t d = 0; d < derived_n; ++d)
              if (u->b == derived[d]) { src_is_derived = true; break; }
          }
          if (is_fill && u->op == SO_COPYN && dst_matches && !src_is_derived && u->c == size_v) {
            ssa_set_aux2(s, u, 1); /* freshly bump-allocated dst cannot overlap src */
            overwritten = true;
            break;
          }
          if (is_zero && u->op == SO_COPYMEM && dst_matches && !src_is_derived && ssa_aux(s, u) == zero_sz) {
            overwritten = true;
            break;
          }
          if (u->op == SO_CALL || u->op == SO_ASM || u->op == SO_ASM_OUT ||
              u->op == SO_PANIC || u->op == SO_TRAP) {
            blocked = true;
            break;
          }
          if (u->op == SO_CHECK) continue;
          /* Allow null-checks (`cur_ptr == 0` / `cur_ptr != 0`) which do not dereference or escape. */
          if (u->op == SO_CMP) {
            uint64_t zc = 1;
            if (((u->a == cur_ptr || u->a == phi_id) && ssa_is_const(s, u->b, &zc) && zc == 0) ||
                ((u->b == cur_ptr || u->b == phi_id) && ssa_is_const(s, u->a, &zc) && zc == 0))
              continue;
          }
          bool uses_derived = false;
          uint32_t oc = ssa_operands(s, (uint32_t)uid, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t q = 0; q < oc && !uses_derived; ++q) {
            int32_t op = *ssa_slots[q];
            for (uint32_t d = 0; d < derived_n; ++d)
              if (op == derived[d]) { uses_derived = true; break; }
          }
          if (!uses_derived) continue;
          if ((u->op == SO_LEA || u->op == SO_ADD || u->op == SO_SUB || u->op == SO_COPY) && derived_n < 16) {
            derived[derived_n++] = uid;
            continue;
          }
          blocked = true;
          break;
        }
        if (overwritten || blocked) break;
        if (sb->kind == SB_PLAIN) {
          uint32_t nxt = sb->succ[0];
          if (nxt == scan_b || nxt == db_id || nxt >= s->block_count) break;
          if (s->blocks[nxt].preds.count != 1 && !used_nonnull_branch) break;
          prev_b = scan_b;
          scan_b = nxt;
          continue;
        }
        if (sb->kind != SB_IF || sb->control < 0) break;
        SsaValue *cv = &s->values[sb->control];
        uint64_t zero_c = 1;
        /* Case A: `if cur_ptr != 0 goto ok_b` (fast-path bump pointer `aligned` is always non-null). */
        if (!used_nonnull_branch) {
          uint32_t nn_succ = UINT32_MAX;
          if (cv->op == SO_CMP && (cv->a == cur_ptr || cv->a == phi_id) &&
              ssa_is_const(s, cv->b, &zero_c) && zero_c == 0) {
            if (cv->cond == CC_NE) nn_succ = sb->succ[0];
            else if (cv->cond == CC_E) nn_succ = sb->succ[1];
          } else if (sb->control == cur_ptr || sb->control == phi_id) {
            nn_succ = sb->succ[0];
          }
          if (nn_succ != UINT32_MAX && nn_succ != scan_b && nn_succ != db_id &&
              nn_succ < s->block_count && s->blocks[nn_succ].preds.count == 1) {
            used_nonnull_branch = true;
            prev_b = scan_b;
            scan_b = nn_succ;
            continue;
          }
        }
        /* Case B: fallible Result tag check on a phi whose value from `prev_b` is a known constant. */
        if (pred_idx >= 0) {
          uint32_t known_succ = UINT32_MAX;
          int32_t tag_v = sb->control;
          bool cmp_mode = false;
          uint8_t cmp_cc = 0;
          uint64_t cmp_rhs = 0;
          if (cv->op == SO_CMP) {
            if (cv->a >= 0 && ssa_is_const(s, cv->b, &cmp_rhs)) {
              tag_v = cv->a;
              cmp_mode = true;
              cmp_cc = cv->cond;
            } else if (cv->b >= 0 && ssa_is_const(s, cv->a, &cmp_rhs)) {
              tag_v = cv->b;
              cmp_mode = true;
              cmp_cc = cv->cond;
            }
          }
          for (int strip = 0; strip < 4 && tag_v >= 0; ++strip) {
            uint8_t top = s->values[tag_v].op;
            if (top == SO_EXT || top == SO_COPY) tag_v = s->values[tag_v].a;
            else break;
          }
          if (tag_v >= 0 && s->values[tag_v].op == SO_PHI &&
              (uint32_t)pred_idx < ssa_val_count(s, &s->values[tag_v])) {
            int32_t in_v = (int32_t)s->lists[ssa_val_list(s, &s->values[tag_v]) + pred_idx];
            uint64_t in_c = 0;
            if (ssa_is_const(s, in_v, &in_c)) {
              bool take_true = false;
              bool ok_cc = true;
              if (!cmp_mode) take_true = (in_c != 0);
              else if (cmp_cc == CC_E) take_true = (in_c == cmp_rhs);
              else if (cmp_cc == CC_NE) take_true = (in_c != cmp_rhs);
              else ok_cc = false;
              if (ok_cc) known_succ = take_true ? sb->succ[0] : sb->succ[1];
            }
          }
          if (known_succ != UINT32_MAX && known_succ != scan_b && known_succ != db_id &&
              known_succ < s->block_count && s->blocks[known_succ].preds.count == 1) {
            prev_b = scan_b;
            scan_b = known_succ;
            continue;
          }
        }
        /* Case C: allow `if size_v != 0 goto copy_b` (when size_v == 0, SO_FILLMEM is a no-op). */
        if (is_fill && !used_nz_branch) {
          uint32_t nz_succ = UINT32_MAX;
          if (cv->op == SO_CMP && cv->a == size_v && ssa_is_const(s, cv->b, &zero_c) && zero_c == 0) {
            if (cv->cond == CC_NE || cv->cond == CC_A || cv->cond == CC_G) nz_succ = sb->succ[0];
            else if (cv->cond == CC_E) nz_succ = sb->succ[1];
          } else if (sb->control == size_v) {
            nz_succ = sb->succ[0];
          }
          if (nz_succ != UINT32_MAX && nz_succ != scan_b && nz_succ != db_id &&
              nz_succ < s->block_count && s->blocks[nz_succ].preds.count == 1) {
            used_nz_branch = true;
            prev_b = scan_b;
            scan_b = nz_succ;
            continue;
          }
        }
        /* Case D: one successor is a pure panic/trap block (e.g. slice.copy length guard)
           that never reads `cur_ptr`; follow the non-trapping successor. */
        uint32_t cont_b = UINT32_MAX;
        for (int side = 0; side < 2; ++side) {
          uint32_t tb = sb->succ[side];
          uint32_t ob = sb->succ[1 - side];
          if (tb >= s->block_count || ob >= s->block_count || ob == scan_b || ob == db_id) continue;
          if (s->blocks[ob].preds.count != 1) continue;
          SsaBlock *tr = &s->blocks[tb];
          if (tr->kind != SB_EXIT) continue;
          bool trap_clean = true;
          SSA_FOR_VAL(s, tr, tid) {
            SsaValue *tv = &s->values[tid];
            if (tv->dead) continue;
            if (tv->op != SO_CONST && tv->op != SO_SYMBOL && tv->op != SO_PANIC &&
                tv->op != SO_TRAP && tv->op != SO_CHECK && tv->op != SO_COPY) {
              trap_clean = false;
              break;
            }
          }
          if (trap_clean) { cont_b = ob; break; }
        }
        if (cont_b == UINT32_MAX) break;
        prev_b = scan_b;
        scan_b = cont_b;
      }
      if (!overwritten) continue;
      fill->dead = true;
      fill->effect = false;
      ssa_block_unlink(s, zb_id, (uint32_t)fill_id);
      changed = true;
      /* Collapse the now-empty `zb` if its predecessor branches to `{zb, other}`
         where both paths deliver identical phi operands into `db`. */
      uint32_t pb_id = zb->preds.items[0];
      if (pb_id != zb_id && pb_id < s->block_count && s->blocks[pb_id].kind == SB_IF) {
        SsaBlock *pb = &s->blocks[pb_id];
        uint32_t other = pb->succ[0] == zb_id ? pb->succ[1] : pb->succ[0];
        uint32_t other_pred_block = UINT32_MAX;
        if (other == db_id) {
          other_pred_block = pb_id;
        } else if (other != zb_id && other < s->block_count) {
          SsaBlock *ob = &s->blocks[other];
          if (ob->kind == SB_PLAIN && ob->preds.count == 1 && ob->preds.items[0] == pb_id &&
              ob->val_count == 0 && ob->succ[0] == db_id)
            other_pred_block = other;
        }
        uint32_t other_pred_idx = UINT32_MAX;
        if (other_pred_block != UINT32_MAX) {
          for (uint32_t p = 0; p < db->preds.count; ++p)
            if (db->preds.items[p] == other_pred_block) { other_pred_idx = p; break; }
        }
        if (other_pred_idx != UINT32_MAX && other_pred_idx != zb_pred_idx) {
          bool phis_match = true;
          SSA_FOR_VAL(s, db, vid) {
            SsaValue *pv = &s->values[vid];
            if (pv->op != SO_PHI) break;
            if (pv->dead) continue;
            if (zb_pred_idx >= ssa_val_count(s, pv) || other_pred_idx >= ssa_val_count(s, pv) ||
                s->lists[ssa_val_list(s, pv) + zb_pred_idx] != s->lists[ssa_val_list(s, pv) + other_pred_idx]) {
              phis_match = false;
              break;
            }
          }
          if (phis_match) {
            pb->kind = SB_PLAIN;
            pb->succ[0] = other;
            pb->succ[1] = 0;
            pb->control = -1;
            ssa_drop_pred_edge(s, db_id, zb_pred_idx);
            zb->preds.count = 0;
            if (db->preds.count == 1) ssa_collapse_single_phis(s, db_id);
            s->cfg_dirty = true;
          }
        }
      }
    }
  }
  return changed;
}
/* Region containing a frame offset, or -1. Offsets fall as regions are reserved. */
int32_t ssa_region(Ssa *s, int64_t offset) {
  uint32_t lo = 0, hi = s->region_count;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if ((int32_t)s->regions[mid].offset > offset) lo = mid + 1; else hi = mid;
  }
  if (lo == s->region_count || offset >= (int64_t)(int32_t)s->regions[lo].offset + s->regions[lo].size) return -1;
  return (int32_t)lo;
}
/* Region and offset within it that a memory operation addresses, or -1. */
int32_t ssa_region_access(Ssa *s, int32_t address, int64_t disp, uint64_t size, uint32_t *at, bool *inside) {
  int64_t offset;
  *inside = false;
  if (!ssa_frame_offset(s, address, &offset)) return -1;
  int32_t r = ssa_region(s, offset + disp);
  if (r < 0) r = ssa_region(s, offset);
  if (r < 0) return -1;
  int64_t start = (int32_t)s->regions[r].offset, rel = offset + disp - start;
  *inside = rel >= 0 && (uint64_t)rel + size <= s->regions[r].size;
  *at = (uint32_t)rel;
  return r;
}
uint64_t ssa_access_size(const Ssa *s, const SsaValue *v) {
  return v->op == SO_LOAD || v->op == SO_STORE ? (uint64_t)(ssa_aux2(s, v) & 0xff) / 8 : (uint64_t)ssa_aux(s, v);
}
/* Marks regions whose address escapes and regions something reads.
   Returns whether any unmarked SO_COPYMEM exists in the function. */
bool ssa_classify_regions(Ssa *s, const uint32_t *order, uint32_t n, uint8_t *state) {
  memset(state, 0, s->region_count);
  if (s->x87_offset) {
    int32_t r = ssa_region(s, (int32_t)s->x87_offset);
    if (r >= 0) state[r] |= REGION_ESCAPED;
  }
  SsaMark cls_mark = ssa_mark(s);
  size_t bit_words = ((size_t)s->value_count + 63) / 64;
  uint64_t *frame_bits = bit_words ? ssa_temp_zero(s, bit_words * sizeof(uint64_t)) : NULL;
  int32_t *frame_off = s->value_count ? ssa_temp(s, (size_t)s->value_count * sizeof(int32_t)) : NULL;
  int32_t *frame_reg = s->value_count ? ssa_temp(s, (size_t)s->value_count * sizeof(int32_t)) : NULL;
  if ((bit_words && !frame_bits) || (s->value_count && (!frame_off || !frame_reg))) {
    ssa_rewind(s, cls_mark);
    ssa_out_of_memory(s);
    return false;
  }
  bool any_simd = false, any_copymem = false;
  const SsaValue *values = s->values;
  const uint32_t *lists = s->lists;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      const SsaValue *v = &values[id];
      if (v->dead) continue;
      uint8_t op = v->op;
      if (op == SO_FRAME) {
        int64_t off = ssa_aux(s, v);
        if (off >= INT32_MIN && off <= INT32_MAX) {
          frame_bits[(uint32_t)id >> 6] |= UINT64_C(1) << ((uint32_t)id & 63);
          frame_off[id] = (int32_t)off;
          frame_reg[id] = ssa_region(s, off);
        }
        continue;
      }
      if (op == SO_LEA && v->b < 0) {
        if (v->a >= 0 && ((frame_bits[(uint32_t)v->a >> 6] >> ((uint32_t)v->a & 63)) & 1)) {
          int64_t delta = ssa_aux(s, v);
          int64_t off = (int64_t)frame_off[v->a] + delta;
          if (off >= INT32_MIN && off <= INT32_MAX) {
            frame_bits[(uint32_t)id >> 6] |= UINT64_C(1) << ((uint32_t)id & 63);
            frame_off[id] = (int32_t)off;
            frame_reg[id] = delta == 0 ? frame_reg[v->a] : ssa_region(s, off);
          }
        }
        continue;
      }
      if (op == SO_COPY) {
        if (v->a >= 0) {
          if ((frame_bits[(uint32_t)v->a >> 6] >> ((uint32_t)v->a & 63)) & 1) {
            frame_bits[(uint32_t)id >> 6] |= UINT64_C(1) << ((uint32_t)id & 63);
            frame_off[id] = frame_off[v->a];
            frame_reg[id] = frame_reg[v->a];
          } else {
            int64_t off;
            if (ssa_frame_offset(s, v->a, &off) && off >= INT32_MIN && off <= INT32_MAX) {
              frame_bits[(uint32_t)id >> 6] |= UINT64_C(1) << ((uint32_t)id & 63);
              frame_off[id] = (int32_t)off;
              frame_reg[id] = ssa_region(s, off);
            }
          }
        }
        continue;
      }
      if (op == SO_CONST || op == SO_PARAM || op == SO_SYMBOL || op == SO_THREAD_PTR)
        continue;
      if (op == SO_COPYMEM && !ssa_aux2(s, v)) any_copymem = true;
#define CLASSIFY_OP(operand_, is_addr_, is_src_, check_bits_)                                              \
  do {                                                                                                     \
    int32_t opnd_ = (operand_);                                                                            \
    if (opnd_ < 0) break;                                                                                  \
    int64_t offset_;                                                                                       \
    int32_t r_;                                                                                            \
    if ((frame_bits[(uint32_t)opnd_ >> 6] >> ((uint32_t)opnd_ & 63)) & 1) {                                \
      offset_ = frame_off[opnd_];                                                                          \
      r_ = frame_reg[opnd_];                                                                               \
    } else if (check_bits_) {                                                                              \
      break;                                                                                               \
    } else {                                                                                               \
      uint8_t oop_ = values[opnd_].op;                                                                     \
      if (oop_ != SO_FRAME && oop_ != SO_LEA && oop_ != SO_COPY) break;                                    \
      if (!ssa_frame_offset(s, opnd_, &offset_)) break;                                                    \
      r_ = ssa_region(s, offset_);                                                                         \
    }                                                                                                      \
    if (r_ < 0) break;                                                                                     \
    bool address_ = (is_addr_), source_ = (is_src_);                                                       \
    bool memory_ = ((op == SO_LOAD || op == SO_STORE) && address_ && v->b < 0) ||                          \
                   ((op == SO_COPYMEM || op == SO_ZEROMEM) && address_) || (op == SO_COPYMEM && source_);  \
    bool inside_ = false;                                                                                  \
    if (memory_) {                                                                                         \
      int64_t disp_ = (source_ || op == SO_COPYMEM || op == SO_ZEROMEM) ? 0 : ssa_aux(s, v);               \
      uint64_t size_ = ssa_access_size(s, v);                                                              \
      int32_t mr_ = r_;                                                                                    \
      int64_t rel_ = offset_ + disp_ - (int32_t)s->regions[mr_].offset;                                    \
      if (disp_ != 0 && (rel_ < 0 || (uint64_t)rel_ >= s->regions[mr_].size)) {                            \
        int32_t alt_ = ssa_region(s, offset_ + disp_);                                                     \
        if (alt_ >= 0) { mr_ = alt_; rel_ = offset_ + disp_ - (int32_t)s->regions[mr_].offset; }           \
      }                                                                                                    \
      inside_ = rel_ >= 0 && (uint64_t)rel_ + size_ <= s->regions[mr_].size;                               \
    }                                                                                                      \
    if (!memory_ || !inside_) {                                                                            \
      state[r_] |= REGION_ESCAPED;                                                                         \
      if (((op == SO_BYTE_COUNT || op == SO_SUM || op == SO_AXPY || op == SO_SVECTOR || op == SO_VLOAD_VEC) && address_) || \
          (op == SO_COPYN && source_) || (op == SO_SIMD && !address_) || op == SO_SIMD_CMP)                \
        state[r_] |= REGION_READ;                                                                          \
      if (op == SO_SIMD || op == SO_SIMD_CMP || ((op == SO_VLOAD_VEC || op == SO_VSTORE_VEC) && address_)) \
        { state[r_] |= REGION_SIMD; any_simd = true; }                                                     \
      break;                                                                                               \
    }                                                                                                      \
    if (op == SO_LOAD || source_) state[r_] |= REGION_READ;                                                \
  } while (0)
      if (op == SO_PHI) {
        const uint32_t *list = lists + ssa_val_list(s, v);
        for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) CLASSIFY_OP((int32_t)list[j], false, false, false);
      } else if (op == SO_ASM) {
        const uint32_t *list = lists + ssa_val_list(s, v);
        for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) CLASSIFY_OP((int32_t)list[j], false, false, true);
      } else if (op == SO_CALL) {
        const uint32_t *list = lists + ssa_val_list(s, v);
        for (uint32_t j = 0; j < ssa_val_count(s, v); ++j) CLASSIFY_OP((int32_t)list[3 * j], false, false, true);
      } else {
        CLASSIFY_OP(v->a, true, false, true);
        CLASSIFY_OP(v->b, false, true, true);
        CLASSIFY_OP(v->c, false, false, true);
      }
#undef CLASSIFY_OP
    }
    if (block->kind == SB_IF || block->kind == SB_RETURN || block->kind == SB_SWITCH) {
      int32_t controls[4] = {block->control, block->control2, block->control3, block->control4};
      for (unsigned c = 0; c < 4; ++c) {
        int32_t opnd = controls[c];
        if (opnd < 0 || !((frame_bits[(uint32_t)opnd >> 6] >> ((uint32_t)opnd & 63)) & 1)) continue;
        int32_t r = frame_reg[opnd];
        if (r >= 0) state[r] |= REGION_ESCAPED;
      }
    }
  }
  /* Propagate REGION_SIMD across 16/32-byte SO_COPYMEM so ssa_snapshot_copy
     keeps vector loads/stores intact for ssa_promote_simd. */
  if (!any_simd) { ssa_rewind(s, cls_mark); return any_copymem; }
  bool simd_changed = true;
  for (unsigned pass = 0; pass < 4 && simd_changed; ++pass) {
    simd_changed = false;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, id) {
        SsaValue *v = &s->values[id];
        if (v->dead || v->op != SO_COPYMEM || (ssa_aux(s, v) != 16 && ssa_aux(s, v) != 32)) continue;
        int32_t dr = (v->a >= 0 && ((frame_bits[(uint32_t)v->a >> 6] >> ((uint32_t)v->a & 63)) & 1)) ? frame_reg[v->a] : -1;
        int32_t sr = (v->b >= 0 && ((frame_bits[(uint32_t)v->b >> 6] >> ((uint32_t)v->b & 63)) & 1)) ? frame_reg[v->b] : -1;
        if (dr >= 0 && sr >= 0) {
          if ((state[dr] & REGION_SIMD) && !(state[sr] & REGION_SIMD)) { state[sr] |= REGION_SIMD; simd_changed = true; }
          if ((state[sr] & REGION_SIMD) && !(state[dr] & REGION_SIMD)) { state[dr] |= REGION_SIMD; simd_changed = true; }
        }
      }
    }
  }
  ssa_rewind(s, cls_mark);
  return any_copymem;
}
/* Replaces value `old_id` in block b with `count` new values. */
static void ssa_splice(Ssa *s, uint32_t b, int32_t old_id, const int32_t *items, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i) ssa_block_insert_before(s, b, old_id, (uint32_t)items[i]);
  ssa_block_unlink(s, b, (uint32_t)old_id);
}
/* A copy out of a region whose bytes are all known becomes stores; returns
   whether it did, and sets *resume to the first value to visit next. */
static bool ssa_copy_known(Ssa *s, uint32_t b, int32_t old_id, const int32_t *owner, const SsaKnown *known, int32_t *resume) {
  SsaValue *v = &s->values[old_id];
  int32_t destination = v->a;
  uint32_t size = (uint32_t)ssa_aux(s, v), at = 0, count = 0;
  /* An empty copy needs no stores; ssa_splice requires a nonempty replacement. */
  if (!size) return false;
  bool all_zero = true;
  for (uint32_t i = 0; i < size; ++i)
    if (owner[i] != SSA_ZERO) { all_zero = false; break; }
  if (all_zero) {
    /* Keep the fill as one operation: its target emitter handles arbitrary
       destination alignment without manufacturing byte stores here. */
    v->op = SO_ZEROMEM;
    s->has_zeromem = true;
    v->b = v->c = -1;
    ssa_set_aux2(s, v, 0);
    *resume = old_id;
    return true;
  }
  int32_t items[2 * SSA_TRACKED + 1];
  int32_t zero = -1;
  unsigned alignment = 0;
  if (!ssa_address_facts(s, destination, &alignment, false, 0)) alignment = 0;
  /* x86-64 and AArch64 scalar stores work at any address, as LLVM assumes
     for both without strict alignment. */
  if (!s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32) alignment = 3;
  while (at < size) {
    int32_t owned = owner[at];
    uint32_t width;
    int32_t value;
    int64_t type;
    if (owned == SSA_ZERO) {
      /* A byte-array destination may be odd even when the source region
         and copy size are aligned. Widen only with destination address proof. */
      width = 1u << (alignment < 3 ? alignment : 3);
      while (width > 1 && (at % width || at + width > size)) width /= 2;
      for (uint32_t i = 0; i < width; ++i) if (owner[at + i] != SSA_ZERO) width = 1;
      if (zero < 0) { zero = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, 0, 0); items[count++] = zero; }
      value = zero; type = SSA_MEM(width * 8, 0, 0);
    } else if (owned >= 0 && known[owned].offset == at && at + known[owned].width <= size) {
      width = known[owned].width;
      /* Known payloads keep their original type and width. If the destination
         cannot support that width, leave the copy for bytewise lowering. */
      if (width > (1u << (alignment < 3 ? alignment : 3)) || at % width) return false;
      for (uint32_t i = 0; i < width; ++i) if (owner[at + i] != owned) return false;
      value = known[owned].value; type = known[owned].type;
    } else return false;
    if (s->failed) return false;
    items[count++] = ssa_value(s, b, SO_STORE, SC_NONE, destination, -1, value, at, type);
    at += width;
  }
  if (s->failed) return false;
  s->values[old_id].dead = true;
  ssa_splice(s, b, old_id, items, count);
  *resume = items[0];
  return !s->failed;
}
/* Expose small aggregate snapshots to forwarding. Read the complete source
   before writing the private destination, preserving overlap and snapshot
   semantics even if later code changes the source. x86 and AArch64 permit
   these unaligned word loads; other targets retain their copy lowering. */
static bool ssa_snapshot_copy(Ssa *s, const uint32_t *order, uint32_t n, int32_t target, uint32_t to, uint32_t b, int32_t old_id, int32_t *resume) {
  SsaValue original = s->values[old_id];
  if (s->ctx->rv64 || ssa_aux(s, &original) <= 0 || ssa_aux(s, &original) > 32) return false;
  /* When every read of a non-escaping destination region is a fixed-offset
     scalar load, snapshot at those exact field offsets and widths. This avoids
     store-to-load forwarding stalls (e.g. a 32-bit load over narrow u8/u16
     field stores) and skips unread padding/fields altogether. */
  if (target >= 0 && !s->ctx->rv32 && !s->ctx->t32) {
    struct { uint32_t off, width; } fields[8];
    unsigned fcount = 0;
    bool exact_ok = true;
    uint64_t copy_end = (uint64_t)to + (uint64_t)ssa_aux(s, &original);
    for (uint32_t i = 0; i < n && exact_ok; ++i) {
      SsaBlock *blk = &s->blocks[order[i]];
      SSA_FOR_VAL(s, blk, jid) {
        if (!exact_ok) break;
        const SsaValue *u = &s->values[jid];
        if (u->dead) continue;
        if (u->op == SO_COPYMEM) {
          uint32_t at; bool in;
          if (ssa_region_access(s, u->b, 0, ssa_access_size(s, u), &at, &in) == target) exact_ok = false;
        } else if (u->op == SO_LOAD && u->b < 0) {
          uint32_t at; bool in;
          uint64_t sz = ssa_access_size(s, u);
          if (ssa_region_access(s, u->a, ssa_aux(s, u), sz, &at, &in) != target) continue;
          if (!in || (sz != 1 && sz != 2 && sz != 4 && sz != 8)) { exact_ok = false; break; }
          if ((uint64_t)at + sz <= to || at >= copy_end) continue;
          if (at < to || (uint64_t)at + sz > copy_end) { exact_ok = false; break; }
          uint32_t rel = at - to, w = (uint32_t)sz;
          bool dup = false;
          for (unsigned f = 0; f < fcount; ++f) {
            if (fields[f].off == rel && fields[f].width == w) { dup = true; break; }
            if (rel < fields[f].off + fields[f].width && fields[f].off < rel + w) { exact_ok = false; break; }
          }
          if (!exact_ok || dup) continue;
          if (fcount >= 8) { exact_ok = false; break; }
          fields[fcount].off = rel;
          fields[fcount++].width = w;
        }
      }
    }
    if (exact_ok && fcount > 0) {
      int32_t items[16], loads[8];
      uint32_t count = 0;
      for (unsigned f = 0; f < fcount; ++f) {
        int64_t type = SSA_MEM(fields[f].width * 8, 0, 0);
        loads[f] = ssa_value(s, b, SO_LOAD, SC_INT, original.b, -1, -1, fields[f].off, type);
        items[count++] = loads[f];
      }
      for (unsigned f = 0; f < fcount; ++f) {
        int64_t type = SSA_MEM(fields[f].width * 8, 0, 0);
        items[count++] = ssa_value(s, b, SO_STORE, SC_NONE, original.a, -1, loads[f], fields[f].off, type);
      }
      if (s->failed) return false;
      s->values[old_id].dead = true;
      ssa_splice(s, b, old_id, items, count);
      *resume = items[0];
      return !s->failed;
    }
  }
  /* Copying a struct of 32-bit fields in 64-bit words would miss store
     forwarding from the field stores before it. */
  bool x86 = !s->ctx->rv32 && !s->ctx->t32;
  uint32_t width = ssa_aux(s, &original) % 8 == 0 && (!x86 || original.scale != 4) ? 8 : 4;
  if (ssa_aux(s, &original) % width || (width == 4 && !x86)) return false;
  int32_t items[16], loads[8];
  uint32_t words = (uint32_t)ssa_aux(s, &original) / width, count = 0;
  int64_t type = SSA_MEM(width * 8, 0, 0);
  for (uint32_t i = 0; i < words; ++i) {
    loads[i] = ssa_value(s, b, SO_LOAD, SC_INT, original.b, -1, -1, i * width, type);
    items[count++] = loads[i];
  }
  for (uint32_t i = 0; i < words; ++i)
    items[count++] = ssa_value(s, b, SO_STORE, SC_NONE, original.a, -1, loads[i], i * width, type);
  if (s->failed) return false;
  s->values[old_id].dead = true;
  ssa_splice(s, b, old_id, items, count);
  *resume = items[0];
  return !s->failed;
}
/* SO_COPYN of a constant count up to eight bytes, as a one-character
   `fmt.write` or writer put has once the text's length is known, becomes
   byte loads and stores in the forward loop's order: load byte i, store
   byte i. Overlapping ranges see what the loop would see, and the copy no
   longer ties up RDI, RSI and RCX or runs the length dispatch. */
bool ssa_small_copies(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    SSA_FOR_VAL_SAFE(s, &s->blocks[b], id, nxt) {
      if (s->failed) break;
      SsaValue *v = &s->values[id];
      uint64_t count;
      if (v->dead || v->op != SO_COPYN || !ssa_is_const(s, ssa_resolve(s, v->c), &count) || count > 8) continue;
      if (!count) { v->dead = true; changed = true; continue; }
      int32_t destination = ssa_resolve(s, v->a), source = ssa_resolve(s, v->b), items[16];
      int64_t type = SSA_MEM(8, 0, 0);
      for (uint32_t j = 0; j < count; ++j) {
        items[2 * j] = ssa_value(s, b, SO_LOAD, SC_INT, source, -1, -1, j, type);
        if (s->failed) return changed;
        items[2 * j + 1] = ssa_value(s, b, SO_STORE, SC_NONE, destination, -1, items[2 * j], j, type);
      }
      if (s->failed) return changed;
      s->values[id].dead = true;
      ssa_splice(s, b, id, items, 2 * (uint32_t)count);
      changed = true;
    }
  }
  return changed;
}
/* Object a copy operand addresses: frame region r + 1, or -(symbol + 1) for
   a global addressed directly; 0 when unknown. */
static int64_t ssa_copy_object(Ssa *s, int32_t address, uint64_t size) {
  bool inside;
  uint32_t at;
  int32_t r = ssa_region_access(s, address, 0, size, &at, &inside);
  if (r >= 0) return inside ? r + 1 : 0;
  while (address >= 0 && s->values[address].op == SO_COPY) address = s->values[address].a;
  SsaValue *v = address >= 0 ? &s->values[address] : NULL;
  if (v && v->op == SO_SYMBOL && ssa_aux2(s, v) == SYM_GLOBAL && v->c == 0) return -(int64_t)ssa_aux(s, v) - 1;
  return 0;
}
/* Copies between different objects, or out of a region whose address never
   escapes, cannot overlap; they skip memmove's direction test. A callee stack
   frame slot can also never overlap the caller's sret pointer. */
static bool ssa_is_sret_load(Ssa *s, int32_t id);
static bool ssa_is_sret_ptr(Ssa *s, int32_t id) {
  if (s->return_slot == UINT32_MAX || id < 0) return false;
  for (unsigned d = 0; d < 4 && id >= 0; ++d) {
    if (ssa_is_sret_load(s, id)) return true;
    const SsaValue *v = &s->values[id];
    if ((v->op == SO_LEA && v->b < 0) || v->op == SO_COPY) id = v->a;
    else break;
  }
  return false;
}
static bool ssa_is_param_ptr(Ssa *s, int32_t id) {
  int32_t root = ssa_ptr_root(s, id);
  return root >= 0 && s->values[root].op == SO_PARAM;
}
static void ssa_disjoint_copies(Ssa *s, const uint32_t *order, uint32_t n, const uint8_t *state) {
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->dead || v->op != SO_COPYMEM || ssa_aux2(s, v)) continue;
      int64_t to = ssa_copy_object(s, v->a, (uint64_t)ssa_aux(s, v)), from = ssa_copy_object(s, v->b, (uint64_t)ssa_aux(s, v));
      bool hidden = (from > 0 && !(state[from - 1] & REGION_ESCAPED)) || (to > 0 && !(state[to - 1] & REGION_ESCAPED));
      bool sret_vs_frame = (from > 0 && ssa_is_sret_ptr(s, v->a)) || (to > 0 && ssa_is_sret_ptr(s, v->b));
      bool param_vs_frame = (from > 0 && ssa_is_param_ptr(s, v->a)) || (to > 0 && ssa_is_param_ptr(s, v->b));
      if ((to && from && to != from) || (hidden && to != from) || sret_vs_frame || param_vs_frame) ssa_set_aux2(s, v, 1);
    }
  }
}
/* An integer load that spans several known stores and zeroed bytes, as a
   copy of a small struct built field by field reads them (a literal passed
   by value or returned in registers): its value is built from the stored
   values, each zero-extended, shifted into place and or-ed in. The CPU
   cannot forward a load wider than the stores it covers; that stall cost
   the lang-compare parser's add_node most of its time. The new values go
   before the load `id`, which becomes a copy of the result. */
static bool ssa_compose_load(Ssa *s, uint32_t b, int32_t id, const int32_t *bytes, uint32_t at,
                             uint64_t size, bool sign, const SsaKnown *known, uint32_t local, uint32_t region_size) {
  int32_t parts[8];
  unsigned count = 0;
  for (uint32_t j = 0; j < size;) {
    int32_t e = bytes[j];
    if (e == SSA_ZERO) { ++j; continue; }
    if (e < 0) return false;
    const SsaKnown *x = &known[e];
    if (x->offset != at + j || x->width > size - j || (x->type >> 9 & 1) || s->values[x->value].cls != SC_INT) return false;
    for (uint32_t m = 1; m < x->width; ++m) if (bytes[j + m] != e) return false;
    /* As for a whole value: across blocks only constants and small structs. */
    if ((uint32_t)e < local && s->values[x->value].op != SO_CONST && region_size > 32) return false;
    parts[count++] = e;
    j += x->width;
  }
  if (!count) return false;
  int32_t result = -1;
  for (unsigned i = 0; i < count && !s->failed; ++i) {
    const SsaKnown *x = &known[parts[i]];
    int32_t value = x->value;
    unsigned shift = 8 * (x->offset - at);
    if (x->width < 8) value = ssa_insert(s, b, id, SO_EXT, value, -1, 8 * x->width, 0);
    if (shift) value = ssa_insert(s, b, id, SO_SHL, value, ssa_insert(s, b, id, SO_CONST, -1, -1, shift, 0), 0, 0);
    result = result < 0 ? value : ssa_insert(s, b, id, SO_OR, result, value, 0, 0);
  }
  if (size < 8 && sign && !s->failed) result = ssa_insert(s, b, id, SO_EXT, result, -1, 8 * size, 1);
  if (s->failed) return false;
  ssa_replace(s, (uint32_t)id, result);
  return true;
}
static bool ssa_is_sret_load(Ssa *s, int32_t id) {
  if (s->return_slot == UINT32_MAX || id < 0) return false;
  id = ssa_resolve(s, id);
  if (s->return_param >= 0 && id == ssa_resolve(s, s->return_param)) return true;
  const SsaValue *v = &s->values[id];
  if (v->op != SO_LOAD || v->b >= 0 || ssa_aux(s, v) != 0) return false;
  int64_t off = 0;
  return ssa_frame_offset(s, v->a, &off) && off == (int32_t)s->return_slot;
}
/* Collapse large-aggregate SO_COPYMEM chains, trim dead tails of SO_ZEROMEM
   overwritten by SO_COPYMEM, and redirect single-use terminal frame copies
   directly into their destination (such as sret). */
static bool ssa_elide_large_copies(Ssa *s, const uint32_t *order, uint32_t n, const uint8_t *state) {
  if (s->ctx->debug_mode || !s->region_count) return false;
  uint32_t regions = s->region_count;
  bool any_copy = false;
  uint32_t *read_count = ssa_temp_zero(s, (size_t)regions * sizeof(uint32_t));
  uint32_t *write_block = ssa_temp(s, (size_t)regions * sizeof(uint32_t));
  if (!read_count || !write_block) { ssa_out_of_memory(s); return false; }
  for (uint32_t r = 0; r < regions; ++r) write_block[r] = UINT32_MAX;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    SSA_FOR_VAL(s, block, vid) {
      const SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (v->op == SO_COPYMEM && ssa_aux(s, v) > 0) any_copy = true;
      if (v->op == SO_LOAD || v->op == SO_COPYMEM) {
        int32_t opnd = v->op == SO_LOAD ? v->a : v->b;
        int64_t disp = v->op == SO_LOAD ? ssa_aux(s, v) : 0;
        uint32_t at; bool inside;
        int32_t r = ssa_region_access(s, opnd, disp, ssa_access_size(s, v), &at, &inside);
        if (r >= 0 && !(state[r] & REGION_ESCAPED)) ++read_count[r];
      }
      if ((v->op == SO_STORE && v->b < 0) || v->op == SO_COPYMEM || v->op == SO_ZEROMEM) {
        int64_t disp = v->op == SO_STORE ? ssa_aux(s, v) : 0;
        uint32_t at; bool inside;
        int32_t r = ssa_region_access(s, v->a, disp, ssa_access_size(s, v), &at, &inside);
        if (r >= 0 && !(state[r] & REGION_ESCAPED))
          write_block[r] = (write_block[r] == UINT32_MAX || write_block[r] == b) ? b : UINT32_MAX - 1;
      }
    }
  }
  if (!any_copy) return false;
  bool changed = false;
  /* Pass 1: copy-chain forwarding (Rule A) and dead pre-zero trimming (Rule B). */
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    for (int32_t vid = s->blocks[b].first_val; vid >= 0 && !s->failed; vid = s->val_links[vid].next) {
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (v->op == SO_COPYMEM && ssa_aux(s, v) > 0) {
        uint64_t sz = (uint64_t)ssa_aux(s, v);
        uint32_t src_off; bool src_in;
        int32_t r_src = ssa_region_access(s, v->b, 0, sz, &src_off, &src_in);
        if (r_src >= 0 && src_in && !(state[r_src] & REGION_ESCAPED)) {
          /* Walk backwards in block b and across up to 4 straight-line single-pred jumps. */
          uint32_t chain_b[5];
          int32_t chain_stop[5];
          unsigned chain_n = 0;
          uint32_t cur_b = b;
          int32_t cur_start = s->val_links[vid].prev;
          int32_t cur_stop = vid;
          bool found_copy = false;
          uint32_t found_bi = 0;
          int32_t found_uid = -1;
          for (unsigned hop = 0; hop < 5 && !found_copy; ++hop) {
            chain_b[chain_n] = cur_b;
            chain_stop[chain_n] = cur_stop;
            bool stopped = false;
            for (int32_t uid = cur_start; uid >= 0; uid = s->val_links[uid].prev) {
              const SsaValue *u = &s->values[uid];
              if (u->dead || !ssa_value_writes(u)) continue;
              if (u->op == SO_COPYMEM && ssa_aux(s, u) > 0) {
                uint32_t w_off; bool w_in;
                int32_t r_w = ssa_region_access(s, u->a, 0, (uint64_t)ssa_aux(s, u), &w_off, &w_in);
                if (r_w == r_src) {
                  if (w_in && w_off <= src_off && (uint64_t)w_off + (uint64_t)ssa_aux(s, u) >= (uint64_t)src_off + sz) {
                    found_copy = true;
                    found_bi = chain_n;
                    found_uid = uid;
                  }
                  stopped = true;
                  break;
                }
              } else if ((u->op == SO_STORE && u->b < 0) || u->op == SO_ZEROMEM) {
                uint32_t w_off; bool w_in;
                int64_t w_disp = u->op == SO_STORE ? ssa_aux(s, u) : 0;
                uint64_t w_sz = ssa_access_size(s, u);
                int32_t r_w = ssa_region_access(s, u->a, w_disp, w_sz, &w_off, &w_in);
                if (r_w == r_src && (!w_in || ((uint64_t)w_off < (uint64_t)src_off + sz && (uint64_t)w_off + w_sz > src_off))) {
                  stopped = true;
                  break;
                }
              }
            }
            ++chain_n;
            if (stopped || found_copy) break;
            if (s->blocks[cur_b].preds.count != 1) break;
            uint32_t pred = s->blocks[cur_b].preds.items[0];
            if (s->blocks[pred].kind != SB_PLAIN) break;
            bool cycle = false;
            for (unsigned h2 = 0; h2 < chain_n; ++h2) if (chain_b[h2] == pred) { cycle = true; break; }
            if (cycle) break;
            cur_b = pred;
            cur_start = s->blocks[pred].last_val;
            cur_stop = -1;
          }
          if (found_copy) {
            const SsaValue *u = &s->values[found_uid];
            uint32_t w_off; bool w_in;
            ssa_region_access(s, u->a, 0, (uint64_t)ssa_aux(s, u), &w_off, &w_in);
            uint32_t delta = src_off - w_off;
            uint32_t orig_off = 0; bool orig_in = false;
            int32_t r_orig = ssa_region_access(s, u->b, 0, (uint64_t)ssa_aux(s, u), &orig_off, &orig_in);
            bool orig_ok = true;
            for (int bi = (int)found_bi; bi >= 0 && orig_ok; --bi) {
              uint32_t mb = chain_b[bi];
              int32_t wid = (bi == (int)found_bi) ? s->val_links[found_uid].next : s->blocks[mb].first_val;
              int32_t stop_id = chain_stop[bi];
              for (; wid >= 0 && wid != stop_id && orig_ok; wid = s->val_links[wid].next) {
                const SsaValue *w = &s->values[wid];
                if (w->dead || !ssa_value_writes(w)) continue;
                if ((w->op == SO_STORE && w->b < 0) || w->op == SO_COPYMEM || w->op == SO_ZEROMEM) {
                  uint32_t mw_off; bool mw_in;
                  int64_t mw_disp = w->op == SO_STORE ? ssa_aux(s, w) : 0;
                  uint64_t mw_sz = ssa_access_size(s, w);
                  int32_t r_mw = ssa_region_access(s, w->a, mw_disp, mw_sz, &mw_off, &mw_in);
                  if (r_mw >= 0 && mw_in && !(state[r_mw] & REGION_ESCAPED)) {
                    if (r_orig >= 0 && r_mw == r_orig) {
                      uint64_t lo = (uint64_t)orig_off + delta, hi = lo + sz;
                      if ((uint64_t)mw_off < hi && (uint64_t)mw_off + mw_sz > lo) orig_ok = false;
                    }
                    continue;
                  }
                }
                orig_ok = false;
              }
            }
            if (orig_ok) {
              int32_t new_src = u->b;
              if (delta || new_src != s->values[vid].b) {
                if (delta) {
                  new_src = ssa_insert(s, b, vid, SO_LEA, new_src, -1, (int64_t)delta, 0);
                  if (s->failed) return changed;
                }
                s->values[vid].b = new_src;
                ssa_set_aux2(s, &s->values[vid], 0);
                changed = true;
              }
            }
          }
        }
      } else if (v->op == SO_ZEROMEM && ssa_aux(s, v) > 0) {
        int64_t zsize = ssa_aux(s, v);
        bool z_sret = ssa_is_sret_load(s, v->a);
        uint32_t z_off = 0; bool z_in = false;
        int32_t r_z = z_sret ? -1 : ssa_region_access(s, v->a, 0, (uint64_t)zsize, &z_off, &z_in);
        if (z_sret || (r_z >= 0 && z_in && !(state[r_z] & REGION_ESCAPED))) {
          int32_t z_base = ssa_resolve(s, v->a);
          for (int32_t uid = s->val_links[vid].next; uid >= 0; uid = s->val_links[uid].next) {
            const SsaValue *u = &s->values[uid];
            if (u->dead) continue;
            if (u->op == SO_COPYMEM && ssa_aux(s, u) > 0) {
              uint32_t toff; bool tin; int64_t foff;
              if (z_sret) {
                if (!ssa_frame_offset(s, u->b, &foff)) break;
              } else {
                int32_t rs = ssa_region_access(s, u->b, 0, (uint64_t)ssa_aux(s, u), &toff, &tin);
                if (rs == r_z) break;
              }
              int64_t c_off = -1;
              if (z_sret) {
                int32_t ua = ssa_resolve(s, u->a);
                if (ua == z_base) c_off = 0;
                else if (ua >= 0 && s->values[ua].op == SO_LEA && s->values[ua].b < 0 &&
                         ssa_resolve(s, s->values[ua].a) == z_base && ssa_aux(s, &s->values[ua]) >= 0)
                  c_off = ssa_aux(s, &s->values[ua]);
              } else {
                int32_t ur = ssa_region_access(s, u->a, 0, (uint64_t)ssa_aux(s, u), &toff, &tin);
                if (ur == r_z && tin && toff >= z_off) c_off = (int64_t)(toff - z_off);
              }
              if (c_off >= 0 && c_off + ssa_aux(s, u) == zsize) {
                ssa_set_aux(s, &s->values[vid], c_off);
                if (c_off == 0) { s->values[vid].dead = true; s->values[vid].effect = false; }
                changed = true;
                break;
              }
            } else if (u->op == SO_STORE && u->b < 0) {
              continue;
            } else if (u->op == SO_LOAD) {
              uint32_t loff; bool lin; int64_t foff;
              if (z_sret) {
                if (u->b >= 0 || !ssa_frame_offset(s, u->a, &foff)) break;
              } else if (ssa_region_access(s, u->a, ssa_aux(s, u), ssa_access_size(s, u), &loff, &lin) == r_z) {
                break;
              }
            } else if (ssa_pure(s, u)) {
              continue;
            } else {
              break;
            }
          }
        }
      }
    }
  }
  if (changed) return true;
  /* Pass 2 (Rule C): single-use terminal frame copy directly into sret or another
     non-escaping frame region when all writes to r_src live cleanly in this block. */
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    for (int32_t vid = s->blocks[b].first_val; vid >= 0 && !s->failed; vid = s->val_links[vid].next) {
      const SsaValue *v = &s->values[vid];
      if (v->dead || v->op != SO_COPYMEM || ssa_aux(s, v) <= 0) continue;
      uint64_t sz = (uint64_t)ssa_aux(s, v);
      uint32_t src_off; bool src_in;
      int32_t r_src = ssa_region_access(s, v->b, 0, sz, &src_off, &src_in);
      if (r_src < 0 || !src_in || src_off != 0 || sz != s->regions[r_src].size ||
          (state[r_src] & REGION_ESCAPED) || read_count[r_src] != 1 || write_block[r_src] != b)
        continue;
      bool dst_sret = ssa_is_sret_load(s, v->a);
      uint32_t dst_off = 0; bool dst_in = false;
      int32_t r_dst = dst_sret ? -1 : ssa_region_access(s, v->a, 0, sz, &dst_off, &dst_in);
      if (!dst_sret && (r_dst < 0 || !dst_in || r_dst == r_src || (state[r_dst] & REGION_ESCAPED)))
        continue;
      /* Ensure no write to r_src occurs after vid in block b, and locate first write. */
      int32_t first_w = -1;
      bool ok = true;
      for (int32_t wid = s->val_links[vid].next; wid >= 0 && ok; wid = s->val_links[wid].next) {
        const SsaValue *w = &s->values[wid];
        if (w->dead) continue;
        if ((w->op == SO_STORE && w->b < 0) || w->op == SO_COPYMEM || w->op == SO_ZEROMEM) {
          uint32_t at; bool in;
          int32_t rw = ssa_region_access(s, w->a, w->op == SO_STORE ? ssa_aux(s, w) : 0, ssa_access_size(s, w), &at, &in);
          if (rw == r_src) ok = false;
        }
      }
      for (int32_t wid = s->blocks[b].first_val; wid >= 0 && wid != vid && ok; wid = s->val_links[wid].next) {
        const SsaValue *w = &s->values[wid];
        if (w->dead) continue;
        bool writes_src = false;
        if ((w->op == SO_STORE && w->b < 0) || w->op == SO_COPYMEM || w->op == SO_ZEROMEM) {
          uint32_t at; bool in;
          int32_t rw = ssa_region_access(s, w->a, w->op == SO_STORE ? ssa_aux(s, w) : 0, ssa_access_size(s, w), &at, &in);
          if (rw == r_src) {
            if (!in) { ok = false; break; }
            writes_src = true;
            if (first_w < 0) first_w = wid;
          }
        }
        if (first_w < 0) continue;
        if (writes_src) {
          if (w->op == SO_COPYMEM) {
            int64_t foff; uint32_t at; bool in;
            if (dst_sret) { if (!ssa_frame_offset(s, w->b, &foff)) ok = false; }
            else if (ssa_region_access(s, w->b, 0, (uint64_t)ssa_aux(s, w), &at, &in) == r_dst) ok = false;
          }
          continue;
        }
        if (ssa_pure(s, w)) continue;
        if (w->op == SO_LOAD) {
          if (ssa_is_sret_load(s, wid)) continue;
          int64_t foff; uint32_t at; bool in;
          if (dst_sret) { if (w->b >= 0 || !ssa_frame_offset(s, w->a, &foff)) ok = false; }
          else if (ssa_region_access(s, w->a, ssa_aux(s, w), ssa_access_size(s, w), &at, &in) == r_dst) ok = false;
          continue;
        }
        if ((w->op == SO_STORE && w->b < 0) || w->op == SO_COPYMEM || w->op == SO_ZEROMEM) {
          uint32_t at; bool in;
          int32_t rw = ssa_region_access(s, w->a, w->op == SO_STORE ? ssa_aux(s, w) : 0, ssa_access_size(s, w), &at, &in);
          if (dst_sret) { if (rw < 0 || !in || (state[rw] & REGION_ESCAPED)) ok = false; }
          else if (rw == r_dst) ok = false;
          if (ok && w->op == SO_COPYMEM) {
            int64_t foff;
            if (dst_sret) { if (!ssa_frame_offset(s, w->b, &foff)) ok = false; }
            else if (ssa_region_access(s, w->b, 0, (uint64_t)ssa_aux(s, w), &at, &in) == r_dst) ok = false;
          }
          continue;
        }
        ok = false;
      }
      if (!ok || first_w < 0) continue;
      int32_t dst_val = -1;
      if (dst_sret) {
        int32_t cur_dst = ssa_resolve(s, v->a);
        bool dom_before = s->values[cur_dst].block != b;
        if (!dom_before) {
          for (int32_t mid = s->blocks[b].first_val; mid >= 0 && mid != first_w; mid = s->val_links[mid].next)
            if (mid == cur_dst) { dom_before = true; break; }
        }
        if (dom_before) {
          dst_val = cur_dst;
        } else {
          int32_t slot_addr = ssa_insert(s, b, first_w, SO_FRAME, -1, -1, (int32_t)s->return_slot, 0);
          if (s->failed) return changed;
          int64_t ptr_mem = SSA_MEM((s->ctx->rv32 || s->ctx->t32 || s->ctx->wasm) ? 32 : 64, 0, 0);
          dst_val = ssa_insert(s, b, first_w, SO_LOAD, slot_addr, -1, 0, ptr_mem);
          if (s->failed) return changed;
        }
      } else {
        dst_val = ssa_insert(s, b, first_w, SO_FRAME, -1, -1, (int32_t)s->regions[r_dst].offset + (int32_t)dst_off, 0);
        if (s->failed) return changed;
      }
      for (int32_t wid = first_w; wid >= 0 && wid != vid && !s->failed; wid = s->val_links[wid].next) {
        SsaValue *w = &s->values[wid];
        if (w->dead) continue;
        if ((w->op == SO_STORE && w->b < 0) || w->op == SO_COPYMEM || w->op == SO_ZEROMEM) {
          uint32_t rel; bool in;
          int32_t rw = ssa_region_access(s, w->a, w->op == SO_STORE ? ssa_aux(s, w) : 0, ssa_access_size(s, w), &rel, &in);
          if (rw != r_src || !in) continue;
          if (w->op == SO_STORE) {
            w->a = dst_val;
            ssa_set_aux(s, w, (int64_t)rel);
          } else {
            int32_t target_addr = dst_val;
            if (rel) {
              target_addr = ssa_insert(s, b, wid, SO_LEA, dst_val, -1, (int64_t)rel, 0);
              if (s->failed) return changed;
            }
            s->values[wid].a = target_addr;
            if (s->values[wid].op == SO_COPYMEM) ssa_set_aux2(s, &s->values[wid], 0);
          }
        }
      }
      s->values[vid].dead = true;
      s->values[vid].effect = false;
      return true;
    }
  }
  return changed;
}
bool ssa_forward(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t regions = s->region_count;
  if (!regions) return false;
  uint8_t *state = ssa_temp(s, regions);
  int32_t *track_id = ssa_temp(s, (size_t)regions * sizeof(int32_t));
  SsaKnown *known = NULL;
  uint32_t known_count = 0, known_capacity = 0;
  bool changed = false;
  if (!state || !track_id) { ssa_out_of_memory(s); goto done; }
  bool any_copymem = ssa_classify_regions(s, order, n, state);
  uint32_t track_count = 0;
  bool has_unread = false;
  for (uint32_t r = 0; r < regions; ++r) {
    track_id[r] = -1;
    if (!(state[r] & REGION_ESCAPED)) {
      if (s->regions[r].size <= SSA_TRACKED) track_id[r] = (int32_t)track_count++;
      if (!(state[r] & REGION_READ)) has_unread = true;
    }
  }
  if (track_count) {
  uint32_t *writer = ssa_temp(s, (size_t)track_count * 3 * sizeof(uint32_t) + (size_t)track_count + (size_t)n);
  uint32_t *reg_size = writer ? writer + track_count : NULL;
  uint32_t *touched_stamp = reg_size ? reg_size + track_count : NULL;
  uint8_t *has_saved = touched_stamp ? (uint8_t *)(touched_stamp + track_count) : NULL;
  uint8_t *block_has_mem = has_saved ? has_saved + track_count : NULL;
  if (!writer) { ssa_out_of_memory(s); goto done; }
  for (uint32_t r = 0; r < regions; ++r)
    if (track_id[r] >= 0) reg_size[track_id[r]] = (uint32_t)s->regions[r].size;
  for (uint32_t t = 0; t < track_count; ++t) { writer[t] = UINT32_MAX; touched_stamp[t] = 0; has_saved[t] = 0; }
  bool any_writer = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    uint8_t has_mem = 0;
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      uint8_t op = v->op;
      if (op != SO_LOAD && op != SO_STORE && op != SO_COPYMEM && op != SO_ZEROMEM) continue;
      has_mem = 1;
      if ((op != SO_STORE || v->b >= 0) && op != SO_COPYMEM && op != SO_ZEROMEM) continue;
      bool inside;
      uint32_t at;
      int32_t r = ssa_region_access(s, v->a, op == SO_STORE ? ssa_aux(s, v) : 0, ssa_access_size(s, v), &at, &inside);
      if (r >= 0 && track_id[r] >= 0) {
        uint32_t tr = (uint32_t)track_id[r];
        writer[tr] = writer[tr] == UINT32_MAX || writer[tr] == order[i] ? order[i] : UINT32_MAX - 1;
        any_writer = true;
      }
    }
    block_has_mem[i] = has_mem;
  }
  if (any_writer) {
  int32_t *owner = ssa_temp(s, (size_t)track_count * (2 * SSA_TRACKED * sizeof(int32_t) + sizeof(uint32_t)));
  int32_t *saved = owner ? owner + (size_t)track_count * SSA_TRACKED : NULL;
  uint32_t *touched = owner ? (uint32_t *)(saved + (size_t)track_count * SSA_TRACKED) : NULL, touched_count = 0;
  if (!owner || !saved || !touched) { ssa_out_of_memory(s); goto done; }
#define SSA_FWD_ENSURE(tr_) do {                                                                             \
  uint32_t _tr = (tr_);                                                                                      \
  if (touched_stamp[_tr] != stamp) {                                                                         \
    touched_stamp[_tr] = stamp;                                                                              \
    touched[touched_count++] = _tr;                                                                          \
    uint32_t _sz = reg_size[_tr];                                                                            \
    if (_sz) {                                                                                               \
      if (has_saved[_tr] && ssa_dominates(s, writer[_tr], b))                                                \
        memcpy(owner + (size_t)_tr * SSA_TRACKED, saved + (size_t)_tr * SSA_TRACKED, (size_t)_sz * sizeof(int32_t)); \
      else                                                                                                   \
        memset(owner + (size_t)_tr * SSA_TRACKED, 0xff, (size_t)_sz * sizeof(int32_t));                      \
    }                                                                                                        \
  }                                                                                                          \
} while (0)
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    if (!block_has_mem[i]) continue;
    uint32_t b = order[i];
    uint32_t stamp = i + 1;
    touched_count = 0;
    uint32_t local = known_count; /* entries from here on belong to this block */
    for (int32_t id = s->blocks[b].first_val, next_id; id >= 0 && !s->failed; id = next_id) {
      next_id = s->val_links[id].next;
      SsaValue *v = &s->values[id];
      if (v->op != SO_LOAD && v->op != SO_STORE && v->op != SO_COPYMEM && v->op != SO_ZEROMEM) continue;
      bool inside;
      uint32_t at;
      uint64_t size = ssa_access_size(s, v);
      /* A copy out of a tracked region. */
      if (v->op == SO_COPYMEM) {
        uint32_t from;
        int32_t source = ssa_region_access(s, v->b, 0, size, &from, &inside), target;
        uint32_t to;
        bool target_inside;
        target = ssa_region_access(s, v->a, 0, size, &to, &target_inside);
        int32_t repl = id;
        if (source >= 0 && inside && track_id[source] >= 0 && !(state[source] & REGION_SIMD) &&
            target != source) {
          SSA_FWD_ENSURE((uint32_t)track_id[source]);
          if (ssa_copy_known(s, b, id, owner + (size_t)track_id[source] * SSA_TRACKED + from, known, &repl)) {
            changed = true;
            next_id = repl; /* the new stores update what the destination holds */
            continue;
          }
        }
        if (target >= 0 && target_inside && track_id[target] >= 0 && !(state[target] & REGION_SIMD) &&
            ssa_snapshot_copy(s, order, n, target, to, b, id, &repl)) {
          changed = true;
          next_id = repl;
          continue;
        }
        /* A rejected forwarding attempt may still grow the value array. */
        if (s->failed) break;
        v = &s->values[id];
      }
      if (s->failed) break;
      /* Copy expansion can grow the value array even when it cannot finish. */
      v = &s->values[id];
      if (v->op == SO_LOAD && v->b >= 0) continue;
      int32_t r = ssa_region_access(s, v->a, v->op == SO_LOAD || v->op == SO_STORE ? ssa_aux(s, v) : 0, size, &at, &inside);
      if (r < 0 || !inside || track_id[r] < 0) continue;
      uint32_t tr = (uint32_t)track_id[r];
      SSA_FWD_ENSURE(tr);
      int32_t *bytes = owner + (size_t)tr * SSA_TRACKED + at;
      if (v->op == SO_LOAD) {
        unsigned bits = (unsigned)(ssa_aux2(s, v) & 0xff);
        bool sign = ssa_aux2(s, v) >> 8 & 1, floating = ssa_aux2(s, v) >> 9 & 1;
        bool zero = true;
        for (uint32_t j = 0; j < size; ++j) zero = zero && bytes[j] == SSA_ZERO;
        if (zero) {
          v->op = SO_CONST; v->a = v->b = v->c = -1; ssa_set_aux(s, v, 0); ssa_set_aux2(s, v, 0); v->effect = false;
          changed = true;
          continue;
        }
        int32_t e = bytes[0];
        if (e >= 0 && !floating && size < known[e].width && !(known[e].type >> 9 & 1) &&
            at >= known[e].offset && at + size <= known[e].offset + known[e].width &&
            !((uint32_t)e < local && s->values[known[e].value].op != SO_CONST && s->regions[r].size > 32)) {
          /* Narrower integer load contained inside one wider integer store
             (e.g. T!Err payload or u16 field read from a copied 32/64-bit word). */
          bool whole = true;
          for (uint32_t j = 0; j < size; ++j) whole = whole && bytes[j] == e;
          if (whole) {
            int32_t src_val = known[e].value;
            unsigned shift = (at - known[e].offset) * 8;
            if (shift) {
              int32_t sc = ssa_insert(s, b, id, SO_CONST, -1, -1, shift, 0);
              src_val = ssa_insert(s, b, id, SO_SHR, src_val, sc, 0, 0);
              if (s->failed) break;
              v = &s->values[id];
            }
            v->op = SO_EXT; v->a = src_val; v->b = v->c = -1; ssa_set_aux(s, v, bits); ssa_set_aux2(s, v, sign); v->effect = false; v->cls = SC_INT;
            changed = true;
            continue;
          }
        }
        if (e < 0 || known[e].offset != at || known[e].width != size) {
          if (!floating && size <= 8 && ssa_compose_load(s, b, id, bytes, at, size, sign, known, local, s->regions[r].size))
            changed = true;
          continue;
        }
        /* Across blocks only constants and small structs: other values would
           stay live through the gap and cost registers or spills. */
        if ((uint32_t)e < local && s->values[known[e].value].op != SO_CONST && s->regions[r].size > 32) continue;
        bool whole = true;
        for (uint32_t j = 0; j < size; ++j) whole = whole && bytes[j] == e;
        int64_t stored = known[e].type;
        if (!whole || (stored & 0xff) != bits) continue;
        /* A snapshot stores float fields through integer registers. */
        if (floating && !(stored >> 9 & 1) && (bits == 32 || bits == 64) && s->values[known[e].value].cls == SC_INT) {
          v->op = SO_BITS; v->a = known[e].value; v->b = v->c = -1; ssa_set_aux(s, v, 0); ssa_set_aux2(s, v, 0); v->effect = false;
          changed = true;
          continue;
        }
        if ((stored >> 9 & 1) != floating) continue;
        if (floating || bits == 64) ssa_replace(s, (uint32_t)id, known[e].value);
        else { v->op = SO_EXT; v->a = known[e].value; v->b = v->c = -1; ssa_set_aux(s, v, bits); ssa_set_aux2(s, v, sign); v->effect = false; v->cls = SC_INT; }
        changed = true;
        continue;
      }
      int32_t fill = SSA_UNKNOWN;
      if (v->op == SO_ZEROMEM) fill = SSA_ZERO;
      else if (v->op == SO_STORE && v->b < 0) {
        known = ssa_grow_temp(s, known, &known_capacity, known_count + 1, sizeof(SsaKnown));
        if (s->failed) break;
        known[known_count] = (SsaKnown){v->c, at, (uint32_t)size, ssa_aux2(s, v)};
        fill = (int32_t)known_count++;
      }
      for (uint32_t j = 0; j < size; ++j) bytes[j] = fill;
    }
    for (uint32_t t = 0; t < touched_count; ++t) {
      uint32_t tr = touched[t];
      uint32_t sz = reg_size[tr];
      if (writer[tr] == b && sz && owner[(size_t)tr * SSA_TRACKED] != SSA_UNKNOWN) {
        memcpy(saved + (size_t)tr * SSA_TRACKED, owner + (size_t)tr * SSA_TRACKED, (size_t)sz * sizeof(int32_t));
        has_saved[tr] = 1;
      }
    }
  }
#undef SSA_FWD_ENSURE
  }
  }
  if (s->failed) goto done;
  if (any_copymem && ssa_elide_large_copies(s, order, n, state)) changed = true;
  if (s->failed) goto done;
  /* Stores to regions nothing reads any more. Without a forwarded load the
     classification from the start still holds. */
  if (changed) {
    any_copymem = ssa_classify_regions(s, order, n, state);
    has_unread = false;
    for (uint32_t r = 0; r < regions; ++r)
      if (!(state[r] & (REGION_ESCAPED | REGION_READ))) { has_unread = true; break; }
  }
  if (has_unread) {
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    SSA_FOR_VAL_SAFE(s, block, id, nxt) {
      SsaValue *v = &s->values[id];
      if (v->op == SO_STORE || v->op == SO_COPYMEM || v->op == SO_ZEROMEM) {
        bool inside;
        uint32_t at;
        int32_t r = ssa_region_access(s, v->a, v->op == SO_STORE ? ssa_aux(s, v) : 0, ssa_access_size(s, v), &at, &inside);
        if (r >= 0 && inside && !(state[r] & (REGION_ESCAPED | REGION_READ)) && (v->op != SO_STORE || v->b < 0)) {
          v->dead = true;
          ssa_block_unlink(s, b, (uint32_t)id);
          changed = true;
        }
      }
    }
  }
  }
  if (any_copymem) ssa_disjoint_copies(s, order, n, state);
done:
  return changed;
}

/* Intra-block and cross-block Dead Store Elimination (DSE) for both frame and
   heap/struct/slice stores: removes stores overwritten before any aliasing read
   within the same block or across all post-dominating successor paths. */
typedef struct {
  int32_t root;   /* -2 = canonical SO_FRAME space, >= 0 = SSA pointer root */
  int32_t idx;    /* -1 = constant offset, >= 0 = SSA index */
  uint8_t scale;
  uint8_t tbaa;
  uint8_t is_frame;
  uint8_t exact;
  int64_t disp;
  uint32_t width;
} DseLoc;

static bool dse_loc(Ssa *s, const SsaValue *v, DseLoc *out) {
  unsigned bits = (unsigned)(ssa_aux2(s, v) & 0xff);
  if (v->op == SO_VLOAD_VEC || v->op == SO_VSTORE_VEC) bits = 128;
  uint32_t w = bits / 8;
  if (w == 0) return false;
  int64_t disp = ssa_aux(s, v);
  int32_t idx = -1;
  uint8_t scale = 1;
  if (v->b >= 0) {
    uint64_t ic = 0;
    if (ssa_is_const(s, v->b, &ic)) {
      disp += (int64_t)ic * (int64_t)v->scale;
    } else {
      idx = ssa_resolve(s, v->b);
      scale = v->scale;
    }
  }
  int64_t roff = 0;
  bool exact = false;
  int32_t r = ssa_ptr_root_off(s, v->a, &roff, &exact);
  if (r < 0) {
    r = ssa_resolve(s, v->a);
    if (r < 0) return false;
    roff = 0;
    exact = true;
  }
  disp += roff;
  uint8_t is_frame = 0;
  if (s->values[r].op == SO_FRAME) {
    disp += ssa_aux(s, &s->values[r]);
    r = -2;
    is_frame = 1;
  }
  *out = (DseLoc){.root = r, .idx = idx, .scale = scale, .tbaa = (uint8_t)v->tbaa,
                  .is_frame = is_frame, .exact = exact ? 1u : 0u, .disp = disp, .width = w};
  return true;
}

static bool dse_covers(const DseLoc *killer, const DseLoc *victim) {
  if (killer->root != victim->root || killer->idx != victim->idx || killer->scale != victim->scale)
    return false;
  if (!killer->exact || !victim->exact) return false;
  return killer->disp <= victim->disp &&
         killer->disp + (int64_t)killer->width >= victim->disp + (int64_t)victim->width;
}

static bool dse_may_alias(const Ssa *s, const DseLoc *a, const DseLoc *b) {
  if (a->tbaa && b->tbaa && a->tbaa != b->tbaa) return false;
  if (a->root == b->root && a->idx == b->idx && a->scale == b->scale && a->exact && b->exact) {
    if (a->disp + (int64_t)a->width <= b->disp || b->disp + (int64_t)b->width <= a->disp)
      return false;
    return true;
  }
  if (a->is_frame && !b->is_frame && b->root >= 0 &&
      (s->values[b->root].op == SO_PARAM || s->values[b->root].op == SO_SYMBOL))
    return false;
  if (b->is_frame && !a->is_frame && a->root >= 0 &&
      (s->values[a->root].op == SO_PARAM || s->values[a->root].op == SO_SYMBOL))
    return false;
  return true;
}

static bool dse_is_trap_op(uint8_t op) {
  switch (op) {
  case SO_CHECK: case SO_CHECK_SHL: case SO_ADDO: case SO_SUBO:
  case SO_MULO: case SO_DIV: case SO_REM:
    return true;
  default:
    return false;
  }
}

static bool dse_is_hard_barrier(const SsaValue *v) {
  if (v->op == SO_STORE || v->op == SO_LOAD || v->op == SO_VLOAD_VEC || dse_is_trap_op(v->op))
    return false;
  return v->effect || (ssa_op_info[v->op].flags & (SSA_OP_EFFECT | SSA_OP_WRITES_MEM)) != 0;
}

static bool dse_block_kills(Ssa *s, uint32_t b, const DseLoc *victim, unsigned depth) {
  SsaBlock *block = &s->blocks[b];
  for (int32_t id = block->first_val; id >= 0; id = s->val_links[id].next) {
    SsaValue *u = &s->values[id];
    if (u->dead) continue;
    if (u->op == SO_STORE) {
      DseLoc kl;
      if (dse_loc(s, u, &kl) && dse_covers(&kl, victim)) return true;
      continue;
    }
    if (u->op == SO_ZEROMEM && ssa_aux(s, u) > 0 && victim->idx < 0) {
      int64_t zoff = 0; bool zex = false;
      int32_t zr = ssa_ptr_root_off(s, u->a, &zoff, &zex);
      if (zr >= 0 && zex) {
        if (s->values[zr].op == SO_FRAME) { zoff += ssa_aux(s, &s->values[zr]); zr = -2; }
        if (zr == victim->root && zoff <= victim->disp &&
            zoff + ssa_aux(s, u) >= victim->disp + (int64_t)victim->width)
          return true;
      }
      return false;
    }
    if (u->op == SO_LOAD || u->op == SO_VLOAD_VEC) {
      DseLoc ll;
      if (!dse_loc(s, u, &ll) || dse_may_alias(s, &ll, victim)) return false;
      continue;
    }
    if (dse_is_hard_barrier(u)) return false;
    if (!victim->is_frame && dse_is_trap_op(u->op)) return false;
  }
  if (depth == 0) return false;
  if (block->kind == SB_PLAIN) {
    uint32_t s0 = block->succ[0];
    if (s0 == b || s0 == UINT32_MAX || s->blocks[s0].preds.count != 1 || s->blocks[s0].order <= block->order)
      return false;
    return dse_block_kills(s, s0, victim, depth - 1);
  }
  if (block->kind == SB_IF) {
    uint32_t s0 = block->succ[0], s1 = block->succ[1];
    if (s0 == b || s1 == b || s0 == UINT32_MAX || s1 == UINT32_MAX ||
        s->blocks[s0].preds.count != 1 || s->blocks[s1].preds.count != 1 ||
        s->blocks[s0].order <= block->order || s->blocks[s1].order <= block->order)
      return false;
    return dse_block_kills(s, s0, victim, depth - 1) && dse_block_kills(s, s1, victim, depth - 1);
  }
  return false;
}

bool ssa_dse(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->debug_mode) return false;
  bool changed = false;
  uint32_t killed = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    DseLoc live_kills[32];
    uint32_t kc = 0;
    bool can_cross = (block->kind == SB_PLAIN || block->kind == SB_IF);
    /* Tail stores (no intervening barrier/aliasing read to end of block) can
       check post-dominating successors. Track reads seen from the tail back. */
    DseLoc tail_loads[32];
    uint32_t tlc = 0;
    bool tail_hard_barrier = false;
    bool tail_trap = false;
    for (int32_t id = block->last_val; id >= 0; id = s->val_links[id].prev) {
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if (v->op == SO_STORE) {
        DseLoc sl;
        if (!dse_loc(s, v, &sl)) continue;
        bool dead = false;
        for (uint32_t k = 0; k < kc; ++k) {
          if (dse_covers(&live_kills[k], &sl)) { dead = true; break; }
        }
        if (!dead && can_cross && !tail_hard_barrier && (sl.is_frame || !tail_trap)) {
          bool aliased_in_tail = false;
          for (uint32_t l = 0; l < tlc; ++l) {
            if (dse_may_alias(s, &tail_loads[l], &sl)) { aliased_in_tail = true; break; }
          }
          if (!aliased_in_tail) {
            if (block->kind == SB_PLAIN && block->succ[0] != b && block->succ[0] != UINT32_MAX &&
                s->blocks[block->succ[0]].preds.count == 1 && s->blocks[block->succ[0]].order > block->order) {
              dead = dse_block_kills(s, block->succ[0], &sl, 1);
            } else if (block->kind == SB_IF && block->succ[0] != b && block->succ[1] != b &&
                       block->succ[0] != UINT32_MAX && block->succ[1] != UINT32_MAX &&
                       s->blocks[block->succ[0]].preds.count == 1 && s->blocks[block->succ[1]].preds.count == 1 &&
                       s->blocks[block->succ[0]].order > block->order && s->blocks[block->succ[1]].order > block->order) {
              dead = dse_block_kills(s, block->succ[0], &sl, 1) &&
                     dse_block_kills(s, block->succ[1], &sl, 1);
            }
          }
        }
        if (dead) {
          v->dead = true;
          v->effect = false;
          changed = true;
          ++killed;
          continue;
        }
        if (kc < 32) live_kills[kc++] = sl;
        continue;
      }
      if (v->op == SO_LOAD || v->op == SO_VLOAD_VEC) {
        DseLoc ll;
        bool ok = dse_loc(s, v, &ll);
        uint32_t kept = 0;
        for (uint32_t k = 0; k < kc; ++k) {
          if (ok && !dse_may_alias(s, &ll, &live_kills[k])) live_kills[kept++] = live_kills[k];
        }
        kc = kept;
        if (!ok || tlc >= 32) tail_hard_barrier = true;
        else tail_loads[tlc++] = ll;
        continue;
      }
      if (dse_is_hard_barrier(v)) {
        kc = 0;
        tail_hard_barrier = true;
        continue;
      }
      if (dse_is_trap_op(v->op)) {
        uint32_t kept = 0;
        for (uint32_t k = 0; k < kc; ++k)
          if (live_kills[k].is_frame) live_kills[kept++] = live_kills[k];
        kc = kept;
        tail_trap = true;
        continue;
      }
    }
  }
  if (killed && s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: eliminated %u dead stores\n", s->f->name, killed);
  return changed;
}
