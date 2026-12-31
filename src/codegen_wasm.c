/* Independent checked-IR to WebAssembly object emission.
 * Scalars live in typed Wasm locals; aggregate values use stack-frame storage.
 * Every aggregate call argument is snapshotted when evaluated, before later
 * arguments can mutate its source. Frames and relocation immediates are patched
 * after lowering, so neither temporary counts nor frame sizes require a
 * prepass. The object uses the standard linking v2 and reloc.CODE conventions.
 */
#include "codegen_wasm_internal.h"
#include "backend/wasm_ssa.h"
#undef malloc
#undef calloc
#undef realloc
#undef free
#undef strdup
/* Allocation lifetime is one emission. A local recovery boundary prevents an
 * exhausted compiler heap from publishing a partial object or aborting the
 * process; the registry also releases allocations on the exceptional path. */
typedef struct WAllocation {
  void *pointer;
  struct WAllocation *next;
} WAllocation;
typedef struct WHeap {
  jmp_buf failure;
  WAllocation *allocations;
  struct WHeap *previous;
} WHeap;
static DYN_THREAD_LOCAL WHeap *wasm_heap;
void wasm_cg_allocation_failure(void) { longjmp(wasm_heap->failure, 1); }
void *wasm_cg_allocate(size_t n) {
  void *p = malloc(n ? n : 1);
  WAllocation *a = p ? malloc(sizeof(*a)) : NULL;
  if (!a) {
    free(p);
    wasm_cg_allocation_failure();
  }
  a->pointer = p;
  a->next = wasm_heap->allocations;
  wasm_heap->allocations = a;
  return p;
}
void *wasm_cg_calloc(size_t n, size_t size) {
  if (size && n > SIZE_MAX / size)
    wasm_cg_allocation_failure();
  size_t bytes = n * size;
  void *p = wasm_cg_allocate(bytes);
  memset(p, 0, bytes);
  return p;
}
void *wasm_cg_reallocate(void *old, size_t n) {
  if (!old)
    return wasm_cg_allocate(n);
  for (WAllocation *a = wasm_heap->allocations; a; a = a->next)
    if (a->pointer == old) {
      void *p = realloc(old, n ? n : 1);
      if (!p)
        wasm_cg_allocation_failure();
      a->pointer = p;
      return p;
    }
  wasm_cg_allocation_failure();
  return NULL;
}
void wasm_cg_free(void *p) {
  if (!p)
    return;
  WAllocation **at = &wasm_heap->allocations;
  while (*at && (*at)->pointer != p)
    at = &(*at)->next;
  if (*at) {
    WAllocation *a = *at;
    *at = a->next;
    free(a->pointer);
    free(a);
  }
}
char *wasm_cg_strdup(const char *s) {
  size_t n = strlen(s) + 1;
  char *p = wasm_cg_allocate(n);
  memcpy(p, s, n);
  return p;
}
static WHeap *wasm_heap_new(void) { return calloc(1, sizeof(WHeap)); }
static void wasm_heap_destroy(WHeap *h) {
  while (h->allocations) {
    WAllocation *a = h->allocations;
    h->allocations = a->next;
    free(a->pointer);
    free(a);
  }
  free(h);
}
#define malloc wasm_cg_allocate
#define calloc wasm_cg_calloc
#define realloc wasm_cg_reallocate
#define free wasm_cg_free
#define strdup wasm_cg_strdup

static void wb(WB *b, unsigned v) {
  if (b->n == b->cap) {
    if (b->cap > SIZE_MAX / 2)
      wasm_cg_allocation_failure();
    b->cap = b->cap ? b->cap * 2 : 128;
    b->p = realloc(b->p, b->cap);
    if (!b->p)
      wasm_cg_allocation_failure();
  }
  b->p[b->n++] = (unsigned char)v;
}
static void wu(WB *b, uint64_t v) {
  do {
    unsigned c = v & 127;
    v >>= 7;
    wb(b, c | (v ? 128 : 0));
  } while (v);
}
static void ws(WB *b, int64_t v) {
  bool more;
  do {
    unsigned c = v & 127;
    v >>= 7;
    more = !((v == 0 && !(c & 64)) || (v == -1 && (c & 64)));
    wb(b, c | (more ? 128 : 0));
  } while (more);
}
void wasm_cg_wn(WB *b, const void *p, size_t n) {
  const unsigned char *s = p;
  for (size_t i = 0; i < n; i++)
    wb(b, s[i]);
}
static void wstr(WB *b, const char *s) {
  wu(b, strlen(s));
  wasm_cg_wn(b, s, strlen(s));
}
static void wp(WB *b, uint32_t v) {
  for (int i = 0; i < 4; i++) {
    wb(b, (v & 127) | 128);
    v >>= 7;
  }
  wb(b, v & 15);
}
static void wsec(WB *b, unsigned id, WB *s) {
  wb(b, id);
  wu(b, s->n);
  wasm_cg_wn(b, s->p, s->n);
  free(s->p);
  *s = (WB){0};
}
static void wradd(WRs *r, WR x) {
  if (r->n == r->cap) {
    if (r->cap > SIZE_MAX / (2 * sizeof(*r->p)))
      wasm_cg_allocation_failure();
    r->cap = r->cap ? r->cap * 2 : 64;
    r->p = realloc(r->p, r->cap * sizeof(*r->p));
    if (!r->p)
      wasm_cg_allocation_failure();
  }
  r->p[r->n++] = x;
}
static unsigned wal(unsigned n, unsigned a) { return (n + a - 1) & ~(a - 1); }
static bool wen(DynType t) {
  return t >= DYN_TYPE_ENUM_BASE && t < DYN_TYPE_POINTER_BASE;
}
static bool wst(DynType t) {
  return t >= DYN_TYPE_STRUCT_BASE && t < DYN_TYPE_ENUM_BASE;
}
static bool war(DynType t) {
  return t >= DYN_TYPE_ARRAY_BASE && t < DYN_TYPE_SLICE_BASE;
}
static bool wsl(DynType t) {
  return t == DYN_TYPE_STRING ||
         (t >= DYN_TYPE_SLICE_BASE && t < DYN_TYPE_FN_BASE);
}
static bool wptr(DynType t) {
  return t >= DYN_TYPE_POINTER_BASE && t < DYN_TYPE_ARRAY_BASE;
}
DynType wasm_cg_wtag(WG *g, DynType t) {
  return wen(t) ? g->ir->enums[t - DYN_TYPE_ENUM_BASE].tag_type : t;
}
bool wasm_cg_wsign(DynType t) {
  return t == DYN_TYPE_I8 || t == DYN_TYPE_I16 || t == DYN_TYPE_I32 ||
         t == DYN_TYPE_I64 || t == DYN_TYPE_ISIZE || t == DYN_TYPE_I128;
}
static unsigned wsize(WG *, DynType);
static unsigned wa(WG *, DynType);
static unsigned wfield(WG *g, DynType t, unsigned f) {
  if (wsl(t))
    return f * 4;
  if (t == DYN_TYPE_ANY)
    return f ? 8 : 0;
  DynIrStruct *s = &g->ir->structs[t - DYN_TYPE_STRUCT_BASE];
  if (s->is_union)
    return 0;
  return g->ir->fields[s->field_start + f].offset;
}
static unsigned wa(WG *g, DynType t) {
  if (wst(t)) {
    DynIrStruct *s = &g->ir->structs[t - DYN_TYPE_STRUCT_BASE];
    unsigned a = 1;
    if (!s->packed) {
      for (unsigned i = 0; i < s->field_count; i++) {
        unsigned x = wa(g, g->ir->fields[s->field_start + i].type);
        if (x > a)
          a = x;
      }
    }
    if (s->alignment > a)
      a = (unsigned)s->alignment;
    return a;
  }
  if (wen(t)) {
    DynIrEnum *e = &g->ir->enums[t - DYN_TYPE_ENUM_BASE];
    unsigned a = wa(g, e->tag_type);
    for (unsigned i = 0; i < e->variant_count; i++) {
      unsigned x = wa(g, g->ir->variants[e->variant_start + i].payload_type);
      if (x > a)
        a = x;
    }
    return a;
  }
  if (war(t))
    return wa(g, g->ir->arrays[t - DYN_TYPE_ARRAY_BASE].element);
  if (t == DYN_TYPE_I128 || t == DYN_TYPE_U128)
    return 16;
  if (dyn_type_is_simd(t))
    return dyn_simd_align(t);
  if (t == DYN_TYPE_I64 || t == DYN_TYPE_U64 || t == DYN_TYPE_F64 ||
      t == DYN_TYPE_ANY)
    return 8;
  if (t == DYN_TYPE_BOOL || t == DYN_TYPE_I8 || t == DYN_TYPE_U8 ||
      t == DYN_TYPE_VOID)
    return 1;
  if (t == DYN_TYPE_I16 || t == DYN_TYPE_U16)
    return 2;
  return 4;
}
static unsigned wpayload(WG *g, DynType t) {
  DynIrEnum *e = &g->ir->enums[t - DYN_TYPE_ENUM_BASE];
  unsigned a = 1;
  for (unsigned i = 0; i < e->variant_count; i++) {
    unsigned x = wa(g, g->ir->variants[e->variant_start + i].payload_type);
    if (x > a)
      a = x;
  }
  return wal(wsize(g, e->tag_type), a);
}
static unsigned wsize(WG *g, DynType t) {
  if (t == DYN_TYPE_VOID)
    return 0;
  if (wst(t)) {
    DynIrStruct *s = &g->ir->structs[t - DYN_TYPE_STRUCT_BASE];
    if (!s->field_count)
      return s->alignment > 1 ? (unsigned)s->alignment : 0;
    return (unsigned)s->size;
  }
  if (wen(t)) {
    DynIrEnum *e = &g->ir->enums[t - DYN_TYPE_ENUM_BASE];
    if (!e->has_payload)
      return wsize(g, e->tag_type);
    unsigned n = 0;
    for (unsigned i = 0; i < e->variant_count; i++) {
      unsigned x = wsize(g, g->ir->variants[e->variant_start + i].payload_type);
      if (x > n)
        n = x;
    }
    return wal(wpayload(g, t) + n, wa(g, t));
  }
  if (war(t)) {
    DynIrArray *a = &g->ir->arrays[t - DYN_TYPE_ARRAY_BASE];
    uint64_t n = (uint64_t)wsize(g, a->element) * a->length;
    if (n > UINT32_MAX) {
      g->failed = true;
      return 0;
    }
    return (unsigned)n;
  }
  if (wsl(t))
    return 8;
  if (t == DYN_TYPE_ANY || t == DYN_TYPE_I128 || t == DYN_TYPE_U128)
    return 16;
  if (dyn_type_is_simd(t))
    return dyn_simd_align(t);
  return wa(g, t);
}
static bool wagg(WG *g, DynType t) {
  return wst(t) || war(t) || wsl(t) || t == DYN_TYPE_ANY ||
         t == DYN_TYPE_I128 || t == DYN_TYPE_U128 || dyn_type_is_simd(t) ||
         (wen(t) && g->ir->enums[t - DYN_TYPE_ENUM_BASE].has_payload);
}
unsigned wasm_cg_wvt(WG *g, DynType t) {
  t = wasm_cg_wtag(g, t);
  return t == DYN_TYPE_I64 || t == DYN_TYPE_U64 ? 0x7e
         : t == DYN_TYPE_F32                    ? 0x7d
         : t == DYN_TYPE_F64                    ? 0x7c
                                                : 0x7f;
}
static DynType wflat(WG *g, DynType t) {
  if (wst(t)) {
    DynIrStruct *s = &g->ir->structs[t - DYN_TYPE_STRUCT_BASE];
    if (s->field_count == 1)
      return wflat(g, g->ir->fields[s->field_start].type);
  }
  if (war(t) && g->ir->arrays[t - DYN_TYPE_ARRAY_BASE].length == 1)
    return wflat(g, g->ir->arrays[t - DYN_TYPE_ARRAY_BASE].element);
  return wagg(g, t) ? DYN_TYPE_VOID : t;
}
void wasm_cg_op(WG *g, unsigned c) { wb(&g->body, c); }
void wasm_cg_get(WG *g, unsigned n) {
  wasm_cg_op(g, 0x20);
  wu(&g->body, n);
}
void wasm_cg_set(WG *g, unsigned n) {
  wasm_cg_op(g, 0x21);
  wu(&g->body, n);
}
unsigned wasm_cg_tmp(WG *g, unsigned vt) {
  /* Aggregate initializer scopes can release completed element temporaries.
     Keep the physical declarations at their high-water mark and reuse only a
     matching value type above the current live prefix. Outer expression values
     stay below the cursor; stack-slot backing is never rewound here. */
  size_t at = g->temp_cursor;
  while (at < g->localtypes.n && g->localtypes.p[at] != vt)
    ++at;
  if (at == g->localtypes.n)
    wb(&g->localtypes, vt);
  g->temp_cursor = at + 1;
  return g->param_count + (unsigned)at;
}
unsigned wasm_cg_save(WG *g, unsigned vt) {
  unsigned n = wasm_cg_tmp(g, vt);
  wasm_cg_set(g, n);
  return n;
}
void wasm_cg_icon(WG *g, uint64_t v, unsigned vt) {
  wasm_cg_op(g, vt == 0x7e ? 0x42 : 0x41);
  ws(&g->body, vt == 0x7e ? (int64_t)v : (int32_t)(uint32_t)v);
}
unsigned wasm_cg_constant(WG *g, uint64_t v, unsigned vt) {
  wasm_cg_icon(g, v, vt);
  return wasm_cg_save(g, vt);
}
static void reloc(WG *g, unsigned kind, unsigned sym, int add) {
  wradd(&g->bodyrelocs, (WR){kind, (uint32_t)g->body.n, sym, add});
  wp(&g->body, 0);
}
static unsigned symaddr(WG *g, unsigned s) {
  wasm_cg_op(g, 0x41);
  reloc(g, 4, s, 0);
  return wasm_cg_save(g, 0x7f);
}
unsigned wasm_cg_offset(WG *g, unsigned p, unsigned n) {
  if (!n)
    return p;
  wasm_cg_get(g, p);
  wasm_cg_icon(g, n, 0x7f);
  wasm_cg_op(g, 0x6a);
  return wasm_cg_save(g, 0x7f);
}
static unsigned frame_reserve(WG *g, unsigned n, unsigned a) {
  g->base_used = true;
  uint64_t off = ((uint64_t)g->frame + a - 1) & ~((uint64_t)a - 1);
  if (off + n > INT32_MAX - 16) {
    if (!g->failed)
      fprintf(stderr, "error: Wasm stack frame exceeds addressable size\n");
    g->failed = true;
    return 0;
  }
  g->frame = (unsigned)(off + n);
  return (unsigned)off;
}
unsigned wasm_cg_slot(WG *g, unsigned n, unsigned a) {
  if (a <= 16)
    return wasm_cg_offset(g, g->base, frame_reserve(g, n, a));
  unsigned raw = wasm_cg_offset(g, g->base, frame_reserve(g, n + a - 1, 16));
  wasm_cg_get(g, raw);
  wasm_cg_icon(g, a - 1, 0x7f);
  wasm_cg_op(g, 0x6a); /* i32.add */
  wasm_cg_icon(g, (uint64_t)(uint32_t)~(a - 1), 0x7f);
  wasm_cg_op(g, 0x71); /* i32.and */
  return wasm_cg_save(g, 0x7f);
}
static void loadop(WG *g, DynType t) {
  t = wasm_cg_wtag(g, t);
  unsigned c = t == DYN_TYPE_I8                           ? 0x2c
               : (t == DYN_TYPE_U8 || t == DYN_TYPE_BOOL) ? 0x2d
               : t == DYN_TYPE_I16                        ? 0x2e
               : t == DYN_TYPE_U16 ? 0x2f
               : t == DYN_TYPE_F32                        ? 0x2a
               : t == DYN_TYPE_F64                        ? 0x2b
               : wasm_cg_wvt(g, t) == 0x7e                        ? 0x29
                                                          : 0x28;
  wasm_cg_op(g, c);
  wu(&g->body, 0);
  wu(&g->body, 0);
}
unsigned wasm_cg_load(WG *g, unsigned p, DynType t) {
  if (wagg(g, t))
    return p;
  wasm_cg_get(g, p);
  loadop(g, t);
  return wasm_cg_save(g, wasm_cg_wvt(g, t));
}
static unsigned expr(WG *, DynExprId);
static unsigned address(WG *, DynExprId);
static void pointer_check(WG *, unsigned, DynType);
void wasm_cg_store(WG *g, unsigned p, unsigned v, DynType t) {
  wasm_cg_get(g, p);
  wasm_cg_get(g, v);
  if (wagg(g, t)) {
    wasm_cg_icon(g, wsize(g, t), 0x7f);
    wasm_cg_op(g, 0xfc);
    wu(&g->body, 10);
    wasm_cg_op(g, 0);
    wasm_cg_op(g, 0);
    return;
  }
  t = wasm_cg_wtag(g, t);
  unsigned c = t == DYN_TYPE_I8 || t == DYN_TYPE_U8 || t == DYN_TYPE_BOOL ? 0x3a
               : t == DYN_TYPE_I16 || t == DYN_TYPE_U16 ? 0x3b
               : t == DYN_TYPE_F32                                        ? 0x38
               : t == DYN_TYPE_F64                                        ? 0x39
               : wasm_cg_wvt(g, t) == 0x7e ? 0x37
                                   : 0x36;
  wasm_cg_op(g, c);
  wu(&g->body, 0);
  wu(&g->body, 0);
}
static void zero(WG *g, unsigned p, unsigned n) {
  wasm_cg_get(g, p);
  wasm_cg_icon(g, 0, 0x7f);
  wasm_cg_icon(g, n, 0x7f);
  wasm_cg_op(g, 0xfc);
  wu(&g->body, 11);
  wasm_cg_op(g, 0);
}
void wasm_cg_begin(WG *g, unsigned c, unsigned type) {
  wasm_cg_op(g, c);
  wasm_cg_op(g, type);
  g->depth++;
}
void wasm_cg_end(WG *g) {
  wasm_cg_op(g, 0x0b);
  g->depth--;
}
static void defers(WG *, size_t);
void wasm_cg_guard(WG *g) {
  wasm_cg_op(g, 0x45);
  wasm_cg_begin(g, 4, 0x40);
  /* A failed check traps without running defers, as a panic does. */
  wasm_cg_op(g, 0);
  wasm_cg_end(g);
}
void wasm_cg_branch(WG *g, unsigned depth, bool cond) {
  if (depth >= g->depth) {
    fprintf(stderr, "error: invalid Wasm branch in %s: target %u at depth %u\n", g->function ? g->function->name : "initializer", depth, g->depth);
    g->failed = true;
    return;
  }
  wasm_cg_op(g, cond ? 0x0d : 0x0c);
  wu(&g->body, g->depth - depth - 1);
}
static unsigned expr(WG *, DynExprId);
static unsigned address(WG *, DynExprId);
static void block(WG *, unsigned, unsigned);
static unsigned usize(WG *g, DynExprId id) {
  unsigned v = expr(g, id);
  if (wasm_cg_wvt(g, g->ir->expressions[id].type) == 0x7e) {
    wasm_cg_get(g, v);
    wasm_cg_icon(g, UINT32_MAX, 0x7e);
    wasm_cg_op(g, 0x58);
    wasm_cg_guard(g);
    wasm_cg_get(g, v);
    wasm_cg_op(g, 0xa7);
    return wasm_cg_save(g, 0x7f);
  }
  return v;
}
static void pointer_check(WG *g, unsigned p, DynType t) {
  wasm_cg_get(g, p);
  wasm_cg_guard(g);
  unsigned a = wa(g, t);
  if (a > 1) {
    wasm_cg_get(g, p);
    wasm_cg_icon(g, a - 1, 0x7f);
    wasm_cg_op(g, 0x71);
    wasm_cg_op(g, 0x45);
    wasm_cg_guard(g);
  }
}
static unsigned address(WG *g, DynExprId id) {
  const DynIrExpr *e = &g->ir->expressions[id];
  if (e->kind == DYN_EXPR_NAME)
    return g->localalias[e->integer] != UINT32_MAX
               ? g->localalias[e->integer]
               : wasm_cg_offset(g, g->base, g->localoffset[e->integer]);
  if (e->kind == DYN_EXPR_GLOBAL)
    return symaddr(g, g->global_symbol[e->integer]);
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF) {
    unsigned p = expr(g, e->left);
    pointer_check(g, p, e->type);
    return p;
  }
  if (e->kind == DYN_EXPR_FIELD) {
    DynType t = g->ir->expressions[e->left].type;
    unsigned p = expr(g, e->left);
    if (wptr(t)) {
      t = g->ir->pointers[t - DYN_TYPE_POINTER_BASE].pointee;
      pointer_check(g, p, t);
    }
    return wasm_cg_offset(g, p, wfield(g, t, (unsigned)e->integer));
  }
  if (e->kind == DYN_EXPR_INDEX) {
    unsigned ix = usize(g, e->right), p = expr(g, e->left), n;
    DynType t = g->ir->expressions[e->left].type;
    if (war(t))
      n = wasm_cg_constant(g, g->ir->arrays[t - DYN_TYPE_ARRAY_BASE].length, 0x7f);
    else if (dyn_type_is_simd(t))
      n = wasm_cg_constant(g, dyn_simd_lanes(t), 0x7f);
    else {
      n = wasm_cg_load(g, wasm_cg_offset(g, p, 4), DYN_TYPE_U32);
      p = wasm_cg_load(g, p, DYN_TYPE_RAWPTR);
    }
    if (!e->boolean) {
      wasm_cg_get(g, ix);
      wasm_cg_get(g, n);
      wasm_cg_op(g, 0x49);
      wasm_cg_guard(g);
    }
    wasm_cg_get(g, ix);
    wasm_cg_icon(g, wsize(g, e->type), 0x7f);
    wasm_cg_op(g, 0x6c);
    wasm_cg_get(g, p);
    wasm_cg_op(g, 0x6a);
    return wasm_cg_save(g, 0x7f);
  }
  /* &T{...}: a struct literal evaluates into its own frame slot. */
  if (e->kind == DYN_EXPR_STRUCT)
    return expr(g, id);
  g->failed = true;
  return wasm_cg_constant(g, 0, 0x7f);
}
unsigned wasm_cg_normalize(WG *g, unsigned v, DynType t) {
  t = wasm_cg_wtag(g, t);
  unsigned bits = wsize(g, t) * 8;
  if (bits < 32) {
    wasm_cg_get(g, v);
    if (wasm_cg_wsign(t)) {
      wasm_cg_icon(g, 32 - bits, 0x7f);
      wasm_cg_op(g, 0x74);
      wasm_cg_icon(g, 32 - bits, 0x7f);
      wasm_cg_op(g, 0x75);
    } else {
      wasm_cg_icon(g, (1u << bits) - 1, 0x7f);
      wasm_cg_op(g, 0x71);
    }
    return wasm_cg_save(g, 0x7f);
  }
  return v;
}
/* Exact fmod reduction: multiplying/dividing the divisor by powers of two
 * preserves its significand. Each subtraction is between nearby values and
 * exact (Sterbenz's lemma), including subnormal operands. */
unsigned wasm_cg_float_constant(WG *g, double value, unsigned vt) {
  wasm_cg_op(g, vt == 0x7d ? 0x43 : 0x44);
  if (vt == 0x7d) {
    float f = (float)value;
    uint32_t b;
    memcpy(&b, &f, 4);
    for (unsigned i = 0; i < 4; i++)
      wasm_cg_op(g, b >> (i * 8));
  } else {
    uint64_t b;
    memcpy(&b, &value, 8);
    for (unsigned i = 0; i < 8; i++)
      wasm_cg_op(g, b >> (i * 8));
  }
  return wasm_cg_save(g, vt);
}
static unsigned float_remainder(WG *g, unsigned l, unsigned r, unsigned vt) {
  unsigned d = vt == 0x7c ? 14 : 0, cmp = vt == 0x7c ? 6 : 0;
  wasm_cg_get(g, l);
  wasm_cg_op(g, 0x8b + d);
  unsigned x = wasm_cg_save(g, vt);
  wasm_cg_get(g, r);
  wasm_cg_op(g, 0x8b + d);
  unsigned y = wasm_cg_save(g, vt);
  unsigned z = wasm_cg_float_constant(g, 0, vt), two = wasm_cg_float_constant(g, 2, vt),
           half = wasm_cg_float_constant(g, 0.5, vt);
  unsigned result = wasm_cg_tmp(g, vt);
  /* x-x is NaN precisely for infinity/NaN; y!=y catches a NaN divisor. */
  wasm_cg_get(g, x);
  wasm_cg_get(g, x);
  wasm_cg_op(g, 0x93 + d);
  wasm_cg_get(g, z);
  wasm_cg_op(g, 0x5c + cmp);
  wasm_cg_get(g, y);
  wasm_cg_get(g, y);
  wasm_cg_op(g, 0x5c + cmp);
  wasm_cg_op(g, 0x72);
  wasm_cg_get(g, y);
  wasm_cg_get(g, z);
  wasm_cg_op(g, 0x5b + cmp);
  wasm_cg_op(g, 0x72);
  wasm_cg_begin(g, 4, 0x40);
  wasm_cg_get(g, z);
  wasm_cg_get(g, z);
  wasm_cg_op(g, 0x95 + d);
  wasm_cg_set(g, result);
  wasm_cg_op(g, 5);
  wasm_cg_get(g, y);
  unsigned scale = wasm_cg_save(g, vt);
  unsigned outer = g->depth;
  wasm_cg_begin(g, 2, 0x40);
  unsigned loop = g->depth;
  wasm_cg_begin(g, 3, 0x40);
  wasm_cg_get(g, scale);
  wasm_cg_get(g, x);
  wasm_cg_get(g, half);
  wasm_cg_op(g, 0x94 + d);
  wasm_cg_op(g, 0x5e + cmp);
  wasm_cg_branch(g, outer, true);
  wasm_cg_get(g, scale);
  wasm_cg_get(g, two);
  wasm_cg_op(g, 0x94 + d);
  wasm_cg_set(g, scale);
  wasm_cg_branch(g, loop, false);
  wasm_cg_end(g);
  wasm_cg_end(g);
  outer = g->depth;
  wasm_cg_begin(g, 2, 0x40);
  loop = g->depth;
  wasm_cg_begin(g, 3, 0x40);
  wasm_cg_get(g, x);
  wasm_cg_get(g, scale);
  wasm_cg_op(g, 0x60 + cmp);
  wasm_cg_begin(g, 4, 0x40);
  wasm_cg_get(g, x);
  wasm_cg_get(g, scale);
  wasm_cg_op(g, 0x93 + d);
  wasm_cg_set(g, x);
  wasm_cg_end(g);
  wasm_cg_get(g, scale);
  wasm_cg_get(g, y);
  wasm_cg_op(g, 0x5f + cmp);
  wasm_cg_branch(g, outer, true);
  wasm_cg_get(g, scale);
  wasm_cg_get(g, half);
  wasm_cg_op(g, 0x94 + d);
  wasm_cg_set(g, scale);
  wasm_cg_branch(g, loop, false);
  wasm_cg_end(g);
  wasm_cg_end(g);
  wasm_cg_get(g, x);
  wasm_cg_get(g, l);
  wasm_cg_op(g, 0x98 + d);
  wasm_cg_set(g, result);
  wasm_cg_end(g);
  return result;
}
static void wsimd_op(WG *g, unsigned sub) {
  wasm_cg_op(g, 0xfd);
  wu(&g->body, sub);
}
static void wsimd_load(WG *g, unsigned ptr, unsigned off) {
  wasm_cg_get(g, ptr);
  wsimd_op(g, 0);
  wu(&g->body, 0);
  wu(&g->body, off);
}
static void wsimd_store_suffix(WG *g, unsigned off) {
  wsimd_op(g, 11);
  wu(&g->body, 0);
  wu(&g->body, off);
}
static unsigned wsimd_bin_opcode(DynOperator o, DynType elem) {
  if (o == DYN_OP_BIT_AND) return 78;
  if (o == DYN_OP_BIT_OR) return 80;
  if (o == DYN_OP_BIT_XOR) return 81;
  switch (elem) {
  case DYN_TYPE_U8: case DYN_TYPE_I8:
    return o == DYN_OP_ADD ? 110 : o == DYN_OP_SUB ? 113 : 0;
  case DYN_TYPE_U16: case DYN_TYPE_I16:
    return o == DYN_OP_ADD ? 142 : o == DYN_OP_SUB ? 145 : o == DYN_OP_MUL ? 149 : 0;
  case DYN_TYPE_U32: case DYN_TYPE_I32:
    return o == DYN_OP_ADD ? 174 : o == DYN_OP_SUB ? 177 : o == DYN_OP_MUL ? 181 : 0;
  case DYN_TYPE_U64: case DYN_TYPE_I64:
    return o == DYN_OP_ADD ? 206 : o == DYN_OP_SUB ? 209 : o == DYN_OP_MUL ? 213 : 0;
  case DYN_TYPE_F32:
    return o == DYN_OP_ADD ? 228 : o == DYN_OP_SUB ? 229 : o == DYN_OP_MUL ? 230 : o == DYN_OP_DIV ? 231 : 0;
  case DYN_TYPE_F64:
    return o == DYN_OP_ADD ? 240 : o == DYN_OP_SUB ? 241 : o == DYN_OP_MUL ? 242 : o == DYN_OP_DIV ? 243 : 0;
  default:
    return 0;
  }
}
static unsigned wsimd_splat_opcode(DynType elem) {
  switch (elem) {
  case DYN_TYPE_U8: case DYN_TYPE_I8: return 15;
  case DYN_TYPE_U16: case DYN_TYPE_I16: return 16;
  case DYN_TYPE_U32: case DYN_TYPE_I32: return 17;
  case DYN_TYPE_U64: case DYN_TYPE_I64: return 18;
  case DYN_TYPE_F32: return 19;
  case DYN_TYPE_F64: return 20;
  default: return 0;
  }
}
static unsigned wsimd_unary_opcode(DynOperator o, DynType elem) {
  if (o == DYN_OP_BIT_NOT) return 77;
  if (o != DYN_OP_NEG) return 0;
  switch (elem) {
  case DYN_TYPE_U8: case DYN_TYPE_I8: return 97;
  case DYN_TYPE_U16: case DYN_TYPE_I16: return 129;
  case DYN_TYPE_U32: case DYN_TYPE_I32: return 161;
  case DYN_TYPE_U64: case DYN_TYPE_I64: return 193;
  case DYN_TYPE_F32: return 225;
  case DYN_TYPE_F64: return 237;
  default: return 0;
  }
}
static unsigned binary(WG *g, DynOperator o, DynType t, DynType rt, unsigned l,
                       unsigned r, bool wrap, bool proven) {
  t = wasm_cg_wtag(g, t);
  if (dyn_type_is_simd(t)) {
    DynType elem = dyn_simd_elem(t);
    unsigned bytes = dyn_simd_bytes(t);
    unsigned lanes = dyn_simd_lanes(t), esize = bytes / lanes;
    if (o == DYN_OP_EQ || o == DYN_OP_NE) {
      unsigned acc = wasm_cg_constant(g, 1, 0x7f);
      for (unsigned i = 0; i < lanes; i++) {
        unsigned lv = wasm_cg_load(g, wasm_cg_offset(g, l, i * esize), elem);
        unsigned rv = wasm_cg_load(g, wasm_cg_offset(g, r, i * esize), elem);
        unsigned eq = binary(g, DYN_OP_EQ, elem, elem, lv, rv, true, false);
        wasm_cg_get(g, acc); wasm_cg_get(g, eq); wasm_cg_op(g, 0x71); acc = wasm_cg_save(g, 0x7f);
      }
      if (o == DYN_OP_NE) { wasm_cg_get(g, acc); wasm_cg_op(g, 0x45); acc = wasm_cg_save(g, 0x7f); }
      return acc;
    }
    if (o == DYN_OP_SHL || o == DYN_OP_SHR) {
      unsigned dst = wasm_cg_slot(g, bytes, dyn_simd_align(t));
      if (bytes == 16 || bytes == 32) {
        unsigned base = esize == 1 ? 107u : esize == 2 ? 139u : esize == 4 ? 171u : 203u;
        unsigned sub = o == DYN_OP_SHL ? base : (dyn_simd_is_signed(t) ? base + 1u : base + 2u);
        for (unsigned off = 0; off < bytes; off += 16) {
          wasm_cg_get(g, dst);
          wsimd_load(g, l, off);
          wasm_cg_get(g, r);
          if (wasm_cg_wvt(g, rt) == 0x7e) wasm_cg_op(g, 0xa7); /* i32.wrap_i64 */
          wsimd_op(g, sub);
          wsimd_store_suffix(g, off);
        }
        return dst;
      }
      for (unsigned i = 0; i < lanes; i++) {
        unsigned lv = wasm_cg_load(g, wasm_cg_offset(g, l, i * esize), elem);
        unsigned res = binary(g, o, elem, rt, lv, r, true, false);
        wasm_cg_store(g, wasm_cg_offset(g, dst, i * esize), res, elem);
      }
      return dst;
    }
    unsigned dst = wasm_cg_slot(g, bytes, dyn_simd_align(t));
    unsigned simd_op = wsimd_bin_opcode(o, elem);
    if (simd_op && (bytes == 16 || bytes == 32)) {
      for (unsigned off = 0; off < bytes; off += 16) {
        wasm_cg_get(g, dst);
        wsimd_load(g, l, off);
        wsimd_load(g, r, off);
        wsimd_op(g, simd_op);
        wsimd_store_suffix(g, off);
      }
      return dst;
    }
    for (unsigned i = 0; i < lanes; i++) {
      unsigned lv = wasm_cg_load(g, wasm_cg_offset(g, l, i * esize), elem);
      unsigned rv = wasm_cg_load(g, wasm_cg_offset(g, r, i * esize), elem);
      unsigned res = binary(g, o, elem, elem, lv, rv, true, false);
      wasm_cg_store(g, wasm_cg_offset(g, dst, i * esize), res, elem);
    }
    return dst;
  }
  if (wasm_w128(t))
    return wasm_w128_binary(g, o, t, wasm_cg_wtag(g, rt), l, r, wrap, proven);
  unsigned vt = wasm_cg_wvt(g, t);
  bool wide = vt == 0x7e, sign = wasm_cg_wsign(t), flt = vt == 0x7c || vt == 0x7d;
  unsigned c = 0;
  if (o >= DYN_OP_EQ && o <= DYN_OP_GE) {
    unsigned s[] = {0x46, 0x47, 0x48, 0x4c, 0x4a, 0x4e},
             u[] = {0x46, 0x47, 0x49, 0x4d, 0x4b, 0x4f},
             f[] = {0x5b, 0x5c, 0x5d, 0x5f, 0x5e, 0x60};
    unsigned idx = (unsigned)(o - DYN_OP_EQ);
    c = flt ? f[idx] + (vt == 0x7c ? 6 : 0)
            : (sign ? s[idx] : u[idx]) + (wide ? 11 : 0);
    wasm_cg_get(g, l);
    wasm_cg_get(g, r);
    wasm_cg_op(g, c);
    return wasm_cg_save(g, 0x7f);
  }
  if (flt) {
    if (o == DYN_OP_REM)
      return float_remainder(g, l, r, vt);
    c = o == DYN_OP_ADD   ? 0x92
        : o == DYN_OP_SUB ? 0x93
        : o == DYN_OP_MUL ? 0x94
        : o == DYN_OP_DIV ? 0x95
                          : 0;
    if (!c) {
      g->failed = true;
      return l;
    }
    wasm_cg_get(g, l);
    wasm_cg_get(g, r);
    wasm_cg_op(g, c + (vt == 0x7c ? 14 : 0));
    return wasm_cg_save(g, vt);
  }
  if (o == DYN_OP_DIV || o == DYN_OP_REM) {
    wasm_cg_get(g, r);
    wasm_cg_icon(g, 0, vt);
    wasm_cg_op(g, wide ? 0x52 : 0x47);
    wasm_cg_guard(g);
  }
  if (sign && (o == DYN_OP_DIV || o == DYN_OP_REM)) {
    unsigned bits = wsize(g, t) * 8;
    wasm_cg_get(g, l);
    wasm_cg_icon(g,
         bits == 64 ? UINT64_C(0x8000000000000000)
                    : (uint64_t)(-(INT64_C(1) << (bits - 1))),
         vt);
    wasm_cg_op(g, wide ? 0x51 : 0x46);
    wasm_cg_get(g, r);
    wasm_cg_icon(g, UINT64_MAX, vt);
    wasm_cg_op(g, wide ? 0x51 : 0x46);
    wasm_cg_op(g, 0x71);
    wasm_cg_op(g, 0x45);
    wasm_cg_guard(g);
  }
  if (o == DYN_OP_SHL || o == DYN_OP_SHR) {
    wasm_cg_get(g, r);
    wasm_cg_icon(g, wsize(g, t) * 8 - 1, wasm_cg_wvt(g, rt));
    wasm_cg_op(g, wasm_cg_wvt(g, rt) == 0x7e ? 0x83 : 0x71);
    r = wasm_cg_save(g, wasm_cg_wvt(g, rt));
    if (wasm_cg_wvt(g, rt) != vt) {
      wasm_cg_get(g, r);
      wasm_cg_op(g, wide ? 0xad : 0xa7);
      r = wasm_cg_save(g, vt);
    }
  }
  c = o == DYN_OP_ADD       ? 0x6a
      : o == DYN_OP_SUB     ? 0x6b
      : o == DYN_OP_MUL     ? 0x6c
      : o == DYN_OP_DIV     ? (sign ? 0x6d : 0x6e)
      : o == DYN_OP_REM     ? (sign ? 0x6f : 0x70)
      : o == DYN_OP_BIT_AND ? 0x71
      : o == DYN_OP_BIT_OR  ? 0x72
      : o == DYN_OP_BIT_XOR ? 0x73
      : o == DYN_OP_SHL     ? 0x74
      : o == DYN_OP_SHR     ? (sign ? 0x75 : 0x76)
                            : 0;
  if (!c) {
    g->failed = true;
    return l;
  }
  /* Compute narrow arithmetic in i64, then prove the result representable. */
  bool checked = !wrap && !proven &&
                 (o == DYN_OP_ADD || o == DYN_OP_SUB || o == DYN_OP_MUL ||
                  o == DYN_OP_SHL);
  if (checked && !wide) {
    wasm_cg_get(g, l);
    wasm_cg_op(g, sign ? 0xac : 0xad);
    wasm_cg_get(g, r);
    wasm_cg_op(g, sign ? 0xac : 0xad);
    wasm_cg_op(g, c + 0x12);
    unsigned v = wasm_cg_save(g, 0x7e);
    unsigned bits = wsize(g, t) * 8;
    wasm_cg_get(g, v);
    wasm_cg_icon(g, sign ? (UINT64_C(1) << (bits - 1)) - 1 : (UINT64_C(1) << bits) - 1,
         0x7e);
    wasm_cg_op(g, sign ? 0x57 : 0x58);
    wasm_cg_guard(g);
    if (sign) {
      wasm_cg_get(g, v);
      wasm_cg_icon(g, (uint64_t)(-(INT64_C(1) << (bits - 1))), 0x7e);
      wasm_cg_op(g, 0x59);
      wasm_cg_guard(g);
    }
    wasm_cg_get(g, v);
    wasm_cg_op(g, 0xa7);
    return wasm_cg_save(g, 0x7f);
  }
  wasm_cg_get(g, l);
  wasm_cg_get(g, r);
  wasm_cg_op(g, c + (wide ? 0x12 : 0));
  unsigned v = wasm_cg_save(g, vt);
  if (checked && wide) {
    if (o == DYN_OP_ADD || o == DYN_OP_SUB) {
      if (sign) {
        wasm_cg_get(g, l);
        wasm_cg_get(g, v);
        wasm_cg_op(g, 0x85);
        wasm_cg_get(g, o == DYN_OP_ADD ? r : l);
        wasm_cg_get(g, o == DYN_OP_ADD ? v : r);
        wasm_cg_op(g, 0x85);
        wasm_cg_op(g, 0x83);
        wasm_cg_icon(g, 0, vt);
        wasm_cg_op(g, 0x59);
        wasm_cg_guard(g);
      } else {
        wasm_cg_get(g, o == DYN_OP_ADD ? v : l);
        wasm_cg_get(g, o == DYN_OP_ADD ? l : r);
        wasm_cg_op(g, 0x5a);
        wasm_cg_guard(g);
      }
    } else if (o == DYN_OP_SHL) {
      wasm_cg_get(g, v);
      wasm_cg_get(g, r);
      wasm_cg_op(g, sign ? 0x87 : 0x88);
      wasm_cg_get(g, l);
      wasm_cg_op(g, 0x51);
      wasm_cg_guard(g);
    } else if (o == DYN_OP_MUL) { /* Division check must avoid MIN / -1. */
      wasm_cg_get(g, r);
      wasm_cg_op(g, 0x50);
      wasm_cg_begin(g, 4, 0x40);
      wasm_cg_op(g, 5);
      if (sign) {
        wasm_cg_get(g, l);
        wasm_cg_icon(g, INT64_MIN, vt);
        wasm_cg_op(g, 0x51);
        wasm_cg_get(g, r);
        wasm_cg_icon(g, UINT64_MAX, vt);
        wasm_cg_op(g, 0x51);
        wasm_cg_op(g, 0x71);
        wasm_cg_op(g, 0x45);
        wasm_cg_guard(g);
        wasm_cg_get(g, r);
        wasm_cg_icon(g, INT64_MIN, vt);
        wasm_cg_op(g, 0x51);
        wasm_cg_get(g, l);
        wasm_cg_icon(g, UINT64_MAX, vt);
        wasm_cg_op(g, 0x51);
        wasm_cg_op(g, 0x71);
        wasm_cg_op(g, 0x45);
        wasm_cg_guard(g);
      }
      wasm_cg_get(g, v);
      wasm_cg_get(g, r);
      wasm_cg_op(g, sign ? 0x7f : 0x80);
      wasm_cg_get(g, l);
      wasm_cg_op(g, 0x51);
      wasm_cg_guard(g);
      wasm_cg_end(g);
    }
  }
  return wasm_cg_normalize(g, v, t);
}
unsigned wasm_cg_convert(WG *g, unsigned v, DynType from, DynType to,
                        bool bitcast) {
  unsigned a = wasm_cg_wvt(g, from), b = wasm_cg_wvt(g, to);
  if (a == b)
    return wasm_cg_normalize(g, v, to);
  if (!bitcast && (a == 0x7d || a == 0x7c) && (b == 0x7f || b == 0x7e)) {
    /* trunc_sat clamps at 32 and 64 bits and gives 0 for NaN. Narrower types
       clamp first; min and max keep NaN, so it still reaches trunc_sat. */
    unsigned size = wsize(g, to);
    if (size < 4) {
      double high = wasm_cg_wsign(to) ? (size == 1 ? 127.0 : 32767.0) : (size == 1 ? 255.0 : 65535.0);
      double low = wasm_cg_wsign(to) ? -high - 1.0 : 0.0;
      unsigned low_bound = wasm_cg_float_constant(g, low, a), high_bound = wasm_cg_float_constant(g, high, a);
      wasm_cg_get(g, v);
      wasm_cg_get(g, low_bound);
      wasm_cg_op(g, a == 0x7d ? 0x97 : 0xa5);
      wasm_cg_get(g, high_bound);
      wasm_cg_op(g, a == 0x7d ? 0x96 : 0xa4);
    } else
      wasm_cg_get(g, v);
    wasm_cg_op(g, 0xfc);
    wu(&g->body, (b == 0x7e ? 4u : 0u) + (a == 0x7c ? 2u : 0u) + (wasm_cg_wsign(to) ? 0u : 1u));
    return wasm_cg_normalize(g, wasm_cg_save(g, b), to);
  }
  wasm_cg_get(g, v);
  unsigned c = 0;
  if (bitcast)
    c = a == 0x7f && b == 0x7d   ? 0xbe
        : a == 0x7d && b == 0x7f ? 0xbc
        : a == 0x7e && b == 0x7c ? 0xbf
        : a == 0x7c && b == 0x7e ? 0xbd
                                 : 0;
  else if (a == 0x7f)
    c = b == 0x7e   ? (wasm_cg_wsign(from) ? 0xac : 0xad)
        : b == 0x7d ? (wasm_cg_wsign(from) ? 0xb2 : 0xb3)
                    : (wasm_cg_wsign(from) ? 0xb7 : 0xb8);
  else if (a == 0x7e)
    c = b == 0x7f   ? 0xa7
        : b == 0x7d ? (wasm_cg_wsign(from) ? 0xb4 : 0xb5)
                    : (wasm_cg_wsign(from) ? 0xb9 : 0xba);
  else if (a == 0x7d)
    c = b == 0x7c   ? 0xbb
        : b == 0x7f ? (wasm_cg_wsign(to) ? 0xa8 : 0xa9)
                    : (wasm_cg_wsign(to) ? 0xae : 0xaf);
  else
    c = b == 0x7d   ? 0xb6
        : b == 0x7f ? (wasm_cg_wsign(to) ? 0xaa : 0xab)
                    : (wasm_cg_wsign(to) ? 0xb0 : 0xb1);
  if (!c)
    g->failed = true;
  else
    wasm_cg_op(g, c);
  return wasm_cg_normalize(g, wasm_cg_save(g, b), to);
}
static unsigned signature_ex(WG *g, DynType ret, bool use_mv, const DynType *args, unsigned n) {
  WB b = {0};
  wb(&b, 0x60);
  WasmMvLeaf leaves[4];
  unsigned lc = 0;
  if (use_mv && !wasm_mv_leaves(g->ir, ret, leaves, &lc)) use_mv = false;
  bool sr = !use_mv && wagg(g, ret) && wflat(g, ret) == DYN_TYPE_VOID;
  wu(&b, n + sr);
  if (sr)
    wb(&b, 0x7f);
  for (unsigned i = 0; i < n; i++) {
    DynType t = wflat(g, args[i]);
    wb(&b, t == DYN_TYPE_VOID ? 0x7f : wasm_cg_wvt(g, t));
  }
  if (use_mv) {
    wu(&b, lc);
    for (unsigned k = 0; k < lc; ++k) wb(&b, leaves[k].vt);
  } else {
    wu(&b, ret != DYN_TYPE_VOID && !sr);
    if (ret != DYN_TYPE_VOID && !sr)
      wb(&b, wasm_cg_wvt(g, wflat(g, ret)));
  }
  wasm_cg_wn(&g->types, b.p, b.n);
  free(b.p);
  return g->type_count++;
}
static unsigned signature(WG *g, DynType ret, const DynType *args, unsigned n) {
  return signature_ex(g, ret, false, args, n);
}
static unsigned call(WG *g, const DynIrExpr *e) {
  bool indirect = e->kind == DYN_EXPR_INDIRECT_CALL;
  const DynIrFunction *f = indirect ? NULL : &g->ir->functions[e->integer];
  DynIrFnType *ft = indirect ? &g->ir->fn_types[e->integer] : NULL;
  unsigned n = indirect ? ft->param_count : f->param_count;
  bool packed = f && f->variadic && !f->foreign;
  unsigned *args = calloc(e->item_count + 3, sizeof(*args));
  if (!args)
    wasm_cg_allocation_failure();
  unsigned callee = indirect ? expr(g, e->left) : 0;
  if (indirect) {
    wasm_cg_get(g, callee);
    wasm_cg_guard(g);
  }
  for (unsigned i = 0; i < e->item_count; i++) {
    unsigned id = g->ir->items[e->item_start + i].expression;
    args[i] = expr(g, id);
    DynType t = g->ir->expressions[id].type;
    if (wagg(g, t)) {
      unsigned copy = wasm_cg_slot(g, wsize(g, t), wa(g, t));
      wasm_cg_store(g, copy, args[i], t);
      args[i] = copy;
    }
  }
  /* Only trusted SDK leaves carry this identity. Keep ordinary bodies and
     address-taken calls available; unsupported operations retain their calls. */
  if (f && f->return_type == DYN_TYPE_F64 && e->type == DYN_TYPE_F64 &&
      !f->foreign && !f->variadic && n == e->item_count) {
    unsigned opcode = 0, count = 1;
    switch (f->math_intrinsic) {
    case DYN_MATH_INTRINSIC_SQRT: opcode = 0x9f; break;
    case DYN_MATH_INTRINSIC_FLOOR: opcode = 0x9c; break;
    case DYN_MATH_INTRINSIC_CEIL: opcode = 0x9b; break;
    case DYN_MATH_INTRINSIC_TRUNC: opcode = 0x9d; break;
    case DYN_MATH_INTRINSIC_COPYSIGN: opcode = 0xa6; count = 2; break;
    default: break; /* nearest is not ties-away round; Wasm has no fused FMA. */
    }
    if (opcode && n == count) {
      for (unsigned i = 0; i < count; ++i) wasm_cg_get(g, args[i]);
      wasm_cg_op(g, opcode);
      free(args);
      return wasm_cg_save(g, 0x7c);
    }
  }
  if (f && f->variadic && f->foreign) {
    fprintf(stderr,
            "error: independent Wasm C variadic calls are unsupported\n");
    g->failed = true;
  }
  unsigned result = 0;
  DynType flat = wflat(g, e->type);
  bool mv = !indirect && g->fn_mv && g->fn_mv[e->integer];
  bool sr = !mv && wagg(g, e->type) && flat == DYN_TYPE_VOID;
  if (wagg(g, e->type))
    result = wasm_cg_slot(g, wsize(g, e->type), wa(g, e->type));
  if (packed) {
    unsigned count = e->item_count - n;
    DynType et = g->ir->slices[f->variadic_type - DYN_TYPE_SLICE_BASE].element;
    unsigned p = wasm_cg_slot(g, wsize(g, et) * count, wa(g, et));
    for (unsigned i = 0; i < count; i++) {
      unsigned v = args[n + i];
      DynExprId aexpr = g->ir->items[e->item_start + n + i].expression;
      DynType at = g->ir->expressions[aexpr].type;
      bool borrowed_any = g->ir->expressions[aexpr].kind == DYN_EXPR_CONVERT &&
                          at == DYN_TYPE_ANY && g->ir->expressions[aexpr].boolean;
      if (et == DYN_TYPE_ANY && !borrowed_any) {
        unsigned item = wasm_cg_offset(g, p, i * wsize(g, et)),
                 box = wasm_cg_slot(g, wsize(g, at), wa(g, at));
        wasm_cg_store(g, box, v, at);
        wasm_cg_store(g, item, wasm_cg_constant(g, at, 0x7e), DYN_TYPE_U64);
        wasm_cg_store(g, wasm_cg_offset(g, item, 8), box, DYN_TYPE_RAWPTR);
      } else
        wasm_cg_store(g, wasm_cg_offset(g, p, i * wsize(g, et)), v, et);
    }
    args[n] = p;
    args[n + 1] = wasm_cg_constant(g, count, 0x7f);
  }
  if (sr) {
    wasm_cg_get(g, result);
  }
  for (unsigned i = 0; i < n; i++) {
    DynType t = indirect ? g->ir->fn_type_params[ft->param_start + i]
                         : g->ir->params[f->param_start + i].type;
    unsigned v = args[i];
    if (wagg(g, t) && wflat(g, t) != DYN_TYPE_VOID)
      v = wasm_cg_load(g, v, wflat(g, t));
    wasm_cg_get(g, v);
  }
  if (packed) {
    wasm_cg_get(g, args[n]);
    wasm_cg_get(g, args[n + 1]);
  }
  if (indirect) {
    wasm_cg_get(g, callee);
    DynType *ats = calloc(n, sizeof(*ats));
    for (unsigned i = 0; i < n; i++)
      ats[i] = g->ir->fn_type_params[ft->param_start + i];
    unsigned sig = signature(g, e->type, ats, n);
    free(ats);
    wasm_cg_op(g, 0x11);
    reloc(g, 6, sig, 0);
    wasm_cg_op(g, 0);
  } else {
    wasm_cg_op(g, 0x10);
    reloc(g, 0, g->fn_symbol[e->integer], 0);
  }
  if (mv) {
    WasmMvLeaf leaves[4];
    unsigned lc = 0;
    wasm_mv_leaves(g->ir, e->type, leaves, &lc);
    unsigned tmp[4];
    for (unsigned k = lc; k-- > 0;) tmp[k] = wasm_cg_save(g, leaves[k].vt);
    for (unsigned k = 0; k < lc; ++k)
      wasm_cg_store(g, wasm_cg_offset(g, result, leaves[k].offset), tmp[k], leaves[k].type);
  } else if (e->type != DYN_TYPE_VOID && !sr) {
    unsigned v = wasm_cg_save(g, wasm_cg_wvt(g, flat));
    if (wagg(g, e->type))
      wasm_cg_store(g, result, v, flat);
    else
      result = v;
  }
  free(args);
  return result;
}
static unsigned expr(WG *g, DynExprId id) {
  if (id == DYN_NO_EXPR)
    return wasm_cg_constant(g, 0, 0x7f);
  if (g->captured && g->captured_gen[id] == g->body_gen && g->captured[id] != UINT32_MAX)
    return g->captured[id];
  const DynIrExpr *e = &g->ir->expressions[id];
  unsigned vt = wasm_cg_wvt(g, e->type), p, v;
  switch (e->kind) {
  case DYN_EXPR_INT:
    if (wasm_w128(e->type))
      return wasm_w128_pack(g, wasm_cg_constant(g, e->integer, 0x7e), wasm_cg_constant(g, 0, 0x7e));
    return wasm_cg_constant(g, e->integer, vt);
  case DYN_EXPR_INT128: {
    DynU128 val = g->ir->int128s[e->integer];
    return wasm_w128_pack(g, wasm_cg_constant(g, val.lo, 0x7e), wasm_cg_constant(g, val.hi, 0x7e));
  }
  case DYN_EXPR_CHAR:
    return wasm_cg_constant(g, e->integer, vt);
  case DYN_EXPR_BOOL:
    return wasm_cg_constant(g, e->boolean, 0x7f);
  case DYN_EXPR_NIL:
    return wasm_cg_constant(g, 0, vt);
  case DYN_EXPR_FLOAT:
    wasm_cg_op(g, vt == 0x7d ? 0x43 : 0x44);
    if (vt == 0x7d) {
      float f = (float)e->floating;
      uint32_t x;
      memcpy(&x, &f, 4);
      for (int i = 0; i < 4; i++)
        wb(&g->body, x >> (i * 8));
    } else {
      uint64_t x;
      memcpy(&x, &e->floating, 8);
      for (int i = 0; i < 8; i++)
        wb(&g->body, x >> (i * 8));
    }
    return wasm_cg_save(g, vt);
  case DYN_EXPR_FIELD:
  case DYN_EXPR_NAME:
  case DYN_EXPR_GLOBAL:
  case DYN_EXPR_INDEX:
    return wasm_cg_load(g, address(g, id), e->type);
  case DYN_EXPR_STRING:
    if (e->type == DYN_TYPE_CSTR)
      return symaddr(g, g->string_symbol[e->integer]);
    p = wasm_cg_slot(g, 8, 4);
    wasm_cg_store(g, p, symaddr(g, g->string_symbol[e->integer]), DYN_TYPE_RAWPTR);
    wasm_cg_store(g, wasm_cg_offset(g, p, 4),
          wasm_cg_constant(g, g->ir->strings[e->integer].length, 0x7f), DYN_TYPE_U32);
    return p;
  case DYN_EXPR_CALL:
  case DYN_EXPR_INDIRECT_CALL:
    return call(g, e);
  case DYN_EXPR_FUNCTION:
    wasm_cg_op(g, 0x41);
    reloc(g, 1, g->fn_symbol[e->integer], 0);
    return wasm_cg_save(g, 0x7f);
  case DYN_EXPR_STRUCT:
  case DYN_EXPR_ARRAY: {
    if (g->static_literal && g->static_literal[id] != UINT32_MAX)
      return symaddr(g, g->static_literal[id]);
    p = wasm_cg_slot(g, wsize(g, e->type), wa(g, e->type));
    zero(g, p, wsize(g, e->type));
    size_t element_temps = g->temp_cursor;
    for (unsigned i = 0; i < e->item_count; i++) {
      DynIrItem *it = &g->ir->items[e->item_start + i];
      DynType t = g->ir->expressions[it->expression].type;
      v = expr(g, it->expression);
      if (e->kind == DYN_EXPR_STRUCT) {
        wasm_cg_store(g, wasm_cg_offset(g, p, wfield(g, e->type, it->field_index)), v, t);
      } else {
        wasm_cg_store(g, wasm_cg_offset(g, p, i * wsize(g, t)), v, t);
      }
      g->temp_cursor = element_temps;
    }
    return p;
  }
  case DYN_EXPR_ENUM: {
    DynIrVariant *x = &g->ir->variants[e->integer];
    DynIrEnum *en = &g->ir->enums[e->type - DYN_TYPE_ENUM_BASE];
    if (!en->has_payload)
      return wasm_cg_constant(g, x->tag, wasm_cg_wvt(g, en->tag_type));
    p = wasm_cg_slot(g, wsize(g, e->type), wa(g, e->type));
    zero(g, p, wsize(g, e->type));
    wasm_cg_store(g, p, wasm_cg_constant(g, x->tag, wasm_cg_wvt(g, en->tag_type)), en->tag_type);
    if (x->payload_type != DYN_TYPE_VOID && e->item_count > 0)
      wasm_cg_store(g, wasm_cg_offset(g, p, wpayload(g, e->type)),
            expr(g, g->ir->items[e->item_start].expression), x->payload_type);
    return p;
  }
  case DYN_EXPR_LEN: {
    DynType t = g->ir->expressions[e->left].type;
    if (war(t))
      return wasm_cg_constant(g, g->ir->arrays[t - DYN_TYPE_ARRAY_BASE].length, 0x7f);
    if (dyn_type_is_simd(t))
      return wasm_cg_constant(g, dyn_simd_lanes(t), 0x7f);
    return wasm_cg_load(g, wasm_cg_offset(g, expr(g, e->left), 4), DYN_TYPE_U32);
  }
  case DYN_EXPR_SLICE: {
    DynType t = g->ir->expressions[e->left].type;
    unsigned data = expr(g, e->left), length = 0;
    if (war(t))
      length = wasm_cg_constant(g, g->ir->arrays[t - DYN_TYPE_ARRAY_BASE].length, 0x7f);
    else if (!wptr(t)) {
      length = wasm_cg_load(g, wasm_cg_offset(g, data, 4), DYN_TYPE_U32);
      data = wasm_cg_load(g, data, DYN_TYPE_RAWPTR);
    } else {
      pointer_check(g, data,
                    g->ir->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
    }
    unsigned start = e->right == DYN_NO_EXPR ? wasm_cg_constant(g, 0, 0x7f)
                                             : usize(g, e->right),
             stop = e->integer == DYN_NO_EXPR ? length
                                              : usize(g, (DynExprId)e->integer);
    wasm_cg_get(g, start);
    wasm_cg_get(g, stop);
    wasm_cg_op(g, 0x4d);
    wasm_cg_guard(g);
    if (!wptr(t)) {
      wasm_cg_get(g, stop);
      wasm_cg_get(g, length);
      wasm_cg_op(g, 0x4d);
      wasm_cg_guard(g);
    }
    wasm_cg_get(g, start);
    DynType et = e->type == DYN_TYPE_STRING
                     ? DYN_TYPE_U8
                     : g->ir->slices[e->type - DYN_TYPE_SLICE_BASE].element;
    wasm_cg_icon(g, wsize(g, et), 0x7f);
    wasm_cg_op(g, 0x6c);
    wasm_cg_get(g, data);
    wasm_cg_op(g, 0x6a);
    data = wasm_cg_save(g, 0x7f);
    wasm_cg_get(g, stop);
    wasm_cg_get(g, start);
    wasm_cg_op(g, 0x6b);
    length = wasm_cg_save(g, 0x7f);
    p = wasm_cg_slot(g, 8, 4);
    wasm_cg_store(g, p, data, DYN_TYPE_RAWPTR);
    wasm_cg_store(g, wasm_cg_offset(g, p, 4), length, DYN_TYPE_U32);
    return p;
  }
  case DYN_EXPR_CONVERT:
  case DYN_EXPR_CAST:
  case DYN_EXPR_BITCAST: {
    DynType from = g->ir->expressions[e->left].type;
    if (e->type == DYN_TYPE_ANY && from != DYN_TYPE_ANY) {
      unsigned box;
      if (e->boolean) {
        box = address(g, e->left);
      } else {
        v = expr(g, e->left);
        box = wasm_cg_slot(g, wsize(g, from), wa(g, from));
        wasm_cg_store(g, box, v, from);
      }
      p = wasm_cg_slot(g, 16, 8);
      wasm_cg_store(g, p, wasm_cg_constant(g, from, 0x7e), DYN_TYPE_U64);
      wasm_cg_store(g, wasm_cg_offset(g, p, 8), box, DYN_TYPE_RAWPTR);
      return p;
    }
    v = expr(g, e->left);
    if (e->kind == DYN_EXPR_CAST && dyn_type_is_simd(e->type)) {
      if (from == e->type)
        return v;
      DynType elem = dyn_simd_elem(e->type);
      unsigned bytes = dyn_simd_bytes(e->type);
      unsigned lanes = dyn_simd_lanes(e->type), esize = bytes / lanes;
      p = wasm_cg_slot(g, bytes, dyn_simd_align(e->type));
      unsigned splat_op = wsimd_splat_opcode(elem);
      if (splat_op && (bytes == 16 || bytes == 32) && !wagg(g, from) && !wasm_w128(from)) {
        unsigned cv = wasm_cg_convert(g, v, wasm_cg_wtag(g, from), wasm_cg_wtag(g, elem), false);
        for (unsigned off = 0; off < bytes; off += 16) {
          wasm_cg_get(g, p);
          wasm_cg_get(g, cv);
          wsimd_op(g, splat_op);
          wsimd_store_suffix(g, off);
        }
        return p;
      }
      for (unsigned i = 0; i < lanes; i++)
        wasm_cg_store(g, wasm_cg_offset(g, p, i * esize), v, elem);
      return p;
    }
    if (e->kind == DYN_EXPR_BITCAST && (wagg(g, from) || wagg(g, e->type))) {
      unsigned box = wasm_cg_slot(g, wsize(g, from), wa(g, from));
      wasm_cg_store(g, box, v, from);
      return wasm_cg_load(g, box, e->type);
    }
    if (wasm_w128(from) || wasm_w128(e->type))
      return wasm_w128_convert(g, v, from, e->type);
    if (wagg(g, e->type))
      return v;
    return wasm_cg_convert(g, v, wasm_cg_wtag(g, from), wasm_cg_wtag(g, e->type),
                   e->kind == DYN_EXPR_BITCAST);
  }
  case DYN_EXPR_UNARY:
    if (e->op == DYN_OP_ADDRESS)
      return address(g, e->left);
    if (e->op == DYN_OP_DEREF)
      return wasm_cg_load(g, address(g, id), e->type);
    if (e->op == DYN_OP_NEG && e->boolean) {
      if (wasm_w128(e->type)) {
        const DynIrExpr *opnd = &g->ir->expressions[e->left];
        DynU128 val = opnd->kind == DYN_EXPR_INT128
                          ? g->ir->int128s[opnd->integer]
                          : (DynU128){opnd->integer, 0};
        DynU128 neg = dyn_u128_neg(val);
        return wasm_w128_pack(g, wasm_cg_constant(g, neg.lo, 0x7e), wasm_cg_constant(g, neg.hi, 0x7e));
      }
      return wasm_cg_constant(g, 0 - g->ir->expressions[e->left].integer, vt);
    }
    v = expr(g, e->left);
    if (dyn_type_is_simd(e->type)) {
      DynType elem = dyn_simd_elem(e->type);
      unsigned bytes = dyn_simd_bytes(e->type);
      unsigned lanes = dyn_simd_lanes(e->type), esize = bytes / lanes;
      unsigned evt = wasm_cg_wvt(g, elem);
      p = wasm_cg_slot(g, bytes, dyn_simd_align(e->type));
      unsigned un_op = wsimd_unary_opcode(e->op, elem);
      if (un_op && (bytes == 16 || bytes == 32)) {
        for (unsigned off = 0; off < bytes; off += 16) {
          wasm_cg_get(g, p);
          wsimd_load(g, v, off);
          wsimd_op(g, un_op);
          wsimd_store_suffix(g, off);
        }
        return p;
      }
      for (unsigned i = 0; i < lanes; i++) {
        unsigned lv = wasm_cg_load(g, wasm_cg_offset(g, v, i * esize), elem);
        unsigned res;
        if (e->op == DYN_OP_BIT_NOT) {
          wasm_cg_get(g, lv); wasm_cg_icon(g, UINT64_MAX, evt); wasm_cg_op(g, evt == 0x7e ? 0x85 : 0x73);
          res = wasm_cg_normalize(g, wasm_cg_save(g, evt), elem);
        } else if (evt == 0x7d || evt == 0x7c) {
          wasm_cg_get(g, lv); wasm_cg_op(g, evt == 0x7d ? 0x8c : 0x9a);
          res = wasm_cg_save(g, evt);
        } else {
          res = binary(g, DYN_OP_SUB, elem, elem, wasm_cg_constant(g, 0, evt), lv, true, false);
        }
        wasm_cg_store(g, wasm_cg_offset(g, p, i * esize), res, elem);
      }
      return p;
    }
    if (wasm_w128(e->type)) {
      unsigned lo = wasm_w128_lo(g, v), hi = wasm_w128_hi(g, v);
      if (e->op == DYN_OP_BIT_NOT) {
        wasm_cg_get(g, lo); wasm_cg_icon(g, ~UINT64_C(0), 0x7e); wasm_cg_op(g, 0x85); unsigned rlo = wasm_cg_save(g, 0x7e);
        wasm_cg_get(g, hi); wasm_cg_icon(g, ~UINT64_C(0), 0x7e); wasm_cg_op(g, 0x85); unsigned rhi = wasm_cg_save(g, 0x7e);
        return wasm_w128_pack(g, rlo, rhi);
      }
      if (!e->wrap) {
        if (e->type == DYN_TYPE_U128) {
          wasm_cg_get(g, lo); wasm_cg_get(g, hi); wasm_cg_op(g, 0x84); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x51);
          wasm_cg_guard(g);
        } else {
          wasm_cg_get(g, lo); wasm_cg_icon(g, 0, 0x7e); wasm_cg_op(g, 0x51);
          wasm_cg_get(g, hi); wasm_cg_icon(g, UINT64_C(1) << 63, 0x7e); wasm_cg_op(g, 0x51);
          wasm_cg_op(g, 0x71); wasm_cg_op(g, 0x45); wasm_cg_guard(g);
        }
      }
      unsigned nlo, nhi;
      wasm_w128_neg_words(g, lo, hi, &nlo, &nhi);
      return wasm_w128_pack(g, nlo, nhi);
    }
    if (e->op == DYN_OP_NOT) {
      wasm_cg_get(g, v);
      wasm_cg_op(g, vt == 0x7e ? 0x50 : 0x45);
      return wasm_cg_save(g, 0x7f);
    }
    if (e->op == DYN_OP_BIT_NOT) {
      wasm_cg_get(g, v);
      wasm_cg_icon(g, UINT64_MAX, vt);
      wasm_cg_op(g, vt == 0x7e ? 0x85 : 0x73);
      return wasm_cg_normalize(g, wasm_cg_save(g, vt), e->type);
    }
    if (vt == 0x7d || vt == 0x7c) {
      wasm_cg_get(g, v);
      wasm_cg_op(g, vt == 0x7d ? 0x8c : 0x9a);
      return wasm_cg_save(g, vt);
    }
    return binary(g, DYN_OP_SUB, e->type, e->type, wasm_cg_constant(g, 0, vt), v,
                  e->wrap, false);
  case DYN_EXPR_BINARY: {
    unsigned l = expr(g, e->left);
    if (e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR) {
      unsigned result = wasm_cg_tmp(g, 0x7f);
      wasm_cg_get(g, l);
      wasm_cg_begin(g, 4, 0x40);
      if (e->op == DYN_OP_LOGICAL_AND) {
        v = expr(g, e->right);
        wasm_cg_get(g, v);
      } else
        wasm_cg_icon(g, 1, 0x7f);
      wasm_cg_set(g, result);
      wasm_cg_op(g, 5);
      if (e->op == DYN_OP_LOGICAL_OR) {
        v = expr(g, e->right);
        wasm_cg_get(g, v);
      } else
        wasm_cg_icon(g, 0, 0x7f);
      wasm_cg_set(g, result);
      wasm_cg_end(g);
      return result;
    }
    unsigned r = expr(g, e->right);
    return binary(g, e->op, g->ir->expressions[e->left].type,
                  g->ir->expressions[e->right].type, l, r, e->wrap, e->boolean);
  }
  default:
    fprintf(stderr, "error: independent Wasm expression %u is unsupported\n",
            (unsigned)e->kind);
    g->failed = true;
    return wasm_cg_constant(g, 0, vt);
  }
}
static void defers(WG *g, size_t to) {
  size_t n = g->ndefer;
  while (g->ndefer > to) {
    unsigned i = g->defers[--g->ndefer];
    const DynIrStmt *s = &g->ir->statements[i];
    block(g, s->body_start, s->body_count);
  }
  g->ndefer = n;
}
static void restore(WG *g) {
  size_t start = g->body.n;
  size_t reloc_start = g->bodyrelocs.n;
  wasm_cg_get(g, g->base);
  wasm_cg_icon(g, 0, 0x7f); /* patched at function completion */
  size_t at = g->body.n - 1;
  g->body.n = at;
  wradd(&g->bodyrelocs, (WR){UINT32_MAX, (unsigned)at, 0, 0});
  wp(&g->body, 0);
  wasm_cg_op(g, 0x6a);
  wasm_cg_op(g, 0x24);
  reloc(g, 7, g->stack_symbol, 0);
  if (g->restore_count == g->restore_cap) {
    size_t cap = g->restore_cap ? g->restore_cap * 2 : 8;
    WSpan *p = realloc(g->restores, cap * sizeof(*p));
    if (!p) wasm_cg_allocation_failure();
    g->restores = p;
    g->restore_cap = cap;
  }
  g->restores[g->restore_count++] = (WSpan){start, g->body.n, reloc_start, g->bodyrelocs.n};
}
static void statement(WG *g, const DynIrStmt *s) {
  unsigned p, v;
  switch (s->kind) {
  case DYN_STMT_LOCAL:
    p = wasm_cg_offset(g, g->base, g->localoffset[s->local_id]);
    if (s->expression == DYN_NO_EXPR)
      zero(g, p, wsize(g, g->ir->locals[s->local_id].type));
    else {
      v = expr(g, s->expression);
      wasm_cg_store(g, p, v, g->ir->locals[s->local_id].type);
    }
    break;
  case DYN_STMT_ASSIGN: {
    if (s->target == DYN_NO_EXPR) {
      v = expr(g, s->expression);
      if (s->local_id != UINT32_MAX)
        wasm_cg_store(g,
              g->localalias[s->local_id] != UINT32_MAX
                  ? g->localalias[s->local_id]
                  : wasm_cg_offset(g, g->base, g->localoffset[s->local_id]),
              v, g->ir->locals[s->local_id].type);
      break;
    }
    DynType t = g->ir->expressions[s->target].type;
    if (s->assignment_op) {
      p = address(g, s->target);
      v = wasm_cg_load(g, p, t);
      unsigned r = expr(g, s->expression);
      v = binary(g, s->assignment_op, t, g->ir->expressions[s->expression].type,
                 v, r, s->assignment_wrap, false);
    } else {
      v = expr(g, s->expression);
      if (wagg(g, t)) {
        unsigned copy = wasm_cg_slot(g, wsize(g, t), wa(g, t));
        wasm_cg_store(g, copy, v, t);
        v = copy;
      }
      p = address(g, s->target);
    }
    wasm_cg_store(g, p, v, t);
    break;
  }
  case DYN_STMT_EXPR:
    (void)expr(g, s->expression);
    break;
  case DYN_STMT_RETURN: {
    DynType t = g->function ? g->function->return_type : DYN_TYPE_VOID;
    v = t == DYN_TYPE_VOID ? 0 : expr(g, s->expression);
    if (wagg(g, t)) {
      unsigned copy = wasm_cg_slot(g, wsize(g, t), wa(g, t));
      wasm_cg_store(g, copy, v, t);
      v = copy;
    }
    defers(g, 0);
    bool ret_mv = g->function && g->fn_mv && g->fn_mv[g->fn_cur];
    if (ret_mv) {
      WasmMvLeaf leaves[4];
      unsigned lc = 0;
      wasm_mv_leaves(g->ir, t, leaves, &lc);
      unsigned lv[4];
      for (unsigned k = 0; k < lc; ++k)
        lv[k] = wasm_cg_load(g, wasm_cg_offset(g, v, leaves[k].offset), leaves[k].type);
      restore(g);
      for (unsigned k = 0; k < lc; ++k) wasm_cg_get(g, lv[k]);
      wasm_cg_op(g, 0x0f);
      break;
    }
    if (wagg(g, t) && wflat(g, t) == DYN_TYPE_VOID)
      wasm_cg_store(g, g->return_ptr, v, t);
    else if (wagg(g, t))
      v = wasm_cg_load(g, v, wflat(g, t));
    restore(g);
    if (g->function && g->function->is_main && t != DYN_TYPE_I32)
      wasm_cg_icon(g, 0, 0x7f);
    else if (t != DYN_TYPE_VOID &&
             !(wagg(g, t) && wflat(g, t) == DYN_TYPE_VOID))
      wasm_cg_get(g, v);
    wasm_cg_op(g, 0x0f);
    break;
  }
  case DYN_STMT_PANIC:
    v = expr(g, s->expression);
    if (g->has_browser_console && s->expression < g->ir->expression_count &&
        wsl(g->ir->expressions[s->expression].type)) {
      wasm_cg_icon(g, 2, 0x7f);
      wasm_cg_get(g, v);
      wasm_cg_op(g, 0x28);
      wu(&g->body, 2);
      wu(&g->body, 0);
      wasm_cg_get(g, v);
      wasm_cg_op(g, 0x28);
      wu(&g->body, 2);
      wu(&g->body, 4);
      wasm_cg_op(g, 0x10);
      reloc(g, 0, g->browser_console_sym, 0);
    }
    defers(g, 0);
    wasm_cg_op(g, 0);
    break;
  case DYN_STMT_IF:
    if (s->expression < g->ir->expression_count &&
        g->ir->expressions[s->expression].kind == DYN_EXPR_BOOL) {
      bool chosen = g->ir->expressions[s->expression].boolean;
      block(g, chosen ? s->body_start : s->else_start,
            chosen ? s->body_count : s->else_count);
      break;
    }
    v = expr(g, s->expression);
    wasm_cg_get(g, v);
    wasm_cg_begin(g, 4, 0x40);
    block(g, s->body_start, s->body_count);
    if (s->else_count) {
      wasm_cg_op(g, 5);
      block(g, s->else_start, s->else_count);
    }
    wasm_cg_end(g);
    break;
  case DYN_STMT_BREAK:
  case DYN_STMT_CONTINUE: {
    WLoop *l = &g->loops[s->target_loop_id];
    defers(g, l->defer_count);
    wasm_cg_branch(g, s->kind == DYN_STMT_BREAK ? l->break_depth : l->continue_depth,
           false);
    break;
  }
  case DYN_STMT_DEFER: {
    if (!s->defer_block && s->body_count) {
      const DynIrStmt *a = &g->ir->statements[g->ir->children[s->body_start]];
      if (a->kind == DYN_STMT_EXPR) {
        const DynIrExpr *e = &g->ir->expressions[a->expression];
        if (e->kind == DYN_EXPR_INDIRECT_CALL) {
          g->captured[e->left] = expr(g, e->left);
          g->captured_gen[e->left] = g->body_gen;
        }
        for (unsigned i = 0; i < e->item_count; i++) {
          unsigned id = g->ir->items[e->item_start + i].expression;
          unsigned val = expr(g, id);
          DynType t = g->ir->expressions[id].type;
          if (wagg(g, t)) {
            unsigned copy = wasm_cg_slot(g, wsize(g, t), wa(g, t));
            wasm_cg_store(g, copy, val, t);
            val = copy;
          }
          g->captured[id] = val;
          g->captured_gen[id] = g->body_gen;
        }
      }
    }
    g->defers[g->ndefer++] = (uint32_t)(s - g->ir->statements);
    break;
  }
  case DYN_STMT_FOR: {
    bool range = s->for_range, collection = !range && s->target != DYN_NO_EXPR;
    DynType t = range ? g->ir->expressions[s->target].type : DYN_TYPE_USIZE;
    unsigned vt = wasm_cg_wvt(g, t), counter = 0, stop = 0, data = 0;
    DynType element = DYN_TYPE_VOID;
    if (range) {
      unsigned first = expr(g, s->target), last = expr(g, s->expression);
      counter = wasm_cg_tmp(g, vt);
      wasm_cg_get(g, first);
      wasm_cg_set(g, counter);
      stop = last;
    } else if (collection) {
      DynType ct = g->ir->expressions[s->target].type;
      data = expr(g, s->target);
      if (war(ct)) {
        element = g->ir->arrays[ct - DYN_TYPE_ARRAY_BASE].element;
        stop =
            wasm_cg_constant(g, g->ir->arrays[ct - DYN_TYPE_ARRAY_BASE].length, 0x7f);
        if (!s->for_pointer) {
          unsigned copy = wasm_cg_slot(g, wsize(g, ct), wa(g, ct));
          wasm_cg_store(g, copy, data, ct);
          data = copy;
        }
      } else {
        element = ct == DYN_TYPE_STRING
                      ? DYN_TYPE_U8
                      : g->ir->slices[ct - DYN_TYPE_SLICE_BASE].element;
        stop = wasm_cg_load(g, wasm_cg_offset(g, data, 4), DYN_TYPE_U32);
        data = wasm_cg_load(g, data, DYN_TYPE_RAWPTR);
      }
      counter = wasm_cg_tmp(g, vt);
      wasm_cg_icon(g, 0, vt);
      wasm_cg_set(g, counter);
    }
    unsigned bd = g->depth;
    wasm_cg_begin(g, 2, 0x40);
    unsigned ld = g->depth;
    wasm_cg_begin(g, 3, 0x40);
    if (range) {
      DynOperator cmp = s->for_inclusive ? DYN_OP_LE : DYN_OP_LT;
      v = binary(g, cmp, t, t, counter, stop, true, true);
      wasm_cg_get(g, v);
    } else if (collection) {
      wasm_cg_get(g, counter);
      wasm_cg_get(g, stop);
      wasm_cg_op(g, 0x49);
    } else if (s->expression != DYN_NO_EXPR) {
      v = expr(g, s->expression);
      wasm_cg_get(g, v);
    } else
      wasm_cg_icon(g, 1, 0x7f);
    wasm_cg_op(g, 0x45);
    wasm_cg_branch(g, bd, true);
    if (range || collection) {
      wasm_cg_get(g, counter);
      v = wasm_cg_save(g, vt);
      if (collection && s->for_index)
        wasm_cg_store(g, wasm_cg_offset(g, g->base, g->localoffset[s->local_id + 1]), v, DYN_TYPE_USIZE);
      if (collection) {
        wasm_cg_get(g, v);
        wasm_cg_icon(g, wsize(g, element), 0x7f);
        wasm_cg_op(g, 0x6c);
        wasm_cg_get(g, data);
        wasm_cg_op(g, 0x6a);
        v = wasm_cg_save(g, 0x7f);
        if (!s->for_pointer)
          v = wasm_cg_load(g, v, element);
      }
      p = wasm_cg_offset(g, g->base, g->localoffset[s->local_id]);
      wasm_cg_store(g, p, v, g->ir->locals[s->local_id].type);
    }
    unsigned cd = g->depth;
    wasm_cg_begin(g, 2, 0x40);
    g->loops[s->loop_id] = (WLoop){bd, cd, g->ndefer};
    block(g, s->body_start, s->body_count);
    wasm_cg_end(g);
    if (range && s->for_inclusive) {
      wasm_cg_get(g, counter);
      wasm_cg_get(g, stop);
      wasm_cg_op(g, vt == 0x7e ? 0x51 : 0x46);
      wasm_cg_branch(g, bd, true);
    }
    if (range || collection) {
      wasm_cg_get(g, counter);
      wasm_cg_icon(g, 1, vt);
      wasm_cg_op(g, 0x6a + (vt == 0x7e ? 0x12 : 0));
      wasm_cg_set(g, counter);
    }
    wasm_cg_branch(g, ld, false);
    wasm_cg_end(g);
    wasm_cg_end(g);
    break;
  }
  case DYN_STMT_CASE: {
    DynType t = g->ir->expressions[s->expression].type;
    unsigned subject = expr(g, s->expression), test = subject;
    DynType tt = t;
    if (t == DYN_TYPE_ANY) {
      tt = DYN_TYPE_U64;
      test = wasm_cg_load(g, subject, tt);
    } else if (wen(t)) {
      tt = wasm_cg_wtag(g, t);
      if (wagg(g, t))
        test = wasm_cg_load(g, subject, tt);
    }
    unsigned done = g->depth;
    wasm_cg_begin(g, 2, 0x40);
    for (unsigned i = 0; i < s->case_arm_count; i++) {
      DynIrCaseArm *a = &g->ir->case_arms[s->case_arm_start + i];
      unsigned ok = wasm_cg_constant(g, a->wildcard, 0x7f);
      for (unsigned j = 0; j < a->pattern_count; j++) {
        DynIrPattern *x = &g->ir->patterns[a->pattern_start + j];
        unsigned match;
        if (x->is_type || x->is_enum) {
          uint64_t k = x->is_type ? x->type : g->ir->variants[x->variant].tag;
          match = binary(g, DYN_OP_EQ, tt, tt, test, wasm_cg_constant(g, k, wasm_cg_wvt(g, tt)),
                         true, true);
        } else {
          unsigned lo = binary(g, DYN_OP_GE, tt, tt, test,
                               wasm_cg_constant(g, x->first, wasm_cg_wvt(g, tt)), true, true),
                   hi = binary(g, DYN_OP_LE, tt, tt, test,
                               wasm_cg_constant(g, x->last, wasm_cg_wvt(g, tt)), true, true);
          wasm_cg_get(g, lo);
          wasm_cg_get(g, hi);
          wasm_cg_op(g, 0x71);
          match = wasm_cg_save(g, 0x7f);
        }
        wasm_cg_get(g, ok);
        wasm_cg_get(g, match);
        wasm_cg_op(g, 0x72);
        wasm_cg_set(g, ok);
      }
      wasm_cg_get(g, ok);
      wasm_cg_begin(g, 4, 0x40);
      if (a->local_id != UINT32_MAX) {
        DynIrPattern *x = &g->ir->patterns[a->pattern_start];
        DynType bt = g->ir->locals[a->local_id].type;
        p = x->is_type ? wasm_cg_load(g, wasm_cg_offset(g, subject, 8), DYN_TYPE_RAWPTR)
                       : wasm_cg_offset(g, subject, wpayload(g, t));
        if (a->pointer_binding)
          wasm_cg_store(g, wasm_cg_offset(g, g->base, g->localoffset[a->local_id]), p, bt);
        else {
          v = wasm_cg_load(g, p, bt);
          wasm_cg_store(g, wasm_cg_offset(g, g->base, g->localoffset[a->local_id]), v, bt);
        }
      }
      block(g, a->body_start, a->body_count);
      wasm_cg_branch(g, done, false);
      wasm_cg_end(g);
    }
    wasm_cg_op(g, 0);
    wasm_cg_end(g);
    break;
  }
  default:
    g->failed = true;
    fprintf(stderr, "error: independent Wasm statement %u unsupported\n",
            s->kind);
    break;
  }
}
static void block(WG *g, unsigned start, unsigned n) {
  size_t nd = g->ndefer;
  for (unsigned i = 0; i < n; i++)
    statement(g, &g->ir->statements[g->ir->children[start + i]]);
  defers(g, nd);
  g->ndefer = nd;
}
static unsigned symbol(WG *g, const char *name, unsigned kind, unsigned flags,
                       unsigned index, unsigned offset_, unsigned size) {
  if (g->ns == g->cs) {
    if (g->cs > SIZE_MAX / (2 * sizeof(*g->symbols)))
      wasm_cg_allocation_failure();
    g->cs = g->cs ? g->cs * 2 : 128;
    g->symbols = realloc(g->symbols, g->cs * sizeof(*g->symbols));
    if (!g->symbols)
      wasm_cg_allocation_failure();
  }
  unsigned n = (unsigned)g->ns++;
  g->symbols[n] = (WSym){strdup(name), kind, flags, index, offset_, size};
  return n;
}
static unsigned datasym(WG *g, const char *name, unsigned size, unsigned align,
                        const void *bytes, unsigned flags) {
  unsigned off = wal((unsigned)g->data.n, align);
  while (g->data.n < off)
    wb(&g->data, 0);
  if (bytes)
    wasm_cg_wn(&g->data, bytes, size);
  else
    for (unsigned i = 0; i < size; i++)
      wb(&g->data, 0);
  return symbol(g, name, 1, flags, 0, off, size);
}
/* Whether expression id is built from constants only. */
static bool static_value(const DynIrProgram *ir, DynExprId id, unsigned depth) {
  if (id >= ir->expression_count || depth > 64)
    return false;
  const DynIrExpr *e = &ir->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_INT: case DYN_EXPR_INT128: case DYN_EXPR_FLOAT: case DYN_EXPR_BOOL: case DYN_EXPR_CHAR:
  case DYN_EXPR_STRING: case DYN_EXPR_NIL:
    return true;
  case DYN_EXPR_ENUM: case DYN_EXPR_STRUCT: case DYN_EXPR_ARRAY:
    if ((uint64_t)e->item_start + e->item_count > ir->item_count)
      return false;
    for (uint32_t i = 0; i < e->item_count; i++)
      if (!static_value(ir, ir->items[e->item_start + i].expression, depth + 1))
        return false;
    return true;
  default:
    return false;
  }
}
/* An array literal of constants that a read-only slice takes, such as the
   fields and variants of #typeof(T), lives in linear memory filled once by
   the initializer, as the native backends keep it in read-only data: the
   slice outlives the frame that evaluates it. */
static void static_literals(WG *g) {
  const DynIrProgram *ir = g->ir;
  g->static_literal = malloc((ir->expression_count ? ir->expression_count : 1) * sizeof(unsigned));
  if (!g->static_literal)
    wasm_cg_allocation_failure();
  for (size_t i = 0; i < ir->expression_count; i++)
    g->static_literal[i] = UINT32_MAX;
  for (size_t i = 0; i < ir->expression_count; i++) {
    const DynIrExpr *e = &ir->expressions[i];
    if (e->kind != DYN_EXPR_SLICE || e->left >= ir->expression_count || !dyn_type_is_slice(e->type) ||
        e->type - DYN_TYPE_SLICE_BASE >= ir->slice_count || !ir->slices[e->type - DYN_TYPE_SLICE_BASE].is_const)
      continue;
    const DynIrExpr *array = &ir->expressions[e->left];
    if (array->kind != DYN_EXPR_ARRAY || g->static_literal[e->left] != UINT32_MAX ||
        !static_value(ir, e->left, 0))
      continue;
    char name[64];
    snprintf(name, sizeof(name), ".dyn.literal.%u", (unsigned)e->left);
    g->static_literal[e->left] = datasym(g, name, wsize(g, array->type), wa(g, array->type), NULL, 2);
  }
}
static void exportfn(WG *g, const char *name, unsigned index) {
  wstr(&g->exports, name);
  wb(&g->exports, 0);
  wu(&g->exports, index);
  g->export_count++;
}
static void startbody(WG *g, const DynIrFunction *f, unsigned params) {
  g->function = f;
  g->param_count = params;
  g->temp_cursor = 0;
  g->frame = 0;
  g->base_used = false;
  g->depth = 0;
  g->ndefer = 0;
  g->restore_count = 0;
  if (f) {
    for (unsigned i = 0; i < f->local_count; i++)
      g->localalias[f->local_start + i] = UINT32_MAX;
  }
  g->base = wasm_cg_tmp(g, 0x7f);
  if (++g->body_gen == 0) {
    memset(g->captured_gen, 0, g->ir->expression_count * sizeof(*g->captured_gen));
    g->body_gen = 1;
  }
  wasm_cg_op(g, 0x23);
  reloc(g, 7, g->stack_symbol, 0);
  unsigned old = wasm_cg_save(g, 0x7f);
  wasm_cg_get(g, old);
  wasm_cg_op(g, 0x41);
  wradd(&g->bodyrelocs, (WR){UINT32_MAX, (unsigned)g->body.n, 0, 0});
  wp(&g->body, 0);
  wasm_cg_op(g, 0x4f);
  wasm_cg_guard(g);
  wasm_cg_get(g, old);
  wasm_cg_op(g, 0x41);
  g->frame_patch = g->body.n;
  wp(&g->body, 0);
  wasm_cg_op(g, 0x6b);
  wasm_cg_set(g, g->base);
  unsigned low = symaddr(g, g->stack_low_symbol);
  wasm_cg_get(g, g->base);
  wasm_cg_get(g, low);
  wasm_cg_op(g, 0x4f);
  wasm_cg_guard(g);
  wasm_cg_get(g, g->base);
  wasm_cg_op(g, 0x24);
  reloc(g, 7, g->stack_symbol, 0);
  g->prologue_end = g->body.n;
  g->prologue_relocs = g->bodyrelocs.n;
}
static void patch5(WB *b, size_t at, unsigned v) {
  for (int j = 0; j < 4; j++) {
    b->p[at++] = (v & 127) | 128;
    v >>= 7;
  }
  b->p[at] = v & 15;
}
static void finishbody(WG *g) {
  unsigned frame = wal(g->frame, 16);
  bool omit_frame = (frame == 0 && !g->base_used);
  if (!omit_frame)
    patch5(&g->body, g->frame_patch, frame);
  WB body = {0};
  wu(&body, g->localtypes.n);
  for (size_t i = 0; i < g->localtypes.n; i++) {
    wu(&body, 1);
    wb(&body, g->localtypes.p[i]);
  }
  unsigned prefix = (unsigned)body.n;
  if (!omit_frame) {
    wasm_cg_wn(&body, g->body.p, g->body.n);
    wb(&body, 0x0b);
    wu(&g->code, body.n);
    unsigned base = (unsigned)g->code.n + prefix;
    for (size_t i = 0; i < g->bodyrelocs.n; i++) {
      WR r = g->bodyrelocs.p[i];
      if (r.type == UINT32_MAX) {
        patch5(&body, prefix + r.offset, frame);
        continue;
      }
      r.offset += base;
      wradd(&g->relocs, r);
    }
  } else {
    /* Strip prologue and all restore epilogues, shifting remaining relocs. */
    size_t src_pos = g->prologue_end;
    size_t removed = g->prologue_end;
    for (size_t s = 0; s < g->restore_count; s++) {
      WSpan sp = g->restores[s];
      if (sp.start > src_pos)
        wasm_cg_wn(&body, g->body.p + src_pos, sp.start - src_pos);
      src_pos = sp.end;
    }
    if (g->body.n > src_pos)
      wasm_cg_wn(&body, g->body.p + src_pos, g->body.n - src_pos);
    wb(&body, 0x0b);
    wu(&g->code, body.n);
    unsigned base = (unsigned)g->code.n + prefix;
    size_t r_idx = g->prologue_relocs;
    for (size_t s = 0; s < g->restore_count; s++) {
      WSpan sp = g->restores[s];
      for (; r_idx < sp.reloc_start; r_idx++) {
        WR r = g->bodyrelocs.p[r_idx];
        r.offset = base + (unsigned)(r.offset - removed);
        wradd(&g->relocs, r);
      }
      removed += sp.end - sp.start;
      r_idx = sp.reloc_end;
    }
    for (; r_idx < g->bodyrelocs.n; r_idx++) {
      WR r = g->bodyrelocs.p[r_idx];
      r.offset = base + (unsigned)(r.offset - removed);
      wradd(&g->relocs, r);
    }
  }
  wasm_cg_wn(&g->code, body.p, body.n);
  free(body.p);
  free(g->body.p);
  g->body = (WB){0};
  g->localtypes.n = 0;
  g->bodyrelocs.n = 0;
}

/* Inlining rebuilds only live bodies and their local/child tables. Dead
   function metadata still refers to the original tables and must not be emitted. */
static bool wasm_function_live(const DynIrProgram *ir, size_t i) {
  return (!ir->live.functions || ir->live.functions[i]) &&
         !(ir->functions[i].generic && !ir->functions[i].instance);
}

static unsigned wasm_ssa_sig_cb(void *user, DynType ret, const DynType *args, unsigned n) {
  return signature((WG *)user, ret, args, n);
}

static void wasm_commit_ssa_body(WG *g, const WasmSsaBody *ssa_body) {
  /* Run-length encode contiguous identical local types. */
  WB body = {0};
  size_t groups = 0;
  for (size_t i = 0; i < ssa_body->local_count; ) {
    unsigned char vt = ssa_body->local_types[i];
    while (i < ssa_body->local_count && ssa_body->local_types[i] == vt) ++i;
    ++groups;
  }
  wu(&body, groups);
  for (size_t i = 0; i < ssa_body->local_count; ) {
    unsigned char vt = ssa_body->local_types[i];
    size_t start = i;
    while (i < ssa_body->local_count && ssa_body->local_types[i] == vt) ++i;
    wu(&body, i - start);
    wb(&body, vt);
  }
  unsigned prefix = (unsigned)body.n;
  if (ssa_body->code_len) wasm_cg_wn(&body, ssa_body->code, ssa_body->code_len);
  wb(&body, 0x0b);
  wu(&g->code, body.n);
  unsigned base = (unsigned)g->code.n + prefix;
  for (size_t i = 0; i < ssa_body->reloc_count; ++i) {
    WasmSsaReloc r = ssa_body->relocs[i];
    wradd(&g->relocs, (WR){r.type, base + r.offset, r.symbol, r.addend});
  }
  wasm_cg_wn(&g->code, body.p, body.n);
  free(body.p);
}

static int wasm_object_impl(const DynSource *source, const DynIrProgram *ir,
                            const char *path, bool debug, bool report, bool assembly) {
  WG g = {.ir = ir, .source = source};
  size_t nf = ir->function_count;
  g.fn_symbol = calloc(nf, sizeof(unsigned));
  g.fn_index = calloc(nf, sizeof(unsigned));
  g.fn_type = calloc(nf, sizeof(unsigned));
  g.fn_mv = calloc(nf + 1, sizeof(uint8_t));
  g.global_symbol = calloc(ir->global_count, sizeof(unsigned));
  g.string_symbol = calloc(ir->string_count, sizeof(unsigned));
  g.localoffset = calloc(ir->local_count, sizeof(unsigned));
  g.localalias = calloc(ir->local_count, sizeof(unsigned));
  g.captured = calloc(ir->expression_count, sizeof(unsigned));
  g.captured_gen = calloc(ir->expression_count, sizeof(uint32_t));
  g.defers = calloc(ir->statement_count + 1, sizeof(uint32_t));
  g.loops = calloc(ir->statement_count + 1, sizeof(WLoop));
  if (!g.fn_symbol || !g.fn_index || !g.fn_type || !g.captured || !g.captured_gen || !g.defers ||
      !g.loops)
    wasm_cg_allocation_failure();
  for (size_t i = 0; i < nf; i++)
    g.fn_symbol[i] = UINT32_MAX;
  for (size_t i = 0; i < ir->local_count; i++)
    g.localalias[i] = UINT32_MAX;
  bool browser = !strcmp(dyn_context_target(&source->context)->kernel, "browser");
  bool rt = source->context.runtime_support;
  unsigned imported = 0, defined = 0;
  size_t existing_browser_console = nf;
  for (size_t i = 0; i < nf; i++) {
    const DynIrFunction *f = &ir->functions[i];
    if (!wasm_function_live(ir, i))
      continue;
    if (f->foreign) {
      g.fn_index[i] = imported++;
      if (browser && f->link_name && !strcmp(f->link_name, "browser_console_write"))
        existing_browser_console = i;
    } else
      defined++;
  }
  unsigned next = imported;
  for (size_t i = 0; i < nf; i++) {
    const DynIrFunction *f = &ir->functions[i];
    if (!wasm_function_live(ir, i))
      continue;
    if (!f->foreign)
      g.fn_index[i] = next++;
  }
  g.init_index = next;
  /* Identify strictly internal release functions whose sret return flattens cleanly
     into 2..4 scalar Wasm multi-value stack results (eliminating sret frames). */
  if (!debug && !rt && g.fn_mv) {
    uint8_t *addr_taken = calloc(nf + 1, 1);
    if (addr_taken) {
      for (size_t ei = 0; ei < ir->expression_count; ++ei) {
        if (ir->expressions[ei].kind == DYN_EXPR_FUNCTION && ir->expressions[ei].integer < nf)
          addr_taken[ir->expressions[ei].integer] = 1;
      }
      for (size_t i = 0; i < nf; ++i) {
        const DynIrFunction *f = &ir->functions[i];
        if (!wasm_function_live(ir, i) || f->foreign || f->exported || f->is_main || f->variadic)
          continue;
        if (f->is_public && f->module_owner == 0) continue;
        if (addr_taken[i]) continue;
        WasmMvLeaf leaves[4];
        unsigned lc = 0;
        if (wasm_mv_leaves(ir, f->return_type, leaves, &lc))
          g.fn_mv[i] = (uint8_t)lc;
      }
      free(addr_taken);
    }
  }
  for (size_t i = 0; i < nf; i++) {
    const DynIrFunction *f = &ir->functions[i];
    if (!wasm_function_live(ir, i))
      continue;
    unsigned n = f->param_count + (f->variadic && !f->foreign ? 2 : 0);
    DynType *args = calloc(n + 1, sizeof(*args));
    for (unsigned j = 0; j < f->param_count; j++)
      args[j] = ir->params[f->param_start + j].type;
    if (n > f->param_count) {
      args[n - 2] = DYN_TYPE_RAWPTR;
      args[n - 1] = DYN_TYPE_USIZE;
    }
    g.fn_type[i] = signature_ex(&g, f->is_main ? DYN_TYPE_I32 : f->return_type,
                                g.fn_mv && g.fn_mv[i] != 0, args, n);
    free(args);
    /* A browser app's main is exported as "main" for its JavaScript glue
       to call after dyn_initialize; WASI's _start calls __original_main. */
    const char *name =
        f->is_main     ? (browser ? "main" : "__original_main")
        : (f->foreign || f->exported) && f->link_name ? f->link_name
        : f->symbol ? f->symbol
                       : f->name; /* Root functions keep their own names; others heap.io.println. */
    bool exp = !rt && (f->exported || (f->is_main && browser) ||
               (f->is_public && !f->foreign && f->module_owner == 0));
    unsigned sym_flags = f->foreign ? 0x10
                       : (rt && !f->is_public) ? 2
                       : exp ? 0x20
                       : 0;
    g.fn_symbol[i] = symbol(&g, name, 0, sym_flags, g.fn_index[i], 0, 0);
    if (f->foreign) {
      wstr(&g.imports, "env");
      wstr(&g.imports, name);
      wb(&g.imports, 0);
      wu(&g.imports, g.fn_type[i]);
      g.import_count++;
      if (i == existing_browser_console) {
        g.has_browser_console = true;
        g.browser_console_fn = g.fn_index[i];
        g.browser_console_sym = g.fn_symbol[i];
      }
    }
    if (exp)
      exportfn(&g, name, g.fn_index[i]);
  }
  unsigned init_type = 0;
  if (!rt) {
    init_type = signature(&g, DYN_TYPE_VOID, NULL, 0);
    g.init_symbol = symbol(&g, "dyn_initialize", 0, 0x20, g.init_index, 0, 0);
    exportfn(&g, "dyn_initialize", g.init_index);
  }
  wstr(&g.imports, "env");
  wstr(&g.imports, "__linear_memory");
  wb(&g.imports, 2);
  wb(&g.imports, 0);
  wu(&g.imports, 0);
  g.import_count++;
  wstr(&g.imports, "env");
  wstr(&g.imports, "__indirect_function_table");
  wb(&g.imports, 1);
  wb(&g.imports, 0x70);
  wb(&g.imports, 0);
  wu(&g.imports, 0);
  g.import_count++;
  wstr(&g.imports, "env");
  wstr(&g.imports, "__stack_pointer");
  wb(&g.imports, 3);
  wb(&g.imports, 0x7f);
  wb(&g.imports, 1);
  g.import_count++;
  g.stack_symbol = symbol(&g, "__stack_pointer", 2, 0x10, 0, 0, 0);
  g.stack_low_symbol = symbol(&g, "__stack_low", 1, 0x10, 0, 0, 0);
  if (!rt)
    g.guard_symbol = datasym(&g, ".dyn.initialized", 4, 4, NULL, 2);
  for (size_t i = 0; i < ir->global_count; i++) {
    DynIrGlobal *x = &ir->globals[i];
    const char *name = x->foreign ? x->link_name : x->symbol ? x->symbol : x->name;
    unsigned ga = wa(&g, x->type);
    if (x->alignment > ga) ga = x->alignment;
    g.global_symbol[i] =
        x->foreign ? symbol(&g, name, 1, 0x10, 0, 0, 0)
                   : datasym(&g, name, wsize(&g, x->type), ga,
                             NULL, x->is_public ? 0 : 2);
  }
  for (size_t i = 0; i < ir->string_count; i++) {
    char name[64];
    snprintf(name, sizeof(name), ".dyn.string.%zu", i);
    size_t slen = ir->strings[i].length;
    unsigned char *zbuf = malloc(slen + 1);
    if (!zbuf) wasm_cg_allocation_failure();
    if (slen) memcpy(zbuf, ir->strings[i].data, slen);
    zbuf[slen] = 0;
    g.string_symbol[i] = datasym(&g, name, (unsigned)(slen + 1), 1, zbuf, 2);
    free(zbuf);
  }
  static_literals(&g);
  wu(&g.code, rt ? defined : defined + 1);
  const char *ssa_env = getenv("DYN_WASM_SSA");
  bool use_ssa = !debug;
  if (ssa_env && *ssa_env) use_ssa = strcmp(ssa_env, "0") != 0;
  WasmSsaSession *ssa_sess = use_ssa
      ? wasm_ssa_begin(source, ir, g.fn_symbol, g.global_symbol, g.string_symbol,
                       g.static_literal, g.fn_mv, !rt, g.init_symbol, g.stack_symbol,
                       g.stack_low_symbol, g.has_browser_console, g.browser_console_sym,
                       debug)
      : NULL;
  for (size_t i = 0; i < nf; i++) {
    const DynIrFunction *f = &ir->functions[i];
    if (f->foreign || !wasm_function_live(ir, i))
      continue;
    g.fn_cur = i;
    if (ssa_sess) {
      WasmSsaBody ssa_body = {0};
      if (wasm_ssa_emit_function(ssa_sess, i, wasm_ssa_sig_cb, &g, &ssa_body)) {
        wasm_commit_ssa_body(&g, &ssa_body);
        wasm_ssa_body_free(&ssa_body);
        continue;
      }
      wasm_ssa_body_free(&ssa_body);
    }
    bool sr = (!g.fn_mv || !g.fn_mv[i]) &&
        wagg(&g, f->return_type) && wflat(&g, f->return_type) == DYN_TYPE_VOID;
    unsigned params = f->param_count + sr + (f->variadic ? 2 : 0);
    startbody(&g, f, params);
    g.return_ptr = 0;
    for (unsigned j = 0; j < f->local_count; j++) {
      unsigned id = f->local_start + j;
      g.localoffset[id] = frame_reserve(&g, wsize(&g, ir->locals[id].type),
                                        wa(&g, ir->locals[id].type));
    }
    for (unsigned j = 0; j < f->param_count; j++) {
      DynIrParam *a = &ir->params[f->param_start + j];
      unsigned p = wasm_cg_offset(&g, g.base, g.localoffset[a->local_id]);
      if (wagg(&g, a->type) && wflat(&g, a->type) != DYN_TYPE_VOID)
        wasm_cg_store(&g, p, j + sr, wflat(&g, a->type));
      else
        wasm_cg_store(&g, p, j + sr, a->type);
    }
    if (f->variadic) {
      unsigned p = wasm_cg_offset(&g, g.base, g.localoffset[f->variadic_local_id]);
      wasm_cg_store(&g, p, f->param_count + sr, DYN_TYPE_RAWPTR);
      wasm_cg_store(&g, wasm_cg_offset(&g, p, 4), f->param_count + sr + 1, DYN_TYPE_USIZE);
    }
    if (f->is_main) {
      wasm_cg_op(&g, 0x10);
      reloc(&g, 0, g.init_symbol, 0);
    }
    block(&g, f->body_start, f->body_count);
    restore(&g);
    if (f->is_main && f->return_type == DYN_TYPE_VOID)
      wasm_cg_icon(&g, 0, 0x7f);
    else if (f->return_type != DYN_TYPE_VOID)
      wasm_cg_op(&g, 0);
    finishbody(&g);
  }
  wasm_ssa_end(ssa_sess);
  if (!rt) {
    startbody(&g, NULL, 0);
    unsigned guardp = symaddr(&g, g.guard_symbol);
    unsigned initialized = wasm_cg_load(&g, guardp, DYN_TYPE_U32);
    wasm_cg_get(&g, initialized);
    wasm_cg_op(&g, 0x45);
    wasm_cg_begin(&g, 4, 0x40);
    wasm_cg_store(&g, guardp, wasm_cg_constant(&g, 1, 0x7f), DYN_TYPE_U32);
    /* Static literals first: a global's initializer may slice one. */
    for (size_t i = 0; i < ir->expression_count; i++) {
      unsigned data = g.static_literal[i];
      if (data == UINT32_MAX)
        continue;
      g.static_literal[i] = UINT32_MAX;
      unsigned v = expr(&g, (DynExprId)i);
      wasm_cg_store(&g, symaddr(&g, data), v, ir->expressions[i].type);
      g.static_literal[i] = data;
    }
    for (size_t j = 0; j < ir->global_init_count; j++) {
      unsigned i = ir->global_init_order[j];
      DynIrGlobal *x = &ir->globals[i];
      if (!x->foreign && x->initializer != DYN_NO_EXPR) {
        unsigned v = expr(&g, x->initializer);
        wasm_cg_store(&g, symaddr(&g, g.global_symbol[i]), v, x->type);
      }
    }
    wasm_cg_end(&g);
    restore(&g);
    finishbody(&g);
  }
  WB out = {0}, s = {0};
  wasm_cg_wn(&out, "\0asm\1\0\0\0", 8);
  wu(&s, g.type_count);
  wasm_cg_wn(&s, g.types.p, g.types.n);
  wsec(&out, 1, &s);
  wu(&s, g.import_count);
  wasm_cg_wn(&s, g.imports.p, g.imports.n);
  wsec(&out, 2, &s);
  wu(&s, rt ? defined : defined + 1);
  for (size_t i = 0; i < nf; i++)
    if (!ir->functions[i].foreign && wasm_function_live(ir, i))
      wu(&s, g.fn_type[i]);
  if (!rt)
    wu(&s, init_type);
  wsec(&out, 3, &s);
  wu(&s, g.export_count);
  wasm_cg_wn(&s, g.exports.p, g.exports.n);
  wsec(&out, 7, &s);
  unsigned code_section = 4;
  wasm_cg_wn(&s, g.code.p, g.code.n);
  wsec(&out, 10, &s);
  wu(&s, 1);
  wu(&s, 0);
  wb(&s, 0x41);
  ws(&s, 0);
  wb(&s, 0x0b);
  wu(&s, g.data.n);
  wasm_cg_wn(&s, g.data.p, g.data.n);
  wsec(&out, 11, &s);
  wstr(&s, "linking");
  wu(&s, 2);
  WB sub = {0};
  wu(&sub, 1);
  wstr(&sub, ".data");
  wu(&sub, 4);
  wu(&sub, 0);
  wb(&s, 5);
  wu(&s, sub.n);
  wasm_cg_wn(&s, sub.p, sub.n);
  free(sub.p);
  sub = (WB){0};
  wu(&sub, g.ns);
  for (size_t i = 0; i < g.ns; i++) {
    WSym *x = &g.symbols[i];
    wb(&sub, x->kind);
    wu(&sub, x->flags);
    if (x->kind == 1) {
      wstr(&sub, x->name);
      if (!(x->flags & 0x10)) {
        wu(&sub, 0);
        wu(&sub, x->offset);
        wu(&sub, x->size);
      }
    } else {
      wu(&sub, x->index);
      if (!(x->flags & 0x10))
        wstr(&sub, x->name);
    }
  }
  wb(&s, 8);
  wu(&s, sub.n);
  wasm_cg_wn(&s, sub.p, sub.n);
  free(sub.p);
  wsec(&out, 0, &s);
  wstr(&s, "reloc.CODE");
  wu(&s, code_section);
  wu(&s, g.relocs.n);
  for (size_t i = 0; i < g.relocs.n; i++) {
    WR *r = &g.relocs.p[i];
    wu(&s, r->type);
    wu(&s, r->offset);
    wu(&s, r->symbol);
    if (r->type == 4)
      ws(&s, r->addend);
  }
  wsec(&out, 0, &s);
  size_t len = strlen(path);
  char *imports = malloc(len + 9);
  memcpy(imports, path, len);
  memcpy(imports + len, ".imports", 9);
  WB allowed = {0};
  if (!strcmp(dyn_context_target(&source->context)->kernel, "wasi")) {
    const char *wasi = "wasi_proc_exit\nwasi_fd_write\nwasi_fd_read\nwasi_fd_"
                       "close\nwasi_args_sizes_get\nwasi_args_get\nwasi_path_"
                       "open\nwasi_random_get\nwasi_clock_time_get\n";
    wasm_cg_wn(&allowed, wasi, strlen(wasi));
  }
  for (size_t i = 0; i < nf; i++)
    if (ir->functions[i].foreign) {
      const char *name = ir->functions[i].link_name ? ir->functions[i].link_name
                                                    : ir->functions[i].name;
      wasm_cg_wn(&allowed, name, strlen(name));
      wb(&allowed, '\n');
    }
  bool ok = !g.failed && (assembly ? wasm_assembly_write(&g, path, init_type)
            : backend_write_object(imports, allowed.p, allowed.n) &&
              backend_write_object(path, out.p, out.n));
  free(imports);
  free(allowed.p);
  if (!ok && report)
    fprintf(stderr, "error: independent Wasm object emission failed\n");
  for (size_t i = 0; i < g.ns; i++)
    free(g.symbols[i].name);
  free(g.symbols);
  free(g.fn_symbol);
  free(g.fn_index);
  free(g.fn_type);
  free(g.global_symbol);
  free(g.string_symbol);
  free(g.localoffset);
  free(g.localalias);
  free(g.captured);
  free(g.captured_gen);
  free(g.restores);
  free(g.static_literal);
  free(g.defers);
  free(g.loops);
  free(g.types.p);
  free(g.imports.p);
  free(g.exports.p);
  free(g.code.p);
  free(g.data.p);
  free(g.localtypes.p);
  free(g.relocs.p);
  free(g.bodyrelocs.p);
  free(g.fn_mv);
  free(out.p);
  return ok ? 0 : 2;
}

static int wasm_emit(const DynSource *source, const DynIrProgram *ir,
                     const char *path, bool debug, bool report, bool assembly) {
  WHeap *heap = wasm_heap_new();
  if (!heap) {
    if (report)
      fprintf(stderr, "error: Wasm compiler allocation failed\n");
    return 2;
  }
  heap->previous = wasm_heap;
  wasm_heap = heap;
  int result;
  if (setjmp(heap->failure)) {
    if (report)
      fprintf(stderr, "error: Wasm compiler allocation failed\n");
    result = 2;
  } else
    result = wasm_object_impl(source, ir, path, debug, report, assembly);
  wasm_heap = heap->previous;
  wasm_heap_destroy(heap);
  return result;
}

int dyn_wasm_object(const DynSource *source, const DynIrProgram *ir, const char *path, bool debug, bool report) {
  return wasm_emit(source, ir, path, debug, report, false);
}

int dyn_wasm_assembly(const DynSource *source, const DynIrProgram *ir, const char *path, bool debug, bool report) {
  return wasm_emit(source, ir, path, debug, report, true);
}
