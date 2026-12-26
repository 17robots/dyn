#include "ssa_internal.h"

/* Multi-block Scalar Replacement of Aggregates (SROA) for non-escaping local
   frame regions. Decomposes small structs/tuples/arrays accessed only at
   disjoint constant field offsets into SSA scalar values + SO_PHI nodes,
   eliminating stack load/store traffic across loops and branches. */

enum {
  SROA_MAX_REGION_BYTES = 64,
  SROA_MAX_REGION_FIELDS = 16,
  SROA_MAX_FIELDS = 64,
};

typedef struct {
  uint32_t region;
  uint32_t at;
  uint8_t bytes;
  uint8_t cls;
  bool has_load;
  bool has_write;
  bool multi_block;
  uint32_t first_write_block;
} SroaField;

typedef struct {
  uint8_t field_count;
  bool invalid;
  bool multi_block;
  uint32_t fields[SROA_MAX_REGION_FIELDS];
} SroaRegionInfo;

static int sroa_find_field(const SroaRegionInfo *ri, const SroaField *fields, uint32_t at, uint8_t bytes, uint8_t cls,
                           bool *overlap_conflict) {
  *overlap_conflict = false;
  for (uint8_t k = 0; k < ri->field_count; ++k) {
    uint32_t idx = ri->fields[k];
    const SroaField *f = &fields[idx];
    if (f->at == at && f->bytes == bytes && f->cls == cls) return (int)idx;
    if (at < f->at + f->bytes && f->at < at + bytes) {
      *overlap_conflict = true;
      return -1;
    }
  }
  return -1;
}

bool ssa_sroa(Ssa *s, const uint32_t *order, uint32_t n) {
  if (s->ctx->debug_mode || !s->region_count || n < 2 || s->block_count > 4096 || s->ctx->rv32 || s->ctx->t32)
    return false;

  SsaMark mark = ssa_mark(s);
  uint32_t rcount = s->region_count;
  uint32_t bc = s->block_count;
  uint8_t *state = ssa_temp(s, rcount);
  SroaRegionInfo *rinfo = ssa_temp_zero(s, (size_t)rcount * sizeof(SroaRegionInfo));
  if (!state || !rinfo) {
    ssa_rewind(s, mark);
    return false;
  }

  ssa_classify_regions(s, order, n, state);
  if (s->failed) { ssa_rewind(s, mark); return false; }

  int32_t ret_r = s->return_slot != UINT32_MAX ? ssa_region(s, (int32_t)s->return_slot) : -1;
  int32_t can_r = s->has_canary ? ssa_region(s, (int32_t)s->canary_offset) : -1;
  uint32_t cand_regions = 0;
  for (uint32_t r = 0; r < rcount; ++r) {
    if ((state[r] & (SSA_REGION_ESCAPED | SSA_REGION_SIMD)) || !(state[r] & SSA_REGION_READ) ||
        s->regions[r].size == 0 || s->regions[r].size > SROA_MAX_REGION_BYTES ||
        (int32_t)r == ret_r || (int32_t)r == can_r) {
      rinfo[r].invalid = true;
    } else {
      ++cand_regions;
    }
  }
  if (!cand_regions) { ssa_rewind(s, mark); return false; }

  /* Step 1: Discover scalar fields per candidate region and reject overlapping,
     type-punned, or SO_COPYMEM-touched regions. */
  SroaField all_fields[SROA_MAX_FIELDS * 4];
  uint32_t all_field_count = 0;

  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    SSA_FOR_VAL(s, block, id) {
      const SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if (v->op == SO_COPYMEM) {
        uint64_t sz = ssa_access_size(s, v);
        uint32_t at = 0; bool inside = false;
        int32_t rd = ssa_region_access(s, v->a, 0, sz, &at, &inside);
        if (rd >= 0) rinfo[rd].invalid = true;
        int32_t rs = ssa_region_access(s, v->b, 0, sz, &at, &inside);
        if (rs >= 0) rinfo[rs].invalid = true;
        continue;
      }
      if (v->op != SO_LOAD && v->op != SO_STORE) continue;
      uint64_t sz = ssa_access_size(s, v);
      uint32_t at = 0; bool inside = false;
      int32_t r = ssa_region_access(s, v->a, ssa_aux(s, v), sz, &at, &inside);
      if (r < 0 || rinfo[r].invalid) continue;
      if (v->b >= 0 || !inside) { rinfo[r].invalid = true; continue; }
      int64_t mem = ssa_aux2(s, v);
      unsigned bits = (unsigned)(mem & 0xff);
      bool flt = (mem >> 9 & 1) != 0;
      if (bits != 8 && bits != 16 && bits != 32 && bits != 64) { rinfo[r].invalid = true; continue; }
      if (flt && bits != 32 && bits != 64) { rinfo[r].invalid = true; continue; }
      uint8_t cls = flt ? (bits == 32 ? SC_F32 : SC_F64) : SC_INT;
      if (v->op == SO_STORE) {
        int32_t src = ssa_resolve(s, v->c);
        if (src < 0 || s->values[src].cls != cls) { rinfo[r].invalid = true; continue; }
      } else if (v->cls != cls) {
        rinfo[r].invalid = true;
        continue;
      }
      bool conflict = false;
      int fi = sroa_find_field(&rinfo[r], all_fields, at, (uint8_t)(bits / 8), cls, &conflict);
      if (conflict) { rinfo[r].invalid = true; continue; }
      if (fi < 0) {
        if (rinfo[r].field_count >= SROA_MAX_REGION_FIELDS || all_field_count >= SROA_MAX_FIELDS * 4) {
          rinfo[r].invalid = true;
          continue;
        }
        fi = (int)all_field_count++;
        all_fields[fi] = (SroaField){
            .region = (uint32_t)r, .at = at, .bytes = (uint8_t)(bits / 8), .cls = cls,
            .first_write_block = UINT32_MAX,
        };
        rinfo[r].fields[rinfo[r].field_count++] = (uint32_t)fi;
      }
      if (v->op == SO_LOAD) {
        all_fields[fi].has_load = true;
      } else {
        all_fields[fi].has_write = true;
        if (all_fields[fi].first_write_block == UINT32_MAX) all_fields[fi].first_write_block = b;
        else if (all_fields[fi].first_write_block != b) {
          all_fields[fi].multi_block = true;
          rinfo[r].multi_block = true;
        }
      }
    }
  }

  /* Step 1b: Validate SO_ZEROMEM alignment against discovered fields and track
     multi-block writes from SO_ZEROMEM. */
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    SSA_FOR_VAL(s, block, id) {
      const SsaValue *v = &s->values[id];
      if (v->dead || v->op != SO_ZEROMEM) continue;
      uint64_t sz = ssa_access_size(s, v);
      uint32_t at = 0; bool inside = false;
      int32_t r = ssa_region_access(s, v->a, 0, sz, &at, &inside);
      if (r < 0 || rinfo[r].invalid) continue;
      if (!inside) { rinfo[r].invalid = true; continue; }
      uint32_t zend = at + (uint32_t)sz;
      for (uint8_t k = 0; k < rinfo[r].field_count; ++k) {
        SroaField *f = &all_fields[rinfo[r].fields[k]];
        uint32_t fend = f->at + f->bytes;
        if (fend <= at || f->at >= zend) continue;
        if (f->at < at || fend > zend) { rinfo[r].invalid = true; break; }
        f->has_write = true;
        if (f->first_write_block == UINT32_MAX) f->first_write_block = b;
        else if (f->first_write_block != b) {
          f->multi_block = true;
          rinfo[r].multi_block = true;
        }
      }
    }
  }

  /* Step 2: Select fields from eligible multi-block regions (up to 64 fields total). */
  int32_t *reg_slot_base = ssa_temp(s, (size_t)rcount * sizeof(int32_t));
  if (!reg_slot_base) { ssa_rewind(s, mark); return false; }
  for (uint32_t r = 0; r < rcount; ++r) reg_slot_base[r] = -1;

  SroaField fields[SROA_MAX_FIELDS];
  uint32_t P = 0;
  for (uint32_t r = 0; r < rcount; ++r) {
    if (rinfo[r].invalid || !rinfo[r].field_count || !rinfo[r].multi_block) continue;
    bool all_ok = true;
    for (uint8_t k = 0; k < rinfo[r].field_count; ++k) {
      const SroaField *f = &all_fields[rinfo[r].fields[k]];
      if (f->has_load && !f->has_write) { all_ok = false; break; }
    }
    if (!all_ok || P + rinfo[r].field_count > SROA_MAX_FIELDS) continue;
    reg_slot_base[r] = (int32_t)P;
    for (uint8_t k = 0; k < rinfo[r].field_count; ++k)
      fields[P++] = all_fields[rinfo[r].fields[k]];
  }
  if (!P) { ssa_rewind(s, mark); return false; }

  /* Helper to look up a field index in [0, P) for region r at offset at. */
  uint64_t *use_m = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *def_m = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *live_in = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *live_out = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *avail_in = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *avail_out = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  if (!use_m || !def_m || !live_in || !live_out || !avail_in || !avail_out) {
    ssa_rewind(s, mark);
    return false;
  }

  /* Step 3: Compute per-block use/def masks, liveness, and forward availability. */
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    uint64_t u = 0, d = 0;
    SSA_FOR_VAL(s, block, id) {
      const SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if (v->op == SO_LOAD || v->op == SO_STORE) {
        uint64_t sz = ssa_access_size(s, v);
        uint32_t at = 0; bool inside = false;
        int32_t r = ssa_region_access(s, v->a, ssa_aux(s, v), sz, &at, &inside);
        if (r < 0 || !inside || reg_slot_base[r] < 0) continue;
        uint32_t base = (uint32_t)reg_slot_base[r];
        for (uint8_t k = 0; k < rinfo[r].field_count; ++k) {
          if (fields[base + k].at == at) {
            uint64_t bit = UINT64_C(1) << (base + k);
            if (v->op == SO_LOAD) { if (!(d & bit)) u |= bit; }
            else { d |= bit; }
            break;
          }
        }
      } else if (v->op == SO_ZEROMEM) {
        uint64_t sz = ssa_access_size(s, v);
        uint32_t at = 0; bool inside = false;
        int32_t r = ssa_region_access(s, v->a, 0, sz, &at, &inside);
        if (r < 0 || !inside || reg_slot_base[r] < 0) continue;
        uint32_t base = (uint32_t)reg_slot_base[r];
        uint32_t zend = at + (uint32_t)sz;
        for (uint8_t k = 0; k < rinfo[r].field_count; ++k) {
          if (fields[base + k].at >= at && fields[base + k].at + fields[base + k].bytes <= zend)
            d |= UINT64_C(1) << (base + k);
        }
      }
    }
    use_m[b] = u;
    def_m[b] = d;
  }

  /* Forward availability: bit p is in avail_in[b] iff every reachable path
     from entry to b has defined field p. */
  uint64_t all_bits = P == 64 ? UINT64_MAX : ((UINT64_C(1) << P) - 1);
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    avail_in[b] = i == 0 ? 0 : all_bits;
    avail_out[b] = avail_in[b] | def_m[b];
  }
  bool achanged = true;
  while (achanged) {
    achanged = false;
    for (uint32_t i = 1; i < n; ++i) {
      uint32_t b = order[i];
      SsaBlock *block = &s->blocks[b];
      uint64_t ai = all_bits;
      bool any_pred = false;
      for (uint32_t pi = 0; pi < block->preds.count; ++pi) {
        uint32_t pred = block->preds.items[pi];
        if (pred < bc && s->blocks[pred].reachable) {
          ai &= avail_out[pred];
          any_pred = true;
        }
      }
      if (!any_pred) ai = 0;
      uint64_t ao = ai | def_m[b];
      if (ai != avail_in[b] || ao != avail_out[b]) {
        avail_in[b] = ai;
        avail_out[b] = ao;
        achanged = true;
      }
    }
  }

  /* Disqualify any region that has a load of a field not definitely initialized
     along all incoming paths (all-or-nothing per region). */
  uint64_t active_mask = all_bits;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    uint64_t uninit_use = use_m[b] & ~avail_in[b];
    if (!uninit_use) continue;
    for (uint32_t p = 0; p < P; ++p) {
      if (!(uninit_use >> p & 1)) continue;
      uint32_t r = fields[p].region;
      if (reg_slot_base[r] >= 0) {
        uint32_t base = (uint32_t)reg_slot_base[r];
        for (uint8_t k = 0; k < rinfo[r].field_count; ++k)
          active_mask &= ~(UINT64_C(1) << (base + k));
        reg_slot_base[r] = -1;
      }
    }
  }
  if (!active_mask) { ssa_rewind(s, mark); return false; }

  /* Backward liveness restricted to active fields. */
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t b = order[i];
    use_m[b] &= active_mask;
    def_m[b] &= active_mask;
  }
  bool lchanged = true;
  while (lchanged) {
    lchanged = false;
    for (uint32_t i = n; i-- > 0;) {
      uint32_t b = order[i];
      SsaBlock *block = &s->blocks[b];
      uint64_t lo = 0;
      uint32_t sc = ssa_successors(s, block);
      for (uint32_t si = 0; si < sc; ++si) {
        uint32_t succ = ssa_successor(s, block, si);
        if (succ < bc) lo |= live_in[succ];
      }
      uint64_t li = use_m[b] | (lo & ~def_m[b]);
      if (lo != live_out[b] || li != live_in[b]) {
        live_out[b] = lo;
        live_in[b] = li;
        lchanged = true;
      }
    }
  }

  /* Step 4: Create SO_PHI nodes at multi-pred blocks where field is live and available. */
  size_t table_sz = (size_t)bc * P;
  int32_t *phi_id = ssa_temp(s, table_sz * sizeof(int32_t));
  int32_t *out_val = ssa_temp(s, table_sz * sizeof(int32_t));
  if (!phi_id || !out_val) { ssa_rewind(s, mark); return false; }
  for (size_t i = 0; i < table_sz; ++i) { phi_id[i] = -1; out_val[i] = -1; }

  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    if (s->blocks[b].preds.count < 2) continue;
    uint64_t need_phi = live_in[b] & avail_in[b] & active_mask;
    for (uint32_t p = 0; p < P && !s->failed; ++p) {
      if (!(need_phi >> p & 1)) continue;
      phi_id[(size_t)b * P + p] = ssa_value(s, b, SO_PHI, fields[p].cls, -1, -1, -1, 0, 0);
    }
  }
  if (s->failed) { ssa_rewind(s, mark); return false; }

  /* Step 5: Rewrite each block in RPO. */
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    int32_t cur[SROA_MAX_FIELDS];
    uint32_t pc = s->blocks[b].preds.count;
    uint32_t sole_pred = pc == 1 ? s->blocks[b].preds.items[0] : UINT32_MAX;
    for (uint32_t p = 0; p < P; ++p) {
      int32_t ph = phi_id[(size_t)b * P + p];
      if (ph >= 0) cur[p] = ph;
      else if (sole_pred < bc && out_val[(size_t)sole_pred * P + p] >= 0)
        cur[p] = out_val[(size_t)sole_pred * P + p];
      else cur[p] = -1;
    }

    int32_t first_non_phi = s->blocks[b].first_val;
    while (first_non_phi >= 0 && s->values[first_non_phi].op == SO_PHI)
      first_non_phi = s->val_links[first_non_phi].next;
    for (uint32_t p = 0; p < P && !s->failed; ++p) {
      int32_t ph = phi_id[(size_t)b * P + p];
      if (ph >= 0) ssa_block_insert_before(s, b, first_non_phi, (uint32_t)ph);
    }

    for (int32_t vid = first_non_phi, next_vid; vid >= 0 && !s->failed; vid = next_vid) {
      next_vid = s->val_links[vid].next;
      uint32_t id = (uint32_t)vid;
      SsaValue vcopy = s->values[id];
      if (vcopy.dead) continue;

      if (vcopy.op == SO_ZEROMEM) {
        uint64_t sz = ssa_access_size(s, &vcopy);
        uint32_t at = 0; bool inside = false;
        int32_t r = ssa_region_access(s, vcopy.a, 0, sz, &at, &inside);
        if (r < 0 || !inside || reg_slot_base[r] < 0) continue;
        uint32_t base = (uint32_t)reg_slot_base[r];
        uint32_t zend = at + (uint32_t)sz;
        for (uint8_t k = 0; k < rinfo[r].field_count && !s->failed; ++k) {
          uint32_t p = base + k;
          if (fields[p].at >= at && fields[p].at + fields[p].bytes <= zend) {
            int32_t z = ssa_value(s, b, SO_CONST, fields[p].cls, -1, -1, -1, 0, 0);
            if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)z);
            cur[p] = z;
          }
        }
        s->values[id].dead = true;
        s->values[id].effect = false;
        ssa_block_unlink(s, b, id);
        changed = true;
      } else if (vcopy.op == SO_STORE) {
        uint64_t sz = ssa_access_size(s, &vcopy);
        uint32_t at = 0; bool inside = false;
        int32_t r = ssa_region_access(s, vcopy.a, ssa_aux(s, &vcopy), sz, &at, &inside);
        if (r < 0 || !inside || reg_slot_base[r] < 0) continue;
        uint32_t base = (uint32_t)reg_slot_base[r];
        for (uint8_t k = 0; k < rinfo[r].field_count; ++k) {
          if (fields[base + k].at == at) {
            cur[base + k] = ssa_resolve(s, vcopy.c);
            s->values[id].dead = true;
            s->values[id].effect = false;
            ssa_block_unlink(s, b, id);
            changed = true;
            break;
          }
        }
      } else if (vcopy.op == SO_LOAD) {
        uint64_t sz = ssa_access_size(s, &vcopy);
        uint32_t at = 0; bool inside = false;
        int32_t r = ssa_region_access(s, vcopy.a, ssa_aux(s, &vcopy), sz, &at, &inside);
        if (r < 0 || !inside || reg_slot_base[r] < 0) continue;
        uint32_t base = (uint32_t)reg_slot_base[r];
        for (uint8_t k = 0; k < rinfo[r].field_count; ++k) {
          uint32_t p = base + k;
          if (fields[p].at != at) continue;
          int32_t val = cur[p] >= 0 ? ssa_resolve(s, cur[p]) : -1;
          if (val < 0) break;
          int64_t mem = ssa_aux2(s, &vcopy);
          unsigned bits = (unsigned)(mem & 0xff);
          bool sign = (mem >> 8 & 1) != 0;
          bool flt = (mem >> 9 & 1) != 0;
          if (!flt && bits < 64) {
            SsaValue *lv = &s->values[id];
            lv->op = SO_EXT; lv->a = val; lv->b = lv->c = -1;
            ssa_set_aux(s, lv, bits); ssa_set_aux2(s, lv, sign ? 1 : 0);
            lv->effect = false; lv->cls = SC_INT;
          } else {
            ssa_replace(s, id, val);
            s->values[id].effect = false;
            s->values[id].dead = true;
            ssa_block_unlink(s, b, id);
          }
          changed = true;
          break;
        }
      }
    }

    for (uint32_t p = 0; p < P; ++p)
      out_val[(size_t)b * P + p] = cur[p] >= 0 ? ssa_resolve(s, cur[p]) : -1;
  }

  /* Step 6: Wire SO_PHI incoming arms and collapse trivial PHIs. */
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    SsaBlock *block = &s->blocks[b];
    if (block->preds.count < 2) continue;
    for (uint32_t p = 0; p < P && !s->failed; ++p) {
      int32_t ph = phi_id[(size_t)b * P + p];
      if (ph < 0) continue;
      uint32_t pc = block->preds.count;
      int32_t *arms = ssa_temp(s, (size_t)pc * sizeof(int32_t));
      if (!arms) { ssa_out_of_memory(s); break; }
      int32_t same = -1;
      bool trivial = true;
      for (uint32_t pi = 0; pi < pc; ++pi) {
        uint32_t pred = block->preds.items[pi];
        int32_t val = (pred < bc && s->blocks[pred].reachable) ? out_val[(size_t)pred * P + p] : -1;
        if (val >= 0) val = ssa_resolve(s, val);
        if (val < 0) val = ph;
        arms[pi] = val;
        if (val == ph) continue;
        if (same < 0) same = val;
        else if (same != val) trivial = false;
      }
      if (trivial && same >= 0) {
        ssa_replace(s, (uint32_t)ph, same);
        s->values[ph].dead = true;
        ssa_block_unlink(s, b, (uint32_t)ph);
      } else {
        uint32_t list = ssa_list(s, arms, pc);
        if (!s->failed) {
          ssa_set_val_list(s, &s->values[ph], list);
          ssa_set_val_count(s, &s->values[ph], pc);
        }
      }
    }
  }

  ssa_rewind(s, mark);
  return changed && !s->failed;
}
