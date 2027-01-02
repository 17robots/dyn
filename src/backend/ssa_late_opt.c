#include "ssa_internal.h"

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
  bool *fits = ssa_temp_zero(s, (s->value_count + 1) * sizeof(bool));
  uint32_t *dep = ssa_temp(s, (s->value_count + 1) * sizeof(uint32_t));
  if (!fits || !dep) return NULL;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id)
      fits[id] = s->values[id].cls == SC_INT;
  }
  uint32_t dep_n = 0;
  bool has_phi = false;
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      if (!fits[id]) continue;
      if (!ssa_fits32_value(s, fits, (uint32_t)id)) {
        fits[id] = false;
        continue;
      }
      const SsaValue *v = &s->values[id];
      if (v->w32) continue;
      switch (v->op) {
      case SO_PHI:
        has_phi = true;
        dep[dep_n++] = (uint32_t)id;
        break;
      case SO_AND: case SO_OR: case SO_XOR: case SO_SHR: case SO_COPY:
      case SO_SELECT: case SO_ADD: case SO_ADDO:
        dep[dep_n++] = (uint32_t)id;
        break;
      default:
        break;
      }
    }
  }
  /* Without a surviving SO_PHI, RPO order already saw every operand before its use. */
  if (!has_phi) return fits;
  for (bool changed = true; changed && dep_n;) {
    changed = false;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < dep_n; ++i) {
      uint32_t id = dep[i];
      if (!ssa_fits32_value(s, fits, id)) {
        fits[id] = false;
        changed = true;
      } else {
        dep[kept++] = id;
      }
    }
    dep_n = kept;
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
  bool range_ctx = s->dom_valid;
  if (range_ctx) ssa_range_ctx_begin(s, order, n);
  bool *fits = ssa_fits32_all(s, order, n);
  if (!fits) { if (range_ctx) ssa_range_ctx_end(s); return; }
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
  if (range_ctx) ssa_range_ctx_end(s);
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
      if (v->dead) continue;
      if (v->op == SO_VOP && v->cls == SC_V128 && !s->ctx->wasm &&
          (DynType)ssa_aux(s, v) == DYN_TYPE_U32X4 && ssa_aux2(s, v) == (int64_t)DYN_OP_BIT_OR &&
          v->a >= 0 && v->b >= 0) {
        SsaValue *va = &s->values[v->a], *vb = &s->values[v->b];
        if (va->op == SO_VOP && vb->op == SO_VOP && va->a >= 0 && va->a == vb->a &&
            (DynType)ssa_aux(s, va) == DYN_TYPE_U32X4 && (DynType)ssa_aux(s, vb) == DYN_TYPE_U32X4) {
          int64_t oa = ssa_aux2(s, va), ob = ssa_aux2(s, vb);
          int64_t shl16 = (64 + 19) | (16 << 8), shr16 = (64 + 20) | (16 << 8);
          if ((oa == shl16 && ob == shr16) || (oa == shr16 && ob == shl16)) {
            v->a = va->a;
            v->b = -1;
            ssa_set_aux2(s, v, 64 + 21); /* ROTL16_U32X4 */
            changed = true;
            continue;
          }
        }
      }
      if (v->op != SO_OR || v->cls != SC_INT || v->w32 || v->a < 0 || v->b < 0) continue;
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
static bool ssa_match_byte_cmp(Ssa *s, uint32_t b, bool allow_reused, int32_t *out_ld, int32_t *out_cmp,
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
      ssa_aux2(s, ld) != SSA_MEM(8, 0, 0))
    return false;
  if (ld->block != b || ssa_uses(s, (uint32_t)lid) != 1) {
    if (!allow_reused) return false;
  }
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
    uint32_t blks[64], fail_preds[64];
    int32_t lds[64], cmps[64];
    uint8_t bytes[64];
    uint32_t next_b = UINT32_MAX, raw_fail0 = UINT32_MAX;
    if (!ssa_match_byte_cmp(s, b0, false, &lds[0], &cmps[0], &bytes[0], &next_b, &raw_fail0)) continue;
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
    while (len < 64 && next_b < s->block_count && !done[next_b] && next_b != b0 && next_b != fail_b) {
      uint32_t bj = next_b;
      SsaBlock *blk = &s->blocks[bj];
      if (blk->preds.count != 1 || blk->preds.items[0] != blks[len - 1]) break;
      int32_t ldj = -1, cmpj = -1;
      uint8_t bytej = 0;
      uint32_t nxtj = UINT32_MAX, raw_flj = UINT32_MAX;
      if (!ssa_match_byte_cmp(s, bj, true, &ldj, &cmpj, &bytej, &nxtj, &raw_flj)) break;
      uint32_t fpj = UINT32_MAX;
      uint32_t flj = ssa_peel_empty_plain(s, bj, raw_flj, &fpj);
      if (flj != fail_b) break;
      /* Verify bj has no phis, no side effects/checks, and no non-const value escaping bj. */
      bool bj_ok = true;
      for (int32_t vid = blk->first_val; vid >= 0 && bj_ok; vid = s->val_links[vid].next) {
        SsaValue *v = &s->values[vid];
        if (v->dead) continue;
        if (v->op == SO_PHI) { bj_ok = false; break; }
        if (vid == ldj || vid == cmpj) continue;
        if (v->op == SO_CONST) continue; /* Hoistable to b0 if used later. */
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
    /* Plan minimal overlapping word compares covering [0 .. len - 1]:
       - len >= 8: ceil(len / 8) 8-byte compares (last overlapping at len - 8)
       - len == 6, 7: two overlapping 4-byte compares (avoids u16 movzx+cmp)
       - len == 5: 4 + 1, len == 4: 4, len == 3: 2 + 1, len == 2: 2. */
    unsigned ch_off[10], ch_w[10], n_ch = 0;
    if (len >= 8) {
      unsigned pos = 0;
      while (pos + 8 <= len) { ch_off[n_ch] = pos; ch_w[n_ch++] = 8; pos += 8; }
      if (pos < len) { ch_off[n_ch] = len - 8; ch_w[n_ch++] = 8; }
    } else if (len == 7 || len == 6) {
      ch_off[0] = 0; ch_w[0] = 4; ch_off[1] = len - 4; ch_w[1] = 4; n_ch = 2;
    } else if (len == 5) {
      ch_off[0] = 0; ch_w[0] = 4; ch_off[1] = 4; ch_w[1] = 1; n_ch = 2;
    } else if (len == 4) {
      ch_off[0] = 0; ch_w[0] = 4; n_ch = 1;
    } else if (len == 3) {
      ch_off[0] = 0; ch_w[0] = 2; ch_off[1] = 2; ch_w[1] = 1; n_ch = 2;
    } else {
      ch_off[0] = 0; ch_w[0] = 2; n_ch = 1;
    }
    for (unsigned c = 0; c < n_ch; ++c) {
      uint64_t imm = 0;
      for (unsigned bi = 0; bi < ch_w[c]; ++bi)
        imm |= (uint64_t)bytes[ch_off[c] + bi] << (bi * 8);
      int32_t ld_id = lds[c];
      SsaValue *ld = &s->values[ld_id];
      if (ld->block != blks[c] || ssa_uses(s, (uint32_t)ld_id) != 1) {
        ld_id = ssa_value(s, blks[c], SO_LOAD, SC_INT, addr0.base, addr0.index, -1,
                          addr0.offset + (int64_t)ch_off[c], SSA_MEM(ch_w[c] * 8, 0, 0));
        if (s->failed) return changed;
        ld = &s->values[ld_id];
        ld->scale = addr0.index >= 0 ? scale0 : 1;
        ld->index_load = true;
        ssa_block_insert_before(s, blks[c], cmps[c], (uint32_t)ld_id);
      } else {
        ld->a = addr0.base;
        ld->b = addr0.index;
        ld->scale = addr0.index >= 0 ? scale0 : 1;
        ssa_set_aux(s, ld, addr0.offset + (int64_t)ch_off[c]);
        ssa_set_aux2(s, ld, SSA_MEM(ch_w[c] * 8, 0, 0));
      }
      int32_t cv = ssa_value(s, blks[c], SO_CONST, SC_INT, -1, -1, -1, (int64_t)imm, 0);
      if (s->failed) return changed;
      /* Insert cv right before cmps[c] in blks[c]. */
      ssa_block_insert_before(s, blks[c], cmps[c], (uint32_t)cv);
      SsaValue *cmp = &s->values[cmps[c]];
      if (cmp->a == lds[c]) { cmp->a = ld_id; cmp->b = cv; }
      else { cmp->b = ld_id; cmp->a = cv; }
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
      /* Preserve any CSE-shared constants defined in dropped blocks by hoisting
         them to b0 (which dominates all dropped blocks and their uses). */
      SsaBlock *jb = &s->blocks[blks[j]];
      SSA_FOR_VAL_SAFE(s, jb, vid, vnxt) {
        SsaValue *v = &s->values[vid];
        if (!v->dead && v->op == SO_CONST && ssa_uses(s, (uint32_t)vid) > 0) {
          ssa_block_unlink(s, blks[j], (uint32_t)vid);
          v->block = b0;
          ssa_block_insert_before(s, b0, cmps[0], (uint32_t)vid);
        }
      }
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
  if (changed) {
    ssa_addressing(s, order, n);
    ssa_dce(s, order, n);
  }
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
      if (cuses == 0 || c->block != order[i] || c->fused) continue;
      bool can_fuse = false;
      if (c->op == SO_CMP && (v->cls == SC_INT || s->ctx->a64)) {
        can_fuse = true;
      } else if (c->op == SO_FCMP && s->ctx->a64) {
        can_fuse = true;
      } else if (c->op == SO_FCMP && !s->ctx->a64 && (v->cls == SC_F32 || v->cls == SC_F64) && cuses == 1) {
        /* x86-64 IEEE-754 bit-exact scalar minss/maxss/minsd/maxsd:
           a < b ? a : b  -> min(a, b)     a > b ? b : a  -> min(b, a)
           a > b ? a : b  -> max(a, b)     a < b ? b : a  -> max(b, a)
           In all 4 cases, NaN and +-0.0 ties return the 2nd operand (v->c). */
        int64_t fop = ssa_aux(s, c);
        if ((fop == 2 || fop == 4) && c->a >= 0 && c->b >= 0 && s->values[c->a].cls == v->cls &&
            ((v->b == c->a && v->c == c->b) || (v->b == c->b && v->c == c->a)))
          can_fuse = true;
      }
      if (!can_fuse) continue;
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
  /* When a SO_CMP is shared solely across 2..4 SB_IF branches (e.g. GVN merged
     identical guard compares from adjacent inlined calls), clone it into each
     branch so every branch emits a fused compare-and-branch. */
  if (!s->ctx->rv32 && !s->ctx->t32) {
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
    bool and_branch = v->op == SO_AND && v->cls == SC_INT && !s->ctx->rv64 && !s->ctx->rv32 &&
                      !s->ctx->t32 && ssa_pass_on("and_test") && v->a >= 0 && v->b >= 0;
    if (and_branch && s->ctx->a64) {
      uint64_t mask = 0;
      bool single_bit = (ssa_is_const(s, v->b, &mask) || ssa_is_const(s, v->a, &mask)) &&
                        mask != 0 && (mask & (mask - 1)) == 0;
      if (!single_bit) and_branch = false;
    }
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
  /* AArch64: `(x & (1 << k)) == 0` / `!= 0` in a fused branch becomes one
     `tbz`/`tbnz` (or `tst; b.cc` when far) when nothing else reads the and. */
  if (s->ctx->a64 && ssa_pass_on("and_test")) {
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      if (block->kind != SB_IF || block->control < 0) continue;
      SsaValue *c = &s->values[block->control];
      if (c->dead || !c->fused || c->op != SO_CMP || (c->cond != CC_E && c->cond != CC_NE) ||
          c->a < 0 || c->b < 0)
        continue;
      uint64_t zero;
      int32_t and_id = ssa_is_const(s, c->b, &zero) && !zero ? c->a : ssa_is_const(s, c->a, &zero) && !zero ? c->b : -1;
      if (and_id < 0) continue;
      SsaValue *m = &s->values[and_id];
      uint64_t mask = 0;
      if (m->op != SO_AND || m->dead || m->fused || ssa_uses(s, (uint32_t)and_id) != 1 || m->cls != SC_INT ||
          m->block != order[i] || m->a < 0 || m->b < 0 ||
          !((ssa_is_const(s, m->b, &mask) || ssa_is_const(s, m->a, &mask)) &&
            mask != 0 && (mask & (mask - 1)) == 0))
        continue;
      if (s->val_links[block->control].prev != and_id) {
        ssa_block_unlink(s, order[i], (uint32_t)and_id);
        ssa_block_insert_before(s, order[i], block->control, (uint32_t)and_id);
      }
      m->fused = true;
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
      if (!c->fused || c->dead || block->last_val != block->control) continue;
      if (c->op == SO_EXT && ssa_aux(s, c) == 1 && c->a >= 0) {
        int32_t lid = c->a;
        SsaValue *ld = &s->values[lid];
        if (ld->op != SO_LOAD || ld->dead || ld->fused || ld->cls != SC_INT ||
            ssa_uses(s, (uint32_t)lid) != 1 || ld->block != order[i] ||
            ssa_aux2(s, ld) != SSA_MEM(8, 0, 0))
          continue;
        bool found = false, hazard = false;
        for (int32_t qid = s->val_links[block->control].prev; qid >= 0; qid = s->val_links[qid].prev) {
          if (qid == lid) { found = true; break; }
          SsaValue *u = &s->values[qid];
          if (!u->dead && u->effect && u->op != SO_LOAD) { hazard = true; break; }
        }
        if (!found || hazard) continue;
        if (s->val_links[block->control].prev != lid) {
          ssa_block_unlink(s, order[i], (uint32_t)lid);
          ssa_block_insert_before(s, order[i], block->control, (uint32_t)lid);
        }
        ld->fused = true;
        continue;
      }
      if (c->op != SO_CMP || c->a < 0 || c->b < 0) continue;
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
/* Opt-in FP contraction (--fp-contract=fast): fuse same-block single-use
   a * b + c, a * b - c, and c - a * b into hardware FMA (SO_MATH FMA with
   aux2 = 0: a*b+c, 1: a*b-c, 2: c-a*b). */
bool ssa_contract_fma(Ssa *s, const uint32_t *order, uint32_t n) {
  const BackendContext *ctx = s->ctx;
  if (!ctx->fp_contract || ctx->no_float) return false;
  if (!ctx->fma && !ctx->a64 && !ctx->rv64) return false;
  SsaMark mark = ssa_mark(s);
  uint32_t *uses = ssa_temp_zero(s, (size_t)(s->value_count ? s->value_count : 1) * sizeof(uint32_t));
  if (!uses) { ssa_rewind(s, mark); return false; }
  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *b = &s->blocks[order[i]];
    SSA_FOR_VAL(s, b, vid) {
      if (s->values[vid].dead) continue;
      uint32_t oc = ssa_operands(s, (uint32_t)vid, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t j = 0; j < oc; ++j)
        if (*ssa_slots[j] >= 0 && (uint32_t)*ssa_slots[j] < s->value_count) ++uses[*ssa_slots[j]];
    }
    int32_t ctrls[4] = {b->control, b->control2, b->control3, b->control4};
    for (unsigned c = 0; c < 4; ++c)
      if (ctrls[c] >= 0 && (uint32_t)ctrls[c] < s->value_count) ++uses[ctrls[c]];
  }
  unsigned contracted = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t blk = order[i];
    SsaBlock *b = &s->blocks[blk];
    SSA_FOR_VAL(s, b, vid) {
      SsaValue *v = &s->values[vid];
      if (v->dead) continue;
      if (v->op == SO_VOP && v->cls == SC_V128 && (ctx->fma || ctx->a64) &&
          ssa_aux2(s, v) == (int64_t)DYN_OP_ADD) {
        DynType vt = (DynType)ssa_aux(s, v);
        if (vt == DYN_TYPE_F32X4 || vt == DYN_TYPE_F64X2) {
          int32_t a = ssa_resolve(s, v->a), rhs = ssa_resolve(s, v->b);
          if (a >= 0 && rhs >= 0) {
            int32_t mul_id = -1, addend = -1;
            SsaValue *va = &s->values[a], *vb = &s->values[rhs];
            if (va->op == SO_VOP && !va->dead && va->cls == SC_V128 &&
                (DynType)ssa_aux(s, va) == vt && ssa_aux2(s, va) == (int64_t)DYN_OP_MUL &&
                va->block == blk && uses[a] == 1) {
              mul_id = a; addend = rhs;
            } else if (vb->op == SO_VOP && !vb->dead && vb->cls == SC_V128 &&
                       (DynType)ssa_aux(s, vb) == vt && ssa_aux2(s, vb) == (int64_t)DYN_OP_MUL &&
                       vb->block == blk && uses[rhs] == 1) {
              mul_id = rhs; addend = a;
            }
            if (mul_id >= 0) {
              SsaValue *mv = &s->values[mul_id];
              int32_t ma = ssa_resolve(s, mv->a), mb = ssa_resolve(s, mv->b);
              if (ma >= 0 && mb >= 0) {
                v->a = ma; v->b = mb; v->c = addend;
                ssa_set_aux2(s, v, 64 + 9); /* SO_VOP FMA: a * b + c */
                mv->dead = true;
                ++contracted;
              }
            }
          }
        }
        continue;
      }
      if ((v->op != SO_FADD && v->op != SO_FSUB) || (v->cls != SC_F32 && v->cls != SC_F64)) continue;
      int32_t a = ssa_resolve(s, v->a), rhs = ssa_resolve(s, v->b);
      if (a < 0 || rhs < 0) continue;
      int32_t mul_id = -1, addend = -1;
      int64_t mode = 0; /* 0: a*b+c, 1: a*b-c, 2: c-a*b */
      SsaValue *va = &s->values[a], *vb = &s->values[rhs];
      if (va->op == SO_FMUL && !va->dead && va->cls == v->cls && va->block == blk && uses[a] == 1) {
        mul_id = a; addend = rhs; mode = v->op == SO_FSUB ? 1 : 0;
      } else if (vb->op == SO_FMUL && !vb->dead && vb->cls == v->cls && vb->block == blk && uses[rhs] == 1) {
        mul_id = rhs; addend = a; mode = v->op == SO_FSUB ? 2 : 0;
      }
      if (mul_id < 0) continue;
      SsaValue *mv = &s->values[mul_id];
      int32_t ma = ssa_resolve(s, mv->a), mb = ssa_resolve(s, mv->b);
      if (ma < 0 || mb < 0) continue;
      v->op = SO_MATH;
      v->a = ma; v->b = mb; v->c = addend;
      ssa_set_aux(s, v, (int64_t)DYN_MATH_INTRINSIC_FMA);
      ssa_set_aux2(s, v, mode);
      mv->dead = true;
      ++contracted;
    }
  }
  ssa_rewind(s, mark);
  if (contracted && ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: contracted %u float ops into FMA\n", s->f->name, contracted);
  return contracted > 0;
}
