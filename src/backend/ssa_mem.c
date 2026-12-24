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
              } else if (pre == 0 && suf > 0) {
                int32_t addr = ssa_value(s, b, SO_LEA, SC_INT, z->a, -1, -1, suf_off - zoff, 0);
                if (!s->failed) {
                  s->values[addr].scale = 1;
                  s->values[zid].a = addr;
                  ssa_set_aux(s, &s->values[zid], suf);
                  ssa_block_insert_before(s, b, zid, (uint32_t)addr);
                  changed = true;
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
  if (!s->failed) {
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
      /* Scan `db` along sole-predecessor SB_PLAIN chains (plus an optional
         `size_v != 0` branch) for an exact full overwrite of [phi_id, phi_id + size)
         before any read or escape of `phi_id` or any address derived from it. */
      bool overwritten = false;
      uint32_t scan_b = db_id;
      int32_t derived[16];
      uint32_t derived_n = 0;
      derived[derived_n++] = phi_id;
      if (aligned != phi_id) derived[derived_n++] = aligned;
      bool used_nz_branch = false;
      for (unsigned hop = 0; hop < 8 && !overwritten; ++hop) {
        SsaBlock *sb = &s->blocks[scan_b];
        bool blocked = false;
        SSA_FOR_VAL(s, sb, uid) {
          SsaValue *u = &s->values[uid];
          if (u->dead || u->op == SO_PHI) continue;
          bool dst_matches = u->a == phi_id;
          if (!dst_matches && u->a >= 0 && s->values[u->a].op == SO_LEA &&
              s->values[u->a].a == phi_id && ssa_aux(s, &s->values[u->a]) == 0) {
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
          if (nxt == scan_b || nxt == db_id || nxt >= s->block_count ||
              s->blocks[nxt].preds.count != 1) break;
          scan_b = nxt;
          continue;
        }
        if (!is_fill || used_nz_branch || sb->kind != SB_IF || sb->control < 0) break;
        /* Allow `if size_v != 0 goto copy_b` (when size_v == 0, SO_FILLMEM is a no-op). */
        SsaValue *cv = &s->values[sb->control];
        uint64_t zero_c = 1;
        uint32_t nz_succ = UINT32_MAX;
        if (cv->op == SO_CMP && cv->a == size_v && ssa_is_const(s, cv->b, &zero_c) && zero_c == 0) {
          if (cv->cond == CC_NE || cv->cond == CC_A || cv->cond == CC_G) nz_succ = sb->succ[0];
          else if (cv->cond == CC_E) nz_succ = sb->succ[1];
        } else if (sb->control == size_v) {
          nz_succ = sb->succ[0];
        }
        if (nz_succ == UINT32_MAX || nz_succ == scan_b || nz_succ == db_id ||
            nz_succ >= s->block_count || s->blocks[nz_succ].preds.count != 1) break;
        used_nz_branch = true;
        scan_b = nz_succ;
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
  size_t bit_words = ((size_t)s->value_count + 63) / 64;
  uint64_t *frame_bits = bit_words ? ssa_temp_zero(s, bit_words * sizeof(uint64_t)) : NULL;
  if (bit_words && !frame_bits) { ssa_out_of_memory(s); return false; }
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
        frame_bits[(uint32_t)id >> 6] |= UINT64_C(1) << ((uint32_t)id & 63);
        continue;
      }
      if (op == SO_LEA && v->b < 0) {
        if (v->a >= 0 && ((frame_bits[(uint32_t)v->a >> 6] >> ((uint32_t)v->a & 63)) & 1))
          frame_bits[(uint32_t)id >> 6] |= UINT64_C(1) << ((uint32_t)id & 63);
        continue;
      }
      if (op == SO_COPY) {
        int64_t dummy;
        if (v->a >= 0 && (((frame_bits[(uint32_t)v->a >> 6] >> ((uint32_t)v->a & 63)) & 1) ||
                          ssa_frame_offset(s, v->a, &dummy)))
          frame_bits[(uint32_t)id >> 6] |= UINT64_C(1) << ((uint32_t)id & 63);
        continue;
      }
      if (op == SO_CONST || op == SO_PARAM || op == SO_SYMBOL || op == SO_THREAD_PTR)
        continue;
      if (op == SO_COPYMEM && !ssa_aux2(s, v)) any_copymem = true;
#define CLASSIFY_OP(operand_, is_addr_, is_src_, check_bits_)                                              \
  do {                                                                                                     \
    int32_t opnd_ = (operand_);                                                                            \
    if (opnd_ < 0) break;                                                                                  \
    if ((check_bits_) && !((frame_bits[(uint32_t)opnd_ >> 6] >> ((uint32_t)opnd_ & 63)) & 1)) break;       \
    int64_t offset_;                                                                                       \
    if (!ssa_frame_offset(s, opnd_, &offset_)) break;                                                      \
    int32_t r_ = ssa_region(s, offset_);                                                                   \
    if (r_ < 0) break;                                                                                     \
    bool address_ = (is_addr_), source_ = (is_src_);                                                       \
    bool memory_ = ((op == SO_LOAD || op == SO_STORE) && address_ && v->b < 0) ||                          \
                   ((op == SO_COPYMEM || op == SO_ZEROMEM) && address_) || (op == SO_COPYMEM && source_);  \
    uint32_t at_;                                                                                          \
    bool inside_ = false;                                                                                  \
    if (memory_) ssa_region_access(s, opnd_, source_ || op == SO_COPYMEM || op == SO_ZEROMEM ? 0 : ssa_aux(s, v), \
                                   ssa_access_size(s, v), &at_, &inside_);                                    \
    if (!memory_ || !inside_) {                                                                            \
      state[r_] |= REGION_ESCAPED;                                                                         \
      if (((op == SO_BYTE_COUNT || op == SO_SUM || op == SO_AXPY || op == SO_SVECTOR) && address_) ||      \
          (op == SO_COPYN && source_) || (op == SO_SIMD && !address_) || op == SO_SIMD_CMP)                \
        state[r_] |= REGION_READ;                                                                          \
      if (op == SO_SIMD || op == SO_SIMD_CMP) { state[r_] |= REGION_SIMD; any_simd = true; }               \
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
        int64_t offset;
        int32_t r = ssa_frame_offset(s, opnd, &offset) ? ssa_region(s, offset) : -1;
        if (r >= 0) state[r] |= REGION_ESCAPED;
      }
    }
  }
  /* Propagate REGION_SIMD across 16/32-byte SO_COPYMEM so ssa_snapshot_copy
     keeps vector loads/stores intact for ssa_promote_simd. */
  if (!any_simd) return any_copymem;
  bool simd_changed = true;
  for (unsigned pass = 0; pass < 4 && simd_changed; ++pass) {
    simd_changed = false;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, id) {
        SsaValue *v = &s->values[id];
        if (v->op != SO_COPYMEM || (ssa_aux(s, v) != 16 && ssa_aux(s, v) != 32)) continue;
        int64_t doff = 0, soff = 0;
        int32_t dr = v->a >= 0 && ssa_frame_offset(s, v->a, &doff) ? ssa_region(s, doff) : -1;
        int32_t sr = v->b >= 0 && ssa_frame_offset(s, v->b, &soff) ? ssa_region(s, soff) : -1;
        if (dr >= 0 && sr >= 0) {
          if ((state[dr] & REGION_SIMD) && !(state[sr] & REGION_SIMD)) { state[sr] |= REGION_SIMD; simd_changed = true; }
          if ((state[sr] & REGION_SIMD) && !(state[dr] & REGION_SIMD)) { state[dr] |= REGION_SIMD; simd_changed = true; }
        }
      }
    }
  }
  return any_copymem;
}
/* Replaces value `old_id` in block b with `count` new values. */
static void ssa_splice(Ssa *s, uint32_t b, int32_t old_id, const int32_t *items, uint32_t count) {
  for (uint32_t i = 0; i < count; ++i) ssa_block_insert_before(s, b, old_id, (uint32_t)items[i]);
  ssa_block_unlink(s, b, (uint32_t)old_id);
}
static bool ssa_address_facts(Ssa *s, int32_t id, unsigned *align, bool guard, unsigned depth);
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
static int32_t ssa_insert(Ssa *s, uint32_t b, int32_t before, SsaOp op, int32_t a, int32_t c, int64_t aux, int64_t aux2);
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
          int64_t ptr_mem = SSA_MEM((s->ctx->rv32 || s->ctx->t32) ? 32 : 64, 0, 0);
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
  int32_t *owner = ssa_temp(s, (size_t)track_count * (2 * SSA_TRACKED * sizeof(int32_t) + 3 * sizeof(uint32_t)));
  int32_t *saved = owner ? owner + (size_t)track_count * SSA_TRACKED : NULL;
  uint32_t *touched = owner ? (uint32_t *)(saved + (size_t)track_count * SSA_TRACKED) : NULL, touched_count = 0;
  uint32_t *saved_regions = touched ? touched + track_count : NULL, saved_count = 0;
  uint32_t *writer = saved_regions ? saved_regions + track_count : NULL;
  if (!owner || !saved || !touched || !saved_regions || !writer) { ssa_out_of_memory(s); goto done; }
  memset(owner, 0xff, (size_t)track_count * SSA_TRACKED * sizeof(int32_t));
  for (uint32_t t = 0; t < track_count; ++t) writer[t] = UINT32_MAX;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if ((v->op != SO_STORE || v->b >= 0) && v->op != SO_COPYMEM && v->op != SO_ZEROMEM) continue;
      bool inside;
      uint32_t at;
      int32_t r = ssa_region_access(s, v->a, v->op == SO_STORE ? ssa_aux(s, v) : 0, ssa_access_size(s, v), &at, &inside);
      if (r >= 0 && track_id[r] >= 0) {
        uint32_t tr = (uint32_t)track_id[r];
        writer[tr] = writer[tr] == UINT32_MAX || writer[tr] == order[i] ? order[i] : UINT32_MAX - 1;
      }
    }
  }
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    for (uint32_t t = 0; t < touched_count; ++t) {
      uint32_t tr = touched[t];
      memset(owner + (size_t)tr * SSA_TRACKED, 0xff, SSA_TRACKED * sizeof(int32_t));
    }
    touched_count = 0;
    uint32_t local = known_count; /* entries from here on belong to this block */
    for (uint32_t si = 0; si < saved_count; ++si) {
      uint32_t tr = saved_regions[si];
      if (!ssa_dominates(s, writer[tr], b)) continue;
      memcpy(owner + (size_t)tr * SSA_TRACKED, saved + (size_t)tr * SSA_TRACKED, SSA_TRACKED * sizeof(int32_t));
      touched[touched_count++] = tr;
    }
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
        if (source >= 0 && inside && track_id[source] >= 0 &&
            target != source && ssa_copy_known(s, b, id, owner + (size_t)track_id[source] * SSA_TRACKED + from, known, &repl)) {
          changed = true;
          next_id = repl; /* the new stores update what the destination holds */
          continue;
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
      int32_t *bytes = owner + (size_t)tr * SSA_TRACKED + at;
      bool seen = false;
      for (uint32_t t = 0; t < touched_count && !seen; ++t) seen = touched[t] == tr;
      if (!seen) touched[touched_count++] = tr;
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
      if (writer[tr] == b && owner[(size_t)tr * SSA_TRACKED] != SSA_UNKNOWN) {
        memcpy(saved + (size_t)tr * SSA_TRACKED, owner + (size_t)tr * SSA_TRACKED, SSA_TRACKED * sizeof(int32_t));
        saved_regions[saved_count++] = tr;
      }
    }
  }
  }
  if (s->failed) goto done;
  if (ssa_elide_large_copies(s, order, n, state)) changed = true;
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
/* Unsigned bounds of a value where `block` executes: arithmetic over
   constants, induction variables and the branch conditions that dominate
   the block, in the spirit of Go's prove pass. */
static bool ssa_nonnegative(Ssa *s, int32_t id, unsigned depth);
bool ssa_established(Ssa *s, uint32_t block, uint32_t before, int32_t a, int32_t b, Cond cond);
Cond ssa_negate(Cond c);
void ssa_range(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth);
bool ssa_select_min_of(Ssa *s, int32_t id, int32_t *out_a, int32_t *out_b);
static bool ssa_nonnegative(Ssa *s, int32_t id, unsigned depth) {
  if (id < 0 || depth > 6) return false;
  SsaValue *v = &s->values[id];
  uint64_t c;
  switch (v->op) {
  case SO_CONST: return v->cls == SC_INT && (int64_t)ssa_aux(s, v) >= 0;
  case SO_EXT: return !ssa_aux2(s, v) && ssa_aux(s, v) < 64;
  case SO_CMP: case SO_FCMP: return true;
  case SO_AND: return ssa_nonnegative(s, v->a, depth + 1) || ssa_nonnegative(s, v->b, depth + 1);
  case SO_SHR: return ssa_is_const(s, v->b, &c) && c > 0;
  case SO_LOAD: return !(ssa_aux2(s, v) >> 9 & 1) && !(ssa_aux2(s, v) >> 8 & 1) && (ssa_aux2(s, v) & 0xff) < 64;
  case SO_RESULT: return !s->ctx->rv32 && !s->ctx->t32 && ssa_aux2(s, v) && !(ssa_aux2(s, v) >> 8 & 1) && (ssa_aux2(s, v) & 0xff) < 64;
  case SO_ADDO: case SO_MULO:
    /* Checked signed arithmetic of non-negative values stays non-negative. */
    return ssa_aux2(s, v) && ssa_nonnegative(s, v->a, depth + 1) && ssa_nonnegative(s, v->b, depth + 1);
  case SO_PHI: {
    /* An induction variable: every operand non-negative or the phi plus a
       non-negative step through checked addition. */
    for (uint32_t i = 0; i < ssa_val_count(s, v); ++i) {
      int32_t op = (int32_t)s->lists[ssa_val_list(s, v) + i];
      SsaValue *o = &s->values[op];
      if (o->op == SO_ADDO && ssa_aux2(s, o) && o->a == id && ssa_nonnegative(s, o->b, depth + 1)) continue;
      /* Steps of signed loop counters stay below their exit bound. */
      if (o->op == SO_ADD && o->a == id && ssa_aux2(s, o) == 1) continue;
      if (!ssa_nonnegative(s, op, depth + 1)) return false;
    }
    return true;
  }
  default: return false;
  }
}
static bool ssa_fact(Ssa *s, uint32_t block, int32_t *compare, bool *holds, uint32_t *next) {
  /* The condition a single-predecessor block is reached under. */
  SsaBlock *b = &s->blocks[block];
  *next = b->idom;
  if (b->preds.count != 1) return false;
  SsaBlock *p = &s->blocks[b->preds.items[0]];
  if (p->kind != SB_IF || p->control < 0 || s->values[p->control].op != SO_CMP) return false;
  *compare = p->control;
  *holds = p->succ[0] == block;
  return p->succ[0] != p->succ[1];
}
/* The blocks a fact query for `id` visits: of the 64 nearest dominators of
   `block` (itself included), those that may carry a fact, nearest first.
   ssa_prove indexes facts by the values they compare, so a query visits
   only those; elsewhere it walks the dominator chain. Facts can vanish
   while proving, never appear, so callers still check ssa_fact. */
static uint32_t ssa_fact_blocks(Ssa *s, int32_t id, uint32_t block, uint32_t out[64]) {
  uint32_t count = 0;
  if (!s->fact_start || id < 0 || (uint32_t)id >= s->fact_value_count) {
    if (s->fact_start) return 0; /* created while proving: no fact compares it */
    uint32_t at = block;
    for (unsigned steps = 0; steps < 64 && at != UINT32_MAX; ++steps) {
      out[count++] = at;
      if (at == s->blocks[at].idom || !s->blocks[at].depth) break;
      at = s->blocks[at].idom;
    }
    return count;
  }
  uint32_t depth = s->blocks[block].depth;
  for (uint32_t i = s->fact_start[id]; i < s->fact_start[id + 1]; ++i) {
    uint32_t f = s->fact_blocks[i], fd = s->blocks[f].depth;
    if (fd > depth || depth - fd >= 64) continue;
    if (s->dom_enter[f] > s->dom_enter[block] || s->dom_leave[block] > s->dom_leave[f]) continue;
    /* Distinct dominators have distinct depths: insert nearest first. */
    uint32_t j = count++;
    while (j && s->blocks[out[j - 1]].depth < fd) { out[j] = out[j - 1]; --j; }
    out[j] = f;
  }
  return count;
}
/* Indexes every block entry fact by the values its comparison reads, and
   numbers the dominator tree so dominance is an interval test. */
static bool ssa_fact_index(Ssa *s, const uint32_t *order, uint32_t n) {
  uint32_t values = s->value_count, blocks = s->block_count ? s->block_count : 1;
  /* Reuse the intervals already computed by ssa_dominators when valid. */
  size_t dom_words = s->dom_valid ? 2 * (size_t)blocks : 5 * (size_t)blocks;
  s->dom_enter = ssa_temp(s, dom_words * sizeof(uint32_t));
  s->dom_leave = s->dom_enter ? s->dom_enter + blocks : NULL;
  s->fact_start = ssa_temp_zero(s, (size_t)((size_t)values + 2) * (sizeof(uint32_t)));
  if (!s->dom_enter || !s->fact_start || !n) {
    s->dom_enter = s->dom_leave = s->fact_start = NULL;
    return false;
  }
  if (s->dom_valid) {
    for (uint32_t b = 0; b < s->block_count; ++b) {
      s->dom_enter[b] = s->blocks[b].dom_in;
      s->dom_leave[b] = s->blocks[b].dom_out;
    }
  } else {
    ssa_dominator_numbers(s, order, n, s->dom_enter, s->dom_leave, s->dom_enter + 2 * blocks,
                          s->dom_enter + 3 * blocks, s->dom_enter + 4 * blocks);
  }
  for (int pass = 0; pass < 2; ++pass) {
    for (uint32_t b = 0; b < s->block_count; ++b) {
      int32_t compare; bool holds; uint32_t next;
      if (!ssa_fact(s, b, &compare, &holds, &next)) continue;
      SsaValue *cmp = &s->values[compare];
      int32_t operands[2] = {cmp->a, cmp->b};
      for (int k = 0; k < 2; ++k) {
        int32_t v = operands[k];
        if (v < 0 || (k && v == operands[0])) continue;
        if (!pass) ++s->fact_start[v + 2];
        else s->fact_blocks[s->fact_start[v + 1]++] = b;
      }
    }
    if (!pass) {
      for (uint32_t v = 0; v < values; ++v) s->fact_start[v + 2] += s->fact_start[v + 1];
      s->fact_blocks = ssa_temp(s, ((size_t)s->fact_start[values + 1] + 1) * sizeof(uint32_t));
      if (!s->fact_blocks) {
        s->fact_start = s->dom_enter = s->dom_leave = NULL;
        return false;
      }
    }
  }
  s->fact_value_count = values;
  return true;
}
static void ssa_range_compute(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth);
/* The result depends on the depth through the recursion limit, so the memo
   keys on it too and returns exactly what the computation would. */
void ssa_range(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth) {
  *lo = 0; *hi = UINT64_MAX;
  if (id < 0 || depth > 8) return;
  if (!s->range_memo) { ssa_range_compute(s, id, block, lo, hi, depth); return; }
  SsaRangeMemo *slot = &s->range_memo[((uint32_t)id * 9 + depth + block * 0x9e3779b1u) & (SSA_RANGE_MEMO - 1)];
  if (slot->stamp == s->range_stamp && slot->id == id && slot->block == block && slot->depth == depth) {
    *lo = slot->lo; *hi = slot->hi;
    return;
  }
  ssa_range_compute(s, id, block, lo, hi, depth);
  slot = &s->range_memo[((uint32_t)id * 9 + depth + block * 0x9e3779b1u) & (SSA_RANGE_MEMO - 1)];
  *slot = (SsaRangeMemo){id, block, depth, s->range_stamp, *lo, *hi};
}
bool ssa_established(Ssa *s, uint32_t block, uint32_t before, int32_t a, int32_t b, Cond cond);
Cond ssa_negate(Cond c);
void ssa_range(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth);
bool ssa_select_min_of(Ssa *s, int32_t id, int32_t *out_a, int32_t *out_b);
/* Match unsigned (x / c) * c (optionally wrapped in unsigned SO_EXT on the
   quotient or product when x already fits in the extended width). Returns
   the dividend id (or -1) and sets *out_c to the positive divisor c. */
static int32_t ssa_match_div_mul(Ssa *s, int32_t id, uint32_t block, unsigned depth, uint64_t *out_c) {
  if (id < 0 || depth > 8) return -1;
  uint64_t mul_mask = UINT64_MAX;
  SsaValue *mv = &s->values[id];
  if (mv->op == SO_EXT && !ssa_aux2(s, mv) && ssa_aux(s, mv) > 0 && ssa_aux(s, mv) < 64 && mv->a >= 0) {
    mul_mask = (UINT64_C(1) << ssa_aux(s, mv)) - 1;
    mv = &s->values[mv->a];
  }
  if (!((mv->op == SO_MUL || (mv->op == SO_MULO && !ssa_aux2(s, mv))) && mv->a >= 0 && mv->b >= 0)) return -1;
  int32_t qid = -1; uint64_t dc = 0;
  if (ssa_is_const(s, mv->b, &dc) && dc > 0) qid = mv->a;
  else if (ssa_is_const(s, mv->a, &dc) && dc > 0) qid = mv->b;
  if (qid < 0) return -1;
  uint64_t q_mask = UINT64_MAX;
  SsaValue *qv = &s->values[qid];
  if (qv->op == SO_EXT && !ssa_aux2(s, qv) && ssa_aux(s, qv) > 0 && ssa_aux(s, qv) < 64 && qv->a >= 0) {
    q_mask = (UINT64_C(1) << ssa_aux(s, qv)) - 1;
    qv = &s->values[qv->a];
  }
  uint64_t qc = 0;
  if (qv->op != SO_DIV || ssa_aux2(s, qv) || qv->a < 0 || !ssa_is_const(s, qv->b, &qc) || qc != dc) return -1;
  uint64_t req_mask = mul_mask < q_mask ? mul_mask : q_mask;
  if (req_mask < UINT64_MAX) {
    uint64_t xlo = 0, xhi = UINT64_MAX;
    ssa_range(s, qv->a, block, &xlo, &xhi, depth + 1);
    if (xhi > req_mask) return -1;
  }
  *out_c = dc;
  return qv->a;
}
/* Whether a and b represent the same non-negative value up to a no-op unsigned SO_EXT. */
static bool ssa_same_uval(Ssa *s, int32_t a, int32_t b, uint32_t block, unsigned depth) {
  if (a == b) return true;
  if (a < 0 || b < 0) return false;
  SsaValue *va = &s->values[a], *vb = &s->values[b];
  if (va->op == SO_EXT && !ssa_aux2(s, va) && ssa_aux(s, va) > 0 && ssa_aux(s, va) < 64 && va->a == b) {
    uint64_t lo = 0, hi = UINT64_MAX;
    ssa_range(s, b, block, &lo, &hi, depth + 1);
    return hi <= (UINT64_C(1) << ssa_aux(s, va)) - 1;
  }
  if (vb->op == SO_EXT && !ssa_aux2(s, vb) && ssa_aux(s, vb) > 0 && ssa_aux(s, vb) < 64 && vb->a == a) {
    uint64_t lo = 0, hi = UINT64_MAX;
    ssa_range(s, a, block, &lo, &hi, depth + 1);
    return hi <= (UINT64_C(1) << ssa_aux(s, vb)) - 1;
  }
  return false;
}
static uint64_t ssa_bit_mask(uint64_t u) {
  u |= u >> 1; u |= u >> 2; u |= u >> 4; u |= u >> 8; u |= u >> 16; u |= u >> 32;
  return u;
}
static void ssa_range_compute(Ssa *s, int32_t id, uint32_t block, uint64_t *lo, uint64_t *hi, unsigned depth) {
  SsaValue *v = &s->values[id];
  uint64_t alo, ahi, blo, bhi, c;
  uint64_t type_max = v->w32 ? UINT32_MAX : UINT64_MAX;
  if (v->w32) *hi = UINT32_MAX;
  switch (v->op) {
  case SO_CONST: if (v->cls == SC_INT) *lo = *hi = (uint64_t)ssa_aux(s, v) & type_max; return;
  case SO_EXT:
    if (!ssa_aux2(s, v) && ssa_aux(s, v) < 64) { ssa_range(s, v->a, block, &alo, &ahi, depth + 1);
      uint64_t mask = ((UINT64_C(1) << ssa_aux(s, v)) - 1) & type_max;
      if (ahi <= mask) { *lo = alo; *hi = ahi; } else *hi = mask; }
    break;
  case SO_AND: {
    uint64_t u = type_max;
    if (ssa_is_const(s, v->b, &c)) u = c & type_max;
    else if (ssa_is_const(s, v->a, &c)) u = c & type_max;
    else {
      ssa_range(s, v->a, block, &alo, &ahi, depth + 1);
      ssa_range(s, v->b, block, &blo, &bhi, depth + 1);
      u = ahi < bhi ? ahi : bhi;
      if (u > type_max) u = type_max;
    }
    *hi = u;
    break;
  }
  case SO_OR: {
    ssa_range(s, v->a, block, &alo, &ahi, depth + 1);
    ssa_range(s, v->b, block, &blo, &bhi, depth + 1);
    if (ahi <= type_max && bhi <= type_max) {
      *lo = alo > blo ? alo : blo;
      uint64_t mask = ssa_bit_mask(ahi | bhi);
      uint64_t sum = ahi <= UINT64_MAX - bhi ? ahi + bhi : UINT64_MAX;
      uint64_t u = mask < sum ? mask : sum;
      *hi = u < type_max ? u : type_max;
      if (*lo > *hi) *lo = 0;
    }
    break;
  }
  case SO_XOR: {
    ssa_range(s, v->a, block, &alo, &ahi, depth + 1);
    ssa_range(s, v->b, block, &blo, &bhi, depth + 1);
    if (ahi <= type_max && bhi <= type_max) {
      uint64_t u = ssa_bit_mask(ahi | bhi);
      *hi = u < type_max ? u : type_max;
    }
    break;
  }
  case SO_CMP: case SO_FCMP: *hi = 1; return;
  case SO_LOAD:
    if (!(ssa_aux2(s, v) >> 9 & 1) && !(ssa_aux2(s, v) >> 8 & 1) && (ssa_aux2(s, v) & 0xff) < 64) {
      uint64_t m = (UINT64_C(1) << (ssa_aux2(s, v) & 0xff)) - 1;
      *hi = m < type_max ? m : type_max;
    }
    break;
  case SO_RESULT:
    if (!s->ctx->rv32 && !s->ctx->t32 && ssa_aux2(s, v) && !(ssa_aux2(s, v) >> 8 & 1) && (ssa_aux2(s, v) & 0xff) < 64) {
      uint64_t m = (UINT64_C(1) << (ssa_aux2(s, v) & 0xff)) - 1;
      *hi = m < type_max ? m : type_max;
    }
    break;
  case SO_ADD: case SO_ADDO:
    if (v->op == SO_ADD && v->a >= 0 && s->values[v->a].op == SO_PHI && depth > 0) break; /* wrapping counter step */
    ssa_range(s, v->a, block, &alo, &ahi, depth + 1); ssa_range(s, v->b, block, &blo, &bhi, depth + 1);
    if (ahi <= type_max && bhi <= type_max - ahi) { *lo = alo + blo; *hi = ahi + bhi; }
    break;
  case SO_SUB: case SO_SUBO:
    /* Unsigned intervals only: never infer through signed checked subtraction. */
    if (v->op == SO_SUBO && ssa_aux2(s, v)) break;
    /* Exact remainder pattern: x - (x / c) * c is always in [0, c - 1]. */
    if (!v->w32 && v->a >= 0 && v->b >= 0) {
      uint64_t dc = 0;
      int32_t dx = ssa_match_div_mul(s, v->b, block, depth + 1, &dc);
      if (dx >= 0 && ssa_same_uval(s, dx, v->a, block, depth + 1)) {
        *lo = 0; *hi = dc - 1;
        break;
      }
    }
    ssa_range(s, v->a, block, &alo, &ahi, depth + 1); ssa_range(s, v->b, block, &blo, &bhi, depth + 1);
    if (ahi <= type_max && bhi <= type_max) {
      if (alo >= bhi) { *lo = alo - bhi; *hi = ahi - blo; }
      else if ((v->op == SO_SUBO && !ssa_aux2(s, v)) ||
               (!v->w32 && depth < 4 && (ssa_established(s, block, UINT32_MAX, v->b, v->a, CC_BE) ||
                                         ssa_established(s, block, UINT32_MAX, v->b, v->a, CC_B)))) {
        *lo = 0; *hi = ahi >= blo ? ahi - blo : 0;
      }
    }
    break;
  case SO_MUL: case SO_MULO:
    /* (x / c) * c <= x for unsigned division by nonzero constant c. */
    if (!v->w32 && (v->op == SO_MUL || !ssa_aux2(s, v)) && v->a >= 0 && v->b >= 0) {
      uint64_t dc = 0;
      int32_t dx = ssa_match_div_mul(s, id, block, depth + 1, &dc);
      if (dx >= 0) {
        ssa_range(s, dx, block, &alo, &ahi, depth + 1);
        *lo = (alo / dc) * dc;
        *hi = (ahi / dc) * dc;
        break;
      }
    }
    ssa_range(s, v->a, block, &alo, &ahi, depth + 1); ssa_range(s, v->b, block, &blo, &bhi, depth + 1);
    if (ahi <= type_max && bhi <= type_max && (!bhi || ahi <= type_max / bhi)) { *lo = alo * blo; *hi = ahi * bhi; }
    break;
  case SO_SHL: {
    unsigned max_shift = v->w32 ? 32 : 64;
    if (ssa_is_const(s, v->b, &c) && c < max_shift) {
      ssa_range(s, v->a, block, &alo, &ahi, depth + 1);
      if (ahi <= (type_max >> c)) { *lo = alo << c; *hi = ahi << c; }
    }
    break;
  }
  case SO_SHR: {
    unsigned max_shift = v->w32 ? 32 : 64;
    if (ssa_is_const(s, v->b, &c) && c < max_shift) {
      ssa_range(s, v->a, block, &alo, &ahi, depth + 1);
      if (ahi <= type_max) { *lo = alo >> c; *hi = ahi >> c; }
      else { *hi = type_max >> c; }
    }
    break;
  }
  case SO_REM:
    if (!ssa_aux2(s, v) && ssa_is_const(s, v->b, &c) && c && c <= type_max) *hi = c - 1;
    else if (!v->w32 && ssa_aux2(s, v) && ssa_is_const(s, v->b, &c) && (int64_t)c > 0 && ssa_nonnegative(s, v->a, 0)) *hi = c - 1;
    break;
  case SO_DIV:
    if (!ssa_aux2(s, v) && ssa_is_const(s, v->b, &c) && c && c <= type_max) {
      ssa_range(s, v->a, block, &alo, &ahi, depth + 1);
      if (ahi <= type_max) { *lo = alo / c; *hi = ahi / c; }
    }
    break;
  case SO_SELECT: {
    int32_t ma = -1, mb = -1;
    ssa_range(s, v->b, block, &alo, &ahi, depth + 1);
    ssa_range(s, v->c, block, &blo, &bhi, depth + 1);
    *lo = alo < blo ? alo : blo;
    if (ssa_select_min_of(s, id, &ma, &mb)) *hi = ahi < bhi ? ahi : bhi;
    else *hi = ahi > bhi ? ahi : bhi;
    break;
  }
  case SO_PHI: {
    /* The union of the incoming ranges, each on its edge. Around a loop the
       phi's own operand counts as no input, and a cycle through other
       values bottoms out at the depth limit as the full range. So a probe
       index such as (at + 1) & mask stays within mask. */
    bool bounded = depth < 6 && ssa_val_count(s, v) <= 8 && v->block < s->block_count &&
                   s->blocks[v->block].preds.count == ssa_val_count(s, v);
    uint64_t ulo = UINT64_MAX, uhi = 0;
    for (uint32_t p = 0; p < ssa_val_count(s, v) && bounded; ++p) {
      int32_t op = (int32_t)s->lists[ssa_val_list(s, v) + p];
      if (op == id) continue;
      if (op >= 0) {
        SsaValue *ov = &s->values[op];
        if ((ov->op == SO_DIV && !ssa_aux2(s, ov) && ov->a == id) ||
            (ov->op == SO_SHR && ov->a == id) ||
            (ov->op == SO_AND && (ov->a == id || ov->b == id))) {
          ulo = 0;
          continue;
        }
        if (ov->op == SO_ADDO && !ssa_aux2(s, ov) && (ov->a == id || ov->b == id)) {
          uhi = UINT64_MAX;
          continue;
        }
      }
      ssa_range(s, op, s->blocks[v->block].preds.items[p], &alo, &ahi, depth + 1);
      if (alo < ulo) ulo = alo;
      if (ahi > uhi) uhi = ahi;
    }
    if (bounded && ulo <= uhi) { *lo = ulo; *hi = uhi; }
    if (*hi > UINT64_C(0x7fffffffffffffff) && ssa_nonnegative(s, id, 0)) *hi = UINT64_C(0x7fffffffffffffff);
    break;
  }
  default: break;
  }
  if (*hi > type_max) *hi = type_max;
  if (*lo > *hi) { *lo = 0; *hi = type_max; }
  /* Dominating conditions on this value. */
  bool nonnegative = *hi <= UINT64_C(0x7fffffffffffffff);
  uint32_t facts[64], fact_count = ssa_fact_blocks(s, id, block, facts);
  for (uint32_t f = 0; f < fact_count; ++f) {
    uint32_t at = facts[f];
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *cmp = &s->values[compare];
      Cond cond = holds ? (Cond)cmp->cond : ssa_negate((Cond)cmp->cond);
      int32_t other = -1;
      if (cmp->a == id) other = cmp->b;
      else if (cmp->b == id) { other = cmp->a; cond = ssa_swap(cond); }
      if (other >= 0) {
        bool sign = cond == CC_L || cond == CC_LE || cond == CC_G || cond == CC_GE;
        uint64_t olo, ohi;
        ssa_range(s, other, block, &olo, &ohi, depth + 1);
        /* A signed >= or > against a non-negative value (or > -1) proves id >= 0
           and <= INT64_MAX even before `nonnegative` was known. */
        if (cond == CC_GE && ohi <= UINT64_C(0x7fffffffffffffff)) {
          if (olo > *lo) *lo = olo;
          if (UINT64_C(0x7fffffffffffffff) < *hi) *hi = UINT64_C(0x7fffffffffffffff);
          nonnegative = true;
        } else if (cond == CC_G && ohi < UINT64_C(0x7fffffffffffffff)) {
          if (olo + 1 > *lo) *lo = olo + 1;
          if (UINT64_C(0x7fffffffffffffff) < *hi) *hi = UINT64_C(0x7fffffffffffffff);
          nonnegative = true;
        } else if (cond == CC_G && olo == UINT64_MAX && ohi == UINT64_MAX) {
          if (UINT64_C(0x7fffffffffffffff) < *hi) *hi = UINT64_C(0x7fffffffffffffff);
          nonnegative = true;
        }
        bool usable = !sign || (nonnegative && ohi <= UINT64_C(0x7fffffffffffffff));
        if (usable) {
          if ((cond == CC_B || cond == CC_L) && ohi && ohi - 1 < *hi) *hi = ohi - 1;
          if ((cond == CC_BE || cond == CC_LE) && ohi < *hi) *hi = ohi;
          if ((cond == CC_A || cond == CC_G) && olo < UINT64_MAX && olo + 1 > *lo) *lo = olo + 1;
          if ((cond == CC_AE || cond == CC_GE) && olo > *lo) *lo = olo;
          if (cond == CC_E) { if (olo > *lo) *lo = olo; if (ohi < *hi) *hi = ohi; }
          /* Not equal to a range end trims that end: n != 0 gives n >= 1. */
          if (cond == CC_NE && olo == ohi && olo == *lo && *lo < *hi) ++*lo;
          else if (cond == CC_NE && olo == ohi && olo == *hi && *lo < *hi) --*hi;
        }
      }
    }
  }
  if (*lo > *hi) { *lo = 0; *hi = UINT64_MAX; }
}
/* Intervals cannot express a dynamic relation such as i < length. Reuse
   exactly that relation from a dominating branch, without extrapolating
   through arithmetic, phi inputs or signed comparisons. */
static bool ssa_unsigned_bound_fact(Ssa *s, uint32_t block, int32_t index, int32_t length) {
  uint32_t facts[64], fact_count = ssa_fact_blocks(s, index, block, facts);
  for (uint32_t f = 0; f < fact_count; ++f) {
    uint32_t at = facts[f];
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *cmp = &s->values[compare];
      Cond cond = holds ? (Cond)cmp->cond : ssa_negate((Cond)cmp->cond);
      if (cmp->a == index && cmp->b == length && cond == CC_B) return true;
      if (cmp->b == index && cmp->a == length && cond == CC_A) return true;
    }
  }
  return false;
}
/* Removes checks and overflow tests the ranges prove. */
/* Whether an address is known non-null, and log2 of the alignment it is
   known to have. Globals start 8-byte aligned and frame offsets are relative
   to a 16-byte aligned FP. Constant offsets and scaled indexes keep a valid
   object address valid; they lower only the alignment. */
unsigned ssa_low_zero_bits(uint64_t x, unsigned cap) {
  unsigned bits = 0;
  while (bits < cap && !(x >> bits & 1)) ++bits;
  return bits;
}
/* Low bits of an integer value known to be zero at `block`, up to 6. */
static unsigned ssa_zero_bits_at(Ssa *s, int32_t id, uint32_t block, unsigned depth) {
  if (id < 0 || depth > 8) return 0;
  SsaValue *v = &s->values[id];
  uint64_t x;
  if (ssa_is_const(s, id, &x)) return ssa_low_zero_bits(x, 6);
  unsigned bits = 0;
  switch (v->op) {
  case SO_COPY: bits = ssa_zero_bits_at(s, v->a, block, depth + 1); break;
  case SO_SHL:
    if (ssa_is_const(s, v->b, &x) && x <= 6)
      bits = ssa_zero_bits_at(s, v->a, block, depth + 1) + (unsigned)x;
    break;
  case SO_SHR:
    if (ssa_is_const(s, v->b, &x) && x < 64) {
      unsigned inner = ssa_zero_bits_at(s, v->a, block, depth + 1);
      bits = inner > x ? inner - (unsigned)x : 0;
    }
    break;
  case SO_MUL: case SO_AND: {
    unsigned a = ssa_zero_bits_at(s, v->a, block, depth + 1), b = ssa_zero_bits_at(s, v->b, block, depth + 1);
    bits = v->op == SO_MUL ? a + b : (a > b ? a : b);
    break;
  }
  case SO_ADD: case SO_SUB: {
    unsigned a = ssa_zero_bits_at(s, v->a, block, depth + 1), b = ssa_zero_bits_at(s, v->b, block, depth + 1);
    bits = a < b ? a : b;
    break;
  }
  default: break;
  }
  if (bits < 6 && block < s->block_count && s->dom_enter && !s->cfg_dirty) {
    /* Walk dominating single-predecessor branch edges for `(id & mask) == 0`. */
    uint32_t cur = block;
    for (unsigned hops = 0; hops < 24 && cur < s->block_count; ++hops) {
      SsaBlock *cb = &s->blocks[cur];
      uint32_t parent = cb->idom;
      if (parent >= s->block_count || parent == cur) break;
      SsaBlock *pb = &s->blocks[parent];
      if (cb->preds.count == 1 && cb->preds.items[0] == parent &&
          pb->kind == SB_IF && pb->control >= 0 && pb->succ[0] != pb->succ[1]) {
        SsaValue *ctrl = &s->values[pb->control];
        int32_t masked = -1;
        if (!ctrl->dead && ctrl->op == SO_AND && pb->succ[1] == cur) {
          masked = pb->control;
        } else if (!ctrl->dead && ctrl->op == SO_CMP && ctrl->a >= 0 && ctrl->b >= 0) {
          bool eq = (ctrl->cond == CC_E && pb->succ[0] == cur) ||
                    (ctrl->cond == CC_NE && pb->succ[1] == cur);
          if (eq) {
            uint64_t zero = 0;
            if (ssa_is_const(s, ctrl->b, &zero) && zero == 0) masked = ctrl->a;
            else if (ssa_is_const(s, ctrl->a, &zero) && zero == 0) masked = ctrl->b;
          }
        }
        if (masked >= 0 && s->values[masked].op == SO_AND) {
          SsaValue *mv = &s->values[masked];
          uint64_t mask = 0;
          if ((mv->a == id && ssa_is_const(s, mv->b, &mask)) ||
              (mv->b == id && ssa_is_const(s, mv->a, &mask))) {
            unsigned z = ssa_low_zero_bits(~mask, 6);
            if (z > bits) bits = z;
          }
        }
      }
      cur = parent;
    }
  }
  return bits > 6 ? 6 : bits;
}
static unsigned ssa_zero_bits(Ssa *s, int32_t id, unsigned depth) {
  return ssa_zero_bits_at(s, id, UINT32_MAX, depth);
}
/* Only compiler-owned global storage has the backend's minimum alignment.
   Foreign symbols retain their linker-provided address and alignment. */
static bool ssa_defined_global(Ssa *s, const SsaValue *v) {
  if (v->op != SO_SYMBOL || ssa_aux2(s, v) != SYM_GLOBAL || ssa_aux(s, v) < 0) return false;
  for (size_t i = 0; i < s->ir->global_count; ++i)
    if ((uint64_t)ssa_aux(s, v) == s->ctx->global_symbols[i]) return !s->ir->globals[i].foreign;
  return false;
}
/* guard: for the compiler's own pointer checks before an access. Those
   also trust element addresses, which a checked index keeps valid, through
   phis; a program's own comparisons may see a forged wrapping address. */
static bool ssa_address_facts(Ssa *s, int32_t id, unsigned *align, bool guard, unsigned depth) {
  if (id < 0 || depth > 8) return false;
  SsaValue *v = &s->values[id];
  switch (v->op) {
  case SO_COPY: return ssa_address_facts(s, v->a, align, guard, depth + 1);
  case SO_PHI: {
    /* Every incoming address, ignoring the phi itself around a loop. */
    if (!guard) return false;
    if (v->element_address) { *align = v->element_align; return true; }
    unsigned least = 6;
    bool any = false;
    for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
      int32_t op = (int32_t)s->lists[ssa_val_list(s, v) + p];
      unsigned each;
      if (op == id) continue;
      if (!ssa_address_facts(s, op, &each, guard, depth + 1)) return false;
      if (each < least) least = each;
      any = true;
    }
    *align = least;
    return any;
  }
  case SO_PARAM:
  case SO_LOAD:
  case SO_RESULT:
    if (guard && v->element_address) { *align = v->element_align; return true; }
    return false;
  case SO_FRAME: *align = ssa_low_zero_bits((uint64_t)ssa_aux(s, v), 4); return true;
  case SO_SYMBOL:
    if (!ssa_defined_global(s, v)) return false;
    *align = ssa_low_zero_bits((uint64_t)v->c, 3);
    return true;
  case SO_LEA: {
    unsigned base;
    if (guard && v->element_address) { *align = v->element_align; return true; }
    if (!ssa_address_facts(s, v->a, &base, guard, depth + 1)) return false;
    unsigned index = v->b >= 0 ? ssa_low_zero_bits(v->scale, 3) + ssa_zero_bits(s, v->b, 0) : 6;
    unsigned offset = ssa_low_zero_bits((uint64_t)ssa_aux(s, v), 6);
    *align = base < index ? base : index;
    if (offset < *align) *align = offset;
    return true;
  }
  default: return false;
  }
}
/* Whether x <u y is known for some y at position `before` of block: from an
   earlier unsigned bound check or a dominating branch. Then x + 1 cannot
   overflow, which covers the index step after a bounds check. */
static bool ssa_checks_below(Ssa *s, uint32_t block, uint32_t before, int32_t x) {
  SsaBlock *b = &s->blocks[block];
  uint32_t k = 0;
  for (int32_t id = b->first_val; id >= 0 && k < before; id = s->val_links[id].next, ++k) {
    SsaValue *v = &s->values[id];
    if (v->op == SO_CHECK && v->a == x && v->cond == CC_B) return true;
  }
  return false;
}
/* Whether x != 0 is already established by an earlier check or dominating
   branch (matching any constant-zero operand by value, not just value ID). */
static bool ssa_established_nonzero(Ssa *s, uint32_t block, uint32_t before, int32_t x) {
  uint32_t at = block, limit = before;
  for (unsigned depth = 0; depth < 32 && at < s->block_count; ++depth) {
    SsaBlock *here = &s->blocks[at];
    uint32_t k = 0;
    for (int32_t id = here->first_val; id >= 0 && k < limit; id = s->val_links[id].next, ++k) {
      SsaValue *v = &s->values[id];
      uint64_t z;
      if (v->op == SO_CHECK && ((v->a == x && (v->cond == CC_NE || v->cond == CC_A) && ssa_is_const(s, v->b, &z) && z == 0) ||
                                (v->b == x && (v->cond == CC_NE || v->cond == CC_B) && ssa_is_const(s, v->a, &z) && z == 0)))
        return true;
    }
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *c = &s->values[compare];
      Cond fact = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      uint64_t z;
      if ((c->a == x && (fact == CC_NE || fact == CC_A) && ssa_is_const(s, c->b, &z) && z == 0) ||
          (c->b == x && (fact == CC_NE || fact == CC_B) && ssa_is_const(s, c->a, &z) && z == 0))
        return true;
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) return false;
    at = next; limit = UINT32_MAX;
  }
  return false;
}
/* Whether x >= 1 holds at position `before` of block: a check or a branch
   fact says x != 0, x >u y or y <u x for some y. */
static bool ssa_established_positive(Ssa *s, uint32_t block, uint32_t before, int32_t x) {
  uint32_t at = block, limit = before;
  for (unsigned depth = 0; depth < 32 && at < s->block_count; ++depth) {
    SsaBlock *here = &s->blocks[at];
    uint32_t k = 0;
    for (int32_t id = here->first_val; id >= 0 && k < limit; id = s->val_links[id].next, ++k) {
      SsaValue *v = &s->values[id];
      uint64_t z;
      if (v->op == SO_CHECK && ((v->a == x && (v->cond == CC_A || (v->cond == CC_NE && ssa_is_const(s, v->b, &z) && !z))) ||
                                (v->b == x && (v->cond == CC_B || (v->cond == CC_NE && ssa_is_const(s, v->a, &z) && !z)))))
        return true;
    }
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *c = &s->values[compare];
      Cond fact = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      uint64_t z;
      if ((c->a == x && (fact == CC_A || (fact == CC_NE && ssa_is_const(s, c->b, &z) && !z))) ||
          (c->b == x && (fact == CC_B || (fact == CC_NE && ssa_is_const(s, c->a, &z) && !z))))
        return true;
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) return false;
    at = next; limit = UINT32_MAX;
  }
  return false;
}
/* Whether a check that passed before position `before` of block, or a
   branch fact on the way there, establishes a <cond> b. */
bool ssa_established(Ssa *s, uint32_t block, uint32_t before, int32_t a, int32_t b, Cond cond) {
  uint32_t at = block, limit = before;
  for (unsigned depth = 0; depth < 32 && at < s->block_count; ++depth) {
    SsaBlock *here = &s->blocks[at];
    uint32_t k = 0;
    for (int32_t id = here->first_val; id >= 0 && k < limit; id = s->val_links[id].next, ++k) {
      SsaValue *v = &s->values[id];
      if (v->op == SO_CHECK && v->a == a && v->b == b && v->cond == cond) return true;
      /* A dominating unsigned checked subtraction (b - a) guarantees a <=u b. */
      if (cond == CC_BE && v->op == SO_SUBO && !ssa_aux2(s, v) && v->a == b && v->b == a) return true;
      if (cond == CC_AE && v->op == SO_SUBO && !ssa_aux2(s, v) && v->a == a && v->b == b) return true;
    }
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *c = &s->values[compare];
      Cond fact = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      if ((c->a == a && c->b == b && fact == cond) || (c->a == b && c->b == a && fact == ssa_swap(cond))) return true;
      /* a <u min(x, y) (or a <=u min(x, y)) implies both a <u x and a <u y. */
      if (cond == CC_B || cond == CC_BE) {
        int32_t rhs = -1;
        if (c->a == a && (fact == CC_B || (cond == CC_BE && fact == CC_BE))) rhs = c->b;
        else if (c->b == a && (fact == CC_A || (cond == CC_BE && fact == CC_AE))) rhs = c->a;
        int32_t ma = -1, mb = -1;
        if (rhs >= 0 && ssa_select_min_of(s, rhs, &ma, &mb) && (ma == b || mb == b)) return true;
      }
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) return false;
    at = next; limit = UINT32_MAX;
  }
  return false;
}
/* 1 or 0 when a dominating branch edge decided a <cond> b, with the
   operands in either order; -1 when none did. Only the branches indexed
   under a are visited (ssa_fact_blocks), so it stays cheap per branch. */
static int ssa_decided(Ssa *s, uint32_t block, int32_t a, int32_t b, Cond cond) {
  if (a < 0 || b < 0) return -1;
  uint32_t facts[64], fact_count = ssa_fact_blocks(s, a, block, facts);
  for (uint32_t f = 0; f < fact_count; ++f) {
    int32_t compare; bool holds; uint32_t next;
    if (!ssa_fact(s, facts[f], &compare, &holds, &next)) continue;
    SsaValue *c = &s->values[compare];
    Cond fact = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
    if (c->a == b && c->b == a) fact = ssa_swap(fact);
    else if (c->a != a || c->b != b) continue;
    if (fact == cond) return 1;
    if (fact == ssa_negate(cond)) return 0;
  }
  return -1;
}
/* Whether a <u b because a is b made smaller: b minus a constant b is at
   least, b shifted right or divided while b is at least 1, or something
   no larger than such a value (a mask of it). A middle index
   (#len(xs) - 1) / 2 under #len(xs) >= 1 is below the length this way. */
static bool ssa_shrinks(Ssa *s, uint32_t block, int32_t a, int32_t b, unsigned depth) {
  if (a < 0 || b < 0 || depth > 4) return false;
  SsaValue *v = &s->values[a];
  uint64_t c, lo, hi;
  if (v->op == SO_SUB && v->a == b && ssa_is_const(s, v->b, &c) && c) {
    ssa_range(s, b, block, &lo, &hi, 0);
    return lo >= c;
  }
  if ((v->op == SO_SHR && ssa_is_const(s, v->b, &c) && c && c < 64) ||
      (v->op == SO_DIV && !ssa_aux2(s, v) && ssa_is_const(s, v->b, &c) && c >= 2)) {
    if (v->a != b) return ssa_shrinks(s, block, v->a, b, depth + 1);
    ssa_range(s, b, block, &lo, &hi, 0);
    return lo >= 1;
  }
  if (v->op == SO_AND) return ssa_shrinks(s, block, v->a, b, depth + 1) || ssa_shrinks(s, block, v->b, b, depth + 1);
  return false;
}
static bool ssa_below_some(Ssa *s, uint32_t block, uint32_t before, int32_t x) {
  if (ssa_checks_below(s, block, before, x)) return true;
  uint32_t at = block;
  for (unsigned depth = 0; depth < 32 && at < s->block_count; ++depth) {
    int32_t compare; bool holds; uint32_t next;
    if (ssa_fact(s, at, &compare, &holds, &next)) {
      SsaValue *c = &s->values[compare];
      Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      if ((c->a == x && cond == CC_B) || (c->b == x && cond == CC_A)) return true;
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) return false;
    if (ssa_checks_below(s, next, s->blocks[next].val_count, x)) return true;
    at = next;
  }
  return false;
}
/* The explicit unsigned overflow check of x + 1, (x + 1) >=u x, when x <u y
   is known for some y. */
static bool ssa_increment_fits(Ssa *s, uint32_t block, uint32_t before, int32_t sum, int32_t x) {
  if (sum < 0 || x < 0) return false;
  SsaValue *r = &s->values[sum];
  uint64_t c;
  if (r->op != SO_ADD) return false;
  bool step = (r->a == x && ssa_is_const(s, r->b, &c) && c == 1) || (r->b == x && ssa_is_const(s, r->a, &c) && c == 1);
  return step && ssa_below_some(s, block, before, x);
}
/* A frame or unoffset defined symbol is nonnull. Derived addresses may wrap,
   so the broader alignment facts alone cannot prove arbitrary E/NE branches. */
static bool ssa_direct_nonnull(Ssa *s, int32_t id, unsigned depth) {
  if (id < 0 || depth > 8) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_COPY) return ssa_direct_nonnull(s, v->a, depth + 1);
  return v->op == SO_FRAME || (ssa_defined_global(s, v) && v->c == 0);
}
/* Cleanup turns pointer checks into branch controls rather than SO_CHECK.
   Prove only the same address facts used below; never rewrite a shared CMP. */
static bool ssa_address_comparison(Ssa *s, const SsaValue *cmp, bool *holds) {
  if (cmp->op != SO_CMP || (cmp->cond != CC_E && cmp->cond != CC_NE)) return false;
  uint64_t zero, mask;
  int32_t address;
  if (ssa_is_const(s, cmp->b, &zero) && zero == 0) address = cmp->a;
  else if (ssa_is_const(s, cmp->a, &zero) && zero == 0) address = cmp->b;
  else return false;
  unsigned align;
  if (ssa_direct_nonnull(s, address, 0)) {
    *holds = cmp->cond == CC_NE;
    return true;
  }
  if (address < 0) return false;
  SsaValue *bits = &s->values[address];
  if (bits->op != SO_AND) return false;
  int32_t base;
  if (ssa_is_const(s, bits->b, &mask)) base = bits->a;
  else if (ssa_is_const(s, bits->a, &mask)) base = bits->b;
  else return false;
  if (!ssa_address_facts(s, base, &align, false, 0) || (mask & ~((UINT64_C(1) << align) - 1))) return false;
  *holds = cmp->cond == CC_E;
  return true;
}
/* Whether an earlier check in `block` established (x + step) <u bound (or <=u
   bound) for some step >= 1 whose addition cannot wrap. Then x <u x + step
   <=u bound, proving x <u bound without a second check. */
static bool ssa_established_step_above(Ssa *s, uint32_t block, uint32_t before, int32_t x, int32_t bound, uint64_t x_hi) {
  SsaBlock *here = &s->blocks[block];
  uint32_t k = 0;
  for (int32_t id = here->first_val; id >= 0 && k < before; id = s->val_links[id].next, ++k) {
    SsaValue *c = &s->values[id];
    if (c->op != SO_CHECK || c->b != bound || (c->cond != CC_B && c->cond != CC_BE) || c->a < 0) continue;
    SsaValue *sum = &s->values[c->a];
    if (sum->op != SO_ADD && !(sum->op == SO_ADDO && !ssa_aux2(s, sum))) continue;
    uint64_t step = 0;
    if (sum->a == x && ssa_is_const(s, sum->b, &step)) {}
    else if (sum->b == x && ssa_is_const(s, sum->a, &step)) {}
    else continue;
    if (!step) continue;
    if (sum->op == SO_ADDO || x_hi <= UINT64_MAX - step ||
        (step == 1 && ssa_below_some(s, block, k, x)) ||
        ssa_established(s, block, k, c->a, x, CC_AE))
      return true;
  }
  return false;
}
/* Proves `val <u bound` at the end of `pred` for an inductive phi check:
   base arms use established checks, bound facts, disjoint ranges, or
   non-underflowing subtractions from `bound`; supports mutually inductive
   nested downward-counting phis (e.g. Hoare partition) without relying on
   any SO_CHECK of an active phi. */
static bool ssa_phi_arm_below(Ssa *s, uint32_t pred, int32_t val, int32_t bound,
                              int32_t *active, uint32_t active_n, bool *saw_base, unsigned depth) {
  if (val < 0 || bound < 0 || pred >= s->block_count) return false;
  for (uint32_t i = 0; i < active_n; ++i)
    if (val == active[i]) return true;
  if (depth >= 8) return false;
  SsaValue *v = &s->values[val];
  if (v->op == SO_COPY)
    return ssa_phi_arm_below(s, pred, v->a, bound, active, active_n, saw_base, depth + 1);
  if (v->op == SO_SUBO && !ssa_aux2(s, v) && v->a >= 0) {
    /* Checked unsigned subtract cannot wrap: v <=u v->a. */
    uint64_t k = 0;
    if (v->a == bound && ssa_is_const(s, v->b, &k) && k >= 1) {
      *saw_base = true;
      return true;
    }
    if (ssa_phi_arm_below(s, pred, v->a, bound, active, active_n, saw_base, depth + 1))
      return true;
  }
  if (v->op == SO_SUB && !v->w32 && v->a >= 0 && v->b >= 0) {
    uint64_t k = 0;
    if (v->a == bound && ssa_is_const(s, v->b, &k) && k >= 1) {
      uint64_t blo = 0, bhi = 0;
      ssa_range(s, bound, pred, &blo, &bhi, 0);
      if (blo >= k || ssa_established(s, pred, UINT32_MAX, bound, v->b, CC_AE)) {
        *saw_base = true;
        return true;
      }
    } else if (ssa_established(s, pred, UINT32_MAX, v->a, v->b, CC_AE) &&
               ssa_phi_arm_below(s, pred, v->a, bound, active, active_n, saw_base, depth + 1)) {
      return true;
    }
  }
  if (v->op == SO_PHI) {
    if (active_n >= 6 || v->block >= s->block_count || !s->dom_enter) return false;
    uint32_t bb = s->values[bound].block;
    if (bb == v->block || bb >= s->block_count ||
        s->dom_enter[bb] > s->dom_enter[v->block] || s->dom_leave[v->block] > s->dom_leave[bb])
      return false;
    SsaBlock *vb = &s->blocks[v->block];
    if (ssa_val_count(s, v) != vb->preds.count || !ssa_val_count(s, v)) return false;
    active[active_n] = val;
    for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
      int32_t arm = (int32_t)s->lists[ssa_val_list(s, v) + p];
      if (!ssa_phi_arm_below(s, vb->preds.items[p], arm, bound, active, active_n + 1, saw_base, depth + 1))
        return false;
    }
    return true;
  }
  if (v->op == SO_SELECT) {
    if (depth >= 4) return false;
    return ssa_phi_arm_below(s, pred, v->b, bound, active, active_n, saw_base, depth + 1) &&
           ssa_phi_arm_below(s, pred, v->c, bound, active, active_n, saw_base, depth + 1);
  }
  uint64_t vlo, vhi, blo, bhi;
  ssa_range(s, val, pred, &vlo, &vhi, 0);
  ssa_range(s, bound, pred, &blo, &bhi, 0);
  if (vhi < blo) { *saw_base = true; return true; }
  if (ssa_unsigned_bound_fact(s, pred, val, bound)) { *saw_base = true; return true; }
  if (ssa_established(s, pred, UINT32_MAX, val, bound, CC_B)) { *saw_base = true; return true; }
  return false;
}
/* A counter counting down, `for at > used { at -= 1; line[at] = ... }`:
   a = x - 1 is below bound when x >= 1 holds here and x is a loop phi each
   of whose arms is either at most bound where it enters (a value checked
   against bound before the loop) or a itself on a back edge through this
   block. Every value x takes is then at most bound (a is x - 1 of an x of
   at least 1), so a is below it. bound must come from outside the loop. */
static bool ssa_down_count_below(Ssa *s, uint32_t block, uint32_t before, int32_t a, int32_t bound) {
  if (a < 0 || bound < 0 || !s->dom_enter) return false;
  SsaValue *step = &s->values[a];
  uint64_t one;
  if (step->op != SO_SUB || step->a < 0 || !ssa_is_const(s, step->b, &one) || one != 1) return false;
  int32_t x = step->a;
  SsaValue *phi = &s->values[x];
  if (phi->op != SO_PHI || !ssa_val_count(s, phi)) return false;
  uint32_t h = phi->block, bb = s->values[bound].block;
  if (h >= s->block_count || bb >= s->block_count || bb == h || !ssa_dominates(s, bb, h)) return false;
  SsaBlock *header = &s->blocks[h];
  if (ssa_val_count(s, phi) != header->preds.count || !ssa_established_positive(s, block, before, x)) return false;
  bool base = false;
  for (uint32_t p = 0; p < ssa_val_count(s, phi); ++p) {
    int32_t arm = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, phi) + p]);
    uint32_t pred = header->preds.items[p];
    if (pred >= s->block_count || arm < 0) return false;
    if (arm == a) {
      if (!ssa_dominates(s, block, pred)) return false;
      continue;
    }
    uint64_t lo, hi, blo, bhi;
    ssa_range(s, arm, pred, &lo, &hi, 0);
    ssa_range(s, bound, pred, &blo, &bhi, 0);
    if (hi > blo && !ssa_established(s, pred, UINT32_MAX, arm, bound, CC_B) &&
        !ssa_established(s, pred, UINT32_MAX, arm, bound, CC_BE))
      return false;
    base = true;
  }
  return base;
}
static bool ssa_phi_bounded(Ssa *s, int32_t id, int32_t bound) {
  if (id < 0 || bound < 0 || !s->dom_enter) return false;
  /* Peel checked unsigned subtract(s): if x <u bound and id = x -u y (checked), then id <u bound. */
  for (unsigned peel = 0; peel < 3 && id >= 0; ++peel) {
    SsaValue *pv = &s->values[id];
    if (pv->op == SO_COPY) { id = pv->a; continue; }
    if (pv->op == SO_SUBO && !ssa_aux2(s, pv) && pv->a >= 0) {
      uint64_t k = 0;
      if (pv->a == bound && ssa_is_const(s, pv->b, &k) && k >= 1) return true;
      id = pv->a;
      continue;
    }
    break;
  }
  if (id < 0) return false;
  SsaValue *v = &s->values[id];
  if (v->op != SO_PHI || !ssa_val_count(s, v)) return false;
  uint32_t h = v->block, bb = s->values[bound].block;
  if (bb == h || bb >= s->block_count || h >= s->block_count) return false;
  if (s->dom_enter[bb] > s->dom_enter[h] || s->dom_leave[h] > s->dom_leave[bb]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (ssa_val_count(s, v) != hb->preds.count) return false;
  int32_t active[6];
  active[0] = id;
  bool saw_base = false;
  for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
    int32_t arm = (int32_t)s->lists[ssa_val_list(s, v) + p];
    if (!ssa_phi_arm_below(s, hb->preds.items[p], arm, bound, active, 1, &saw_base, 0)) return false;
  }
  return saw_base;
}
/* Checks whether a check `y <u bound` holds along `block`'s dominator chain,
   where `y` equals `base + want` (mod 2^64). Since `y <u bound <= UINT64_MAX`,
   `y + 1` cannot wrap and `y + 1 <=u bound` holds unconditionally. */
static bool ssa_established_add_below(Ssa *s, uint32_t block, int32_t base, uint64_t want, int32_t bound) {
  if (!want) return ssa_established(s, block, UINT32_MAX, base, bound, CC_B);
  uint32_t at = block;
  for (unsigned depth = 0; depth < 32 && at < s->block_count; ++depth) {
    SsaBlock *here = &s->blocks[at];
    SSA_FOR_VAL(s, here, id) {
      SsaValue *c = &s->values[id];
      if (c->op != SO_CHECK || c->b != bound || c->cond != CC_B || c->a < 0) continue;
      SsaValue *y = &s->values[c->a];
      uint64_t yc;
      if (y->op == SO_ADD && y->cls == SC_INT &&
          ((y->a == base && ssa_is_const(s, y->b, &yc) && yc == want) ||
           (y->b == base && ssa_is_const(s, y->a, &yc) && yc == want)))
        return true;
    }
    uint32_t next = here->idom;
    if (next == UINT32_MAX || next == at || next >= s->block_count) return false;
    at = next;
  }
  return false;
}
static bool ssa_is_sub_of(Ssa *s, int32_t id, int32_t bound, int32_t base, unsigned depth) {
  if (id < 0 || depth > 4) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_COPY) return ssa_is_sub_of(s, v->a, bound, base, depth + 1);
  return (v->op == SO_SUB || v->op == SO_SUBO) && v->cls == SC_INT && !ssa_aux2(s, v) && v->a == bound && v->b == base;
}
bool ssa_select_min_of(Ssa *s, int32_t id, int32_t *out_a, int32_t *out_b) {
  if (id < 0) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_COPY && v->a >= 0) v = &s->values[v->a];
  if (v->op != SO_SELECT || v->a < 0 || v->b < 0 || v->c < 0) return false;
  SsaValue *c = &s->values[v->a];
  if (c->op != SO_CMP || c->a < 0 || c->b < 0) return false;
  if (((c->cond == CC_B || c->cond == CC_BE) && v->b == c->a && v->c == c->b) ||
      ((c->cond == CC_A || c->cond == CC_AE) && v->b == c->b && v->c == c->a)) {
    *out_a = c->a; *out_b = c->b;
    return true;
  }
  return false;
}
/* Whether a dominating fact, min() select, or non-loop phi at `block` proves
   addend <=u (bound - base). Combined with base <=u bound, this proves
   base + addend neither wraps nor exceeds bound. */
static bool ssa_sub_covers_depth(Ssa *s, uint32_t block, int32_t base, int32_t addend, int32_t bound, unsigned depth) {
  if (base < 0 || addend < 0 || bound < 0 || block >= s->block_count || depth > 2) return false;
  if (ssa_is_sub_of(s, addend, bound, base, 0)) return true;
  int32_t ma = -1, mb = -1;
  if (ssa_select_min_of(s, addend, &ma, &mb) &&
      (ssa_is_sub_of(s, ma, bound, base, 0) || ssa_is_sub_of(s, mb, bound, base, 0)))
    return true;
  SsaValue *av = &s->values[addend];
  if (av->op == SO_PHI && ssa_val_count(s, av) == 2 && av->block < s->block_count) {
    SsaBlock *pb = &s->blocks[av->block];
    if (pb->preds.count == 2 && s->blocks[pb->preds.items[0]].order < pb->order &&
        s->blocks[pb->preds.items[1]].order < pb->order &&
        ssa_sub_covers_depth(s, pb->preds.items[0], base, (int32_t)s->lists[ssa_val_list(s, av)], bound, depth + 1) &&
        ssa_sub_covers_depth(s, pb->preds.items[1], base, (int32_t)s->lists[ssa_val_list(s, av) + 1], bound, depth + 1))
      return true;
  }
  uint64_t need = 0;
  bool need_const = ssa_is_const(s, addend, &need);
  uint32_t at = block;
  for (unsigned d = 0; d < 12 && at < s->block_count; ++d) {
    int32_t cmp_id = -1; bool holds = false; uint32_t next = UINT32_MAX;
    if (ssa_fact(s, at, &cmp_id, &holds, &next)) {
      SsaValue *c = &s->values[cmp_id];
      Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      int32_t rhs = -1;
      bool strict = false;
      if (ssa_is_sub_of(s, c->a, bound, base, 0) && (cond == CC_AE || cond == CC_A)) { rhs = c->b; strict = cond == CC_A; }
      else if (ssa_is_sub_of(s, c->b, bound, base, 0) && (cond == CC_BE || cond == CC_B)) { rhs = c->a; strict = cond == CC_B; }
      if (rhs >= 0) {
        if (rhs == addend) return true;
        uint64_t k = 0;
        if (need_const && ssa_is_const(s, rhs, &k)) {
          if (!strict && need <= k) return true;
          if (strict && (need <= k || (k < UINT64_MAX && need <= k + 1))) return true;
        }
      }
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) break;
    at = next;
  }
  return false;
}
static bool ssa_sub_covers(Ssa *s, uint32_t block, int32_t base, int32_t addend, int32_t bound) {
  return ssa_sub_covers_depth(s, block, base, addend, bound, 0);
}
static bool ssa_phi_arm_le(Ssa *s, uint32_t pred, int32_t val, int32_t bound, int32_t target_phi, uint32_t target_block, unsigned depth) {
  if (val < 0 || bound < 0 || pred >= s->block_count) return false;
  if (val == target_phi) return true;
  SsaValue *v = &s->values[val];
  if (v->op == SO_COPY) return depth < 4 && ssa_phi_arm_le(s, pred, v->a, bound, target_phi, target_block, depth + 1);
  if (v->op == SO_PHI) {
    if (depth >= 6 || v->block == target_block || v->block >= s->block_count) return false;
    if (!s->dom_enter || s->dom_enter[target_block] > s->dom_enter[v->block] ||
        s->dom_leave[v->block] > s->dom_leave[target_block]) return false;
    SsaBlock *vb = &s->blocks[v->block];
    if (ssa_val_count(s, v) != vb->preds.count || !ssa_val_count(s, v)) return false;
    for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
      uint32_t pp = vb->preds.items[p];
      if (pp >= s->block_count) return false;
      if (s->dom_enter[v->block] <= s->dom_enter[pp] && s->dom_leave[pp] <= s->dom_leave[v->block]) return false;
    }
    for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
      int32_t arm = (int32_t)s->lists[ssa_val_list(s, v) + p];
      if (!ssa_phi_arm_le(s, vb->preds.items[p], arm, bound, target_phi, target_block, depth + 1)) return false;
    }
    return true;
  }
  if (v->op == SO_SELECT) {
    if (depth >= 2) return false;
    return ssa_phi_arm_le(s, pred, v->b, bound, target_phi, target_block, depth + 1) &&
           ssa_phi_arm_le(s, pred, v->c, bound, target_phi, target_block, depth + 1);
  }
  uint64_t vlo, vhi, blo, bhi;
  ssa_range(s, val, pred, &vlo, &vhi, 0);
  ssa_range(s, bound, pred, &blo, &bhi, 0);
  if (vhi <= blo) return true;
  if (ssa_established(s, pred, UINT32_MAX, val, bound, CC_BE) || ssa_established(s, pred, UINT32_MAX, val, bound, CC_B)) return true;
  if (v->op == SO_ADD && v->cls == SC_INT) {
    uint64_t step = 0;
    int32_t base = -1;
    if (v->a >= 0 && ssa_is_const(s, v->b, &step)) base = v->a;
    else if (v->b >= 0 && ssa_is_const(s, v->a, &step)) base = v->b;
    if (base >= 0 && step >= 1 && ssa_established_add_below(s, pred, base, step - 1, bound)) return true;
    /* Induction step: target_phi <=u bound and c <=u bound - target_phi at pred
       implies target_phi + c neither wraps nor exceeds bound. */
    if (v->a == target_phi && v->b >= 0 && ssa_sub_covers(s, pred, target_phi, v->b, bound)) return true;
    if (v->b == target_phi && v->a >= 0 && ssa_sub_covers(s, pred, target_phi, v->a, bound)) return true;
  }
  return false;
}
static bool ssa_phi_bounded_le(Ssa *s, int32_t id, int32_t bound) {
  if (id < 0 || bound < 0 || !s->dom_enter) return false;
  SsaValue *v = &s->values[id];
  if (v->op != SO_PHI || !ssa_val_count(s, v)) return false;
  uint32_t h = v->block, bb = s->values[bound].block;
  if (bb == h || bb >= s->block_count || h >= s->block_count) return false;
  if (s->dom_enter[bb] > s->dom_enter[h] || s->dom_leave[h] > s->dom_leave[bb]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (ssa_val_count(s, v) != hb->preds.count) return false;
  bool any_base = false;
  for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
    int32_t arm = (int32_t)s->lists[ssa_val_list(s, v) + p];
    if (arm != id) any_base = true;
    if (!ssa_phi_arm_le(s, hb->preds.items[p], arm, bound, id, h, 0)) return false;
  }
  return any_base;
}
static bool ssa_below_via_phi_le(Ssa *s, uint32_t block, int32_t x, int32_t bound) {
  uint32_t fblocks[64];
  uint32_t fc = ssa_fact_blocks(s, x, block, fblocks);
  for (uint32_t i = 0; i < fc; ++i) {
    int32_t cmp_id; bool holds; uint32_t next;
    if (!ssa_fact(s, fblocks[i], &cmp_id, &holds, &next)) continue;
    SsaValue *c = &s->values[cmp_id];
    Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
    int32_t upper = -1;
    if (c->a == x && cond == CC_B) upper = c->b;
    else if (c->b == x && cond == CC_A) upper = c->a;
    if (upper >= 0 && upper != bound && ssa_phi_bounded_le(s, upper, bound)) return true;
  }
  return false;
}
/* Whether `id` is `x & (cap - 1)` (directly, or a phi whose every arm is). */
static bool ssa_masked_by_cap_m1(Ssa *s, int32_t id, int32_t cap, unsigned depth) {
  if (id < 0 || cap < 0 || depth > 2) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_COPY) return ssa_masked_by_cap_m1(s, v->a, cap, depth + 1);
  if (v->op == SO_AND) {
    for (unsigned side = 0; side < 2; ++side) {
      int32_t m = side ? v->b : v->a;
      if (m < 0) continue;
      SsaValue *mv = &s->values[m];
      uint64_t mc;
      if (mv->op == SO_SUB && mv->a == cap && ssa_is_const(s, mv->b, &mc) && mc == 1) return true;
      if (mv->op == SO_ADD && ((mv->a == cap && ssa_is_const(s, mv->b, &mc) && mc == UINT64_MAX) ||
                               (mv->b == cap && ssa_is_const(s, mv->a, &mc) && mc == UINT64_MAX))) return true;
    }
    return false;
  }
  if (v->op == SO_PHI && ssa_val_count(s, v) && depth == 0) {
    for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
      int32_t arm = (int32_t)s->lists[ssa_val_list(s, v) + p];
      if (arm == id) continue;
      if (!ssa_masked_by_cap_m1(s, arm, cap, depth + 1)) return false;
    }
    return true;
  }
  return false;
}
/* Whether id is an unsigned remainder by cap, or a phi of such remainders
   and itself: x % cap <u cap whenever the remainder ran, since it cannot
   run with cap == 0 (its own check or the hardware stops first). So
   `xs[h % xs.len]` and a probe `i = (i + 1) % xs.len` stay in bounds. */
static bool ssa_reduced_by_cap(Ssa *s, int32_t id, int32_t cap, unsigned depth) {
  if (id < 0 || cap < 0 || depth > 2) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_COPY) return ssa_reduced_by_cap(s, v->a, cap, depth + 1);
  if (v->op == SO_REM) return !ssa_aux2(s, v) && v->cls == SC_INT && ssa_resolve(s, v->b) == ssa_resolve(s, cap);
  if (v->op == SO_PHI && ssa_val_count(s, v) && depth == 0) {
    for (uint32_t p = 0; p < ssa_val_count(s, v); ++p) {
      int32_t arm = (int32_t)s->lists[ssa_val_list(s, v) + p];
      if (arm == id) continue;
      if (!ssa_reduced_by_cap(s, arm, cap, depth + 1)) return false;
    }
    return true;
  }
  return false;
}
static bool ssa_phi_step_le_sibling(Ssa *s, uint32_t block, uint32_t before, int32_t x, int32_t bound) {
  if (x < 0 || bound < 0 || !s->dom_enter) return false;
  int32_t p1 = x;
  uint64_t off = 0;
  SsaValue *xv = &s->values[x];
  if (xv->op == SO_ADD && xv->cls == SC_INT) {
    uint64_t c;
    if (xv->a >= 0 && ssa_is_const(s, xv->b, &c)) { p1 = xv->a; off = c; }
    else if (xv->b >= 0 && ssa_is_const(s, xv->a, &c)) { p1 = xv->b; off = c; }
  }
  SsaValue *v1 = &s->values[p1];
  if (v1->op != SO_PHI || v1->cls != SC_INT || ssa_val_count(s, v1) != 2) return false;
  uint32_t h = v1->block;
  if (h >= s->block_count || s->dom_enter[h] > s->dom_enter[block] || s->dom_leave[block] > s->dom_leave[h]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (hb->preds.count != 2) return false;
  unsigned back = s->blocks[hb->preds.items[0]].order >= hb->order ? 0 : 1;
  uint32_t entry_pred = hb->preds.items[1 - back], back_pred = hb->preds.items[back];
  if (s->blocks[entry_pred].order >= hb->order || s->blocks[back_pred].order < hb->order) return false;
  int32_t init1 = (int32_t)s->lists[ssa_val_list(s, v1) + 1 - back];
  int32_t next1 = (int32_t)s->lists[ssa_val_list(s, v1) + back];
  uint64_t c1;
  if (!ssa_is_const(s, init1, &c1) || next1 < 0) return false;
  /* p1 advances by at most +1 on the backedge (directly, unchanged, or via select). */
  SsaValue *n1 = &s->values[next1];
  bool step1_ok = next1 == p1;
  if (!step1_ok && n1->op == SO_ADD && n1->cls == SC_INT) {
    uint64_t st;
    if ((n1->a == p1 && ssa_is_const(s, n1->b, &st) && st <= 1) ||
        (n1->b == p1 && ssa_is_const(s, n1->a, &st) && st <= 1))
      step1_ok = true;
  } else if (!step1_ok && n1->op == SO_SELECT && n1->b >= 0 && n1->c >= 0) {
    int32_t arms[2] = {n1->b, n1->c};
    step1_ok = true;
    for (unsigned a = 0; a < 2 && step1_ok; ++a) {
      if (arms[a] == p1) continue;
      SsaValue *av = &s->values[arms[a]];
      uint64_t st;
      if (!(av->op == SO_ADD && av->cls == SC_INT &&
            ((av->a == p1 && ssa_is_const(s, av->b, &st) && st <= 1) ||
             (av->b == p1 && ssa_is_const(s, av->a, &st) && st <= 1))))
        step1_ok = false;
    }
  }
  if (!step1_ok) return false;
  /* Find a sibling phi p2 in the same header stepping by +1 with c1 + off <= c2
     and p2 <u bound both at block and at the backedge predecessor (no wrap). */
  SSA_FOR_VAL(s, hb, p2) {
    SsaValue *v2 = &s->values[p2];
    if (v2->op != SO_PHI) break;
    if (p2 == p1 || v2->dead || v2->cls != SC_INT || ssa_val_count(s, v2) != 2) continue;
    int32_t init2 = (int32_t)s->lists[ssa_val_list(s, v2) + 1 - back];
    int32_t next2 = (int32_t)s->lists[ssa_val_list(s, v2) + back];
    uint64_t c2, st2;
    if (!ssa_is_const(s, init2, &c2) || next2 < 0) continue;
    if (c1 > c2 || off > c2 - c1) continue;
    SsaValue *n2 = &s->values[next2];
    if (!(n2->op == SO_ADD && n2->cls == SC_INT &&
          ((n2->a == p2 && ssa_is_const(s, n2->b, &st2) && st2 == 1) ||
           (n2->b == p2 && ssa_is_const(s, n2->a, &st2) && st2 == 1))))
      continue;
    bool p2_at_block = ssa_established(s, block, before, p2, bound, CC_B) ||
                       ssa_unsigned_bound_fact(s, block, p2, bound);
    if (!p2_at_block) continue;
    bool p2_at_back = ssa_established(s, back_pred, UINT32_MAX, p2, bound, CC_B) ||
                      ssa_unsigned_bound_fact(s, back_pred, p2, bound);
    if (p2_at_back) return true;
  }
  return false;
}
static bool ssa_le_bound(Ssa *s, uint32_t block, uint32_t before, int32_t base, int32_t bound) {
  if (base < 0 || bound < 0) return false;
  uint64_t alo = 0, ahi = 0, blo = 0, bhi = 0;
  ssa_range(s, base, block, &alo, &ahi, 0);
  ssa_range(s, bound, block, &blo, &bhi, 0);
  if (ahi <= blo) return true;
  return ssa_established(s, block, before, base, bound, CC_BE) ||
         ssa_established(s, block, before, base, bound, CC_B) ||
         ssa_phi_bounded_le(s, base, bound);
}
/* Whether some bound B satisfies base <=u B and addend <=u B - base at `block`,
   which proves base + addend cannot wrap unsigned (so base <=u base + addend). */
static bool ssa_sub_proves_nowrap(Ssa *s, uint32_t block, uint32_t before, int32_t base, int32_t addend) {
  if (base < 0 || addend < 0 || block >= s->block_count) return false;
  int32_t cands[2] = {-1, -1};
  int32_t ma = -1, mb = -1;
  if (ssa_select_min_of(s, addend, &ma, &mb)) { cands[0] = ma; cands[1] = mb; }
  else if (s->values[addend].op == SO_PHI && ssa_val_count(s, &s->values[addend]) == 2) {
    cands[0] = (int32_t)s->lists[ssa_val_list(s, &s->values[addend])];
    cands[1] = (int32_t)s->lists[ssa_val_list(s, &s->values[addend]) + 1];
  } else cands[0] = addend;
  for (unsigned i = 0; i < 2; ++i) {
    if (cands[i] < 0) continue;
    SsaValue *sv = &s->values[cands[i]];
    if (sv->op == SO_COPY && sv->a >= 0) sv = &s->values[sv->a];
    if ((sv->op == SO_SUB || sv->op == SO_SUBO) && sv->cls == SC_INT && !ssa_aux2(s, sv) && sv->a >= 0 && sv->b == base &&
        ssa_le_bound(s, block, before, base, sv->a) && ssa_sub_covers(s, block, base, addend, sv->a))
      return true;
  }
  uint64_t need = 0;
  bool need_const = ssa_is_const(s, addend, &need);
  uint32_t at = block;
  for (unsigned depth = 0; depth < 12 && at < s->block_count; ++depth) {
    int32_t cmp_id = -1; bool holds = false; uint32_t next = UINT32_MAX;
    if (ssa_fact(s, at, &cmp_id, &holds, &next)) {
      SsaValue *c = &s->values[cmp_id];
      Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      int32_t lhs = -1, rhs = -1;
      bool strict = false;
      if (cond == CC_AE || cond == CC_A) { lhs = c->a; rhs = c->b; strict = cond == CC_A; }
      else if (cond == CC_BE || cond == CC_B) { lhs = c->b; rhs = c->a; strict = cond == CC_B; }
      if (lhs >= 0 && rhs >= 0) {
        SsaValue *sv = &s->values[lhs];
        if (sv->op == SO_COPY && sv->a >= 0) sv = &s->values[sv->a];
        if ((sv->op == SO_SUB || sv->op == SO_SUBO) && sv->cls == SC_INT && !ssa_aux2(s, sv) && sv->a >= 0 && sv->b == base) {
          bool ok = rhs == addend;
          uint64_t k = 0;
          if (!ok && need_const && ssa_is_const(s, rhs, &k))
            ok = !strict ? need <= k : (need <= k || (k < UINT64_MAX && need <= k + 1));
          if (ok && ssa_le_bound(s, block, before, base, sv->a)) return true;
        }
      }
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) break;
    at = next;
  }
  return false;
}
/* Whether a dominating branch at `block` establishes (base + K) <u bound for some
   constant K >= min_k (if bound < 0, matches any bound). Returns K in *out_k,
   whether the add was an unsigned checked SO_ADDO in *out_checked, and the matched
   bound in *out_bound when non-NULL. */
static bool ssa_fact_add_below_ex(Ssa *s, uint32_t block, int32_t base, uint64_t min_k, int32_t bound,
                                  uint64_t *out_k, bool *out_checked, int32_t *out_bound) {
  if (base < 0 || block >= s->block_count) return false;
  uint32_t at = block;
  for (unsigned depth = 0; depth < 12 && at < s->block_count; ++depth) {
    int32_t cmp_id = -1; bool holds = false; uint32_t next = UINT32_MAX;
    if (ssa_fact(s, at, &cmp_id, &holds, &next)) {
      SsaValue *c = &s->values[cmp_id];
      Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
      int32_t sum_id = -1, matched_bound = -1;
      if ((bound < 0 || c->b == bound) && cond == CC_B) { sum_id = c->a; matched_bound = c->b; }
      else if ((bound < 0 || c->a == bound) && cond == CC_A) { sum_id = c->b; matched_bound = c->a; }
      if (sum_id >= 0) {
        SsaValue *av = &s->values[sum_id];
        if (av->op == SO_COPY && av->a >= 0) av = &s->values[av->a];
        uint64_t k = 0;
        if ((av->op == SO_ADD || (av->op == SO_ADDO && !ssa_aux2(s, av))) && av->cls == SC_INT &&
            ((av->a == base && ssa_is_const(s, av->b, &k)) || (av->b == base && ssa_is_const(s, av->a, &k))) &&
            k >= min_k && k >= 1) {
          if (out_k) *out_k = k;
          if (out_checked) *out_checked = (av->op == SO_ADDO && !ssa_aux2(s, av));
          if (out_bound) *out_bound = matched_bound;
          return true;
        }
      }
    }
    if (next == UINT32_MAX || next == at || next >= s->block_count) break;
    at = next;
  }
  return false;
}
static bool ssa_fact_add_below(Ssa *s, uint32_t block, int32_t phi, uint64_t min_k, int32_t bound, uint64_t *out_k) {
  return bound >= 0 && ssa_fact_add_below_ex(s, block, phi, min_k, bound, out_k, NULL, NULL);
}
/* Whether a dominating branch established SO_ADDO(base, K) <u bound (unsigned
   no-overflow) for K >= off, where x is base (off == 0) or base + off. */
static bool ssa_checked_offset_below(Ssa *s, uint32_t block, int32_t x, int32_t bound) {
  if (x < 0 || bound < 0 || block >= s->block_count) return false;
  int32_t base = x;
  uint64_t off = 0;
  SsaValue *xv = &s->values[x];
  if ((xv->op == SO_ADD || (xv->op == SO_ADDO && !ssa_aux2(s, xv))) && xv->cls == SC_INT) {
    uint64_t c = 0;
    if (xv->a >= 0 && ssa_is_const(s, xv->b, &c)) { base = xv->a; off = c; }
    else if (xv->b >= 0 && ssa_is_const(s, xv->a, &c)) { base = xv->b; off = c; }
  }
  bool checked = false;
  return ssa_fact_add_below_ex(s, block, base, off, bound, NULL, &checked, NULL) && checked;
}
/* Whether an unsigned addition (base + off) cannot overflow because either:
   (1) a dominating branch already established SO_ADDO(base, K) <u some_bound for K >= off, or
   (2) base is a monotonic loop phi starting at c0 <= UINT64_MAX - K stepping by <= 1
       while guarded by (base + K) <u some_bound on the back-edge with K >= off. */
static bool ssa_offset_add_nowrap(Ssa *s, uint32_t block, int32_t base, uint64_t off) {
  if (base < 0 || !off || block >= s->block_count) return false;
  bool checked = false;
  if (ssa_fact_add_below_ex(s, block, base, off, -1, NULL, &checked, NULL) && checked) return true;
  if (!s->dom_enter) return false;
  SsaValue *pv = &s->values[base];
  if (pv->op != SO_PHI || pv->cls != SC_INT || ssa_val_count(s, pv) != 2) return false;
  uint32_t h = pv->block;
  if (h >= s->block_count || s->dom_enter[h] > s->dom_enter[block] || s->dom_leave[block] > s->dom_leave[h]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (hb->preds.count != 2) return false;
  unsigned back = s->blocks[hb->preds.items[0]].order >= hb->order ? 0 : 1;
  uint32_t entry_pred = hb->preds.items[1 - back], back_pred = hb->preds.items[back];
  if (s->blocks[entry_pred].order >= hb->order || s->blocks[back_pred].order < hb->order) return false;
  int32_t init = (int32_t)s->lists[ssa_val_list(s, pv) + 1 - back];
  int32_t next = (int32_t)s->lists[ssa_val_list(s, pv) + back];
  uint64_t c0 = 0;
  if (!ssa_is_const(s, init, &c0) || next < 0) return false;
  SsaValue *nv = &s->values[next];
  bool step_ok = next == base;
  if (!step_ok && (nv->op == SO_ADD || (nv->op == SO_ADDO && !ssa_aux2(s, nv))) && nv->cls == SC_INT) {
    uint64_t st = 0;
    if ((nv->a == base && ssa_is_const(s, nv->b, &st) && st <= 1) ||
        (nv->b == base && ssa_is_const(s, nv->a, &st) && st <= 1))
      step_ok = true;
  }
  if (!step_ok) return false;
  uint64_t k = 0;
  if (!ssa_fact_add_below_ex(s, back_pred, base, off, -1, &k, NULL, NULL)) return false;
  return c0 <= UINT64_MAX - k;
}
/* For a monotonic loop phi starting at constant c0 <= UINT64_MAX - K and
   stepping by at most +1 while guarded by (phi + K) <u bound on the backedge,
   phi + K never wraps, so (phi + off) <u bound holds for every 0 <= off <= K. */
static bool ssa_phi_offset_below(Ssa *s, uint32_t block, int32_t x, int32_t bound) {
  if (x < 0 || bound < 0 || !s->dom_enter) return false;
  int32_t phi = x;
  uint64_t off = 0;
  SsaValue *xv = &s->values[x];
  if ((xv->op == SO_ADD || (xv->op == SO_ADDO && !ssa_aux2(s, xv))) && xv->cls == SC_INT) {
    uint64_t c = 0;
    if (xv->a >= 0 && ssa_is_const(s, xv->b, &c)) { phi = xv->a; off = c; }
    else if (xv->b >= 0 && ssa_is_const(s, xv->a, &c)) { phi = xv->b; off = c; }
  }
  SsaValue *pv = &s->values[phi];
  if (pv->op != SO_PHI || pv->cls != SC_INT || ssa_val_count(s, pv) != 2) return false;
  uint32_t h = pv->block;
  if (h >= s->block_count || s->dom_enter[h] > s->dom_enter[block] || s->dom_leave[block] > s->dom_leave[h]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (hb->preds.count != 2) return false;
  unsigned back = s->blocks[hb->preds.items[0]].order >= hb->order ? 0 : 1;
  uint32_t entry_pred = hb->preds.items[1 - back], back_pred = hb->preds.items[back];
  if (s->blocks[entry_pred].order >= hb->order || s->blocks[back_pred].order < hb->order) return false;
  int32_t init = (int32_t)s->lists[ssa_val_list(s, pv) + 1 - back];
  int32_t next = (int32_t)s->lists[ssa_val_list(s, pv) + back];
  uint64_t c0 = 0;
  if (!ssa_is_const(s, init, &c0) || next < 0) return false;
  SsaValue *nv = &s->values[next];
  bool step_ok = next == phi;
  if (!step_ok && (nv->op == SO_ADD || (nv->op == SO_ADDO && !ssa_aux2(s, nv))) && nv->cls == SC_INT) {
    uint64_t st = 0;
    if ((nv->a == phi && ssa_is_const(s, nv->b, &st) && st <= 1) ||
        (nv->b == phi && ssa_is_const(s, nv->a, &st) && st <= 1))
      step_ok = true;
  }
  if (!step_ok) return false;
  uint64_t k = 0;
  if (!ssa_fact_add_below(s, block, phi, off, bound, &k)) return false;
  if (c0 > UINT64_MAX - k) return false;
  return ssa_fact_add_below(s, back_pred, phi, k, bound, NULL);
}
/* Whether x <=u y is statically guaranteed at `block` (before position `before`):
   bitwise AND / unsigned right shift / unsigned division never increase an
   unsigned value, and established <=/< facts or bounded phis carry through. */
static bool ssa_unsigned_le_value(Ssa *s, uint32_t block, uint32_t before, int32_t x, int32_t y, unsigned depth) {
  if (x < 0 || y < 0 || depth > 4) return false;
  x = ssa_resolve(s, x);
  y = ssa_resolve(s, y);
  if (x == y) return true;
  if (ssa_established(s, block, before, x, y, CC_BE) || ssa_established(s, block, before, x, y, CC_B) ||
      ssa_phi_bounded_le(s, x, y))
    return true;
  SsaValue *v = &s->values[x];
  uint64_t c = 0;
  if (v->op == SO_AND)
    return ssa_unsigned_le_value(s, block, before, v->a, y, depth + 1) ||
           ssa_unsigned_le_value(s, block, before, v->b, y, depth + 1);
  if (v->op == SO_SHR)
    return ssa_unsigned_le_value(s, block, before, v->a, y, depth + 1);
  if (v->op == SO_DIV && !ssa_aux2(s, v) && ssa_is_const(s, v->b, &c) && c >= 1)
    return ssa_unsigned_le_value(s, block, before, v->a, y, depth + 1);
  return false;
}
/* Whether a dominating branch establishes x <u upper with upper <=u bound
   (e.g. j < (n & ~3) where row.len == n). */
static bool ssa_below_via_le_value(Ssa *s, uint32_t block, uint32_t before, int32_t x, int32_t bound) {
  if (x < 0 || bound < 0 || !s->dom_enter) return false;
  uint32_t fblocks[64];
  uint32_t fc = ssa_fact_blocks(s, x, block, fblocks);
  for (uint32_t i = 0; i < fc; ++i) {
    int32_t cmp_id; bool holds; uint32_t next;
    if (!ssa_fact(s, fblocks[i], &cmp_id, &holds, &next)) continue;
    SsaValue *c = &s->values[cmp_id];
    Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
    int32_t upper = -1;
    if (c->a == x && cond == CC_B) upper = c->b;
    else if (c->b == x && cond == CC_A) upper = c->a;
    if (upper >= 0 && upper != bound && ssa_unsigned_le_value(s, block, before, upper, bound, 0))
      return true;
  }
  return false;
}
/* For a loop phi starting at a multiple of step = 2^k (1 <= k <= 6) and
   stepping by +step while guarded by phi <u limit where limit is also a
   multiple of step: phi stays a multiple of step, phi + step never wraps,
   and phi + off <u limit holds for every 0 <= off < step. If bound >= 0,
   also requires limit <=u bound; if bound < 0, merely proves phi + off
   cannot wrap unsigned. */
static bool ssa_aligned_stride_below(Ssa *s, uint32_t block, uint32_t before, int32_t x, uint64_t extra_off, int32_t bound) {
  if (x < 0 || !s->dom_enter) return false;
  uint64_t off = extra_off;
  int32_t phi = x;
  SsaValue *xv = &s->values[x];
  if (xv->op == SO_COPY && xv->a >= 0) { phi = xv->a; xv = &s->values[phi]; }
  if ((xv->op == SO_ADD || (xv->op == SO_ADDO && !ssa_aux2(s, xv))) && xv->cls == SC_INT) {
    uint64_t c = 0;
    if (xv->a >= 0 && ssa_is_const(s, xv->b, &c) && c <= UINT64_MAX - off) { phi = xv->a; off += c; }
    else if (xv->b >= 0 && ssa_is_const(s, xv->a, &c) && c <= UINT64_MAX - off) { phi = xv->b; off += c; }
  }
  SsaValue *pv = &s->values[phi];
  if (pv->op != SO_PHI || pv->cls != SC_INT || ssa_val_count(s, pv) != 2) return false;
  uint32_t h = pv->block;
  if (h >= s->block_count || s->dom_enter[h] > s->dom_enter[block] || s->dom_leave[block] > s->dom_leave[h]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (hb->preds.count != 2) return false;
  unsigned back = s->blocks[hb->preds.items[0]].order >= hb->order ? 0 : 1;
  uint32_t entry_pred = hb->preds.items[1 - back], back_pred = hb->preds.items[back];
  if (s->blocks[entry_pred].order >= hb->order || s->blocks[back_pred].order < hb->order) return false;
  int32_t init = (int32_t)s->lists[ssa_val_list(s, pv) + 1 - back];
  int32_t next = (int32_t)s->lists[ssa_val_list(s, pv) + back];
  uint64_t c0 = 0, step = 0;
  if (!ssa_is_const(s, init, &c0) || next < 0) return false;
  SsaValue *nv = &s->values[next];
  if (nv->op != SO_ADD && !(nv->op == SO_ADDO && !ssa_aux2(s, nv))) return false;
  if (nv->cls != SC_INT) return false;
  if (nv->a == phi && ssa_is_const(s, nv->b, &step)) {}
  else if (nv->b == phi && ssa_is_const(s, nv->a, &step)) {}
  else return false;
  if (step < 2 || step > 64 || (step & (step - 1)) != 0) return false;
  if ((c0 & (step - 1)) != 0 || off >= step) return false;
  unsigned k = ssa_low_zero_bits(step, 6);
  uint32_t fblocks[64];
  uint32_t fc = ssa_fact_blocks(s, phi, block, fblocks);
  for (uint32_t i = 0; i < fc; ++i) {
    int32_t cmp_id; bool holds; uint32_t next_b;
    if (!ssa_fact(s, fblocks[i], &cmp_id, &holds, &next_b)) continue;
    SsaValue *c = &s->values[cmp_id];
    Cond cond = holds ? (Cond)c->cond : ssa_negate((Cond)c->cond);
    int32_t limit = -1;
    if (c->a == phi && cond == CC_B) limit = c->b;
    else if (c->b == phi && cond == CC_A) limit = c->a;
    if (limit < 0 || ssa_zero_bits_at(s, limit, block, 0) < k) continue;
    if (!ssa_unsigned_bound_fact(s, back_pred, phi, limit)) continue;
    if (bound < 0 || ssa_unsigned_le_value(s, block, before, limit, bound, 0))
      return true;
  }
  return false;
}
/* Whether an unsigned loop accumulator `acc` (a phi at a counted loop header H
   starting at 0, incremented by at most `k` per iteration) is bounded by the
   header's index phi `idx` (starting at c0 >= 0, stepping by `k`, and known
   idx <u bound at block b), proving acc + step <= idx + step <= bound. */
static bool ssa_acc_step_matches(Ssa *s, int32_t val, int32_t acc, uint64_t max_step) {
  if (val == acc) return true;
  if (val < 0) return false;
  SsaValue *v = &s->values[val];
  uint64_t d = 0;
  if ((v->op == SO_ADD || (v->op == SO_ADDO && !ssa_aux2(s, v))) && v->cls == SC_INT) {
    if (v->a == acc && ssa_is_const(s, v->b, &d) && d <= max_step) return true;
    if (v->b == acc && ssa_is_const(s, v->a, &d) && d <= max_step) return true;
  }
  return false;
}
static bool ssa_acc_bounded_by_index(Ssa *s, uint32_t b, uint32_t kept, int32_t acc, uint64_t step) {
  if (acc < 0 || step == 0 || !s->dom_enter) return false;
  SsaValue *ap = &s->values[acc];
  if (ap->op != SO_PHI || ssa_val_count(s, ap) != 2) return false;
  uint32_t h = ap->block;
  if (h >= s->block_count || s->dom_enter[h] > s->dom_enter[b] || s->dom_leave[b] > s->dom_leave[h]) return false;
  SsaBlock *hb = &s->blocks[h];
  if (hb->kind != SB_IF || hb->control < 0 || hb->preds.count != 2) return false;
  uint64_t c0 = 0;
  int entry_slot = -1;
  for (int p = 0; p < 2; ++p) {
    int32_t inc = (int32_t)s->lists[ssa_val_list(s, ap) + (uint32_t)p];
    if (ssa_is_const(s, inc, &c0) && c0 == 0) { entry_slot = p; break; }
  }
  if (entry_slot < 0) return false;
  int latch_slot = 1 - entry_slot;
  SsaValue *cmp = &s->values[hb->control];
  if (cmp->op != SO_CMP) return false;
  int32_t idx = -1, bound = -1;
  if (cmp->cond == CC_B) { idx = cmp->a; bound = cmp->b; }
  else if (cmp->cond == CC_A) { idx = cmp->b; bound = cmp->a; }
  else if (cmp->cond == CC_AE) { idx = cmp->a; bound = cmp->b; }
  else if (cmp->cond == CC_BE) { idx = cmp->b; bound = cmp->a; }
  else return false;
  if (idx < 0 || bound < 0 || idx == acc) return false;
  SsaValue *ip = &s->values[idx];
  if (ip->op != SO_PHI || ip->block != h || ssa_val_count(s, ip) != 2) return false;
  uint64_t idx0 = 0, k = 0;
  if (!ssa_is_const(s, (int32_t)s->lists[ssa_val_list(s, ip) + (uint32_t)entry_slot], &idx0)) return false;
  int32_t idx_next = (int32_t)s->lists[ssa_val_list(s, ip) + (uint32_t)latch_slot];
  if (idx_next < 0) return false;
  SsaValue *in = &s->values[idx_next];
  if (!((in->op == SO_ADD || (in->op == SO_ADDO && !ssa_aux2(s, in))) && in->cls == SC_INT)) return false;
  if (!((in->a == idx && ssa_is_const(s, in->b, &k)) || (in->b == idx && ssa_is_const(s, in->a, &k)))) return false;
  if (k < step || step != 1) return false;
  /* Check idx <u bound is established at b. */
  if (!ssa_established(s, b, kept, idx, bound, CC_B)) return false;
  /* Every path into the latch updates acc by at most k. */
  int32_t acc_next = (int32_t)s->lists[ssa_val_list(s, ap) + (uint32_t)latch_slot];
  if (ssa_acc_step_matches(s, acc_next, acc, k)) return true;
  if (acc_next >= 0 && s->values[acc_next].op == SO_PHI && ssa_val_count(s, &s->values[acc_next]) <= 8) {
    SsaValue *np = &s->values[acc_next];
    for (uint32_t j = 0; j < ssa_val_count(s, np); ++j)
      if (!ssa_acc_step_matches(s, (int32_t)s->lists[ssa_val_list(s, np) + j], acc, k)) return false;
    return true;
  }
  return false;
}
bool ssa_prove(Ssa *s, const uint32_t *order, uint32_t n) {
  bool has_target = false;
  for (uint32_t i = 0; i < n && !has_target; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    if (block->kind == SB_IF && block->control >= 0) { has_target = true; break; }
    SSA_FOR_VAL(s, block, id) {
      const SsaValue *v = &s->values[id];
      if (v->op == SO_CHECK || v->op == SO_ADDO || v->op == SO_MULO || v->op == SO_SUBO ||
          (v->op == SO_EXT && !ssa_aux2(s, v) && ssa_aux(s, v) > 0 && ssa_aux(s, v) < 64) ||
          (v->op == SO_ITOF && ssa_aux(s, v))) {
        has_target = true;
        break;
      }
    }
  }
  if (!has_target) return false;
  bool changed = false;
  /* Proving replaces branch controls with constants but never adds a
     comparison, so this index stays a superset of what ssa_fact returns. */
  ssa_fact_index(s, order, n);
  /* Each prove starts a new stamp, and so does rewriting an overflow test or
     a branch control, which changes ranges. Stamp 0 marks unused slots. */
  /* Without a pool, or if the memo cannot be made, ranges are computed
     directly; the memo returns exactly what the computation would. */
  SsaPool *pool = s->pool;
  if (pool && !pool->range_memo) pool->range_memo = calloc(SSA_RANGE_MEMO, sizeof(SsaRangeMemo));
  s->range_memo = pool ? pool->range_memo : NULL;
  s->range_stamp = pool ? ++pool->range_stamp : 0;
  /* Dominator-scoped equality propagation: when a single-predecessor block `b`
     is entered on an `a == b_val` branch edge (`if x != y { return }`), replace
     the later/non-constant operand with the canonical one in every block
     dominated by `b`. Eliminates duplicate length checks (`left.len == right.len`
     in two-slice loops) and constant-folds guarded lengths. */
  if (!s->cfg_dirty && s->dom_valid && s->dom_enter && s->dom_leave) {
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t b = order[i];
      SsaBlock *blk = &s->blocks[b];
      if (blk->preds.count != 1) continue;
      uint32_t p = blk->preds.items[0];
      if (p >= s->block_count || p == b || blk->idom != p) continue;
      uint32_t b_in = s->dom_enter[b], b_out = s->dom_leave[b];
      if (b_in >= b_out || s->dom_enter[p] >= b_in || b_out > s->dom_leave[p]) continue;
      SsaBlock *pb = &s->blocks[p];
      if (pb->kind != SB_IF || pb->control < 0 || pb->succ[0] == pb->succ[1]) continue;
      SsaValue *cmp = &s->values[pb->control];
      if (cmp->dead || cmp->op != SO_CMP || cmp->a < 0 || cmp->b < 0) continue;
      bool eq_edge = (cmp->cond == CC_E && pb->succ[0] == b) || (cmp->cond == CC_NE && pb->succ[1] == b);
      if (!eq_edge) continue;
      int32_t x = ssa_resolve(s, cmp->a), y = ssa_resolve(s, cmp->b);
      if (x < 0 || y < 0 || x == y) continue;
      SsaValue *vx = &s->values[x], *vy = &s->values[y];
      if (vx->cls != SC_INT || vy->cls != SC_INT) continue;
      int32_t from = -1, to = -1;
      if (vx->op == SO_CONST && vy->op != SO_CONST) { from = y; to = x; }
      else if (vy->op == SO_CONST && vx->op != SO_CONST) { from = x; to = y; }
      else if (vx->op != SO_CONST && vy->op != SO_CONST) {
        if (vx->block == vy->block) { to = x < y ? x : y; from = x < y ? y : x; }
        else if (vx->block < s->block_count && vy->block < s->block_count &&
                 s->dom_enter[vx->block] <= s->dom_enter[vy->block] &&
                 s->dom_leave[vy->block] <= s->dom_leave[vx->block]) { to = x; from = y; }
        else { to = y; from = x; }
      }
      if (from < 0 || to < 0) continue;
      uint8_t top = s->values[to].op, fop = s->values[from].op;
      if (top == SO_FRAME || top == SO_SYMBOL || fop == SO_FRAME || fop == SO_SYMBOL) continue;
      uint32_t to_blk = s->values[to].block;
      if (to_blk >= s->block_count || s->dom_enter[to_blk] > s->dom_enter[p] || s->dom_leave[p] > s->dom_leave[to_blk])
        continue;
      bool sub = false;
      for (uint32_t j = i; j < n; ++j) {
        uint32_t u = order[j];
        if (s->dom_enter[u] < b_in || s->dom_leave[u] > b_out) continue;
        SsaBlock *ub = &s->blocks[u];
        if (ub->kind == SB_IF || ub->kind == SB_RETURN || ub->kind == SB_SWITCH) {
          if (ub->control == from) { ub->control = to; sub = true; }
          if (ub->control2 == from) { ub->control2 = to; sub = true; }
          if (ub->control3 == from) { ub->control3 = to; sub = true; }
          if (ub->control4 == from) { ub->control4 = to; sub = true; }
        }
        SSA_FOR_VAL(s, ub, vid) {
          if (s->values[vid].dead) continue;
          uint32_t oc = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
          for (uint32_t o = 0; o < oc; ++o) {
            if (*ssa_slots[o] == from) { *ssa_slots[o] = to; sub = true; }
          }
        }
      }
      if (sub) { changed = true; ++s->range_stamp; }
    }
  }
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    /* Edge-fact folding on phis: when a predecessor branches directly on a phi
       arm (`if c { ... } else { return c }`), the false edge knows `c == 0`
       and the true edge knows `c == 1` for boolean values. Replaces the arm
       with a constant so single-use SO_CMP can fuse into SB_IF. */
    SSA_FOR_VAL(s, block, pid) {
      SsaValue *pv = &s->values[pid];
      if (pv->op != SO_PHI) break;
      if (pv->dead || pv->cls != SC_INT || ssa_val_count(s, pv) != block->preds.count) continue;
      for (uint32_t pi = 0; pi < ssa_val_count(s, pv); ++pi) {
        int32_t op = (int32_t)s->lists[ssa_val_list(s, pv) + pi];
        if (op < 0 || s->values[op].op == SO_CONST) continue;
        uint32_t pred_id = block->preds.items[pi];
        if (pred_id >= s->block_count) continue;
        uint32_t branch_id = pred_id, edge_target = b;
        SsaBlock *pb = &s->blocks[branch_id];
        if (pb->kind == SB_PLAIN && pb->preds.count == 1 && pb->preds.items[0] < s->block_count) {
          edge_target = branch_id;
          branch_id = pb->preds.items[0];
          pb = &s->blocks[branch_id];
        }
        if (pb->kind != SB_IF || pb->control != op || pb->succ[0] == pb->succ[1]) continue;
        int64_t kv = -1;
        if (pb->succ[1] == edge_target) kv = 0;
        else if (pb->succ[0] == edge_target) {
          SsaValue *ov = &s->values[op];
          if (ov->op == SO_CMP || ov->op == SO_FCMP || (ov->op == SO_EXT && !ssa_aux2(s, ov) && ssa_aux(s, ov) == 1)) kv = 1;
        }
        if (kv >= 0) {
          int32_t c = ssa_value(s, pred_id, SO_CONST, SC_INT, -1, -1, -1, kv, 0);
          if (s->failed) return changed;
          ssa_block_append(s, pred_id, (uint32_t)c);
          s->lists[ssa_val_list(s, &s->values[pid]) + pi] = (uint32_t)c;
          block = &s->blocks[b];
          pv = &s->values[pid];
          changed = true;
        }
      }
    }
    uint32_t kept = 0;
    SSA_FOR_VAL_SAFE(s, block, id, nxt) {
      SsaValue *v = &s->values[id];
      uint64_t alo, ahi, blo, bhi;
      if (v->op == SO_CHECK) {
        ssa_range(s, v->a, b, &alo, &ahi, 0);
        ssa_range(s, v->b, b, &blo, &bhi, 0);
        bool proven = false;
        switch (v->cond) {
        case CC_B:
          proven = ahi < blo || ssa_unsigned_bound_fact(s, b, v->a, v->b) ||
                   ssa_established(s, b, kept, v->a, v->b, CC_B) || ssa_shrinks(s, b, v->a, v->b, 0) ||
                   ssa_established_step_above(s, b, kept, v->a, v->b, ahi) ||
                   ssa_phi_bounded(s, v->a, v->b) ||
                   ssa_down_count_below(s, b, kept, v->a, v->b) ||
                   ssa_below_via_phi_le(s, b, v->a, v->b) ||
                   ssa_phi_step_le_sibling(s, b, kept, v->a, v->b) ||
                   ssa_checked_offset_below(s, b, v->a, v->b) ||
                   ssa_phi_offset_below(s, b, v->a, v->b) ||
                   ssa_below_via_le_value(s, b, kept, v->a, v->b) ||
                   ssa_aligned_stride_below(s, b, kept, v->a, 0, v->b) ||
                   ssa_reduced_by_cap(s, v->a, v->b, 0);
          /* Exact equivalence for all uint64 x, cap: (x & (cap - 1)) <u cap
             iff cap != 0. Rewriting makes the check loop-invariant so CSE and
             guarded hoisting collapse every probe/ring-buffer check into one. */
          if (!proven && v->a >= 0 && v->b >= 0 && ssa_masked_by_cap_m1(s, v->a, v->b, 0)) {
            int32_t cap = v->b;
            if (ssa_established_nonzero(s, b, kept, cap)) { proven = true; }
            else {
              int32_t zero = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, 0, 0);
              if (!s->failed) {
                v = &s->values[id];
                v->a = cap; v->b = zero; v->cond = CC_NE;
                ssa_block_insert_before(s, b, id, (uint32_t)zero);
                ++kept;
                changed = true;
              }
            }
          }
          break;
        case CC_BE: {
          /* x < n, already checked, gives x <= n and x + 1 <= n: the bounds
             of xs[..j + 1] and xs[j + 1..] after xs[j] was read. */
          SsaValue *x = &s->values[v->a];
          int32_t step = x->op == SO_ADD && ssa_is_const(s, x->b, &blo) && blo == 1 ? x->a
                       : x->op == SO_ADD && ssa_is_const(s, x->a, &blo) && blo == 1 ? x->b : -1;
          ssa_range(s, v->b, b, &blo, &bhi, 0);
          proven = ahi <= blo || ssa_established(s, b, kept, v->a, v->b, CC_BE) ||
                   ssa_established(s, b, kept, v->a, v->b, CC_B) || ssa_shrinks(s, b, v->a, v->b, 0) ||
                   (step >= 0 && ssa_established(s, b, kept, step, v->b, CC_B));
          if (!proven && x->op == SO_ADD && x->cls == SC_INT && x->a >= 0 && x->b >= 0) {
            if ((s->values[x->a].op != SO_CONST && ssa_sub_covers(s, b, x->a, x->b, v->b) && ssa_le_bound(s, b, kept, x->a, v->b)) ||
                (s->values[x->b].op != SO_CONST && ssa_sub_covers(s, b, x->b, x->a, v->b) && ssa_le_bound(s, b, kept, x->b, v->b)))
              proven = true;
          }
          if (!proven && (x->op == SO_SUB || (x->op == SO_SUBO && !ssa_aux2(s, x))) && x->cls == SC_INT &&
              x->a == v->b && x->b >= 0) {
            /* (b - x) <=u b whenever x <=u b (or x = SO_SUBO already checked no underflow). */
            uint64_t xlo = 0, xhi = UINT64_MAX;
            ssa_range(s, x->b, b, &xlo, &xhi, 0);
            if (x->op == SO_SUBO || blo >= xhi || ssa_le_bound(s, b, kept, x->b, v->b)) proven = true;
          }
          if (!proven && v->b >= 0) {
            SsaValue *y = &s->values[v->b];
            if ((y->op == SO_ADD || (y->op == SO_ADDO && !ssa_aux2(s, y))) && y->cls == SC_INT && y->a >= 0 && y->b >= 0) {
              bool y_nowrap = y->op == SO_ADDO;
              uint64_t olo = 0, ohi = UINT64_MAX;
              if (!y_nowrap && y->a == v->a) { ssa_range(s, y->b, b, &olo, &ohi, 0); if (ahi <= UINT64_MAX - ohi) y_nowrap = true; }
              else if (!y_nowrap && y->b == v->a) { ssa_range(s, y->a, b, &olo, &ohi, 0); if (ahi <= UINT64_MAX - ohi) y_nowrap = true; }
              if ((y->a == v->a && (y_nowrap || ssa_sub_proves_nowrap(s, b, kept, v->a, y->b))) ||
                  (y->b == v->a && (y_nowrap || ssa_sub_proves_nowrap(s, b, kept, v->a, y->a))))
                proven = true;
              /* (base + c1) <=u (base + c2) whenever c1 <= c2 and base + c2 did not wrap. */
              if (!proven && (x->op == SO_ADD || (x->op == SO_ADDO && !ssa_aux2(s, x))) && x->cls == SC_INT) {
                uint64_t c1 = 0, c2 = 0;
                int32_t b1 = ssa_is_const(s, x->b, &c1) ? x->a : ssa_is_const(s, x->a, &c1) ? x->b : -1;
                int32_t b2 = ssa_is_const(s, y->b, &c2) ? y->a : ssa_is_const(s, y->a, &c2) ? y->b : -1;
                int32_t c2_id = ssa_is_const(s, y->b, &c2) ? y->b : y->a;
                if (b1 >= 0 && b1 == b2 && c1 <= c2 && (y_nowrap || ssa_sub_proves_nowrap(s, b, kept, b2, c2_id)))
                  proven = true;
              }
            }
          }
          break;
        }
        case CC_AE:
          proven = alo >= bhi || ssa_increment_fits(s, b, kept, v->a, v->b) ||
                   ssa_established(s, b, kept, v->a, v->b, CC_AE) ||
                   ssa_established(s, b, kept, v->b, v->a, CC_BE) ||
                   ssa_established(s, b, kept, v->a, v->b, CC_A) ||
                   ssa_established(s, b, kept, v->b, v->a, CC_B);
          break;
        case CC_NE: proven = (blo == 0 && bhi == 0 && alo > 0) || (alo == 0 && ahi == 0 && blo > 0) || ahi < blo || bhi < alo ||
                             ssa_established(s, b, kept, v->a, v->b, CC_NE) ||
                             (blo == 0 && bhi == 0 && ssa_established_nonzero(s, b, kept, v->a)) ||
                             (alo == 0 && ahi == 0 && ssa_established_nonzero(s, b, kept, v->b));
          break;
        case CC_E: {
          /* Narrowing checks: EXT(t) == t holds when t fits the width. */
          SsaValue *x = &s->values[v->a], *y = &s->values[v->b];
          if (x->op == SO_EXT && x->a == v->b && ssa_aux(s, x) < 64) {
            uint64_t limit = ssa_aux2(s, x) ? (UINT64_C(1) << (ssa_aux(s, x) - 1)) - 1 : (UINT64_C(1) << ssa_aux(s, x)) - 1;
            proven = blo <= limit && bhi <= limit;
          } else if (y->op == SO_EXT && y->a == v->a && ssa_aux(s, y) < 64) {
            uint64_t limit = ssa_aux2(s, y) ? (UINT64_C(1) << (ssa_aux(s, y) - 1)) - 1 : (UINT64_C(1) << ssa_aux(s, y)) - 1;
            proven = alo <= limit && ahi <= limit;
          } else {
            proven = (alo == ahi && blo == bhi && alo == blo) ||
                     ssa_established(s, b, kept, v->a, v->b, CC_E);
          }
          break;
        }
        default: break;
        }
        unsigned align;
        if (ssa_aux(s, v) == GUARD_NONNULL && ssa_address_facts(s, v->a, &align, true, 0)) proven = true;
        if (ssa_aux(s, v) == GUARD_ALIGNED && s->values[v->a].op == SO_AND && ssa_is_const(s, s->values[v->a].b, &blo)) {
          if (ssa_address_facts(s, s->values[v->a].a, &align, true, 0) && !(blo & ~((UINT64_C(1) << align) - 1)))
            proven = true;
          else if (!proven && v->cond == CC_E) {
            /* A dominating alignment check on the same pointer with at least
               as many low bits masked proves this check too. */
            int32_t ptr = s->values[v->a].a;
            uint32_t at = b, lim = kept;
            for (unsigned dep = 0; dep < 16 && !proven && at < s->block_count; ++dep) {
              SsaBlock *hb = &s->blocks[at];
              uint32_t q = 0;
              for (int32_t cid = hb->first_val; cid >= 0 && q < lim; cid = s->val_links[cid].next, ++q) {
                const SsaValue *cv = &s->values[cid];
                uint64_t pmask = 0;
                if (!cv->dead && cv->op == SO_CHECK && ssa_aux(s, cv) == GUARD_ALIGNED && cv->cond == CC_E &&
                    cv->a >= 0 && s->values[cv->a].op == SO_AND && s->values[cv->a].a == ptr &&
                    ssa_is_const(s, s->values[cv->a].b, &pmask) && (pmask & blo) == blo) {
                  proven = true;
                  break;
                }
              }
              uint32_t dom = hb->idom;
              if (dom == at || dom >= s->block_count) break;
              at = dom; lim = UINT32_MAX;
            }
          }
        }
        if (proven) { ssa_block_unlink(s, b, (uint32_t)id); changed = true; continue; }
      } else if (v->op == SO_EXT && !ssa_aux2(s, v) && ssa_aux(s, v) > 0 && ssa_aux(s, v) < 64 && v->a >= 0) {
        ssa_range(s, v->a, b, &alo, &ahi, 0);
        if (ahi <= ((UINT64_C(1) << ssa_aux(s, v)) - 1)) {
          ssa_replace(s, (uint32_t)id, v->a);
          v->dead = true;
          ssa_block_unlink(s, b, (uint32_t)id);
          changed = true;
          continue;
        }
      } else if (v->op == SO_ITOF && ssa_aux(s, v)) {
        ssa_range(s, v->a, b, &alo, &ahi, 0);
        if (ahi <= UINT64_C(0x7fffffffffffffff)) { ssa_set_aux(s, v, 0); changed = true; }
      } else if (v->op == SO_ADDO || v->op == SO_MULO || v->op == SO_SUBO) {
        ssa_range(s, v->a, b, &alo, &ahi, 0);
        ssa_range(s, v->b, b, &blo, &bhi, 0);
        uint64_t limit = ssa_aux2(s, v) ? UINT64_C(0x7fffffffffffffff) : UINT64_MAX;
        bool fits = false;
        if (v->op == SO_ADDO) fits = (ahi <= limit && bhi <= limit - ahi) ||
            (!ssa_aux2(s, v) && ((blo == 1 && bhi == 1 && (ssa_below_some(s, b, kept, v->a) || ssa_acc_bounded_by_index(s, b, kept, v->a, 1))) ||
                          (alo == 1 && ahi == 1 && (ssa_below_some(s, b, kept, v->b) || ssa_acc_bounded_by_index(s, b, kept, v->b, 1))) ||
                          (blo == bhi && blo > 0 && ssa_offset_add_nowrap(s, b, v->a, blo)) ||
                          (alo == ahi && alo > 0 && ssa_offset_add_nowrap(s, b, v->b, alo)) ||
                          ssa_sub_proves_nowrap(s, b, kept, v->a, v->b) ||
                          ssa_sub_proves_nowrap(s, b, kept, v->b, v->a)));
        else if (v->op == SO_MULO) fits = ahi <= limit && bhi <= limit && (!bhi || ahi <= limit / bhi);
        else {
          fits = !ssa_aux2(s, v) ? (alo >= bhi || ssa_le_bound(s, b, kept, v->b, v->a)) : (ahi <= limit && bhi <= limit);
          /* Unsigned x - (x / c) * c never underflows, nor does a - (a - x) when x <= a. */
          if (!fits && !ssa_aux2(s, v) && v->a >= 0 && v->b >= 0) {
            uint64_t dc = 0;
            int32_t dx = ssa_match_div_mul(s, v->b, b, 0, &dc);
            if (dx >= 0 && ssa_same_uval(s, dx, v->a, b, 0)) fits = true;
            else {
              SsaValue *sub = &s->values[v->b];
              if (sub->op == SO_SUB && sub->cls == SC_INT && sub->a == v->a && sub->b >= 0) {
                uint64_t xlo = 0, xhi = UINT64_MAX;
                ssa_range(s, sub->b, b, &xlo, &xhi, 0);
                if (alo >= xhi || ssa_le_bound(s, b, kept, sub->b, v->a)) fits = true;
              }
            }
          }
        }
        if (fits) {
          v->op = v->op == SO_ADDO ? SO_ADD : v->op == SO_MULO ? SO_MUL : SO_SUB;
          v->effect = false; ssa_set_aux2(s, v, 0);
          ++s->range_stamp;
          changed = true;
        }
      }
      ++kept;
    }
    /* A check with pending cleanup is an ordinary conditional branch,
       rather than SO_CHECK. Prove its exact unsigned relation too. Replace
       only this use: CSE may share its comparison with an earlier branch. */
    if (block->kind == SB_IF && block->control >= 0) {
      SsaValue *cmp = &s->values[block->control];
      bool address_holds;
      /* A comparison a dominating branch or an earlier check already
         decided, as the inlined `if text.len > room { ... }` of a writer's
         put followed by the copy's own `destination.len < source.len`
         test of the same values. */
      int known = cmp->op == SO_CMP ? ssa_decided(s, b, cmp->a, cmp->b, (Cond)cmp->cond) : -1;
      if (known < 0 && cmp->op != SO_CONST) {
        /* A direct boolean branch already decided by a dominating SB_IF on the
           exact same SSA value (e.g. a hoisted `if p.tree.failed` guard). */
        uint32_t cur = b;
        for (unsigned depth = 0; depth < 32 && cur < s->block_count; ++depth) {
          uint32_t dom = s->blocks[cur].idom;
          if (dom >= s->block_count || dom == cur) break;
          SsaBlock *db = &s->blocks[dom];
          if (db->kind == SB_IF && db->control == block->control && db->succ[0] != db->succ[1] &&
              s->blocks[cur].preds.count == 1) {
            if (db->succ[0] == cur) { known = 1; break; }
            if (db->succ[1] == cur) { known = 0; break; }
          }
          cur = dom;
        }
      }
      if (known >= 0) {
        int32_t constant = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, known, 0);
        if (!s->failed) {
          ssa_block_append(s, b, (uint32_t)constant);
          block->control = constant;
          changed = true;
        }
      } else if (ssa_address_comparison(s, cmp, &address_holds)) {
        int32_t constant = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, address_holds, 0);
        if (!s->failed) {
          ssa_block_append(s, b, (uint32_t)constant);
          block->control = constant;
          changed = true;
        }
      } else if (cmp->op == SO_CMP &&
          (cmp->cond == CC_B || cmp->cond == CC_AE || cmp->cond == CC_A || cmp->cond == CC_BE)) {
        bool reversed = cmp->cond == CC_A || cmp->cond == CC_BE;
        if (cmp->cond == CC_AE && ssa_increment_fits(s, b, block->val_count, cmp->a, cmp->b)) {
          int32_t constant = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, 1, 0);
          if (!s->failed) ssa_block_append(s, b, (uint32_t)constant);
          block->control = constant;
          changed = true;
        } else if (ssa_unsigned_bound_fact(s, b, reversed ? cmp->b : cmp->a, reversed ? cmp->a : cmp->b)) {
          bool holds = cmp->cond == CC_B || cmp->cond == CC_A;
          int32_t constant = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, holds, 0);
          if (!s->failed) ssa_block_append(s, b, (uint32_t)constant);
          block->control = constant;
          changed = true; /* The next folding round repairs the CFG. */
        }
      }
    }
    if (changed) ++s->range_stamp;
  }
  if (pool) pool->range_stamp = s->range_stamp;
  s->range_memo = NULL;
  s->fact_start = s->fact_blocks = s->dom_enter = s->dom_leave = NULL; s->fact_value_count = 0;
  return changed;
}
/* (high:0) / d for d > high, by shift and subtract; *remainder gets the rest. */
uint64_t ssa_divide_wide(uint64_t high, uint64_t d, uint64_t *remainder) {
  uint64_t quotient = 0, r = high;
  for (int bit = 63; bit >= 0; --bit) {
    bool carry = r >> 63;
    r <<= 1;
    quotient <<= 1;
    if (carry || r >= d) { r -= d; quotient |= 1; }
  }
  *remainder = r;
  return quotient;
}
static int32_t ssa_insert(Ssa *s, uint32_t b, int32_t before, SsaOp op, int32_t a, int32_t c, int64_t aux, int64_t aux2) {
  int32_t v = ssa_value(s, b, op, SC_INT, a, c, -1, aux, aux2);
  if (s->failed) return 0;
  ssa_block_insert_before(s, b, before, (uint32_t)v);
  return v;
}
static int32_t ssa_index_root_offset(Ssa *s, uint32_t b, int32_t id, uint64_t *offset) {
  *offset = 0;
  for (unsigned depth = 0; id >= 0 && depth < 8; ++depth) {
    SsaValue *v = &s->values[id];
    uint64_t c;
    if (v->op == SO_COPY && v->a >= 0) id = v->a;
    else if ((v->op == SO_ADD || (v->op == SO_ADDO && !ssa_aux2(s, v))) && v->a >= 0 && ssa_is_const(s, v->b, &c) && c <= UINT64_MAX - *offset) {
      if (v->op == SO_ADD) {
        uint64_t rlo = 0, rhi = UINT64_MAX;
        ssa_range(s, v->a, b, &rlo, &rhi, 0);
        if (rhi > UINT64_MAX - c) break;
      }
      *offset += c; id = v->a;
    } else if ((v->op == SO_ADD || (v->op == SO_ADDO && !ssa_aux2(s, v))) && v->b >= 0 && ssa_is_const(s, v->a, &c) && c <= UINT64_MAX - *offset) {
      if (v->op == SO_ADD) {
        uint64_t rlo = 0, rhi = UINT64_MAX;
        ssa_range(s, v->b, b, &rlo, &rhi, 0);
        if (rhi > UINT64_MAX - c) break;
      }
      *offset += c; id = v->b;
    } else break;
  }
  return id;
}
/* Coalesce consecutive pure-read index checks on the same (root, len, origin)
   in one basic block: e.g. v[i+1], v[i+2], v[i+3] after v[i] becomes one
   overflow-free check `max_off <u (len - root)` once `root <= len` is known. */
bool ssa_coalesce_checks(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->debug_mode || !ssa_pass_on("coalesce_checks")) return false;
  ssa_fact_index(s, order, n);
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    if (block->val_count < 2) continue;
    uint32_t k = 0;
    for (int32_t first_id = block->first_val; first_id >= 0 && !s->failed; first_id = s->val_links[first_id].next, ++k) {
      SsaValue *first = &s->values[first_id];
      if (first->dead || first->op != SO_CHECK || first->cond != CC_B || ssa_aux(s, first) != GUARD_INDEX) continue;
      if (first->a < 0 || first->b < 0) continue;
      uint64_t off0 = 0;
      int32_t root = ssa_index_root_offset(s, b, first->a, &off0);
      int32_t len = first->b;
      uint32_t origin = ssa_check_origin(s, (uint32_t)first_id);
      if (root < 0) continue;
      uint64_t const_root = 0;
      bool root_const = ssa_is_const(s, root, &const_root);
      if (root_const && const_root > UINT64_MAX - off0) continue;
      uint64_t max_off = off0;
      int32_t run_end = first_id;
      uint32_t matched = 1;
      for (int32_t qid = s->val_links[first_id].next; qid >= 0; qid = s->val_links[qid].next) {
        SsaValue *u = &s->values[qid];
        if (u->dead) continue;
        if (u->op != SO_CHECK && u->op != SO_LOAD &&
            (u->effect || u->op == SO_STORE || u->op == SO_CALL || u->op == SO_COPYMEM ||
             u->op == SO_ZEROMEM || u->op == SO_FILLMEM || u->op == SO_COPYN || u->op == SO_AXPY ||
             u->op == SO_SVECTOR || u->op == SO_VECTOR || u->op == SO_SIMD || u->op == SO_SIMD_CMP ||
             u->op == SO_VLOAD_VEC || u->op == SO_VSTORE_VEC || u->op == SO_VLOOP ||
             u->op == SO_VLOAD || u->op == SO_VSTORE || u->op == SO_ATOMIC_ADD32 ||
             u->op == SO_PANIC || u->op == SO_TRAP || u->op == SO_ASM || u->op == SO_ASM_OUT ||
             u->op == SO_ADDO || u->op == SO_SUBO || u->op == SO_MULO ||
             u->op == SO_CHECK_SHL || u->op == SO_DIV || u->op == SO_REM)) break;
        if (u->op == SO_CHECK) {
          if (u->cond != CC_B || ssa_aux(s, u) != GUARD_INDEX || u->b != len || ssa_check_origin(s, (uint32_t)qid) != origin || u->a < 0) break;
          uint64_t offq = 0;
          int32_t rq = ssa_index_root_offset(s, b, u->a, &offq);
          if (rq != root) break;
          if (root_const && const_root > UINT64_MAX - offq) break;
          if (offq > max_off) max_off = offq;
          run_end = qid;
          ++matched;
        }
      }
      if (matched < 2) continue;
      if (root_const) {
        uint64_t total = const_root + max_off;
        int32_t k_val = ssa_insert(s, b, first_id, SO_CONST, -1, -1, (int64_t)total, 0);
        if (s->failed) break;
        ++k;
        first = &s->values[first_id];
        first->a = k_val;
      } else {
        /* Need root <= len proven before `first` so (len - root) cannot underflow. */
        bool le_proven = ssa_established(s, b, k, root, len, CC_B) || ssa_established(s, b, k, root, len, CC_BE) ||
                         ssa_below_via_phi_le(s, b, root, len);
        if (!le_proven) {
          uint64_t step_off = 0;
          int32_t prev = ssa_index_root_offset(s, b, root, &step_off);
          if (step_off == 1 && prev >= 0 &&
              (ssa_established(s, b, k, prev, len, CC_B) || ssa_below_via_phi_le(s, b, prev, len))) le_proven = true;
        }
        if (!le_proven) {
          /* If root + max_off cannot wrap unsigned, (root + max_off) <u len
             alone implies (root + off) <u len for every 0 <= off <= max_off. */
          uint64_t rlo = 0, rhi = UINT64_MAX;
          ssa_range(s, root, b, &rlo, &rhi, 0);
          bool nowrap = rhi <= UINT64_MAX - max_off ||
                        ssa_aligned_stride_below(s, b, k, root, max_off, -1);
          if (!nowrap) continue;
          if (max_off > 0) {
            int32_t max_c = ssa_insert(s, b, first_id, SO_CONST, -1, -1, (int64_t)max_off, 0);
            int32_t top = ssa_insert(s, b, first_id, SO_ADD, root, max_c, 0, 0);
            if (s->failed) break;
            k += 2;
            first = &s->values[first_id];
            first->a = top;
          } else {
            first = &s->values[first_id];
            first->a = root;
          }
        } else {
          int32_t rem = ssa_insert(s, b, first_id, SO_SUB, len, root, 0, 0);
          int32_t max_c = ssa_insert(s, b, first_id, SO_CONST, -1, -1, (int64_t)max_off, 0);
          if (s->failed) break;
          k += 2;
          first = &s->values[first_id];
          first->a = max_c;
          first->b = rem;
        }
      }
      /* Remove all subsequent checks in this pure-read run from block
         (ssa_dce keeps SO_CHECK alive by effect=true, so unlinking is required). */
      for (int32_t qid = s->val_links[first_id].next, nxt; qid >= 0; qid = nxt) {
        nxt = s->val_links[qid].next;
        bool last = qid == run_end;
        if (!s->values[qid].dead && s->values[qid].op == SO_CHECK) {
          s->values[qid].dead = true;
          ssa_block_unlink(s, b, (uint32_t)qid);
        }
        if (last) break;
      }
      changed = true;
    }
  }
  s->fact_start = s->fact_blocks = s->dom_enter = s->dom_leave = NULL; s->fact_value_count = 0;
  return changed;
}
/* Reuse a dominating runtime quotient for remainder. The direct-mapped cache
   is initialized only for functions with runtime division; collisions merely
   miss an optimization. Checks retain their original positions. If remainder
   comes first, introduce the quotient at that exact operation, never above its
   checks. Computing x - q*d uses unchecked SSA arithmetic (no new panics). */
static void ssa_division_pair(Ssa *s, uint32_t b, uint32_t id,
                              uint32_t recent[64], bool *initialized, unsigned *budget) {
  if (!*budget) return;
  SsaValue *v = &s->values[id];
  if (!*initialized) { memset(recent, 0xff, 64 * sizeof(*recent)); *initialized = true; }
  int32_t x = v->a, d = v->b;
  int64_t sign = ssa_aux2(s, v);
  uint32_t slot = ((uint32_t)x * 31u + (uint32_t)d * 17u + (uint32_t)sign) & 63u;
  uint32_t previous = recent[slot];
  if (previous == UINT32_MAX || s->values[previous].a != x || s->values[previous].b != d ||
      ssa_aux2(s, &s->values[previous]) != sign) {
    recent[slot] = id;
    return;
  }
  SsaValue *first = &s->values[previous];
  uint32_t ancestor = b;
  for (unsigned steps = 0; steps < 64 && s->blocks[ancestor].depth > s->blocks[first->block].depth; ++steps)
    ancestor = s->blocks[ancestor].idom;
  if (ancestor != first->block) { recent[slot] = id; return; }
  if (first->op == v->op) return;
  bool remainder_first = first->op == SO_REM;
  if (remainder_first && first->block != b) {
    // Do not add arithmetic to a remainder whose later quotient is conditional.
    uint32_t next = first->block;
    for (unsigned steps = 0; steps < 64 && next != b; ++steps) {
      if (s->blocks[next].kind != SB_PLAIN || s->blocks[next].succ[0] == UINT32_MAX) break;
      next = s->blocks[next].succ[0];
    }
    if (next != b) { recent[slot] = id; return; }
  }
  uint32_t rem = v->op == SO_REM ? id : previous;
  int32_t quotient = v->op == SO_DIV ? (int32_t)id : (int32_t)previous;
  uint32_t at = s->values[rem].block;
  if (rem != id) {
    int32_t cur = at == b ? s->val_links[id].prev : s->blocks[at].last_val;
    bool found = false;
    for (unsigned steps = 0; steps < 64 && cur >= 0; ++steps, cur = s->val_links[cur].prev) {
      if ((uint32_t)cur == rem) { found = true; break; }
    }
    if (!found) { recent[slot] = id; return; }
  }
  if (remainder_first) {
    quotient = ssa_insert(s, at, (int32_t)rem, SO_DIV, x, d, 0, sign);
  }
  int32_t product = ssa_insert(s, at, (int32_t)rem, SO_MUL, quotient, d, 0, 0);
  int32_t remainder = ssa_insert(s, at, (int32_t)rem, SO_SUB, x, product, 0, 0);
  if (s->failed) return;
  ssa_replace(s, rem, remainder);
  if (remainder_first) ssa_replace(s, id, quotient);
  recent[slot] = (uint32_t)quotient;
  --*budget;
}
/* Division by a constant becomes shifts or a multiply by its reciprocal
   (Granlund and Montgomery, as libdivide computes it). The checks before it
   already ran; the result is bit-identical to the hardware division. */
/* For every x < 2^32, x / d == (x * m) >> (32 + shift) with m < 2^32, so
   the product fits in 64 bits. m = ceil(2^(32 + shift) / d); its error
   e = m * d - 2^(32 + shift) keeps the quotient exact while e * (2^32 - 1)
   < 2^(32 + shift). The smallest such shift is used. */
static bool ssa_magic32(uint64_t d, uint64_t *m, unsigned *shift) {
  if (d < 2 || d >= (UINT64_C(1) << 32)) return false;
  /* 2^63 at most: every step fits in 64 bits (error < d < 2^32). */
  for (unsigned sh = 0; sh < 32; ++sh) {
    uint64_t power = UINT64_C(1) << (32 + sh);
    uint64_t magic = (power + d - 1) / d;
    if (magic >= (UINT64_C(1) << 32)) return false;
    uint64_t error = magic * d - power;
    if (error * UINT64_C(0xFFFFFFFF) < power) { *m = magic; *shift = sh; return true; }
  }
  return false;
}
/* Whether x is below 2^32 where block runs: by its range, or because it
   only shrinks a value that is (a copy, an unsigned division by a constant,
   a right shift, a mask). A loop phi is, by induction, when each arm is
   while the phi itself is assumed to be (`rest = rest / 10`). */
static bool ssa_fits32_walk(Ssa *s, int32_t x, uint32_t block, int32_t assumed, unsigned depth) {
  if (x < 0 || depth > 8) return false;
  if (x == assumed) return true;
  for (unsigned i = 0; i < s->narrow_quotient_count; ++i) if (s->narrow_quotients[i] == x) return true;
  uint64_t lo, hi;
  ssa_range(s, x, block, &lo, &hi, 0);
  if (hi <= 0xFFFFFFFFu) return true;
  SsaValue *v = &s->values[x];
  uint64_t c;
  switch (v->op) {
  case SO_COPY: return ssa_fits32_walk(s, v->a, block, assumed, depth + 1);
  case SO_DIV: return !ssa_aux2(s, v) && ssa_is_const(s, v->b, &c) && c >= 1 && ssa_fits32_walk(s, v->a, block, assumed, depth + 1);
  case SO_SHR: return (ssa_is_const(s, v->b, &c) && c >= 32 && c < 64) || ssa_fits32_walk(s, v->a, block, assumed, depth + 1);
  case SO_AND: return ssa_fits32_walk(s, v->a, block, assumed, depth + 1) || ssa_fits32_walk(s, v->b, block, assumed, depth + 1);
  case SO_EXT: return !ssa_aux2(s, v) && ssa_aux(s, v) <= 32;
  case SO_LOAD: return !(ssa_aux2(s, v) >> 8 & 1) && !(ssa_aux2(s, v) >> 9 & 1) && (ssa_aux2(s, v) & 0xff) <= 32;
  case SO_RESULT: return !s->ctx->rv32 && !s->ctx->t32 && ssa_aux2(s, v) && !(ssa_aux2(s, v) >> 8 & 1) && (ssa_aux2(s, v) & 0xff) <= 32;
  case SO_PHI:
    if (assumed >= 0 || !ssa_val_count(s, v)) return false;
    for (uint32_t p = 0; p < ssa_val_count(s, v); ++p)
      if (!ssa_fits32_walk(s, ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, v) + p]), block, x, depth + 1)) return false;
    return true;
  default: return false;
  }
}
/* For every x below 2^bits, x / d == mulhi(x, m) >> shift with m < 2^64:
   m = ceil(2^(64 + shift) / d) and its error e = m * d - 2^(64 + shift)
   keep the quotient exact while e * (2^bits - 1) < 2^(64 + shift). The
   smallest such shift is used; none exists when m would need 65 bits. */
static bool ssa_magic64(uint64_t d, unsigned bits, uint64_t *m, unsigned *shift) {
  if (d < 2 || !(d & (d - 1)) || bits < 1 || bits > 64) return false;
  unsigned log = 63 - (unsigned)__builtin_clzll(d);
  for (unsigned sh = 0; sh <= log; ++sh) {
    uint64_t r, q = ssa_divide_wide(UINT64_C(1) << sh, d, &r);
    uint64_t error = d - r; /* d is not a power of two, so r != 0 */
    if (q == UINT64_MAX) return false;
    /* error * (2^bits - 1) < 2^(64 + sh): the high word of the 128-bit
       product, by 32-bit halves, is below 2^sh. */
    uint64_t limit = bits == 64 ? UINT64_MAX : (UINT64_C(1) << bits) - 1;
    uint64_t a0 = error & 0xFFFFFFFFu, a1 = error >> 32, b0 = limit & 0xFFFFFFFFu, b1 = limit >> 32;
    uint64_t middle = (a0 * b0 >> 32) + (a1 * b0 & 0xFFFFFFFFu) + (a0 * b1 & 0xFFFFFFFFu);
    uint64_t hi = a1 * b1 + (a1 * b0 >> 32) + (a0 * b1 >> 32) + (middle >> 32);
    if (hi < (UINT64_C(1) << sh)) { *m = q + 1; *shift = sh; return true; }
  }
  return false;
}
/* x / d, unsigned, as mulhi(x >> z, m) >> shift, the form compilers use:
   the magic number fits 64 bits for the dividend's known width or, for an
   even divisor, after its trailing zero bits leave the dividend
   (x / 100 == (x >> 2) / 25). Divisors that need neither keep the
   add-and-halve sequence. */
static bool ssa_magic_unsigned(Ssa *s, uint32_t b, int32_t before, int32_t x, uint64_t d, int32_t *q) {
  uint64_t lo = 0, hi = UINT64_MAX;
  ssa_range(s, x, b, &lo, &hi, 0);
  unsigned bits = hi ? 64 - (unsigned)__builtin_clzll(hi) : 1;
  unsigned zeros = (unsigned)__builtin_ctzll(d);
  uint64_t m = 0;
  unsigned shift = 0;
  int32_t dividend = x;
  if (!ssa_magic64(d, bits, &m, &shift)) {
    if (!zeros || bits <= zeros || !ssa_magic64(d >> zeros, bits - zeros, &m, &shift)) return false;
    dividend = ssa_insert(s, b, before, SO_SHR, x, ssa_insert(s, b, before, SO_CONST, -1, -1, zeros, 0), 0, 0);
  }
  int32_t t = ssa_insert(s, b, before, SO_MULH, dividend, ssa_insert(s, b, before, SO_CONST, -1, -1, (int64_t)m, 0), 0, 0);
  *q = shift ? ssa_insert(s, b, before, SO_SHR, t, ssa_insert(s, b, before, SO_CONST, -1, -1, shift, 0), 0, 0) : t;
  return true;
}
static bool ssa_fits32_known(Ssa *s, int32_t x, uint32_t block, const int32_t *known, unsigned count) {
  for (unsigned i = 0; i < count; ++i) if (known[i] == x) return true;
  return ssa_fits32_walk(s, x, block, -1, 0);
}
void ssa_divisions(Ssa *s, const uint32_t *order, uint32_t n) {
  /* Pair targets use the ISA's division helpers; reciprocal reduction would
     introduce SO_MULH, which their slot emitter does not implement. */
  if (s->ctx->rv32 || s->ctx->t32) return;
  s->narrow_quotient_count = 0;
  uint32_t recent[64]; bool initialized = false; unsigned pair_budget = 32;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    for (int32_t id = s->blocks[b].first_val; id >= 0 && !s->failed; id = s->val_links[id].next) {
      SsaValue *v = &s->values[id];
      uint64_t d;
      if (v->op != SO_DIV && v->op != SO_REM) continue;
      if (!ssa_is_const(s, v->b, &d)) {
        ssa_division_pair(s, b, (uint32_t)id, recent, &initialized, &pair_budget);
        if (s->failed) return;
        continue;
      }
      if (d == 0) continue;
      bool sign = ssa_aux2(s, v) != 0, rem = v->op == SO_REM;
      int32_t x = v->a, q;
      uint64_t magic;
      unsigned magic_shift;
      bool fits = !sign && ssa_fits32_known(s, x, b, s->narrow_quotients, s->narrow_quotient_count);
      if (sign && (int64_t)d <= 1) continue; /* negative divisors keep IDIV */
      if (!sign && d == 1) { ssa_replace(s, (uint32_t)id, rem ? ssa_insert(s, b, id, SO_CONST, -1, -1, 0, 0) : x); continue; }
      unsigned log = 63 - (unsigned)__builtin_clzll(d);
      if (!(d & (d - 1))) {
        if (!sign) {
          q = rem ? ssa_insert(s, b, id, SO_AND, x, ssa_insert(s, b, id, SO_CONST, -1, -1, (int64_t)(d - 1), 0), 0, 0)
                  : ssa_insert(s, b, id, SO_SHR, x, ssa_insert(s, b, id, SO_CONST, -1, -1, log, 0), 0, 0);
          ssa_replace(s, (uint32_t)id, q);
          continue;
        }
        /* Signed: bias negative values by d - 1 so the shift truncates toward zero. */
        int32_t sh63 = ssa_insert(s, b, id, SO_SAR, x, ssa_insert(s, b, id, SO_CONST, -1, -1, 63, 0), 0, 0);
        int32_t bias = ssa_insert(s, b, id, SO_SHR, sh63, ssa_insert(s, b, id, SO_CONST, -1, -1, 64 - log, 0), 0, 0);
        int32_t biased = ssa_insert(s, b, id, SO_ADD, x, bias, 0, 0);
        q = ssa_insert(s, b, id, SO_SAR, biased, ssa_insert(s, b, id, SO_CONST, -1, -1, log, 0), 0, 0);
      } else if (fits && d < (UINT64_C(1) << 32) && ssa_magic32(d, &magic, &magic_shift)) {
        /* A dividend below 2^32 (a u32 value, as a digit loop's) takes a
           32-bit magic number: x * m fits in 64 bits, so one IMUL and a
           shift replace MUL's 128-bit product and its fixed registers. */
        int32_t product = ssa_insert(s, b, id, SO_MUL, x, ssa_insert(s, b, id, SO_CONST, -1, -1, (int64_t)magic, 0), 0, 0);
        q = ssa_insert(s, b, id, SO_SHR, product, ssa_insert(s, b, id, SO_CONST, -1, -1, 32 + magic_shift, 0), 0, 0);
      } else if (!sign && ssa_magic_unsigned(s, b, id, x, d, &q)) {
        /* mulhi and a shift, after a shift for an even divisor */
      } else if (!sign) {
        uint64_t r, m = ssa_divide_wide(UINT64_C(1) << log, d, &r), e = d - r;
        bool add = e >= (UINT64_C(1) << log);
        if (add) { uint64_t twice = r + r; m += m; if (twice >= d || twice < r) m += 1; }
        int32_t t = ssa_insert(s, b, id, SO_MULH, x, ssa_insert(s, b, id, SO_CONST, -1, -1, (int64_t)(m + 1), 0), 0, 0);
        if (add) {
          int32_t diff = ssa_insert(s, b, id, SO_SUB, x, t, 0, 0);
          int32_t half = ssa_insert(s, b, id, SO_SHR, diff, ssa_insert(s, b, id, SO_CONST, -1, -1, 1, 0), 0, 0);
          int32_t sum = ssa_insert(s, b, id, SO_ADD, half, t, 0, 0);
          q = ssa_insert(s, b, id, SO_SHR, sum, ssa_insert(s, b, id, SO_CONST, -1, -1, log, 0), 0, 0);
        } else q = log ? ssa_insert(s, b, id, SO_SHR, t, ssa_insert(s, b, id, SO_CONST, -1, -1, log, 0), 0, 0) : t;
      } else {
        uint64_t r, m = ssa_divide_wide(UINT64_C(1) << (log - 1), d, &r), e = d - r;
        bool add = e >= (UINT64_C(1) << log);
        unsigned shift = log - 1;
        if (add) { uint64_t twice = r + r; m += m; if (twice >= d || twice < r) m += 1; shift = log; }
        int32_t t = ssa_insert(s, b, id, SO_MULH, x, ssa_insert(s, b, id, SO_CONST, -1, -1, (int64_t)(m + 1), 0), 0, 1);
        if (add) t = ssa_insert(s, b, id, SO_ADD, t, x, 0, 0);
        int32_t shifted = shift ? ssa_insert(s, b, id, SO_SAR, t, ssa_insert(s, b, id, SO_CONST, -1, -1, shift, 0), 0, 0) : t;
        int32_t negative = ssa_insert(s, b, id, SO_SHR, shifted, ssa_insert(s, b, id, SO_CONST, -1, -1, 63, 0), 0, 0);
        q = ssa_insert(s, b, id, SO_ADD, shifted, negative, 0, 0);
      }
      if (rem) {
        int32_t product = ssa_insert(s, b, id, SO_MUL, q, ssa_insert(s, b, id, SO_CONST, -1, -1, (int64_t)d, 0), 0, 0);
        q = ssa_insert(s, b, id, SO_SUB, x, product, 0, 0);
      }
      /* A quotient or remainder of a dividend below 2^32 is below it too,
         however it was computed: later divisions of it (a phi of it) can
         use the 32-bit form. */
      if (fits && s->narrow_quotient_count < 16) s->narrow_quotients[s->narrow_quotient_count++] = q;
      ssa_replace(s, (uint32_t)id, q);
    }
  }
}

/* Coalesce consecutive same-block GUARD_INDEX checks on (base + k_j) <u bound
   after loop hoisting and SIMD promotion have finished: when base <u bound is
   already established and no intervening side effects or other panicking ops
   lie between them, (bound - base) >u k_max is exact and overflow-free for
   all 64-bit unsigned values. */
bool ssa_coalesce_bounds_checks(Ssa *s, const uint32_t *order, uint32_t n) {
  bool changed = false;
  if (!s->dom_valid) ssa_dominators(s, order, n);
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    uint32_t pos = 0;
    for (int32_t cid = block->first_val; cid >= 0; ) {
      int32_t next_cid = s->val_links[cid].next;
      SsaValue *cv = &s->values[cid];
      if (!cv->dead && cv->op == SO_CHECK && cv->cond == CC_B && ssa_aux(s, cv) == GUARD_INDEX &&
          cv->a >= 0 && cv->b >= 0) {
        SsaValue *av = &s->values[cv->a];
        uint64_t k1 = 0;
        int32_t base = -1;
        if (av->op == SO_ADD && av->cls == SC_INT && !av->w32) {
          if (ssa_is_const(s, av->b, &k1)) base = av->a;
          else if (ssa_is_const(s, av->a, &k1)) base = av->b;
        }
        int32_t bound = cv->b;
        uint32_t origin = ssa_check_origin(s, (uint32_t)cid);
        if (base >= 0 && k1 > 0 && k1 <= 64 &&
            (ssa_established(s, b, pos, base, bound, CC_B) ||
             ssa_unsigned_bound_fact(s, b, base, bound) ||
             ssa_below_via_le_value(s, b, pos, base, bound))) {
          int32_t extras[16];
          uint32_t extra_n = 0;
          uint64_t kmax = k1;
          for (int32_t scan = next_cid; scan >= 0 && extra_n < 16; scan = s->val_links[scan].next) {
            SsaValue *sv = &s->values[scan];
            if (sv->dead) continue;
            if (sv->op == SO_CHECK && sv->cond == CC_B && ssa_aux(s, sv) == GUARD_INDEX &&
                sv->b == bound && sv->a >= 0 && ssa_check_origin(s, (uint32_t)scan) == origin) {
              SsaValue *sav = &s->values[sv->a];
              uint64_t kj = 0;
              int32_t sbase = -1;
              if (sav->op == SO_ADD && sav->cls == SC_INT && !sav->w32) {
                if (ssa_is_const(s, sav->b, &kj)) sbase = sav->a;
                else if (ssa_is_const(s, sav->a, &kj)) sbase = sav->b;
              }
              if (sbase == base && kj > 0 && kj <= 64) {
                if (kj > kmax) kmax = kj;
                extras[extra_n++] = scan;
                continue;
              }
              break;
            }
            if (sv->effect && sv->op != SO_LOAD) break;
          }
          if (extra_n > 0) {
            int32_t rem = ssa_value(s, b, SO_SUB, SC_INT, bound, base, -1, 0, 0);
            int32_t kconst = ssa_value(s, b, SO_CONST, SC_INT, -1, -1, -1, (int64_t)kmax, 0);
            if (!s->failed) {
              ssa_block_insert_before(s, b, (uint32_t)cid, (uint32_t)rem);
              ssa_block_insert_before(s, b, (uint32_t)cid, (uint32_t)kconst);
              cv = &s->values[cid];
              cv->a = rem;
              cv->b = kconst;
              cv->cond = CC_A;
              for (uint32_t e = 0; e < extra_n; ++e) {
                s->values[extras[e]].dead = true;
                ssa_block_unlink(s, b, (uint32_t)extras[e]);
              }
              next_cid = s->val_links[cid].next;
              pos += 2;
              changed = true;
            }
          }
        }
      }
      cid = next_cid;
      ++pos;
    }
  }
  return changed;
}
