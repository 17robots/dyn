#include "ssa_internal.h"

static SsaChunk *ssa_chunk(Ssa *s, size_t need) {
  SsaPool *pool = s->pool;
  for (SsaChunk **at = pool ? &pool->chunks : NULL; at && *at; at = &(*at)->next) {
    if ((*at)->size < need) continue;
    SsaChunk *chunk = *at;
    *at = chunk->next;
    pool->bytes -= chunk->size;
    chunk->used = 0;
    return chunk;
  }
  size_t size = need < SSA_CHUNK_BYTES ? SSA_CHUNK_BYTES : need;
  SsaChunk *chunk = size > SIZE_MAX - sizeof(SsaChunk) ? NULL : malloc(sizeof(SsaChunk) + size);
  if (!chunk) { ssa_out_of_memory(s); return NULL; }
  chunk->used = 0;
  chunk->size = size;
  return chunk;
}
/* Gives a list of chunks back to the pool, or to the heap past its limit. */
static void ssa_chunks_release(SsaPool *pool, SsaChunk *chunks) {
  while (chunks) {
    SsaChunk *next = chunks->next;
    if (pool && pool->bytes + chunks->size <= SSA_POOL_LIMIT) {
      chunks->next = pool->chunks;
      pool->chunks = chunks;
      pool->bytes += chunks->size;
    } else free(chunks);
    chunks = next;
  }
}
void ssa_pool_drain(SsaPool *pool) {
  ssa_chunks_release(NULL, pool->chunks);
  pool->chunks = NULL;
  pool->bytes = 0;
  free(pool->values); pool->values = NULL; pool->value_cap = 0;
  free(pool->val_links); pool->val_links = NULL;
  free(pool->extra); pool->extra = NULL; pool->extra_cap = 0;
  free(pool->blocks); pool->blocks = NULL; pool->block_cap = 0;
  free(pool->lists); pool->lists = NULL; pool->list_cap = 0;
  free(pool->range_memo);
  pool->range_memo = NULL;
  pool->range_stamp = 0;
}
static void *ssa_realloc_array(Ssa *s, void *items, uint32_t *capacity, uint32_t need, size_t size) {
  if (need <= *capacity) return items;
  uint32_t next = *capacity ? *capacity : 64;
  while (next < need) {
    if (next > UINT32_MAX / 2) { s->failed = true; return items; }
    next *= 2;
  }
  if ((size_t)next > SIZE_MAX / size) { ssa_out_of_memory(s); return items; }
  void *grown = realloc(items, (size_t)next * size);
  if (!grown) { ssa_out_of_memory(s); return items; }
  *capacity = next;
  return grown;
}
static void *ssa_alloc_in(Ssa *s, SsaChunk **arena, size_t bytes, size_t align) {
  SsaChunk *chunk = *arena;
  size_t at = chunk ? (chunk->used + align - 1) & ~(align - 1) : 0;
  if (!chunk || at > chunk->size || chunk->size - at < bytes) {
    chunk = ssa_chunk(s, bytes);
    if (!chunk) return NULL;
    chunk->next = *arena;
    *arena = chunk;
    at = 0;
  }
  chunk->used = at + bytes;
  return (unsigned char *)chunk->bytes + at;
}
/* Arrays that live as long as the function. */
void *ssa_keep(Ssa *s, size_t bytes) { return ssa_alloc_in(s, &s->keep, bytes, 16); }
void *ssa_keep_zero(Ssa *s, size_t bytes) {
  void *items = ssa_keep(s, bytes);
  if (items) memset(items, 0, bytes);
  return items;
}
/* Scratch of the current pass. */
void *ssa_temp(Ssa *s, size_t bytes) { return ssa_alloc_in(s, &s->temp, bytes, 16); }
void *ssa_temp_zero(Ssa *s, size_t bytes) {
  void *items = ssa_temp(s, bytes);
  if (items) memset(items, 0, bytes);
  return items;
}
SsaMark ssa_mark(const Ssa *s) { return (SsaMark){s->temp, s->temp ? s->temp->used : 0}; }
void ssa_rewind(Ssa *s, SsaMark mark) {
  SsaChunk *extra = NULL;
  while (s->temp && s->temp != mark.chunk) {
    SsaChunk *chunk = s->temp;
    s->temp = chunk->next;
    chunk->next = extra;
    extra = chunk;
  }
  if (s->temp) s->temp->used = mark.used;
  ssa_chunks_release(s->pool, extra);
}
/* Moves items to room for at least `need` elements, extending in place when
   they end their chunk. Old storage stays in the arena until it is freed. */
static void *ssa_grow_in(Ssa *s, SsaChunk **arena, void *items, uint32_t *capacity, uint32_t need, size_t size) {
  if (need <= *capacity) return items;
  uint32_t next = *capacity ? *capacity : 64;
  while (next < need) {
    if (next > UINT32_MAX / 2) { s->failed = true; return items; }
    next *= 2;
  }
  size_t old_bytes = (size_t)*capacity * size, bytes = (size_t)next * size;
  SsaChunk *chunk = *arena;
  if (items && chunk && (unsigned char *)items + old_bytes == (unsigned char *)chunk->bytes + chunk->used &&
      chunk->size - chunk->used >= bytes - old_bytes) {
    chunk->used += bytes - old_bytes;
    *capacity = next;
    return items;
  }
  void *grown = ssa_alloc_in(s, arena, bytes, 16);
  if (!grown) return items;
  if (old_bytes) memcpy(grown, items, old_bytes);
  *capacity = next;
  return grown;
}
void *ssa_grow(Ssa *s, void *items, uint32_t *capacity, uint32_t need, size_t size) {
  return ssa_grow_in(s, &s->keep, items, capacity, need, size);
}
void *ssa_grow_temp(Ssa *s, void *items, uint32_t *capacity, uint32_t need, size_t size) {
  return ssa_grow_in(s, &s->temp, items, capacity, need, size);
}
/* Room for count 32-bit words for block value and predecessor lists and
   call argument lists: a function has thousands of short lists. */
uint32_t *ssa_words(Ssa *s, uint32_t count) {
  return ssa_alloc_in(s, &s->keep, (size_t)count * sizeof(uint32_t), sizeof(uint32_t));
}
/* Grows an arena list; the old storage stays in the arena until ssa_free. */
static void *ssa_grow_words(Ssa *s, void *items, uint32_t *capacity, uint32_t count, uint32_t need) {
  if (need <= *capacity) return items;
  uint32_t next = *capacity ? *capacity : 8;
  while (next < need) {
    if (next > UINT32_MAX / 4) { s->failed = true; return items; }
    next *= 2;
  }
  uint32_t *grown = ssa_words(s, next);
  if (!grown) return items;
  if (count) memcpy(grown, items, (size_t)count * sizeof(uint32_t));
  *capacity = next;
  return grown;
}
void ssa_push(Ssa *s, SsaList *list, uint32_t item) {
  list->items = ssa_grow_words(s, list->items, &list->capacity, list->count, list->count + 1);
  if (!s->failed) list->items[list->count++] = item;
}
uint32_t ssa_block(Ssa *s) {
  s->blocks = ssa_realloc_array(s, s->blocks, &s->block_capacity, s->block_count + 1, sizeof(SsaBlock));
  if (s->failed) return 0;
  SsaBlock *b = &s->blocks[s->block_count];
  memset(b, 0, sizeof(*b));
  ssa_block_init_values(b);
  b->control = b->control2 = b->control3 = b->control4 = -1;
  b->succ[0] = b->succ[1] = UINT32_MAX;
  b->loop_depth = s->loop_depth;
  b->unroll_scope = s->unroll_scope;
  s->cfg_dirty = true;
  return s->block_count++;
}
uint32_t ssa_value_pos(const Ssa *s, uint32_t id) {
  return id < s->value_pos_cap ? s->value_pos[id] : 0;
}
void ssa_set_value_pos(Ssa *s, uint32_t id, uint32_t pos) {
  if (!pos && id >= s->value_pos_cap) return;
  if (id >= s->value_pos_cap) {
    uint32_t old = s->value_pos_cap;
    uint32_t need = s->value_capacity > id + 1 ? s->value_capacity : id + 1;
    s->value_pos = ssa_grow(s, s->value_pos, &s->value_pos_cap, need, sizeof(uint32_t));
    if (s->failed) return;
    memset(s->value_pos + old, 0, (size_t)(s->value_pos_cap - old) * sizeof(uint32_t));
  }
  s->value_pos[id] = pos;
}
uint32_t ssa_check_origin(const Ssa *s, uint32_t id) {
  return id < s->val_check_origin_cap ? s->val_check_origin[id] : 0;
}
void ssa_set_check_origin(Ssa *s, uint32_t id, uint32_t origin) {
  if (!origin && id >= s->val_check_origin_cap) return;
  if (id >= s->val_check_origin_cap) {
    uint32_t old = s->val_check_origin_cap;
    uint32_t need = s->value_capacity > id + 1 ? s->value_capacity : id + 1;
    s->val_check_origin = ssa_grow(s, s->val_check_origin, &s->val_check_origin_cap, need, sizeof(uint32_t));
    if (s->failed) return;
    memset(s->val_check_origin + old, 0, (size_t)(s->val_check_origin_cap - old) * sizeof(uint32_t));
  }
  s->val_check_origin[id] = origin;
}
void ssa_ensure_uses(Ssa *s, uint32_t need) {
  if (need <= s->val_uses_cap) return;
  uint32_t old = s->val_uses_cap;
  uint32_t want = s->value_capacity > need ? s->value_capacity : need;
  s->val_uses = ssa_grow(s, s->val_uses, &s->val_uses_cap, want, sizeof(uint32_t));
  if (s->failed) return;
  memset(s->val_uses + old, 0, (size_t)(s->val_uses_cap - old) * sizeof(uint32_t));
}
bool ssa_init_alloc_arrays(Ssa *s) {
  uint32_t n = s->value_count ? s->value_count : 1;
  s->val_reg = ssa_keep(s, (size_t)n * sizeof(int8_t));
  s->val_slot = ssa_keep(s, (size_t)n * sizeof(int32_t));
  if (!s->val_reg || !s->val_slot) { ssa_out_of_memory(s); return false; }
  memset(s->val_reg, -1, (size_t)n * sizeof(int8_t));
  for (uint32_t i = 0; i < n; ++i) s->val_slot[i] = -1;
  s->val_alloc_cap = n;
  return true;
}
SsaExtra *ssa_ensure_extra(Ssa *s, SsaValue *v) {
  if (v->has_extra) return &s->extra[(uint32_t)v->aux32];
  s->extra = ssa_realloc_array(s, s->extra, &s->extra_capacity, s->extra_count + 1, sizeof(SsaExtra));
  if (s->failed) return NULL;
  uint32_t idx = s->extra_count++;
  s->extra[idx] = (SsaExtra){(int64_t)v->aux32, (int64_t)v->aux2_32, 0u, 0u};
  v->aux32 = (int32_t)idx;
  v->aux2_32 = 0;
  v->has_extra = 1;
  return &s->extra[idx];
}
void ssa_clone_extra(Ssa *s, uint32_t dst_id) {
  SsaValue *v = &s->values[dst_id];
  if (!v->has_extra) return;
  SsaExtra copy = s->extra[(uint32_t)v->aux32];
  s->extra = ssa_realloc_array(s, s->extra, &s->extra_capacity, s->extra_count + 1, sizeof(SsaExtra));
  if (s->failed) return;
  uint32_t idx = s->extra_count++;
  s->extra[idx] = copy;
  s->values[dst_id].aux32 = (int32_t)idx;
}
uint32_t ssa_deref_bytes(const Ssa *s, int32_t id) {
  return (id >= 0 && (uint32_t)id < s->deref_cap) ? s->deref_bytes[id] : 0;
}
static inline void ssa_set_deref_bytes(Ssa *s, uint32_t id, uint32_t bytes) {
  if (!bytes) return;
  if (id >= s->deref_cap) {
    uint32_t old = s->deref_cap;
    uint32_t need = s->value_capacity > id + 1 ? s->value_capacity : id + 1;
    s->deref_bytes = ssa_grow(s, s->deref_bytes, &s->deref_cap, need, sizeof(uint32_t));
    if (s->failed) return;
    memset(s->deref_bytes + old, 0, (size_t)(s->deref_cap - old) * sizeof(uint32_t));
  }
  s->deref_bytes[id] = bytes;
}
const SsaCallAbi *ssa_call_abi(const Ssa *s, uint32_t id) {
  return id < s->call_abi_cap ? &s->call_abi[id] : NULL;
}
static inline void ssa_set_call_abi(Ssa *s, uint32_t id, uint32_t expr, uint32_t groups, uint32_t group_count) {
  if (id >= s->call_abi_cap) {
    uint32_t old = s->call_abi_cap;
    uint32_t need = s->value_capacity > id + 1 ? s->value_capacity : id + 1;
    s->call_abi = ssa_grow(s, s->call_abi, &s->call_abi_cap, need, sizeof(SsaCallAbi));
    if (s->failed) return;
    memset(s->call_abi + old, 0, (size_t)(s->call_abi_cap - old) * sizeof(SsaCallAbi));
  }
  s->call_abi[id] = (SsaCallAbi){expr, groups, group_count};
}
int32_t ssa_value(Ssa *s, uint32_t block, SsaOp op, uint8_t cls, int32_t a, int32_t b, int32_t c, int64_t aux, int64_t aux2) {
  uint32_t old_cap = s->value_capacity;
  s->values = ssa_realloc_array(s, s->values, &s->value_capacity, s->value_count + 1, sizeof(SsaValue));
  if (s->failed) return 0;
  if (s->value_capacity != old_cap) {
    SsaValLink *links = realloc(s->val_links, (size_t)s->value_capacity * sizeof(SsaValLink));
    if (!links) { ssa_out_of_memory(s); return 0; }
    s->val_links = links;
  }
  uint32_t id = s->value_count;
  s->val_links[id] = (SsaValLink){-1, -1};
  SsaValue *v = &s->values[id];
  memset(v, 0, sizeof(*v));
  v->op = (uint8_t)op; v->cls = cls; v->a = a; v->b = b; v->c = c;
  if (aux >= INT32_MIN && aux <= INT32_MAX && aux2 >= INT32_MIN && aux2 <= INT32_MAX) {
    v->aux32 = (int32_t)aux;
    v->aux2_32 = (int32_t)aux2;
  } else {
    SsaExtra *ex = ssa_ensure_extra(s, v);
    if (ex) { ex->aux = aux; ex->aux2 = aux2; }
  }
  if (op == SO_COPY) ssa_note_copy(s, id);
  else if (op == SO_ZEROMEM || op == SO_FILLMEM) s->has_zeromem = true;
  if (s->check_origin) ssa_set_check_origin(s, id, s->check_origin);
  if (s->pos) ssa_set_value_pos(s, id, s->pos);
  v->block = block; v->scale = 1;
  v->effect = ssa_op_default_effect((uint8_t)op);
  return (int32_t)s->value_count++;
}
/* Appends a value to the current block. */
int32_t ssa_emit(Ssa *s, SsaOp op, uint8_t cls, int32_t a, int32_t b, int32_t c, int64_t aux, int64_t aux2) {
  int32_t v = ssa_value(s, s->current, op, cls, a, b, c, aux, aux2);
  if (!s->failed) ssa_block_append(s, s->current, (uint32_t)v);
  return v;
}
int32_t ssa_const(Ssa *s, uint64_t bits, uint8_t cls) {
  return ssa_emit(s, SO_CONST, cls, -1, -1, -1, (int64_t)bits, 0);
}
/* The copy records the type's alignment, which gives its widest field. */
void ssa_copy_aggregate(Ssa *s, int32_t destination, int32_t source, uint32_t size, uint32_t alignment) {
  int32_t copy = ssa_emit(s, SO_COPYMEM, SC_NONE, destination, source, -1, size, 0);
  if (!s->failed) s->values[copy].scale = alignment > 255 ? 255 : (uint8_t)alignment;
}
uint32_t ssa_list(Ssa *s, const int32_t *items, uint32_t count) {
  s->lists = ssa_realloc_array(s, s->lists, &s->list_capacity, s->list_count + count, sizeof(uint32_t));
  if (s->failed) return 0;
  uint32_t at = s->list_count;
  for (uint32_t i = 0; i < count; ++i) s->lists[at + i] = (uint32_t)items[i];
  s->list_count += count;
  return at;
}
void ssa_edge(Ssa *s, uint32_t from, uint32_t to) {
  SsaBlock *b = &s->blocks[from];
  if (b->succ[0] == UINT32_MAX) b->succ[0] = to; else b->succ[1] = to;
  ssa_push(s, &s->blocks[to].preds, from);
}
/* Ends the current block with a jump. */
void ssa_jump(Ssa *s, uint32_t to) {
  if (s->current == UINT32_MAX) return;
  s->blocks[s->current].kind = SB_PLAIN;
  ssa_edge(s, s->current, to);
  s->current = UINT32_MAX;
}
void ssa_branch(Ssa *s, int32_t condition, uint32_t yes, uint32_t no) {
  if (s->current == UINT32_MAX) return;
  SsaBlock *b = &s->blocks[s->current];
  b->kind = SB_IF; b->control = condition;
  ssa_edge(s, s->current, yes);
  ssa_edge(s, s->current, no);
  s->current = UINT32_MAX;
}

/* Variable definitions: key = variable << 32 | block. */
static uint64_t ssa_hash(uint64_t key) { key ^= key >> 31; key *= UINT64_C(0x9e3779b97f4a7c15); return key ^ key >> 29; }
static void ssa_define(Ssa *s, uint32_t variable, uint32_t block, int32_t value) {
  if (2 * (s->def_count + 1) > s->def_capacity) {
    uint32_t capacity = s->def_capacity ? 2 * s->def_capacity : 1024;
    SsaDef *grown = ssa_temp(s, (size_t)capacity * sizeof(*grown));
    if (!grown) { ssa_out_of_memory(s); return; }
    for (uint32_t i = 0; i < capacity; ++i) grown[i].key = UINT64_MAX;
    for (uint32_t i = 0; i < s->def_capacity; ++i) {
      if (s->defs[i].key == UINT64_MAX) continue;
      uint32_t j = (uint32_t)ssa_hash(s->defs[i].key) & (capacity - 1);
      while (grown[j].key != UINT64_MAX) j = (j + 1) & (capacity - 1);
      grown[j] = s->defs[i];
    }
    s->defs = grown; s->def_capacity = capacity;
  }
  uint64_t key = (uint64_t)variable << 32 | block;
  uint32_t j = (uint32_t)ssa_hash(key) & (s->def_capacity - 1);
  while (s->defs[j].key != UINT64_MAX && s->defs[j].key != key) j = (j + 1) & (s->def_capacity - 1);
  if (s->defs[j].key == UINT64_MAX) { s->defs[j].key = key; ++s->def_count; }
  s->defs[j].value = value;
}
static void ssa_debug_bind(Ssa *s, uint32_t variable, uint32_t block, int32_t value, bool is_phi) {
  if (!s->ctx->dwarf || s->ctx->debug_mode || value < 0) return;
  if (variable >= 2 * s->f->local_count) return;
  uint32_t local = variable >> 1;
  if (s->memory_local[local] && s->alias[local] < 0) return;
  uint32_t anchor = UINT32_MAX;
  if (!is_phi) {
    if ((uint32_t)value < s->value_count && s->values[value].op == SO_PARAM) {
      anchor = UINT32_MAX;
      is_phi = true;
    } else if ((uint32_t)value < s->value_count && s->values[value].block == block &&
               s->values[value].op != SO_CONST && s->values[value].op != SO_FRAME &&
               s->values[value].op != SO_PHI) {
      anchor = (uint32_t)value;
    } else {
      if (s->blocks[block].last_val >= 0) anchor = (uint32_t)s->blocks[block].last_val;
    }
  }
  s->debug_binds = ssa_grow(s, s->debug_binds, &s->debug_bind_capacity,
                            s->debug_bind_count + 1, sizeof(*s->debug_binds));
  if (s->failed) return;
  s->debug_binds[s->debug_bind_count++] = (SsaDebugBind){
    .block = block, .anchor = anchor, .local = local,
    .part = (uint8_t)(variable & 1u), .is_phi = (uint8_t)is_phi, .value = value
  };
}
static bool ssa_defined(Ssa *s, uint32_t variable, uint32_t block, int32_t *value) {
  if (!s->def_capacity) return false;
  uint64_t key = (uint64_t)variable << 32 | block;
  uint32_t j = (uint32_t)ssa_hash(key) & (s->def_capacity - 1);
  while (s->defs[j].key != UINT64_MAX) {
    if (s->defs[j].key == key) { *value = s->defs[j].value; return true; }
    j = (j + 1) & (s->def_capacity - 1);
  }
  return false;
}
/* Follows copies left by removed phis. */
int32_t ssa_resolve(Ssa *s, int32_t v) {
  while (v >= 0 && s->values[v].op == SO_COPY) v = s->values[v].a;
  return v;
}
int32_t ssa_read(Ssa *s, uint32_t variable, uint32_t block, uint8_t cls);
int32_t ssa_new_phi(Ssa *s, uint32_t block, uint8_t cls) {
  int32_t phi = ssa_value(s, block, SO_PHI, cls, -1, -1, -1, 0, 0);
  if (s->failed) return 0;
  /* Phis lead their block. */
  ssa_block_prepend(s, block, (uint32_t)phi);
  return phi;
}
static int32_t ssa_phi_operands(Ssa *s, uint32_t variable, int32_t phi) {
  SsaBlock *b = &s->blocks[s->values[phi].block];
  uint32_t count = b->preds.count;
  int32_t stack[64] = {0}, *items = count <= 64 ? stack : ssa_temp(s, count * sizeof(int32_t));
  if (!items) { ssa_out_of_memory(s); return phi; }
  for (uint32_t i = 0; i < count; ++i)
    items[i] = ssa_read(s, variable, s->blocks[s->values[phi].block].preds.items[i], s->values[phi].cls);
  ssa_set_val_list(s, &s->values[phi], ssa_list(s, items, count));
  ssa_set_val_count(s, &s->values[phi], count);
  /* A phi whose operands are all one value (or itself) is that value. */
  int32_t same = -1;
  for (uint32_t i = 0; i < count; ++i) {
    int32_t op = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, &s->values[phi]) + i]);
    if (op == phi || op == same) continue;
    if (same >= 0) return phi;
    same = op;
  }
  if (same < 0) { SSA_GIVE_UP(s); return phi; } /* read before any definition */
  s->values[phi].op = SO_COPY; s->values[phi].a = same; ssa_set_val_count(s, &s->values[phi], 0);
  ssa_note_copy(s, (uint32_t)phi);
  return same;
}
int32_t ssa_load(Ssa *s, int32_t base, int32_t index, unsigned scale, int64_t offset, int64_t type);
int32_t ssa_store(Ssa *s, int32_t base, int32_t index, unsigned scale, int64_t offset, int64_t type, int32_t value);
uint32_t ssa_reserve(Ssa *s, uint32_t size, uint32_t alignment);
int32_t ssa_frame(Ssa *s, uint32_t offset);
static uint32_t ssa_debug_var_slot(Ssa *s, uint32_t variable) {
  if (variable >= s->debug_var_cap) {
    uint32_t cap = s->debug_var_cap ? s->debug_var_cap : 32;
    while (cap <= variable) cap *= 2;
    uint32_t *grown = ssa_temp_zero(s, (size_t)cap * sizeof(*grown));
    if (!grown) { ssa_out_of_memory(s); return 0; }
    if (s->debug_var_slots) memcpy(grown, s->debug_var_slots, (size_t)s->debug_var_cap * sizeof(*grown));
    s->debug_var_slots = grown;
    s->debug_var_cap = cap;
  }
  if (!s->debug_var_slots[variable]) s->debug_var_slots[variable] = ssa_reserve(s, 8, 8);
  return s->debug_var_slots[variable];
}
int32_t ssa_read(Ssa *s, uint32_t variable, uint32_t block, uint8_t cls) {
  int32_t value;
  if (s->failed) return 0;
  if (s->ctx->debug_mode) {
    (void)block;
    if (s->unsupported || s->current == UINT32_MAX) return 0;
    if (variable >= s->debug_var_cap || !s->debug_var_slots[variable]) { SSA_GIVE_UP(s); return 0; }
    int64_t mem = cls == SC_F32 ? SSA_MEM(32, 0, 1) : cls == SC_F64 ? SSA_MEM(64, 0, 1) : SSA_MEM(64, 0, 0);
    return ssa_load(s, ssa_frame(s, s->debug_var_slots[variable]), -1, 1, 0, mem);
  }
  if (ssa_defined(s, variable, block, &value)) return ssa_resolve(s, value);
  SsaBlock *b = &s->blocks[block];
  if (!b->sealed) {
    value = ssa_new_phi(s, block, cls);
    ssa_debug_bind(s, variable, block, value, true);
    s->pending = ssa_grow_temp(s, s->pending, &s->pending_capacity, s->pending_count + 1, sizeof(SsaPending));
    if (s->failed) return 0;
    s->pending[s->pending_count++] = (SsaPending){block, variable, (uint32_t)value};
  } else if (b->preds.count == 1) {
    value = ssa_read(s, variable, b->preds.items[0], cls);
  } else if (!b->preds.count) {
    SSA_GIVE_UP(s); return 0;
  } else {
    value = ssa_new_phi(s, block, cls);
    ssa_define(s, variable, block, value);
    value = ssa_phi_operands(s, variable, value);
    ssa_debug_bind(s, variable, block, value, true);
  }
  ssa_define(s, variable, block, value);
  return value;
}
void ssa_seal(Ssa *s, uint32_t block) {
  SsaBlock *b = &s->blocks[block];
  if (b->sealed) return;
  b->sealed = true;
  if (s->ctx->debug_mode) return;
  for (uint32_t i = 0; i < s->pending_count; ++i) {
    if (s->pending[i].block != block) continue;
    SsaPending p = s->pending[i];
    s->pending[i--] = s->pending[--s->pending_count];
    ssa_phi_operands(s, p.variable, (int32_t)p.phi);
  }
}
void ssa_write(Ssa *s, uint32_t variable, int32_t value) {
  if (s->current == UINT32_MAX || s->failed || s->unsupported) return;
  if (s->ctx->debug_mode) {
    uint32_t off = ssa_debug_var_slot(s, variable);
    if (s->failed || s->unsupported) return;
    uint8_t cls = s->values[value].cls;
    int64_t mem = cls == SC_F32 ? SSA_MEM(32, 0, 1) : cls == SC_F64 ? SSA_MEM(64, 0, 1) : SSA_MEM(64, 0, 0);
    ssa_store(s, ssa_frame(s, off), -1, 1, 0, mem, value);
    return;
  }
  ssa_define(s, variable, s->current, value);
  ssa_debug_bind(s, variable, s->current, value, false);
}
void ssa_free(Ssa *s) {
  SsaPool *pool = s->pool;
  if (pool && s->values && !pool->values && (size_t)s->value_capacity * sizeof(SsaValue) <= SSA_POOL_ARRAY_LIMIT) {
    pool->values = s->values; pool->val_links = s->val_links; pool->value_cap = s->value_capacity;
  } else { free(s->values); free(s->val_links); }
  if (pool && s->extra && !pool->extra && (size_t)s->extra_capacity * sizeof(SsaExtra) <= SSA_POOL_ARRAY_LIMIT) {
    pool->extra = s->extra; pool->extra_cap = s->extra_capacity;
  } else free(s->extra);
  if (pool && s->blocks && !pool->blocks && (size_t)s->block_capacity * sizeof(SsaBlock) <= SSA_POOL_ARRAY_LIMIT) {
    pool->blocks = s->blocks; pool->block_cap = s->block_capacity;
  } else free(s->blocks);
  if (pool && s->lists && !pool->lists && (size_t)s->list_capacity * sizeof(uint32_t) <= SSA_POOL_ARRAY_LIMIT) {
    pool->lists = s->lists; pool->list_cap = s->list_capacity;
  } else free(s->lists);
  s->values = NULL; s->val_links = NULL; s->value_capacity = 0;
  s->extra = NULL; s->extra_capacity = 0; s->extra_count = 0;
  s->blocks = NULL; s->block_capacity = 0;
  s->lists = NULL; s->list_capacity = 0;
  ssa_chunks_release(pool, s->keep);
  ssa_chunks_release(pool, s->temp);
  s->keep = s->temp = NULL;
}

/* ---- Building ---- */

uint8_t ssa_class(DynType type) {
  return type == DYN_TYPE_F64 ? SC_F64 : type == DYN_TYPE_F32 ? SC_F32 : SC_INT;
}
int64_t ssa_memory_type(const DynIrProgram *ir, DynType type) {
  type = storage_type(ir, type);
  unsigned bits = memory_bits(type);
  return SSA_MEM(bits == 1 ? 8 : bits, signed_scalar(type), float_type(type));
}
/* Integer values stay normalized: sign- or zero-extended from their width. */
int32_t ssa_normalize(Ssa *s, int32_t v, DynType type) {
  if (payload_enum(s->ir, type) || float_type(type)) return v;
  type = storage_type(s->ir, type);
  unsigned bits = dyn_type_is_pointer(type) || dyn_type_is_function(type) || type == DYN_TYPE_RAWPTR || type == DYN_TYPE_CSTR
                    ? backend_pointer_bits : integer_bits(type);
  if (bits >= 64) return v;
  return ssa_emit(s, SO_EXT, SC_INT, v, -1, -1, bits, signed_scalar(type));
}
int32_t ssa_compare(Ssa *s, int32_t a, int32_t b, Cond cond);
static void ssa_run_defers(Ssa *s, unsigned base);
static int32_t ssa_checked(Ssa *s, SsaOp op, int32_t a, int32_t b, bool sign);
void ssa_check(Ssa *s, int32_t a, int32_t b, Cond holds, unsigned kind) {
  int32_t v = ssa_emit(s, SO_CHECK, SC_NONE, a, b, -1, kind, 0);
  if (!s->failed) s->values[v].cond = (uint8_t)holds;
}
int32_t ssa_compare(Ssa *s, int32_t a, int32_t b, Cond cond) {
  int32_t v = ssa_emit(s, SO_CMP, SC_INT, a, b, -1, 0, 0);
  if (!s->failed) s->values[v].cond = (uint8_t)cond;
  return v;
}
int32_t ssa_load(Ssa *s, int32_t base, int32_t index, unsigned scale, int64_t offset, int64_t type) {
  uint8_t cls = type >> 9 & 1 ? ((type & 0xff) == 32 ? SC_F32 : SC_F64) : SC_INT;
  int32_t v = ssa_emit(s, SO_LOAD, cls, base, index, -1, offset, type);
  if (!s->failed) s->values[v].scale = (uint8_t)scale;
  return v;
}
int32_t ssa_store(Ssa *s, int32_t base, int32_t index, unsigned scale, int64_t offset, int64_t type, int32_t value) {
  int32_t v = ssa_emit(s, SO_STORE, SC_NONE, base, index, value, offset, type);
  if (!s->failed) s->values[v].scale = (uint8_t)scale;
  return v;
}
static int32_t ssa_add_offset(Ssa *s, int32_t base, int64_t offset) {
  if (!offset) return base;
  if (offset != (int32_t)offset)
    return ssa_emit(s, SO_ADD, SC_INT, base, ssa_const(s, (uint64_t)offset, SC_INT), -1, 0, 0);
  return ssa_emit(s, SO_LEA, SC_INT, base, -1, -1, offset, 0);
}
/* Fresh frame memory below FP. */
uint32_t ssa_reserve(Ssa *s, uint32_t size, uint32_t alignment) {
  if (alignment < 8) alignment = 8;
  if (size > MAX_AGGREGATE || s->frame > MAX_AGGREGATE) { SSA_GIVE_UP(s); return 0; }
  uint64_t frame = ((uint64_t)s->frame + size + alignment - 1) / alignment * alignment;
  if (frame > MAX_AGGREGATE) { SSA_GIVE_UP(s); return 0; }
  s->frame = (uint32_t)frame;
  s->regions = ssa_grow(s, s->regions, &s->region_capacity, s->region_count + 1, sizeof(SsaRegion));
  if (!s->failed) s->regions[s->region_count++] = (SsaRegion){0u - s->frame, size, alignment, 0};
  return 0u - s->frame;
}
int32_t ssa_frame(Ssa *s, uint32_t offset) {
  return ssa_emit(s, SO_FRAME, SC_INT, -1, -1, -1, (int32_t)offset, 0);
}
int32_t ssa_symbol(Ssa *s, unsigned symbol, int kind, int64_t offset) {
  return ssa_emit(s, SO_SYMBOL, SC_INT, -1, -1, (int32_t)offset, symbol, kind);
}
int32_t ssa_global_symbol(Ssa *s, uint64_t g) {
  int32_t v = ssa_symbol(s, s->ctx->global_symbols[g], s->ctx->global_tls[g] ? SYM_TLS : SYM_GLOBAL, 0);
  if (!s->failed && !s->ir->globals[g].foreign && !s->ctx->global_tls[g]) s->values[v].defined_global = 1;
  return v;
}
/* --profile-generate: counter (1-based; 0 counts nothing) += 1. */
static void ssa_profile_count(Ssa *s, uint32_t counter) {
  if (!counter || s->current == UINT32_MAX || s->failed) return;
  int32_t address = ssa_symbol(s, s->ctx->profile_symbol, SYM_LOCAL, 8 * (int64_t)(counter - 1));
  int32_t value = ssa_load(s, address, -1, 1, 0, SSA_MEM(64, 0, 0));
  ssa_store(s, address, -1, 1, 0, SSA_MEM(64, 0, 0), ssa_emit(s, SO_ADD, SC_INT, value, ssa_const(s, 1, SC_INT), -1, 0, 0));
}
static uint32_t ssa_profile_point(const Ssa *s, const DynIrStmt *st) {
  return s->ctx->profile_point ? s->ctx->profile_point[st - s->ir->statements] : 0;
}
bool ssa_local_index(Ssa *s, uint64_t id, uint32_t *local) {
  if (id < s->f->local_start || id - s->f->local_start >= s->f->local_count) { SSA_GIVE_UP(s); return false; }
  *local = (uint32_t)(id - s->f->local_start);
  return true;
}
/* Pointer checks of checked_address: non-nil, then aligned for the pointee. */
static void ssa_checked_address(Ssa *s, int32_t pointer, DynType pointee) {
  uint32_t size, alignment;
  if (!layout(s->ir, pointee, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
  if (pointer >= 0 && s->values[pointer].element_address &&
      alignment <= (1u << s->values[pointer].element_align))
    return;
  ssa_check(s, pointer, ssa_const(s, 0, SC_INT), CC_NE, GUARD_NONNULL);
  if (alignment > 1) {
    int32_t low = ssa_emit(s, SO_AND, SC_INT, pointer, ssa_const(s, alignment - 1, SC_INT), -1, 0, 0);
    ssa_check(s, low, ssa_const(s, 0, SC_INT), CC_E, GUARD_ALIGNED);
  }
}
int32_t ssa_expr(Ssa *s, DynExprId id, int32_t *second, unsigned depth);
static int32_t ssa_address(Ssa *s, DynExprId id, unsigned depth);
void ssa_initialize(Ssa *s, int32_t destination, DynType type, DynExprId value, unsigned depth);
/* An index masked to its width, as index_expression does. */
static int32_t ssa_index(Ssa *s, DynExprId id, unsigned depth) {
  int32_t v = ssa_expr(s, id, NULL, depth);
  unsigned bits = integer_bits(s->ir->expressions[id].type);
  if (bits < 64) v = ssa_emit(s, SO_EXT, SC_INT, v, -1, -1, bits, 0);
  return v;
}
/* base + index * size, with x86 scaling when size allows it. */
static int32_t ssa_element(Ssa *s, int32_t base, int32_t index, uint32_t size) {
  if (size == 1 || size == 2 || size == 4 || size == 8) {
    int32_t v = ssa_emit(s, SO_LEA, SC_INT, base, index, -1, 0, 0);
    if (!s->failed) s->values[v].scale = (uint8_t)size;
    return v;
  }
  int32_t scaled = ssa_emit(s, SO_MUL, SC_INT, index, ssa_const(s, size, SC_INT), -1, 0, 0);
  return ssa_emit(s, SO_LEA, SC_INT, base, scaled, -1, 0, 0);
}
/* Address of a local kept in memory or reached through a pointer binding. */
static bool ssa_in_memory(Ssa *s, uint32_t local) { return s->alias[local] >= 0 || s->memory_local[local]; }
int32_t ssa_local_address(Ssa *s, uint32_t local) {
  return s->alias[local] >= 0 ? s->alias[local] : ssa_frame(s, s->local_offset[local]);
}
static int32_t ssa_address_value(Ssa *, DynExprId, unsigned);
static int32_t ssa_address(Ssa *s, DynExprId id, unsigned depth) {
  uint32_t saved_origin = s->check_origin;
  if (id < s->ir->expression_count && s->ir->expressions[id].check_origin) s->check_origin = s->ir->expressions[id].check_origin;
  int32_t result = ssa_address_value(s, id, depth);
  s->check_origin = saved_origin;
  return result;
}
static int32_t ssa_address_value(Ssa *s, DynExprId id, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (s->unsupported || s->failed || id >= ir->expression_count || depth > MAX_DEPTH) { SSA_GIVE_UP(s); return 0; }
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t local;
    if (!ssa_local_index(s, e->integer, &local)) return 0;
    if (!ssa_in_memory(s, local)) { SSA_GIVE_UP(s); return 0; }
    return ssa_local_address(s, local);
  }
  if (e->kind == DYN_EXPR_GLOBAL) {
    if (e->integer >= ir->global_count || !s->ctx->global_symbols[e->integer]) { SSA_GIVE_UP(s); return 0; }
    return ssa_global_symbol(s, e->integer);
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF) {
    if (dyn_type_is_function(e->type)) { SSA_GIVE_UP(s); return 0; }
    int32_t pointer = ssa_expr(s, e->left, NULL, depth + 1);
    if (!e->boolean) ssa_checked_address(s, pointer, e->type);
    return pointer;
  }
  if (e->kind == DYN_EXPR_FIELD) {
    if (e->left >= ir->expression_count) { SSA_GIVE_UP(s); return 0; }
    DynType type = ir->expressions[e->left].type;
    int32_t base;
    if (dyn_type_is_pointer(type)) {
      if (type - DYN_TYPE_POINTER_BASE >= ir->pointer_count) { SSA_GIVE_UP(s); return 0; }
      base = ssa_expr(s, e->left, NULL, depth + 1);
      type = ir->pointers[type - DYN_TYPE_POINTER_BASE].pointee;
      ssa_checked_address(s, base, type);
    } else base = ssa_address(s, e->left, depth + 1);
    uint32_t offset;
    if (!field_offset(ir, type, (uint32_t)e->integer, &offset)) { SSA_GIVE_UP(s); return 0; }
    return ssa_add_offset(s, base, offset);
  }
  if (e->kind == DYN_EXPR_INDEX) {
    if (e->left >= ir->expression_count || e->right >= ir->expression_count) { SSA_GIVE_UP(s); return 0; }
    DynType type = ir->expressions[e->left].type;
    bool simd = dyn_type_is_simd(type);
    bool array = dyn_type_is_array(type) || simd;
    uint32_t size, alignment;
    if ((!array && !descriptor(type)) || (!simd && array && type - DYN_TYPE_ARRAY_BASE >= ir->array_count) ||
        type == DYN_TYPE_ANY || !layout(ir, e->type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return 0; }
    int32_t index = ssa_index(s, e->right, depth + 1), base, length;
    if (array) {
      base = ssa_address(s, e->left, depth + 1);
      length = ssa_const(s, simd ? dyn_simd_lanes(type) : ir->arrays[type - DYN_TYPE_ARRAY_BASE].length, SC_INT);
    } else base = ssa_expr(s, e->left, &length, depth + 1);
    /* A proven index (IR range proofs, text case dispatch) needs no check. */
    if (!e->boolean) ssa_check(s, index, length, CC_B, GUARD_INDEX);
    if (!s->failed && base >= 0 && length >= 0 && size > 0) {
      bool dup = false;
      for (uint32_t bi = 0; bi < s->slice_bound_count; ++bi) {
        if (s->slice_bounds[bi].base == base && s->slice_bounds[bi].length == length &&
            s->slice_bounds[bi].stride == size) { dup = true; break; }
      }
      if (!dup && s->slice_bound_count < 32) {
        s->slice_bounds[s->slice_bound_count].base = base;
        s->slice_bounds[s->slice_bound_count].length = length;
        s->slice_bounds[s->slice_bound_count].stride = size;
        ++s->slice_bound_count;
      }
    }
    return ssa_element(s, base, index, size);
  }
  /* Aggregate rvalues (calls, literals) already evaluate to an address. */
  if (aggregate(ir, e->type)) return ssa_expr(s, id, NULL, depth + 1);
  SSA_GIVE_UP(s);
  return 0;
}
/* Frame memory aligned past the ABI stack alignment (16 on 64-bit, 8 on 32-bit)
   over-allocates by (alignment - 1) and aligns the runtime pointer so function
   prologues and unwind tables stay fixed. */
static uint32_t ssa_stack_align(const Ssa *s) {
  return (s->ctx->rv32 || s->ctx->t32) ? 8u : 16u;
}
static int32_t ssa_aligned_frame(Ssa *s, uint32_t size, uint32_t alignment) {
  uint32_t sz = size ? size : 1;
  uint32_t stack_align = ssa_stack_align(s);
  if (alignment <= stack_align)
    return ssa_frame(s, ssa_reserve(s, sz, alignment));
  if (sz > MAX_AGGREGATE || alignment - 1 > MAX_AGGREGATE - sz) { SSA_GIVE_UP(s); return 0; }
  uint32_t raw = ssa_reserve(s, sz + alignment - 1, stack_align);
  int32_t p = ssa_frame(s, raw);
  int32_t q = ssa_emit(s, SO_ADD, SC_INT, p, ssa_const(s, alignment - 1, SC_INT), -1, 0, 0);
  return ssa_emit(s, SO_AND, SC_INT, q, ssa_const(s, ~(uint64_t)(alignment - 1), SC_INT), -1, 0, 0);
}
/* A temporary holding an aggregate value; returns its address. */
int32_t ssa_temporary(Ssa *s, DynType type) {
  uint32_t size, alignment;
  if (!layout(s->ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return 0; }
  return ssa_aligned_frame(s, size, alignment);
}
static int32_t ssa_binary(Ssa *s, const DynIrExpr *e, int32_t left, int32_t right);
/* Dyn packs are an ordinary const slice parameter, outside param_count. */
bool ssa_packed_type(const DynIrProgram *ir, const DynIrFunction *f) {
  return !f->foreign && !f->generic && !f->is_main &&
         dyn_type_is_slice(f->variadic_type) &&
         f->variadic_type - DYN_TYPE_SLICE_BASE < ir->slice_count &&
         ir->slices[f->variadic_type - DYN_TYPE_SLICE_BASE].is_const &&
         abi_supported(ir, f->variadic_type);
}
static int32_t ssa_call(Ssa *s, const DynIrExpr *e, int32_t *second, unsigned depth, int32_t destination);
/* any retains its 64-bit tag and pointer at byte 8 on every target.
   String/slice fields instead follow the target pointer width. */
static unsigned ssa_descriptor_bits(DynType type, unsigned field) {
  if (int128_type(type)) return 64;
  return type == DYN_TYPE_ANY && !field ? 64 : backend_pointer_bits;
}
static unsigned ssa_descriptor_offset(DynType type, unsigned field) {
  if (int128_type(type)) return field ? 8 : 0;
  return field ? (type == DYN_TYPE_ANY ? 8 : backend_pointer_bits / 8) : 0;
}
static uint8_t ssa_tbaa_for_type(const DynIrProgram *ir, DynType type) {
  type = storage_type(ir, type);
  if (type == DYN_TYPE_BOOL) return TBAA_BOOL;
  if (type == DYN_TYPE_I16 || type == DYN_TYPE_U16) return TBAA_I16;
  if (type == DYN_TYPE_I32 || type == DYN_TYPE_U32) return TBAA_I32;
  if (type == DYN_TYPE_I64 || type == DYN_TYPE_U64 || type == DYN_TYPE_ISIZE || type == DYN_TYPE_USIZE) return TBAA_I64;
  if (type == DYN_TYPE_F32) return TBAA_F32;
  if (type == DYN_TYPE_F64) return TBAA_F64;
  if (dyn_type_is_pointer(type) || dyn_type_is_function(type)) return TBAA_PTR;
  return TBAA_ANY;
}
static bool ssa_type_disables_tbaa(const DynIrProgram *ir, DynType type) {
  if (type == DYN_TYPE_RAWPTR || type == DYN_TYPE_ANY) return true;
  if (dyn_type_is_struct(type) && type - DYN_TYPE_STRUCT_BASE < ir->struct_count &&
      ir->structs[type - DYN_TYPE_STRUCT_BASE].is_union)
    return true;
  if (dyn_type_is_pointer(type) && type - DYN_TYPE_POINTER_BASE < ir->pointer_count) {
    DynType p = ir->pointers[type - DYN_TYPE_POINTER_BASE].pointee;
    if (p == DYN_TYPE_RAWPTR || p == DYN_TYPE_ANY ||
        (dyn_type_is_struct(p) && p - DYN_TYPE_STRUCT_BASE < ir->struct_count &&
         ir->structs[p - DYN_TYPE_STRUCT_BASE].is_union))
      return true;
  }
  return false;
}
static int32_t ssa_descriptor_load(Ssa *s, int32_t address, DynType type, unsigned field) {
  int32_t v = ssa_load(s, address, -1, 1, ssa_descriptor_offset(type, field),
                       SSA_MEM(ssa_descriptor_bits(type, field), 0, 0));
  if (!s->failed && (type == DYN_TYPE_STRING || dyn_type_is_slice(type)))
    s->values[v].tbaa = field ? TBAA_SLICE_LEN : TBAA_SLICE_PTR;
  return v;
}
static void ssa_descriptor_store(Ssa *s, int32_t address, DynType type, unsigned field, int32_t value) {
  int32_t v = ssa_store(s, address, -1, 1, ssa_descriptor_offset(type, field),
                        SSA_MEM(ssa_descriptor_bits(type, field), 0, 0), value);
  if (!s->failed && (type == DYN_TYPE_STRING || dyn_type_is_slice(type)))
    s->values[v].tbaa = field ? TBAA_SLICE_LEN : TBAA_SLICE_PTR;
}
/* Value of a scalar local, global, field or element in memory. */
static int32_t ssa_load_value(Ssa *s, int32_t address, DynType type, int32_t *second) {
  if (pair_value(type)) {
    int32_t data = ssa_descriptor_load(s, address, type, 0);
    int32_t length = ssa_descriptor_load(s, address, type, 1);
    if (second) *second = length;
    return data;
  }
  if (aggregate(s->ir, type)) return address;
  if (!scalar(s->ir, type)) { SSA_GIVE_UP(s); return 0; }
  int32_t v = ssa_load(s, address, -1, 1, 0, ssa_memory_type(s->ir, type));
  if (!s->failed) s->values[v].tbaa = ssa_tbaa_for_type(s->ir, type);
  if (storage_type(s->ir, type) == DYN_TYPE_BOOL) v = ssa_normalize(s, v, DYN_TYPE_BOOL);
  return v;
}
void ssa_store_value(Ssa *s, int32_t address, DynType type, int32_t value, int32_t second) {
  if (pair_value(type)) {
    ssa_descriptor_store(s, address, type, 0, value);
    ssa_descriptor_store(s, address, type, 1, second);
    return;
  }
  if (aggregate(s->ir, type)) {
    uint32_t size, alignment;
    if (!layout(s->ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    ssa_copy_aggregate(s, address, value, size, alignment);
    return;
  }
  int32_t st = ssa_store(s, address, -1, 1, 0, ssa_memory_type(s->ir, type), value);
  if (!s->failed) s->values[st].tbaa = ssa_tbaa_for_type(s->ir, type);
}
/* In-range values convert directly; the cold paths give the clamped result. */
static int32_t ssa_saturating_float_to_int(Ssa *s, int32_t value, DynType to) {
  uint8_t cls = s->values[value].cls;
  bool f32 = cls == SC_F32;
  uint32_t high = ssa_block(s), convert = ssa_block(s), outside = ssa_block(s);
  uint32_t above = ssa_block(s), join = ssa_block(s);
  if (s->failed) return 0;
  uint32_t variable = s->variable_count + s->hidden_variables++;
  int32_t low_bound = ssa_const(s, float_cast_low(f32, to), cls);
  int32_t fits = ssa_emit(s, SO_FCMP, SC_INT, value, low_bound, -1, DYN_OP_GE - DYN_OP_EQ, 0);
  ssa_branch(s, fits, high, outside);
  ssa_seal(s, high);
  s->current = high;
  int32_t high_bound = ssa_const(s, float_cast_high(f32, to), cls);
  fits = ssa_emit(s, SO_FCMP, SC_INT, value, high_bound, -1, DYN_OP_LT - DYN_OP_EQ, 0);
  ssa_branch(s, fits, convert, outside);
  ssa_seal(s, convert);
  ssa_seal(s, outside);
  s->current = convert;
  ssa_write(s, variable, ssa_emit(s, SO_FTOI, SC_INT, value, -1, -1, !signed_scalar(to) && integer_bits(to) == 64, 0));
  ssa_jump(s, join);
  s->current = outside;
  int32_t zero = ssa_const(s, 0, cls);
  int32_t negative = ssa_emit(s, SO_FCMP, SC_INT, value, zero, -1, DYN_OP_LT - DYN_OP_EQ, 0);
  ssa_write(s, variable, ssa_const(s, integer_minimum(to), SC_INT));
  ssa_branch(s, negative, join, above);
  ssa_seal(s, above);
  s->current = above;
  /* NaN is the only value unequal to itself; it converts to zero. */
  int32_t number = ssa_emit(s, SO_FCMP, SC_INT, value, value, -1, 0, 0);
  int32_t largest = ssa_const(s, integer_maximum(to), SC_INT);
  int32_t mask = ssa_emit(s, SO_NEG, SC_INT, number, -1, -1, 0, 0);
  ssa_write(s, variable, ssa_emit(s, SO_AND, SC_INT, largest, mask, -1, 0, 0));
  ssa_jump(s, join);
  ssa_seal(s, join);
  s->current = join;
  return ssa_read(s, variable, join, SC_INT);
}
static int32_t ssa_cast(Ssa *s, const DynIrExpr *e, int32_t *second, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (e->left >= ir->expression_count) { SSA_GIVE_UP(s); return 0; }
  DynType from = storage_type(ir, ir->expressions[e->left].type);
  if (int128_type(e->type) || int128_type(from)) {
    if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return 0; }
    if (int128_type(from) && int128_type(e->type))
      return ssa_expr(s, e->left, second, depth + 1);
    if (int128_type(from)) {
      int32_t hi = -1;
      int32_t lo = ssa_expr(s, e->left, &hi, depth + 1);
      if (float_type(e->type))
        return ssa_i128_to_float(s, from, e->type, lo, hi);
      if (integer_type(e->type) || dyn_type_is_pointer(e->type) || dyn_type_is_function(e->type) || e->type == DYN_TYPE_RAWPTR || e->type == DYN_TYPE_CSTR ||
          (dyn_type_is_enum(e->type) && !payload_enum(ir, e->type)))
        return ssa_normalize(s, lo, e->type);
      SSA_GIVE_UP(s); return 0;
    }
    int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
    if (float_type(from))
      return ssa_float_to_i128(s, from, e->type, v, second);
    if (integer_type(from) || dyn_type_is_pointer(from) || dyn_type_is_function(from) || from == DYN_TYPE_RAWPTR || from == DYN_TYPE_CSTR) {
      int32_t hi = (integer_type(from) && signed_scalar(from))
                       ? ssa_emit(s, SO_SAR, SC_INT, v, ssa_const(s, 63, SC_INT), -1, 0, 0)
                       : ssa_const(s, 0, SC_INT);
      if (second) *second = hi;
      return v;
    }
    SSA_GIVE_UP(s); return 0;
  }
  if (dyn_type_is_enum(e->type)) {
    if (payload_enum(ir, e->type) || !integer_type(from)) { SSA_GIVE_UP(s); return 0; }
    int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
    return ssa_normalize(s, v, e->type);
  }
  bool from_pointer = dyn_type_is_pointer(from) || dyn_type_is_function(from) || from == DYN_TYPE_RAWPTR || from == DYN_TYPE_CSTR;
  bool to_pointer = dyn_type_is_pointer(e->type) || dyn_type_is_function(e->type) || e->type == DYN_TYPE_RAWPTR || e->type == DYN_TYPE_CSTR;
  bool pointer_conversion = (from_pointer || to_pointer) &&
    (from_pointer || integer_type(from)) && (to_pointer || integer_type(e->type));
  bool integer_float = integer_type(from) && float_type(e->type), float_integer = float_type(from) && integer_type(e->type);
  if (!((integer_type(e->type) && integer_type(from)) || (float_type(e->type) && float_type(from)) ||
        pointer_conversion || integer_float || float_integer)) { SSA_GIVE_UP(s); return 0; }
  int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
  if (integer_float)
    return ssa_emit(s, SO_ITOF, ssa_class(e->type), v, -1, -1, !signed_scalar(from) && integer_bits(from) == 64, 0);
  if (float_integer) {
    return ssa_normalize(s, ssa_saturating_float_to_int(s, v, e->type), e->type);
  }
  if (to_pointer && integer_type(from) && integer_bits(from) < backend_pointer_bits)
    v = ssa_emit(s, SO_EXT, SC_INT, v, -1, -1, integer_bits(from), 0);
  if (float_type(e->type)) return e->type != from ? ssa_emit(s, SO_FCVT, ssa_class(e->type), v, -1, -1, 0, 0) : v;
  return ssa_normalize(s, v, e->type);
}
static int32_t ssa_unary(Ssa *s, const DynIrExpr *e, int32_t *second, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (e->op == DYN_OP_ADDRESS) {
    if (e->left < ir->expression_count && ir->expressions[e->left].kind == DYN_EXPR_FUNCTION)
      return ssa_expr(s, e->left, NULL, depth + 1);
    /* &T{...} may be written through: the literal gets its own frame slot,
       never the shared read-only copy of a constant literal. */
    if (e->left < ir->expression_count && ir->expressions[e->left].kind == DYN_EXPR_STRUCT) {
      int32_t literal = ssa_temporary(s, ir->expressions[e->left].type);
      ssa_initialize(s, literal, ir->expressions[e->left].type, e->left, depth + 1);
      return literal;
    }
    int32_t address = ssa_address(s, e->left, depth + 1);
    uint32_t size, alignment;
    if (!s->failed && address >= 0 && e->left < ir->expression_count && ir->expressions[e->left].kind == DYN_EXPR_INDEX &&
        layout(ir, ir->expressions[e->left].type, &size, &alignment, 0)) {
      s->values[address].element_address = true;
      s->values[address].element_align = (uint8_t)ssa_low_zero_bits(alignment, 6);
    }
    return address;
  }
  if (e->op == DYN_OP_DEREF) {
    if (dyn_type_is_function(e->type)) { SSA_GIVE_UP(s); return 0; }
    int32_t pointer = ssa_expr(s, e->left, NULL, depth + 1);
    if (!e->boolean) ssa_checked_address(s, pointer, e->type);
    return ssa_load_value(s, pointer, e->type, second);
  }
  if (dyn_type_is_simd(e->type)) {
    int32_t src = ssa_expr(s, e->left, NULL, depth + 1);
    return ssa_simd_unary(s, e->type, (DynOperator)e->op, src);
  }
  if (int128_type(e->type)) {
    if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return 0; }
    if (e->op == DYN_OP_NEG && e->boolean) {
      if (e->left >= ir->expression_count) { SSA_GIVE_UP(s); return 0; }
      const DynIrExpr *opnd = &ir->expressions[e->left];
      DynU128 val = {0, 0};
      if (opnd->kind == DYN_EXPR_INT) val = (DynU128){opnd->integer, 0};
      else if (opnd->kind == DYN_EXPR_INT128 && opnd->integer < ir->int128_count) val = ir->int128s[opnd->integer];
      else { SSA_GIVE_UP(s); return 0; }
      DynU128 neg = dyn_u128_neg(val);
      if (second) *second = ssa_const(s, neg.hi, SC_INT);
      return ssa_const(s, neg.lo, SC_INT);
    }
    int32_t hi = -1;
    int32_t lo = ssa_expr(s, e->left, &hi, depth + 1);
    if (e->op == DYN_OP_BIT_NOT) {
      if (second) *second = ssa_emit(s, SO_NOT, SC_INT, hi, -1, -1, 0, 0);
      return ssa_emit(s, SO_NOT, SC_INT, lo, -1, -1, 0, 0);
    }
    if (e->op == DYN_OP_NEG) {
      int32_t z = ssa_const(s, 0, SC_INT);
      if (!e->wrap) {
        if (e->type == DYN_TYPE_U128) {
          ssa_check(s, ssa_emit(s, SO_OR, SC_INT, lo, hi, -1, 0, 0), z, CC_E, GUARD_OVERFLOW);
        } else {
          int32_t is_min = ssa_emit(s, SO_AND, SC_INT,
                                    ssa_compare(s, lo, z, CC_E),
                                    ssa_compare(s, hi, ssa_const(s, UINT64_C(1) << 63, SC_INT), CC_E), -1, 0, 0);
          ssa_check(s, is_min, z, CC_E, GUARD_OVERFLOW);
        }
      }
      int32_t rlo, rhi;
      ssa_i128_neg_pair(s, lo, hi, &rlo, &rhi);
      if (second) *second = rhi;
      return rlo;
    }
    SSA_GIVE_UP(s); return 0;
  }
  if (float_type(e->type)) {
    if (e->op != DYN_OP_NEG) { SSA_GIVE_UP(s); return 0; }
    return ssa_emit(s, SO_FNEG, ssa_class(e->type), ssa_expr(s, e->left, NULL, depth + 1), -1, -1, 0, 0);
  }
  if (e->op == DYN_OP_NEG && e->boolean) {
    if (e->left >= ir->expression_count || ir->expressions[e->left].kind != DYN_EXPR_INT) { SSA_GIVE_UP(s); return 0; }
    return ssa_const(s, UINT64_C(0) - ir->expressions[e->left].integer, SC_INT);
  }
  if (e->op != DYN_OP_BIT_NOT && e->op != DYN_OP_NOT && e->op != DYN_OP_NEG) { SSA_GIVE_UP(s); return 0; }
  int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
  if (e->op == DYN_OP_NOT) return ssa_emit(s, SO_XOR, SC_INT, v, ssa_const(s, 1, SC_INT), -1, 0, 0);
  if (e->op == DYN_OP_BIT_NOT) return ssa_normalize(s, ssa_emit(s, SO_NOT, SC_INT, v, -1, -1, 0, 0), e->type);
  bool sign = signed_scalar(e->type);
  unsigned bits = integer_bits(storage_type(ir, e->type));
  if (e->wrap) return ssa_normalize(s, ssa_emit(s, SO_NEG, SC_INT, v, -1, -1, 0, 0), e->type);
  if (!sign) {
    /* Negation borrows exactly when the operand is nonzero. */
    ssa_check(s, v, ssa_const(s, 0, SC_INT), CC_E, GUARD_OVERFLOW);
    return ssa_const(s, 0, SC_INT);
  }
  if (bits == 64) return ssa_checked(s, SO_SUBO, ssa_const(s, 0, SC_INT), v, true);
  int32_t t = ssa_emit(s, SO_NEG, SC_INT, v, -1, -1, 0, 0), n = ssa_normalize(s, t, e->type);
  ssa_check(s, n, t, CC_E, GUARD_OVERFLOW);
  return n;
}
/* #asm in a function the SSA path lowers: classify each operand as the
   front end did (a function, a constant or a value), parse the block, give
   each register operand a register (its fixed one, else the next free one
   of the caller-saved pool) and emit SO_ASM and its outputs. */
static bool asm_constant(const DynIrProgram *ir, const DynIrExpr *e, int64_t *value, unsigned depth) {
  if (depth > 8) return false;
  if ((e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_CHAR || e->kind == DYN_EXPR_BOOL) &&
      (integer_type(e->type) || e->type == DYN_TYPE_BOOL)) {
    *value = e->kind == DYN_EXPR_BOOL ? e->boolean : (int64_t)e->integer;
    return true;
  }
  if (e->kind == DYN_EXPR_GLOBAL && e->integer < ir->global_count) {
    const DynIrGlobal *g = &ir->globals[e->integer];
    return g->is_const && !g->foreign && g->initializer < ir->expression_count &&
           asm_constant(ir, &ir->expressions[g->initializer], value, depth + 1);
  }
  if ((e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST) && integer_type(e->type) && e->left < ir->expression_count)
    return asm_constant(ir, &ir->expressions[e->left], value, depth + 1);
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NEG && e->left < ir->expression_count &&
      asm_constant(ir, &ir->expressions[e->left], value, depth + 1)) {
    *value = (int64_t)(0 - (uint64_t)*value);
    return true;
  }
  uint64_t bits;
  if (e->kind == DYN_EXPR_BINARY && integer_type(e->type) && fold_integer(ir, e, &bits, 0)) {
    *value = (int64_t)bits;
    return true;
  }
  return false;
}
static unsigned asm_value_width(DynType t) {
  if (t == DYN_TYPE_BOOL) return 8;
  if (integer_type(t)) return integer_bits(t);
  if (dyn_type_is_pointer(t) || t == DYN_TYPE_RAWPTR || t == DYN_TYPE_CSTR || dyn_type_is_function(t)) return backend_pointer_bits;
  return 0;
}
void asm_operands(BackendContext *ctx, const DynIrProgram *ir, const DynIrExpr *e, AsmHoleInfo *infos,
                         uint32_t *symbols, AsmHoleValue *values) {
  for (uint32_t i = 0; i < e->item_count; ++i) {
    const DynIrExpr *x = &ir->expressions[ir->items[e->item_start + i].expression];
    memset(&infos[i], 0, sizeof(infos[i]));
    memset(&values[i], 0, sizeof(values[i]));
    symbols[i] = 0;
    int64_t value;
    if (x->kind == DYN_EXPR_FUNCTION && x->integer < ir->function_count) {
      infos[i].kind = ASM_HOLE_FUNCTION;
      values[i].as = ASM_OPERAND_SYMBOL;
      values[i].symbol = ir->functions[x->integer].symbol;
      symbols[i] = ctx->function_symbols[x->integer];
    } else if (asm_constant(ir, x, &value, 0)) {
      infos[i].kind = ASM_HOLE_CONSTANT;
      infos[i].value = value;
      infos[i].width = (uint8_t)asm_value_width(x->type);
      values[i].imm = value;
    } else {
      infos[i].kind = ASM_HOLE_VALUE;
      infos[i].width = (uint8_t)asm_value_width(x->type);
      infos[i].assignable = true;
    }
  }
}
/* Two #asm operands that name the same place (a variable, a global, or the
   same field or dereference of one) share one register, as a variable
   listed twice does. */
static bool asm_same_place(const DynIrProgram *ir, const DynIrExpr *x, const DynIrExpr *y, unsigned depth) {
  if (depth > 8 || x->kind != y->kind || x->integer != y->integer) return false;
  if (x->kind == DYN_EXPR_NAME || x->kind == DYN_EXPR_GLOBAL) return true;
  bool through = x->kind == DYN_EXPR_FIELD || (x->kind == DYN_EXPR_UNARY && x->op == DYN_OP_DEREF && y->op == DYN_OP_DEREF);
  if (!through || x->left >= ir->expression_count || y->left >= ir->expression_count) return false;
  return asm_same_place(ir, &ir->expressions[x->left], &ir->expressions[y->left], depth + 1);
}
static bool asm_same_operand(const DynIrProgram *ir, const DynIrExpr *e, uint32_t i, uint32_t j) {
  return asm_same_place(ir, &ir->expressions[ir->items[e->item_start + i].expression],
                        &ir->expressions[ir->items[e->item_start + j].expression], 0);
}
/* The register hole i must take: its instruction's fixed one, or for a
   place another hole names in a fixed register (x86 `in al, dx`), that
   register, so every {} of the place is the same register; -1 for free. */
static int asm_hole_register(const DynIrProgram *ir, const DynIrExpr *e, const AsmBlock *block,
                             const AsmHoleInfo *infos, uint32_t i) {
  if (block->holes[i].fixed >= 0 || infos[i].kind != ASM_HOLE_VALUE) return block->holes[i].fixed;
  for (uint32_t j = 0; j < e->item_count; ++j)
    if (block->holes[j].as == ASM_OPERAND_REG && block->holes[j].fixed >= 0 && infos[j].kind == ASM_HOLE_VALUE &&
        asm_same_operand(ir, e, i, j))
      return block->holes[j].fixed;
  return -1;
}
/* Whether hole i brings its place's value into the block: the first
   register hole of the place (holes of one place share a register; one
   that names a different fixed register is a place of its own) when that
   value is used (asm_old_value_needed). */
static bool asm_input_hole(const DynIrProgram *ir, const DynIrExpr *e, const AsmBlock *block, const AsmHoleInfo *infos,
                           uint32_t i) {
  if (block->holes[i].as != ASM_OPERAND_REG) return false;
  uint32_t holes = UINT32_C(1) << i;
  int fixed = asm_hole_register(ir, e, block, infos, i);
  if (infos[i].kind == ASM_HOLE_VALUE)
    for (uint32_t j = 0; j < e->item_count; ++j) {
      if (j == i || block->holes[j].as != ASM_OPERAND_REG || infos[j].kind != ASM_HOLE_VALUE ||
          !asm_same_operand(ir, e, i, j) || asm_hole_register(ir, e, block, infos, j) != fixed)
        continue;
      if (j < i) return false;
      holes |= UINT32_C(1) << j;
    }
  return asm_old_value_needed(block, holes);
}
/* Registers an #asm operand may take, in order: the allocatable
   caller-saved ones, then the callee-saved ones the allocator also uses,
   which the prologue saves only when a block takes one (ssa_allocate's
   used_callee; Windows x64 has four, kept in the caller's home area).
   Windows on Arm saves none, so it has only the first. */
size_t asm_pool(const BackendContext *ctx, uint8_t *pool) {
  static const uint8_t x86[] = {X_RAX, X_RCX, X_RDX, X_RSI, X_RDI, X_R8, X_R9, X_RBX, X_R12, X_R13, X_R14, X_R15};
  static const uint8_t win64[] = {X_RAX, X_RCX, X_RDX, X_R8, X_R9, X_RSI, X_RDI, X_RBX, X_R12, X_R13, X_R14, X_R15};
  static const uint8_t a64[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28};
  static const uint8_t rv[] = {10, 11, 12, 13, 14, 15, 16, 17, 9, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};
  static const uint8_t r32[] = {10, 5, 11, 12, 13, 14, 15, 16};
  static const uint8_t t32[] = {0, 1, 2, 3, 6, 7, 8, 9};
  const uint8_t *from = ctx->t32 ? t32 : ctx->rv32 ? r32 : ctx->a64 ? a64 : ctx->rv64 ? rv : ctx->win64 ? win64 : x86;
  size_t n = ctx->t32 ? sizeof(t32) : ctx->rv32 ? sizeof(r32) : ctx->a64 ? (ctx->winarm64 ? 14 : sizeof(a64))
             : ctx->rv64 ? sizeof(rv) : ctx->win64 ? sizeof(win64) : sizeof(x86);
  memcpy(pool, from, n);
  return n;
}
/* Registers the block names in its text or uses implicitly: an operand
   never gets one. written receives those it writes, including what the
   target's kernel writes in a system call beyond Linux's registers. */
uint64_t asm_named_registers(const BackendContext *ctx, const AsmBlock *block, uint64_t *written) {
  uint64_t named = 0;
  uint64_t kernel = asm_kernel_writes(block, ctx->asm_kernel);
  *written = block->writes | kernel;
  for (size_t i = 0; i < block->count; ++i) {
    const AsmInstruction *in = &block->instructions[i];
    if (!in->entry) continue;
    for (size_t k = 0; k < in->count; ++k) {
      const AsmOperand *op = &in->operands[k];
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_GPR && op->reg >= 0 && op->reg < 32) {
        named |= UINT64_C(1) << op->reg;
        char access = in->entry->access[k];
        if (access == 'w' || access == 'x') *written |= UINT64_C(1) << op->reg;
      }
      if (op->kind == ASM_OPERAND_MEM) {
        if (op->reg >= 0 && op->reg < 32) named |= UINT64_C(1) << op->reg;
        if (op->index >= 0 && op->index < 32) named |= UINT64_C(1) << op->index;
      }
    }
  }
  return named | block->reads | block->writes | kernel;
}
static int32_t ssa_asm(Ssa *s, const DynIrExpr *e, unsigned depth) {
  BackendContext *ctx = s->ctx;
  const DynIrProgram *ir = s->ir;
  if (e->item_count > 32 || (uint64_t)e->item_start + e->item_count > ir->item_count) { SSA_GIVE_UP(s); return 0; }
  s->asm_blocks = ssa_grow(s, s->asm_blocks, &s->asm_capacity, s->asm_count + 1, sizeof(*s->asm_blocks));
  if (s->failed) return 0;
  uint32_t index = s->asm_count++;
  struct SsaAsm *info = &s->asm_blocks[index];
  memset(info, 0, sizeof(*info));
  info->expression = (DynExprId)(e - ir->expressions);
  asm_operands(ctx, ir, e, info->infos, info->symbols, info->values);
  const char *lines[256];
  size_t lengths[256];
  size_t line_count = asm_lines(&ir->strings[e->integer], lines, lengths, 256);
  AsmBlock block;
  if (!asm_parse(asm_target_arch(ctx), lines, lengths, line_count, info->infos, e->item_count, &block)) {
    backend_report(ctx, "#asm cannot be encoded here: %s\n", block.error);
    asm_block_free(&block);
    ctx->text.failed = true;
    SSA_GIVE_UP(s);
    return 0;
  }
  uint64_t written = 0;
  uint64_t taken = asm_named_registers(s->ctx, &block, &written);
  /* Never the stack, frame or link registers (or gp/tp on RISC-V). */
  taken |= (ctx->rv64 || ctx->rv32) ? (UINT64_C(1) << 0 | UINT64_C(1) << 1 | UINT64_C(1) << 2 | UINT64_C(1) << 3 | UINT64_C(1) << 4 |
                        UINT64_C(1) << 8)
           : ctx->t32 ? (UINT64_C(1) << 11 | UINT64_C(1) << 13 | UINT64_C(1) << 14 | UINT64_C(1) << 15)
           : ctx->a64 ? (UINT64_C(1) << 29 | UINT64_C(1) << 30 | UINT64_C(1) << 31)
                      : (UINT64_C(1) << X_RSP | UINT64_C(1) << X_RBP);
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (block.holes[i].fixed >= 0) taken |= UINT64_C(1) << block.holes[i].fixed;
  uint64_t taken0 = taken;
  uint8_t pool[32];
  size_t pool_count = asm_pool(ctx, pool), next = 0;
  int16_t reg[32];
  /* Read operands are evaluated first, so a parameter can keep the register
     it arrives in. */
  int32_t read_value[32];
  for (uint32_t i = 0; i < e->item_count; ++i) {
    read_value[i] = -1;
    if (!asm_input_hole(ir, e, &block, info->infos, i)) continue;
    read_value[i] = info->infos[i].kind == ASM_HOLE_CONSTANT
        ? ssa_const(s, (uint64_t)info->values[i].imm, SC_INT)
        : ssa_expr(s, ir->items[e->item_start + i].expression, NULL, depth + 1);
    if (s->failed || s->unsupported) { asm_block_free(&block); return 0; }
  }
  /* Fixed registers first, and the holes of a place one of them names. */
  uint64_t fixed_registers = 0;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    reg[i] = block.holes[i].as == ASM_OPERAND_REG ? (int16_t)asm_hole_register(ir, e, &block, info->infos, i) : -1;
    if (reg[i] >= 0) fixed_registers |= UINT64_C(1) << reg[i];
  }
  for (uint32_t i = 0; !ctx->rv32 && !ctx->t32 && i < e->item_count; ++i) {
    if (block.holes[i].as != ASM_OPERAND_REG || reg[i] >= 0 || read_value[i] < 0) continue;
    const SsaValue *p = &s->values[read_value[i]];
    if (p->op != SO_PARAM) continue;
    int arrives = ssa_location_register(ctx, (int)ssa_aux(s, p));
    for (size_t k = 0; k < pool_count && reg[i] < 0; ++k)
      if (pool[k] == arrives && !(taken >> arrives & 1)) {
        reg[i] = (int16_t)arrives;
        taken |= UINT64_C(1) << arrives;
      }
  }
  /* Read operands take pool registers before write-only ones. */
  for (unsigned pass = 0; pass < 2; ++pass)
  for (uint32_t i = 0; i < e->item_count; ++i) {
    if (reg[i] >= 0 || block.holes[i].as != ASM_OPERAND_REG) continue;
    if (pass == 0 && !(block.holes[i].access & ASM_ACCESS_READ)) continue;
    /* The same variable listed twice shares one register. */
    for (uint32_t j = 0; j < e->item_count && reg[i] < 0; ++j)
      if (reg[j] >= 0 && block.holes[j].fixed < 0 && info->infos[i].kind == ASM_HOLE_VALUE &&
          info->infos[j].kind == ASM_HOLE_VALUE && asm_same_operand(ir, e, i, j))
        reg[i] = reg[j];
    while (reg[i] < 0 && next < pool_count) {
      if (!(taken >> pool[next] & 1)) {
        reg[i] = pool[next];
        taken |= UINT64_C(1) << pool[next];
      }
      ++next;
    }
    if (reg[i] < 0) {
      asm_block_free(&block);
      backend_report(ctx, "#asm has more register operands than free registers\n");
      ctx->text.failed = true;
      SSA_GIVE_UP(s);
      return 0;
    }
  }
  int32_t inputs[32];
  uint32_t input_count = 0;
  uint64_t claimed = written;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    info->leader[i] = info->input[i] = -1;
    info->values[i].reg = reg[i];
    if (reg[i] < 0) {
      if (info->infos[i].kind == ASM_HOLE_CONSTANT) info->values[i].as = ASM_OPERAND_IMM;
      continue;
    }
    info->values[i].as = ASM_OPERAND_REG;
    claimed |= UINT64_C(1) << reg[i];
    if (!(fixed_registers >> reg[i] & 1))
      for (uint32_t j = 0; j <= i && info->leader[i] < 0; ++j)
        if (reg[j] == reg[i]) info->leader[i] = (int8_t)j;
    if (read_value[i] < 0) continue;
    bool shared = false;
    for (uint32_t j = 0; j < input_count; ++j)
      if (info->input_reg[j] == reg[i]) { shared = true; info->input[i] = (int8_t)j; }
    if (shared) continue;
    info->input[i] = (int8_t)input_count;
    info->input_reg[input_count] = (uint8_t)reg[i];
    inputs[input_count++] = read_value[i];
  }
  info->taken = taken0;
  info->written = written;
  info->call = block.has_call;
  if (block.has_call) {
    claimed |= ssa_caller_saved(ctx);
    s->calls = true;
  }
  info->clobbers = claimed;
  info->memory = block.memory != ASM_MEMORY_NONE || block.has_call;
  int32_t v = ssa_emit(s, SO_ASM, SC_NONE, -1, -1, -1, index, 0);
  if (s->failed) { asm_block_free(&block); return 0; }
  ssa_set_val_list(s, &s->values[v], ssa_list(s, inputs, input_count));
  ssa_set_val_count(s, &s->values[v], input_count);
  for (uint32_t i = 0; i < 32; ++i) s->asm_results[i] = -1;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    if (reg[i] < 0 || !(block.holes[i].access & ASM_ACCESS_WRITE)) continue;
    int32_t out = -1;
    for (uint32_t j = 0; j < i; ++j) if (reg[j] == reg[i] && s->asm_results[j] >= 0) out = s->asm_results[j];
    if (out < 0) out = ssa_emit(s, SO_ASM_OUT, SC_INT, v, -1, -1, reg[i], 0);
    s->asm_results[i] = out;
  }
  /* A narrow output takes the form the rest of the code keeps its type in;
     x86-64 and AArch64 writes of 32-bit registers already zero-extend. */
  for (uint32_t i = 0; i < e->item_count; ++i) {
    if (s->asm_results[i] < 0) continue;
    DynType type = ir->expressions[ir->items[e->item_start + i].expression].type;
    unsigned bits = type == DYN_TYPE_BOOL ? 8 : integer_type(type) ? integer_bits(type) : backend_pointer_bits;
    bool sign = integer_type(type) && signed_scalar(type);
    if (ctx->rv32 || ctx->t32) {
      if (bits >= 64 || (bits == 32 && !sign)) continue;
    } else if (bits >= 64 || (bits == 32 && !sign && !ctx->rv64)) continue;
    int32_t raw = s->asm_results[i];
    int32_t narrow = ssa_emit(s, SO_EXT, SC_INT, raw, -1, -1, bits, sign);
    for (uint32_t j = i; j < e->item_count; ++j)
      if (s->asm_results[j] == raw) s->asm_results[j] = narrow;
  }
  asm_block_free(&block);
  return v;
}
/* A call of a function whose body is only #asm ending in `ret`, such as
   std/os/linux/sys's raw0..raw5 system call stubs, runs the block in place:
   the arguments go into the registers the parameters arrive in, the result
   comes from the ABI result register and the block clobbers what its
   instructions write, not every caller-saved register. The text may name
   those registers, since they hold what they would at the call. It must not
   touch the stack pointer (raw6 reads its seventh argument from the stack),
   end control flow before its `ret` or take operands. A call of one also
   stops memory forwarding, as #asm that touches memory does. */
static uint32_t ssa_asm_callee(const Ssa *s, const DynIrFunction *f, const DynIrExpr *call) {
  const DynIrProgram *ir = s->ir;
  BackendContext *ctx = s->ctx;
  if (!f->asm_only || !f->asm_ends || f->variadic || f->body_count != 1 || ctx->debug_mode || ctx->rv32 || ctx->t32 ||
      call->item_count != f->param_count || (uint64_t)f->param_start + f->param_count > ir->param_count ||
      f->body_start >= ir->child_count || ir->children[f->body_start] >= ir->statement_count)
    return UINT32_MAX;
  if (f->return_type != DYN_TYPE_VOID && !asm_value_width(f->return_type)) return UINT32_MAX;
  for (uint32_t i = 0; i < f->param_count; ++i)
    if (asm_parameter_register(ctx, i) < 0 || !asm_value_width(ir->params[f->param_start + i].type)) return UINT32_MAX;
  const DynIrStmt *st = &ir->statements[ir->children[f->body_start]];
  if (st->kind != DYN_STMT_EXPR || st->expression >= ir->expression_count) return UINT32_MAX;
  const DynIrExpr *e = &ir->expressions[st->expression];
  if (e->kind != DYN_EXPR_ASM || e->item_count || e->integer >= ir->string_count) return UINT32_MAX;
  const char *lines[256];
  size_t lengths[256];
  size_t n = asm_lines(&ir->strings[e->integer], lines, lengths, 256);
  while (n && strspn(lines[n - 1], " \t") == lengths[n - 1]) --n;
  if (n < 2 || n >= 256) return UINT32_MAX;
  size_t at = strspn(lines[n - 1], " \t"), end = lengths[n - 1];
  while (end > at && (lines[n - 1][end - 1] == ' ' || lines[n - 1][end - 1] == '\t')) --end;
  if (end - at != 3 || memcmp(lines[n - 1] + at, "ret", 3)) return UINT32_MAX;
  AsmBlock block;
  bool ok = asm_parse(asm_target_arch(ctx), lines, lengths, n - 1, NULL, 0, &block);
  uint64_t written = 0;
  uint64_t named = ok ? asm_named_registers(s->ctx, &block, &written) : 0;
  int sp = asm_stack_pointer((AsmArch)asm_target_arch(ctx));
  ok = ok && !block.ends_flow && !block.writes_sp && !block.jumps_out && !block.has_call && sp >= 0 && !(named >> sp & 1);
  /* A result is what the text leaves in the result register. */
  int result = ctx->a64 ? 0 : ctx->rv64 ? 10 : X_RAX;
  ok = ok && (f->return_type == DYN_TYPE_VOID || (written >> result & 1));
  asm_block_free(&block);
  return ok ? (uint32_t)n - 1 : UINT32_MAX;
}
static int32_t ssa_asm_call(Ssa *s, const DynIrExpr *call, const DynIrFunction *f, uint32_t lines, unsigned depth) {
  BackendContext *ctx = s->ctx;
  const DynIrProgram *ir = s->ir;
  const DynIrExpr *e = &ir->expressions[ir->statements[ir->children[f->body_start]].expression];
  int32_t inputs[32];
  for (uint32_t i = 0; i < call->item_count; ++i) {
    inputs[i] = ssa_expr(s, ir->items[call->item_start + i].expression, NULL, depth + 1);
    if (s->failed || s->unsupported) return 0;
  }
  const char *text[256];
  size_t lengths[256];
  size_t n = asm_lines(&ir->strings[e->integer], text, lengths, 256);
  AsmBlock block;
  if (!asm_parse(asm_target_arch(ctx), text, lengths, n < lines ? n : lines, NULL, 0, &block)) {
    asm_block_free(&block);
    SSA_GIVE_UP(s);
    return 0;
  }
  uint64_t written = 0;
  (void)asm_named_registers(s->ctx, &block, &written);
  bool memory = true;
  asm_block_free(&block);
  s->asm_blocks = ssa_grow(s, s->asm_blocks, &s->asm_capacity, s->asm_count + 1, sizeof(*s->asm_blocks));
  if (s->failed) return 0;
  uint32_t index = s->asm_count++;
  struct SsaAsm *info = &s->asm_blocks[index];
  memset(info, 0, sizeof(*info));
  info->expression = (DynExprId)(e - ir->expressions);
  info->lines = (uint16_t)lines;
  /* The inputs' registers count as written: moving the arguments in
     replaces whatever they held. */
  for (uint32_t i = 0; i < call->item_count; ++i) {
    info->input_reg[i] = (uint8_t)asm_parameter_register(ctx, i);
    written |= UINT64_C(1) << info->input_reg[i];
  }
  info->written = written;
  info->clobbers = written;
  info->memory = memory;
  int32_t v = ssa_emit(s, SO_ASM, SC_NONE, -1, -1, -1, index, 0);
  if (s->failed) return 0;
  ssa_set_val_list(s, &s->values[v], ssa_list(s, inputs, call->item_count));
  ssa_set_val_count(s, &s->values[v], call->item_count);
  if (f->return_type == DYN_TYPE_VOID) return 0;
  int result = ctx->a64 ? 0 : ctx->rv64 ? 10 : X_RAX;
  int32_t out = ssa_emit(s, SO_ASM_OUT, SC_INT, v, -1, -1, result, 0);
  unsigned bits = asm_value_width(f->return_type);
  bool sign = integer_type(f->return_type) && signed_scalar(f->return_type);
  if (bits < 64 && !(bits == 32 && !sign && !ctx->rv64)) out = ssa_emit(s, SO_EXT, SC_INT, out, -1, -1, bits, sign);
  return out;
}
/* A descriptor slice of an array, pointer or descriptor. */
static int32_t ssa_slice(Ssa *s, const DynIrExpr *e, int32_t *second, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (e->left >= ir->expression_count) { SSA_GIVE_UP(s); return 0; }
  DynType base = ir->expressions[e->left].type;
  bool raw = dyn_type_is_pointer(base);
  int32_t data, length = -1;
  if (dyn_type_is_array(base)) {
    if (base - DYN_TYPE_ARRAY_BASE >= ir->array_count) { SSA_GIVE_UP(s); return 0; }
    data = ssa_address(s, e->left, depth + 1);
    length = ssa_const(s, ir->arrays[base - DYN_TYPE_ARRAY_BASE].length, SC_INT);
  } else if (raw) {
    if (base - DYN_TYPE_POINTER_BASE >= ir->pointer_count) { SSA_GIVE_UP(s); return 0; }
    data = ssa_expr(s, e->left, NULL, depth + 1);
    ssa_checked_address(s, data, ir->pointers[base - DYN_TYPE_POINTER_BASE].pointee);
  } else if (descriptor(base) && base != DYN_TYPE_ANY) data = ssa_expr(s, e->left, &length, depth + 1);
  else { SSA_GIVE_UP(s); return 0; }
  int32_t start = e->right == DYN_NO_EXPR ? ssa_const(s, 0, SC_INT) : ssa_index(s, e->right, depth + 1);
  int32_t end;
  if (e->integer == DYN_NO_EXPR && !raw) end = length;
  else if (e->integer == DYN_NO_EXPR) { SSA_GIVE_UP(s); return 0; }
  else end = ssa_index(s, (DynExprId)e->integer, depth + 1);
  ssa_check(s, start, end, CC_BE, GUARD_SLICE_ORDER);
  if (!raw) ssa_check(s, end, length, CC_BE, GUARD_SLICE_BOUNDS);
  DynType element = e->type == DYN_TYPE_STRING ? DYN_TYPE_U8 : ir->slices[e->type - DYN_TYPE_SLICE_BASE].element;
  uint32_t size, alignment;
  if (!layout(ir, element, &size, &alignment, 0)) { SSA_GIVE_UP(s); return 0; }
  if (second) *second = ssa_emit(s, SO_SUB, SC_INT, end, start, -1, 0, 0);
  return ssa_element(s, data, start, size);
}
static int32_t ssa_constant_scalar(Ssa *s, const DynIrExpr *e, bool *found) {
  uint64_t bits;
  *found = scalar(s->ir, e->type) && constant_bits(s->ctx, s->ir, e, &bits, 0);
  return *found ? ssa_const(s, bits, ssa_class(e->type)) : 0;
}
static int32_t ssa_range_test(Ssa *s, const DynIrExpr *e, unsigned depth);
static bool ssa_pure_condition(const DynIrProgram *ir, DynExprId id, unsigned *budget);
static int32_t ssa_expr_value(Ssa *, DynExprId, int32_t *, unsigned);
int32_t ssa_expr(Ssa *s, DynExprId id, int32_t *second, unsigned depth) {
  uint32_t saved_origin = s->check_origin;
  if (id < s->ir->expression_count && s->ir->expressions[id].check_origin) s->check_origin = s->ir->expressions[id].check_origin;
  int32_t result = ssa_expr_value(s, id, second, depth);
  s->check_origin = saved_origin;
  return result;
}
static int32_t ssa_expr_value(Ssa *s, DynExprId id, int32_t *second, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (s->unsupported || s->failed || depth > MAX_DEPTH || id >= ir->expression_count || s->current == UINT32_MAX) {
    SSA_GIVE_UP(s); return 0;
  }
  const DynIrExpr *e = &ir->expressions[id];
  if (s->unwinding)
    for (uint32_t i = s->capture_count; i-- > 0;)
      if (s->captures[i].expression == id) {
        if (pair_value(e->type) && second) *second = ssa_read(s, s->captures[i].variable + 1, s->current, SC_INT);
        return ssa_read(s, s->captures[i].variable, s->current, ssa_class(e->type));
      }
  bool found;
  int32_t constant = ssa_constant_scalar(s, e, &found);
  if (found) return constant;
  switch (e->kind) {
  case DYN_EXPR_INT:
    if (int128_type(e->type)) {
      if (second) *second = ssa_const(s, 0, SC_INT);
      return ssa_const(s, e->integer, SC_INT);
    }
    SSA_GIVE_UP(s); return 0;
  case DYN_EXPR_INT128:
    if (int128_type(e->type) && e->integer < ir->int128_count) {
      if (second) *second = ssa_const(s, ir->int128s[e->integer].hi, SC_INT);
      return ssa_const(s, ir->int128s[e->integer].lo, SC_INT);
    }
    SSA_GIVE_UP(s); return 0;
  case DYN_EXPR_CHAR: case DYN_EXPR_BOOL: case DYN_EXPR_FLOAT:
    SSA_GIVE_UP(s); return 0; /* constant_bits handles every valid literal */
  case DYN_EXPR_NIL:
    if (pair_value(e->type)) { if (second) *second = ssa_const(s, 0, SC_INT); return ssa_const(s, 0, SC_INT); }
    if (dyn_type_is_pointer(e->type) || e->type == DYN_TYPE_RAWPTR || e->type == DYN_TYPE_CSTR || dyn_type_is_function(e->type)) return ssa_const(s, 0, SC_INT);
    break;
  case DYN_EXPR_STRING: {
    bool is_cstr = e->type == DYN_TYPE_CSTR;
    if (e->integer >= ir->string_count || (!descriptor(e->type) && !is_cstr)) break;
    const DynIrString *string = &ir->strings[e->integer];
    if (s->ctx->wasm) {
      if (!s->ctx->wasm_string_symbols) { SSA_GIVE_UP(s); return 0; }
      if (!is_cstr && second) *second = ssa_const(s, string->length, SC_INT);
      return ssa_symbol(s, s->ctx->wasm_string_symbols[e->integer] + 1u, SYM_GLOBAL, 0);
    }
    if (s->defer_literals && string->length) {
      /* Equal contents share one placeholder, as they share one offset. */
      s->literal_uses = ssa_grow(s, s->literal_uses, &s->literal_use_capacity, s->literal_use_count + 1, sizeof(uint32_t));
      if (s->failed) return 0;
      uint32_t canonical = s->ctx->literal_canonical[e->integer];
      s->literal_uses[s->literal_use_count++] = canonical;
      if (!is_cstr && second) *second = ssa_const(s, string->length, SC_INT);
      return ssa_symbol(s, SSA_PENDING_LITERAL, SYM_LOCAL, (int64_t)canonical);
    }
    /* Empty strings take offset 0 without interning; workers must not read
       the shared section state. */
    if (s->defer_literals) {
      if (!is_cstr && second) *second = ssa_const(s, 0, SC_INT);
      return ssa_symbol(s, 1, SYM_LOCAL, 0);
    }
    size_t at = literal(s->ctx, (const char *)string->data, string->length);
    if (s->ctx->rodata.failed) { ssa_out_of_memory(s); return 0; }
    if (!is_cstr && second) *second = ssa_const(s, string->length, SC_INT);
    return ssa_symbol(s, 1, SYM_LOCAL, (int64_t)at);
  }
  case DYN_EXPR_NAME: {
    uint32_t local;
    if (!ssa_local_index(s, e->integer, &local)) return 0;
    DynType type = ir->locals[e->integer].type;
    if (ssa_in_memory(s, local)) return ssa_load_value(s, ssa_local_address(s, local), type, second);
    if (pair_value(type) && second) *second = ssa_read(s, 2 * local + 1, s->current, SC_INT);
    return ssa_read(s, 2 * local, s->current, ssa_class(type));
  }
  case DYN_EXPR_GLOBAL: {
    if (e->integer >= ir->global_count || !s->ctx->global_symbols[e->integer]) break;
    int32_t address = ssa_global_symbol(s, e->integer);
    return ssa_load_value(s, address, e->type, second);
  }
  case DYN_EXPR_FUNCTION:
    if (e->integer >= ir->function_count || !s->ctx->function_symbols[e->integer]) break;
    return ssa_symbol(s, s->ctx->function_symbols[e->integer], SYM_FUNCTION, 0);
  case DYN_EXPR_FIELD:
  case DYN_EXPR_INDEX:
    if (aggregate(ir, e->type)) return ssa_address(s, id, depth + 1);
    {
      int32_t v = ssa_load_value(s, ssa_address(s, id, depth + 1), e->type, second);
      if (e->kind == DYN_EXPR_INDEX && !s->failed && v >= 0 && s->values[v].op == SO_LOAD)
        s->values[v].index_load = 1;
      if (e->kind == DYN_EXPR_FIELD && !s->failed && v >= 0 && s->values[v].op == SO_LOAD &&
          dyn_type_is_pointer(e->type) && e->left < ir->expression_count && e->integer < 64) {
        DynType bt = ir->expressions[e->left].type;
        if (dyn_type_is_pointer(bt) && bt - DYN_TYPE_POINTER_BASE < ir->pointer_count)
          bt = ir->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
        if (dyn_type_is_struct(bt) && bt - DYN_TYPE_STRUCT_BASE < ir->struct_count &&
            (ir->structs[bt - DYN_TYPE_STRUCT_BASE].nonnull_fields >> e->integer & 1)) {
          size_t pidx = e->type - DYN_TYPE_POINTER_BASE;
          uint32_t psize = 0, palign = 0;
          if (pidx < ir->pointer_count && layout(ir, ir->pointers[pidx].pointee, &psize, &palign, 0) && palign > 0) {
            uint8_t lg = 0;
            while (palign > (1u << lg) && lg < 15) ++lg;
            s->values[v].element_address = true;
            s->values[v].element_align = lg;
            ssa_set_deref_bytes(s, (uint32_t)v, psize);
          }
        }
      }
      return v;
    }
  case DYN_EXPR_LEN: {
    if (e->left >= ir->expression_count) break;
    DynType type = ir->expressions[e->left].type;
    if (descriptor(type) && type != DYN_TYPE_ANY) {
      int32_t length = 0;
      ssa_expr(s, e->left, &length, depth + 1);
      return length;
    }
    if (dyn_type_is_simd(type)) return ssa_const(s, dyn_simd_lanes(type), SC_INT);
    if (!dyn_type_is_array(type) || type - DYN_TYPE_ARRAY_BASE >= ir->array_count) break;
    return ssa_const(s, ir->arrays[type - DYN_TYPE_ARRAY_BASE].length, SC_INT);
  }
  case DYN_EXPR_SLICE:
    return ssa_slice(s, e, second, depth);
  case DYN_EXPR_CONVERT:
    if (descriptor(e->type) && e->type != DYN_TYPE_ANY) {
      if (e->left >= ir->expression_count || !descriptor(ir->expressions[e->left].type)) break;
      return ssa_expr(s, e->left, second, depth + 1);
    }
    if (e->type == DYN_TYPE_ANY) {
      /* any is {type id, pointer}; e->boolean borrows an addressable lvalue in place (zero copy). */
      if (e->left >= ir->expression_count) break;
      DynType source = ir->expressions[e->left].type;
      int32_t box;
      if (e->boolean) {
        box = ssa_address(s, e->left, depth + 1);
      } else {
        box = ssa_temporary(s, source);
        ssa_initialize(s, box, source, e->left, depth + 1);
      }
      if (second) *second = box;
      return ssa_const(s, source, SC_INT);
    }
    /* fall through */
  case DYN_EXPR_CAST:
    if (descriptor(e->type) && e->type != DYN_TYPE_ANY && e->left < ir->expression_count &&
        descriptor(ir->expressions[e->left].type))
      return ssa_expr(s, e->left, second, depth + 1);
    if (dyn_type_is_simd(e->type)) {
      if (e->left >= ir->expression_count) break;
      if (ir->expressions[e->left].type == e->type) return ssa_expr(s, e->left, NULL, depth + 1);
      int32_t elem_val = ssa_expr(s, e->left, NULL, depth + 1);
      return ssa_simd_splat(s, e->type, elem_val);
    }
    if (!scalar(ir, e->type) && !int128_type(e->type)) break;
    return ssa_cast(s, e, second, depth);
  case DYN_EXPR_BITCAST: {
    if (e->left >= ir->expression_count) break;
    DynType from = ir->expressions[e->left].type;
    if (dyn_type_is_simd(e->type) || dyn_type_is_simd(from)) {
      uint32_t fsz, fal, tsz, tal;
      if (!layout(ir, from, &fsz, &fal, 0) || !layout(ir, e->type, &tsz, &tal, 0) || fsz != tsz) break;
      if (aggregate(ir, from) && aggregate(ir, e->type)) {
        int32_t src = ssa_expr(s, e->left, NULL, depth + 1);
        int32_t dst = ssa_temporary(s, e->type);
        ssa_copy_aggregate(s, dst, src, tsz, fal < tal ? fal : tal);
        return dst;
      }
      if (int128_type(from) && dyn_type_is_simd(e->type)) {
        int32_t hi = -1, lo = ssa_expr(s, e->left, &hi, depth + 1);
        int32_t dst = ssa_temporary(s, e->type);
        ssa_store_value(s, dst, from, lo, hi);
        return dst;
      }
      if (dyn_type_is_simd(from) && int128_type(e->type)) {
        int32_t src = ssa_expr(s, e->left, NULL, depth + 1);
        return ssa_load_value(s, src, e->type, second);
      }
      break;
    }
    if (int128_type(e->type) && int128_type(from))
      return ssa_expr(s, e->left, second, depth + 1);
    if (!scalar(ir, from) || !(integer_type(e->type) || float_type(e->type)) ||
        !(integer_type(from) || float_type(from)) || memory_bits(e->type) != memory_bits(from)) break;
    int32_t v = ssa_expr(s, e->left, NULL, depth + 1);
    if (float_type(e->type) != float_type(from)) v = ssa_emit(s, SO_BITS, ssa_class(e->type), v, -1, -1, 0, 0);
    return ssa_normalize(s, v, e->type);
  }
  case DYN_EXPR_UNARY:
    return ssa_unary(s, e, second, depth);
  case DYN_EXPR_BINARY: {
    if (e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR) {
      int32_t range = ssa_range_test(s, e, depth);
      if (range >= 0) return range;
      /* A right side that cannot trap, call or read memory runs anyway:
         the result is the two bools and-ed or or-ed, with no branch. */
      unsigned budget = 32;
      if (!s->ctx->debug_mode && ssa_pure_condition(ir, e->right, &budget)) {
        int32_t left = ssa_expr(s, e->left, NULL, depth + 1);
        int32_t right = ssa_expr(s, e->right, NULL, depth + 1);
        return ssa_emit(s, e->op == DYN_OP_LOGICAL_AND ? SO_AND : SO_OR, SC_INT, left, right, -1, 0, 0);
      }
      /* left && right is left ? right : 0; left || right is left ? 1 : right. */
      int32_t left = ssa_expr(s, e->left, NULL, depth + 1);
      uint32_t right_block = ssa_block(s), join = ssa_block(s), from = s->current;
      if (s->failed) return 0;
      uint32_t variable = s->variable_count + s->hidden_variables++;
      ssa_write(s, variable, left);
      if (e->op == DYN_OP_LOGICAL_AND) ssa_branch(s, left, right_block, join);
      else ssa_branch(s, left, join, right_block);
      ssa_seal(s, right_block);
      s->current = right_block;
      int32_t right = ssa_expr(s, e->right, NULL, depth + 1);
      ssa_write(s, variable, right);
      ssa_jump(s, join);
      ssa_seal(s, join);
      s->current = join;
      (void)from;
      return ssa_read(s, variable, join, SC_INT);
    }
    if (e->left < ir->expression_count && dyn_type_is_simd(ir->expressions[e->left].type)) {
      int32_t lhs = ssa_expr(s, e->left, NULL, depth + 1);
      int32_t rhs = ssa_expr(s, e->right, NULL, depth + 1);
      return ssa_simd_binary(s, ir->expressions[e->left].type, (DynOperator)e->op, lhs, rhs);
    }
    if (e->left < ir->expression_count && int128_type(ir->expressions[e->left].type)) {
      if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return 0; }
      int32_t a_hi = -1, b_hi = -1;
      int32_t a_lo = ssa_expr(s, e->left, &a_hi, depth + 1);
      int32_t b_lo = (e->op == DYN_OP_SHL || e->op == DYN_OP_SHR)
                         ? ssa_expr(s, e->right, NULL, depth + 1)
                         : ssa_expr(s, e->right, &b_hi, depth + 1);
      return ssa_i128_binary(s, ir->expressions[e->left].type, (DynOperator)e->op, e->wrap,
                             a_lo, a_hi, b_lo, b_hi, second);
    }
    int32_t left = ssa_expr(s, e->left, NULL, depth + 1);
    int32_t right = ssa_expr(s, e->right, NULL, depth + 1);
    return ssa_binary(s, e, left, right);
  }
  case DYN_EXPR_CALL: case DYN_EXPR_INDIRECT_CALL:
    return ssa_call(s, e, second, depth, -1);
  case DYN_EXPR_ASM:
    return ssa_asm(s, e, depth);
  case DYN_EXPR_ASM_RESULT:
    if (e->integer >= 32 || s->asm_results[e->integer] < 0) { SSA_GIVE_UP(s); return 0; }
    return s->asm_results[e->integer];
  case DYN_EXPR_STRUCT: case DYN_EXPR_ARRAY: {
    if (s->ctx->literal_offsets && s->ctx->literal_offsets[id]) {
      if (s->ctx->wasm)
        return ssa_symbol(s, s->ctx->literal_offsets[id], SYM_GLOBAL, 0);
      return ssa_symbol(s, s->ctx->literals_symbol, SYM_LOCAL, s->ctx->literal_offsets[id] - 1);
    }
    int32_t address = ssa_temporary(s, e->type);
    ssa_initialize(s, address, e->type, id, depth + 1);
    return address;
  }
  case DYN_EXPR_ENUM: {
    if (!dyn_type_is_enum(e->type) || e->type - DYN_TYPE_ENUM_BASE >= ir->enum_count || e->integer >= ir->variant_count) break;
    const DynIrEnum *en = &ir->enums[e->type - DYN_TYPE_ENUM_BASE];
    const DynIrVariant *variant = &ir->variants[e->integer];
    if (!en->has_payload) {
      uint64_t tag = variant->tag;
      unsigned bits = integer_bits(en->tag_type);
      if (bits < 64) {
        tag &= (UINT64_C(1) << bits) - 1;
        if (signed_scalar(en->tag_type) && (tag >> (bits - 1) & 1)) tag |= UINT64_MAX << bits;
      }
      return ssa_const(s, tag, SC_INT);
    }
    int32_t address = ssa_temporary(s, e->type);
    uint32_t size, alignment;
    if (!layout(ir, e->type, &size, &alignment, 0)) break;
    ssa_emit(s, SO_ZEROMEM, SC_NONE, address, -1, -1, size, 0);
    ssa_store(s, address, -1, 1, 0, ssa_memory_type(ir, en->tag_type), ssa_const(s, variant->tag, SC_INT));
    if (variant->payload_type != DYN_TYPE_VOID && e->item_count > 0) {
      if (e->item_count != 1 || e->item_start >= ir->item_count) break;
      uint32_t tag_size = (memory_bits(en->tag_type) + 7) / 8, a = (uint32_t)en->payload_alignment;
      int32_t payload = ssa_add_offset(s, address, (tag_size + a - 1) & ~(a - 1));
      ssa_initialize(s, payload, variant->payload_type, ir->items[e->item_start].expression, depth + 1);
    }
    return address;
  }
  default:
    break;
  }
  SSA_GIVE_UP(s);
  return 0;
}
/* 64-bit add, subtract or multiply that panics on overflow. */
static int32_t ssa_checked(Ssa *s, SsaOp op, int32_t a, int32_t b, bool sign) {
  /* RISC-V has no overflow flags; its checks are always explicit. */
  if (!s->ctx->rv64) return ssa_emit(s, op, SC_INT, a, b, -1, 0, sign);
  SsaOp plain = op == SO_ADDO ? SO_ADD : op == SO_SUBO ? SO_SUB : SO_MUL;
  int32_t r = ssa_emit(s, plain, SC_INT, a, b, -1, 0, 0), zero = ssa_const(s, 0, SC_INT);
  if (op == SO_MULO) {
    if (s->ctx->rv32 || s->ctx->t32) {
      int32_t fits = ssa_emit(s, SO_MULOK32, SC_INT, a, b, -1, 0, sign);
      ssa_check(s, fits, zero, CC_NE, GUARD_OVERFLOW);
      return r;
    }
    int32_t high = ssa_emit(s, SO_MULH, SC_INT, a, b, -1, 0, sign);
    int32_t expected = sign ? ssa_emit(s, SO_SAR, SC_INT, r, ssa_const(s, 63, SC_INT), -1, 0, 0) : zero;
    ssa_check(s, high, expected, CC_E, GUARD_OVERFLOW);
  } else if (!sign) ssa_check(s, op == SO_ADDO ? r : a, op == SO_ADDO ? a : b, CC_AE, GUARD_OVERFLOW);
  else {
    /* Signed overflow: the result's sign differs from what the operands allow. */
    int32_t x = op == SO_ADDO ? ssa_emit(s, SO_XOR, SC_INT, a, r, -1, 0, 0) : ssa_emit(s, SO_XOR, SC_INT, a, b, -1, 0, 0);
    int32_t y = op == SO_ADDO ? ssa_emit(s, SO_XOR, SC_INT, b, r, -1, 0, 0) : ssa_emit(s, SO_XOR, SC_INT, a, r, -1, 0, 0);
    ssa_check(s, ssa_emit(s, SO_AND, SC_INT, x, y, -1, 0, 0), zero, CC_GE, GUARD_OVERFLOW);
  }
  return r;
}
static int32_t ssa_binary(Ssa *s, const DynIrExpr *e, int32_t left, int32_t right) {
  const DynIrProgram *ir = s->ir;
  DynType operand = ir->expressions[e->left].type;
  bool comparison = e->op >= DYN_OP_EQ && e->op <= DYN_OP_GE;
  if (float_type(operand)) {
    uint8_t cls = ssa_class(operand);
    if (comparison) {
      int32_t v = ssa_emit(s, SO_FCMP, SC_INT, left, right, -1, e->op - DYN_OP_EQ, 0);
      return v;
    }
    if (e->op == DYN_OP_REM) {
      int32_t items[6] = {left, 8, 0, right, 9, 0};
      int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, operand == DYN_TYPE_F32 ? 8 : 7, 1);
      if (s->failed) return 0;
      ssa_set_val_list(s, &s->values[call], ssa_list(s, items, 6)); ssa_set_val_count(s, &s->values[call], 2);
      s->calls = true;
      return ssa_emit(s, SO_RESULT, cls, call, -1, -1, X_XMM0, 0);
    }
    SsaOp op = e->op == DYN_OP_ADD ? SO_FADD : e->op == DYN_OP_SUB ? SO_FSUB : e->op == DYN_OP_MUL ? SO_FMUL :
               e->op == DYN_OP_DIV ? SO_FDIV : SO_COUNT;
    if (op == SO_COUNT) { SSA_GIVE_UP(s); return 0; }
    return ssa_emit(s, op, cls, left, right, -1, 0, 0);
  }
  if (comparison) {
    static const Cond signed_conditions[] = {CC_E, CC_NE, CC_L, CC_LE, CC_G, CC_GE};
    static const Cond unsigned_conditions[] = {CC_E, CC_NE, CC_B, CC_BE, CC_A, CC_AE};
    unsigned index = (unsigned)(e->op - DYN_OP_EQ);
    Cond condition = signed_scalar(storage_type(ir, operand)) ? signed_conditions[index] : unsigned_conditions[index];
    return ssa_compare(s, left, right, condition);
  }
  if (!integer_type(operand)) { SSA_GIVE_UP(s); return 0; }
  DynType type = e->type;
  bool sign = signed_scalar(type);
  unsigned bits = integer_bits(storage_type(ir, type));
  int32_t result;
  switch (e->op) {
  case DYN_OP_ADD: case DYN_OP_SUB: case DYN_OP_MUL: {
    SsaOp plain = e->op == DYN_OP_ADD ? SO_ADD : e->op == DYN_OP_SUB ? SO_SUB : SO_MUL;
    SsaOp checked = e->op == DYN_OP_ADD ? SO_ADDO : e->op == DYN_OP_SUB ? SO_SUBO : SO_MULO;
    if (e->wrap) return ssa_normalize(s, ssa_emit(s, plain, SC_INT, left, right, -1, 0, 0), type);
    if (bits == 64) return ssa_checked(s, checked, left, right, sign);
    /* Normalized narrow operands cannot overflow 64 bits; the narrowed result
       must equal the full one. */
    int32_t full = ssa_emit(s, plain, SC_INT, left, right, -1, 0, 0);
    result = ssa_normalize(s, full, type);
    ssa_check(s, result, full, CC_E, GUARD_OVERFLOW);
    return result;
  }
  case DYN_OP_DIV: case DYN_OP_REM: {
    ssa_check(s, right, ssa_const(s, 0, SC_INT), CC_NE, GUARD_DIVIDE);
    if (sign) {
      int32_t minimum = ssa_compare(s, left, ssa_const(s, UINT64_C(0) - (UINT64_C(1) << (bits - 1)), SC_INT), CC_E);
      int32_t negative_one = ssa_compare(s, right, ssa_const(s, UINT64_MAX, SC_INT), CC_E);
      int32_t both = ssa_emit(s, SO_AND, SC_INT, minimum, negative_one, -1, 0, 0);
      ssa_check(s, both, ssa_const(s, 0, SC_INT), CC_E, GUARD_DIVISION_OVERFLOW);
    }
    return ssa_emit(s, e->op == DYN_OP_DIV ? SO_DIV : SO_REM, SC_INT, left, right, -1, 0, sign);
  }
  case DYN_OP_SHL: case DYN_OP_SHR: {
    uint64_t raw_amt;
    if (ssa_is_const(s, right, &raw_amt)) {
      right = ssa_const(s, raw_amt & (bits - 1), SC_INT);
    } else {
      right = ssa_emit(s, SO_AND, SC_INT, right, ssa_const(s, bits - 1, SC_INT), -1, 0, 0); /* counts are masked */
    }
    SsaOp back = sign ? SO_SAR : SO_SHR;
    if (e->op == DYN_OP_SHR) return ssa_emit(s, back, SC_INT, left, right, -1, 0, 0);
    /* An unsigned left shift by a constant k overflows exactly when the
       operand is at least 2^(bits - k): one compare instead of shifting back. */
    uint64_t amount;
    if (!sign && !e->wrap && ssa_is_const(s, right, &amount) && amount > 0 && amount < bits) {
      ssa_check(s, left, ssa_const(s, UINT64_C(1) << (bits - amount), SC_INT), CC_B, GUARD_OVERFLOW);
      return ssa_emit(s, SO_SHL, SC_INT, left, right, -1, 0, 0);
    }
    int32_t shifted = ssa_emit(s, SO_SHL, SC_INT, left, right, -1, 0, 0);
    if (e->wrap) return ssa_normalize(s, shifted, type);
    int32_t restored = ssa_emit(s, back, SC_INT, shifted, right, -1, 0, 0);
    ssa_check(s, restored, left, CC_E, GUARD_OVERFLOW);
    if (bits == 64) return shifted;
    result = ssa_normalize(s, shifted, type);
    ssa_check(s, result, shifted, CC_E, GUARD_OVERFLOW);
    return result;
  }
  case DYN_OP_BIT_AND: return ssa_emit(s, SO_AND, SC_INT, left, right, -1, 0, 0);
  case DYN_OP_BIT_OR: return ssa_emit(s, SO_OR, SC_INT, left, right, -1, 0, 0);
  case DYN_OP_BIT_XOR: return ssa_emit(s, SO_XOR, SC_INT, left, right, -1, 0, 0);
  default:
    SSA_GIVE_UP(s);
    return 0;
  }
}
/* Exactly `size` bytes at address + offset, zero-extended, never reading past them. */
static int32_t ssa_load_bytes(Ssa *s, int32_t address, uint32_t offset, uint32_t size) {
  int32_t result = -1;
  uint32_t done = 0;
  while (done < size) {
    uint32_t width = size - done >= 8 ? 8 : size - done >= 4 ? 4 : size - done >= 2 ? 2 : 1;
    int32_t piece = ssa_load(s, address, -1, 1, offset + done, SSA_MEM(width * 8, 0, 0));
    if (done) piece = ssa_emit(s, SO_SHL, SC_INT, piece, ssa_const(s, done * 8, SC_INT), -1, 0, 0);
    result = result < 0 ? piece : ssa_emit(s, SO_OR, SC_INT, result, piece, -1, 0, 0);
    done += width;
  }
  return result < 0 ? ssa_const(s, 0, SC_INT) : result;
}
void ssa_store_bytes(Ssa *s, int32_t address, uint32_t offset, uint32_t size, int32_t value) {
  uint32_t done = 0;
  while (done < size) {
    uint32_t width = size - done >= 8 ? 8 : size - done >= 4 ? 4 : size - done >= 2 ? 2 : 1;
    int32_t piece = done ? ssa_emit(s, SO_SHR, SC_INT, value, ssa_const(s, done * 8, SC_INT), -1, 0, 0) : value;
    ssa_store(s, address, -1, 1, offset + done, SSA_MEM(width * 8, 0, 0), piece);
    done += width;
  }
}
/* Call arguments are triples in the value's list: value, location, bytes.
   Locations: 0-5 GP argument registers, 8-15 XMM registers, 32 the indirect
   target (RAX), 64 + offset an outgoing stack slot. bytes > 0 copies that many
   bytes from the address in value to the stack slot. ILP32 instead uses
   {value, SSA_ILP32_PART + AbiPart.cls, AbiPart.leaf}; only the indirect target
   retains the common {value, SSA_TARGET, 0} encoding. */
static void ssa_argument(Ssa *s, SsaArguments *list, int32_t value, int32_t location, int32_t bytes) {
  list->items = ssa_grow_words(s, list->items, &list->capacity, list->count, list->count + 3);
  if (s->failed) return;
  list->items[list->count++] = value; list->items[list->count++] = location; list->items[list->count++] = bytes;
}
/* LP64D keeps 32-bit values sign-extended in registers, unsigned ones too. */
static int32_t ssa_rv_word(Ssa *s, int32_t value, DynType leaf) {
  if (!s->ctx->rv64 || storage_type(s->ir, leaf) != DYN_TYPE_U32) return value;
  return ssa_emit(s, SO_EXT, SC_INT, value, -1, -1, 32, 1);
}
static void ssa_pass(Ssa *s, SsaArguments *list, DynType type, int32_t value, int32_t second,
                     AbiPart *parts, unsigned count, uint32_t *stack) {
  const DynIrProgram *ir = s->ir;
  if (s->ctx->rv32 || s->ctx->t32) {
    /* Keep ABI pair/split classes distinct from SSA_TARGET and SSA_STACK.
       The slot emitter assigns outgoing offsets with stack_slot. */
    if ((!scalar(ir, type) && !pair_value(type) && !aggregate(ir, type)) ||
        list->count / 3 + count > 512 || (pair_value(type) && second < 0)) { SSA_GIVE_UP(s); return; }
    for (unsigned i = 0; i < count; ++i) {
      int32_t part = aggregate(ir, type)
        ? (float_type(parts[i].leaf)
           ? ssa_load(s, value, -1, 1, parts[i].offset, SSA_MEM(parts[i].size * 8, 0, 1))
           : ssa_load_bytes(s, value, parts[i].offset, parts[i].size))
        : i ? second : value;
      ssa_argument(s, list, ssa_normalize(s, part, parts[i].leaf),
                   SSA_ILP32_PART + parts[i].cls, parts[i].leaf);
    }
    return;
  }
  if (s->ctx->a64) {
    /* AAPCS64 stack parts take their own slots: eight bytes on Linux, natural
       size on Apple. bytes = -width marks a stack store of that width. */
    for (unsigned i = 0; i < count; ++i) {
      bool floating = float_type(storage_type(ir, parts[i].leaf)) || parts[i].cls >= 8;
      int32_t part;
      if (aggregate(ir, type))
        part = floating ? ssa_load(s, value, -1, 1, parts[i].offset, SSA_MEM(parts[i].size == 4 ? 32 : 64, 0, 1))
                        : ssa_load_bytes(s, value, parts[i].offset, parts[i].size);
      else {
        part = i ? second : value;
        /* Windows on Arm variadic calls pass floats in integer registers. */
        if (float_type(type) && parts[i].cls >= 0 && parts[i].cls < 8) part = ssa_emit(s, SO_BITS, SC_INT, part, -1, -1, 0, 0);
      }
      if (parts[i].cls >= 0) { ssa_argument(s, list, part, parts[i].cls, 0); continue; }
      uint32_t at = stack_slot(s->ctx, &parts[i], stack);
      ssa_argument(s, list, part, SSA_STACK + (int32_t)at, -(int32_t)stack_width(s->ctx, &parts[i]));
    }
    return;
  }
  if (aggregate(ir, type)) {
    uint32_t size, alignment;
    if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    if (count && parts[0].cls < 0 && !raw_aggregate(ir, type)) {
      /* Memory class: a snapshot now, copied to the outgoing area at the call.
         Arrays and payload enums instead pass each leaf, in a register or
         its own eight-byte slot, as the tree emitter does. A stable local
         needs no snapshot. */
      /* System V: up to 64 bytes, as eight-byte words in consecutive slots,
         the same bytes the copy would put there. Reading them now is the
         snapshot, and forwarding can build each word in registers from a
         literal's stores instead of reloading them wider (ssa_compose_load). */
      if (size <= 64 && alignment <= 8 && !s->ctx->win64 && !s->ctx->rv64 && !s->ctx->darwin) {
        for (uint32_t offset = 0; offset < size; offset += 8) {
          int32_t word = ssa_load_bytes(s, value, offset, size - offset < 8 ? size - offset : 8);
          ssa_argument(s, list, word, SSA_STACK + (int32_t)*stack, 0);
          *stack += 8;
        }
        return;
      }
      int32_t copy = value;
      if (!s->stable_argument) {
        copy = ssa_temporary(s, type);
        ssa_copy_aggregate(s, copy, value, size, alignment);
      }
      ssa_argument(s, list, copy, SSA_STACK + (int32_t)*stack, (int32_t)size);
      *stack += (size + 7) / 8 * 8;
      return;
    }
    for (unsigned i = 0; i < count; ++i) {
      int32_t part;
      if (parts[i].cls >= 8)
        part = ssa_load(s, value, -1, 1, parts[i].offset, SSA_MEM(parts[i].size == 4 ? 32 : 64, 0, 1));
      else part = ssa_rv_word(s, ssa_load_bytes(s, value, parts[i].offset, parts[i].size), parts[i].leaf);
      if (parts[i].cls >= 0) ssa_argument(s, list, part, parts[i].cls, 0);
      else {
        /* LP64 permits a two-word aggregate to straddle a7 and the stack.
           Its spilled word consumes a slot before subsequent arguments. */
        ssa_argument(s, list, part, SSA_STACK + (int32_t)*stack, 0);
        *stack += 8;
      }
    }
    return;
  }
  for (unsigned i = 0; i < count; ++i) {
    int32_t part = i ? second : value;
    /* RISC-V passes floats in integer registers once the float ones run out. */
    if (float_type(type) && parts[i].cls >= 0 && parts[i].cls < 8) part = ssa_emit(s, SO_BITS, SC_INT, part, -1, -1, 0, 0);
    part = ssa_rv_word(s, part, parts[i].leaf);
    if (parts[i].cls >= 0) ssa_argument(s, list, part, parts[i].cls, 0);
    else { ssa_argument(s, list, part, SSA_STACK + (int32_t)*stack, 0); *stack += 8; }
  }
}
/* Target register result plan, after abi_memory has ruled out sret.
   Preserve exact offsets, tail sizes and leaves; aux names the integer or
   floating result bank (0/1 core, X_XMM0 + n floating). */
bool ssa_struct_parts(Ssa *s, DynType type, SsaPart *parts, unsigned *count) {
  const DynIrProgram *ir = s->ir;
  uint32_t size, alignment;
  if (!layout(ir, type, &size, &alignment, 0) || abi_memory(s->ctx, ir, type)) return false;
  uint32_t fsize = 0;
  if (fallible_reg_return(s->ctx, ir, type, &fsize)) {
    unsigned words = (fsize + 7) / 8;
    for (unsigned i = 0; i < words; ++i)
      parts[i] = (SsaPart){i * 8, fsize - i * 8 > 8 ? 8 : fsize - i * 8, (int)i, false, DYN_TYPE_U64};
    *count = words;
    return true;
  }
  if (s->ctx->win64) {
    /* Microsoft x64 returns 1, 2, 4 and 8-byte structs in RAX. */
    *count = 1;
    parts[0] = (SsaPart){0, size, 0, false, DYN_TYPE_U64};
    return true;
  }
  if (s->ctx->rv64 || s->ctx->rv32) {
    /* RISC-V flattens up to two leaves into integer and float registers. */
    AbiPart abi[4]; unsigned gp = 0, fp = 0; bool indirect;
    if (!abi_assign(s->ctx, ir, type, &gp, &fp, abi, count, 4, &indirect) || indirect || *count > 2) return false;
    unsigned integers = 0, floats = 0;
    for (unsigned i = 0; i < *count; ++i) {
      bool fl = abi[i].cls >= 8;
      parts[i] = (SsaPart){abi[i].offset, abi[i].size, fl ? X_XMM0 + (int)floats++ : (int)integers++, fl, abi[i].leaf};
    }
    return true;
  }
  if (s->ctx->a64 || s->ctx->t32) {
    DynType element; unsigned members;
    if (!s->ctx->soft_float && !(s->ctx->t32 && backend_rv_variadic) && a64_struct_hfa(ir, type, &element, &members)) {
      unsigned bytes = memory_bits(element) / 8;
      for (unsigned i = 0; i < members; ++i) parts[i] = (SsaPart){i * bytes, bytes, X_XMM0 + (int)i, true, element};
      *count = members;
      return true;
    }
    unsigned word = s->ctx->t32 ? 4 : 8;
    *count = (size + word - 1) / word;
    for (unsigned i = 0; i < *count; ++i) parts[i] = (SsaPart){i * word, size - i * word > word ? word : size - i * word, (int)i, false, word == 4 ? DYN_TYPE_U32 : DYN_TYPE_U64};
    return true;
  }
  if (raw_aggregate(ir, type)) {
    if (s->ctx->rv32 || s->ctx->t32) return false;
    /* System V x86-64: integer leaves in RAX, RDX, RCX and float leaves in
       XMM0, XMM1, then st(0) and st(1). A return carries four parts. */
    ArrayPart leaves[512]; unsigned n = 0, integers = 0, floats = 0;
    if (!array_parts(ir, type, 0, leaves, &n, 0) || n > 4) return false;
    for (unsigned i = 0; i < n; ++i) {
      bool fl = float_type(leaves[i].type);
      if (fl ? floats == 4 : integers == 3) return false;
      int aux = !fl ? (int)integers++ : floats < 2 ? X_XMM0 + (int)floats++ : X_X87 + (int)(floats++ - 2);
      parts[i] = (SsaPart){leaves[i].offset, (memory_bits(leaves[i].type) + 7) / 8, aux, fl, leaves[i].type};
    }
    *count = n;
    return true;
  }
  unsigned cls[2], integers = 0, floats = 0;
  if (!abi_value(ir, type, count, cls)) return false;
  for (unsigned i = 0; i < *count; ++i) {
    bool fl = cls[i] == 2;
    parts[i] = (SsaPart){i * 8, size - i * 8 > 8 ? 8 : size - i * 8, fl ? X_XMM0 + (int)floats++ : (int)integers++, fl, DYN_TYPE_U64};
  }
  return true;
}
/* Shared call identity and scoped ABI classification. No mode survives into
   recursive expression construction (including callbacks and packed values). */
DynType ssa_call_type(Ssa *s, const DynIrExpr *e, const SsaCallPlan *p, unsigned i) {
  if (i < p->fixed) return p->indirect ? s->ir->fn_type_params[p->start+i] : s->ir->params[p->start+i].type;
  return p->packed ? p->packed_type : s->ir->expressions[s->ir->items[e->item_start+i].expression].type;
}
bool ssa_call_memory(Ssa *s, DynType type, bool base) {
  bool saved = backend_rv_variadic;
  backend_rv_variadic = base;
  bool memory = abi_memory(s->ctx, s->ir, type);
  backend_rv_variadic = saved;
  return memory;
}
bool ssa_call_parts(Ssa *s, DynType type, bool mode, unsigned *gp, unsigned *fp,
                           AbiPart *parts, unsigned *count, unsigned capacity, bool *indirect) {
  bool saved = backend_rv_variadic;
  backend_rv_variadic = mode;
  bool ok = abi_assign(s->ctx, s->ir, type, gp, fp, parts, count, capacity, indirect);
  backend_rv_variadic = saved;
  return ok;
}
bool ssa_call_result_parts(Ssa *s, DynType type, bool base, SsaPart *parts, unsigned *count) {
  bool saved = backend_rv_variadic;
  backend_rv_variadic = base;
  bool ok = ssa_struct_parts(s, type, parts, count);
  backend_rv_variadic = saved;
  return ok;
}
bool ssa_call_plan(Ssa *s, const DynIrExpr *e, SsaCallPlan *p) {
  const DynIrProgram *ir = s->ir;
  *p = (SsaCallPlan){0};
  p->indirect = e->kind == DYN_EXPR_INDIRECT_CALL;
  if ((!p->indirect && e->kind != DYN_EXPR_CALL) || e->item_count > 512 ||
      (uint64_t)e->item_start+e->item_count > ir->item_count || !abi_supported(ir,e->type)) return false;
  DynType result;
  if (p->indirect) {
    if (e->integer >= ir->fn_type_count || e->left >= ir->expression_count) return false;
    const DynIrFnType *f = &ir->fn_types[e->integer];
    p->start=f->param_start; p->fixed=f->param_count; p->variadic=f->variadic; result=f->return_type;
    if ((uint64_t)p->start+p->fixed > ir->fn_type_param_count) return false;
  } else {
    if (e->integer >= ir->function_count) return false;
    const DynIrFunction *f = &ir->functions[e->integer];
    if (f->generic || f->is_main || !s->ctx->function_symbols[e->integer]) return false;
    p->start=f->param_start; p->fixed=f->param_count; result=f->return_type;
    p->packed=f->variadic && !f->foreign; p->variadic=f->variadic && f->foreign;
    p->packed_type=f->variadic_type;
    if ((uint64_t)p->start+p->fixed > ir->param_count || (p->packed && !ssa_packed_type(ir,f))) return false;
  }
  if (result != e->type || p->fixed > e->item_count ||
      (!p->packed && !p->variadic && p->fixed != e->item_count)) return false;
  p->groups=p->packed ? p->fixed+1 : e->item_count;
  if (p->groups > 512) return false;
  for (unsigned i=0;i<e->item_count;++i)
    if (ir->items[e->item_start+i].expression >= ir->expression_count) return false;
  p->sret=ssa_call_memory(s,result,s->ctx->t32 && p->variadic);
  if (dyn_type_is_struct(result) && !p->sret) {
    SsaPart results[4]; unsigned count;
    if (!ssa_call_result_parts(s,result,s->ctx->t32 && p->variadic,results,&count)) return false;
  }
  /* Source, group and flattened limits are independent; the indirect target
     is an additional operand, so a full plan may have 513 call operands. */
  unsigned gp=p->sret ? 1 : 0, fp=0, total=gp;
  AbiPart parts[512];
  for (unsigned i=0;i<p->groups;++i) {
    DynType t=ssa_call_type(s,e,p,i);
    if (!abi_supported(ir,t)) return false;
    if (p->variadic && i>=p->fixed && t!=DYN_TYPE_I32 && t!=DYN_TYPE_U32 &&
        t!=DYN_TYPE_I64 && t!=DYN_TYPE_U64 && t!=DYN_TYPE_ISIZE && t!=DYN_TYPE_USIZE &&
        t!=DYN_TYPE_F64 && !dyn_type_is_pointer(t)) return false;
    unsigned n; bool indirect;
    if (!ssa_call_parts(s,t,p->variadic && (s->ctx->t32 || i>=p->fixed),&gp,&fp,parts,&n,512-total,&indirect) || n>512-total) return false;
    total+=n;
  }
  return true;
}
/* Interprocedural return-length summary: if every return path of a slice-
   returning callee produces a slice of length equal to an unmodified usize
   parameter `p` (via #slice(ptr, param_p) or an empty zero local under
   `param_p == 0`), return `p` so direct callers can reuse the length argument
   directly instead of losing its identity across the call boundary. */
typedef struct {
  const DynIrProgram *ir;
  const DynIrFunction *f;
  uint32_t param_mask;    /* candidate param bitmask (usize params) */
  uint32_t ok_mask;       /* intersection of params matching all returns */
  uint32_t mutated_mask;  /* params assigned or address-taken */
  uint32_t zero_locals[16];
  uint32_t zero_count;
  uint32_t budget;
  bool seen_return;
  bool failed;
} SsaSliceLenScan;
static int32_t ssa_scan_param_index(const SsaSliceLenScan *sc, uint64_t local_id) {
  for (uint32_t i = 0; i < sc->f->param_count && i < 16; ++i)
    if (sc->ir->params[sc->f->param_start + i].local_id == local_id) return (int32_t)i;
  return -1;
}
static void ssa_scan_invalidate_local(SsaSliceLenScan *sc, uint64_t local_id) {
  int32_t pi = ssa_scan_param_index(sc, local_id);
  if (pi >= 0) sc->mutated_mask |= 1u << (unsigned)pi;
  for (uint32_t i = 0; i < sc->zero_count; ++i)
    if (sc->zero_locals[i] == local_id) { sc->zero_locals[i] = UINT32_MAX; }
}
static void ssa_scan_expr_mut(SsaSliceLenScan *sc, DynExprId id, unsigned depth) {
  if (sc->failed || depth > 16 || id >= sc->ir->expression_count || !sc->budget) { if (!sc->budget) sc->failed = true; return; }
  --sc->budget;
  const DynIrExpr *e = &sc->ir->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left < sc->ir->expression_count &&
      sc->ir->expressions[e->left].kind == DYN_EXPR_NAME)
    ssa_scan_invalidate_local(sc, sc->ir->expressions[e->left].integer);
  if (e->left < sc->ir->expression_count) ssa_scan_expr_mut(sc, e->left, depth + 1);
  if (e->right < sc->ir->expression_count) ssa_scan_expr_mut(sc, e->right, depth + 1);
  if (e->kind == DYN_EXPR_SLICE && e->integer < sc->ir->expression_count)
    ssa_scan_expr_mut(sc, (DynExprId)e->integer, depth + 1);
  if (e->item_count && (uint64_t)e->item_start + e->item_count <= sc->ir->item_count)
    for (uint32_t i = 0; i < e->item_count; ++i)
      ssa_scan_expr_mut(sc, sc->ir->items[e->item_start + i].expression, depth + 1);
}
static uint32_t ssa_scan_zero_cond(const SsaSliceLenScan *sc, DynExprId id) {
  if (id >= sc->ir->expression_count) return 0;
  const DynIrExpr *e = &sc->ir->expressions[id];
  if (e->kind != DYN_EXPR_BINARY || e->op != DYN_OP_EQ ||
      e->left >= sc->ir->expression_count || e->right >= sc->ir->expression_count) return 0;
  const DynIrExpr *l = &sc->ir->expressions[e->left], *r = &sc->ir->expressions[e->right];
  int32_t pi = -1;
  if (l->kind == DYN_EXPR_NAME && r->kind == DYN_EXPR_INT && r->integer == 0) pi = ssa_scan_param_index(sc, l->integer);
  else if (r->kind == DYN_EXPR_NAME && l->kind == DYN_EXPR_INT && l->integer == 0) pi = ssa_scan_param_index(sc, r->integer);
  return pi >= 0 ? (1u << (unsigned)pi) : 0;
}
static void ssa_scan_stmts(SsaSliceLenScan *sc, uint32_t start, uint32_t count, uint32_t zero_mask, unsigned depth) {
  if (sc->failed || depth > 16 || (uint64_t)start + count > sc->ir->child_count) { sc->failed = true; return; }
  for (uint32_t i = 0; i < count && !sc->failed; ++i) {
    if (!sc->budget) { sc->failed = true; return; }
    --sc->budget;
    uint32_t sid = sc->ir->children[start + i];
    if (sid >= sc->ir->statement_count) { sc->failed = true; return; }
    const DynIrStmt *st = &sc->ir->statements[sid];
    if (st->expression < sc->ir->expression_count) ssa_scan_expr_mut(sc, st->expression, 0);
    if (st->target < sc->ir->expression_count) ssa_scan_expr_mut(sc, st->target, 0);
    if (st->kind == DYN_STMT_LOCAL) {
      if (st->expression == DYN_NO_EXPR && sc->zero_count < 16 &&
          st->local_id >= sc->f->local_start && st->local_id - sc->f->local_start < sc->f->local_count &&
          dyn_type_is_slice(sc->ir->locals[st->local_id].type))
        sc->zero_locals[sc->zero_count++] = st->local_id;
    } else if (st->kind == DYN_STMT_ASSIGN) {
      if (st->target == DYN_NO_EXPR) ssa_scan_invalidate_local(sc, st->local_id);
      else if (st->target < sc->ir->expression_count && sc->ir->expressions[st->target].kind == DYN_EXPR_NAME)
        ssa_scan_invalidate_local(sc, sc->ir->expressions[st->target].integer);
    } else if (st->kind == DYN_STMT_RETURN) {
      sc->seen_return = true;
      DynExprId eid = st->expression;
      while (eid < sc->ir->expression_count && sc->ir->expressions[eid].kind == DYN_EXPR_CONVERT &&
             dyn_type_is_slice(sc->ir->expressions[eid].type))
        eid = sc->ir->expressions[eid].left;
      if (eid >= sc->ir->expression_count) { sc->ok_mask = 0; sc->failed = true; return; }
      const DynIrExpr *re = &sc->ir->expressions[eid];
      uint32_t ret_mask = 0;
      if (re->kind == DYN_EXPR_SLICE && re->right == DYN_NO_EXPR &&
          (DynExprId)re->integer < sc->ir->expression_count) {
        const DynIrExpr *le = &sc->ir->expressions[(DynExprId)re->integer];
        if (le->kind == DYN_EXPR_NAME) {
          int32_t pi = ssa_scan_param_index(sc, le->integer);
          if (pi >= 0) ret_mask = 1u << (unsigned)pi;
        }
      } else if (re->kind == DYN_EXPR_NAME) {
        for (uint32_t z = 0; z < sc->zero_count; ++z)
          if (sc->zero_locals[z] == re->integer) { ret_mask = zero_mask; break; }
      }
      sc->ok_mask &= ret_mask;
      if (!sc->ok_mask) { sc->failed = true; return; }
    } else if (st->kind == DYN_STMT_IF) {
      uint32_t then_zero = zero_mask | ssa_scan_zero_cond(sc, st->expression);
      ssa_scan_stmts(sc, st->body_start, st->body_count, then_zero, depth + 1);
      ssa_scan_stmts(sc, st->else_start, st->else_count, zero_mask, depth + 1);
    } else {
      if (st->kind == DYN_STMT_FOR) {
        ssa_scan_invalidate_local(sc, st->local_id);
        if (st->for_index) ssa_scan_invalidate_local(sc, st->local_id + 1);
      }
      ssa_scan_stmts(sc, st->body_start, st->body_count, zero_mask, depth + 1);
      ssa_scan_stmts(sc, st->else_start, st->else_count, zero_mask, depth + 1);
      if ((uint64_t)st->case_arm_start + st->case_arm_count <= sc->ir->case_arm_count)
        for (uint32_t j = 0; j < st->case_arm_count; ++j)
          ssa_scan_stmts(sc, sc->ir->case_arms[st->case_arm_start + j].body_start,
                         sc->ir->case_arms[st->case_arm_start + j].body_count, zero_mask, depth + 1);
    }
  }
}
static int32_t ssa_callee_slice_len_param(const DynIrProgram *ir, const DynIrFunction *f) {
  if (!f || f->foreign || f->generic || f->variadic || !dyn_type_is_slice(f->return_type) ||
      !f->param_count || f->param_count > 16 || !f->body_count ||
      (uint64_t)f->param_start + f->param_count > ir->param_count) return -1;
  uint32_t mask = 0;
  for (uint32_t i = 0; i < f->param_count; ++i)
    if (storage_type(ir, ir->params[f->param_start + i].type) == DYN_TYPE_USIZE) mask |= 1u << i;
  if (!mask) return -1;
  SsaSliceLenScan sc = {.ir = ir, .f = f, .param_mask = mask, .ok_mask = mask, .budget = 256};
  ssa_scan_stmts(&sc, f->body_start, f->body_count, 0, 0);
  uint32_t final = sc.failed || !sc.seen_return ? 0 : (sc.ok_mask & ~sc.mutated_mask);
  for (uint32_t i = 0; i < f->param_count; ++i)
    if (final & (1u << i)) return (int32_t)i;
  return -1;
}
uint8_t ssa_compute_region_queries_live(const DynIrProgram *ir) {
  uint8_t mask = 1;
  uint32_t stats_fn = UINT32_MAX, used_fn = UINT32_MAX, allocs_fn = UINT32_MAX;
  for (size_t i = 0; i < ir->function_count; ++i) {
    const char *nm = ir->functions[i].link_name ? ir->functions[i].link_name : ir->functions[i].name;
    if (!nm || nm[0] != 'd' || nm[1] != 'y' || nm[2] != 'n' || nm[3] != '_') continue;
    if (!strcmp(nm, "dyn_region_set_stats")) stats_fn = (uint32_t)i;
    else if (!strcmp(nm, "dyn_region_used")) used_fn = (uint32_t)i;
    else if (!strcmp(nm, "dyn_region_allocs")) allocs_fn = (uint32_t)i;
  }
  if (stats_fn != UINT32_MAX || used_fn != UINT32_MAX || allocs_fn != UINT32_MAX) {
    const DynIrExpr *exprs = ir->expressions;
    size_t n = ir->expression_count;
    for (size_t i = 0; i < n; ++i) {
      uint8_t kind = exprs[i].kind;
      if (kind != DYN_EXPR_CALL && kind != DYN_EXPR_FUNCTION) continue;
      uint64_t fn = exprs[i].integer;
      if (fn == stats_fn) mask |= 2;
      else if (fn == used_fn) mask |= 4;
      else if (fn == allocs_fn) mask |= 8;
      if (mask == 15) break;
    }
  }
  return mask;
}
static uint8_t ssa_region_queries_live(Ssa *s) {
  if (s->stats_live) return s->stats_live;
  if (s->ctx && s->ctx->region_queries_live) {
    s->stats_live = s->ctx->region_queries_live;
    return s->stats_live;
  }
  uint8_t mask = ssa_compute_region_queries_live(s->ir);
  s->stats_live = mask;
  if (s->ctx && !s->ctx->shard) s->ctx->region_queries_live = mask;
  return mask;
}
static int32_t ssa_call(Ssa *s, const DynIrExpr *e, int32_t *second, unsigned depth, int32_t destination) {
  const DynIrProgram *ir = s->ir;
  BackendContext *ctx = s->ctx;
  bool indirect = e->kind == DYN_EXPR_INDIRECT_CALL;
  if (e->item_count > 512 || (uint64_t)e->item_start + e->item_count > ir->item_count) { SSA_GIVE_UP(s); return 0; }
  DynType result = e->type;
  if (!abi_supported(ir, result)) { SSA_GIVE_UP(s); return 0; }
  SsaCallPlan plan = {0};
  bool ilp32 = ctx->rv32 || ctx->t32;
  if (ilp32 && !ssa_call_plan(s,e,&plan)) { SSA_GIVE_UP(s); return 0; }
  bool sret = ilp32 ? plan.sret : abi_memory(ctx, ir, result);
  const DynIrFunction *callee = NULL;
  unsigned fixed;
  bool packed = false;
  DynType pack_type = DYN_TYPE_VOID;
  int32_t target = -1;
  if (indirect) {
    if (e->integer >= ir->fn_type_count) { SSA_GIVE_UP(s); return 0; }
    const DynIrFnType *signature = &ir->fn_types[e->integer];
    if (!ilp32 && (signature->variadic ? signature->param_count > e->item_count : signature->param_count != e->item_count)) {
      SSA_GIVE_UP(s); return 0;
    }
    fixed = signature->param_count;
  } else {
    if (e->integer >= ir->function_count) { SSA_GIVE_UP(s); return 0; }
    callee = &ir->functions[e->integer];
    if (callee->generic || callee->is_main || !ctx->function_symbols[e->integer] ||
        (!callee->variadic && callee->param_count != e->item_count) || callee->param_count > e->item_count) { SSA_GIVE_UP(s); return 0; }
    fixed = callee->param_count;
    packed = callee->variadic && !callee->foreign;
    if (packed) {
      if (!ssa_packed_type(ir, callee)) { SSA_GIVE_UP(s); return 0; }
      pack_type = ir->slices[callee->variadic_type - DYN_TYPE_SLICE_BASE].element;
    }
  }
  if (callee && isa_math_supported(ctx, callee->math_intrinsic, result)) {
    DynMathIntrinsic kind = callee->math_intrinsic;
    unsigned count = kind == DYN_MATH_INTRINSIC_FMA ? 3 : kind == DYN_MATH_INTRINSIC_COPYSIGN ? 2 : 1;
    if (callee->variadic || callee->return_type != result || callee->param_count != count || e->item_count != count ||
        (uint64_t)callee->param_start + count > ir->param_count) { SSA_GIVE_UP(s); return 0; }
    for (unsigned i = 0; i < count; ++i) {
      uint32_t argument = ir->items[e->item_start + i].expression;
      if (argument >= ir->expression_count || ir->expressions[argument].type != result ||
          ir->params[callee->param_start + i].type != result) { SSA_GIVE_UP(s); return 0; }
    }
    int32_t operands[3] = {-1, -1, -1};
    for (unsigned i = 0; i < count; ++i)
      operands[i] = ssa_expr(s, ir->items[e->item_start + i].expression, NULL, depth + 1);
    if (kind == DYN_MATH_INTRINSIC_COPYSIGN && !ctx->wasm) {
      int32_t magnitude = ssa_emit(s, SO_BITS, SC_INT, operands[0], -1, -1, 0, 0);
      int32_t sign = ssa_emit(s, SO_BITS, SC_INT, operands[1], -1, -1, 0, 0);
      uint64_t mask = UINT64_C(1) << (result == DYN_TYPE_F32 ? 31 : 63);
      magnitude = ssa_emit(s, SO_AND, SC_INT, magnitude, ssa_const(s, ~mask, SC_INT), -1, 0, 0);
      sign = ssa_emit(s, SO_AND, SC_INT, sign, ssa_const(s, mask, SC_INT), -1, 0, 0);
      int32_t bits = ssa_emit(s, SO_OR, SC_INT, magnitude, sign, -1, 0, 0);
      return ssa_emit(s, SO_BITS, ssa_class(result), bits, -1, -1, 0, 0);
    }
    return ssa_emit(s, SO_MATH, ssa_class(result), operands[0], operands[1], operands[2], kind, 0);
  }
  if (callee && (callee->math_intrinsic == DYN_MATH_INTRINSIC_CLZ ||
                 callee->math_intrinsic == DYN_MATH_INTRINSIC_CTZ ||
                 callee->math_intrinsic == DYN_MATH_INTRINSIC_POPCNT) &&
      !ctx->rv64 && !ctx->rv32 && !ctx->t32 &&
      !callee->variadic && callee->param_count == 1 && e->item_count == 1 &&
      callee->param_start < ir->param_count && result == DYN_TYPE_U32) {
    DynMathIntrinsic kind = callee->math_intrinsic;
    bool hw_ok = kind != DYN_MATH_INTRINSIC_POPCNT || ctx->wasm ||
                 (ctx->a64 && !ctx->no_float) || (!ctx->a64 && ctx->avx2);
    if (hw_ok) {
      DynType p0 = ir->params[callee->param_start].type;
      unsigned bwidth = (p0 == DYN_TYPE_U8 || p0 == DYN_TYPE_I8) ? 8 :
                        (p0 == DYN_TYPE_U16 || p0 == DYN_TYPE_I16) ? 16 :
                        (p0 == DYN_TYPE_U32 || p0 == DYN_TYPE_I32) ? 32 :
                        (p0 == DYN_TYPE_U64 || p0 == DYN_TYPE_I64) ? 64 :
                        (p0 == DYN_TYPE_USIZE || p0 == DYN_TYPE_ISIZE) ? (ctx->wasm ? 32 : 64) : 0;
      if (bwidth) {
        int32_t op0 = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
        int32_t res = ssa_emit(s, SO_BITOP, SC_INT, op0, -1, -1, (int64_t)kind, (int64_t)bwidth);
        s->values[res].w32 = true;
        return res;
      }
    }
  }
  if (callee && callee->math_intrinsic >= DYN_MATH_INTRINSIC_SIMD_MIN &&
      callee->math_intrinsic <= DYN_MATH_INTRINSIC_SIMD_DOT &&
      !ctx->no_float && !ctx->rv64 && !ctx->rv32 && !ctx->t32 &&
      !callee->variadic && (uint64_t)callee->param_start + callee->param_count <= ir->param_count &&
      e->item_count == callee->param_count) {
    DynMathIntrinsic kind = callee->math_intrinsic;
    DynType vtype = kind == DYN_MATH_INTRINSIC_SIMD_SELECT ? result : ir->params[callee->param_start].type;
    if (kind == DYN_MATH_INTRINSIC_SIMD_FMA || kind == DYN_MATH_INTRINSIC_SIMD_SELECT) {
      bool hw_ok = kind == DYN_MATH_INTRINSIC_SIMD_FMA
                       ? (!ctx->wasm && (ctx->fma || ctx->a64) && (vtype == DYN_TYPE_F32X4 || vtype == DYN_TYPE_F64X2))
                       : (dyn_simd_bytes(vtype) == 16);
      if (hw_ok) {
        int64_t sop = 64 + (int64_t)(kind - DYN_MATH_INTRINSIC_SIMD_MIN);
        int32_t a0 = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
        int32_t a1 = ssa_expr(s, ir->items[e->item_start + 1].expression, NULL, depth + 1);
        int32_t a2 = ssa_expr(s, ir->items[e->item_start + 2].expression, NULL, depth + 1);
        int32_t v0 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, a0, -1, -1, 0, 0);
        int32_t v1 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, a1, -1, -1, 0, 0);
        int32_t v2 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, a2, -1, -1, 0, 0);
        int32_t res = ssa_emit(s, SO_VOP, SC_V128, v0, v1, v2, (int64_t)vtype, sop);
        int32_t dst = destination >= 0 ? destination : ssa_temporary(s, result);
        ssa_emit(s, SO_VSTORE_VEC, SC_NONE, dst, -1, res, 0, 0);
        return dst;
      }
    } else if (kind == DYN_MATH_INTRINSIC_SIMD_MOVEMASK) {
      unsigned ebytes = dyn_simd_bytes(vtype) / dyn_simd_lanes(vtype);
      if (dyn_simd_bytes(vtype) == 16 && (ebytes == 1 || (ctx->wasm && ebytes == 2) || ebytes == 4 || ebytes == 8)) {
        int32_t a0 = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
        int32_t v0 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, a0, -1, -1, 0, 0);
        return ssa_emit(s, SO_VOP, SC_INT, v0, -1, -1, (int64_t)vtype, 64 + 11);
      }
    } else if (kind == DYN_MATH_INTRINSIC_SIMD_SHUFFLE_BYTES) {
      if (vtype == DYN_TYPE_U8X16 && (ctx->wasm || ctx->a64 || ctx->sse41 || ctx->avx2)) {
        int32_t a0 = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
        int32_t a1 = ssa_expr(s, ir->items[e->item_start + 1].expression, NULL, depth + 1);
        int32_t v0 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, a0, -1, -1, 0, 0);
        int32_t v1 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, a1, -1, -1, 0, 0);
        int32_t res = ssa_emit(s, SO_VOP, SC_V128, v0, v1, -1, (int64_t)vtype, 64 + 12);
        int32_t dst = destination >= 0 ? destination : ssa_temporary(s, result);
        ssa_emit(s, SO_VSTORE_VEC, SC_NONE, dst, -1, res, 0, 0);
        return dst;
      }
    } else if (kind == DYN_MATH_INTRINSIC_SIMD_SHUFFLE) {
      if (!ctx->wasm && (vtype == DYN_TYPE_F32X4 || vtype == DYN_TYPE_I32X4 || vtype == DYN_TYPE_U32X4)) {
        uint64_t idx[4] = {0, 0, 0, 0};
        bool all_const = true;
        for (uint32_t k = 0; k < 4; ++k) {
          DynExprId ie = ir->items[e->item_start + 2 + k].expression;
          if (ie >= ir->expression_count || ir->expressions[ie].kind != DYN_EXPR_INT) { all_const = false; break; }
          idx[k] = ir->expressions[ie].integer & 7u;
        }
        if (all_const) {
          bool all_a = idx[0] < 4 && idx[1] < 4 && idx[2] < 4 && idx[3] < 4;
          bool all_b = idx[0] >= 4 && idx[1] >= 4 && idx[2] >= 4 && idx[3] >= 4;
          bool split_ab = idx[0] < 4 && idx[1] < 4 && idx[2] >= 4 && idx[3] >= 4;
          if (all_a || all_b || split_ab) {
            int32_t a0 = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
            int32_t a1 = ssa_expr(s, ir->items[e->item_start + 1].expression, NULL, depth + 1);
            uint64_t imm8 = (idx[0] & 3u) | ((idx[1] & 3u) << 2) | ((idx[2] & 3u) << 4) | ((idx[3] & 3u) << 6);
            int32_t res = -1;
            if (all_a || all_b) {
              int32_t v0 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, all_a ? a0 : a1, -1, -1, 0, 0);
              res = ssa_emit(s, SO_VOP, SC_V128, v0, -1, -1, (int64_t)vtype, (int64_t)((64 + 13) | (imm8 << 8)));
            } else {
              int32_t v0 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, a0, -1, -1, 0, 0);
              int32_t v1 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, a1, -1, -1, 0, 0);
              res = ssa_emit(s, SO_VOP, SC_V128, v0, v1, -1, (int64_t)vtype, (int64_t)((64 + 14) | (imm8 << 8)));
            }
            int32_t dst = destination >= 0 ? destination : ssa_temporary(s, result);
            ssa_emit(s, SO_VSTORE_VEC, SC_NONE, dst, -1, res, 0, 0);
            return dst;
          }
        }
      }
    } else if (kind >= DYN_MATH_INTRINSIC_SIMD_HADD && kind <= DYN_MATH_INTRINSIC_SIMD_DOT) {
      bool is_int_minmax = (kind == DYN_MATH_INTRINSIC_SIMD_HMIN || kind == DYN_MATH_INTRINSIC_SIMD_HMAX) &&
                           (vtype == DYN_TYPE_I32X4 || vtype == DYN_TYPE_U32X4);
      bool hw_ok = !ctx->wasm && (!is_int_minmax || ctx->a64 || ctx->sse41 || ctx->avx2);
      if (hw_ok) {
        int64_t sop = kind == DYN_MATH_INTRINSIC_SIMD_HADD ? (64 + 15)
                    : kind == DYN_MATH_INTRINSIC_SIMD_HMIN ? (64 + 16)
                    : kind == DYN_MATH_INTRINSIC_SIMD_HMAX ? (64 + 17)
                                                           : (64 + 18);
        int32_t a0 = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
        int32_t v0 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, a0, -1, -1, 0, 0);
        int32_t v1 = -1;
        if (kind == DYN_MATH_INTRINSIC_SIMD_DOT) {
          int32_t a1 = ssa_expr(s, ir->items[e->item_start + 1].expression, NULL, depth + 1);
          v1 = ssa_emit(s, SO_VLOAD_VEC, SC_V128, a1, -1, -1, 0, 0);
        }
        return ssa_emit(s, SO_VOP, ssa_class(result), v0, v1, -1, (int64_t)vtype, sop);
      }
    } else {
      bool hw_ok = false;
      if (kind == DYN_MATH_INTRINSIC_SIMD_SQRT)
        hw_ok = (vtype == DYN_TYPE_F32X4 || vtype == DYN_TYPE_F64X2);
      else if (kind == DYN_MATH_INTRINSIC_SIMD_ABS)
        hw_ok = (vtype == DYN_TYPE_F32X4 || vtype == DYN_TYPE_F64X2 || vtype == DYN_TYPE_I32X4 ||
                 vtype == DYN_TYPE_I16X8 || vtype == DYN_TYPE_I8X16);
      else if (kind == DYN_MATH_INTRINSIC_SIMD_MIN || kind == DYN_MATH_INTRINSIC_SIMD_MAX)
        hw_ok = (vtype == DYN_TYPE_F32X4 || vtype == DYN_TYPE_F64X2 || vtype == DYN_TYPE_I32X4 ||
                 vtype == DYN_TYPE_U32X4 || vtype == DYN_TYPE_I16X8 || vtype == DYN_TYPE_U8X16);
      else if (kind == DYN_MATH_INTRINSIC_SIMD_EQ)
        hw_ok = (vtype == DYN_TYPE_F32X4 || vtype == DYN_TYPE_I32X4 || vtype == DYN_TYPE_U8X16);
      else if (kind >= DYN_MATH_INTRINSIC_SIMD_LT && kind <= DYN_MATH_INTRINSIC_SIMD_GE)
        hw_ok = (vtype == DYN_TYPE_F32X4 || vtype == DYN_TYPE_I32X4);
      if (hw_ok) {
        int64_t sop = 64 + (int64_t)(kind - DYN_MATH_INTRINSIC_SIMD_MIN);
        int32_t a0 = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
        int32_t a1 = callee->param_count == 2 ? ssa_expr(s, ir->items[e->item_start + 1].expression, NULL, depth + 1) : -1;
        int32_t dst = destination >= 0 ? destination : ssa_temporary(s, result);
        ssa_emit(s, SO_SIMD, SC_NONE, dst, a0, a1, (int64_t)vtype, sop);
        return dst;
      }
    }
  }
  if (callee && callee->asm_kept) {
    uint32_t lines = ssa_asm_callee(s, callee, e);
    if (lines != UINT32_MAX) return ssa_asm_call(s, e, callee, lines, depth);
  }
  /* Fast per-thread identity token shared between runtime/support/region.dyn
     and the SSA inline pin/unpin fast path below. */
  bool is_bare = ctx->asm_kernel == ASM_KERNEL_NONE;
  bool has_fast_tp = !is_bare && !ilp32 && !ctx->wasm && !(ctx->darwin && !ctx->a64);
  if (callee && !callee->foreign && callee->param_count == 0 && e->item_count == 0 &&
      callee->name && !strcmp(callee->name, "dyn_region_thread_token_internal")) {
    if (has_fast_tp) return ssa_emit(s, SO_THREAD_PTR, SC_INT, -1, -1, -1, 0, 0);
    if (is_bare || ilp32 || ctx->wasm) return ssa_const(s, 1, SC_INT);
    return ssa_const(s, 0, SC_INT);
  }
  /* Inline dyn_region_pin / dyn_region_unpin directly in SSA on 64-bit OS targets
     using split owner/remote counters in RegionHeader:
       active_count (u32, offset 14*8 = 112): owner-thread-only non-atomic count
       owner_tid    (u64, offset 27*8 = 216): creating thread's hardware TP
       remote_count (u32, offset 28*8 = 224): atomic count for non-owner threads
     Keeps owner borrows lock-free, caller-saved regs & TBAA intact, and uses an
     inline atomic RMW on the remote branch with zero SO_CALL on normal paths. */
  if (callee && !ctx->debug_mode && has_fast_tp && callee->foreign && callee->param_count == 1 &&
      e->item_count == 1 && result == DYN_TYPE_VOID &&
      (!strcmp(callee->name, "dyn_region_pin") || !strcmp(callee->name, "dyn_region_unpin"))) {
    bool is_pin = callee->name[11] == 'p';
    int32_t hdr = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
    if (s->failed || s->unsupported) return 0;
    uint32_t nonzero = ssa_block(s), owner_b = ssa_block(s), remote_b = ssa_block(s), done = ssa_block(s);
    if (s->failed) return 0;
    s->blocks[remote_b].profile_cold = true;
    int32_t is_nz = ssa_emit(s, SO_CMP, SC_INT, hdr, ssa_const(s, 0, SC_INT), -1, 0, 0);
    if (!s->failed) s->values[is_nz].cond = CC_NE;
    ssa_branch(s, is_nz, nonzero, done);
    ssa_seal(s, nonzero);
    s->current = nonzero;
    const int64_t active_off = 14 * 8;
    const int64_t owner_off = 27 * 8;
    const int64_t remote_off = 28 * 8;
    int32_t tid = ssa_emit(s, SO_THREAD_PTR, SC_INT, -1, -1, -1, 0, 0);
    int32_t owner = ssa_load(s, hdr, -1, 1, owner_off, SSA_MEM(64, 0, 0));
    if (!s->failed) s->values[owner].tbaa = TBAA_REGION_PIN;
    int32_t is_owner = ssa_emit(s, SO_CMP, SC_INT, owner, tid, -1, 0, 0);
    if (!s->failed) s->values[is_owner].cond = CC_E;
    ssa_branch(s, is_owner, owner_b, remote_b);
    if (is_pin) {
      ssa_seal(s, owner_b);
      s->current = owner_b;
      int32_t cur = ssa_load(s, hdr, -1, 1, active_off, SSA_MEM(32, 0, 0));
      if (!s->failed) s->values[cur].tbaa = TBAA_REGION_PIN;
      int32_t inc = ssa_emit(s, SO_ADD, SC_INT, cur, ssa_const(s, 1, SC_INT), -1, 0, 0);
      int32_t st = ssa_store(s, hdr, -1, 1, active_off, SSA_MEM(32, 0, 0), inc);
      if (!s->failed) s->values[st].tbaa = TBAA_REGION_PIN;
      ssa_jump(s, done);
      ssa_seal(s, remote_b);
      s->current = remote_b;
      int32_t at = ssa_emit(s, SO_ATOMIC_ADD32, SC_INT, hdr, -1, -1, remote_off, 1);
      if (!s->failed) s->values[at].tbaa = TBAA_REGION_PIN;
      ssa_jump(s, done);
    } else {
      uint32_t ok_b = ssa_block(s), underflow_b = ssa_block(s);
      if (s->failed) return 0;
      s->blocks[underflow_b].profile_cold = true;
      ssa_seal(s, owner_b);
      s->current = owner_b;
      int32_t cur = ssa_load(s, hdr, -1, 1, active_off, SSA_MEM(32, 0, 0));
      if (!s->failed) s->values[cur].tbaa = TBAA_REGION_PIN;
      int32_t nz = ssa_emit(s, SO_CMP, SC_INT, cur, ssa_const(s, 0, SC_INT), -1, 0, 0);
      if (!s->failed) s->values[nz].cond = CC_NE;
      ssa_branch(s, nz, ok_b, underflow_b);
      ssa_seal(s, ok_b);
      s->current = ok_b;
      int32_t dec = ssa_emit(s, SO_SUB, SC_INT, cur, ssa_const(s, 1, SC_INT), -1, 0, 0);
      int32_t st = ssa_store(s, hdr, -1, 1, active_off, SSA_MEM(32, 0, 0), dec);
      if (!s->failed) s->values[st].tbaa = TBAA_REGION_PIN;
      ssa_jump(s, done);
      ssa_seal(s, remote_b);
      s->current = remote_b;
      int32_t prev = ssa_emit(s, SO_ATOMIC_ADD32, SC_INT, hdr, -1, -1, remote_off, -1);
      if (!s->failed) s->values[prev].tbaa = TBAA_REGION_PIN;
      int32_t rnz = ssa_emit(s, SO_CMP, SC_INT, prev, ssa_const(s, 0, SC_INT), -1, 0, 0);
      if (!s->failed) s->values[rnz].cond = CC_NE;
      ssa_branch(s, rnz, done, underflow_b);
      ssa_seal(s, underflow_b);
      s->current = underflow_b;
      int32_t cargs[3] = {hdr, 0, 0};
      int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, ctx->function_symbols[e->integer], 0);
      if (!s->failed) {
        ssa_set_val_list(s, &s->values[call], ssa_list(s, cargs, 3));
        ssa_set_val_count(s, &s->values[call], 1);
      }
      s->calls = true;
      ssa_emit(s, SO_TRAP, SC_NONE, -1, -1, -1, 0, 0);
      s->blocks[underflow_b].kind = SB_EXIT;
    }
    ssa_seal(s, done);
    s->current = done;
    return 0;
  }
  /* Inline Stream A bump-pointer fast path for dyn_region_alloc(hdr, size, align)
     on 64-bit OS targets when stats are not called and align is a small
     compile-time power-of-two constant (handles both constant and dynamic sizes).
     Keeps caller-saved regs and TBAA intact across #alloc while falling back to
     the cold dyn_region_alloc call for nil/fixed/limited/zero/large/refill. */
  if (callee && !ctx->debug_mode && !ilp32 && !ctx->wasm && !is_bare && !ctx->runtime_support &&
      callee->foreign && callee->param_count == 3 && e->item_count == 3 &&
      result == DYN_TYPE_RAWPTR &&
      (!strcmp(callee->name, "dyn_region_alloc") || !strcmp(callee->name, "dyn_region_try_alloc")) &&
      !(ssa_region_queries_live(s) & 2)) {
    DynExprId sz_expr = ir->items[e->item_start + 1].expression;
    DynExprId al_expr = ir->items[e->item_start + 2].expression;
    if (sz_expr < ir->expression_count && al_expr < ir->expression_count &&
        ir->expressions[al_expr].kind == DYN_EXPR_INT) {
      uint64_t c_align = ir->expressions[al_expr].integer;
      if (c_align == 0) c_align = 1;
      bool sz_const = ir->expressions[sz_expr].kind == DYN_EXPR_INT;
      uint64_t c_size = sz_const ? ir->expressions[sz_expr].integer : 0;
      if (c_align <= 64 && (c_align & (c_align - 1)) == 0 && (!sz_const || (c_size >= 1 && c_size <= 4096))) {
        DynExprId hdr_expr = ir->items[e->item_start].expression;
        uint8_t rkind = 0;
        if (s->local_region_kind) {
          DynExprId hwalk = hdr_expr;
          for (unsigned d = 0; d < 8 && hwalk < ir->expression_count; ++d) {
            const DynIrExpr *he = &ir->expressions[hwalk];
            if (he->kind == DYN_EXPR_CAST || he->kind == DYN_EXPR_CONVERT) { hwalk = he->left; continue; }
            if (he->kind == DYN_EXPR_NAME) {
              uint32_t rloc = 0;
              if (ssa_local_index(s, he->integer, &rloc)) rkind = s->local_region_kind[rloc];
            }
            break;
          }
        }
        int32_t hdr = ssa_expr(s, hdr_expr, NULL, depth + 1);
        int32_t size_v = sz_const ? ssa_const(s, c_size, SC_INT) : ssa_expr(s, sz_expr, NULL, depth + 1);
        if (s->failed || s->unsupported) return 0;
        bool hdr_nonnull = (rkind != 0) || (hdr >= 0 && s->values[hdr].op == SO_FRAME);
        uint32_t bump_b = ssa_block(s), fit_b = ssa_block(s);
        uint32_t fast_b = ssa_block(s), slow_b = ssa_block(s), done_b = ssa_block(s);
        if (s->failed) return 0;
        s->blocks[slow_b].profile_cold = true;
        if (!sz_const) {
          uint32_t sz_ok_b = ssa_block(s);
          if (s->failed) return 0;
          /* (size - 1) < 4096 rejects both size == 0 and size > 4096 in one unsigned test. */
          int32_t sz_m1 = ssa_emit(s, SO_SUB, SC_INT, size_v, ssa_const(s, 1, SC_INT), -1, 0, 0);
          int32_t sz_small = ssa_emit(s, SO_CMP, SC_INT, sz_m1, ssa_const(s, 4096, SC_INT), -1, 0, 0);
          if (!s->failed) s->values[sz_small].cond = CC_B;
          ssa_branch(s, sz_small, sz_ok_b, slow_b);
          ssa_seal(s, sz_ok_b);
          s->current = sz_ok_b;
        }
        if (!hdr_nonnull) {
          uint32_t check_b = ssa_block(s);
          if (s->failed) return 0;
          int32_t nz = ssa_emit(s, SO_CMP, SC_INT, hdr, ssa_const(s, 0, SC_INT), -1, 0, 0);
          if (!s->failed) s->values[nz].cond = CC_NE;
          ssa_branch(s, nz, check_b, slow_b);
          ssa_seal(s, check_b);
          s->current = check_b;
        }
        uint8_t qmask = ssa_region_queries_live(s);
        int32_t fixed = -1, has_lim = -1, phi_next_used = -1;
        if (rkind == 1 || rkind == 3) {
          /* Known lexical heap-unlimited (1) or stack-backed fixed-buffer (3) region:
             skip flags load, limit check, and (for heap) zeroing completely. */
          ssa_jump(s, bump_b);
          ssa_seal(s, bump_b);
          s->current = bump_b;
        } else if (rkind == 2) {
          /* Known lexical heap-bounded region: skip flags load and dead zero block,
             check limit (allowing dynamic limit == 0) inline. */
          uint32_t lim_has_b = ssa_block(s), lim_fit_b = ssa_block(s);
          if (s->failed) return 0;
          int32_t limit = ssa_load(s, hdr, -1, 1, 12 * 8, SSA_MEM(64, 0, 0));
          if (!s->failed) s->values[limit].tbaa = TBAA_REGION_PIN;
          int32_t no_lim = ssa_emit(s, SO_CMP, SC_INT, limit, ssa_const(s, 0, SC_INT), -1, 0, 0);
          if (!s->failed) s->values[no_lim].cond = CC_E;
          ssa_branch(s, no_lim, bump_b, lim_has_b);
          ssa_seal(s, lim_has_b);
          s->current = lim_has_b;
          int32_t lim_used = ssa_load(s, hdr, -1, 1, 11 * 8, SSA_MEM(64, 0, 0));
          if (!s->failed) s->values[lim_used].tbaa = TBAA_REGION_PIN;
          int32_t lim_next_used = ssa_emit(s, SO_ADD, SC_INT, lim_used, size_v, -1, 0, 0);
          int32_t lim_no_wrap = ssa_emit(s, SO_CMP, SC_INT, lim_next_used, lim_used, -1, 0, 0);
          if (!s->failed) s->values[lim_no_wrap].cond = CC_AE;
          ssa_branch(s, lim_no_wrap, lim_fit_b, slow_b);
          ssa_seal(s, lim_fit_b);
          s->current = lim_fit_b;
          int32_t lim_ok = ssa_emit(s, SO_CMP, SC_INT, lim_next_used, limit, -1, 0, 0);
          if (!s->failed) s->values[lim_ok].cond = CC_BE;
          ssa_branch(s, lim_ok, bump_b, slow_b);
          ssa_seal(s, bump_b);
          s->current = bump_b;
          if (!(qmask & 4)) {
            int32_t c0 = ssa_const(s, 0, SC_INT), c1 = ssa_const(s, 1, SC_INT);
            int32_t hl_items[2] = {c0, c1};
            has_lim = ssa_new_phi(s, bump_b, SC_INT);
            if (!s->failed) {
              ssa_set_val_list(s, &s->values[has_lim], ssa_list(s, hl_items, 2));
              ssa_set_val_count(s, &s->values[has_lim], 2);
            }
            int32_t nu_items[2] = {c0, lim_next_used};
            phi_next_used = ssa_new_phi(s, bump_b, SC_INT);
            if (!s->failed) {
              ssa_set_val_list(s, &s->values[phi_next_used], ssa_list(s, nu_items, 2));
              ssa_set_val_count(s, &s->values[phi_next_used], 2);
            }
          }
        } else {
          int32_t flags = ssa_load(s, hdr, -1, 1, 14 * 8 + 4, SSA_MEM(32, 0, 0));
          if (!s->failed) s->values[flags].tbaa = TBAA_REGION_PIN;
          fixed = ssa_emit(s, SO_AND, SC_INT, flags, ssa_const(s, 1, SC_INT), -1, 0, 0);
          /* Heap regions check limit inline (limit == 0 skips used load/store; limit != 0
             checks used + size <= limit without wrapping and updates hdr->used on fast path).
             Fixed-buffer regions enforce their limit through a_end directly and zero inline. */
          uint32_t lim_check_b = ssa_block(s), lim_has_b = ssa_block(s), lim_fit_b = ssa_block(s);
          if (s->failed) return 0;
          int32_t is_fixed = ssa_emit(s, SO_CMP, SC_INT, fixed, ssa_const(s, 0, SC_INT), -1, 0, 0);
          if (!s->failed) s->values[is_fixed].cond = CC_NE;
          ssa_branch(s, is_fixed, bump_b, lim_check_b);
          ssa_seal(s, lim_check_b);
          s->current = lim_check_b;
          int32_t limit = ssa_load(s, hdr, -1, 1, 12 * 8, SSA_MEM(64, 0, 0));
          if (!s->failed) s->values[limit].tbaa = TBAA_REGION_PIN;
          int32_t no_lim = ssa_emit(s, SO_CMP, SC_INT, limit, ssa_const(s, 0, SC_INT), -1, 0, 0);
          if (!s->failed) s->values[no_lim].cond = CC_E;
          ssa_branch(s, no_lim, bump_b, lim_has_b);
          ssa_seal(s, lim_has_b);
          s->current = lim_has_b;
          int32_t lim_used = ssa_load(s, hdr, -1, 1, 11 * 8, SSA_MEM(64, 0, 0));
          if (!s->failed) s->values[lim_used].tbaa = TBAA_REGION_PIN;
          int32_t lim_next_used = ssa_emit(s, SO_ADD, SC_INT, lim_used, size_v, -1, 0, 0);
          int32_t lim_no_wrap = ssa_emit(s, SO_CMP, SC_INT, lim_next_used, lim_used, -1, 0, 0);
          if (!s->failed) s->values[lim_no_wrap].cond = CC_AE;
          ssa_branch(s, lim_no_wrap, lim_fit_b, slow_b);
          ssa_seal(s, lim_fit_b);
          s->current = lim_fit_b;
          int32_t lim_ok = ssa_emit(s, SO_CMP, SC_INT, lim_next_used, limit, -1, 0, 0);
          if (!s->failed) s->values[lim_ok].cond = CC_BE;
          ssa_branch(s, lim_ok, bump_b, slow_b);
          ssa_seal(s, bump_b);
          s->current = bump_b;
          if (!(qmask & 4)) {
            int32_t c0 = ssa_const(s, 0, SC_INT), c1 = ssa_const(s, 1, SC_INT);
            int32_t hl_items[3] = {c0, c0, c1};
            has_lim = ssa_new_phi(s, bump_b, SC_INT);
            if (!s->failed) {
              ssa_set_val_list(s, &s->values[has_lim], ssa_list(s, hl_items, 3));
              ssa_set_val_count(s, &s->values[has_lim], 3);
            }
            int32_t nu_items[3] = {c0, c0, lim_next_used};
            phi_next_used = ssa_new_phi(s, bump_b, SC_INT);
            if (!s->failed) {
              ssa_set_val_list(s, &s->values[phi_next_used], ssa_list(s, nu_items, 3));
              ssa_set_val_count(s, &s->values[phi_next_used], 3);
            }
          }
        }
        int32_t cur = ssa_load(s, hdr, -1, 1, 0, SSA_MEM(64, 0, 0));
        if (!s->failed) s->values[cur].tbaa = TBAA_REGION_PIN;
        int32_t end = ssa_load(s, hdr, -1, 1, 8, SSA_MEM(64, 0, 0));
        if (!s->failed) s->values[end].tbaa = TBAA_REGION_PIN;
        int32_t aligned = cur;
        if (c_align > 1) {
          int32_t bumped = ssa_emit(s, SO_ADD, SC_INT, cur, ssa_const(s, c_align - 1, SC_INT), -1, 0, 0);
          aligned = ssa_emit(s, SO_AND, SC_INT, bumped, ssa_const(s, ~(c_align - 1), SC_INT), -1, 0, 0);
        }
        /* Since 1 <= size_v <= 4096 and 1 <= c_align <= 64, total advance <= 4159 < 2^64,
           so `next_cur >= cur && next_cur <= end` proves neither align nor +size_v wrapped
           and aligned + size_v fits within [cur, end]. */
        int32_t next_cur = ssa_emit(s, SO_ADD, SC_INT, aligned, size_v, -1, 0, 0);
        int32_t no_wrap = ssa_emit(s, SO_CMP, SC_INT, next_cur, cur, -1, 0, 0);
        if (!s->failed) s->values[no_wrap].cond = CC_AE;
        ssa_branch(s, no_wrap, fit_b, slow_b);
        ssa_seal(s, fit_b);
        s->current = fit_b;
        int32_t fits = ssa_emit(s, SO_CMP, SC_INT, next_cur, end, -1, 0, 0);
        if (!s->failed) s->values[fits].cond = CC_BE;
        ssa_branch(s, fits, fast_b, slow_b);
        ssa_seal(s, fast_b);
        s->current = fast_b;
        int32_t st_cur = ssa_store(s, hdr, -1, 1, 0, SSA_MEM(64, 0, 0), next_cur);
        if (!s->failed) s->values[st_cur].tbaa = TBAA_REGION_PIN;
        if (qmask & 4) {
          int32_t used = ssa_load(s, hdr, -1, 1, 11 * 8, SSA_MEM(64, 0, 0));
          if (!s->failed) s->values[used].tbaa = TBAA_REGION_PIN;
          int32_t next_used = ssa_emit(s, SO_ADD, SC_INT, used, size_v, -1, 0, 0);
          int32_t st_used = ssa_store(s, hdr, -1, 1, 11 * 8, SSA_MEM(64, 0, 0), next_used);
          if (!s->failed) s->values[st_used].tbaa = TBAA_REGION_PIN;
        }
        if (qmask & 8) {
          int32_t allocs = ssa_load(s, hdr, -1, 1, 26 * 8, SSA_MEM(64, 0, 0));
          if (!s->failed) s->values[allocs].tbaa = TBAA_REGION_PIN;
          int32_t next_allocs = ssa_emit(s, SO_ADD, SC_INT, allocs, ssa_const(s, 1, SC_INT), -1, 0, 0);
          int32_t st_allocs = ssa_store(s, hdr, -1, 1, 26 * 8, SSA_MEM(64, 0, 0), next_allocs);
          if (!s->failed) s->values[st_allocs].tbaa = TBAA_REGION_PIN;
        }
        uint32_t fast_edges = 0;
        if (rkind == 1) {
          ssa_jump(s, done_b);
          fast_edges = 1;
        } else if (rkind == 3) {
          if (sz_const) ssa_emit(s, SO_ZEROMEM, SC_NONE, aligned, -1, -1, (int64_t)c_size, 0);
          else ssa_emit(s, SO_FILLMEM, SC_NONE, aligned, size_v, -1, 0, 0);
          ssa_jump(s, done_b);
          fast_edges = 1;
        } else if (rkind == 2) {
          if (!(qmask & 4)) {
            uint32_t store_used_b = ssa_block(s);
            if (s->failed) return 0;
            int32_t need_used = ssa_emit(s, SO_CMP, SC_INT, has_lim, ssa_const(s, 0, SC_INT), -1, 0, 0);
            if (!s->failed) s->values[need_used].cond = CC_NE;
            ssa_branch(s, need_used, store_used_b, done_b);
            ssa_seal(s, store_used_b);
            s->current = store_used_b;
            int32_t st_lim_used = ssa_store(s, hdr, -1, 1, 11 * 8, SSA_MEM(64, 0, 0), phi_next_used);
            if (!s->failed) s->values[st_lim_used].tbaa = TBAA_REGION_PIN;
            ssa_jump(s, done_b);
            fast_edges = 2;
          } else {
            ssa_jump(s, done_b);
            fast_edges = 1;
          }
        } else {
          uint32_t zero_b = ssa_block(s);
          if (s->failed) return 0;
          if (!(qmask & 4)) {
            uint32_t store_used_b = ssa_block(s), zero_check_b = ssa_block(s);
            if (s->failed) return 0;
            int32_t need_used = ssa_emit(s, SO_CMP, SC_INT, has_lim, ssa_const(s, 0, SC_INT), -1, 0, 0);
            if (!s->failed) s->values[need_used].cond = CC_NE;
            ssa_branch(s, need_used, store_used_b, zero_check_b);
            ssa_seal(s, store_used_b);
            s->current = store_used_b;
            int32_t st_lim_used = ssa_store(s, hdr, -1, 1, 11 * 8, SSA_MEM(64, 0, 0), phi_next_used);
            if (!s->failed) s->values[st_lim_used].tbaa = TBAA_REGION_PIN;
            /* `has_lim != 0` only arrives from `lim_fit_b` where `fixed == 0`, so no zeroing needed. */
            ssa_jump(s, done_b);
            ssa_seal(s, zero_check_b);
            s->current = zero_check_b;
            fast_edges = 3;
          } else {
            fast_edges = 2;
          }
          int32_t need_zero = ssa_emit(s, SO_CMP, SC_INT, fixed, ssa_const(s, 0, SC_INT), -1, 0, 0);
          if (!s->failed) s->values[need_zero].cond = CC_NE;
          ssa_branch(s, need_zero, zero_b, done_b);
          ssa_seal(s, zero_b);
          s->current = zero_b;
          if (sz_const) ssa_emit(s, SO_ZEROMEM, SC_NONE, aligned, -1, -1, (int64_t)c_size, 0);
          else ssa_emit(s, SO_FILLMEM, SC_NONE, aligned, size_v, -1, 0, 0);
          ssa_jump(s, done_b);
        }
        ssa_seal(s, slow_b);
        s->current = slow_b;
        int32_t al_v = ssa_const(s, c_align, SC_INT);
        int32_t cargs[9] = {hdr, 0, 0, size_v, 1, 0, al_v, 2, 0};
        int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, ctx->function_symbols[e->integer], 0);
        if (!s->failed) {
          ssa_set_val_list(s, &s->values[call], ssa_list(s, cargs, 9));
          ssa_set_val_count(s, &s->values[call], 3);
        }
        if (ctx->win64 && s->outgoing < 32) s->outgoing = 32;
        s->calls = true;
        int32_t slow_res = ssa_emit(s, SO_RESULT, SC_INT, call, -1, -1, 0, 0);
        ssa_jump(s, done_b);
        ssa_seal(s, done_b);
        s->current = done_b;
        int32_t phi_items[4] = {aligned, aligned, aligned, aligned};
        phi_items[fast_edges] = slow_res;
        uint32_t phi_n = fast_edges + 1;
        int32_t phi = ssa_new_phi(s, done_b, SC_INT);
        if (!s->failed) {
          ssa_set_val_list(s, &s->values[phi], ssa_list(s, phi_items, phi_n));
          ssa_set_val_count(s, &s->values[phi], phi_n);
          s->values[phi].element_address = true;
          s->values[phi].element_align = (uint8_t)ssa_low_zero_bits(c_align, 6);
        }
        return phi;
      }
    }
  }
  /* #volatile_load(T, address) / #volatile_store(address, value): the
     prelude body's nil and alignment checks, then one access in place. The
     32-bit targets call the body. */
  DynMathIntrinsic volatile_kind = callee ? callee->math_intrinsic : DYN_MATH_INTRINSIC_NONE;
  if (callee && !ilp32 && (volatile_kind == DYN_MATH_INTRINSIC_VOLATILE_LOAD ||
                           volatile_kind == DYN_MATH_INTRINSIC_VOLATILE_STORE)) {
    bool store = volatile_kind == DYN_MATH_INTRINSIC_VOLATILE_STORE;
    uint32_t count = store ? 2 : 1, size, alignment;
    if (callee->param_count != count || e->item_count != count ||
        (uint64_t)callee->param_start + count > ir->param_count) { SSA_GIVE_UP(s); return 0; }
    DynType type = store ? ir->params[callee->param_start + 1].type : callee->return_type;
    if (!layout(ir, type, &size, &alignment, 0) || (size != 1 && size != 2 && size != 4 && size != 8)) {
      SSA_GIVE_UP(s); return 0;
    }
    int32_t address = ssa_expr(s, ir->items[e->item_start].expression, NULL, depth + 1);
    int32_t value = store ? ssa_expr(s, ir->items[e->item_start + 1].expression, NULL, depth + 1) : -1;
    ssa_check(s, address, ssa_const(s, 0, SC_INT), CC_NE, GUARD_NONNULL);
    if (size > 1) {
      int32_t low = ssa_emit(s, SO_AND, SC_INT, address, ssa_const(s, size - 1, SC_INT), -1, 0, 0);
      ssa_check(s, low, ssa_const(s, 0, SC_INT), CC_E, GUARD_ALIGNED);
    }
    int64_t memory = SSA_MEM(size * 8, signed_scalar(type) ? 1 : 0, 0);
    if (store) {
      ssa_emit(s, SO_VSTORE, SC_NONE, address, -1, value, 0, memory);
      return 0;
    }
    return ssa_emit(s, SO_VLOAD, SC_INT, address, -1, -1, 0, memory);
  }
  uint32_t pack_element = 0, pack_alignment = 0, pack_bytes = 0;
  if (packed) {
    if (!layout(ir, pack_type, &pack_element, &pack_alignment, 0)) { SSA_GIVE_UP(s); return 0; }
    uint64_t bytes = (uint64_t)pack_element * (e->item_count - fixed);
    if (bytes > MAX_AGGREGATE) { SSA_GIVE_UP(s); return 0; }
    pack_bytes = (uint32_t)bytes;
  }
  if (ctx->wasm) {
    if (callee && callee->variadic && callee->foreign) { SSA_GIVE_UP(s); return 0; }
    if (indirect) {
      target = ssa_expr(s, e->left, NULL, depth + 1);
      ssa_check(s, target, ssa_const(s, 0, SC_INT), CC_NE, GUARD_FUNCTION);
    }
    if (e->item_count > 512) { SSA_GIVE_UP(s); return 0; }
    int32_t arg_val[512], arg_sec[512];
    for (uint32_t i = 0; i < e->item_count && !s->unsupported && !s->failed; ++i) {
      DynExprId arg_id = ir->items[e->item_start + i].expression;
      DynType at = ir->expressions[arg_id].type;
      arg_sec[i] = -1;
      arg_val[i] = ssa_expr(s, arg_id, pair_value(at) ? &arg_sec[i] : NULL, depth + 1);
      if (s->unsupported || s->failed) break;
      if (i < fixed) {
        DynType pt = indirect ? ir->fn_type_params[ir->fn_types[e->integer].param_start + i]
                              : ir->params[callee->param_start + i].type;
        if (ssa_wasm_agg(ir, pt)) {
          DynType flat = ssa_wasm_flat(ir, pt);
          if (flat != DYN_TYPE_VOID) {
            arg_val[i] = ssa_load_value(s, arg_val[i], flat, NULL);
          } else if (!pair_value(pt)) {
            uint32_t sz, al;
            if (!layout(ir, pt, &sz, &al, 0)) { SSA_GIVE_UP(s); break; }
            int32_t copy = ssa_temporary(s, pt);
            ssa_copy_aggregate(s, copy, arg_val[i], sz, al);
            arg_val[i] = copy;
          }
        }
      } else if (packed && ssa_wasm_agg(ir, at) && !pair_value(at)) {
        uint32_t sz, al;
        if (!layout(ir, at, &sz, &al, 0)) { SSA_GIVE_UP(s); break; }
        int32_t copy = ssa_temporary(s, at);
        ssa_copy_aggregate(s, copy, arg_val[i], sz, al);
        arg_val[i] = copy;
      }
    }
    if (s->unsupported || s->failed) return 0;
    SsaArguments list = {0};
    uint32_t pos = 0;
    bool wmv = !indirect && ctx->wasm_fn_mv && e->integer < ir->function_count && ctx->wasm_fn_mv[e->integer];
    bool wsret = !wmv && ssa_wasm_sret(ir, result);
    int32_t result_address = -1;
    if (wsret) {
      result_address = (destination >= 0 && !pair_value(result)) ? destination : ssa_temporary(s, result);
      if ((destination < 0 || pair_value(result)) && s->region_count && !s->failed)
        s->regions[s->region_count - 1].sret_temp = 1;
      ssa_argument(s, &list, result_address, (int32_t)pos++, DYN_TYPE_RAWPTR);
    }
    for (uint32_t i = 0; i < fixed && !s->unsupported && !s->failed; ++i) {
      DynType pt = indirect ? ir->fn_type_params[ir->fn_types[e->integer].param_start + i]
                            : ir->params[callee->param_start + i].type;
      DynType flat = ssa_wasm_flat(ir, pt);
      if (!ssa_wasm_agg(ir, pt)) {
        ssa_argument(s, &list, arg_val[i], (int32_t)pos++, pt);
      } else if (flat != DYN_TYPE_VOID) {
        ssa_argument(s, &list, arg_val[i], (int32_t)pos++, flat);
      } else if (pair_value(pt)) {
        int32_t slot = ssa_temporary(s, pt);
        ssa_store_value(s, slot, pt, arg_val[i], arg_sec[i]);
        ssa_argument(s, &list, slot, (int32_t)pos++, DYN_TYPE_RAWPTR);
      } else {
        ssa_argument(s, &list, arg_val[i], (int32_t)pos++, DYN_TYPE_RAWPTR);
      }
    }
    if (packed && !s->unsupported && !s->failed) {
      unsigned extra = e->item_count - fixed;
      uint32_t element = pack_element;
      int32_t array = extra ? ssa_aligned_frame(s, pack_bytes, pack_alignment) : ssa_const(s, 0, SC_INT);
      for (unsigned k = 0; k < extra && !s->unsupported && !s->failed; ++k) {
        DynExprId arg_id = ir->items[e->item_start + fixed + k].expression;
        DynType at = ir->expressions[arg_id].type;
        bool borrowed_any = ir->expressions[arg_id].kind == DYN_EXPR_CONVERT &&
                            at == DYN_TYPE_ANY && ir->expressions[arg_id].boolean;
        if (pack_type == DYN_TYPE_ANY && !borrowed_any) {
          uint32_t sz, al;
          if (!layout(ir, at, &sz, &al, 0)) { SSA_GIVE_UP(s); break; }
          int32_t box = ssa_aligned_frame(s, sz, al);
          ssa_store_value(s, box, at, arg_val[fixed + k], arg_sec[fixed + k]);
          int32_t slot = ssa_add_offset(s, array, (int64_t)k * element);
          ssa_descriptor_store(s, slot, DYN_TYPE_ANY, 0, ssa_const(s, at, SC_INT));
          ssa_descriptor_store(s, slot, DYN_TYPE_ANY, 1, box);
        } else {
          ssa_store_value(s, ssa_add_offset(s, array, (int64_t)k * element), pack_type,
                          arg_val[fixed + k], arg_sec[fixed + k]);
        }
      }
      ssa_argument(s, &list, array, (int32_t)pos++, DYN_TYPE_RAWPTR);
      ssa_argument(s, &list, ssa_const(s, extra, SC_INT), (int32_t)pos++, DYN_TYPE_USIZE);
    }
    if (s->unsupported || s->failed) return 0;
    if (indirect) ssa_argument(s, &list, target, SSA_TARGET, (int32_t)e->integer);
    int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1,
                            indirect ? 0 : ctx->function_symbols[e->integer], indirect ? 2 : 0);
    if (!s->failed && !indirect && !wsret && e->integer < ir->function_count && ir->functions[e->integer].readonly_fn)
      s->values[call].readonly_call = true;
    if (!s->failed) {
      ssa_set_val_list(s, &s->values[call], ssa_list(s, list.items, list.count));
      ssa_set_val_count(s, &s->values[call], list.count / 3);
    }
    s->calls = true;
    if (result == DYN_TYPE_VOID) return 0;
    if (wmv) {
      WasmMvLeaf leaves[4];
      unsigned lc = 0;
      if (!wasm_mv_leaves(ir, result, leaves, &lc)) { SSA_GIVE_UP(s); return 0; }
      int32_t rv[4];
      for (unsigned k = 0; k < lc; ++k) {
        DynType st = storage_type(ir, leaves[k].type);
        int64_t rmeta = 0;
        if (!float_type(st)) {
          unsigned bits = (dyn_type_is_pointer(st) || dyn_type_is_function(st) ||
                           st == DYN_TYPE_RAWPTR || st == DYN_TYPE_CSTR)
                            ? backend_pointer_bits : integer_bits(st);
          rmeta = SSA_MEM(bits, signed_scalar(st) ? 1 : 0, 0);
        }
        rv[k] = ssa_emit(s, SO_RESULT, ssa_class(leaves[k].type), call, -1, -1, (int64_t)k, rmeta);
      }
      if (pair_value(result)) {
        if (second) *second = rv[1];
        return rv[0];
      }
      int32_t addr = destination >= 0 ? destination : ssa_temporary(s, result);
      for (unsigned k = 0; k < lc; ++k)
        ssa_store_value(s, ssa_add_offset(s, addr, leaves[k].offset), leaves[k].type, rv[k], -1);
      return addr;
    }
    if (wsret) {
      if (pair_value(result)) return ssa_load_value(s, result_address, result, second);
      return result_address;
    }
    DynType flat = ssa_wasm_flat(ir, result);
    DynType st = storage_type(ir, flat);
    int64_t rmeta = 0;
    if (!float_type(st)) {
      unsigned bits = (dyn_type_is_pointer(st) || dyn_type_is_function(st) ||
                       st == DYN_TYPE_RAWPTR || st == DYN_TYPE_CSTR)
                        ? backend_pointer_bits : integer_bits(st);
      if (bits < 32 && (indirect || (callee && callee->foreign))) bits = 32;
      rmeta = SSA_MEM(bits, signed_scalar(st) ? 1 : 0, 0);
    }
    int32_t v = ssa_emit(s, SO_RESULT, ssa_class(flat), call, -1, -1,
                         float_type(flat) ? X_XMM0 : 0, rmeta);
    if (ssa_wasm_agg(ir, result)) {
      int32_t addr = destination >= 0 ? destination : ssa_temporary(s, result);
      ssa_store_value(s, addr, flat, v, -1);
      return addr;
    }
    return v;
  }
  if (indirect) {
    target = ssa_expr(s, e->left, NULL, depth + 1);
    ssa_check(s, target, ssa_const(s, 0, SC_INT), CC_NE, GUARD_FUNCTION);
  }
  SsaArguments list = {0};
  int32_t groups[1536]; uint32_t group_count = 0;
  unsigned gp = sret && !ctx->a64 ? 1 : 0, fp = 0;
  uint32_t stack = ctx->win64 ? 32 : 0; /* Microsoft x64: the 32-byte home area precedes stack arguments */
  int32_t result_address = -1;
  if (sret) {
    result_address = destination >= 0 ? destination : ssa_temporary(s, result);
    if (destination < 0 && s->region_count && !s->failed)
      s->regions[s->region_count - 1].sret_temp = 1;
    ssa_argument(s, &list, result_address, (ctx->rv32 || ctx->t32) ? SSA_ILP32_PART : ctx->a64 ? SSA_RESULT_POINTER : 0, (ctx->rv32 || ctx->t32) ? DYN_TYPE_RAWPTR : 0);
  }
  AbiPart parts[512];
  /* A C variadic callee on a 64-bit target: the extra arguments follow the
     fixed ones with the platform's variadic rules, as the tree emitter
     passes them. Only scalars and pointers, as for ILP32. */
  bool c_variadic = !ilp32 && ((callee && callee->variadic && callee->foreign) ||
                               (indirect && ir->fn_types[e->integer].variadic));
  uint32_t argument_groups = ilp32 ? plan.groups : c_variadic ? e->item_count : fixed + (packed ? 1u : 0u);
  int32_t ret_len_param = (!indirect && callee && !s->ctx->debug_mode && !sret && descriptor(result) &&
                           dyn_type_is_slice(result) && !ilp32)
                              ? ssa_callee_slice_len_param(ir, callee) : -1;
  int32_t ret_len_arg = -1;
  for (uint32_t i = 0; i < argument_groups && !s->unsupported && !s->failed; ++i) {
    if ((ctx->rv32 || ctx->t32) && group_count >= 512) { SSA_GIVE_UP(s); break; }
    DynType type = ilp32 ? ssa_call_type(s,e,&plan,i) : i < fixed ? (indirect ? ir->fn_type_params[ir->fn_types[e->integer].param_start + i]
                                         : ir->params[callee->param_start + i].type)
                             : c_variadic ? ir->expressions[ir->items[e->item_start + i].expression].type
                             : callee->variadic_type;
    if (c_variadic && i >= fixed && type != DYN_TYPE_I32 && type != DYN_TYPE_U32 && type != DYN_TYPE_I64 &&
        type != DYN_TYPE_U64 && type != DYN_TYPE_ISIZE && type != DYN_TYPE_USIZE && type != DYN_TYPE_F64 &&
        type != DYN_TYPE_RAWPTR && type != DYN_TYPE_CSTR && !dyn_type_is_pointer(type)) { SSA_GIVE_UP(s); break; }
    unsigned count; bool by_pointer;
    /* RISC-V passes variadic floats in integer registers; Windows on Arm
       passes every float argument of a variadic call that way. */
    backend_winarm_variadic = c_variadic && ctx->winarm64;
    bool parts_ok = ssa_call_parts(s, type, (ilp32 && plan.variadic && (ctx->t32 || i>=fixed)) || (c_variadic && ctx->rv64 && i >= fixed),
                                   &gp, &fp, parts, &count, 512, &by_pointer);
    backend_winarm_variadic = false;
    if (!parts_ok) { SSA_GIVE_UP(s); break; }
    /* Apple AArch64 passes every variadic argument on the stack. */
    if (c_variadic && ctx->darwin && ctx->a64 && i >= fixed)
      for (unsigned k = 0; k < count; ++k) { parts[k].cls = -1; parts[k].leaf = DYN_TYPE_U64; }
    /* AArch64 stack arguments differ by platform; they stay with the tree emitter. */
    int32_t value, length = -1;
    if (i < fixed || !packed) {
      DynExprId argument = ir->items[e->item_start + i].expression;
      value = ssa_expr(s, argument, &length, depth + 1);
      if ((int32_t)i == ret_len_param) ret_len_arg = value;
    } else {
      /* The packed variadic slice: elements in a frame array; with `any`,
         each value boxed beside it. */
      unsigned extra = e->item_count - fixed;
      uint32_t element = pack_element;
      int32_t array = extra ? ssa_aligned_frame(s, pack_bytes, pack_alignment) : ssa_const(s, 0, SC_INT);
      for (unsigned k = 0; k < extra && !s->unsupported; ++k) {
        DynExprId argument = ir->items[e->item_start + fixed + k].expression;
        DynType argument_type = ir->expressions[argument].type;
        bool borrowed_any = ir->expressions[argument].kind == DYN_EXPR_CONVERT &&
                            argument_type == DYN_TYPE_ANY && ir->expressions[argument].boolean;
        if (pack_type == DYN_TYPE_ANY && !borrowed_any) {
          uint32_t size, alignment;
          if (!layout(ir, argument_type, &size, &alignment, 0)) { SSA_GIVE_UP(s); break; }
          int32_t box = ssa_aligned_frame(s, size, alignment);
          ssa_initialize(s, box, argument_type, argument, depth + 1);
          int32_t slot = ssa_add_offset(s, array, (int64_t)k * element);
          ssa_descriptor_store(s, slot, DYN_TYPE_ANY, 0, ssa_const(s, argument_type, SC_INT));
          ssa_descriptor_store(s, slot, DYN_TYPE_ANY, 1, box);
        } else ssa_initialize(s, ssa_add_offset(s, array, (int64_t)k * element), pack_type, argument, depth + 1);
      }
      value = array; length = ssa_const(s, extra, SC_INT);
    }
    if (ctx->rv32 || ctx->t32) {
      groups[3 * group_count] = type;
      groups[3 * group_count + 1] = list.count / 3;
      groups[3 * group_count++ + 2] = count;
    }
    if (by_pointer) {
      /* Indirect composites point at a caller-owned snapshot taken now. */
      uint32_t size, alignment;
      if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); break; }
      int32_t copy = ssa_temporary(s, type);
      ssa_copy_aggregate(s, copy, value, size, alignment);
      if (ctx->rv32 || ctx->t32) {
        if (list.count / 3 >= 512) { SSA_GIVE_UP(s); break; }
        ssa_argument(s, &list, copy, SSA_ILP32_PART + parts[0].cls, DYN_TYPE_RAWPTR);
      } else if (parts[0].cls >= 0) ssa_argument(s, &list, copy, parts[0].cls, 0);
      else ssa_argument(s, &list, copy, SSA_STACK + (int32_t)stack_slot(ctx, &parts[0], &stack), -8);
      continue;
    }
    if (i < fixed || !packed) {
      const DynIrExpr *named = &ir->expressions[ir->items[e->item_start + i].expression];
      uint32_t local;
      /* A call's result lands in a fresh temporary that nothing else
         names, so later arguments cannot change it either. */
      s->stable_argument = (named->kind == DYN_EXPR_NAME && named->integer >= s->f->local_start &&
                            named->integer - s->f->local_start < s->f->local_count &&
                            ssa_local_index(s, named->integer, &local) && !s->address_exposed[local]) ||
                           named->kind == DYN_EXPR_CALL || named->kind == DYN_EXPR_INDIRECT_CALL;
    }
    ssa_pass(s, &list, type, value, length, parts, count, &stack);
    s->stable_argument = false;
    /* Microsoft x64 variadic callees read a float from its integer
       register too. */
    if (c_variadic && ctx->win64 && float_type(type) && count == 1 && parts[0].cls >= 8)
      ssa_argument(s, &list, ssa_emit(s, SO_BITS, SC_INT, value, -1, -1, 0, 0), parts[0].cls - 8, 0);
  }
  if (s->unsupported || s->failed) return 0;
  if (indirect) ssa_argument(s, &list, target, SSA_TARGET, 0);
  /* System V x86-64: AL bounds the vector registers a variadic callee reads.
     An indirect call's target arrives in RAX too: the emitter moves it to
     R11 and sets AL from al_count. */
  else if (c_variadic && !ctx->a64 && !ctx->rv64 && !ctx->win64) ssa_argument(s, &list, ssa_const(s, fp, SC_INT), SSA_TARGET, 0);
  int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, indirect ? 0 : ctx->function_symbols[e->integer], indirect ? 2 : 0);
  if (!s->failed && !indirect && !sret && e->integer < ir->function_count && ir->functions[e->integer].readonly_fn)
    s->values[call].readonly_call = true;
  if (!s->failed && indirect && c_variadic && !ctx->a64 && !ctx->rv64 && !ctx->win64) s->values[call].al_count = (uint8_t)(fp + 1);
  if (!s->failed) {
    ssa_set_val_list(s, &s->values[call], ssa_list(s, list.items, list.count));
    ssa_set_val_count(s, &s->values[call], list.count / 3);
    if (ctx->rv32 || ctx->t32) {
      uint32_t at = ssa_list(s, groups, 3 * group_count);
      ssa_set_call_abi(s, (uint32_t)call, (uint32_t)(e - ir->expressions) + 1, at, group_count);
    }
  }
  if (stack > s->outgoing) s->outgoing = stack;
  s->calls = true;
  if (result == DYN_TYPE_VOID) return 0;
  if (sret) return result_address;
  if (pair_value(result)) {
    int32_t data = ssa_emit(s, SO_RESULT, SC_INT, call, -1, -1, 0, (ctx->rv32 || ctx->t32) ? result : 0);
    int32_t length = (ret_len_param >= 0 && ret_len_arg >= 0)
                         ? ret_len_arg
                         : ssa_emit(s, SO_RESULT, SC_INT, call, -1, -1, 1, (ctx->rv32 || ctx->t32) ? result : 0);
    if ((ctx->rv32 || ctx->t32) && descriptor(result)) {
      if (result != DYN_TYPE_ANY) data = ssa_normalize(s, data, DYN_TYPE_USIZE);
      length = ssa_normalize(s, length, DYN_TYPE_USIZE);
    }
    if (second) *second = length;
    return data;
  }
  if (aggregate(ir, result)) {
    SsaPart parts[4]; unsigned count;
    if (!ssa_call_result_parts(s, result, ctx->t32 && plan.variadic, parts, &count)) { SSA_GIVE_UP(s); return 0; }
    int32_t values[4];
    for (unsigned i = 0; i < count; ++i)
      values[i] = ssa_emit(s, SO_RESULT, parts[i].floating ? (parts[i].size == 4 ? SC_F32 : SC_F64) : SC_INT, call, -1, -1, parts[i].aux, (ctx->rv32 || ctx->t32) ? result : 0);
    /* The emitter pops x87 results right after the call, used or not. */
    for (unsigned i = 0; i < count && !s->failed; ++i) {
      if (parts[i].aux < X_X87) continue;
      if (!s->x87_offset) s->x87_offset = ssa_reserve(s, 16, 16);
      unsigned j = (unsigned)(parts[i].aux - X_X87);
      SsaValue *c = &s->values[call];
      if ((c->x87 & 3u) < j + 1) c->x87 = (uint8_t)((c->x87 & ~3u) | (j + 1));
      if (parts[i].size == 4) c->x87 |= (uint8_t)(4u << j);
    }
    int32_t address = destination >= 0 ? destination : ssa_temporary(s, result);
    for (unsigned i = 0; i < count; ++i) {
      if (parts[i].floating) ssa_store(s, address, -1, 1, parts[i].offset, SSA_MEM(parts[i].size == 4 ? 32 : 64, 0, 1), values[i]);
      else ssa_store_bytes(s, address, parts[i].offset, parts[i].size, values[i]);
    }
    return address;
  }
  int64_t rmeta = (ctx->rv32 || ctx->t32) ? result : 0;
  bool dyn_norm = false;
  if (!indirect && !ctx->rv64 && !ctx->rv32 && !ctx->t32 && e->integer < ir->function_count &&
      !payload_enum(ir, result) && !float_type(result)) {
    const DynIrFunction *callee = &ir->functions[e->integer];
    if (!callee->foreign && !callee->asm_only && !callee->asm_ends && !callee->asm_kept) {
      DynType st = storage_type(ir, result);
      unsigned bits = dyn_type_is_pointer(st) || dyn_type_is_function(st) || st == DYN_TYPE_RAWPTR || st == DYN_TYPE_CSTR
                        ? backend_pointer_bits : integer_bits(st);
      if (bits > 0 && bits < 64) rmeta = SSA_MEM(bits, signed_scalar(st), 0);
      dyn_norm = true;
    }
  }
  int32_t v = ssa_emit(s, SO_RESULT, ssa_class(result), call, -1, -1, float_type(result) ? X_XMM0 : 0, rmeta);
  if (!s->failed && !indirect && callee && result == DYN_TYPE_RAWPTR &&
      (!strcmp(callee->name, "dyn_region_alloc") || !strcmp(callee->name, "dyn_region_try_alloc")) &&
      e->item_count == 3) {
    DynExprId al_expr = ir->items[e->item_start + 2].expression;
    if (al_expr < ir->expression_count && ir->expressions[al_expr].kind == DYN_EXPR_INT) {
      uint64_t ca = ir->expressions[al_expr].integer;
      if (ca == 0) ca = 1;
      if ((ca & (ca - 1)) == 0) {
        s->values[v].element_address = true;
        s->values[v].element_align = (uint8_t)ssa_low_zero_bits(ca, 6);
      }
    }
  }
  return dyn_norm ? v : ssa_normalize(s, v, result);
}
static bool ssa_expr_is_all_zero(const DynIrProgram *ir, DynExprId id) {
  if (id == DYN_NO_EXPR || id >= ir->expression_count) return true;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_INT) return e->integer == 0;
  if (e->kind == DYN_EXPR_BOOL) return !e->boolean;
  if (e->kind == DYN_EXPR_NIL) return true;
  if (e->kind == DYN_EXPR_FLOAT) {
    uint64_t bits;
    memcpy(&bits, &e->floating, sizeof(bits));
    return bits == 0;
  }
  return false;
}
void ssa_initialize(Ssa *s, int32_t destination, DynType type, DynExprId id, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (s->unsupported || s->failed || depth > MAX_DEPTH) { SSA_GIVE_UP(s); return; }
  const DynIrExpr *value = id == DYN_NO_EXPR ? NULL : &ir->expressions[id];
  if (value_type(ir, type)) {
    int32_t v, second = -1;
    if (value) v = ssa_expr(s, id, &second, depth + 1);
    else { v = ssa_const(s, 0, ssa_class(type)); second = ssa_const(s, 0, SC_INT); }
    ssa_store_value(s, destination, type, v, second);
    return;
  }
  uint32_t size, alignment;
  if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
  /* Small literals are built field by field so ssa_forward sees the values. */
  if (value && s->ctx->literal_offsets && s->ctx->literal_offsets[id] && size > 64) {
    int32_t source = s->ctx->wasm
                         ? ssa_symbol(s, s->ctx->literal_offsets[id], SYM_GLOBAL, 0)
                         : ssa_symbol(s, s->ctx->literals_symbol, SYM_LOCAL, s->ctx->literal_offsets[id] - 1);
    ssa_emit(s, SO_COPYMEM, SC_NONE, destination, source, -1, size, 1);
    return;
  }
  if (!value || value->kind == DYN_EXPR_ARRAY || value->kind == DYN_EXPR_STRUCT) {
    if (value && value->kind == DYN_EXPR_ARRAY && dyn_type_is_simd(type) && dyn_simd_bytes(type) == 16 &&
        !s->ctx->no_float && !s->ctx->rv64 && !s->ctx->rv32 && !s->ctx->t32 &&
        (uint64_t)value->item_start + value->item_count <= ir->item_count &&
        value->item_count == dyn_simd_lanes(type) && value->item_count > 0) {
      DynType elem_type = dyn_simd_elem(type);
      DynExprId e0_id = ir->items[value->item_start].expression;
      if (e0_id < ir->expression_count && !ssa_expr_is_all_zero(ir, e0_id)) {
        const DynIrExpr *e0 = &ir->expressions[e0_id];
        if (e0->type == elem_type &&
            (e0->kind == DYN_EXPR_NAME || e0->kind == DYN_EXPR_INT || e0->kind == DYN_EXPR_FLOAT)) {
          bool same = true;
          for (uint32_t i = 1; i < value->item_count; ++i) {
            DynExprId ei_id = ir->items[value->item_start + i].expression;
            if (ei_id >= ir->expression_count) { same = false; break; }
            const DynIrExpr *ei = &ir->expressions[ei_id];
            if (ei->kind != e0->kind || ei->type != elem_type) { same = false; break; }
            if ((e0->kind == DYN_EXPR_NAME || e0->kind == DYN_EXPR_INT) && ei->integer != e0->integer) { same = false; break; }
            if (e0->kind == DYN_EXPR_FLOAT && memcmp(&ei->floating, &e0->floating, sizeof(double)) != 0) { same = false; break; }
          }
          if (same) {
            int32_t sv = ssa_expr(s, e0_id, NULL, depth + 1);
            int32_t vec = ssa_emit(s, SO_VOP, SC_V128, sv, -1, -1, (int64_t)type, -1);
            ssa_emit(s, SO_VSTORE_VEC, SC_NONE, destination, -1, vec, 0, 0);
            return;
          }
        }
      }
    }
    ssa_emit(s, SO_ZEROMEM, SC_NONE, destination, -1, -1, size, 0);
    if (value && value->kind == DYN_EXPR_ARRAY) {
      bool simd = dyn_type_is_simd(type);
      if ((!simd && !dyn_type_is_array(type)) || (uint64_t)value->item_start + value->item_count > ir->item_count) { SSA_GIVE_UP(s); return; }
      DynType elem_type = simd ? dyn_simd_elem(type) : ir->arrays[type - DYN_TYPE_ARRAY_BASE].element;
      uint64_t arr_len = simd ? dyn_simd_lanes(type) : ir->arrays[type - DYN_TYPE_ARRAY_BASE].length;
      uint32_t element, a;
      if (value->item_count > arr_len || !layout(ir, elem_type, &element, &a, 0)) { SSA_GIVE_UP(s); return; }
      for (uint32_t i = 0; i < value->item_count; ++i) {
        DynExprId elem_id = ir->items[value->item_start + i].expression;
        if (ssa_expr_is_all_zero(ir, elem_id)) continue;
        ssa_initialize(s, ssa_add_offset(s, destination, (int64_t)i * element), elem_type,
                       elem_id, depth + 1);
      }
    } else if (value) {
      if (!dyn_type_is_struct(type) || (uint64_t)value->item_start + value->item_count > ir->item_count) { SSA_GIVE_UP(s); return; }
      const DynIrStruct *record = &ir->structs[type - DYN_TYPE_STRUCT_BASE];
      for (uint32_t i = 0; i < value->item_count; ++i) {
        uint32_t field = ir->items[value->item_start + i].field_index, offset;
        if (!field_offset(ir, type, field, &offset)) { SSA_GIVE_UP(s); return; }
        const DynIrField *definition = &ir->fields[record->field_start + field];
        DynExprId expr = ir->items[value->item_start + i].expression;
        ssa_initialize(s, ssa_add_offset(s, destination, offset), definition->type, expr, depth + 1);
      }
    }
    return;
  }
  int32_t source = ssa_expr(s, id, NULL, depth + 1);
  ssa_copy_aggregate(s, destination, source, size, alignment);
}

/* ---- Statements ---- */

static void ssa_statements(Ssa *s, uint32_t start, uint32_t count, unsigned depth);
static void ssa_statement_value(Ssa *, const DynIrStmt *, unsigned);
static void ssa_return(Ssa *s, int32_t value, int32_t second) {
  if (s->current == UINT32_MAX) return;
  SsaBlock *b = &s->blocks[s->current];
  b->kind = SB_RETURN; b->control = value; b->control2 = second;
  s->current = UINT32_MAX;
}
/* Snapshot scalar initializers before touching the caller's result: inputs
   (including pointers read by later initializers) may overlap that result.
   Keep the default-then-explicit order used by ssa_initialize, even for an
   overridden default. Everything else retains the ordinary temporary path. */
static bool ssa_return_literal(Ssa *s, DynExprId id) {
  const DynIrProgram *ir = s->ir;
  DynType type = s->f->return_type;
  if (s->return_slot == UINT32_MAX || s->f->is_main || s->defer_count || s->unwinding ||
      s->ctx->rv32 || s->ctx->t32 || s->ctx->wasm || id >= ir->expression_count || !dyn_type_is_struct(type) ||
      type - DYN_TYPE_STRUCT_BASE >= ir->struct_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_STRUCT || e->type != type ||
      (uint64_t)e->item_start + e->item_count > ir->item_count) return false;
  const DynIrStruct *record = &ir->structs[type - DYN_TYPE_STRUCT_BASE];
  /* Bound staging space; larger literals simply use the existing path. */
  if ((uint64_t)record->field_count + e->item_count > 64) return false;
  DynExprId expressions[64];
  DynType types[64];
  uint32_t offsets[64], count = 0, size, alignment;
  int32_t values[64];
  if (!layout(ir, type, &size, &alignment, 0) || size > 64) return false;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    uint32_t field = ir->items[e->item_start + i].field_index;
    if (field >= record->field_count) return false;
    const DynIrField *definition = &ir->fields[record->field_start + field];
    if (!scalar(ir, definition->type)) return false;
    DynExprId expr = ir->items[e->item_start + i].expression;
    if (expr >= ir->expression_count || !field_offset(ir, type, field, &offsets[count])) return false;
    expressions[count] = expr;
    types[count++] = definition->type;
  }
  uint32_t saved_origin = s->check_origin;
  if (e->check_origin) s->check_origin = e->check_origin;
  for (uint32_t i = 0; i < count; ++i) values[i] = ssa_expr(s, expressions[i], NULL, 3);
  s->check_origin = saved_origin;
  int32_t pointer = ssa_load(s, ssa_frame(s, s->return_slot), -1, 1, 0, SSA_MEM(64, 0, 0));
  /* Include unspecified fields and padding, just like the temporary. */
  ssa_emit(s, SO_ZEROMEM, SC_NONE, pointer, -1, -1, size, 0);
  for (uint32_t i = 0; i < count; ++i)
    ssa_store_value(s, ssa_add_offset(s, pointer, offsets[i]), types[i], values[i], -1);
  ssa_return(s, pointer, -1);
  return true;
}
/* `p.* = T{...}`, `a[i] = T{...}` or `x.f = T{...}` for a struct literal of
   scalar and slice fields: every field value first, in the literal's order,
   then the destination zeroed (padding and unnamed fields, as the temporary
   had them) and each field stored. Nothing is stored before every field is
   evaluated, so this is the temporary and its copy without the copy, whose
   wide reloads of narrow stores stall (block_init's arena header copy was
   half the unmodified lang-compare parser's time). */
static bool ssa_literal_in_place(Ssa *s, int32_t destination, DynType type, DynExprId id) {
  const DynIrProgram *ir = s->ir;
  if (s->ctx->rv32 || s->ctx->t32 || id >= ir->expression_count || !dyn_type_is_struct(type) ||
      type - DYN_TYPE_STRUCT_BASE >= ir->struct_count || (s->ctx->literal_offsets && s->ctx->literal_offsets[id])) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_STRUCT || e->type != type || e->item_count > 64 ||
      (uint64_t)e->item_start + e->item_count > ir->item_count) return false;
  const DynIrStruct *record = &ir->structs[type - DYN_TYPE_STRUCT_BASE];
  DynExprId expressions[64];
  DynType types[64];
  uint32_t offsets[64], count = 0, size, alignment;
  int32_t values[64], seconds[64];
  /* Up to 64 bytes (SSA_TRACKED), forwarding already turns the copy into the
     temporary's stores (ssa_copy_known). */
  if (!layout(ir, type, &size, &alignment, 0) || size <= 64 || size > 512) return false;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    uint32_t field = ir->items[e->item_start + i].field_index;
    if (field >= record->field_count) return false;
    const DynIrField *definition = &ir->fields[record->field_start + field];
    if (!value_type(ir, definition->type) || definition->type == DYN_TYPE_ANY) return false;
    DynExprId expr = ir->items[e->item_start + i].expression;
    if (expr >= ir->expression_count || !field_offset(ir, type, field, &offsets[count])) return false;
    expressions[count] = expr;
    types[count++] = definition->type;
  }
  uint32_t saved_origin = s->check_origin;
  if (e->check_origin) s->check_origin = e->check_origin;
  for (uint32_t i = 0; i < count; ++i) {
    seconds[i] = -1;
    values[i] = ssa_expr(s, expressions[i], pair_value(types[i]) ? &seconds[i] : NULL, 3);
  }
  s->check_origin = saved_origin;
  if (s->failed || s->current == UINT32_MAX) return true;
  ssa_emit(s, SO_ZEROMEM, SC_NONE, destination, -1, -1, size, 0);
  for (uint32_t i = 0; i < count; ++i)
    ssa_store_value(s, ssa_add_offset(s, destination, offsets[i]), types[i], values[i], seconds[i]);
  return true;
}
/* Ends the block with a return of the function's result: registers per the
   System V classification, or a copy through the caller's result pointer. */
void ssa_return_value(Ssa *s, int32_t value, int32_t second) {
  const DynIrProgram *ir = s->ir;
  DynType type = s->f->return_type;
  if (s->current == UINT32_MAX) return;
  /* An instrumented main writes the profile as it returns. */
  if (s->f->is_main && s->ctx->profile_generate) {
    ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, RUNTIME_PROFILE_WRITE, 1);
    s->calls = true;
  }
  /* fn main() exits 0; fn main() i32 exits with its result. */
  if (s->f->is_main && (type != DYN_TYPE_I32 || value < 0)) { ssa_return(s, ssa_const(s, 0, SC_INT), -1); return; }
  if (s->ctx->wasm) {
    if (type == DYN_TYPE_VOID) { ssa_return(s, -1, -1); return; }
    size_t fn_idx = (size_t)(s->f - ir->functions);
    if (s->ctx->wasm_fn_mv && fn_idx < ir->function_count && s->ctx->wasm_fn_mv[fn_idx]) {
      WasmMvLeaf leaves[4];
      unsigned lc = 0;
      if (!wasm_mv_leaves(ir, type, leaves, &lc)) { SSA_GIVE_UP(s); return; }
      int32_t lv[4] = {-1, -1, -1, -1};
      if (pair_value(type)) {
        lv[0] = value;
        lv[1] = second;
      } else {
        for (unsigned k = 0; k < lc; ++k)
          lv[k] = ssa_load_value(s, ssa_add_offset(s, value, leaves[k].offset), leaves[k].type, NULL);
      }
      SsaBlock *block = &s->blocks[s->current];
      block->kind = SB_RETURN;
      block->control = lv[0];
      block->control2 = lv[1];
      block->control3 = lv[2];
      block->control4 = lv[3];
      block->succ[0] = block->succ[1] = UINT32_MAX;
      s->current = UINT32_MAX;
      return;
    }
    if (ssa_wasm_sret(ir, type)) {
      int32_t pointer = s->return_param;
      if (pointer < 0) { SSA_GIVE_UP(s); return; }
      if (pair_value(type)) {
        ssa_store_value(s, pointer, type, value, second);
      } else {
        uint32_t size, alignment;
        if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
        ssa_copy_aggregate(s, pointer, value, size, alignment);
      }
      ssa_return(s, -1, -1);
      return;
    }
    if (ssa_wasm_agg(ir, type)) {
      DynType flat = ssa_wasm_flat(ir, type);
      int32_t v = ssa_load_value(s, value, flat, NULL);
      ssa_return(s, v, -1);
      return;
    }
    ssa_return(s, value, -1);
    return;
  }
  if (type == DYN_TYPE_VOID || value_type(ir, type)) {
    if (scalar(ir, type) && value >= 0) value = ssa_rv_word(s, value, type);
    if ((s->ctx->rv32 || s->ctx->t32) && descriptor(type)) {
      if (type != DYN_TYPE_ANY) value = ssa_normalize(s, value, DYN_TYPE_USIZE);
      second = ssa_normalize(s, second, DYN_TYPE_USIZE);
    }
    ssa_return(s, value, second);
    return;
  }
  uint32_t size, alignment;
  if (!aggregate(ir, type) || !layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
  if (s->return_slot != UINT32_MAX) {
    int32_t pointer = ssa_load(s, ssa_frame(s, s->return_slot), -1, 1, 0, SSA_MEM((s->ctx->rv32 || s->ctx->t32) ? 32 : 64, 0, 0));
    ssa_copy_aggregate(s, pointer, value, size, alignment);
    ssa_return(s, pointer, -1);
    return;
  }
  SsaPart layout_parts[4]; unsigned count;
  if (!ssa_struct_parts(s, type, layout_parts, &count)) { SSA_GIVE_UP(s); return; }
  int32_t parts[4] = {-1, -1, -1, -1};
  for (unsigned i = 0; i < count; ++i)
    parts[i] = layout_parts[i].floating
               ? ssa_load(s, value, -1, 1, layout_parts[i].offset, SSA_MEM(layout_parts[i].size == 4 ? 32 : 64, 0, 1))
               : ssa_rv_word(s, ssa_load_bytes(s, value, layout_parts[i].offset, layout_parts[i].size), layout_parts[i].leaf);
  uint32_t block = s->current;
  ssa_return(s, parts[0], parts[1]);
  s->blocks[block].control3 = parts[2]; s->blocks[block].control4 = parts[3];
}
/* One side of a range test on local `x`: `x >= c`, `x > c`, `c <= x` or
   `c < x` gives its low end (lower), `x <= c`, `x < c`, `c >= x` or `c > x`
   its high end. The constant is the IR literal's value. */
static bool ssa_range_side(const DynIrProgram *ir, DynExprId id, bool lower, uint64_t *local, DynExprId *constant,
                           int *adjust) {
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_BINARY || e->op < DYN_OP_LT || e->op > DYN_OP_GE) return false;
  if (e->left >= ir->expression_count || e->right >= ir->expression_count) return false;
  const DynIrExpr *l = &ir->expressions[e->left], *r = &ir->expressions[e->right];
  bool literal_r = r->kind == DYN_EXPR_INT || r->kind == DYN_EXPR_CHAR, literal_l = l->kind == DYN_EXPR_INT || l->kind == DYN_EXPR_CHAR;
  DynOperator op = e->op;
  const DynIrExpr *name;
  if (l->kind == DYN_EXPR_NAME && literal_r) { name = l; *constant = e->right; }
  else if (r->kind == DYN_EXPR_NAME && literal_l) {
    name = r; *constant = e->left;
    /* c <= x is x >= c, and so on. */
    op = op == DYN_OP_LT ? DYN_OP_GT : op == DYN_OP_LE ? DYN_OP_GE : op == DYN_OP_GT ? DYN_OP_LT : DYN_OP_LE;
  } else return false;
  if (lower ? (op != DYN_OP_GE && op != DYN_OP_GT) : (op != DYN_OP_LE && op != DYN_OP_LT)) return false;
  *local = name->integer;
  *adjust = op == DYN_OP_GT ? 1 : op == DYN_OP_LT ? -1 : 0;
  return integer_type(storage_type(ir, name->type)) && storage_type(ir, name->type) != DYN_TYPE_BOOL;
}
/* `lo <= x && x <= hi` on one local with constant ends (in any of the
   spellings ssa_range_side takes) is the single unsigned test
   x - lo <=u hi - lo: for signed and unsigned x alike, as long as lo <= hi
   in x's type. Returns the comparison, or -1 when e is not one. */
static int32_t ssa_range_test(Ssa *s, const DynIrExpr *e, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (e->kind != DYN_EXPR_BINARY || e->op != DYN_OP_LOGICAL_AND || s->ctx->debug_mode) return -1;
  uint64_t low_local, high_local;
  DynExprId low_id, high_id;
  int low_adjust, high_adjust;
  if (!ssa_range_side(ir, e->left, true, &low_local, &low_id, &low_adjust) ||
      !ssa_range_side(ir, e->right, false, &high_local, &high_id, &high_adjust) || low_local != high_local)
    return -1;
  DynType type = storage_type(ir, ir->expressions[e->left].left < ir->expression_count &&
                                      ir->expressions[ir->expressions[e->left].left].kind == DYN_EXPR_NAME
                                  ? ir->expressions[ir->expressions[e->left].left].type
                                  : ir->expressions[ir->expressions[e->left].right].type);
  bool sign = signed_scalar(type);
  int32_t x = ssa_expr(s, ir->expressions[e->left].left < ir->expression_count &&
                              ir->expressions[ir->expressions[e->left].left].kind == DYN_EXPR_NAME
                          ? ir->expressions[e->left].left : ir->expressions[e->left].right, NULL, depth + 1);
  int32_t lo_value = ssa_expr(s, low_id, NULL, depth + 1), hi_value = ssa_expr(s, high_id, NULL, depth + 1);
  uint64_t lo, hi;
  if (s->failed || !ssa_is_const(s, lo_value, &lo) || !ssa_is_const(s, hi_value, &hi)) return -1;
  /* x > c with c the type's maximum, or x < c with c its minimum: no x. */
  uint64_t max = sign ? (uint64_t)INT64_MAX : UINT64_MAX, min = sign ? (uint64_t)INT64_MIN : 0;
  if ((low_adjust > 0 && lo == max) || (high_adjust < 0 && hi == min)) return -1;
  lo += (uint64_t)(int64_t)low_adjust;
  hi += (uint64_t)(int64_t)high_adjust;
  if (sign ? (int64_t)lo > (int64_t)hi : lo > hi) return -1;
  int32_t offset = ssa_emit(s, SO_SUB, SC_INT, x, ssa_const(s, lo, SC_INT), -1, 0, 0);
  return ssa_compare(s, offset, ssa_const(s, hi - lo, SC_INT), CC_BE);
}
/* Whether evaluating id can neither trap nor touch memory nor call: locals,
   literals, comparisons, wrapping arithmetic, ! and the short circuits of
   these. Such a right side of && or || can run unconditionally. */
static bool ssa_pure_condition(const DynIrProgram *ir, DynExprId id, unsigned *budget) {
  if (id >= ir->expression_count || !*budget) return false;
  --*budget;
  const DynIrExpr *e = &ir->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_NAME: return e->integer < ir->local_count && !float_type(e->type);
  case DYN_EXPR_INT: case DYN_EXPR_CHAR: case DYN_EXPR_BOOL: return true;
  case DYN_EXPR_UNARY: return e->op == DYN_OP_NOT && ssa_pure_condition(ir, e->left, budget);
  case DYN_EXPR_BINARY: {
    bool comparison = e->op >= DYN_OP_EQ && e->op <= DYN_OP_GE;
    bool logical = e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR;
    bool arithmetic = (e->op == DYN_OP_ADD || e->op == DYN_OP_SUB || e->op == DYN_OP_BIT_AND || e->op == DYN_OP_BIT_OR ||
                       e->op == DYN_OP_BIT_XOR) && (e->wrap || !dyn_op_wraps(e->op));
    if (!comparison && !logical && !arithmetic) return false;
    if (e->left >= ir->expression_count || float_type(ir->expressions[e->left].type)) return false;
    return ssa_pure_condition(ir, e->left, budget) && ssa_pure_condition(ir, e->right, budget);
  }
  default: return false;
  }
}
/* Evaluates a condition into a branch. */
static void ssa_condition(Ssa *s, DynExprId id, uint32_t yes, uint32_t no, unsigned depth) {
  const DynIrExpr *e = &s->ir->expressions[id];
  int32_t range = ssa_range_test(s, e, depth);
  if (range >= 0) { ssa_branch(s, range, yes, no); return; }
  if (e->kind == DYN_EXPR_BINARY && (e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR)) {
    uint32_t middle = ssa_block(s);
    if (s->failed) return;
    if (e->op == DYN_OP_LOGICAL_AND) ssa_condition(s, e->left, middle, no, depth + 1);
    else ssa_condition(s, e->left, yes, middle, depth + 1);
    ssa_seal(s, middle);
    s->current = middle;
    ssa_condition(s, e->right, yes, no, depth + 1);
    return;
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NOT) { ssa_condition(s, e->left, no, yes, depth + 1); return; }
  int32_t v = ssa_expr(s, id, NULL, depth + 1);
  ssa_branch(s, v, yes, no);
}
static SsaLoop *ssa_target_loop(Ssa *s, uint32_t id) {
  for (unsigned i = s->loop_count; i > 0; --i) if (s->loops[i - 1].id == id) return &s->loops[i - 1];
  SSA_GIVE_UP(s);
  return NULL;
}
/* Assigns a scalar or descriptor value to a local, in a register or memory. */
void ssa_set_local(Ssa *s, uint32_t local, int32_t value, int32_t second) {
  DynType type = s->ir->locals[s->f->local_start + local].type;
  if (ssa_in_memory(s, local)) { ssa_store_value(s, ssa_local_address(s, local), type, value, second); return; }
  ssa_write(s, 2 * local, value);
  if (pair_value(type)) ssa_write(s, 2 * local + 1, second);
}
/* A declaration can reuse its result storage only while it is private. Also
   reject references in its initializer, including a previous loop iteration. */
static bool ssa_mentions_local(Ssa *s, DynExprId id, uint64_t local, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (id == DYN_NO_EXPR) return false;
  if (id >= ir->expression_count || depth > MAX_DEPTH) return true;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_NAME && e->integer == local) return true;
  if (ssa_mentions_local(s, e->left, local, depth + 1) ||
      ssa_mentions_local(s, e->right, local, depth + 1)) return true;
  if (e->kind == DYN_EXPR_SLICE && ssa_mentions_local(s, (DynExprId)e->integer, local, depth + 1)) return true;
  if ((uint64_t)e->item_start + e->item_count > ir->item_count) return true;
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (ssa_mentions_local(s, ir->items[e->item_start + i].expression, local, depth + 1)) return true;
  return false;
}
/* A struct or array literal whose items are all constants, at any depth. */
static bool ssa_constant_literal(const DynIrProgram *ir, DynExprId id, unsigned depth) {
  if (id >= ir->expression_count || depth > 16) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_STRUCT && e->kind != DYN_EXPR_ARRAY) return false;
  if ((uint64_t)e->item_start + e->item_count > ir->item_count) return false;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    DynExprId item = ir->items[e->item_start + i].expression;
    if (item >= ir->expression_count) return false;
    const DynIrExpr *x = &ir->expressions[item];
    while (x->kind == DYN_EXPR_CONVERT && x->left < ir->expression_count) x = &ir->expressions[x->left];
    bool constant = x->kind == DYN_EXPR_INT || x->kind == DYN_EXPR_FLOAT || x->kind == DYN_EXPR_BOOL ||
                    x->kind == DYN_EXPR_CHAR || x->kind == DYN_EXPR_NIL || x->kind == DYN_EXPR_STRING;
    if (!constant && !ssa_constant_literal(ir, (DynExprId)(x - ir->expressions), depth + 1)) return false;
  }
  return true;
}
static void ssa_assign(Ssa *s, const DynIrStmt *st) {
  const DynIrProgram *ir = s->ir;
  if (st->kind == DYN_STMT_ASSIGN && st->local_id == UINT32_MAX && st->target == DYN_NO_EXPR) {
    ssa_expr(s, st->expression, NULL, 0);
    return;
  }
  /* Locals declared or assigned whole. */
  if (st->kind == DYN_STMT_LOCAL || (st->kind == DYN_STMT_ASSIGN && st->target == DYN_NO_EXPR) ||
      (st->target < ir->expression_count && ir->expressions[st->target].kind == DYN_EXPR_NAME)) {
    uint64_t id = st->target != DYN_NO_EXPR && st->kind == DYN_STMT_ASSIGN ? ir->expressions[st->target].integer : st->local_id;
    uint32_t local;
    if (!ssa_local_index(s, id, &local)) return;
    DynType type = ir->locals[id].type;
    if (!value_type(ir, type)) {
      if (!ssa_in_memory(s, local)) { SSA_GIVE_UP(s); return; }
      int32_t address = ssa_local_address(s, local);
      if (st->assignment_op != DYN_OP_NONE) {
        if (!dyn_type_is_simd(type)) { SSA_GIVE_UP(s); return; }
        int32_t rhs = ssa_expr(s, st->expression, NULL, 0);
        ssa_simd_assign_op(s, address, type, (DynOperator)st->assignment_op, rhs);
        return;
      }
      if (st->kind == DYN_STMT_ASSIGN) {
        uint32_t size, alignment;
        if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
        int32_t source = ssa_expr(s, st->expression, NULL, 0);
        ssa_copy_aggregate(s, address, source, size, alignment);
      } else {
        const DynIrExpr *value = st->expression < ir->expression_count ? &ir->expressions[st->expression] : NULL;
        if (!s->unwinding && value && value->kind == DYN_EXPR_CALL && value->type == type &&
            dyn_type_is_struct(type) && s->alias[local] < 0 && !s->address_exposed[local] &&
            !ssa_mentions_local(s, st->expression, id, 0)) {
          uint32_t saved_origin = s->check_origin;
          if (value->check_origin) s->check_origin = value->check_origin;
          ssa_call(s, value, NULL, 1, address);
          s->check_origin = saved_origin;
        } else ssa_initialize(s, address, type, st->expression, 0);
      }
      return;
    }
    int32_t value, second = -1;
    if (st->assignment_op != DYN_OP_NONE) {
      if (st->target == DYN_NO_EXPR || descriptor(type)) { SSA_GIVE_UP(s); return; }
      if (int128_type(type)) {
        if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return; }
        int32_t l_hi = -1, r_hi = -1;
        int32_t l_lo = ssa_expr(s, st->target, &l_hi, 0);
        int32_t r_lo = (st->assignment_op == DYN_OP_SHL || st->assignment_op == DYN_OP_SHR)
                           ? ssa_expr(s, st->expression, NULL, 0)
                           : ssa_expr(s, st->expression, &r_hi, 0);
        value = ssa_i128_binary(s, type, (DynOperator)st->assignment_op, st->assignment_wrap,
                                l_lo, l_hi, r_lo, r_hi, &second);
      } else {
        DynIrExpr operation = {.kind = DYN_EXPR_BINARY, .type = type, .op = st->assignment_op, .wrap = st->assignment_wrap,
                               .left = st->target, .right = st->expression};
        int32_t left = ssa_expr(s, st->target, NULL, 0);
        int32_t right = ssa_expr(s, st->expression, NULL, 0);
        value = ssa_binary(s, &operation, left, right);
      }
    } else if (st->expression == DYN_NO_EXPR && st->kind == DYN_STMT_LOCAL) {
      value = ssa_const(s, 0, ssa_class(type)); second = ssa_const(s, 0, SC_INT);
    } else value = ssa_expr(s, st->expression, &second, 0);
    ssa_set_local(s, local, value, second);
    return;
  }
  if (st->target >= ir->expression_count) { SSA_GIVE_UP(s); return; }
  const DynIrExpr *target = &ir->expressions[st->target];
  DynType type = target->type;
  if (!value_type(ir, type)) {
    if (st->assignment_op != DYN_OP_NONE) {
      if (!dyn_type_is_simd(type)) { SSA_GIVE_UP(s); return; }
      int32_t address = ssa_address(s, st->target, 0);
      int32_t rhs = ssa_expr(s, st->expression, NULL, 0);
      ssa_simd_assign_op(s, address, type, (DynOperator)st->assignment_op, rhs);
      return;
    }
    uint32_t size, alignment;
    if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    int32_t address = ssa_address(s, st->target, 0);
    /* A literal of constants, such as a fresh T{}, is built in place: it
       reads no memory the stores could change, so no temporary is needed. */
    if (ssa_constant_literal(ir, st->expression, 0)) {
      ssa_initialize(s, address, type, st->expression, 0);
      return;
    }
    if (ssa_literal_in_place(s, address, type, st->expression)) return;
    int32_t source = ssa_expr(s, st->expression, NULL, 0);
    ssa_copy_aggregate(s, address, source, size, alignment);
    return;
  }
  if (target->kind == DYN_EXPR_GLOBAL && (target->integer >= ir->global_count || ir->globals[target->integer].is_const)) {
    SSA_GIVE_UP(s); return;
  }
  /* Memory targets: the address first, then (compound) its old value, then
     the right side. Globals evaluate the right side before their address. */
  if (target->kind == DYN_EXPR_GLOBAL) {
    int32_t value, second = -1;
    if (st->assignment_op != DYN_OP_NONE) {
      if (descriptor(type)) { SSA_GIVE_UP(s); return; }
      if (int128_type(type)) {
        if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return; }
        int32_t l_hi = -1, r_hi = -1;
        int32_t l_lo = ssa_expr(s, st->target, &l_hi, 0);
        int32_t r_lo = (st->assignment_op == DYN_OP_SHL || st->assignment_op == DYN_OP_SHR)
                           ? ssa_expr(s, st->expression, NULL, 0)
                           : ssa_expr(s, st->expression, &r_hi, 0);
        value = ssa_i128_binary(s, type, (DynOperator)st->assignment_op, st->assignment_wrap,
                                l_lo, l_hi, r_lo, r_hi, &second);
      } else {
        DynIrExpr operation = {.kind = DYN_EXPR_BINARY, .type = type, .op = st->assignment_op, .wrap = st->assignment_wrap,
                               .left = st->target, .right = st->expression};
        int32_t left = ssa_expr(s, st->target, NULL, 0);
        int32_t right = ssa_expr(s, st->expression, NULL, 0);
        value = ssa_binary(s, &operation, left, right);
      }
    } else value = ssa_expr(s, st->expression, &second, 0);
    int32_t address = ssa_global_symbol(s, target->integer);
    ssa_store_value(s, address, type, value, second);
    return;
  }
  if (target->kind != DYN_EXPR_INDEX && target->kind != DYN_EXPR_FIELD &&
      !(target->kind == DYN_EXPR_UNARY && target->op == DYN_OP_DEREF)) { SSA_GIVE_UP(s); return; }
  if (!scalar(ir, type) && !int128_type(type) && st->assignment_op != DYN_OP_NONE) { SSA_GIVE_UP(s); return; }
  int32_t address = ssa_address(s, st->target, 0), value, second = -1;
  if (st->assignment_op != DYN_OP_NONE) {
    if (int128_type(type)) {
      if (s->ctx->rv32 || s->ctx->t32) { SSA_GIVE_UP(s); return; }
      int32_t o_hi = -1, r_hi = -1;
      int32_t o_lo = ssa_load_value(s, address, type, &o_hi);
      int32_t r_lo = (st->assignment_op == DYN_OP_SHL || st->assignment_op == DYN_OP_SHR)
                         ? ssa_expr(s, st->expression, NULL, 0)
                         : ssa_expr(s, st->expression, &r_hi, 0);
      value = ssa_i128_binary(s, type, (DynOperator)st->assignment_op, st->assignment_wrap,
                              o_lo, o_hi, r_lo, r_hi, &second);
    } else {
      int32_t old = ssa_load_value(s, address, type, NULL);
      int32_t right = ssa_expr(s, st->expression, NULL, 0);
      DynIrExpr operation = {.kind = DYN_EXPR_BINARY, .type = type, .op = st->assignment_op, .wrap = st->assignment_wrap,
                             .left = st->target, .right = st->expression};
      value = ssa_binary(s, &operation, old, right);
    }
  } else value = ssa_expr(s, st->expression, &second, 0);
  ssa_store_value(s, address, type, value, second);
}
/* Whether statements may write memory a by-value loop snapshot would
   protect: any call, or an assignment to anything but a register local. */
static bool ssa_expression_calls(const DynIrProgram *ir, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= ir->expression_count || depth > MAX_DEPTH) return id != DYN_NO_EXPR;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_CALL || e->kind == DYN_EXPR_INDIRECT_CALL) return true;
  if (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_BOOL || e->kind == DYN_EXPR_CHAR || e->kind == DYN_EXPR_FLOAT ||
      e->kind == DYN_EXPR_NAME || e->kind == DYN_EXPR_GLOBAL || e->kind == DYN_EXPR_STRING || e->kind == DYN_EXPR_NIL ||
      e->kind == DYN_EXPR_FUNCTION) return false;
  if (ssa_expression_calls(ir, e->left, depth + 1) || ssa_expression_calls(ir, e->right, depth + 1)) return true;
  if (e->kind == DYN_EXPR_SLICE && ssa_expression_calls(ir, (DynExprId)e->integer, depth + 1)) return true;
  if ((uint64_t)e->item_start + e->item_count > ir->item_count) return true;
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (ssa_expression_calls(ir, ir->items[e->item_start + i].expression, depth + 1)) return true;
  return false;
}
static bool ssa_writes_memory(Ssa *s, uint32_t start, uint32_t count, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (depth > MAX_DEPTH || (uint64_t)start + count > ir->child_count) return true;
  for (uint32_t i = 0; i < count; ++i) {
    const DynIrStmt *st = &ir->statements[ir->children[start + i]];
    if (ssa_expression_calls(ir, st->expression, 0) || ssa_expression_calls(ir, st->target, 0)) return true;
    if (st->kind == DYN_STMT_ASSIGN || st->kind == DYN_STMT_LOCAL) {
      uint64_t id = st->local_id;
      if (st->kind == DYN_STMT_ASSIGN && st->target != DYN_NO_EXPR) {
        const DynIrExpr *target = &ir->expressions[st->target];
        if (target->kind != DYN_EXPR_NAME) return true;
        id = target->integer;
      }
      uint32_t local;
      if (id != UINT32_MAX && (!ssa_local_index(s, id, &local) || ssa_in_memory(s, local))) {
        if (st->kind == DYN_STMT_ASSIGN) return true;
      }
    }
    if (st->kind == DYN_STMT_DEFER || st->kind == DYN_STMT_CASE) return true;
    if (ssa_writes_memory(s, st->body_start, st->body_count, depth + 1) ||
        ssa_writes_memory(s, st->else_start, st->else_count, depth + 1)) return true;
  }
  return false;
}
/* The O3 elementwise loop of vector.inc: `for i in 0..N { d[i] = l[i] op r[i] }`
   over local arrays of 32- or 64-bit integers, with a wrapping or bitwise
   operation. Whole 16-byte lanes run as SIMD; the tail stays scalar. */
static bool ssa_vector_array(Ssa *s, DynExprId id, uint32_t index, uint32_t *local, DynType *type, uint64_t *length) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_INDEX || e->left >= ir->expression_count || e->right >= ir->expression_count) return false;
  const DynIrExpr *base = &ir->expressions[e->left], *at = &ir->expressions[e->right];
  if (base->kind != DYN_EXPR_NAME || !dyn_type_is_array(base->type) || at->kind != DYN_EXPR_NAME || at->integer != index ||
      base->integer < s->f->local_start || base->integer - s->f->local_start >= s->f->local_count ||
      base->type - DYN_TYPE_ARRAY_BASE >= ir->array_count) return false;
  const DynIrArray *a = &ir->arrays[base->type - DYN_TYPE_ARRAY_BASE];
  if (a->element != DYN_TYPE_U32 && a->element != DYN_TYPE_I32 && a->element != DYN_TYPE_U64 && a->element != DYN_TYPE_I64) return false;
  *local = (uint32_t)(base->integer - s->f->local_start); *type = a->element; *length = a->length;
  return s->memory_local[*local] && s->alias[*local] < 0;
}
/* Dynamic zero-fill of 1 or 2 slices over 0..stop when stop is proven equal to
   each slice's length (same SSA value), lowering scalar zero loops to hardware
   REP STOSB without changing panic or aliasing semantics. */
static bool ssa_slice_zero_fill(Ssa *s, const DynIrStmt *st) {
  const DynIrProgram *ir = s->ir;
  if (s->ctx->debug_mode || !s->ctx->byte_fill || s->ctx->rv32 || s->ctx->t32 ||
      !st->for_range || st->for_inclusive || st->for_pointer ||
      (st->body_count != 1 && st->body_count != 2) ||
      (uint64_t)st->body_start + st->body_count > ir->child_count ||
      st->target >= ir->expression_count || st->expression >= ir->expression_count) return false;
  const DynIrExpr *start = &ir->expressions[st->target], *stop_e = &ir->expressions[st->expression];
  if (start->kind != DYN_EXPR_INT || start->integer) return false;
  /* Stop expression must be a side-effect-free local or slice .len read. */
  if (stop_e->kind == DYN_EXPR_NAME) {
    uint32_t sl = 0;
    if (!ssa_local_index(s, stop_e->integer, &sl) || ssa_in_memory(s, sl)) return false;
  } else if (stop_e->kind == DYN_EXPR_LEN && stop_e->left < ir->expression_count &&
             ir->expressions[stop_e->left].kind == DYN_EXPR_NAME) {
    uint32_t sl = 0;
    if (!ssa_local_index(s, ir->expressions[stop_e->left].integer, &sl) || ssa_in_memory(s, sl)) return false;
  } else return false;
  DynExprId base_exprs[2];
  unsigned elem_shifts[2];
  for (uint32_t j = 0; j < st->body_count; ++j) {
    uint32_t sid = ir->children[st->body_start + j];
    if (sid >= ir->statement_count) return false;
    const DynIrStmt *assign = &ir->statements[sid];
    if (assign->kind != DYN_STMT_ASSIGN || assign->assignment_op != DYN_OP_NONE ||
        assign->target >= ir->expression_count || assign->expression >= ir->expression_count) return false;
    const DynIrExpr *target = &ir->expressions[assign->target], *value = &ir->expressions[assign->expression];
    if (target->kind != DYN_EXPR_INDEX || target->left >= ir->expression_count || target->right >= ir->expression_count) return false;
    if (value->kind == DYN_EXPR_INT) { if (value->integer != 0) return false; }
    else if (value->kind == DYN_EXPR_FLOAT) {
      uint64_t bits; memcpy(&bits, &value->floating, sizeof(bits));
      if (bits != 0) return false;
    } else return false;
    const DynIrExpr *base = &ir->expressions[target->left], *index = &ir->expressions[target->right];
    if (base->kind != DYN_EXPR_NAME || index->kind != DYN_EXPR_NAME || index->integer != st->local_id ||
        !dyn_type_is_slice(base->type) || base->type - DYN_TYPE_SLICE_BASE >= ir->slice_count) return false;
    uint32_t bl = 0;
    if (!ssa_local_index(s, base->integer, &bl) || ssa_in_memory(s, bl)) return false;
    DynType elem = ir->slices[base->type - DYN_TYPE_SLICE_BASE].element;
    if (!scalar(ir, elem)) return false;
    uint32_t sz = 0, al = 0;
    if (!layout(ir, elem, &sz, &al, 0)) return false;
    unsigned sh = sz == 1 ? 0 : sz == 2 ? 1 : sz == 4 ? 2 : sz == 8 ? 3 : 99;
    if (sh > 3) return false;
    base_exprs[j] = target->left;
    elem_shifts[j] = sh;
  }
  /* Reading non-memory locals emits no instructions, so declining is free. */
  int32_t stop_val = ssa_resolve(s, ssa_expr(s, st->expression, NULL, 0));
  int32_t ptrs[2], lens[2];
  for (uint32_t j = 0; j < st->body_count; ++j) {
    lens[j] = -1;
    ptrs[j] = ssa_expr(s, base_exprs[j], &lens[j], 0);
    if (s->failed || s->unsupported || lens[j] < 0 || ssa_resolve(s, lens[j]) != stop_val) return false;
  }
  for (uint32_t j = 0; j < st->body_count; ++j) {
    int32_t bytes = elem_shifts[j] ? ssa_emit(s, SO_SHL, SC_INT, stop_val, ssa_const(s, elem_shifts[j], SC_INT), -1, 0, 0) : stop_val;
    ssa_emit(s, SO_FILLMEM, SC_NONE, ptrs[j], bytes, -1, 0, 0);
  }
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: bulk zero fill %u slice(s)\n", s->f->name, st->body_count);
  return true;
}
/* A constant forward fill of a defined global byte array has no intermediate
   observable effects or failing accesses. Keep frame arrays out: their region
   forwarding needs a separate memory-state model for bulk fills. */
static bool ssa_byte_fill(Ssa *s, const DynIrStmt *st) {
  const DynIrProgram *ir = s->ir;
  if (!s->ctx->byte_fill || s->ctx->rv32 || s->ctx->t32 ||
      !st->for_range || st->for_inclusive || st->for_pointer ||
      st->body_count != 1 || st->body_start >= ir->child_count ||
      st->target >= ir->expression_count || st->expression >= ir->expression_count) return false;
  const DynIrExpr *start = &ir->expressions[st->target], *stop = &ir->expressions[st->expression];
  if (start->kind != DYN_EXPR_INT || start->integer) return false;
  uint32_t sid = ir->children[st->body_start];
  if (sid >= ir->statement_count) return false;
  const DynIrStmt *assign = &ir->statements[sid];
  if (assign->kind != DYN_STMT_ASSIGN || assign->assignment_op != DYN_OP_NONE ||
      assign->target >= ir->expression_count || assign->expression >= ir->expression_count) return false;
  const DynIrExpr *target = &ir->expressions[assign->target], *value = &ir->expressions[assign->expression];
  if (value->kind != DYN_EXPR_INT || value->integer > UINT8_MAX || target->kind != DYN_EXPR_INDEX ||
      target->left >= ir->expression_count || target->right >= ir->expression_count) return false;
  const DynIrExpr *base = &ir->expressions[target->left], *index = &ir->expressions[target->right];
  if (base->kind != DYN_EXPR_GLOBAL || base->integer >= ir->global_count ||
      index->kind != DYN_EXPR_NAME || index->integer != st->local_id ||
      !dyn_type_is_array(base->type) || base->type - DYN_TYPE_ARRAY_BASE >= ir->array_count) return false;
  const DynIrGlobal *global = &ir->globals[base->integer];
  const DynIrArray *array = &ir->arrays[base->type - DYN_TYPE_ARRAY_BASE];
  if (global->is_const || global->foreign || global->type != base->type || array->element != DYN_TYPE_U8) return false;
  uint64_t count;
  if (stop->kind == DYN_EXPR_INT) count = stop->integer;
  else if (stop->kind == DYN_EXPR_LEN && stop->left < ir->expression_count &&
           ir->expressions[stop->left].kind == DYN_EXPR_GLOBAL &&
           ir->expressions[stop->left].integer == base->integer) count = array->length;
  else return false;
  if (count < 64 || count > UINT32_MAX || count > array->length) return false;
  int32_t address = ssa_global_symbol(s, base->integer);
  ssa_emit(s, SO_FILLMEM, SC_NONE, address, -1, -1, (int64_t)count, (int64_t)value->integer);
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: bulk byte fill %llu elements with %llu\n", s->f->name,
            (unsigned long long)count, (unsigned long long)value->integer);
  return true;
}
/* A byte-count loop has no stores, calls, escaping bindings or pending
   cleanup. Its only observable change is an unsigned 64-bit accumulator.
   The emitter keeps checked increments scalar near overflow. */
static bool ssa_byte_count_private(Ssa *s, uint64_t id) {
  if (id < s->f->local_start || id - s->f->local_start >= s->f->local_count) return false;
  uint32_t local = (uint32_t)(id - s->f->local_start);
  return !s->memory_local[local] && !s->address_exposed[local] && s->alias[local] < 0;
}
static bool ssa_byte_count_unchanged(Ssa *s, uint64_t local, uint32_t start, uint32_t count,
                                     DynExprId *initializer, uint32_t *budget, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (depth > MAX_DEPTH || (uint64_t)start + count > ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (!*budget) return false;
    --*budget;
    const DynIrStmt *st = &ir->statements[ir->children[start + i]];
    if (initializer && st->kind == DYN_STMT_LOCAL && st->local_id == local) {
      if (*initializer != DYN_NO_EXPR) return false;
      *initializer = st->expression;
    }
    if (st->kind == DYN_STMT_ASSIGN &&
        ((st->target == DYN_NO_EXPR && st->local_id == local) ||
         (st->target < ir->expression_count && ir->expressions[st->target].kind == DYN_EXPR_NAME &&
          ir->expressions[st->target].integer == local))) return false;
    if (st->kind == DYN_STMT_FOR && (st->local_id == local || (st->for_index && st->local_id + 1 == local))) return false;
    if (!ssa_byte_count_unchanged(s, local, st->body_start, st->body_count, initializer, budget, depth + 1) ||
        !ssa_byte_count_unchanged(s, local, st->else_start, st->else_count, initializer, budget, depth + 1)) return false;
    if ((uint64_t)st->case_arm_start + st->case_arm_count > ir->case_arm_count) return false;
    for (uint32_t j = 0; j < st->case_arm_count; ++j) {
      if (!*budget) return false;
      --*budget; /* Empty case arms still consume traversal work. */
      const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + j];
      if (!ssa_byte_count_unchanged(s, local, arm->body_start, arm->body_count, initializer, budget, depth + 1)) return false;
    }
  }
  return true;
}
static bool ssa_byte_count_index(Ssa *s, DynExprId id, uint64_t index, uint64_t *source) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_INDEX || e->type != DYN_TYPE_U8 ||
      e->left >= ir->expression_count || e->right >= ir->expression_count) return false;
  const DynIrExpr *base = &ir->expressions[e->left], *at = &ir->expressions[e->right];
  if (base->kind != DYN_EXPR_NAME || at->kind != DYN_EXPR_NAME || at->integer != index ||
      !ssa_byte_count_private(s, base->integer) || !dyn_type_is_slice(base->type) ||
      base->type - DYN_TYPE_SLICE_BASE >= ir->slice_count ||
      ir->slices[base->type - DYN_TYPE_SLICE_BASE].element != DYN_TYPE_U8) return false;
  if (*source != UINT64_MAX && *source != base->integer) return false;
  *source = base->integer;
  return true;
}
static bool ssa_byte_count_predicate(Ssa *s, DynExprId id, uint64_t index, uint64_t byte_local,
                                     uint64_t *source, uint64_t *terms, unsigned *count, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count || depth > 4) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_BINARY) return false;
  if (e->op == DYN_OP_LOGICAL_OR)
    return ssa_byte_count_predicate(s, e->left, index, byte_local, source, terms, count, depth + 1) &&
           ssa_byte_count_predicate(s, e->right, index, byte_local, source, terms, count, depth + 1);
  if (*count == 3 || (e->op != DYN_OP_EQ && e->op != DYN_OP_NE && e->op != DYN_OP_LT && e->op != DYN_OP_GE) ||
      e->left >= ir->expression_count || e->right >= ir->expression_count) return false;
  const DynIrExpr *left = &ir->expressions[e->left], *right = &ir->expressions[e->right];
  if ((right->kind != DYN_EXPR_INT && right->kind != DYN_EXPR_CHAR) ||
      right->integer > UINT8_MAX || left->type != DYN_TYPE_U8) return false;
  if (!(left->kind == DYN_EXPR_NAME && byte_local != UINT64_MAX && left->integer == byte_local) &&
      !ssa_byte_count_index(s, e->left, index, source)) return false;
  *terms |= (right->integer | (uint64_t)(e->op == DYN_OP_LT || e->op == DYN_OP_GE) << 8 |
             (uint64_t)(e->op == DYN_OP_NE || e->op == DYN_OP_GE) << 9) << (10 * (*count)++);
  return true;
}
static bool ssa_byte_count(Ssa *s, const DynIrStmt *st) {
  if (s->ctx->no_float) return false; /* SIMD lowering */
  const DynIrProgram *ir = s->ir;
  if (!s->ctx->vectorize || s->ctx->a64 || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      s->defer_count || !st->for_range || st->for_inclusive || st->for_pointer ||
      (st->body_count != 1 && st->body_count != 2) ||
      (uint64_t)st->body_start + st->body_count > ir->child_count ||
      st->target >= ir->expression_count || st->expression >= ir->expression_count ||
      !ssa_byte_count_private(s, st->local_id)) return false;
  const DynIrExpr *start = &ir->expressions[st->target], *stop = &ir->expressions[st->expression];
  if (start->kind != DYN_EXPR_INT || start->integer || start->type != DYN_TYPE_USIZE || stop->type != DYN_TYPE_USIZE) return false;
  uint64_t source = UINT64_MAX, byte_local = UINT64_MAX;
  unsigned position = 0;
  if (st->body_count == 2) {
    const DynIrStmt *binding = &ir->statements[ir->children[st->body_start]];
    if (binding->kind != DYN_STMT_LOCAL || !ssa_byte_count_private(s, binding->local_id) ||
        !ssa_byte_count_index(s, binding->expression, st->local_id, &source)) return false;
    byte_local = binding->local_id; position = 1;
  }
  const DynIrStmt *condition = &ir->statements[ir->children[st->body_start + position]];
  if (condition->kind != DYN_STMT_IF || condition->else_count || condition->body_count != 1 ||
      condition->body_start >= ir->child_count) return false;
  uint64_t terms = 0; unsigned count = 0;
  if (!ssa_byte_count_predicate(s, condition->expression, st->local_id, byte_local, &source, &terms, &count, 0) ||
      source == UINT64_MAX) return false;
  const DynIrStmt *increment = &ir->statements[ir->children[condition->body_start]];
  if (increment->kind != DYN_STMT_ASSIGN || increment->expression >= ir->expression_count) return false;
  uint64_t accumulator = increment->local_id;
  if (increment->target != DYN_NO_EXPR) {
    if (increment->target >= ir->expression_count || ir->expressions[increment->target].kind != DYN_EXPR_NAME) return false;
    accumulator = ir->expressions[increment->target].integer;
  }
  if (!ssa_byte_count_private(s, accumulator)) return false;
  DynType type = ir->locals[accumulator].type;
  if (type != DYN_TYPE_U64 && type != DYN_TYPE_USIZE) return false;
  const DynIrExpr *one = &ir->expressions[increment->expression];
  if (increment->assignment_op == DYN_OP_NONE) {
    if (one->kind != DYN_EXPR_BINARY || one->op != DYN_OP_ADD ||
        one->left >= ir->expression_count || one->right >= ir->expression_count ||
        ir->expressions[one->left].kind != DYN_EXPR_NAME || ir->expressions[one->left].integer != accumulator) return false;
    one = &ir->expressions[one->right];
  } else if (increment->assignment_op != DYN_OP_ADD) return false;
  if (one->kind != DYN_EXPR_INT || one->integer != 1) return false;
  uint32_t source_local = (uint32_t)(source - s->f->local_start);
  int32_t length = ssa_read(s, 2 * source_local + 1, s->current, SC_INT), end;
  if (stop->kind == DYN_EXPR_LEN && stop->left < ir->expression_count &&
      ir->expressions[stop->left].kind == DYN_EXPR_NAME && ir->expressions[stop->left].integer == source) end = length;
  else if (stop->kind == DYN_EXPR_NAME && ssa_byte_count_private(s, stop->integer))
    end = ssa_read(s, 2 * (uint32_t)(stop->integer - s->f->local_start), s->current, SC_INT);
  else return false;
  if (ssa_resolve(s, end) != ssa_resolve(s, length)) {
    /* Independent provisional phis in an outer loop are not evidence of
       equality. Instead prove the source-level relation: this private slice
       was declared as p[0..n], and neither it nor n is ever assigned. */
    DynExprId initializer = DYN_NO_EXPR;
    uint32_t budget = 4096; /* Shared by both complete-function proofs. */
    if (stop->kind != DYN_EXPR_NAME ||
        !ssa_byte_count_unchanged(s, source, s->f->body_start, s->f->body_count, &initializer, &budget, 0) ||
        !ssa_byte_count_unchanged(s, stop->integer, s->f->body_start, s->f->body_count, NULL, &budget, 0) ||
        initializer >= ir->expression_count) return false;
    const DynIrExpr *slice = &ir->expressions[initializer];
    if (slice->kind != DYN_EXPR_SLICE || slice->integer >= ir->expression_count ||
        ir->expressions[slice->integer].kind != DYN_EXPR_NAME ||
        ir->expressions[slice->integer].integer != stop->integer ||
        (slice->right != DYN_NO_EXPR && (slice->right >= ir->expression_count ||
         ir->expressions[slice->right].kind != DYN_EXPR_INT || ir->expressions[slice->right].integer))) return false;
  }
  uint32_t local = (uint32_t)(accumulator - s->f->local_start);
  int32_t pointer = ssa_read(s, 2 * source_local, s->current, SC_INT);
  int32_t initial = ssa_read(s, 2 * local, s->current, SC_INT);
  uint32_t saved_origin = s->check_origin;
  if (increment->check_origin) s->check_origin = increment->check_origin;
  if (ir->expressions[increment->expression].check_origin) s->check_origin = ir->expressions[increment->expression].check_origin;
  int32_t result = ssa_emit(s, SO_BYTE_COUNT, SC_INT, pointer, length, initial, (int64_t)terms, count);
  s->check_origin = saved_origin;
  ssa_set_local(s, local, result, -1);
  ++s->vectorized;
  if (s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: vectorized byte predicate count (%u terms)\n", s->f->name, count);
  return true;
}
typedef struct {
  uint8_t kind; /* 0: local slice, 1: local array, 2: global array */
  uint32_t id;  /* local slot (relative to f->local_start) or global index */
  uint64_t array_len;
} SsaAxpyBase;
static bool ssa_axpy_same_base(SsaAxpyBase a, SsaAxpyBase b) {
  return a.kind == b.kind && a.id == b.id;
}
static bool ssa_axpy_base_match(Ssa *s, const DynIrExpr *base, SsaAxpyBase *out, DynType *element) {
  const DynIrProgram *ir = s->ir;
  if (base->kind == DYN_EXPR_NAME) {
    if (dyn_type_is_slice(base->type)) {
      if (!ssa_byte_count_private(s, base->integer)) return false;
      *out = (SsaAxpyBase){0, (uint32_t)(base->integer - s->f->local_start), 0};
      *element = ir->slices[base->type - DYN_TYPE_SLICE_BASE].element;
      return true;
    }
    if (dyn_type_is_array(base->type) && base->type - DYN_TYPE_ARRAY_BASE < ir->array_count) {
      uint32_t local;
      if (!ssa_local_index(s, base->integer, &local) || !ssa_in_memory(s, local)) return false;
      *out = (SsaAxpyBase){1, local, ir->arrays[base->type - DYN_TYPE_ARRAY_BASE].length};
      *element = ir->arrays[base->type - DYN_TYPE_ARRAY_BASE].element;
      return true;
    }
    return false;
  }
  if (base->kind == DYN_EXPR_GLOBAL && base->integer < ir->global_count &&
      s->ctx->global_symbols[base->integer] &&
      dyn_type_is_array(base->type) && base->type - DYN_TYPE_ARRAY_BASE < ir->array_count) {
    *out = (SsaAxpyBase){2, (uint32_t)base->integer, ir->arrays[base->type - DYN_TYPE_ARRAY_BASE].length};
    *element = ir->arrays[base->type - DYN_TYPE_ARRAY_BASE].element;
    return true;
  }
  return false;
}
static void ssa_axpy_base_eval(Ssa *s, SsaAxpyBase b, int32_t *ptr, int32_t *len) {
  if (b.kind == 0) {
    *ptr = ssa_read(s, 2 * b.id, s->current, SC_INT);
    *len = ssa_read(s, 2 * b.id + 1, s->current, SC_INT);
  } else if (b.kind == 1) {
    *ptr = ssa_local_address(s, b.id);
    *len = ssa_const(s, b.array_len, SC_INT);
  } else {
    *ptr = ssa_global_symbol(s, b.id);
    *len = ssa_const(s, b.array_len, SC_INT);
  }
}
/* An index expression free of forbidden locals and of memory. */
static bool ssa_axpy_pure_ex(Ssa *s, DynExprId id, uint64_t skip0, uint64_t skip1, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count || depth > 8) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->type != DYN_TYPE_USIZE) return false;
  if (e->kind == DYN_EXPR_INT) return true;
  if (e->kind == DYN_EXPR_NAME)
    return e->integer != skip0 && e->integer != skip1 && ssa_byte_count_private(s, e->integer);
  if (e->kind == DYN_EXPR_LEN)
    return e->left < ir->expression_count && ir->expressions[e->left].kind == DYN_EXPR_NAME &&
           dyn_type_is_slice(ir->expressions[e->left].type) && ssa_byte_count_private(s, ir->expressions[e->left].integer);
  return e->kind == DYN_EXPR_BINARY && (e->op == DYN_OP_ADD || e->op == DYN_OP_SUB || e->op == DYN_OP_MUL) &&
         ssa_axpy_pure_ex(s, e->left, skip0, skip1, depth + 1) &&
         ssa_axpy_pure_ex(s, e->right, skip0, skip1, depth + 1);
}
static bool ssa_axpy_pure(Ssa *s, DynExprId id, uint64_t index, unsigned depth) {
  return ssa_axpy_pure_ex(s, id, index, UINT64_MAX, depth);
}
/* A pure, non-trapping float expression free of forbidden locals and memory. */
static bool ssa_axpy_float_pure(Ssa *s, DynExprId id, uint64_t skip0, uint64_t skip1, uint64_t skip2, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count || depth > 6) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_FLOAT || e->kind == DYN_EXPR_INT) return true;
  if (e->kind == DYN_EXPR_NAME)
    return e->integer != skip0 && e->integer != skip1 && e->integer != skip2 &&
           ssa_byte_count_private(s, e->integer);
  if (e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_CONVERT) {
    if (!float_type(e->type) || e->left >= ir->expression_count) return false;
    DynType src = ir->expressions[e->left].type;
    if (!integer_type(src) && !float_type(src)) return false;
    return ssa_axpy_float_pure(s, e->left, skip0, skip1, skip2, depth + 1);
  }
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NEG && float_type(e->type))
    return ssa_axpy_float_pure(s, e->left, skip0, skip1, skip2, depth + 1);
  if (e->kind == DYN_EXPR_BINARY && float_type(e->type) &&
      (e->op == DYN_OP_ADD || e->op == DYN_OP_SUB || e->op == DYN_OP_MUL))
    return ssa_axpy_float_pure(s, e->left, skip0, skip1, skip2, depth + 1) &&
           ssa_axpy_float_pure(s, e->right, skip0, skip1, skip2, depth + 1);
  return false;
}
/* Parse `base + k * stride`, `k * stride`, `base + k`, `k`, or invariant `base` (stride = 0). */
static bool ssa_axpy_linear(Ssa *s, DynExprId id, uint64_t k_id, uint64_t j_id,
                            DynExprId *out_base, DynExprId *out_stride, bool *unit_stride) {
  const DynIrProgram *ir = s->ir;
  *out_base = DYN_NO_EXPR; *out_stride = DYN_NO_EXPR; *unit_stride = false;
  if (id == DYN_NO_EXPR) return true;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->type != DYN_TYPE_USIZE) return false;
  if (e->kind == DYN_EXPR_NAME && e->integer == k_id) { *unit_stride = true; return true; }
  if (ssa_axpy_pure_ex(s, id, j_id, k_id, 0)) { *out_base = id; return true; }
  if (e->kind == DYN_EXPR_BINARY && e->op == DYN_OP_MUL &&
      e->left < ir->expression_count && e->right < ir->expression_count) {
    const DynIrExpr *l = &ir->expressions[e->left], *r = &ir->expressions[e->right];
    if (l->kind == DYN_EXPR_NAME && l->integer == k_id && ssa_axpy_pure_ex(s, e->right, j_id, k_id, 0)) {
      *out_stride = e->right; return true;
    }
    if (r->kind == DYN_EXPR_NAME && r->integer == k_id && ssa_axpy_pure_ex(s, e->left, j_id, k_id, 0)) {
      *out_stride = e->left; return true;
    }
    return false;
  }
  if (e->kind == DYN_EXPR_BINARY && e->op == DYN_OP_ADD &&
      e->left < ir->expression_count && e->right < ir->expression_count) {
    DynExprId b1, s1; bool u1;
    if (ssa_axpy_pure_ex(s, e->left, j_id, k_id, 0) &&
        ssa_axpy_linear(s, e->right, k_id, j_id, &b1, &s1, &u1) && b1 == DYN_NO_EXPR) {
      *out_base = e->left; *out_stride = s1; *unit_stride = u1; return true;
    }
    if (ssa_axpy_pure_ex(s, e->right, j_id, k_id, 0) &&
        ssa_axpy_linear(s, e->left, k_id, j_id, &b1, &s1, &u1) && b1 == DYN_NO_EXPR) {
      *out_base = e->right; *out_stride = s1; *unit_stride = u1; return true;
    }
  }
  return false;
}
/* base[offset + index] or base[index]; offset is DYN_NO_EXPR for none. */
static bool ssa_axpy_element_ex(Ssa *s, DynExprId id, uint64_t index, uint64_t extra_skip,
                                SsaAxpyBase *out_base, DynExprId *offset, DynType *element) {
  const DynIrProgram *ir = s->ir;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_INDEX || e->left >= ir->expression_count || e->right >= ir->expression_count) return false;
  const DynIrExpr *base = &ir->expressions[e->left], *at = &ir->expressions[e->right];
  if (!ssa_axpy_base_match(s, base, out_base, element)) return false;
  *offset = DYN_NO_EXPR;
  if (at->kind == DYN_EXPR_NAME) return at->integer == index;
  if (at->kind != DYN_EXPR_BINARY || at->op != DYN_OP_ADD || at->left >= ir->expression_count || at->right >= ir->expression_count) return false;
  const DynIrExpr *left = &ir->expressions[at->left], *right = &ir->expressions[at->right];
  if (right->kind == DYN_EXPR_NAME && right->integer == index) *offset = at->left;
  else if (left->kind == DYN_EXPR_NAME && left->integer == index) *offset = at->right;
  else return false;
  return ssa_axpy_pure_ex(s, *offset, index, extra_skip, 0);
}
static bool ssa_axpy_element(Ssa *s, DynExprId id, uint64_t index, uint32_t *slice, DynExprId *offset, DynType *element) {
  SsaAxpyBase b;
  if (!ssa_axpy_element_ex(s, id, index, UINT64_MAX, &b, offset, element) || b.kind != 0) return false;
  *slice = b.id;
  return true;
}
/* Branch to the scalar path when a <= b fails, unsigned. */
static void ssa_axpy_guard(Ssa *s, int32_t a, int32_t b, uint32_t scalar_path) {
  uint32_t next = ssa_block(s);
  ssa_branch(s, ssa_compare(s, a, b, CC_A), scalar_path, next);
  ssa_seal(s, next);
  s->current = next;
}
/* Branch to scalar_path if [a0, a0 + alen) and [b0, b0 + blen) overlap (unsigned byte ranges). */
static void ssa_axpy_guard_disjoint(Ssa *s, int32_t a0, int32_t alen, int32_t b0, int32_t blen,
                                    uint32_t scalar_path) {
  int32_t a1 = ssa_emit(s, SO_ADD, SC_INT, a0, alen, -1, 0, 0);
  int32_t b1 = ssa_emit(s, SO_ADD, SC_INT, b0, blen, -1, 0, 0);
  uint32_t check2 = ssa_block(s), ok = ssa_block(s);
  /* Disjoint if a1 <= b0 or b1 <= a0 (with no wrap: guard a1 >= a0 and b1 >= b0). */
  ssa_branch(s, ssa_compare(s, a1, a0, CC_B), scalar_path, check2);
  ssa_seal(s, check2); s->current = check2;
  uint32_t check3 = ssa_block(s);
  ssa_branch(s, ssa_compare(s, b1, b0, CC_B), scalar_path, check3);
  ssa_seal(s, check3); s->current = check3;
  uint32_t check4 = ssa_block(s);
  ssa_branch(s, ssa_compare(s, a1, b0, CC_BE), ok, check4);
  ssa_seal(s, check4); s->current = check4;
  ssa_branch(s, ssa_compare(s, b1, a0, CC_BE), ok, scalar_path);
  ssa_seal(s, ok); s->current = ok;
}
/* Bit-exact loop interchange `for j in 0..M { sum := init; for k in 0..K { sum +/-= factor(k) * b[off_b(k) + j] }; c[off_c + j] = sum [+/- post] }`
   into `c[off_c..+M] = init; for k in 0..K { axpy(c[off_c..+M], b[off_b(k)..+M], factor(k)) }; [c[off_c..+M] +/-= post]`.
   Every destination element executes the exact same sequence of FP operations in k = 0..K-1 order. */
static bool ssa_interchange_axpy(Ssa *s, const DynIrStmt *st, unsigned depth) {
  if (s->ctx->no_float) return false;
  const DynIrProgram *ir = s->ir;
  if (s->scalar_loop == st || !s->ctx->vectorize || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      !st->for_range || st->for_inclusive || st->for_pointer || st->body_count != 3 ||
      st->body_start + 2 >= ir->child_count || st->target >= ir->expression_count ||
      st->expression >= ir->expression_count || !ssa_byte_count_private(s, st->local_id)) return false;
  const DynIrExpr *j_start = &ir->expressions[st->target];
  if (j_start->kind != DYN_EXPR_INT || j_start->integer || j_start->type != DYN_TYPE_USIZE ||
      !ssa_axpy_pure(s, st->expression, st->local_id, 0)) return false;
  uint64_t j_id = st->local_id;

  const DynIrStmt *decl = &ir->statements[ir->children[st->body_start]];
  const DynIrStmt *k_loop = &ir->statements[ir->children[st->body_start + 1]];
  const DynIrStmt *store = &ir->statements[ir->children[st->body_start + 2]];
  if (decl->kind != DYN_STMT_LOCAL || decl->expression >= ir->expression_count ||
      !ssa_byte_count_private(s, decl->local_id)) return false;
  uint64_t sum_id = decl->local_id;
  DynType sum_type = ir->locals[sum_id].type;
  if (sum_type != DYN_TYPE_F64 && sum_type != DYN_TYPE_F32) return false;
  if (!ssa_axpy_float_pure(s, decl->expression, j_id, sum_id, UINT64_MAX, 0)) return false;

  if (k_loop->kind != DYN_STMT_FOR || !k_loop->for_range || k_loop->for_inclusive || k_loop->for_pointer ||
      k_loop->body_count != 1 || k_loop->body_start >= ir->child_count ||
      k_loop->target >= ir->expression_count || k_loop->expression >= ir->expression_count ||
      !ssa_byte_count_private(s, k_loop->local_id)) return false;
  uint64_t k_id = k_loop->local_id;
  if (k_id == j_id || k_id == sum_id) return false;
  const DynIrExpr *k_start = &ir->expressions[k_loop->target];
  if (k_start->kind != DYN_EXPR_INT || k_start->integer || k_start->type != DYN_TYPE_USIZE ||
      !ssa_axpy_pure_ex(s, k_loop->expression, j_id, k_id, 0)) return false;

  const DynIrStmt *acc = &ir->statements[ir->children[k_loop->body_start]];
  if (acc->kind != DYN_STMT_ASSIGN || acc->expression >= ir->expression_count) return false;
  DynOperator acc_op = acc->assignment_op;
  DynExprId prod_expr = acc->expression;
  if (acc->target == DYN_NO_EXPR && acc->local_id == sum_id && acc_op == DYN_OP_NONE) {
    /* Lowered `sum = sum +/- prod` form in IR. */
    const DynIrExpr *ae = &ir->expressions[acc->expression];
    if (ae->kind != DYN_EXPR_BINARY || (ae->op != DYN_OP_ADD && ae->op != DYN_OP_SUB) ||
        ae->left >= ir->expression_count || ae->right >= ir->expression_count) return false;
    const DynIrExpr *al = &ir->expressions[ae->left], *ar = &ir->expressions[ae->right];
    if (al->kind == DYN_EXPR_NAME && al->integer == sum_id) {
      acc_op = ae->op; prod_expr = ae->right;
    } else if (ae->op == DYN_OP_ADD && ar->kind == DYN_EXPR_NAME && ar->integer == sum_id) {
      acc_op = DYN_OP_ADD; prod_expr = ae->left;
    } else return false;
  } else {
    if (acc->target >= ir->expression_count || (acc_op != DYN_OP_ADD && acc_op != DYN_OP_SUB)) return false;
    const DynIrExpr *acc_dst = &ir->expressions[acc->target];
    if (acc_dst->kind != DYN_EXPR_NAME || acc_dst->integer != sum_id) return false;
  }
  const DynIrExpr *prod = &ir->expressions[prod_expr];
  if (prod->kind != DYN_EXPR_BINARY || prod->op != DYN_OP_MUL ||
      prod->left >= ir->expression_count || prod->right >= ir->expression_count) return false;

  /* Match one operand of `*` as b[off_b(k) + j], the other as factor(k). */
  SsaAxpyBase b_base; DynExprId off_b = DYN_NO_EXPR; DynType b_type;
  DynExprId factor_expr = DYN_NO_EXPR;
  if (ssa_axpy_element_ex(s, prod->right, j_id, UINT64_MAX, &b_base, &off_b, &b_type) && b_type == sum_type) {
    factor_expr = prod->left;
  } else if (ssa_axpy_element_ex(s, prod->left, j_id, UINT64_MAX, &b_base, &off_b, &b_type) && b_type == sum_type) {
    factor_expr = prod->right;
  } else return false;
  DynExprId b0_expr, b_stride_expr; bool b_unit_stride;
  if (!ssa_axpy_linear(s, off_b, k_id, j_id, &b0_expr, &b_stride_expr, &b_unit_stride)) return false;

  /* Match factor(k): either pure a[a0 + k * a_stride] or pure j/k-invariant float. */
  bool factor_is_array = false;
  SsaAxpyBase a_base = {0}; DynExprId a0_expr = DYN_NO_EXPR, a_stride_expr = DYN_NO_EXPR; bool a_unit_stride = false;
  const DynIrExpr *fe = &ir->expressions[factor_expr];
  if (fe->type != sum_type) return false;
  if (fe->kind == DYN_EXPR_INDEX && fe->left < ir->expression_count && fe->right < ir->expression_count) {
    DynType a_type;
    if (!ssa_axpy_base_match(s, &ir->expressions[fe->left], &a_base, &a_type) || a_type != sum_type) return false;
    if (!ssa_axpy_linear(s, fe->right, k_id, j_id, &a0_expr, &a_stride_expr, &a_unit_stride)) return false;
    factor_is_array = true;
  } else if (!ssa_axpy_float_pure(s, factor_expr, j_id, k_id, sum_id, 0)) {
    return false;
  }

  /* Match final store: c[off_c + j] = sum [+/- post]. */
  if (store->kind != DYN_STMT_ASSIGN || store->assignment_op != DYN_OP_NONE ||
      store->target >= ir->expression_count || store->expression >= ir->expression_count) return false;
  SsaAxpyBase c_base; DynExprId off_c = DYN_NO_EXPR; DynType c_type;
  if (!ssa_axpy_element_ex(s, store->target, j_id, k_id, &c_base, &off_c, &c_type) || c_type != sum_type) return false;
  if (ssa_axpy_same_base(c_base, b_base)) return false;
  if (factor_is_array && ssa_axpy_same_base(c_base, a_base)) return false;

  const DynIrExpr *rhs = &ir->expressions[store->expression];
  DynExprId post_expr = DYN_NO_EXPR;
  DynOperator post_op = DYN_OP_NONE;
  if (rhs->kind == DYN_EXPR_NAME && rhs->integer == sum_id) {
    /* plain c[...] = sum */
  } else if (rhs->kind == DYN_EXPR_BINARY && (rhs->op == DYN_OP_ADD || rhs->op == DYN_OP_SUB) &&
             rhs->left < ir->expression_count && rhs->right < ir->expression_count) {
    const DynIrExpr *rl = &ir->expressions[rhs->left], *rr = &ir->expressions[rhs->right];
    if (rl->kind == DYN_EXPR_NAME && rl->integer == sum_id &&
        ssa_axpy_float_pure(s, rhs->right, j_id, k_id, sum_id, 0)) {
      post_expr = rhs->right; post_op = rhs->op;
    } else if (rhs->op == DYN_OP_ADD && rr->kind == DYN_EXPR_NAME && rr->integer == sum_id &&
               ssa_axpy_float_pure(s, rhs->left, j_id, k_id, sum_id, 0)) {
      post_expr = rhs->left; post_op = DYN_OP_ADD;
    } else return false;
  } else return false;

  /* Emit pre-guarded interchanged fast path with untouched original loop as fallback. */
  unsigned bytes = sum_type == DYN_TYPE_F64 ? 8 : 4;
  uint8_t fcls = sum_type == DYN_TYPE_F64 ? SC_F64 : SC_F32;
  int64_t fmem = SSA_MEM(bytes * 8, 0, 1);
  int64_t word = SSA_MEM(64, 0, 0);
  uint32_t scalar_path = ssa_block(s), join = ssa_block(s);
  if (s->failed) return true;

  int32_t M = ssa_expr(s, st->expression, NULL, 0);
  int32_t zero = ssa_const(s, 0, SC_INT), one = ssa_const(s, 1, SC_INT);
  int32_t elem_bytes = ssa_const(s, bytes, SC_INT);
  /* If M == 0, nothing runs at all. */
  uint32_t nonempty = ssa_block(s);
  ssa_branch(s, ssa_compare(s, M, zero, CC_E), join, nonempty);
  ssa_seal(s, nonempty); s->current = nonempty;

  int32_t K = ssa_expr(s, k_loop->expression, NULL, 0);
  int32_t c_ptr, c_len; ssa_axpy_base_eval(s, c_base, &c_ptr, &c_len);
  int32_t c_off = off_c == DYN_NO_EXPR ? zero : ssa_expr(s, off_c, NULL, 0);
  ssa_axpy_guard(s, M, c_len, scalar_path);
  ssa_axpy_guard(s, c_off, ssa_emit(s, SO_SUB, SC_INT, c_len, M, -1, 0, 0), scalar_path);
  int32_t c_row = ssa_emit(s, SO_ADD, SC_INT, c_ptr, ssa_emit(s, SO_MUL, SC_INT, c_off, elem_bytes, -1, 0, 0), -1, 0, 0);
  int32_t c_bytes = ssa_emit(s, SO_MUL, SC_INT, M, elem_bytes, -1, 0, 0);

  int32_t b_ptr = -1, b_len = -1, b0 = zero, b_stride = zero;
  int32_t a_ptr = -1, a_len = -1, a0 = zero, a_stride = zero;
  ssa_axpy_base_eval(s, b_base, &b_ptr, &b_len);
  if (b0_expr != DYN_NO_EXPR) b0 = ssa_expr(s, b0_expr, NULL, 0);
  if (b_unit_stride) b_stride = one;
  else if (b_stride_expr != DYN_NO_EXPR) b_stride = ssa_expr(s, b_stride_expr, NULL, 0);
  if (factor_is_array) {
    ssa_axpy_base_eval(s, a_base, &a_ptr, &a_len);
    if (a0_expr != DYN_NO_EXPR) a0 = ssa_expr(s, a0_expr, NULL, 0);
    if (a_unit_stride) a_stride = one;
    else if (a_stride_expr != DYN_NO_EXPR) a_stride = ssa_expr(s, a_stride_expr, NULL, 0);
  }

  /* Guard b and a ranges when K > 0 (and check slice disjointness against c_row). */
  uint32_t guard_k = ssa_block(s), do_init = ssa_block(s);
  ssa_branch(s, ssa_compare(s, K, zero, CC_E), do_init, guard_k);
  ssa_seal(s, guard_k); s->current = guard_k;
  int32_t km1 = ssa_emit(s, SO_SUB, SC_INT, K, one, -1, 0, 0);
  ssa_axpy_guard(s, M, b_len, scalar_path);
  int32_t b_rem = ssa_emit(s, SO_SUB, SC_INT, b_len, M, -1, 0, 0);
  ssa_axpy_guard(s, b0, b_rem, scalar_path);
  int32_t b_span = ssa_emit(s, SO_MUL, SC_INT, km1, b_stride, -1, 0, 0);
  int32_t b_hi = ssa_emit(s, SO_MULH, SC_INT, km1, b_stride, -1, 0, 0);
  ssa_axpy_guard(s, b_hi, zero, scalar_path);
  ssa_axpy_guard(s, b_span, ssa_emit(s, SO_SUB, SC_INT, b_rem, b0, -1, 0, 0), scalar_path);
  if (c_base.kind == 0 || b_base.kind == 0) {
    int32_t b_start = ssa_emit(s, SO_ADD, SC_INT, b_ptr, ssa_emit(s, SO_MUL, SC_INT, b0, elem_bytes, -1, 0, 0), -1, 0, 0);
    int32_t b_bytes = ssa_emit(s, SO_MUL, SC_INT, ssa_emit(s, SO_ADD, SC_INT, b_span, M, -1, 0, 0), elem_bytes, -1, 0, 0);
    ssa_axpy_guard_disjoint(s, c_row, c_bytes, b_start, b_bytes, scalar_path);
  }
  if (factor_is_array) {
    ssa_axpy_guard(s, one, a_len, scalar_path);
    int32_t a_rem = ssa_emit(s, SO_SUB, SC_INT, a_len, one, -1, 0, 0);
    ssa_axpy_guard(s, a0, a_rem, scalar_path);
    int32_t a_span = ssa_emit(s, SO_MUL, SC_INT, km1, a_stride, -1, 0, 0);
    int32_t a_hi = ssa_emit(s, SO_MULH, SC_INT, km1, a_stride, -1, 0, 0);
    ssa_axpy_guard(s, a_hi, zero, scalar_path);
    ssa_axpy_guard(s, a_span, ssa_emit(s, SO_SUB, SC_INT, a_rem, a0, -1, 0, 0), scalar_path);
    if (c_base.kind == 0 || a_base.kind == 0) {
      int32_t a_start = ssa_emit(s, SO_ADD, SC_INT, a_ptr, ssa_emit(s, SO_MUL, SC_INT, a0, elem_bytes, -1, 0, 0), -1, 0, 0);
      int32_t a_bytes = ssa_emit(s, SO_MUL, SC_INT, ssa_emit(s, SO_ADD, SC_INT, a_span, one, -1, 0, 0), elem_bytes, -1, 0, 0);
      ssa_axpy_guard_disjoint(s, c_row, c_bytes, a_start, a_bytes, scalar_path);
    }
  }
  ssa_jump(s, do_init);

  /* Phase 1: Initialize c_row[0..M] = init_val. */
  ssa_seal(s, do_init); s->current = do_init;
  int32_t init_val = ssa_expr(s, decl->expression, NULL, 0);
  int32_t inv_factor = factor_is_array ? -1 : ssa_expr(s, factor_expr, NULL, 0);
  int32_t post_val = post_expr != DYN_NO_EXPR ? ssa_expr(s, post_expr, NULL, 0) : -1;
  {
    uint32_t jj_var = s->variable_count + s->hidden_variables++;
    ++s->loop_depth;
    uint32_t ih = ssa_block(s), ib = ssa_block(s), id = ssa_block(s);
    --s->loop_depth;
    s->blocks[id].loop_depth = s->loop_depth;
    ssa_write(s, jj_var, zero);
    ssa_jump(s, ih);
    s->current = ih;
    int32_t jj = ssa_read(s, jj_var, ih, SC_INT);
    ssa_branch(s, ssa_compare(s, jj, M, CC_AE), id, ib);
    ssa_seal(s, ib); s->current = ib;
    ssa_store(s, c_row, jj, bytes, 0, fmem, init_val);
    ssa_write(s, jj_var, ssa_emit(s, SO_ADD, SC_INT, jj, one, -1, 0, 0));
    ssa_jump(s, ih);
    ssa_seal(s, ih); ssa_seal(s, id);
    s->current = id;
  }

  /* Phase 2: Interchanged k loop: for k in 0..K { axpy(c_row, b_row(k), M, factor(k)) }. */
  {
    int32_t frame = ssa_frame(s, ssa_reserve(s, 32, 8));
    ssa_store(s, frame, -1, 1, 0, word, c_row);
    ssa_store(s, frame, -1, 1, 16, word, M);
    int32_t b_base_ptr = ssa_emit(s, SO_ADD, SC_INT, b_ptr, ssa_emit(s, SO_MUL, SC_INT, b0, elem_bytes, -1, 0, 0), -1, 0, 0);
    int32_t b_step_bytes = ssa_emit(s, SO_MUL, SC_INT, b_stride, elem_bytes, -1, 0, 0);
    int32_t a_base_ptr = factor_is_array
        ? ssa_emit(s, SO_ADD, SC_INT, a_ptr, ssa_emit(s, SO_MUL, SC_INT, a0, elem_bytes, -1, 0, 0), -1, 0, 0) : -1;
    int32_t a_step_bytes = factor_is_array ? ssa_emit(s, SO_MUL, SC_INT, a_stride, elem_bytes, -1, 0, 0) : -1;
    uint32_t kk_var = s->variable_count + s->hidden_variables++;
    uint32_t bp_var = s->variable_count + s->hidden_variables++;
    uint32_t ap_var = factor_is_array ? (s->variable_count + s->hidden_variables++) : 0;
    ++s->loop_depth;
    uint32_t kh = ssa_block(s), kb = ssa_block(s), kd = ssa_block(s);
    --s->loop_depth;
    s->blocks[kd].loop_depth = s->loop_depth;
    ssa_write(s, kk_var, zero);
    ssa_write(s, bp_var, b_base_ptr);
    if (factor_is_array) ssa_write(s, ap_var, a_base_ptr);
    ssa_jump(s, kh);
    s->current = kh;
    int32_t kk = ssa_read(s, kk_var, kh, SC_INT);
    int32_t bp = ssa_read(s, bp_var, kh, SC_INT);
    int32_t ap = factor_is_array ? ssa_read(s, ap_var, kh, SC_INT) : -1;
    ssa_branch(s, ssa_compare(s, kk, K, CC_AE), kd, kb);
    ssa_seal(s, kb); s->current = kb;
    int32_t fv = factor_is_array ? ssa_load(s, ap, -1, 1, 0, fmem) : inv_factor;
    ssa_store(s, frame, -1, 1, 8, word, bp);
    ssa_store(s, frame, -1, 1, 24, fmem, fv);
    ssa_emit(s, SO_AXPY, SC_NONE, frame, -1, -1, bytes, acc_op);
    ssa_write(s, kk_var, ssa_emit(s, SO_ADD, SC_INT, kk, one, -1, 0, 0));
    ssa_write(s, bp_var, ssa_emit(s, SO_ADD, SC_INT, bp, b_step_bytes, -1, 0, 0));
    if (factor_is_array) ssa_write(s, ap_var, ssa_emit(s, SO_ADD, SC_INT, ap, a_step_bytes, -1, 0, 0));
    ssa_jump(s, kh);
    ssa_seal(s, kh); ssa_seal(s, kd);
    s->current = kd;
  }

  /* Phase 3: Optional post-op `c_row[j] = c_row[j] +/- post_val`. */
  if (post_expr != DYN_NO_EXPR) {
    uint32_t jj_var = s->variable_count + s->hidden_variables++;
    ++s->loop_depth;
    uint32_t ph = ssa_block(s), pb = ssa_block(s), pd = ssa_block(s);
    --s->loop_depth;
    s->blocks[pd].loop_depth = s->loop_depth;
    ssa_write(s, jj_var, zero);
    ssa_jump(s, ph);
    s->current = ph;
    int32_t jj = ssa_read(s, jj_var, ph, SC_INT);
    ssa_branch(s, ssa_compare(s, jj, M, CC_AE), pd, pb);
    ssa_seal(s, pb); s->current = pb;
    int32_t cur = ssa_load(s, c_row, jj, bytes, 0, fmem);
    int32_t upd = ssa_emit(s, post_op == DYN_OP_SUB ? SO_FSUB : SO_FADD, fcls, cur, post_val, -1, 0, 0);
    ssa_store(s, c_row, jj, bytes, 0, fmem, upd);
    ssa_write(s, jj_var, ssa_emit(s, SO_ADD, SC_INT, jj, one, -1, 0, 0));
    ssa_jump(s, ph);
    ssa_seal(s, ph); ssa_seal(s, pd);
    s->current = pd;
  }
  ssa_jump(s, join);

  /* Fallback: untouched original scalar loop nest. */
  ssa_seal(s, scalar_path);
  s->current = scalar_path;
  const DynIrStmt *outer = s->scalar_loop;
  s->scalar_loop = st;
  ssa_statement_value(s, st, depth);
  s->scalar_loop = outer;
  if (s->failed) return true;
  if (s->current != UINT32_MAX) ssa_jump(s, join);
  ssa_seal(s, join);
  s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
  ++s->vectorized;
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: interchanged j,k loop nest into vectorized axpy\n", s->f->name);
  return true;
}
/* `for j in 0..n { c[p + j] += v * b[q + j] }`. Elements stay independent, so
   float results match the scalar loop bit for bit. An out-of-range index must
   still panic after the earlier writes, so the vector path runs only when the
   whole range is in bounds; every other case takes the ordinary loop. */
static bool ssa_axpy(Ssa *s, const DynIrStmt *st, unsigned depth) {
  if (s->ctx->no_float) return false; /* SIMD lowering */
  const DynIrProgram *ir = s->ir;
  if (s->scalar_loop == st || !s->ctx->vectorize || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      !st->for_range || st->for_inclusive || st->for_pointer || st->body_count != 1 ||
      st->body_start >= ir->child_count || st->target >= ir->expression_count ||
      st->expression >= ir->expression_count || !ssa_byte_count_private(s, st->local_id)) return false;
  const DynIrExpr *start = &ir->expressions[st->target];
  if (start->kind != DYN_EXPR_INT || start->integer || !ssa_axpy_pure(s, st->expression, st->local_id, 0)) return false;
  const DynIrStmt *assign = &ir->statements[ir->children[st->body_start]];
  if (assign->kind != DYN_STMT_ASSIGN || assign->target == DYN_NO_EXPR || assign->expression >= ir->expression_count ||
      (assign->assignment_op != DYN_OP_ADD && assign->assignment_op != DYN_OP_SUB)) return false;
  const DynIrExpr *product = &ir->expressions[assign->expression];
  if (product->kind != DYN_EXPR_BINARY || product->op != DYN_OP_MUL || product->left >= ir->expression_count ||
      product->right >= ir->expression_count) return false;
  DynExprId factor = product->left, source = product->right;
  if (ir->expressions[factor].kind != DYN_EXPR_NAME && ir->expressions[factor].kind != DYN_EXPR_FLOAT) {
    factor = product->right; source = product->left;
  }
  const DynIrExpr *scale = &ir->expressions[factor];
  bool scale_const = scale->kind == DYN_EXPR_FLOAT;
  if (!scale_const &&
      (scale->kind != DYN_EXPR_NAME || scale->integer == st->local_id || !ssa_byte_count_private(s, scale->integer)))
    return false;
  SsaAxpyBase destination, from;
  DynExprId destination_offset, source_offset;
  DynType type, other;
  if (!ssa_axpy_element_ex(s, assign->target, st->local_id, UINT64_MAX, &destination, &destination_offset, &type) ||
      !ssa_axpy_element_ex(s, source, st->local_id, UINT64_MAX, &from, &source_offset, &other) ||
      type != other || (type != DYN_TYPE_F64 && type != DYN_TYPE_F32) || scale->type != type) return false;
  unsigned bytes = type == DYN_TYPE_F64 ? 8 : 4;
  uint32_t scalar_path = ssa_block(s), join = ssa_block(s);
  int32_t count = ssa_expr(s, st->expression, NULL, 0), zero = ssa_const(s, 0, SC_INT);
  int32_t p = destination_offset == DYN_NO_EXPR ? zero : ssa_expr(s, destination_offset, NULL, 0);
  int32_t q = source_offset == DYN_NO_EXPR ? zero : ssa_expr(s, source_offset, NULL, 0);
  int32_t destination_ptr, destination_length, source_ptr, source_length;
  ssa_axpy_base_eval(s, destination, &destination_ptr, &destination_length);
  ssa_axpy_base_eval(s, from, &source_ptr, &source_length);
  ssa_axpy_guard(s, count, destination_length, scalar_path);
  ssa_axpy_guard(s, count, source_length, scalar_path);
  ssa_axpy_guard(s, p, ssa_emit(s, SO_SUB, SC_INT, destination_length, count, -1, 0, 0), scalar_path);
  ssa_axpy_guard(s, q, ssa_emit(s, SO_SUB, SC_INT, source_length, count, -1, 0, 0), scalar_path);
  int64_t word = SSA_MEM(64, 0, 0);
  int32_t frame = ssa_frame(s, ssa_reserve(s, 32, 8));
  int32_t size = ssa_const(s, bytes, SC_INT);
  ssa_store(s, frame, -1, 1, 0, word, ssa_emit(s, SO_ADD, SC_INT, destination_ptr,
                                               ssa_emit(s, SO_MUL, SC_INT, p, size, -1, 0, 0), -1, 0, 0));
  ssa_store(s, frame, -1, 1, 8, word, ssa_emit(s, SO_ADD, SC_INT, source_ptr,
                                               ssa_emit(s, SO_MUL, SC_INT, q, size, -1, 0, 0), -1, 0, 0));
  ssa_store(s, frame, -1, 1, 16, word, count);
  int32_t scale_val = scale_const
    ? ssa_expr(s, factor, NULL, 0)
    : ssa_read(s, 2 * (uint32_t)(scale->integer - s->f->local_start), s->current, ssa_class(type));
  ssa_store(s, frame, -1, 1, 24, SSA_MEM(bytes * 8, 0, 1), scale_val);
  ssa_emit(s, SO_AXPY, SC_NONE, frame, -1, -1, bytes, assign->assignment_op);
  ssa_jump(s, join);
  ssa_seal(s, scalar_path);
  s->current = scalar_path;
  const DynIrStmt *outer = s->scalar_loop;
  s->scalar_loop = st;
  ssa_statement_value(s, st, depth);
  s->scalar_loop = outer;
  if (s->failed) return true;
  if (s->current != UINT32_MAX) ssa_jump(s, join);
  ssa_seal(s, join);
  s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
  ++s->vectorized;
  if (s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: vectorized float element loop\n", s->f->name);
  return true;
}
/* `for x in xs { t += x }` and `t += x * x` over a slice of 32- or 64-bit
   integers. Squares stay 32-bit: SSE2 has no 64-bit lane multiply. */
static bool ssa_sum(Ssa *s, const DynIrStmt *st, unsigned depth) {
  if (s->ctx->no_float) return false; /* SIMD lowering */
  const DynIrProgram *ir = s->ir;
  if (s->scalar_loop == st || !s->ctx->vectorize || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      st->for_pointer || st->for_inclusive || st->for_index || st->body_count != 1 ||
      st->body_start >= ir->child_count || st->target >= ir->expression_count ||
      !ssa_byte_count_private(s, st->local_id)) return false;
  /* `for x in xs` reads every element; `for i in 0..n` reads xs[i] and takes
     the ordinary loop when n passes the end, which must panic. */
  bool indexed = st->for_range;
  uint32_t slice = UINT32_MAX;
  DynType element = DYN_TYPE_VOID;
  if (indexed) {
    const DynIrExpr *start = &ir->expressions[st->target];
    if (start->kind != DYN_EXPR_INT || start->integer || !ssa_axpy_pure(s, st->expression, st->local_id, 0)) return false;
  } else {
    if (!dyn_type_is_slice(ir->expressions[st->target].type)) return false;
    element = ir->slices[ir->expressions[st->target].type - DYN_TYPE_SLICE_BASE].element;
  }
  const DynIrStmt *add = &ir->statements[ir->children[st->body_start]];
  if (add->kind != DYN_STMT_ASSIGN || add->expression >= ir->expression_count) return false;
  uint64_t accumulator = add->local_id;
  if (add->target != DYN_NO_EXPR) {
    if (add->target >= ir->expression_count || ir->expressions[add->target].kind != DYN_EXPR_NAME) return false;
    accumulator = ir->expressions[add->target].integer;
  }
  if (accumulator == st->local_id || !ssa_byte_count_private(s, accumulator)) return false;
  DynExprId term_id = add->expression;
  const DynIrExpr *term = &ir->expressions[term_id];
  if (add->assignment_op == DYN_OP_NONE) {
    if (term->kind != DYN_EXPR_BINARY || term->op != DYN_OP_ADD || term->left >= ir->expression_count || term->right >= ir->expression_count ||
        ir->expressions[term->left].kind != DYN_EXPR_NAME || ir->expressions[term->left].integer != accumulator) return false;
    term_id = term->right;
    term = &ir->expressions[term_id];
  } else if (add->assignment_op != DYN_OP_ADD) return false;
  bool square = term->kind == DYN_EXPR_BINARY;
  DynExprId first = term_id, second = term_id;
  if (square) {
    if (term->op != DYN_OP_MUL || term->left >= ir->expression_count || term->right >= ir->expression_count) return false;
    first = term->left;
    second = term->right;
  }
  if (indexed) {
    uint32_t other;
    DynExprId offset, other_offset;
    DynType other_element;
    if (!ssa_axpy_element(s, first, st->local_id, &slice, &offset, &element) ||
        !ssa_axpy_element(s, second, st->local_id, &other, &other_offset, &other_element) ||
        slice != other || offset != DYN_NO_EXPR || other_offset != DYN_NO_EXPR) return false;
  } else {
    const DynIrExpr *left = &ir->expressions[first], *right = &ir->expressions[second];
    if (left->kind != DYN_EXPR_NAME || right->kind != DYN_EXPR_NAME || left->integer != st->local_id ||
        right->integer != st->local_id) return false;
  }
  if ((element != DYN_TYPE_I32 && element != DYN_TYPE_U32 && element != DYN_TYPE_I64 && element != DYN_TYPE_U64) ||
      ir->locals[accumulator].type != element) return false;
  unsigned bytes = element == DYN_TYPE_I32 || element == DYN_TYPE_U32 ? 4 : 8;
  if (square && bytes == 8) return false;
  bool sign = element == DYN_TYPE_I32 || element == DYN_TYPE_I64;
  uint32_t local = (uint32_t)(accumulator - s->f->local_start);
  int64_t flags = (square ? 1 : 0) | (sign ? 2 : 0);
  if (!indexed) {
    int32_t length = -1, data = ssa_expr(s, st->target, &length, 0);
    if (s->failed || length < 0) return false;
    int32_t initial = ssa_read(s, 2 * local, s->current, SC_INT);
    ssa_set_local(s, local, ssa_emit(s, SO_SUM, SC_INT, data, length, initial, bytes, flags), -1);
  } else {
    uint32_t scalar_path = ssa_block(s), join = ssa_block(s);
    int32_t count = ssa_expr(s, st->expression, NULL, 0);
    ssa_axpy_guard(s, count, ssa_read(s, 2 * slice + 1, s->current, SC_INT), scalar_path);
    int32_t initial = ssa_read(s, 2 * local, s->current, SC_INT);
    ssa_set_local(s, local, ssa_emit(s, SO_SUM, SC_INT, ssa_read(s, 2 * slice, s->current, SC_INT), count, initial, bytes, flags), -1);
    ssa_jump(s, join);
    ssa_seal(s, scalar_path);
    s->current = scalar_path;
    const DynIrStmt *outer = s->scalar_loop;
    s->scalar_loop = st;
    ssa_statement_value(s, st, depth);
    s->scalar_loop = outer;
    if (s->failed) return true;
    if (s->current != UINT32_MAX) ssa_jump(s, join);
    ssa_seal(s, join);
    s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
  }
  ++s->vectorized;
  if (s->ctx->optimization_remarks) fprintf(stderr, "remark: %s: vectorized slice sum\n", s->f->name);
  return true;
}
/* `for i in 0..n { d[i] = s[i] }` over scalar elements, as mem.copy has it:
   one SO_COPYN when n fits both slices; otherwise the ordinary loop, whose
   checks then fail at the same index. */
/* ---- Short counted loops ----

   `for j in 0..n` where n is one of a few small constants, such as the
   continuation count of a UTF-8 decoder (0 to 3, chosen by branches), runs
   as up to SSA_SHORT_TRIPS guarded copies of its body: test `k < n`, run the
   body with j = k, and go on to k + 1. A loop that may run SSA_SHORT_TRIPS
   times has no backedge, counter or exit test after its last copy. The body
   must be small and leave only by falling off its end. */
enum { SSA_SHORT_TRIPS = 4, SSA_SHORT_STATEMENTS = 8 };
/* The largest value v can hold: a constant, or a phi of such values. */
static bool ssa_largest_constant(Ssa *s, int32_t v, uint64_t *largest, unsigned depth) {
  v = ssa_resolve(s, v);
  if (v < 0 || depth > 4) return false;
  const SsaValue *x = &s->values[v];
  if (x->op == SO_CONST && x->cls == SC_INT) { *largest = (uint64_t)ssa_aux(s, x); return true; }
  if (x->op != SO_PHI || !ssa_val_count(s, x)) return false;
  uint64_t best = 0;
  for (uint32_t i = 0; i < ssa_val_count(s, x); ++i) {
    int32_t op = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, x) + i]);
    uint64_t m;
    if (op == v) continue;
    if (!ssa_largest_constant(s, op, &m, depth + 1)) return false;
    if (m > best) best = m;
  }
  *largest = best;
  return true;
}
/* Whether statements only compute and branch: no transfer or defer,
   counting them into *budget. When allow_loops is true (small constant
   unroll), inner loops are permitted provided no break/continue targets
   outer_loop. */
static bool ssa_short_body(const DynIrProgram *ir, uint32_t start, uint32_t count, unsigned *budget, unsigned depth,
                           bool allow_loops, uint32_t outer_loop) {
  if (depth > 8 || (uint64_t)start + count > ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count || !*budget) return false;
    --*budget;
    const DynIrStmt *st = &ir->statements[id];
    if (st->kind == DYN_STMT_LOCAL || st->kind == DYN_STMT_ASSIGN || st->kind == DYN_STMT_EXPR) continue;
    if (st->kind == DYN_STMT_IF) {
      if (!ssa_short_body(ir, st->body_start, st->body_count, budget, depth + 1, allow_loops, outer_loop) ||
          !ssa_short_body(ir, st->else_start, st->else_count, budget, depth + 1, allow_loops, outer_loop))
        return false;
      continue;
    }
    if (allow_loops && st->kind == DYN_STMT_FOR) {
      if (!ssa_short_body(ir, st->body_start, st->body_count, budget, depth + 1, allow_loops, outer_loop))
        return false;
      continue;
    }
    if (allow_loops && (st->kind == DYN_STMT_BREAK || st->kind == DYN_STMT_CONTINUE) &&
        st->target_loop_id != outer_loop)
      continue;
    if (allow_loops && st->kind == DYN_STMT_RETURN) continue;
    return false;
  }
  return true;
}
/* Whether v provably holds one exact constant (directly, or through sealed
   phis whose non-self operands all agree on that exact constant). */
static bool ssa_exact_constant(Ssa *s, int32_t v, uint64_t *out, unsigned depth) {
  v = ssa_resolve(s, v);
  if (v < 0 || depth > 6) return false;
  const SsaValue *x = &s->values[v];
  if (x->op == SO_CONST && x->cls == SC_INT) { *out = (uint64_t)ssa_aux(s, x); return true; }
  if (x->op != SO_PHI || !ssa_val_count(s, x) || x->block >= s->block_count || !s->blocks[x->block].sealed) return false;
  bool have = false;
  uint64_t val = 0;
  for (uint32_t i = 0; i < ssa_val_count(s, x); ++i) {
    int32_t op = ssa_resolve(s, (int32_t)s->lists[ssa_val_list(s, x) + i]);
    if (op == v) continue;
    uint64_t m = 0;
    if (!ssa_exact_constant(s, op, &m, depth + 1)) return false;
    if (have && m != val) return false;
    val = m; have = true;
  }
  if (!have) return false;
  *out = val;
  return true;
}
static bool ssa_short_loop(Ssa *s, const DynIrStmt *st, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (s->ctx->debug_mode || !ssa_pass_on("short_loops") || !st->for_range || st->for_inclusive || st->for_pointer ||
      st->target >= ir->expression_count || st->expression >= ir->expression_count) return false;
  const DynIrExpr *start = &ir->expressions[st->target], *end = &ir->expressions[st->expression];
  if (start->kind != DYN_EXPR_INT || start->integer || signed_scalar(storage_type(ir, start->type)))
    return false;
  bool const_end = end->kind == DYN_EXPR_INT;
  uint64_t trips = const_end ? end->integer : 0;
  int32_t stop = -1;
  bool len_of_local = false;
  if (!const_end && end->kind == DYN_EXPR_LEN && end->left < ir->expression_count) {
    const DynIrExpr *base = &ir->expressions[end->left];
    uint32_t local_idx = 0;
    if (base->kind == DYN_EXPR_STRING && base->integer < ir->string_count) {
      const_end = true;
      trips = ir->strings[base->integer].length;
    } else if (base->kind == DYN_EXPR_NAME && descriptor(base->type) && base->type != DYN_TYPE_ANY &&
               ssa_local_index(s, base->integer, &local_idx) && !ssa_in_memory(s, local_idx))
      len_of_local = true;
  }
  if (!const_end && end->kind != DYN_EXPR_NAME && !len_of_local) return false;
  if (!const_end) {
    /* Reading a non-memory local (or its slice length) emits nothing, so
       evaluating stop here is free even if we decline to unroll. */
    uint32_t local_idx = 0;
    if (end->kind == DYN_EXPR_NAME &&
        (!ssa_local_index(s, end->integer, &local_idx) || ssa_in_memory(s, local_idx)))
      return false;
    stop = ssa_resolve(s, ssa_expr(s, st->expression, NULL, 0));
    if (s->failed) return false;
    if (ssa_exact_constant(s, stop, &trips, 0)) const_end = true;
    else if (len_of_local) return false;
  }
  bool single_if = st->body_count == 1 && st->body_start < ir->child_count &&
                   ir->children[st->body_start] < ir->statement_count &&
                   ir->statements[ir->children[st->body_start]].kind == DYN_STMT_IF;
  if (const_end && (trips == 0 || trips > 8 || (trips > 4 && !single_if) ||
                    (depth > 0 && st->body_count <= 1 && !single_if)))
    return false;
  unsigned budget = const_end ? (trips <= 4 ? 48 : 8) : SSA_SHORT_STATEMENTS;
  if (!ssa_short_body(ir, st->body_start, st->body_count, &budget, 0, const_end, st->loop_id))
    return false;
  uint32_t binding = UINT32_MAX;
  if (st->local_id != UINT32_MAX && !ssa_local_index(s, st->local_id, &binding)) return false;
  if (const_end) {
    for (uint64_t k = 0; k < trips && s->current != UINT32_MAX; ++k) {
      int32_t value = ssa_const(s, (int64_t)k, SC_INT);
      if (binding != UINT32_MAX) ssa_set_local(s, binding, value, -1);
      ssa_statements(s, st->body_start, st->body_count, depth + 1);
    }
    if (s->ctx->optimization_remarks)
      fprintf(stderr, "remark: %s: unrolled a %llu-trip constant loop\n", s->f->name, (unsigned long long)trips);
    return true;
  }
  uint64_t largest;
  if (s->failed || !ssa_largest_constant(s, stop, &largest, 0) || largest > SSA_SHORT_TRIPS) return false;
  uint32_t exit = ssa_block(s);
  if (s->failed) return true;
  for (uint64_t k = 0; k < largest && s->current != UINT32_MAX; ++k) {
    uint32_t body = ssa_block(s);
    if (s->failed) return true;
    int32_t value = ssa_const(s, k, SC_INT);
    ssa_branch(s, ssa_compare(s, value, stop, CC_AE), exit, body);
    ssa_seal(s, body);
    s->current = body;
    if (binding != UINT32_MAX) ssa_set_local(s, binding, value, -1);
    ssa_statements(s, st->body_start, st->body_count, depth + 1);
  }
  ssa_jump(s, exit);
  ssa_seal(s, exit);
  s->current = s->blocks[exit].preds.count ? exit : UINT32_MAX;
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: ran a loop of at most %llu trips as straight-line code\n", s->f->name, (unsigned long long)largest);
  return true;
}
static bool ssa_copy_loop(Ssa *s, const DynIrStmt *st, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  BackendContext *ctx = s->ctx;
  if (s->scalar_loop == st || !ctx->byte_fill || ctx->a64 || ctx->rv64 || ctx->rv32 || ctx->t32 ||
      !st->for_range || st->for_inclusive || st->for_pointer || st->body_count != 1 ||
      st->body_start >= ir->child_count || st->target >= ir->expression_count ||
      st->expression >= ir->expression_count || !ssa_byte_count_private(s, st->local_id)) return false;
  const DynIrExpr *start = &ir->expressions[st->target];
  if (start->kind != DYN_EXPR_INT || start->integer || !ssa_axpy_pure(s, st->expression, st->local_id, 0)) return false;
  const DynIrStmt *assign = &ir->statements[ir->children[st->body_start]];
  if (assign->kind != DYN_STMT_ASSIGN || assign->assignment_op != DYN_OP_NONE || assign->target == DYN_NO_EXPR ||
      assign->expression >= ir->expression_count) return false;
  uint32_t destination, source;
  DynExprId destination_offset, source_offset;
  DynType element, source_element;
  if (!ssa_axpy_element(s, assign->target, st->local_id, &destination, &destination_offset, &element) ||
      !ssa_axpy_element(s, assign->expression, st->local_id, &source, &source_offset, &source_element) ||
      destination_offset != DYN_NO_EXPR || source_offset != DYN_NO_EXPR || destination == source ||
      element != source_element || !scalar(ir, element) || ir->expressions[assign->expression].type != element)
    return false;
  uint32_t size, alignment;
  if (!layout(ir, element, &size, &alignment, 0) || !size || size > 8) return false;
  uint32_t scalar_path = ssa_block(s), join = ssa_block(s);
  if (s->failed) return true;
  int32_t count = ssa_expr(s, st->expression, NULL, 0);
  ssa_axpy_guard(s, count, ssa_read(s, 2 * destination + 1, s->current, SC_INT), scalar_path);
  ssa_axpy_guard(s, count, ssa_read(s, 2 * source + 1, s->current, SC_INT), scalar_path);
  int32_t bytes = size == 1 ? count : ssa_emit(s, SO_MUL, SC_INT, count, ssa_const(s, size, SC_INT), -1, 0, 0);
  ssa_emit(s, SO_COPYN, SC_NONE, ssa_read(s, 2 * destination, s->current, SC_INT),
           ssa_read(s, 2 * source, s->current, SC_INT), bytes, 0, 0);
  ssa_jump(s, join);
  ssa_seal(s, scalar_path);
  s->current = scalar_path;
  const DynIrStmt *outer = s->scalar_loop;
  s->scalar_loop = st;
  ssa_statement_value(s, st, depth);
  s->scalar_loop = outer;
  if (s->failed) return true;
  if (s->current != UINT32_MAX) ssa_jump(s, join);
  ssa_seal(s, join);
  s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
  if (ctx->optimization_remarks) fprintf(stderr, "remark: %s: element copy loop became one copy\n", s->f->name);
  return true;
}
static bool ssa_vector(Ssa *s, const DynIrStmt *st) {
  if (s->ctx->no_float) return false; /* SIMD lowering */
  const DynIrProgram *ir = s->ir;
  if (!s->ctx->vectorize || !st->for_range || st->for_inclusive || st->for_pointer ||
      st->body_count != 1 || st->body_start >= ir->child_count || st->target >= ir->expression_count ||
      st->expression >= ir->expression_count) return false;
  const DynIrExpr *start = &ir->expressions[st->target], *stop = &ir->expressions[st->expression];
  if (start->kind != DYN_EXPR_INT || start->integer != 0 || stop->kind != DYN_EXPR_INT || stop->integer > UINT32_MAX) return false;
  uint32_t sid = ir->children[st->body_start];
  if (sid >= ir->statement_count) return false;
  const DynIrStmt *assign = &ir->statements[sid];
  if (assign->kind != DYN_STMT_ASSIGN || assign->assignment_op != DYN_OP_NONE || assign->expression >= ir->expression_count) return false;
  const DynIrExpr *op = &ir->expressions[assign->expression];
  if (op->kind != DYN_EXPR_BINARY ||
      !((op->wrap && (op->op == DYN_OP_ADD || op->op == DYN_OP_SUB)) ||
        op->op == DYN_OP_BIT_AND || op->op == DYN_OP_BIT_OR || op->op == DYN_OP_BIT_XOR)) return false;
  uint32_t dest, left, right; DynType type, lt, rt; uint64_t dn, ln, rn;
  if (!ssa_vector_array(s, assign->target, st->local_id, &dest, &type, &dn) ||
      !ssa_vector_array(s, op->left, st->local_id, &left, &lt, &ln) ||
      !ssa_vector_array(s, op->right, st->local_id, &right, &rt, &rn) ||
      type != lt || type != rt || op->type != type) return false;
  unsigned bytes = type == DYN_TYPE_U64 || type == DYN_TYPE_I64 ? 8 : 4, lanes = 16 / bytes;
  uint64_t n = stop->integer;
  if (n < lanes || n > dn || n > ln || n > rn ||
      s->alias[dest] >= 0 || s->alias[left] >= 0 || s->alias[right] >= 0) return false;
  ssa_emit(s, SO_VECTOR, SC_NONE, ssa_frame(s, s->local_offset[dest]), ssa_frame(s, s->local_offset[left]),
           ssa_frame(s, s->local_offset[right]), (int64_t)(n / lanes * lanes), op->op | bytes << 8);
  for (uint64_t i = n / lanes * lanes; i < n; ++i) {
    int64_t memory = ssa_memory_type(ir, type);
    int32_t a = ssa_load(s, ssa_frame(s, s->local_offset[left]), -1, 1, (int64_t)i * bytes, memory);
    int32_t b = ssa_load(s, ssa_frame(s, s->local_offset[right]), -1, 1, (int64_t)i * bytes, memory);
    ssa_store(s, ssa_frame(s, s->local_offset[dest]), -1, 1, (int64_t)i * bytes, memory, ssa_binary(s, op, a, b));
  }
  ++s->vectorized;
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: vectorized %llu integer elements (%u lanes, scalar tail %llu)\n",
            s->f->name, (unsigned long long)n, lanes, (unsigned long long)(n % lanes));
  return true;
}
/* Elementwise binary slice loop: `for i in 0..n { dst[i] = lhs[i] op rhs[i] }`
   for u32/i32/u64/i64 (#wrapping +/-, &, |, ^) and f32/f64 (+, -, *).
   Guards bounds and falls back to the ordinary loop on out-of-bounds. */
static bool ssa_vector_slice(Ssa *s, const DynIrStmt *st, unsigned depth) {
  if (s->ctx->no_float) return false;
  const DynIrProgram *ir = s->ir;
  if (s->scalar_loop == st || !s->ctx->vectorize || s->ctx->rv64 || s->ctx->rv32 || s->ctx->t32 ||
      !st->for_range || st->for_inclusive || st->for_pointer || st->body_count != 1 ||
      st->body_start >= ir->child_count || st->target >= ir->expression_count ||
      st->expression >= ir->expression_count || !ssa_byte_count_private(s, st->local_id)) return false;
  const DynIrExpr *start = &ir->expressions[st->target];
  if (start->kind != DYN_EXPR_INT || start->integer || !ssa_axpy_pure(s, st->expression, st->local_id, 0)) return false;
  const DynIrStmt *assign = &ir->statements[ir->children[st->body_start]];
  if (assign->kind != DYN_STMT_ASSIGN || assign->assignment_op != DYN_OP_NONE ||
      assign->target == DYN_NO_EXPR || assign->expression >= ir->expression_count) return false;
  const DynIrExpr *op = &ir->expressions[assign->expression];
  if (op->kind != DYN_EXPR_BINARY || op->left >= ir->expression_count || op->right >= ir->expression_count) return false;
  uint32_t dst_sl, lhs_sl, rhs_sl;
  DynExprId dst_off, lhs_off, rhs_off;
  DynType type, lt, rt;
  if (!ssa_axpy_element(s, assign->target, st->local_id, &dst_sl, &dst_off, &type) ||
      !ssa_axpy_element(s, op->left, st->local_id, &lhs_sl, &lhs_off, &lt) ||
      !ssa_axpy_element(s, op->right, st->local_id, &rhs_sl, &rhs_off, &rt) ||
      type != lt || type != rt || op->type != type) return false;
  bool is_flt = (type == DYN_TYPE_F32 || type == DYN_TYPE_F64);
  bool is_int = (type == DYN_TYPE_U32 || type == DYN_TYPE_I32 || type == DYN_TYPE_U64 || type == DYN_TYPE_I64);
  if (is_flt) {
    if (op->op != DYN_OP_ADD && op->op != DYN_OP_SUB && op->op != DYN_OP_MUL) return false;
  } else if (is_int) {
    if (!((op->wrap && (op->op == DYN_OP_ADD || op->op == DYN_OP_SUB)) ||
          op->op == DYN_OP_BIT_AND || op->op == DYN_OP_BIT_OR || op->op == DYN_OP_BIT_XOR)) return false;
  } else {
    return false;
  }
  unsigned bytes = (type == DYN_TYPE_U64 || type == DYN_TYPE_I64 || type == DYN_TYPE_F64) ? 8 : 4;
  uint32_t scalar_path = ssa_block(s), join = ssa_block(s);
  int32_t count = ssa_expr(s, st->expression, NULL, 0), zero = ssa_const(s, 0, SC_INT);
  int32_t pd = dst_off == DYN_NO_EXPR ? zero : ssa_expr(s, dst_off, NULL, 0);
  int32_t pl = lhs_off == DYN_NO_EXPR ? zero : ssa_expr(s, lhs_off, NULL, 0);
  int32_t pr = rhs_off == DYN_NO_EXPR ? zero : ssa_expr(s, rhs_off, NULL, 0);
  int32_t dlen = ssa_read(s, 2 * dst_sl + 1, s->current, SC_INT);
  int32_t llen = ssa_read(s, 2 * lhs_sl + 1, s->current, SC_INT);
  int32_t rlen = ssa_read(s, 2 * rhs_sl + 1, s->current, SC_INT);
  ssa_axpy_guard(s, count, dlen, scalar_path);
  ssa_axpy_guard(s, count, llen, scalar_path);
  ssa_axpy_guard(s, count, rlen, scalar_path);
  if (dst_off != DYN_NO_EXPR) ssa_axpy_guard(s, pd, ssa_emit(s, SO_SUB, SC_INT, dlen, count, -1, 0, 0), scalar_path);
  if (lhs_off != DYN_NO_EXPR) ssa_axpy_guard(s, pl, ssa_emit(s, SO_SUB, SC_INT, llen, count, -1, 0, 0), scalar_path);
  if (rhs_off != DYN_NO_EXPR) ssa_axpy_guard(s, pr, ssa_emit(s, SO_SUB, SC_INT, rlen, count, -1, 0, 0), scalar_path);
  int64_t word = SSA_MEM(64, 0, 0);
  int32_t frame = ssa_frame(s, ssa_reserve(s, 32, 8));
  int32_t size = ssa_const(s, bytes, SC_INT);
  int32_t dptr = ssa_read(s, 2 * dst_sl, s->current, SC_INT);
  int32_t lptr = ssa_read(s, 2 * lhs_sl, s->current, SC_INT);
  int32_t rptr = ssa_read(s, 2 * rhs_sl, s->current, SC_INT);
  if (dst_off != DYN_NO_EXPR) dptr = ssa_emit(s, SO_ADD, SC_INT, dptr, ssa_emit(s, SO_MUL, SC_INT, pd, size, -1, 0, 0), -1, 0, 0);
  if (lhs_off != DYN_NO_EXPR) lptr = ssa_emit(s, SO_ADD, SC_INT, lptr, ssa_emit(s, SO_MUL, SC_INT, pl, size, -1, 0, 0), -1, 0, 0);
  if (rhs_off != DYN_NO_EXPR) rptr = ssa_emit(s, SO_ADD, SC_INT, rptr, ssa_emit(s, SO_MUL, SC_INT, pr, size, -1, 0, 0), -1, 0, 0);
  ssa_store(s, frame, -1, 1, 0, word, dptr);
  ssa_store(s, frame, -1, 1, 8, word, lptr);
  ssa_store(s, frame, -1, 1, 16, word, rptr);
  ssa_store(s, frame, -1, 1, 24, word, count);
  ssa_emit(s, SO_SVECTOR, SC_NONE, frame, -1, -1, bytes | (is_flt ? 16 : 0), op->op);
  ssa_jump(s, join);
  ssa_seal(s, scalar_path);
  s->current = scalar_path;
  const DynIrStmt *outer = s->scalar_loop;
  s->scalar_loop = st;
  ssa_statement_value(s, st, depth);
  s->scalar_loop = outer;
  if (s->failed) return true;
  if (s->current != UINT32_MAX) ssa_jump(s, join);
  ssa_seal(s, join);
  s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
  ++s->vectorized;
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: vectorized slice element loop (%u lanes)\n", s->f->name, 16 / bytes);
  return true;
}
/* The value a case pattern matches, as the subject compares it. */
static bool ssa_pattern_range(Ssa *s, const DynIrPattern *p, DynType type, bool any, uint64_t *first, uint64_t *last) {
  const DynIrProgram *ir = s->ir;
  *first = p->first; *last = p->last;
  if (p->is_enum) {
    if (!dyn_type_is_enum(type) || p->variant >= ir->variant_count) return false;
    *first = *last = ir->variants[p->variant].tag;
    unsigned bits = integer_bits(storage_type(ir, type));
    if (signed_scalar(storage_type(ir, type)) && bits < 64 && (*first >> (bits - 1) & 1)) *first = *last = *first | (UINT64_MAX << bits);
  } else if (p->is_type) { if (!any) return false; *first = *last = p->type; }
  return true;
}
/* An arm's binding and statements, then the jump past the case. */
static void ssa_case_body(Ssa *s, const DynIrCaseArm *arm, int32_t pointer, uint32_t done, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (s->ctx->profile_arm) ssa_profile_count(s, s->ctx->profile_arm[arm - ir->case_arms]);
  if (arm->profile_cold && s->current != UINT32_MAX) s->blocks[s->current].profile_cold = true;
  if (arm->local_id != UINT32_MAX) {
    uint32_t binding;
    if (!arm->pattern_count || !ssa_local_index(s, arm->local_id, &binding)) { SSA_GIVE_UP(s); return; }
    const DynIrPattern *pattern = &ir->patterns[arm->pattern_start];
    if (!pattern->is_type && !pattern->is_enum) { SSA_GIVE_UP(s); return; }
    DynType bound = ir->locals[arm->local_id].type;
    if (arm->pointer_binding) ssa_set_local(s, binding, pointer, -1);
    else if (value_type(ir, bound)) {
      int32_t second = -1, value = ssa_load_value(s, pointer, bound, &second);
      ssa_set_local(s, binding, value, second);
    } else {
      if (!ssa_in_memory(s, binding)) { SSA_GIVE_UP(s); return; }
      ssa_store_value(s, ssa_local_address(s, binding), bound, pointer, -1);
    }
  }
  ssa_statements(s, arm->body_start, arm->body_count, depth + 1);
  ssa_jump(s, done);
}
/* Dense single-value cases dispatch through a jump table: at least four
   values spanning at most four slots per value. Earlier arms win, as in the
   compare chain. Returns false when the case does not qualify. */
/* Valid enum values always match an exhaustive case; reaching the fallback
   means storage was written through an unchecked path such as foreign code. */
static void ssa_case_invalid_tag(Ssa *s, DynType type) {
  if (!dyn_type_is_enum(type)) return;
  int32_t zero = ssa_const(s, 0, SC_INT);
  ssa_check(s, zero, zero, CC_NE, GUARD_ENUM_TAG);
}
static bool ssa_case_table(Ssa *s, const DynIrStmt *st, DynType type, bool any, int32_t subject, int32_t pointer,
                           uint32_t done, unsigned depth) {
  /* ILP32 uses the ordered pair-comparison chain, including dense cases. */
  if (s->ctx->rv32 || s->ctx->t32) return false;
  if (any && s->ctx->case_arm_live) return false;
  const DynIrProgram *ir = s->ir;
  uint32_t values = 0, wildcard = UINT32_MAX;
  int64_t minimum = INT64_MAX, maximum = INT64_MIN;
  for (uint32_t i = 0; i < st->case_arm_count && wildcard == UINT32_MAX; ++i) {
    const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
    if (arm->wildcard) { if (arm->pattern_count) return false; wildcard = i; break; }
    for (uint32_t j = 0; j < arm->pattern_count; ++j) {
      uint64_t first, last;
      if (!ssa_pattern_range(s, &ir->patterns[arm->pattern_start + j], type, any, &first, &last) || first != last) return false;
      if ((int64_t)first < minimum) minimum = (int64_t)first;
      if ((int64_t)first > maximum) maximum = (int64_t)first;
      ++values;
    }
  }
  if (values < 4 || (uint64_t)maximum - (uint64_t)minimum >= 4096 || (uint64_t)maximum - (uint64_t)minimum + 1 > 4 * (uint64_t)values) return false;
  uint32_t entries = (uint32_t)((uint64_t)maximum - (uint64_t)minimum + 1);
  uint32_t *bodies = ssa_temp(s, (st->case_arm_count + 1) * sizeof(uint32_t)), *targets = ssa_temp(s, entries * sizeof(uint32_t));
  if (!bodies || !targets) return true;
  for (uint32_t i = 0; i < st->case_arm_count; ++i) bodies[i] = ssa_block(s);
  uint32_t fallback = wildcard != UINT32_MAX ? bodies[wildcard] : ssa_block(s);
  for (uint32_t k = 0; k < entries; ++k) targets[k] = fallback;
  uint32_t last_arm = wildcard != UINT32_MAX ? wildcard : st->case_arm_count;
  for (uint32_t i = last_arm; i-- > 0;) {
    const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
    for (uint32_t j = arm->pattern_count; j-- > 0;) {
      uint64_t first, last;
      ssa_pattern_range(s, &ir->patterns[arm->pattern_start + j], type, any, &first, &last);
      targets[first - (uint64_t)minimum] = bodies[i];
    }
  }
  int32_t *items = ssa_temp(s, (3 + entries) * sizeof(int32_t));
  if (!items) return true;
  items[0] = (int32_t)(uint32_t)(uint64_t)minimum; items[1] = (int32_t)entries; items[2] = (int32_t)fallback;
  for (uint32_t k = 0; k < entries; ++k) items[3 + k] = (int32_t)targets[k];
  uint32_t from = s->current;
  SsaBlock *b = &s->blocks[from];
  b->kind = SB_SWITCH; b->control = subject;
  b->table = ssa_list(s, items, 3 + entries) ;
  /* lists[table]: low half of the minimum, then [table+1] entries; keep the
     full 64-bit minimum in aux of a constant control offset. */
  b->control2 = ssa_value(s, from, SO_CONST, SC_INT, -1, -1, -1, minimum, 0);
  /* One predecessor edge per distinct target. */
  for (uint32_t i = 0; i <= st->case_arm_count; ++i) {
    uint32_t target = i < st->case_arm_count ? bodies[i] : fallback;
    if (i == st->case_arm_count && wildcard != UINT32_MAX) break;
    bool used = target == fallback;
    for (uint32_t k = 0; k < entries && !used; ++k) used = targets[k] == target;
    if (used) ssa_push(s, &s->blocks[target].preds, from);
  }
  s->current = UINT32_MAX;
  for (uint32_t i = 0; i < st->case_arm_count && !s->unsupported; ++i) {
    ssa_seal(s, bodies[i]);
    if (!s->blocks[bodies[i]].preds.count) continue;
    s->current = bodies[i];
    ssa_case_body(s, &ir->case_arms[st->case_arm_start + i], pointer, done, depth);
  }
  if (wildcard == UINT32_MAX) {
    ssa_seal(s, fallback);
    s->current = fallback;
    ssa_case_invalid_tag(s, type);
    ssa_emit(s, SO_TRAP, SC_NONE, -1, -1, -1, 0, 0);
    s->blocks[fallback].kind = SB_EXIT;
  }
  s->current = UINT32_MAX;
  ssa_seal(s, done);
  s->current = s->blocks[done].preds.count ? done : UINT32_MAX;
  return true;
}
typedef struct { uint64_t first, last; uint32_t arm; } SsaCaseIv;
static bool ssa_case_iv_lt(uint64_t a, uint64_t b, bool sign) {
  return sign ? (int64_t)a < (int64_t)b : a < b;
}
static void ssa_case_bsearch(Ssa *s, const SsaCaseIv *ivs, uint32_t lo, uint32_t hi, int32_t subject,
                             bool sign, const uint32_t *bodies, uint32_t fallback) {
  if (s->failed || s->current == UINT32_MAX) return;
  if (lo >= hi) { ssa_jump(s, fallback); return; }
  if (hi - lo == 1) {
    SsaCaseIv iv = ivs[lo];
    if (iv.first == iv.last) {
      ssa_branch(s, ssa_compare(s, subject, ssa_const(s, iv.first, SC_INT), CC_E), bodies[iv.arm], fallback);
    } else if (iv.last - iv.first == UINT64_MAX) {
      ssa_jump(s, bodies[iv.arm]);
    } else {
      int32_t shifted = iv.first ? ssa_emit(s, SO_SUB, SC_INT, subject, ssa_const(s, iv.first, SC_INT), -1, 0, 0) : subject;
      ssa_branch(s, ssa_compare(s, shifted, ssa_const(s, iv.last - iv.first, SC_INT), CC_BE), bodies[iv.arm], fallback);
    }
    return;
  }
  if (hi - lo == 2) {
    uint32_t miss = ssa_block(s);
    if (s->failed) return;
    SsaCaseIv iv = ivs[lo];
    if (iv.first == iv.last) {
      ssa_branch(s, ssa_compare(s, subject, ssa_const(s, iv.first, SC_INT), CC_E), bodies[iv.arm], miss);
    } else if (iv.last - iv.first == UINT64_MAX) {
      ssa_jump(s, bodies[iv.arm]);
    } else {
      int32_t shifted = iv.first ? ssa_emit(s, SO_SUB, SC_INT, subject, ssa_const(s, iv.first, SC_INT), -1, 0, 0) : subject;
      ssa_branch(s, ssa_compare(s, shifted, ssa_const(s, iv.last - iv.first, SC_INT), CC_BE), bodies[iv.arm], miss);
    }
    ssa_seal(s, miss);
    s->current = miss;
    ssa_case_bsearch(s, ivs, lo + 1, hi, subject, sign, bodies, fallback);
    return;
  }
  uint32_t mid = lo + (hi - lo) / 2;
  uint32_t left_b = ssa_block(s), right_b = ssa_block(s);
  if (s->failed) return;
  ssa_branch(s, ssa_compare(s, subject, ssa_const(s, ivs[mid].first, SC_INT), sign ? CC_L : CC_B), left_b, right_b);
  ssa_seal(s, left_b);
  s->current = left_b;
  ssa_case_bsearch(s, ivs, lo, mid, subject, sign, bodies, fallback);
  ssa_seal(s, right_b);
  s->current = right_b;
  ssa_case_bsearch(s, ivs, mid, hi, subject, sign, bodies, fallback);
}
/* Sparse multi-arm cases (>= 6 disjoint patterns) that do not qualify for a
   dense jump table lower as a balanced O(log N) binary search tree. */
static bool ssa_case_binary(Ssa *s, const DynIrStmt *st, DynType type, bool any, bool sign,
                            int32_t subject, int32_t pointer, uint32_t done, unsigned depth) {
  if (s->ctx->debug_mode || s->ctx->rv32 || s->ctx->t32) return false;
  if (any && s->ctx->case_arm_live) return false;
  const DynIrProgram *ir = s->ir;
  uint32_t wildcard = UINT32_MAX, total = 0;
  for (uint32_t i = 0; i < st->case_arm_count && wildcard == UINT32_MAX; ++i) {
    const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
    if (arm->wildcard) { if (arm->pattern_count) return false; wildcard = i; break; }
    total += arm->pattern_count;
  }
  if (total < 6 || total > 512) return false;
  SsaCaseIv *ivs = ssa_temp(s, total * sizeof(SsaCaseIv));
  if (!ivs) return false;
  uint32_t count = 0;
  uint32_t last_arm = wildcard != UINT32_MAX ? wildcard : st->case_arm_count;
  for (uint32_t i = 0; i < last_arm; ++i) {
    const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
    for (uint32_t j = 0; j < arm->pattern_count; ++j) {
      uint64_t first, last;
      if (!ssa_pattern_range(s, &ir->patterns[arm->pattern_start + j], type, any, &first, &last)) return false;
      if (ssa_case_iv_lt(last, first, sign)) continue; /* empty range */
      ivs[count++] = (SsaCaseIv){first, last, i};
    }
  }
  if (count < 6) return false;
  /* Insertion sort (count <= 512) ascending by interval start. */
  for (uint32_t i = 1; i < count; ++i) {
    SsaCaseIv key = ivs[i];
    uint32_t j = i;
    while (j > 0 && ssa_case_iv_lt(key.first, ivs[j - 1].first, sign)) {
      ivs[j] = ivs[j - 1];
      --j;
    }
    ivs[j] = key;
  }
  /* Require disjoint intervals (overlapping patterns fall back to ordered chain)
     and coalesce adjacent intervals that target the same arm. */
  uint32_t merged = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (merged > 0) {
      SsaCaseIv *prev = &ivs[merged - 1];
      if (!ssa_case_iv_lt(prev->last, ivs[i].first, sign)) return false; /* overlap */
      if (prev->arm == ivs[i].arm && prev->last + 1u == ivs[i].first &&
          !(sign && prev->last == (uint64_t)INT64_MAX)) {
        prev->last = ivs[i].last;
        continue;
      }
    }
    ivs[merged++] = ivs[i];
  }
  if (merged < 5) return false;
  uint32_t *bodies = ssa_temp(s, (st->case_arm_count + 1) * sizeof(uint32_t));
  if (!bodies) return false;
  for (uint32_t i = 0; i < st->case_arm_count; ++i) bodies[i] = ssa_block(s);
  uint32_t fallback = wildcard != UINT32_MAX ? bodies[wildcard] : ssa_block(s);
  if (s->failed) return true;
  ssa_case_bsearch(s, ivs, 0, merged, subject, sign, bodies, fallback);
  s->current = UINT32_MAX;
  for (uint32_t i = 0; i < st->case_arm_count && !s->unsupported; ++i) {
    ssa_seal(s, bodies[i]);
    if (!s->blocks[bodies[i]].preds.count) continue;
    s->current = bodies[i];
    ssa_case_body(s, &ir->case_arms[st->case_arm_start + i], pointer, done, depth);
  }
  if (wildcard == UINT32_MAX) {
    ssa_seal(s, fallback);
    if (s->blocks[fallback].preds.count) {
      s->current = fallback;
      ssa_case_invalid_tag(s, type);
      ssa_emit(s, SO_TRAP, SC_NONE, -1, -1, -1, 0, 0);
      s->blocks[fallback].kind = SB_EXIT;
    }
  }
  s->current = UINT32_MAX;
  ssa_seal(s, done);
  s->current = s->blocks[done].preds.count ? done : UINT32_MAX;
  if (s->ctx->optimization_remarks)
    fprintf(stderr, "remark: %s: lowered %u-pattern sparse case as binary search\n", s->f->name, merged);
  return true;
}
/* Whether every return path of direct callee `fn_id` produces an enum of the
   exact same variant tag (e.g. a parser error helper that always executes
   `fail .Syntax`, or a wrapper calling `try failure_at(...)`). */
static bool ssa_enum_variant_tag(const DynIrProgram *ir, DynType type, uint64_t variant_id, uint64_t *out_tag) {
  if (!dyn_type_is_enum(type) || type - DYN_TYPE_ENUM_BASE >= ir->enum_count || variant_id >= ir->variant_count)
    return false;
  const DynIrEnum *en = &ir->enums[type - DYN_TYPE_ENUM_BASE];
  uint64_t tag = ir->variants[variant_id].tag;
  unsigned bits = integer_bits(en->tag_type);
  if (bits < 64) {
    tag &= (UINT64_C(1) << bits) - 1;
    if (signed_scalar(en->tag_type) && (tag >> (bits - 1) & 1)) tag |= UINT64_MAX << bits;
  }
  *out_tag = tag;
  return true;
}
static bool ssa_fn_const_enum_tag_cached(const BackendContext *ctx, const DynIrProgram *ir, uint32_t fn_id, uint64_t *out_tag, unsigned fn_depth);
static bool ssa_stmts_const_enum_tag(const BackendContext *ctx, const DynIrProgram *ir, uint32_t start, uint32_t count, DynType type,
                                     uint64_t *tag, bool *has_tag, bool *all_return, unsigned depth,
                                     unsigned fn_depth, unsigned *budget) {
  *all_return = false;
  if (depth > 24 || (uint64_t)start + count > ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (!*budget) return false;
    --*budget;
    uint32_t sid = ir->children[start + i];
    if (sid >= ir->statement_count) return false;
    const DynIrStmt *s = &ir->statements[sid];
    if (s->kind == DYN_STMT_RETURN) {
      if (s->expression >= ir->expression_count) return false;
      const DynIrExpr *e = &ir->expressions[s->expression];
      uint64_t vtag = 0;
      if (e->kind != DYN_EXPR_ENUM || e->type != type || !ssa_enum_variant_tag(ir, type, e->integer, &vtag))
        return false;
      if (!*has_tag) { *tag = vtag; *has_tag = true; }
      else if (*tag != vtag) return false;
      *all_return = true;
      return true;
    }
    if (s->kind == DYN_STMT_IF) {
      bool bret = false, eret = false;
      if (!ssa_stmts_const_enum_tag(ctx, ir, s->body_start, s->body_count, type, tag, has_tag, &bret, depth + 1, fn_depth, budget))
        return false;
      if (s->else_count &&
          !ssa_stmts_const_enum_tag(ctx, ir, s->else_start, s->else_count, type, tag, has_tag, &eret, depth + 1, fn_depth, budget))
        return false;
      if (bret && s->else_count && eret) { *all_return = true; return true; }
    } else if (s->kind == DYN_STMT_CASE) {
      if ((uint64_t)s->case_arm_start + s->case_arm_count > ir->case_arm_count) return false;
      uint64_t known_arm_tag = 0;
      bool has_known_arm = false;
      DynType subj_type = DYN_TYPE_VOID;
      if (fn_depth < 4 && s->expression < ir->expression_count &&
          ir->expressions[s->expression].kind == DYN_EXPR_CALL &&
          dyn_type_is_enum(ir->expressions[s->expression].type) &&
          ir->expressions[s->expression].integer < ir->function_count) {
        subj_type = ir->expressions[s->expression].type;
        has_known_arm = ssa_fn_const_enum_tag_cached(ctx, ir, (uint32_t)ir->expressions[s->expression].integer, &known_arm_tag, fn_depth + 1);
      }
      bool every_ret = s->case_arm_count > 0, has_wild = false, matched_known = false;
      for (uint32_t a = 0; a < s->case_arm_count; ++a) {
        const DynIrCaseArm *arm = &ir->case_arms[s->case_arm_start + a];
        if (has_known_arm) {
          bool matches = arm->wildcard;
          for (uint32_t p = 0; p < arm->pattern_count && !matches; ++p) {
            const DynIrPattern *pat = &ir->patterns[arm->pattern_start + p];
            uint64_t ptag = 0;
            if (pat->is_enum && ssa_enum_variant_tag(ir, subj_type, pat->variant, &ptag) && ptag == known_arm_tag)
              matches = true;
          }
          if (!matches) continue;
          matched_known = true;
          bool aret = false;
          if (!ssa_stmts_const_enum_tag(ctx, ir, arm->body_start, arm->body_count, type, tag, has_tag, &aret, depth + 1, fn_depth, budget))
            return false;
          if (aret) { *all_return = true; return true; }
          every_ret = false;
          break;
        }
        if (arm->wildcard) has_wild = true;
        bool aret = false;
        if (!ssa_stmts_const_enum_tag(ctx, ir, arm->body_start, arm->body_count, type, tag, has_tag, &aret, depth + 1, fn_depth, budget))
          return false;
        if (!aret) every_ret = false;
      }
      if (has_known_arm && !matched_known) return false;
      if (!has_known_arm && every_ret && has_wild) { *all_return = true; return true; }
    } else if (s->kind == DYN_STMT_FOR) {
      bool lret = false;
      if (!ssa_stmts_const_enum_tag(ctx, ir, s->body_start, s->body_count, type, tag, has_tag, &lret, depth + 1, fn_depth, budget))
        return false;
    } else if (s->kind != DYN_STMT_LOCAL && s->kind != DYN_STMT_ASSIGN && s->kind != DYN_STMT_EXPR &&
               s->kind != DYN_STMT_BREAK && s->kind != DYN_STMT_CONTINUE && s->kind != DYN_STMT_ASSERT && s->kind != DYN_STMT_TYPE_ALIAS &&
               s->kind != DYN_STMT_DEFER && s->kind != DYN_STMT_ERRDEFER && s->kind != DYN_STMT_PANIC) {
      return false;
    }
  }
  return true;
}
static bool ssa_fn_const_enum_tag_cached(const BackendContext *ctx, const DynIrProgram *ir, uint32_t fn_id, uint64_t *out_tag, unsigned fn_depth) {
  if (fn_id >= ir->function_count || fn_depth > 4) return false;
  if (ctx && ctx->fn_const_enum_state) {
    uint8_t st = ctx->fn_const_enum_state[fn_id];
    if (st == 1) return false;
    if (st == 2) { *out_tag = ctx->fn_const_enum_tag[fn_id]; return true; }
  }
  const DynIrFunction *f = &ir->functions[fn_id];
  if (f->foreign || f->generic || f->variadic || !f->body_count || !dyn_type_is_enum(f->return_type)) return false;
  uint64_t tag = 0;
  bool has_tag = false, all_return = false;
  unsigned budget = 64;
  if (!ssa_stmts_const_enum_tag(ctx, ir, f->body_start, f->body_count, f->return_type, &tag, &has_tag, &all_return, 0, fn_depth, &budget))
    return false;
  if (!has_tag || !all_return) return false;
  *out_tag = tag;
  return true;
}
void ssa_precompute_const_enum_tags(BackendContext *ctx, const DynIrProgram *ir) {
  if (!ir->function_count || ctx->fn_const_enum_state) return;
  uint8_t *state = calloc(ir->function_count, sizeof(uint8_t));
  uint64_t *tags = calloc(ir->function_count, sizeof(uint64_t));
  if (!state || !tags) { free(state); free(tags); return; }
  ctx->fn_const_enum_state = state;
  ctx->fn_const_enum_tag = tags;
  for (uint32_t i = 0; i < (uint32_t)ir->function_count; ++i) {
    if (state[i]) continue;
    const DynIrFunction *f = &ir->functions[i];
    if (f->foreign || f->generic || f->variadic || !f->body_count || !dyn_type_is_enum(f->return_type)) {
      state[i] = 1;
      continue;
    }
    uint64_t tag = 0;
    if (ssa_fn_const_enum_tag_cached(ctx, ir, i, &tag, 0)) {
      tags[i] = tag;
      state[i] = 2;
    } else {
      state[i] = 1;
    }
  }
}
/* case: arms test their patterns in order; each pattern is a value or an
   inclusive range, compared signed or unsigned like the subject. Payload
   enums match on a snapshot of the value unless an arm binds a pointer. */
static void ssa_case(Ssa *s, const DynIrStmt *st, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (st->expression >= ir->expression_count) { SSA_GIVE_UP(s); return; }
  DynType type = ir->expressions[st->expression].type;
  bool payload = payload_enum(ir, type), any = type == DYN_TYPE_ANY, reference = false;
  if (!payload && !any && !scalar(ir, type)) { SSA_GIVE_UP(s); return; }
  if ((uint64_t)st->case_arm_start + st->case_arm_count > ir->case_arm_count) { SSA_GIVE_UP(s); return; }
  for (uint32_t i = 0; i < st->case_arm_count; ++i)
    if (ir->case_arms[st->case_arm_start + i].pointer_binding &&
        ir->case_arms[st->case_arm_start + i].local_id != UINT32_MAX) reference = true;
  if (reference && !payload) { SSA_GIVE_UP(s); return; }
  uint32_t payload_offset = 0;
  int32_t subject, data = -1;
  if (payload) {
    const DynIrEnum *en = &ir->enums[type - DYN_TYPE_ENUM_BASE];
    uint32_t tag_size = (memory_bits(en->tag_type) + 7) / 8, a = (uint32_t)en->payload_alignment;
    payload_offset = (tag_size + a - 1) & ~(a - 1);
    if (reference) data = ssa_address(s, st->expression, 0);
    else {
      uint32_t size, alignment;
      if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
      int32_t value = ssa_expr(s, st->expression, NULL, 0);
      /* A call's result already sits in a fresh temporary that nothing
         else names, as `try f()` and `f() catch` lower: read the tag and
         payload from it. Copying it again would reload the narrow result
         stores with wider loads, which defeats store forwarding. */
      DynExprKind kind = ir->expressions[st->expression].kind;
      if (kind == DYN_EXPR_CALL || kind == DYN_EXPR_INDIRECT_CALL) data = value;
      else {
        data = ssa_temporary(s, type);
        ssa_copy_aggregate(s, data, value, size, alignment);
      }
    }
    subject = ssa_normalize(s, ssa_load(s, data, -1, 1, 0, ssa_memory_type(ir, type)), storage_type(ir, type));
  } else subject = ssa_expr(s, st->expression, any ? &data : NULL, 0);
  if (!s->ctx->debug_mode && !any && dyn_type_is_enum(type) &&
      ir->expressions[st->expression].kind == DYN_EXPR_CALL) {
    uint64_t always_tag = 0;
    if (ssa_fn_const_enum_tag_cached(s->ctx, ir, (uint32_t)ir->expressions[st->expression].integer, &always_tag, 0))
      subject = ssa_const(s, always_tag, SC_INT);
  }
  bool sign = signed_scalar(storage_type(ir, type));
  uint32_t done = ssa_block(s);
  if (s->failed) return;
  /* A constant subject (an atomic ordering after inlining, or a callee that
     always returns one enum variant like a parser error helper) runs only its
     arm: no table, no compares, and no unreachable fallthrough edge. */
  uint64_t known;
  if (!any && ssa_is_const(s, subject, &known)) {
    for (uint32_t i = 0; i < st->case_arm_count; ++i) {
      const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
      if ((uint64_t)arm->pattern_start + arm->pattern_count > ir->pattern_count) { SSA_GIVE_UP(s); return; }
      bool match = arm->wildcard;
      for (uint32_t j = 0; j < arm->pattern_count && !match; ++j) {
        uint64_t first, last;
        if (!ssa_pattern_range(s, &ir->patterns[arm->pattern_start + j], type, any, &first, &last)) { SSA_GIVE_UP(s); return; }
        match = sign ? (int64_t)first <= (int64_t)known && (int64_t)known <= (int64_t)last
                     : first <= known && known <= last;
      }
      if (!match) continue;
      uint32_t body = ssa_block(s);
      if (s->failed) return;
      ssa_jump(s, body);
      ssa_seal(s, body);
      s->current = body;
      ssa_case_body(s, arm, payload ? ssa_add_offset(s, data, payload_offset) : data, done, depth);
      ssa_seal(s, done);
      s->current = s->blocks[done].preds.count ? done : UINT32_MAX;
      return;
    }
  }
  int32_t case_ptr = payload ? ssa_add_offset(s, data, payload_offset) : data;
  if (ssa_case_table(s, st, type, any, subject, case_ptr, done, depth)) return;
  if (ssa_case_binary(s, st, type, any, sign, subject, case_ptr, done, depth)) return;
  for (uint32_t i = 0; i < st->case_arm_count && !s->unsupported && s->current != UINT32_MAX; ++i) {
    if (any && s->ctx->case_arm_live && !s->ctx->case_arm_live[st->case_arm_start + i]) continue;
    const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
    if ((uint64_t)arm->pattern_start + arm->pattern_count > ir->pattern_count) { SSA_GIVE_UP(s); return; }
    uint32_t body = ssa_block(s), next = ssa_block(s);
    if (s->failed) return;
    bool fallible_last = !s->ctx->debug_mode && payload && dyn_type_is_enum(type) &&
                         ir->enums[type - DYN_TYPE_ENUM_BASE].fallible &&
                         st->case_arm_count == 2 && i == 1;
    if (!fallible_last) {
      for (uint32_t j = 0; j < arm->pattern_count; ++j) {
        uint64_t first, last;
        if (!ssa_pattern_range(s, &ir->patterns[arm->pattern_start + j], type, any, &first, &last)) { SSA_GIVE_UP(s); return; }
        uint32_t miss = ssa_block(s);
        if (s->failed) return;
        if (first == last) ssa_branch(s, ssa_compare(s, subject, ssa_const(s, first, SC_INT), CC_E), body, miss);
        else {
          uint32_t upper = ssa_block(s);
          if (s->failed) return;
          ssa_branch(s, ssa_compare(s, subject, ssa_const(s, first, SC_INT), sign ? CC_L : CC_B), miss, upper);
          ssa_seal(s, upper);
          s->current = upper;
          ssa_branch(s, ssa_compare(s, subject, ssa_const(s, last, SC_INT), sign ? CC_LE : CC_BE), body, miss);
        }
        ssa_seal(s, miss);
        s->current = miss;
      }
    }
    ssa_jump(s, (arm->wildcard || fallible_last) ? body : next);
    ssa_seal(s, body);
    s->current = body;
    ssa_case_body(s, arm, payload ? ssa_add_offset(s, data, payload_offset) : data, done, depth);
    ssa_seal(s, next);
    s->current = s->blocks[next].preds.count ? next : UINT32_MAX;
  }
  if (s->current != UINT32_MAX) {
    ssa_case_invalid_tag(s, type);
    ssa_emit(s, SO_TRAP, SC_NONE, -1, -1, -1, 0, 0);
    s->blocks[s->current].kind = SB_EXIT;
    s->current = UINT32_MAX;
  }
  ssa_seal(s, done);
  s->current = s->blocks[done].preds.count ? done : UINT32_MAX;
}
/* Runs pending defers innermost first, down to `base`, as cleanup code.
   The defer stack itself stays as it was. */
static void ssa_run_defers(Ssa *s, unsigned base) {
  const DynIrProgram *ir = s->ir;
  bool unwinding = s->unwinding;
  uint32_t saved_origin = s->check_origin;
  s->check_origin = 0; /* Cleanup belongs to the containing function. */
  unsigned saved = s->defer_count;
  s->unwinding = true;
  for (unsigned i = saved; i > base && s->current != UINT32_MAX && !s->unsupported; --i) {
    const DynIrStmt *st = &ir->statements[s->defers[i - 1]];
    s->defer_count = i - 1;
    ssa_statements(s, st->body_start, st->body_count, 1);
  }
  s->defer_count = saved;
  s->unwinding = unwinding;
  s->check_origin = saved_origin;
}
static void ssa_capture(Ssa *s, DynExprId id, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  DynType type = ir->expressions[id].type;
  int32_t second = -1, value = ssa_expr(s, id, &second, depth);
  if (aggregate(ir, type)) {
    uint32_t size, alignment;
    if (!layout(ir, type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    int32_t copy = ssa_temporary(s, type);
    ssa_copy_aggregate(s, copy, value, size, alignment);
    value = copy;
  }
  s->captures = ssa_grow_temp(s, s->captures, &s->capture_capacity, s->capture_count + 1, sizeof(SsaCapture));
  if (s->failed) return;
  uint32_t variable = s->variable_count + s->hidden_variables;
  s->hidden_variables += 2;
  s->captures[s->capture_count++] = (SsaCapture){id, variable};
  ssa_write(s, variable, value);
  if (pair_value(type)) ssa_write(s, variable + 1, second);
}
/* A deferred single call evaluates its callee and arguments now. */
static void ssa_defer(Ssa *s, const DynIrStmt *st, uint32_t id) {
  const DynIrProgram *ir = s->ir;
  if (s->unwinding || s->defer_count == MAX_DEFERS) { SSA_GIVE_UP(s); return; }
  if (!st->defer_block && st->body_count == 1) {
    const DynIrStmt *action = &ir->statements[ir->children[st->body_start]];
    if (action->kind == DYN_STMT_EXPR && action->expression < ir->expression_count) {
      const DynIrExpr *call = &ir->expressions[action->expression];
      if (call->kind == DYN_EXPR_CALL || call->kind == DYN_EXPR_INDIRECT_CALL) {
        if (call->kind == DYN_EXPR_INDIRECT_CALL) ssa_capture(s, call->left, 0);
        if ((uint64_t)call->item_start + call->item_count > ir->item_count) { SSA_GIVE_UP(s); return; }
        for (uint32_t j = 0; j < call->item_count; ++j) ssa_capture(s, ir->items[call->item_start + j].expression, 0);
      }
    }
  }
  s->defers[s->defer_count++] = id;
}
static bool ssa_has_continue_for(const DynIrProgram *ir, uint32_t start, uint32_t count,
                                 uint32_t loop_id, unsigned depth) {
  if (depth > 32 || (uint64_t)start + count > ir->child_count) return true;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) return true;
    const DynIrStmt *st = &ir->statements[id];
    if (st->kind == DYN_STMT_CONTINUE && st->target_loop_id == loop_id) return true;
    if (st->body_count && ssa_has_continue_for(ir, st->body_start, st->body_count, loop_id, depth + 1)) return true;
    if (st->else_count && ssa_has_continue_for(ir, st->else_start, st->else_count, loop_id, depth + 1)) return true;
    if (st->case_arm_count) {
      if ((uint64_t)st->case_arm_start + st->case_arm_count > ir->case_arm_count) return true;
      for (uint32_t j = 0; j < st->case_arm_count; ++j) {
        const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + j];
        if (arm->body_count && ssa_has_continue_for(ir, arm->body_start, arm->body_count, loop_id, depth + 1))
          return true;
      }
    }
  }
  return false;
}
/* An inlined function with early returns is wrapped in a one-shot `for { ... break }`
   that never branches back. Building it directly without an unsealed loop header
   keeps constant arguments (like string literal lengths) visible as SO_CONST to
   ssa_short_loop and avoids creating spurious incomplete phis. */
static bool ssa_is_oneshot_loop(const DynIrProgram *ir, const DynIrStmt *st) {
  if (st->for_range || st->target != DYN_NO_EXPR || st->expression != DYN_NO_EXPR || !st->body_count)
    return false;
  if ((uint64_t)st->body_start + st->body_count > ir->child_count) return false;
  uint32_t last_id = ir->children[st->body_start + st->body_count - 1];
  if (last_id >= ir->statement_count) return false;
  DynStmtKind last = ir->statements[last_id].kind;
  if (last != DYN_STMT_BREAK && last != DYN_STMT_RETURN && last != DYN_STMT_PANIC) return false;
  return !ssa_has_continue_for(ir, st->body_start, st->body_count, st->loop_id, 0);
}
static void ssa_loop_body(Ssa *s, const DynIrStmt *st, uint32_t latch, uint32_t exit, unsigned depth) {
  if (s->loop_count == MAX_DEPTH) { SSA_GIVE_UP(s); return; }
  s->loops[s->loop_count++] = (SsaLoop){st->loop_id, exit, latch, depth, s->defer_count};
  ssa_statements(s, st->body_start, st->body_count, depth + 1);
  --s->loop_count;
  ssa_jump(s, latch);
}
/* Whether expression id calls the function being built with arguments that
   can simply replace its parameters. */
static bool ssa_self_call(Ssa *s, DynExprId id) {
  const DynIrProgram *ir = s->ir;
  const DynIrFunction *f = s->f;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind != DYN_EXPR_CALL || e->integer != (uint64_t)(f - ir->functions) || f->variadic || f->is_main ||
      e->item_count != f->param_count || (uint64_t)e->item_start + e->item_count > ir->item_count) return false;
  for (uint32_t i = 0; i < f->param_count; ++i)
    if (!value_type(ir, ir->params[f->param_start + i].type)) return false;
  return true;
}
static bool ssa_find_tail(Ssa *s, uint32_t start, uint32_t count, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (depth > 64 || (uint64_t)start + count > ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) return false;
    const DynIrStmt *st = &ir->statements[id];
    if (st->kind == DYN_STMT_DEFER) return false;
    if (st->kind == DYN_STMT_RETURN && ssa_self_call(s, st->expression)) return true;
    if (ssa_find_tail(s, st->body_start, st->body_count, depth + 1) ||
        ssa_find_tail(s, st->else_start, st->else_count, depth + 1)) return true;
    if ((uint64_t)st->case_arm_start + st->case_arm_count > ir->case_arm_count) return false;
    for (uint32_t j = 0; j < st->case_arm_count; ++j) {
      const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + j];
      if (ssa_find_tail(s, arm->body_start, arm->body_count, depth + 1)) return true;
    }
  }
  return false;
}
/* A call to the function itself whose result is returned as is (or a void
   function's last statement) becomes a jump back to the start of the body
   with the arguments as the new parameters, as GCC and LLVM do at -O2. It
   needs no defers or cleanup in flight; debug builds keep every frame. */
static bool ssa_tail_call(Ssa *s, DynExprId id) {
  if (!s->tail_entry || s->current == UINT32_MAX || s->defer_count || s->unwinding || !ssa_self_call(s, id)) return false;
  const DynIrProgram *ir = s->ir;
  const DynIrExpr *e = &ir->expressions[id];
  int32_t values[64], seconds[64];
  if (e->item_count > 64) return false;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    seconds[i] = -1;
    values[i] = ssa_expr(s, ir->items[e->item_start + i].expression, &seconds[i], 1);
  }
  if (s->unsupported || s->failed) return true;
  for (uint32_t i = 0; i < e->item_count; ++i) {
    uint32_t local;
    if (!ssa_local_index(s, ir->params[s->f->param_start + i].local_id, &local)) return true;
    ssa_set_local(s, local, values[i], seconds[i]);
  }
  ssa_jump(s, s->tail_entry - 1);
  return true;
}
static void ssa_statement(Ssa *s, const DynIrStmt *st, unsigned depth) {
  uint32_t saved_origin = s->check_origin, saved_pos = s->pos;
  if (st->check_origin) s->check_origin = st->check_origin;
  if (s->ctx->debug_mode || s->ctx->dwarf || s->ctx->trace_table) s->pos = st->span.start_byte + 1;
  ssa_statement_value(s, st, depth);
  s->check_origin = saved_origin;
  s->pos = saved_pos;
}
static void ssa_statement_value(Ssa *s, const DynIrStmt *st, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  switch (st->kind) {
  case DYN_STMT_LOCAL: case DYN_STMT_ASSIGN:
    ssa_assign(s, st);
    return;
  case DYN_STMT_EXPR:
    if (s->tail_last && st == &ir->statements[s->tail_last - 1] && ssa_tail_call(s, st->expression)) return;
    ssa_expr(s, st->expression, NULL, 0);
    return;
  case DYN_STMT_RETURN: {
    if (ssa_tail_call(s, st->expression)) return;
    if (ssa_return_literal(s, st->expression)) return;
    int32_t value = -1, second = -1;
    if (st->expression != DYN_NO_EXPR) value = ssa_expr(s, st->expression, &second, 0);
    else if (s->f->return_type != DYN_TYPE_VOID) { SSA_GIVE_UP(s); return; }
    if (s->defer_count) {
      /* Defers may change what an aggregate result refers to; return a copy. */
      if (value >= 0 && aggregate(ir, s->f->return_type) && !s->f->is_main) {
        uint32_t size, alignment;
        if (!layout(ir, s->f->return_type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
        int32_t copy = ssa_temporary(s, s->f->return_type);
        ssa_copy_aggregate(s, copy, value, size, alignment);
        value = copy;
      }
      ssa_run_defers(s, 0);
    }
    ssa_return_value(s, value, second);
    return;
  }
  case DYN_STMT_PANIC: {
    if (st->expression >= ir->expression_count || !descriptor(ir->expressions[st->expression].type)) break;
    int32_t length = -1, data = ssa_expr(s, st->expression, &length, 0);
    if (s->ctx->wasm) {
      if (s->ctx->wasm_has_browser_console) {
        SsaArguments list = {0};
        ssa_argument(s, &list, ssa_const(s, 2, SC_INT), 0, DYN_TYPE_I32);
        ssa_argument(s, &list, data, 1, DYN_TYPE_RAWPTR);
        ssa_argument(s, &list, length, 2, DYN_TYPE_U32);
        int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, s->ctx->wasm_browser_console_sym + 1u, 0);
        if (!s->failed) {
          ssa_set_val_list(s, &s->values[call], ssa_list(s, list.items, list.count));
          ssa_set_val_count(s, &s->values[call], list.count / 3);
        }
        s->calls = true;
      }
      if (s->defer_count) ssa_run_defers(s, 0);
      if (s->current != UINT32_MAX) {
        ssa_emit(s, SO_TRAP, SC_NONE, -1, -1, -1, 0, 0);
        s->blocks[s->current].kind = SB_EXIT;
        s->current = UINT32_MAX;
      }
      return;
    }
    ssa_emit(s, SO_PANIC, SC_NONE, data, length, -1, 0, 0);
    s->calls = true;
    if (s->current != UINT32_MAX) s->blocks[s->current].kind = SB_EXIT;
    s->current = UINT32_MAX;
    return;
  }
  case DYN_STMT_IF: {
    if (st->expression < ir->expression_count && ir->expressions[st->expression].kind == DYN_EXPR_BOOL) {
      bool chosen = ir->expressions[st->expression].boolean;
      if (chosen && st->from_unroll && s->ctx->debug_mode) {
        uint32_t prev_scope = s->unroll_scope;
        uint32_t next_scope = ++s->next_unroll_scope;
        s->unroll_scope = next_scope;
        uint32_t iter_blk = ssa_block(s);
        s->unroll_scope = prev_scope;
        uint32_t after_blk = ssa_block(s);
        if (s->failed) return;
        ssa_jump(s, iter_blk);
        ssa_seal(s, iter_blk);
        s->current = iter_blk;
        s->unroll_scope = next_scope;
        ssa_statements(s, st->body_start, st->body_count, depth + 1);
        s->unroll_scope = prev_scope;
        ssa_jump(s, after_blk);
        ssa_seal(s, after_blk);
        s->current = s->blocks[after_blk].preds.count ? after_blk : UINT32_MAX;
        return;
      }
      ssa_statements(s, chosen ? st->body_start : st->else_start, chosen ? st->body_count : st->else_count, depth + 1);
      return;
    }
    uint32_t yes = ssa_block(s), no = ssa_block(s), join = ssa_block(s);
    if (s->failed) return;
    ssa_condition(s, st->expression, yes, no, 0);
    ssa_seal(s, yes); ssa_seal(s, no);
    /* --profile-use: an arm that never ran in training is cold. */
    s->blocks[yes].profile_cold = st->profile_hint == DYN_PROFILE_BODY_COLD;
    s->blocks[no].profile_cold = st->profile_hint == DYN_PROFILE_ELSE_COLD;
    uint32_t point = ssa_profile_point(s, st);
    s->current = yes;
    ssa_profile_count(s, point);
    ssa_statements(s, st->body_start, st->body_count, depth + 1);
    ssa_jump(s, join);
    s->current = no;
    ssa_profile_count(s, point ? point + 1 : 0);
    ssa_statements(s, st->else_start, st->else_count, depth + 1);
    ssa_jump(s, join);
    ssa_seal(s, join);
    s->current = s->blocks[join].preds.count ? join : UINT32_MAX;
    return;
  }
  case DYN_STMT_FOR: {
    /* An instrumented loop runs as written, so its body counts. */
    bool patterns = !s->ctx->profile_generate;
    bool native_patterns = patterns && !s->ctx->wasm;
    if (native_patterns && ssa_byte_fill(s, st)) return;
    if (native_patterns && ssa_slice_zero_fill(s, st)) return;
    if (native_patterns && ssa_byte_count(s, st)) return;
    if (native_patterns && ssa_vector(s, st)) return;
    if (native_patterns && ssa_vector_slice(s, st, depth)) return;
    if (native_patterns && ssa_sum(s, st, depth)) return;
    if (native_patterns && ssa_axpy(s, st, depth)) return;
    if (native_patterns && ssa_interchange_axpy(s, st, depth)) return;
    if (native_patterns && ssa_copy_loop(s, st, depth)) return;
    if (patterns && ssa_short_loop(s, st, depth)) return;
    if (patterns && ssa_is_oneshot_loop(ir, st)) {
      uint32_t exit = ssa_block(s);
      if (s->failed) return;
      if (s->loop_count == MAX_DEPTH) { SSA_GIVE_UP(s); return; }
      s->loops[s->loop_count++] = (SsaLoop){st->loop_id, exit, exit, depth, s->defer_count};
      ssa_statements(s, st->body_start, st->body_count, depth + 1);
      --s->loop_count;
      ssa_jump(s, exit);
      ssa_seal(s, exit);
      s->current = s->blocks[exit].preds.count ? exit : UINT32_MAX;
      return;
    }
    uint32_t point = ssa_profile_point(s, st);
    uint32_t counter = s->variable_count + s->hidden_variables++;
    ++s->loop_depth;
    uint32_t header = ssa_block(s), body = ssa_block(s), latch = ssa_block(s), exit = ssa_block(s);
    --s->loop_depth;
    if (s->failed) return;
    s->blocks[body].profile_cold = st->profile_hint == DYN_PROFILE_BODY_COLD;
    s->blocks[exit].loop_depth = s->loop_depth;
    if (st->for_range) {
      if (st->for_pointer) break;
      uint32_t binding;
      if (!ssa_local_index(s, st->local_id, &binding)) return;
      DynType type = ir->expressions[st->target].type;
      bool sign = signed_scalar(storage_type(ir, type));
      int32_t first = ssa_expr(s, st->target, NULL, 0);
      int32_t last = ssa_expr(s, st->expression, NULL, 0);
      int32_t stop = last;
      /* A constant inclusive end below the maximum is an exclusive end one
         past it: no separate exit test before the step. */
      bool inclusive = st->for_inclusive;
      uint64_t end;
      if (inclusive && ssa_is_const(s, stop, &end) && end != (sign ? (uint64_t)INT64_MAX : UINT64_MAX)) {
        stop = ssa_const(s, end + 1, SC_INT);
        inclusive = false;
      }
      ssa_write(s, counter, first);
      ssa_jump(s, header);
      ++s->loop_depth;
      s->current = header;
      int32_t at = ssa_read(s, counter, header, SC_INT);
      Cond exit_when = inclusive ? (sign ? CC_G : CC_A) : (sign ? CC_GE : CC_AE);
      ssa_branch(s, ssa_compare(s, at, stop, exit_when), exit, body);
      ssa_seal(s, body);
      s->current = body;
      ssa_profile_count(s, point);
      ssa_set_local(s, binding, at, -1);
      ssa_loop_body(s, st, latch, exit, depth);
      ssa_seal(s, latch);
      s->current = s->blocks[latch].preds.count ? latch : UINT32_MAX;
      if (s->current != UINT32_MAX) {
        int32_t now = ssa_read(s, counter, latch, SC_INT);
        if (inclusive) {
          uint32_t step = ssa_block(s);
          ssa_branch(s, ssa_compare(s, now, stop, CC_E), exit, step);
          ssa_seal(s, step);
          s->current = step;
        }
        /* aux2 marks a counter step that cannot wrap: 1 signed, 2 unsigned. */
        ssa_write(s, counter, ssa_emit(s, SO_ADD, SC_INT, now, ssa_const(s, 1, SC_INT), -1, 0, sign ? 1 : 2));
        ssa_jump(s, header);
      }
    } else if (st->target != DYN_NO_EXPR) {
      DynType collection = ir->expressions[st->target].type, element;
      bool array = dyn_type_is_array(collection);
      if (array) element = ir->arrays[collection - DYN_TYPE_ARRAY_BASE].element;
      else if (dyn_type_is_slice(collection)) element = ir->slices[collection - DYN_TYPE_SLICE_BASE].element;
      else if (collection == DYN_TYPE_STRING) element = DYN_TYPE_U8;
      else break;
      uint32_t size, alignment, binding, index_binding = 0;
      if (!layout(ir, element, &size, &alignment, 0) || !ssa_local_index(s, st->local_id, &binding)) return;
      if (st->for_index && !ssa_local_index(s, st->local_id + 1, &index_binding)) return;
      int32_t data, length = -1;
      bool aliased = false;
      if (array) {
        const DynExprKind kind = ir->expressions[st->target].kind;
        bool lvalue = kind == DYN_EXPR_NAME || kind == DYN_EXPR_GLOBAL || kind == DYN_EXPR_FIELD ||
                      kind == DYN_EXPR_INDEX || (kind == DYN_EXPR_UNARY && ir->expressions[st->target].op == DYN_OP_DEREF);
        data = st->for_pointer ? ssa_address(s, st->target, 0) : ssa_expr(s, st->target, NULL, 0);
        if (!st->for_pointer && lvalue && ssa_writes_memory(s, st->body_start, st->body_count, 0)) {
          /* The loop iterates a copy taken before the body runs. */
          uint32_t bytes, a;
          if (!layout(ir, collection, &bytes, &a, 0)) { SSA_GIVE_UP(s); return; }
          int32_t copy = ssa_temporary(s, collection);
          ssa_emit(s, SO_COPYMEM, SC_NONE, copy, data, -1, bytes, 0);
          data = copy;
        }
        length = ssa_const(s, ir->arrays[collection - DYN_TYPE_ARRAY_BASE].length, SC_INT);
      } else data = ssa_expr(s, st->target, &length, 0);
      ssa_write(s, counter, ssa_const(s, 0, SC_INT));
      ssa_jump(s, header);
      ++s->loop_depth;
      s->current = header;
      int32_t at = ssa_read(s, counter, header, SC_INT);
      ssa_branch(s, ssa_compare(s, at, length, CC_AE), exit, body);
      ssa_seal(s, body);
      s->current = body;
      ssa_profile_count(s, point);
      int32_t address = ssa_element(s, data, at, size);
      if (st->for_index) ssa_set_local(s, index_binding, at, -1);
      if (st->for_pointer) ssa_set_local(s, binding, address, -1);
      else if (scalar(ir, element)) ssa_set_local(s, binding, ssa_load_value(s, address, element, NULL), -1);
      else if (pair_value(element)) {
        int32_t second = -1, first = ssa_load_value(s, address, element, &second);
        ssa_set_local(s, binding, first, second);
      } else if (!s->ctx->debug_mode && !s->address_exposed[binding] && s->alias[binding] < 0 &&
                 !ssa_writes_memory(s, st->body_start, st->body_count, 0)) {
        /* The body writes no memory, so the element cannot change while it
           runs, and nothing takes the binding's address: read the element in
           place instead of copying it into the binding. */
        aliased = true;
        s->alias[binding] = address;
      } else {
        if (!s->memory_local[binding]) { SSA_GIVE_UP(s); return; }
        ssa_store_value(s, ssa_local_address(s, binding), element, address, -1);
      }
      ssa_loop_body(s, st, latch, exit, depth);
      if (aliased) s->alias[binding] = -1;
      ssa_seal(s, latch);
      s->current = s->blocks[latch].preds.count ? latch : UINT32_MAX;
      if (s->current != UINT32_MAX) {
        int32_t now = ssa_read(s, counter, latch, SC_INT);
        ssa_write(s, counter, ssa_emit(s, SO_ADD, SC_INT, now, ssa_const(s, 1, SC_INT), -1, 0, 2));
        ssa_jump(s, header);
      }
    } else {
      ssa_jump(s, header);
      ++s->loop_depth;
      s->current = header;
      if (st->expression != DYN_NO_EXPR) ssa_condition(s, st->expression, body, exit, 0);
      else ssa_jump(s, body);
      ssa_seal(s, body);
      s->current = body;
      ssa_profile_count(s, point);
      ssa_loop_body(s, st, latch, exit, depth);
      ssa_seal(s, latch);
      s->current = s->blocks[latch].preds.count ? latch : UINT32_MAX;
      ssa_jump(s, header);
    }
    --s->loop_depth;
    ssa_seal(s, header);
    ssa_seal(s, exit);
    s->current = s->blocks[exit].preds.count ? exit : UINT32_MAX;
    return;
  }
  case DYN_STMT_CASE:
    ssa_case(s, st, depth);
    return;
  case DYN_STMT_BREAK: case DYN_STMT_CONTINUE: {
    SsaLoop *loop = ssa_target_loop(s, st->target_loop_id);
    if (!loop) return;
    uint32_t target = st->kind == DYN_STMT_BREAK ? loop->exit : loop->next;
    if (s->defer_count > loop->defer_base) {
      unsigned saved = s->defer_count;
      ssa_run_defers(s, loop->defer_base);
      s->defer_count = saved;
    }
    ssa_jump(s, target);
    return;
  }
  case DYN_STMT_DEFER:
    ssa_defer(s, st, (uint32_t)(st - ir->statements));
    return;
  default:
    break;
  }
  SSA_GIVE_UP(s);
}
/* Returns true if `st` at `start + i` is an uninitialized `[32]u64` region header
   immediately followed by `reg := &hdr[0]` and `dyn_region_init[_buffer](reg, ...)`,
   which unconditionally zeroes all 256 bytes before any read. */
static bool ssa_skip_region_hdr_zero(Ssa *s, uint32_t start, uint32_t count, uint32_t i) {
  if (s->ctx->debug_mode || i + 2 >= count) return false;
  const DynIrProgram *ir = s->ir;
  const DynIrStmt *st = &ir->statements[ir->children[start + i]];
  if (st->kind != DYN_STMT_LOCAL || st->expression != DYN_NO_EXPR || st->target != DYN_NO_EXPR)
    return false;
  uint32_t hdr_loc = 0;
  if (!ssa_local_index(s, st->local_id, &hdr_loc)) return false;
  DynType ht = ir->locals[st->local_id].type;
  if (!dyn_type_is_array(ht)) return false;
  const DynIrArray *arr = &ir->arrays[ht - DYN_TYPE_ARRAY_BASE];
  if (arr->element != DYN_TYPE_U64 || arr->length != 32) return false;

  uint32_t id1 = ir->children[start + i + 1];
  if (id1 >= ir->statement_count) return false;
  const DynIrStmt *st1 = &ir->statements[id1];
  if (st1->kind != DYN_STMT_LOCAL || st1->expression >= ir->expression_count) return false;
  /* Expect st1->expression to be #cast(rawptr, &hdr[0]) or &hdr[0]. */
  DynExprId e1 = st1->expression;
  for (unsigned d = 0; d < 4 && e1 < ir->expression_count; ++d) {
    const DynIrExpr *x = &ir->expressions[e1];
    if (x->kind == DYN_EXPR_CAST || x->kind == DYN_EXPR_CONVERT) { e1 = x->left; continue; }
    break;
  }
  if (e1 >= ir->expression_count) return false;
  const DynIrExpr *addr = &ir->expressions[e1];
  if (addr->kind != DYN_EXPR_UNARY || addr->op != DYN_OP_ADDRESS || addr->left >= ir->expression_count)
    return false;
  const DynIrExpr *idx = &ir->expressions[addr->left];
  if (idx->kind != DYN_EXPR_INDEX || idx->left >= ir->expression_count ||
      ir->expressions[idx->left].kind != DYN_EXPR_NAME ||
      ir->expressions[idx->left].integer != st->local_id)
    return false;

  uint64_t reg_id = st1->local_id;
  uint32_t limit = i + 10 < count ? i + 10 : count;
  for (uint32_t k = i + 2; k < limit; ++k) {
    uint32_t idk = ir->children[start + k];
    if (idk >= ir->statement_count) return false;
    const DynIrStmt *stk = &ir->statements[idk];
    if (stk->kind == DYN_STMT_EXPR && stk->expression < ir->expression_count) {
      const DynIrExpr *ce = &ir->expressions[stk->expression];
      if (ce->kind == DYN_EXPR_CALL && ce->integer < ir->function_count &&
          ce->item_count >= 5 && (uint64_t)ce->item_start + ce->item_count <= ir->item_count) {
        const DynIrFunction *cf = &ir->functions[ce->integer];
        if (cf->foreign && cf->name &&
            (!strcmp(cf->name, "dyn_region_init") || !strcmp(cf->name, "dyn_region_init_buffer"))) {
          DynExprId a0 = ir->items[ce->item_start].expression;
          for (unsigned d = 0; d < 4 && a0 < ir->expression_count; ++d) {
            const DynIrExpr *ax = &ir->expressions[a0];
            if (ax->kind == DYN_EXPR_CAST || ax->kind == DYN_EXPR_CONVERT) { a0 = ax->left; continue; }
            break;
          }
          if (a0 < ir->expression_count && ir->expressions[a0].kind == DYN_EXPR_NAME &&
              ir->expressions[a0].integer == reg_id)
            return true;
        }
      }
      return false;
    }
    if (stk->kind != DYN_STMT_LOCAL) return false;
    if (ssa_mentions_local(s, stk->expression, st->local_id, 0) ||
        ssa_mentions_local(s, stk->expression, reg_id, 0))
      return false;
  }
  return false;
}
static void ssa_statements(Ssa *s, uint32_t start, uint32_t count, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (depth > MAX_DEPTH || (uint64_t)start + count > ir->child_count) { SSA_GIVE_UP(s); return; }
  unsigned base = s->defer_count;
  if (s->scope_low && count && ir->children[start + count - 1] < ir->statement_count) {
    /* As in the tree emitter: a local is visible from the statement after
       its declaration to the end of its block; loop and case bindings
       cover the statement that introduces them. */
    uint32_t end = ir->statements[ir->children[start + count - 1]].span.end_byte;
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t id = ir->children[start + i];
      if (id >= ir->statement_count) break;
      const DynIrStmt *st = &ir->statements[id];
      uint32_t locals[64], n = 0, low = st->span.start_byte, high = st->span.end_byte;
      if (st->kind == DYN_STMT_LOCAL) { locals[n++] = st->local_id; low = st->span.end_byte; high = end; }
      if (st->kind == DYN_STMT_FOR) locals[n++] = st->local_id;
      if (st->kind == DYN_STMT_FOR && st->for_index) locals[n++] = st->local_id + 1;
      if (st->kind == DYN_STMT_CASE && (uint64_t)st->case_arm_start + st->case_arm_count <= ir->case_arm_count)
        for (uint32_t j = 0; j < st->case_arm_count && n < 64; ++j) locals[n++] = ir->case_arms[st->case_arm_start + j].local_id;
      for (uint32_t j = 0; j < n; ++j) {
        if (locals[j] < s->f->local_start || locals[j] - s->f->local_start >= s->f->local_count) continue;
        s->scope_low[locals[j] - s->f->local_start] = low + 1;
        s->scope_high[locals[j] - s->f->local_start] = high + 1;
        if (s->scope_unroll) s->scope_unroll[locals[j] - s->f->local_start] = s->unroll_scope;
      }
    }
  }
  for (uint32_t i = 0; i < count && !s->unsupported && !s->failed; ++i) {
    if (s->current == UINT32_MAX) break; /* unreachable code */
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) { SSA_GIVE_UP(s); return; }
    const DynIrStmt *st = &ir->statements[id];
    if (s->ctx->debug_mode && st->from_unroll && i > 0) {
      const DynIrStmt *prev = &ir->statements[ir->children[start + i - 1]];
      if (prev->from_unroll && prev->span.start_byte == st->span.start_byte &&
          prev->span.end_byte == st->span.end_byte) {
        uint32_t next_blk = ssa_block(s);
        if (s->failed) return;
        ssa_jump(s, next_blk);
        ssa_seal(s, next_blk);
        s->current = next_blk;
      }
    }
    if (ssa_skip_region_hdr_zero(s, start, count, i)) continue;
    ssa_statement(s, st, depth);
  }
  /* Defers of this block run when it falls through to its end. */
  if (s->current != UINT32_MAX && s->defer_count > base) ssa_run_defers(s, base);
  s->defer_count = base;
}
/* Marks locals whose address is taken; they live in frame memory. */
static void ssa_find_addresses(Ssa *s, DynExprId id, bool address, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (id == DYN_NO_EXPR) return;
  if (id >= ir->expression_count || depth > MAX_DEPTH) { SSA_GIVE_UP(s); return; }
  const DynIrExpr *e = &ir->expressions[id];
  if (ssa_type_disables_tbaa(ir, e->type) || e->kind == DYN_EXPR_BITCAST || e->kind == DYN_EXPR_ASM)
    s->has_ptr_cast = true;
  if (e->kind == DYN_EXPR_CAST &&
      (dyn_type_is_pointer(e->type) || dyn_type_is_slice(e->type) || e->type == DYN_TYPE_RAWPTR ||
       (e->left < ir->expression_count &&
        (dyn_type_is_pointer(ir->expressions[e->left].type) || dyn_type_is_slice(ir->expressions[e->left].type) ||
         ir->expressions[e->left].type == DYN_TYPE_RAWPTR))))
    s->has_ptr_cast = true;
  if (e->kind == DYN_EXPR_NAME) {
    uint32_t local;
    if (address && ssa_local_index(s, e->integer, &local)) {
      s->memory_local[local] = true;
      s->address_exposed[local] = true;
    }
    return;
  }
  bool through = (e->kind == DYN_EXPR_FIELD && e->left < ir->expression_count && !dyn_type_is_pointer(ir->expressions[e->left].type)) ||
                 (e->kind == DYN_EXPR_INDEX && e->left < ir->expression_count &&
                  (dyn_type_is_array(ir->expressions[e->left].type) || dyn_type_is_simd(ir->expressions[e->left].type))) ||
                 (e->kind == DYN_EXPR_SLICE && e->left < ir->expression_count && dyn_type_is_array(ir->expressions[e->left].type));
  ssa_find_addresses(s, e->left, (address && through) || (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS) ||
                                 (e->kind == DYN_EXPR_SLICE && through), depth + 1);
  ssa_find_addresses(s, e->right, false, depth + 1);
  if (e->kind == DYN_EXPR_SLICE) ssa_find_addresses(s, (DynExprId)e->integer, false, depth + 1);
  if ((uint64_t)e->item_start + e->item_count > ir->item_count) { SSA_GIVE_UP(s); return; }
  for (uint32_t i = 0; i < e->item_count; ++i) ssa_find_addresses(s, ir->items[e->item_start + i].expression, false, depth + 1);
}
static void ssa_scan(Ssa *s, uint32_t start, uint32_t count, unsigned depth) {
  const DynIrProgram *ir = s->ir;
  if (depth > MAX_DEPTH || (uint64_t)start + count > ir->child_count) { SSA_GIVE_UP(s); return; }
  for (uint32_t i = 0; i < count && !s->unsupported; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) { SSA_GIVE_UP(s); return; }
    const DynIrStmt *st = &ir->statements[id];
    if (s->local_region_kind) {
      if (st->kind == DYN_STMT_ASSIGN) {
        uint64_t wlid = UINT64_MAX;
        if (st->target == DYN_NO_EXPR && st->local_id != UINT32_MAX) wlid = st->local_id;
        else if (st->target < ir->expression_count && ir->expressions[st->target].kind == DYN_EXPR_NAME)
          wlid = ir->expressions[st->target].integer;
        uint32_t wloc = 0;
        if (wlid != UINT64_MAX && ssa_local_index(s, wlid, &wloc)) s->local_region_kind[wloc] = 4;
      } else if (st->kind == DYN_STMT_EXPR && st->expression < ir->expression_count) {
        const DynIrExpr *ce = &ir->expressions[st->expression];
        if (ce->kind == DYN_EXPR_CALL && ce->integer < ir->function_count &&
            ce->item_count >= 5 && (uint64_t)ce->item_start + ce->item_count <= ir->item_count) {
          const DynIrFunction *cf = &ir->functions[ce->integer];
          uint8_t rk = 0;
          if (cf->foreign && cf->name) {
            if (!strcmp(cf->name, "dyn_region_init_buffer") && ce->item_count == 5) rk = 3;
            else if (!strcmp(cf->name, "dyn_region_init") && ce->item_count == 6) {
              DynExprId lim_e = ir->items[ce->item_start + 2].expression;
              rk = (lim_e < ir->expression_count && ir->expressions[lim_e].kind == DYN_EXPR_INT &&
                    ir->expressions[lim_e].integer == 0) ? 1 : 2;
            }
          }
          if (rk) {
            DynExprId a0 = ir->items[ce->item_start].expression;
            for (unsigned d = 0; d < 4 && a0 < ir->expression_count; ++d) {
              const DynIrExpr *ax = &ir->expressions[a0];
              if (ax->kind == DYN_EXPR_CAST || ax->kind == DYN_EXPR_CONVERT) { a0 = ax->left; continue; }
              break;
            }
            uint32_t rloc = 0;
            if (a0 < ir->expression_count && ir->expressions[a0].kind == DYN_EXPR_NAME &&
                ssa_local_index(s, ir->expressions[a0].integer, &rloc)) {
              if (s->local_region_kind[rloc] == 0) s->local_region_kind[rloc] = rk;
              else if (s->local_region_kind[rloc] != rk) s->local_region_kind[rloc] = 4;
            }
          }
        }
      }
    }
    bool pointer_loop = st->kind == DYN_STMT_FOR && st->for_pointer;
    ssa_find_addresses(s, st->expression, false, 0);
    ssa_find_addresses(s, st->target, pointer_loop, 0);
    ssa_scan(s, st->body_start, st->body_count, depth + 1);
    ssa_scan(s, st->else_start, st->else_count, depth + 1);
    /* Case arms too: an address taken in an arm once sent the whole
       function to the tree emitter, std's number parsing among them. */
    if ((uint64_t)st->case_arm_start + st->case_arm_count > ir->case_arm_count) { SSA_GIVE_UP(s); return; }
    for (uint32_t j = 0; j < st->case_arm_count && !s->unsupported; ++j) {
      const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + j];
      ssa_scan(s, arm->body_start, arm->body_count, depth + 1);
    }
  }
}
/* Builds the function. Parameters arrive first, as SO_PARAM values that the
   emitter moves out of the argument registers together. */
void ssa_align_locals(Ssa *s) {
  const DynIrProgram *ir = s->ir;
  const DynIrFunction *f = s->f;
  uint32_t stack_align = ssa_stack_align(s);
  for (uint32_t i = 0; i < f->local_count; ++i) {
    if (!s->memory_local[i]) continue;
    uint32_t size, alignment;
    if (!frame_layout(ir, ir->locals[f->local_start + i].type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    if (alignment > stack_align) {
      int32_t p = ssa_frame(s, s->local_offset[i]);
      int32_t q = ssa_emit(s, SO_ADD, SC_INT, p, ssa_const(s, alignment - 1, SC_INT), -1, 0, 0);
      s->alias[i] = ssa_emit(s, SO_AND, SC_INT, q, ssa_const(s, ~(uint64_t)(alignment - 1), SC_INT), -1, 0, 0);
    }
  }
}
bool ssa_wasm_agg(const DynIrProgram *ir, DynType t) {
  return dyn_type_is_struct(t) || dyn_type_is_array(t) ||
         dyn_type_is_slice(t) || t == DYN_TYPE_STRING || t == DYN_TYPE_ANY ||
         t == DYN_TYPE_I128 || t == DYN_TYPE_U128 || dyn_type_is_simd(t) ||
         (dyn_type_is_enum(t) && t - DYN_TYPE_ENUM_BASE < ir->enum_count &&
          ir->enums[t - DYN_TYPE_ENUM_BASE].has_payload);
}
DynType ssa_wasm_flat(const DynIrProgram *ir, DynType t) {
  for (unsigned depth = 0; depth < 64; ++depth) {
    if (dyn_type_is_struct(t) && t - DYN_TYPE_STRUCT_BASE < ir->struct_count) {
      const DynIrStruct *st = &ir->structs[t - DYN_TYPE_STRUCT_BASE];
      if (st->field_count == 1) { t = ir->fields[st->field_start].type; continue; }
    }
    if (dyn_type_is_array(t) && t - DYN_TYPE_ARRAY_BASE < ir->array_count &&
        ir->arrays[t - DYN_TYPE_ARRAY_BASE].length == 1) {
      t = ir->arrays[t - DYN_TYPE_ARRAY_BASE].element;
      continue;
    }
    break;
  }
  return ssa_wasm_agg(ir, t) ? DYN_TYPE_VOID : t;
}
bool ssa_wasm_sret(const DynIrProgram *ir, DynType t) {
  return ssa_wasm_agg(ir, t) && ssa_wasm_flat(ir, t) == DYN_TYPE_VOID;
}
static void ssa_wasm_parameters(Ssa *s) {
  const DynIrProgram *ir = s->ir;
  const DynIrFunction *f = s->f;
  size_t fn_idx = (size_t)(f - ir->functions);
  bool mv = s->ctx->wasm_fn_mv && fn_idx < ir->function_count && s->ctx->wasm_fn_mv[fn_idx];
  bool sret = !f->is_main && !mv && ssa_wasm_sret(ir, f->return_type);
  uint32_t wparam = 0;
  if (sret)
    s->return_param = ssa_emit(s, SO_PARAM, SC_INT, -1, -1, -1, wparam++, DYN_TYPE_RAWPTR);
  int32_t param_vals[512];
  if (f->param_count > 512) { SSA_GIVE_UP(s); return; }
  for (uint32_t j = 0; j < f->param_count && !s->unsupported && !s->failed; ++j) {
    DynType t = ir->params[f->param_start + j].type;
    DynType flat = ssa_wasm_flat(ir, t);
    if (!ssa_wasm_agg(ir, t)) {
      int32_t v = ssa_emit(s, SO_PARAM, ssa_class(t), -1, -1, -1, wparam++, t);
      if (!s->failed && v >= 0 && j < 64 && (f->nonnull_params >> j & 1) && dyn_type_is_pointer(t)) {
        uint32_t psz = 0, palign = 1;
        if (layout(ir, ir->pointers[t - DYN_TYPE_POINTER_BASE].pointee, &psz, &palign, 0)) {
          s->values[v].element_address = true;
          s->values[v].element_align = (uint8_t)ssa_low_zero_bits(palign, 6);
          ssa_set_deref_bytes(s, (uint32_t)v, psz);
        }
      }
      param_vals[j] = v;
    } else if (flat != DYN_TYPE_VOID) {
      param_vals[j] = ssa_emit(s, SO_PARAM, ssa_class(flat), -1, -1, -1, wparam++, flat);
    } else {
      param_vals[j] = ssa_emit(s, SO_PARAM, SC_INT, -1, -1, -1, wparam++, DYN_TYPE_RAWPTR);
    }
  }
  int32_t vptr = -1, vlen = -1;
  if (f->variadic) {
    vptr = ssa_emit(s, SO_PARAM, SC_INT, -1, -1, -1, wparam++, DYN_TYPE_RAWPTR);
    vlen = ssa_emit(s, SO_PARAM, SC_INT, -1, -1, -1, wparam++, DYN_TYPE_USIZE);
  }
  if (s->unsupported || s->failed) return;
  ssa_align_locals(s);
  if (s->unsupported || s->failed) return;
  for (uint32_t j = 0; j < f->param_count && !s->unsupported && !s->failed; ++j) {
    const DynIrParam *p = &ir->params[f->param_start + j];
    uint32_t local;
    if (!ssa_local_index(s, p->local_id, &local)) { SSA_GIVE_UP(s); return; }
    DynType t = p->type;
    DynType flat = ssa_wasm_flat(ir, t);
    if (!ssa_wasm_agg(ir, t)) {
      DynType st = storage_type(ir, t);
      unsigned bits = (dyn_type_is_pointer(st) || dyn_type_is_function(st) ||
                       st == DYN_TYPE_RAWPTR || st == DYN_TYPE_CSTR)
                        ? 32u : integer_bits(st);
      int32_t v = (!float_type(st) && bits < 32) ? ssa_normalize(s, param_vals[j], t) : param_vals[j];
      ssa_set_local(s, local, v, -1);
    } else if (flat != DYN_TYPE_VOID) {
      DynType st = storage_type(ir, flat);
      unsigned bits = (dyn_type_is_pointer(st) || dyn_type_is_function(st) ||
                       st == DYN_TYPE_RAWPTR || st == DYN_TYPE_CSTR)
                        ? 32u : integer_bits(st);
      int32_t v = (!float_type(st) && bits < 32) ? ssa_normalize(s, param_vals[j], flat) : param_vals[j];
      ssa_store_value(s, ssa_local_address(s, local), flat, v, -1);
    } else if (pair_value(t)) {
      int32_t sec = -1;
      int32_t first = ssa_load_value(s, param_vals[j], t, &sec);
      ssa_set_local(s, local, first, sec);
    } else {
      s->alias[local] = param_vals[j];
    }
  }
  if (f->variadic) {
    uint32_t vlocal;
    if (!ssa_local_index(s, f->variadic_local_id, &vlocal)) { SSA_GIVE_UP(s); return; }
    ssa_set_local(s, vlocal, vptr, vlen);
  }
}
void ssa_build(Ssa *s) {
  if ((s->ctx->rv32 || s->ctx->t32) && !ssa32_signature(s)) { SSA_GIVE_UP(s); return; }
  const DynIrProgram *ir = s->ir;
  const DynIrFunction *f = s->f;
  uint32_t locals = f->local_count ? f->local_count : 1;
  s->memory_local = ssa_keep_zero(s, locals * sizeof(bool));
  s->address_exposed = ssa_keep_zero(s, locals * sizeof(bool));
  s->local_region_kind = ssa_keep_zero(s, locals * sizeof(uint8_t));
  s->local_offset = ssa_keep_zero(s, locals * sizeof(uint32_t));
  s->alias = ssa_keep(s, locals * sizeof(int32_t));
  if (!s->memory_local || !s->address_exposed || !s->local_region_kind || !s->local_offset || !s->alias) { ssa_out_of_memory(s); return; }
  if (s->ctx->dwarf) {
    s->scope_low = ssa_keep_zero(s, locals * sizeof(uint32_t));
    s->scope_high = ssa_keep_zero(s, locals * sizeof(uint32_t));
    s->scope_unroll = ssa_keep_zero(s, locals * sizeof(uint32_t));
    if (!s->scope_low || !s->scope_high || !s->scope_unroll) { ssa_out_of_memory(s); return; }
  }
  for (uint32_t i = 0; i < locals; ++i) s->alias[i] = -1;
  s->variable_count = 2 * f->local_count;
  s->return_slot = UINT32_MAX;
  s->return_param = -1;
  for (uint32_t i = 0; i < f->local_count; ++i) {
    DynType type = ir->locals[f->local_start + i].type;
    if (!value_type(ir, type)) s->memory_local[i] = true;
    if (ssa_type_disables_tbaa(ir, type)) s->has_ptr_cast = true;
    if (type == DYN_TYPE_VOID) { SSA_GIVE_UP(s); return; }
  }
  ssa_scan(s, f->body_start, f->body_count, 0);
  if (s->unsupported) return;
  for (uint32_t i = 0; i < f->local_count; ++i) {
    if (s->memory_local[i] || s->local_region_kind[i] == 4) s->local_region_kind[i] = 0;
  }
  if (be_unix_stack_hardening(s->ctx) && !s->ctx->runtime_support && !f->asm_only) {
    for (uint32_t i = 0; i < f->local_count; ++i) {
      if (s->address_exposed[i] || type_has_array(ir, ir->locals[f->local_start + i].type, 0)) {
        s->has_canary = true;
        break;
      }
    }
  }
  if (s->has_canary) s->canary_offset = ssa_reserve(s, 8, 8);
  /* Debug builds keep every local in its frame slot, where the debugger's
     variable records find it at each statement. */
  if (s->ctx->debug_mode)
    for (uint32_t i = 0; i < f->local_count; ++i) s->memory_local[i] = true;
  uint32_t stack_align = ssa_stack_align(s);
  for (uint32_t i = 0; i < f->local_count; ++i) {
    if (!s->memory_local[i]) continue;
    uint32_t size, alignment;
    if (!frame_layout(ir, ir->locals[f->local_start + i].type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
    uint32_t sz = size ? size : 1;
    if (alignment > stack_align) {
      if (sz > MAX_AGGREGATE || alignment - 1 > MAX_AGGREGATE - sz) { SSA_GIVE_UP(s); return; }
      s->local_offset[i] = ssa_reserve(s, sz + alignment - 1, stack_align);
    } else {
      s->local_offset[i] = ssa_reserve(s, sz, alignment);
    }
  }
  uint32_t entry = ssa_block(s);
  if (s->failed) return;
  s->blocks[entry].sealed = true;
  s->current = entry;
  BackendContext *ctx = s->ctx;
  if (ctx->wasm) {
    ssa_wasm_parameters(s);
    if (s->unsupported || s->failed) return;
  } else if (ctx->rv32 || ctx->t32) {
    ssa32_parameters(s);
    if (s->unsupported || s->failed) return;
  } else {
  bool sret = abi_memory(ctx, ir, f->return_type);
  /* Arrays and payload enums return through memory, or on x86-64 System V
     leaf by leaf in registers; ssa_struct_parts takes the register cases
     that fit RAX/RDX and XMM0/XMM1. */
  if (raw_aggregate(ir, f->return_type) && !sret) {
    SsaPart result_parts[4]; unsigned result_count;
    if (!ssa_struct_parts(s, f->return_type, result_parts, &result_count)) { SSA_GIVE_UP(s); return; }
    for (unsigned i = 0; i < result_count; ++i)
      if (result_parts[i].aux >= X_X87 && !s->x87_offset) s->x87_offset = ssa_reserve(s, 16, 16);
  }
  unsigned gp = sret && !ctx->a64 ? 1 : 0, fp = 0;
  uint32_t stack = ctx->win64 ? 32 : 0; /* Microsoft x64: the 32-byte home area precedes stack arguments */
  /* Pass 1: every register parameter as an SO_PARAM value. */
  typedef struct { int32_t value; AbiPart part; } Incoming;
  Incoming incoming[512]; unsigned count = 0, firsts[514];
  int32_t result_pointer = sret ? ssa_emit(s, SO_PARAM, SC_INT, -1, -1, -1, ctx->a64 ? SSA_RESULT_POINTER : 0, 0) : -1;
  for (uint32_t i = 0; i < f->param_count + (unsigned)f->variadic && !s->unsupported; ++i) {
    DynType type = i < f->param_count ? ir->params[f->param_start + i].type : f->variadic_type;
    AbiPart parts[512]; unsigned n; bool by_pointer;
    if (!abi_assign(ctx, ir, type, &gp, &fp, parts, &n, 512, &by_pointer) ||
        count + n > 512 || i >= 512) { SSA_GIVE_UP(s); return; }
    if (by_pointer) parts[0].leaf = DYN_TYPE_RAWPTR; /* marks the copy-from pointer */
    firsts[i] = count;
    for (unsigned k = 0; k < n; ++k) {
      AbiPart part = parts[k];
      int32_t v = -1;
      if (part.cls >= 0) {
        uint8_t cls = part.cls >= 8 ? (part.leaf == DYN_TYPE_F32 || (aggregate(ir, type) && part.size == 4) ? SC_F32 : SC_F64) : SC_INT;
        if (part.cls >= 8 && !aggregate(ir, type)) cls = ssa_class(type);
        v = ssa_emit(s, SO_PARAM, cls, -1, -1, -1, part.cls, 0);
        if (!s->failed && v >= 0 && i < 64 && (f->nonnull_params >> i & 1) &&
            n == 1 && dyn_type_is_pointer(type)) {
          uint32_t psz = 0, palign = 1;
          if (layout(ir, ir->pointers[type - DYN_TYPE_POINTER_BASE].pointee, &psz, &palign, 0)) {
            s->values[v].element_address = true;
            s->values[v].element_align = (uint8_t)ssa_low_zero_bits(palign, 6);
            ssa_set_deref_bytes(s, (uint32_t)v, psz);
          }
        }
      } else if (ctx->a64) stack_slot(ctx, &part, &stack);
      else { part.stack = stack; stack += 8; }
      incoming[count++] = (Incoming){v, part};
    }
  }
  if (s->unsupported || s->failed) return;
  firsts[f->param_count + (unsigned)f->variadic] = count;
  if (sret) {
    s->return_slot = ssa_reserve(s, 8, 8);
    s->return_param = result_pointer;
    ssa_store(s, ssa_frame(s, s->return_slot), -1, 1, 0, SSA_MEM(64, 0, 0), result_pointer);
  }
  /* Emit over-aligned local base addresses after all SO_PARAM captures so
     alignment arithmetic cannot clobber incoming argument registers. */
  ssa_align_locals(s);
  if (s->unsupported || s->failed) return;
  /* Pass 2: values into variables or frame memory. */
  unsigned next = 0;
  for (uint32_t i = 0; i < f->param_count + (unsigned)f->variadic && !s->unsupported; ++i) {
    DynIrParam packed = {.type = f->variadic_type, .local_id = f->variadic_local_id};
    const DynIrParam *p = i < f->param_count ? &ir->params[f->param_start + i] : &packed;
    uint32_t local;
    if (!ssa_local_index(s, p->local_id, &local)) return;
    unsigned n = pair_value(p->type) ? 2 : 1;
    if (aggregate(ir, p->type)) {
      uint32_t size, alignment;
      if (!layout(ir, p->type, &size, &alignment, 0)) { SSA_GIVE_UP(s); return; }
      n = firsts[i + 1] - firsts[i];
      int32_t address = ssa_local_address(s, local);
      if (n == 1 && incoming[next].part.leaf == DYN_TYPE_RAWPTR) {
        /* Passed as a pointer to the caller's copy, which belongs to this
           call: outside debug builds the parameter lives there. */
        int32_t pointer = incoming[next].part.cls >= 0 ? incoming[next].value
                          : ssa_load(s, ssa_frame(s, 16 + incoming[next].part.stack), -1, 1, 0, SSA_MEM(64, 0, 0));
        if (!ctx->debug_mode && alignment <= stack_align) s->alias[local] = pointer;
        else ssa_emit(s, SO_COPYMEM, SC_NONE, address, pointer, -1, size, 1);
        next += 1;
        continue;
      }
      /* Memory class on the stack: the incoming area belongs to this call,
         so outside debug builds the parameter lives there. */
      bool in_place = !ctx->debug_mode && !ctx->a64 && n > 0 && alignment <= 8;
      for (unsigned k = 0; k < n && in_place; ++k) {
        const Incoming *in = &incoming[next + k];
        in_place = in->part.cls < 0 && in->part.stack == incoming[next].part.stack + in->part.offset;
      }
      if (in_place) {
        s->alias[local] = ssa_frame(s, 16 + incoming[next].part.stack);
        next += n;
        continue;
      }
      for (unsigned k = 0; k < n; ++k) {
        Incoming *in = &incoming[next + k];
        int32_t v = in->value;
        if (in->part.cls < 0) v = ssa_load(s, ssa_frame(s, 16 + in->part.stack), -1, 1, 0, SSA_MEM(64, 0, 0));
        if (in->part.cls >= 8) ssa_store(s, address, -1, 1, in->part.offset, SSA_MEM(in->part.size == 4 ? 32 : 64, 0, 1), v);
        else ssa_store_bytes(s, address, in->part.offset, in->part.size, v);
      }
      next += n;
      continue;
    }
    int32_t values[2] = {-1, -1};
    for (unsigned k = 0; k < n; ++k) {
      Incoming *in = &incoming[next + k];
      values[k] = in->part.cls >= 0 ? in->value
                  : ssa_load(s, ssa_frame(s, 16 + in->part.stack), -1, 1, 0,
                             pair_value(p->type) ? SSA_MEM(64, 0, 0) : ssa_memory_type(ir, p->type));
    }
    next += n;
    if (float_type(p->type) && incoming[next - n].part.cls >= 0 && incoming[next - n].part.cls < 8)
      values[0] = ssa_emit(s, SO_BITS, ssa_class(p->type), values[0], -1, -1, 0, 0);
    if (scalar(ir, p->type)) values[0] = ssa_normalize(s, values[0], p->type);
    ssa_set_local(s, local, values[0], values[1]);
  }
  if (next != count) { SSA_GIVE_UP(s); return; }
  }
  if (ctx->trace_table && (f->is_main || (size_t)(f - ir->functions) == ctx->entry_function)) {
    /* dyn_trace_start(&header), before global initializers can panic, in
       main or the board's export fn entry, as the tree emitter does; the
       emitter supplies the argument. */
    ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, 1, 1);
    s->calls = true;
  }
  if ((f->is_main || (size_t)(f - ir->functions) == ctx->entry_function) && ctx->initializer_symbol) {
    int32_t call = ssa_emit(s, SO_CALL, SC_NONE, -1, -1, -1, ctx->initializer_symbol, 0);
    (void)call;
    s->calls = true;
  }
  if (ctx->profile_entry) ssa_profile_count(s, ctx->profile_entry[f - ir->functions]);
  /* Self tail calls: the body starts in a block of its own, sealed once
     every jump back into it is known. */
  if (!ctx->debug_mode && !ctx->dwarf && !ctx->rv32 && !ctx->t32 && f->body_count && !f->is_main) {
    uint32_t last = ir->children[f->body_start + f->body_count - 1];
    if (f->return_type == DYN_TYPE_VOID && last < ir->statement_count && ir->statements[last].kind == DYN_STMT_EXPR &&
        ssa_self_call(s, ir->statements[last].expression))
      s->tail_last = last + 1;
    if (s->tail_last || ssa_find_tail(s, f->body_start, f->body_count, 0)) {
      uint32_t entry = ssa_block(s);
      if (s->failed) return;
      ssa_jump(s, entry);
      s->current = entry;
      s->tail_entry = entry + 1;
    }
  }
  ssa_statements(s, f->body_start, f->body_count, 0);
  if (s->current != UINT32_MAX) {
    if (f->return_type != DYN_TYPE_VOID && !f->is_main) { SSA_GIVE_UP(s); return; }
    ssa_return_value(s, -1, -1);
  }
  if (s->tail_entry) ssa_seal(s, s->tail_entry - 1);
  s->build_value_count = s->value_count;
}

