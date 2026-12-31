#include "ssa_internal.h"

/* First-class 128-bit SIMD register promotion pass for x86-64 SSE2 / AArch64 NEON (included by ssa.inc).
   Promotes non-escaping 16-byte (SC_V128) SIMD frame slots into SSA vector
   values + SO_PHI nodes in XMM/V registers, turning memory-to-memory SO_SIMD
   chains and loop accumulators into pure register ops with on-demand
   materialization for scalar lane reads or comparisons. */

static bool ssa_simd_reg_supported(const BackendContext *ctx, DynType vtype, DynOperator op) {
  if ((int)op >= 64) {
    if (ctx->wasm) return false;
    return dyn_simd_bytes(vtype) == 16;
  }
  unsigned bytes = dyn_simd_bytes(vtype);
  if (bytes == 16) {
    if (ctx->wasm) {
      DynType elem = dyn_simd_elem(vtype);
      if ((elem == DYN_TYPE_U8 || elem == DYN_TYPE_I8) && op == DYN_OP_MUL) return false;
      return true;
    }
    /* 64-bit integer lane multiply uses scalar GPR imul/mul; keep memory path. */
    if (!dyn_simd_is_float(vtype) && (bytes / dyn_simd_lanes(vtype)) == 8 && op == DYN_OP_MUL)
      return false;
    return true;
  }
  return false;
}

/* Recognizes either a direct SO_FRAME(off) or an over-aligned
   SO_AND(SO_ADD(SO_FRAME(off), align-1), ~(align-1)) frame address. */
static bool ssa_simd_frame_addr(Ssa *s, int32_t id, int64_t *out_off, int32_t *out_frame_id,
                                int32_t *out_add_id, uint32_t *out_span) {
  if (id < 0 || (uint32_t)id >= s->value_count) return false;
  SsaValue *v = &s->values[id];
  if (v->op == SO_FRAME) {
    *out_off = ssa_aux(s, v);
    if (out_frame_id) *out_frame_id = id;
    if (out_add_id) *out_add_id = -1;
    if (out_span) *out_span = 0;
    return true;
  }
  if (v->op == SO_AND && v->a >= 0 && v->b >= 0) {
    uint64_t mask = 0;
    int32_t inner = -1;
    if (ssa_is_const(s, v->b, &mask)) inner = v->a;
    else if (ssa_is_const(s, v->a, &mask)) inner = v->b;
    uint64_t pad = ~mask;
    if (inner >= 0 && pad >= 15 && pad <= 63 && ((pad + 1) & pad) == 0) {
      SsaValue *av = &s->values[inner];
      uint64_t c = 0;
      int32_t fr = -1;
      if (av->op == SO_ADD && av->a >= 0 && av->b >= 0) {
        if (ssa_is_const(s, av->b, &c) && c == pad) fr = av->a;
        else if (ssa_is_const(s, av->a, &c) && c == pad) fr = av->b;
      }
      if (fr >= 0 && s->values[fr].op == SO_FRAME) {
        *out_off = ssa_aux(s, &s->values[fr]);
        if (out_frame_id) *out_frame_id = fr;
        if (out_add_id) *out_add_id = inner;
        if (out_span) *out_span = (uint32_t)pad;
        return true;
      }
    }
  }
  return false;
}

typedef struct {
  int64_t off;
  int32_t addr_id;  /* canonical address SSA value (SO_FRAME or aligned SO_AND) */
  int32_t frame_id; /* underlying SO_FRAME value */
  int32_t add_id;   /* intermediate SO_ADD for over-aligned slots, or -1 */
  uint32_t def_block; /* block defining addr_id (for over-aligned slots) */
  uint32_t sz;      /* logical vector size (16 or 32) */
  uint32_t span;    /* frame reservation size (sz or sz + pad) */
  uint8_t cls;      /* SC_V128 or SC_V256 */
  bool invalid;
} SimdSlot;

static int ssa_simd_find_slot(const SimdSlot *slots, uint32_t count, int64_t off) {
  for (uint32_t i = 0; i < count; ++i)
    if (slots[i].off == off) return (int)i;
  return -1;
}

static int ssa_simd_find_containing_slot(const SimdSlot *slots, uint32_t count, int64_t off) {
  for (uint32_t i = 0; i < count; ++i) {
    if (slots[i].invalid) continue;
    if (off >= slots[i].off && off < slots[i].off + (int64_t)slots[i].span) return (int)i;
  }
  return -1;
}

static int ssa_simd_match_addr(Ssa *s, const SimdSlot *slots, uint32_t count, int32_t id) {
  int64_t off = 0;
  if (!ssa_simd_frame_addr(s, id, &off, NULL, NULL, NULL)) return -1;
  int idx = ssa_simd_find_slot(slots, count, off);
  if (idx < 0 || slots[idx].invalid) return -1;
  /* For over-aligned slots, only match the aligned SO_AND address, not raw SO_FRAME. */
  if (slots[idx].add_id >= 0 && s->values[id].op != SO_AND) return -1;
  return idx;
}

/* Extracts the constant byte displacement of SO_LOAD / SO_STORE, including
   a constant index operand (v->b = SO_CONST(k) with v->scale). */
static bool ssa_simd_const_disp(Ssa *s, const SsaValue *v, int64_t *out_disp) {
  int64_t d = ssa_aux(s, v);
  if (v->b >= 0) {
    uint64_t c = 0;
    if (!ssa_is_const(s, v->b, &c) || c > 64) return false;
    d += (int64_t)c * (int64_t)v->scale;
  }
  *out_disp = d;
  return true;
}

/* Matches scalar SO_LOAD / SO_STORE addressing either the slot base or a folded
   sub-offset SO_FRAME(slot.off + disp) within [slot.off, slot.off + slot.sz). */
static int ssa_simd_match_scalar(Ssa *s, const SimdSlot *slots, uint32_t count, const SsaValue *v) {
  unsigned bytes = (unsigned)(ssa_aux2(s, v) & 0xff) / 8u;
  int64_t disp = 0;
  if (v->a < 0 || (uint32_t)v->a >= s->value_count || bytes == 0 || !ssa_simd_const_disp(s, v, &disp))
    return -1;
  SsaValue *av = &s->values[v->a];
  if (av->op == SO_FRAME) {
    int64_t at = ssa_aux(s, av) + disp;
    for (uint32_t i = 0; i < count; ++i) {
      if (slots[i].invalid || slots[i].add_id >= 0) continue;
      if (at >= slots[i].off && at + (int64_t)bytes <= slots[i].off + (int64_t)slots[i].sz)
        return (int)i;
    }
    return -1;
  }
  int idx = ssa_simd_match_addr(s, slots, count, v->a);
  if (idx >= 0 && disp >= 0 && disp + (int64_t)bytes <= (int64_t)slots[idx].sz) return idx;
  return -1;
}

static int32_t ssa_simd_addr_for(Ssa *s, uint32_t block, const SimdSlot *slot, int32_t before) {
  if (slot->add_id >= 0) return slot->addr_id;
  int32_t f = ssa_value(s, block, SO_FRAME, SC_INT, -1, -1, -1, slot->off, 0);
  if (!s->failed) ssa_block_insert_before(s, block, before, (uint32_t)f);
  return f;
}

bool ssa_promote_simd(Ssa *s, const uint32_t *order, uint32_t n) {
  BackendContext *ctx = s->ctx;
  if (ctx->debug_mode || ctx->no_float || ctx->rv64 || ctx->rv32 || ctx->t32)
    return false;

  /* Quick check: any register-promotable SO_SIMD or SO_VLOAD_VEC/SO_VSTORE_VEC in this function? */
  bool any_simd = false;
  for (uint32_t i = 0; i < n && !any_simd; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      if ((v->op == SO_SIMD && ssa_simd_reg_supported(ctx, (DynType)ssa_aux(s, v), (DynOperator)ssa_aux2(s, v))) ||
          ((v->op == SO_VLOAD_VEC || v->op == SO_VSTORE_VEC) && v->b < 0 && ssa_aux(s, v) == 0)) {
        any_simd = true;
        break;
      }
    }
  }
  if (!any_simd) return false;

  /* Step 1: Discover candidate SIMD frame slots from supported SO_SIMD and SO_VLOAD_VEC/SO_VSTORE_VEC ops. */
  enum { MAX_SIMD_SLOTS = 256 };
  SimdSlot slots[MAX_SIMD_SLOTS];
  uint32_t slot_count = 0;

  for (uint32_t i = 0; i < n; ++i) {
    SsaBlock *block = &s->blocks[order[i]];
    SSA_FOR_VAL(s, block, id) {
      SsaValue *v = &s->values[id];
      if (v->dead) continue;
      int32_t ops[3] = {-1, -1, -1};
      uint32_t sz = 0;
      uint8_t cls = SC_V128;
      if (v->op == SO_SIMD && ssa_simd_reg_supported(ctx, (DynType)ssa_aux(s, v), (DynOperator)ssa_aux2(s, v))) {
        sz = dyn_simd_bytes((DynType)ssa_aux(s, v));
        ops[0] = v->a; ops[1] = v->b; ops[2] = v->c;
      } else if (v->op == SO_VLOAD_VEC && v->b < 0 && ssa_aux(s, v) == 0 && v->cls == SC_V128) {
        sz = 16; ops[0] = v->a;
      } else if (v->op == SO_VSTORE_VEC && v->b < 0 && ssa_aux(s, v) == 0 && v->c >= 0 && s->values[v->c].cls == SC_V128) {
        sz = 16; ops[0] = v->a;
      } else {
        continue;
      }
      for (unsigned o = 0; o < 3; ++o) {
        if (ops[o] < 0) continue;
        int64_t off = 0;
        int32_t fid = -1, aid = -1;
        uint32_t pad = 0;
        if (!ssa_simd_frame_addr(s, ops[o], &off, &fid, &aid, &pad)) continue;
        /* Ignore positive frame offsets (incoming stack parameter area). */
        if (off >= 0) continue;
        int idx = ssa_simd_find_slot(slots, slot_count, off);
        if (idx >= 0) {
          if (slots[idx].sz != sz || (slots[idx].add_id >= 0) != (aid >= 0))
            slots[idx].invalid = true;
        } else if (slot_count < MAX_SIMD_SLOTS) {
          slots[slot_count++] = (SimdSlot){
              .off = off, .addr_id = ops[o], .frame_id = fid, .add_id = aid,
              .def_block = s->values[ops[o]].block,
              .sz = sz, .span = sz + pad, .cls = cls, .invalid = false,
          };
        }
      }
    }
  }

  /* Step 1b: Also discover frame slots copied to/from discovered SIMD slots
     via SO_COPYMEM of matching vector width (e.g. inlined load/store sret temps). */
  bool added_copy_slot = true;
  for (unsigned pass = 0; pass < 4 && added_copy_slot; ++pass) {
    added_copy_slot = false;
    for (uint32_t i = 0; i < n; ++i) {
      SsaBlock *block = &s->blocks[order[i]];
      SSA_FOR_VAL(s, block, id) {
        SsaValue *v = &s->values[id];
        if (v->dead || v->op != SO_COPYMEM || ssa_aux(s, v) != 16) continue;
        uint32_t sz = (uint32_t)ssa_aux(s, v);
        int64_t doff = 0, soff = 0;
        int32_t dfid = -1, daid = -1, sfid = -1, said = -1;
        uint32_t dpad = 0, spad = 0;
        bool has_d = ssa_simd_frame_addr(s, v->a, &doff, &dfid, &daid, &dpad) && doff < 0;
        bool has_s = ssa_simd_frame_addr(s, v->b, &soff, &sfid, &said, &spad) && soff < 0;
        int di = has_d ? ssa_simd_find_slot(slots, slot_count, doff) : -1;
        int si = has_s ? ssa_simd_find_slot(slots, slot_count, soff) : -1;
        if (di >= 0 && slots[di].sz == sz && has_s && si < 0 && slot_count < MAX_SIMD_SLOTS) {
          slots[slot_count++] = (SimdSlot){
              .off = soff, .addr_id = v->b, .frame_id = sfid, .add_id = said,
              .def_block = s->values[v->b].block,
              .sz = sz, .span = sz + spad, .cls = slots[di].cls, .invalid = false,
          };
          added_copy_slot = true;
        } else if (si >= 0 && slots[si].sz == sz && has_d && di < 0 && slot_count < MAX_SIMD_SLOTS) {
          slots[slot_count++] = (SimdSlot){
              .off = doff, .addr_id = v->a, .frame_id = dfid, .add_id = daid,
              .def_block = s->values[v->a].block,
              .sz = sz, .span = sz + dpad, .cls = slots[si].cls, .invalid = false,
          };
          added_copy_slot = true;
        }
      }
    }
  }

  /* Reject candidates whose frame spans overlap each other. */
  for (uint32_t i = 0; i < slot_count; ++i) {
    for (uint32_t j = i + 1; j < slot_count; ++j) {
      if (slots[i].off < slots[j].off + (int64_t)slots[j].span &&
          slots[j].off < slots[i].off + (int64_t)slots[i].span) {
        slots[i].invalid = true;
        slots[j].invalid = true;
      }
    }
  }

  /* Step 2: Validate every use of every candidate frame address in the function. */
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t cur_b = order[i];
    SsaBlock *block = &s->blocks[cur_b];
    int32_t ctrls[4] = {block->control, block->control2, block->control3, block->control4};
    for (unsigned c = 0; c < 4; ++c) {
      int64_t off = 0;
      if (ssa_simd_frame_addr(s, ctrls[c], &off, NULL, NULL, NULL)) {
        int idx = ssa_simd_find_containing_slot(slots, slot_count, off);
        if (idx >= 0) slots[idx].invalid = true;
      }
    }
    SSA_FOR_VAL(s, block, vid) {
      uint32_t id = (uint32_t)vid;
      SsaValue *v = &s->values[id];
      if (v->dead || v->op == SO_FRAME) continue;
      /* For over-aligned slots, allow the alignment SO_ADD and SO_AND definitions themselves. */
      bool is_align_def = false;
      for (uint32_t j = 0; j < slot_count; ++j) {
        if (slots[j].add_id >= 0 && ((int32_t)id == slots[j].add_id || (int32_t)id == slots[j].addr_id))
          is_align_def = true;
      }
      if (is_align_def) continue;

      uint32_t oc = ssa_operands(s, id, ssa_slots, SSA_MAX_OPERANDS);
      for (uint32_t o = 0; o < oc; ++o) {
        int32_t op = *ssa_slots[o];
        if (op < 0) continue;
        /* Check if op references a candidate slot (base SO_FRAME, sub-offset SO_FRAME, aligned SO_AND, or intermediate SO_ADD). */
        int idx = -1;
        int64_t off = 0;
        bool is_subframe = false;
        if (ssa_simd_frame_addr(s, op, &off, NULL, NULL, NULL)) {
          idx = ssa_simd_find_containing_slot(slots, slot_count, off);
          if (idx >= 0 && off != slots[idx].off) is_subframe = true;
        } else {
          for (uint32_t j = 0; j < slot_count; ++j) {
            if (slots[j].add_id >= 0 && op == slots[j].add_id) { idx = (int)j; break; }
          }
        }
        if (idx < 0 || slots[idx].invalid) continue;
        /* For over-aligned slots, only the aligned SO_AND address is valid, and if it is
           defined outside the entry block, all its uses must stay in that same block. */
        if (slots[idx].add_id >= 0) {
          if (op != slots[idx].addr_id || (slots[idx].def_block != order[0] && cur_b != slots[idx].def_block)) {
            slots[idx].invalid = true;
            continue;
          }
        }
        bool ok = false;
        int64_t disp = 0;
        if (is_subframe) {
          /* Folded sub-offset SO_FRAME(slot.off + d): only valid for scalar SO_LOAD / SO_STORE inside [off, off + sz). */
          if (v->op == SO_LOAD && ssa_slots[o] == &v->a && ssa_simd_const_disp(s, v, &disp)) {
            unsigned lbytes = (unsigned)(ssa_aux2(s, v) & 0xff) / 8u;
            if (lbytes > 0 && off + disp >= slots[idx].off &&
                off + disp + (int64_t)lbytes <= slots[idx].off + (int64_t)slots[idx].sz)
              ok = true;
          } else if (v->op == SO_STORE && ssa_slots[o] == &v->a && ssa_slots[o] != &v->c &&
                     ssa_simd_const_disp(s, v, &disp)) {
            unsigned sbytes = (unsigned)(ssa_aux2(s, v) & 0xff) / 8u;
            if (sbytes > 0 && off + disp >= slots[idx].off &&
                off + disp + (int64_t)sbytes <= slots[idx].off + (int64_t)slots[idx].sz)
              ok = true;
          }
        } else if (v->op == SO_SIMD && ssa_simd_reg_supported(ctx, (DynType)ssa_aux(s, v), (DynOperator)ssa_aux2(s, v)) &&
                   dyn_simd_bytes((DynType)ssa_aux(s, v)) == slots[idx].sz) {
          ok = true;
        } else if (v->op == SO_SIMD_CMP && dyn_simd_bytes((DynType)ssa_aux(s, v)) == slots[idx].sz) {
          ok = true;
        } else if (v->op == SO_ZEROMEM && ssa_slots[o] == &v->a && ssa_aux(s, v) == (int64_t)slots[idx].sz) {
          ok = true;
        } else if (v->op == SO_COPYMEM && (ssa_slots[o] == &v->a || ssa_slots[o] == &v->b) &&
                   ssa_aux(s, v) == (int64_t)slots[idx].sz) {
          ok = true;
        } else if (v->op == SO_VLOAD_VEC && ssa_slots[o] == &v->a && v->b < 0 && ssa_aux(s, v) == 0 &&
                   v->cls == slots[idx].cls && slots[idx].sz == 16) {
          ok = true;
        } else if (v->op == SO_VSTORE_VEC && ssa_slots[o] == &v->a && ssa_slots[o] != &v->c &&
                   v->b < 0 && ssa_aux(s, v) == 0 && v->c >= 0 && s->values[v->c].cls == slots[idx].cls &&
                   slots[idx].sz == 16) {
          ok = true;
        } else if (v->op == SO_LOAD && ssa_slots[o] == &v->a && ssa_simd_const_disp(s, v, &disp)) {
          unsigned lbytes = (unsigned)(ssa_aux2(s, v) & 0xff) / 8u;
          if (lbytes > 0 && disp >= 0 && disp + (int64_t)lbytes <= (int64_t)slots[idx].sz) ok = true;
        } else if (v->op == SO_STORE && ssa_slots[o] == &v->a && ssa_slots[o] != &v->c &&
                   ssa_simd_const_disp(s, v, &disp)) {
          unsigned sbytes = (unsigned)(ssa_aux2(s, v) & 0xff) / 8u;
          if (sbytes > 0 && disp >= 0 && disp + (int64_t)sbytes <= (int64_t)slots[idx].sz) ok = true;
        }
        if (!ok) slots[idx].invalid = true;
      }
    }
  }

  /* Compact valid promoted slots. */
  uint32_t P = 0;
  for (uint32_t i = 0; i < slot_count; ++i)
    if (!slots[i].invalid) slots[P++] = slots[i];

  /* Step 3: Bitmask liveness (live_in/live_out) and availability (avail_in/avail_out)
     for the P <= 64 promoted frame slots. */
  SsaMark mark = ssa_mark(s);
  uint32_t bc = s->block_count;
  uint64_t *use_m = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *def_m = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *live_in = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *live_out = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *avail_in = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *avail_out = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  uint64_t *write_any = ssa_temp_zero(s, (size_t)bc * sizeof(uint64_t));
  if (!use_m || !def_m || !live_in || !live_out || !avail_in || !avail_out || !write_any) {
    ssa_rewind(s, mark);
    return false;
  }

  if (P > 0) {
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t b = order[i];
      SsaBlock *block = &s->blocks[b];
      uint64_t u = 0, d = 0, w = 0;
      SSA_FOR_VAL(s, block, id) {
        SsaValue *v = &s->values[id];
        if (v->dead) continue;
        if (v->op == SO_SIMD && ssa_simd_reg_supported(ctx, (DynType)ssa_aux(s, v), (DynOperator)ssa_aux2(s, v))) {
          int lb = ssa_simd_match_addr(s, slots, P, v->b);
          int lc = v->c >= 0 ? ssa_simd_match_addr(s, slots, P, v->c) : -1;
          int la = ssa_simd_match_addr(s, slots, P, v->a);
          if (lb >= 0 && !(d >> lb & 1)) u |= UINT64_C(1) << lb;
          if (lc >= 0 && !(d >> lc & 1)) u |= UINT64_C(1) << lc;
          if (la >= 0) { d |= UINT64_C(1) << la; w |= UINT64_C(1) << la; }
        } else if (v->op == SO_ZEROMEM) {
          int la = ssa_simd_match_addr(s, slots, P, v->a);
          if (la >= 0) { d |= UINT64_C(1) << la; w |= UINT64_C(1) << la; }
        } else if (v->op == SO_COPYMEM) {
          int lb = ssa_simd_match_addr(s, slots, P, v->b);
          int la = ssa_simd_match_addr(s, slots, P, v->a);
          if (lb >= 0 && !(d >> lb & 1)) u |= UINT64_C(1) << lb;
          if (la >= 0) { d |= UINT64_C(1) << la; w |= UINT64_C(1) << la; }
        } else if (v->op == SO_VLOAD_VEC && v->b < 0 && ssa_aux(s, v) == 0) {
          int la = ssa_simd_match_addr(s, slots, P, v->a);
          if (la >= 0 && !(d >> la & 1)) u |= UINT64_C(1) << la;
        } else if (v->op == SO_VSTORE_VEC && v->b < 0 && ssa_aux(s, v) == 0) {
          int la = ssa_simd_match_addr(s, slots, P, v->a);
          if (la >= 0) { d |= UINT64_C(1) << la; w |= UINT64_C(1) << la; }
        } else if (v->op == SO_SIMD_CMP) {
          int la = ssa_simd_match_addr(s, slots, P, v->a);
          int lb = ssa_simd_match_addr(s, slots, P, v->b);
          if (la >= 0 && !(d >> la & 1)) u |= UINT64_C(1) << la;
          if (lb >= 0 && !(d >> lb & 1)) u |= UINT64_C(1) << lb;
        } else if (v->op == SO_LOAD) {
          int la = ssa_simd_match_scalar(s, slots, P, v);
          if (la >= 0 && !(d >> la & 1)) u |= UINT64_C(1) << la;
        } else if (v->op == SO_STORE) {
          int la = ssa_simd_match_scalar(s, slots, P, v);
          if (la >= 0) {
            /* Partial scalar store needs prior contents if not yet defined in this block. */
            if (!(d >> la & 1)) u |= UINT64_C(1) << la;
            w |= UINT64_C(1) << la;
          }
        }
      }
      use_m[b] = u;
      def_m[b] = d;
      write_any[b] = w;
    }

    /* Backward liveness fixed point. */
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

    /* Forward availability fixed point: bit p is in avail_in[b] iff every path
       from entry to b has defined/written slot p. */
    uint64_t all_bits = P == 64 ? UINT64_MAX : ((UINT64_C(1) << P) - 1);
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t b = order[i];
      avail_in[b] = i == 0 ? 0 : all_bits;
      avail_out[b] = avail_in[b] | write_any[b];
    }
    bool achanged = true;
    while (achanged) {
      achanged = false;
      for (uint32_t i = 1; i < n; ++i) {
        uint32_t b = order[i];
        SsaBlock *block = &s->blocks[b];
        uint64_t ai = block->preds.count ? all_bits : 0;
        for (uint32_t pi = 0; pi < block->preds.count; ++pi) {
          uint32_t pred = block->preds.items[pi];
          if (pred < bc) ai &= avail_out[pred];
        }
        uint64_t ao = ai | write_any[b];
        if (ai != avail_in[b] || ao != avail_out[b]) {
          avail_in[b] = ai;
          avail_out[b] = ao;
          achanged = true;
        }
      }
    }
  }

  /* Step 4: Allocate phi/state tables and create SO_PHI nodes at multi-pred blocks. */
  size_t table_sz = (size_t)bc * (P ? P : 1);
  int32_t *phi_id = ssa_temp(s, table_sz * sizeof(int32_t));
  int32_t *out_val = ssa_temp(s, table_sz * sizeof(int32_t));
  uint8_t *out_sync = ssa_temp_zero(s, table_sz);
  if (!phi_id || !out_val || !out_sync) {
    ssa_rewind(s, mark);
    return false;
  }
  for (size_t i = 0; i < table_sz; ++i) { phi_id[i] = -1; out_val[i] = -1; }

  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    if (s->blocks[b].preds.count < 2) continue;
    uint64_t need_phi = live_in[b] & avail_in[b];
    for (uint32_t p = 0; p < P && !s->failed; ++p) {
      if (!(need_phi >> p & 1)) continue;
      phi_id[(size_t)b * P + p] = ssa_value(s, b, SO_PHI, slots[p].cls, -1, -1, -1, 0, 0);
    }
  }
  if (s->failed) { ssa_rewind(s, mark); return false; }

  /* Step 5: Rewrite each block in RPO. */
  bool changed = false;
  for (uint32_t i = 0; i < n && !s->failed; ++i) {
    uint32_t b = order[i];
    int32_t cur[MAX_SIMD_SLOTS];
    bool synced[MAX_SIMD_SLOTS];
    uint32_t pc = s->blocks[b].preds.count;
    uint32_t sole_pred = pc == 1 ? s->blocks[b].preds.items[0] : UINT32_MAX;
    for (uint32_t p = 0; p < P; ++p) {
      int32_t ph = phi_id[(size_t)b * P + p];
      if (ph >= 0) {
        cur[p] = ph;
        synced[p] = false;
      } else if (sole_pred < bc && out_val[(size_t)sole_pred * P + p] >= 0) {
        cur[p] = out_val[(size_t)sole_pred * P + p];
        synced[p] = out_sync[(size_t)sole_pred * P + p] != 0;
      } else {
        cur[p] = -1;
        synced[p] = true;
      }
    }

    /* Place new SIMD PHIs right after existing PHIs at the top of the block. */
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

      if (vcopy.op == SO_ZEROMEM && P > 0) {
        int p = ssa_simd_match_addr(s, slots, P, vcopy.a);
        if (p >= 0 && ssa_aux(s, &vcopy) == (int64_t)slots[p].sz) {
          int32_t z = ssa_value(s, b, SO_CONST, slots[p].cls, -1, -1, -1, 0, 0);
          if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)z);
          cur[p] = z;
          synced[p] = false;
          s->values[id].dead = true;
          ssa_block_unlink(s, b, id);
          changed = true;
          continue;
        }
      }

      if (vcopy.op == SO_COPYMEM && P > 0) {
        int dst_p = ssa_simd_match_addr(s, slots, P, vcopy.a);
        int src_p = ssa_simd_match_addr(s, slots, P, vcopy.b);
        if (dst_p >= 0 || src_p >= 0) {
          uint8_t vcls = dst_p >= 0 ? slots[dst_p].cls : slots[src_p].cls;
          int32_t val = -1;
          if (src_p >= 0) {
            if (cur[src_p] < 0) {
              int32_t addr = ssa_simd_addr_for(s, b, &slots[src_p], vid);
              cur[src_p] = ssa_value(s, b, SO_VLOAD_VEC, slots[src_p].cls, addr, -1, -1, 0, 0);
              if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)cur[src_p]);
            }
            val = cur[src_p];
          } else {
            val = ssa_value(s, b, SO_VLOAD_VEC, vcls, vcopy.b, -1, -1, 0, 0);
            if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)val);
          }
          if (dst_p >= 0) {
            cur[dst_p] = val;
            synced[dst_p] = false;
          } else {
            int32_t st = ssa_value(s, b, SO_VSTORE_VEC, SC_NONE, vcopy.a, -1, val, 0, 0);
            if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)st);
          }
          s->values[id].dead = true;
          ssa_block_unlink(s, b, id);
          changed = true;
          continue;
        }
      }

      if (vcopy.op == SO_VLOAD_VEC && P > 0 && vcopy.b < 0 && ssa_aux(s, &vcopy) == 0) {
        int p = ssa_simd_match_addr(s, slots, P, vcopy.a);
        if (p >= 0) {
          if (cur[p] < 0) {
            cur[p] = (int32_t)id;
            synced[p] = true;
          } else {
            ssa_replace(s, id, cur[p]);
            s->values[id].dead = true;
            ssa_block_unlink(s, b, id);
            changed = true;
          }
          continue;
        }
      }

      if (vcopy.op == SO_VSTORE_VEC && P > 0 && vcopy.b < 0 && ssa_aux(s, &vcopy) == 0) {
        int p = ssa_simd_match_addr(s, slots, P, vcopy.a);
        if (p >= 0) {
          cur[p] = vcopy.c;
          synced[p] = false;
          s->values[id].dead = true;
          ssa_block_unlink(s, b, id);
          changed = true;
          continue;
        }
      }

      if (vcopy.op == SO_SIMD && ssa_simd_reg_supported(ctx, (DynType)ssa_aux(s, &vcopy), (DynOperator)ssa_aux2(s, &vcopy))) {
        uint8_t vcls = SC_V128;
        int lhs_p = P > 0 ? ssa_simd_match_addr(s, slots, P, vcopy.b) : -1;
        int rhs_p = (P > 0 && vcopy.c >= 0) ? ssa_simd_match_addr(s, slots, P, vcopy.c) : -1;
        int dst_p = P > 0 ? ssa_simd_match_addr(s, slots, P, vcopy.a) : -1;

        int32_t lv = -1;
        if (lhs_p >= 0) {
          if (cur[lhs_p] < 0) {
            int32_t addr = ssa_simd_addr_for(s, b, &slots[lhs_p], vid);
            cur[lhs_p] = ssa_value(s, b, SO_VLOAD_VEC, slots[lhs_p].cls, addr, -1, -1, 0, 0);
            if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)cur[lhs_p]);
          }
          lv = cur[lhs_p];
        } else {
          lv = ssa_value(s, b, SO_VLOAD_VEC, vcls, vcopy.b, -1, -1, 0, 0);
          if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)lv);
        }

        int32_t rv = -1;
        if (vcopy.c >= 0) {
          if (rhs_p >= 0) {
            if (cur[rhs_p] < 0) {
              int32_t addr = ssa_simd_addr_for(s, b, &slots[rhs_p], vid);
              cur[rhs_p] = ssa_value(s, b, SO_VLOAD_VEC, slots[rhs_p].cls, addr, -1, -1, 0, 0);
              if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)cur[rhs_p]);
            }
            rv = cur[rhs_p];
          } else {
            rv = ssa_value(s, b, SO_VLOAD_VEC, vcls, vcopy.c, -1, -1, 0, 0);
            if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)rv);
          }
        }

        int32_t res = ssa_value(s, b, SO_VOP, vcls, lv, rv, -1, ssa_aux(s, &vcopy), ssa_aux2(s, &vcopy));
        if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)res);

        if (dst_p >= 0) {
          cur[dst_p] = res;
          synced[dst_p] = false;
        } else {
          int32_t st = ssa_value(s, b, SO_VSTORE_VEC, SC_NONE, vcopy.a, -1, res, 0, 0);
          if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)st);
        }
        s->values[id].dead = true;
        ssa_block_unlink(s, b, id);
        changed = true;
        continue;
      }

      if (vcopy.op == SO_LOAD && P > 0) {
        int p = ssa_simd_match_scalar(s, slots, P, &vcopy);
        if (p >= 0 && cur[p] >= 0 && !synced[p]) {
          int32_t addr = ssa_simd_addr_for(s, b, &slots[p], vid);
          int32_t st = ssa_value(s, b, SO_VSTORE_VEC, SC_NONE, addr, -1, cur[p], 0, 0);
          if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)st);
          synced[p] = true;
        }
      } else if (vcopy.op == SO_STORE && P > 0) {
        int p = ssa_simd_match_scalar(s, slots, P, &vcopy);
        if (p >= 0) {
          if (cur[p] >= 0 && !synced[p]) {
            int32_t addr = ssa_simd_addr_for(s, b, &slots[p], vid);
            int32_t st = ssa_value(s, b, SO_VSTORE_VEC, SC_NONE, addr, -1, cur[p], 0, 0);
            if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)st);
          }
          cur[p] = -1;
          synced[p] = true;
        }
      } else if (vcopy.op == SO_SIMD_CMP && P > 0) {
        int ops_p[2] = {ssa_simd_match_addr(s, slots, P, vcopy.a), ssa_simd_match_addr(s, slots, P, vcopy.b)};
        for (unsigned j = 0; j < 2; ++j) {
          int p = ops_p[j];
          if (p >= 0 && cur[p] >= 0 && !synced[p]) {
            int32_t addr = ssa_simd_addr_for(s, b, &slots[p], vid);
            int32_t st = ssa_value(s, b, SO_VSTORE_VEC, SC_NONE, addr, -1, cur[p], 0, 0);
            if (!s->failed) ssa_block_insert_before(s, b, vid, (uint32_t)st);
            synced[p] = true;
          }
        }
      }
    }

    /* End-of-block synchronization for successors. */
    if (P > 0 && !s->failed) {
      uint32_t sc = ssa_successors(s, &s->blocks[b]);
      for (uint32_t p = 0; p < P && !s->failed; ++p) {
        bool need_reg = false, need_flush = false;
        for (uint32_t si = 0; si < sc; ++si) {
          uint32_t succ = ssa_successor(s, &s->blocks[b], si);
          if (succ >= bc) continue;
          if (phi_id[(size_t)succ * P + p] >= 0) need_reg = true;
          else if (s->blocks[succ].preds.count >= 2 && (live_in[succ] >> p & 1)) need_flush = true;
        }
        if (need_reg && cur[p] < 0) {
          int32_t addr = ssa_simd_addr_for(s, b, &slots[p], -1);
          cur[p] = ssa_value(s, b, SO_VLOAD_VEC, slots[p].cls, addr, -1, -1, 0, 0);
          if (!s->failed) ssa_block_append(s, b, (uint32_t)cur[p]);
        }
        if (need_flush && cur[p] >= 0 && !synced[p]) {
          int32_t addr = ssa_simd_addr_for(s, b, &slots[p], -1);
          int32_t st = ssa_value(s, b, SO_VSTORE_VEC, SC_NONE, addr, -1, cur[p], 0, 0);
          if (!s->failed) ssa_block_append(s, b, (uint32_t)st);
          synced[p] = true;
        }
        out_val[(size_t)b * P + p] = cur[p];
        out_sync[(size_t)b * P + p] = synced[p] ? 1 : 0;
      }
    }
  }

  /* Step 6: Wire SO_PHI incoming arms and simplify trivial PHIs. */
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
        int32_t val = pred < bc ? out_val[(size_t)pred * P + p] : -1;
        if (val < 0) val = ph;
        arms[pi] = val;
        if (val == ph) continue;
        if (same < 0) same = val;
        else if (same != val) trivial = false;
      }
      if (trivial && same >= 0) {
        ssa_replace(s, (uint32_t)ph, same);
        s->values[ph].dead = true;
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
