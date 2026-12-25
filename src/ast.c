#include "ast_internal.h"


bool dyn_span_text_equal(DynSpan a, DynSpan b, const DynSource *s) {
  return a.end_byte - a.start_byte == b.end_byte - b.start_byte &&
         !memcmp(s->text + a.start_byte, s->text + b.start_byte,
                 a.end_byte - a.start_byte);
}
static const char *module_source_path(const DynSource *source, size_t offset) {
  size_t first = 0, end = source->map_count;
  while (first < end) {
    size_t middle = first + (end - first) / 2;
    const DynSourceMap *map = &source->maps[middle];
    if (offset < map->start)
      end = middle;
    else if (offset > map->end)
      first = middle + 1;
    else
      return map->path;
  }
  return source->path;
}
/* Module-qualified uses ("alias.member") resolve through the use's module
   import table; unqualified uses see declarations in their own module or the
   compiler prelude. */
bool dyn_module_name_equal(DynSpan use, DynSpan declaration,
                           const DynSource *source) {
  const char *dp = source->text + declaration.start_byte;
  size_t dn = declaration.end_byte - declaration.start_byte;
  if (source->modules.count) {
    uint32_t use_mod;
    const char *un;
    size_t ul;
    if (!dyn_source_resolve_name(source, use.start_byte, use.end_byte, &use_mod, &un, &ul))
      return false;
    if (ul != dn || memcmp(un, dp, dn))
      return false;
    uint32_t decl_mod = dyn_source_module_at(source, declaration.start_byte);
    if (decl_mod == DYN_MODULE_PRELUDE)
      return un == source->text + use.start_byte;
    return use_mod == decl_mod;
  }
  if (!dyn_span_text_equal(use, declaration, source))
    return false;
  /* Compiler-generated reflection declarations precede every source map. */
  if (source->map_count && declaration.start_byte < source->maps[0].start)
    return true;
  if (dyn_module_prefix_length(source->text + use.start_byte, use.end_byte - use.start_byte))
    return true;
  const char *a = module_source_path(source, use.start_byte);
  const char *b = module_source_path(source, declaration.start_byte);
  if (a == b || !a || !b)
    return true;
  const char *ae = strrchr(a, '/'), *be = strrchr(b, '/');
  size_t an = ae ? (size_t)(ae - a) : 0;
  size_t bn = be ? (size_t)(be - b) : 0;
  return an == bn && !memcmp(a, b, an);
}
uint32_t dyn_name_index_find(DynNameIndex *index, const void *names, size_t stride,
                             size_t count, DynSpan name, const DynSource *s,
                             bool module, bool *failed) {
  if (!count) return UINT32_MAX;
  if (count >= 8 && !*failed) {
    if (count > index->capacity / 2) {
      size_t capacity = 16;
      while (capacity / 2 < count && capacity <= SIZE_MAX / 2) capacity *= 2;
      if (capacity / 2 < count || capacity > SIZE_MAX / sizeof(DynNameSlot)) {
        *failed = true;
      } else {
        DynNameSlot *slots = calloc(capacity, sizeof(*slots));
        if (!slots) { *failed = true; }
        else {
          free(index->slots);
          *index = (DynNameIndex){slots, 0, capacity, false};
        }
      }
    }
    if (!*failed) {
      size_t mask = index->capacity - 1;
      bool mod_table = module && s->modules.count > 0;
      for (size_t i = index->count; i < count; ++i) {
        DynSpan d = ast_index_span(names, stride, i);
        uint64_t h = ast_bytes_hash(s->text + d.start_byte, d.end_byte - d.start_byte);
        uint32_t dm = 0;
        if (mod_table) {
          dm = dyn_source_module_at(s, d.start_byte);
          if (dm == DYN_MODULE_PRELUDE) index->has_prelude = true;
          h = ast_mix_mod(h, dm);
        }
        uint32_t h32 = (uint32_t)(h ^ (h >> 32));
        size_t pos = (size_t)h & mask;
        while (index->slots[pos].id) pos = (pos + 1) & mask;
        index->slots[pos] = (DynNameSlot){h32, (uint32_t)i + 1, dm};
      }
      index->count = count;
      if (mod_table) {
        uint32_t use_mod;
        const char *un;
        size_t ul;
        if (!dyn_source_resolve_name(s, name.start_byte, name.end_byte, &use_mod, &un, &ul))
          return UINT32_MAX;
        uint64_t base_h = ast_bytes_hash(un, ul);
        return ast_name_index_find_mod(index, names, stride, s, use_mod, un, ul, base_h,
                                       un == s->text + name.start_byte);
      }
      uint64_t h = ast_bytes_hash(s->text + name.start_byte, name.end_byte - name.start_byte);
      uint32_t h32 = (uint32_t)(h ^ (h >> 32));
      for (size_t pos = (size_t)h & mask; index->slots[pos].id; pos = (pos + 1) & mask) {
        if (index->slots[pos].hash != h32) continue;
        uint32_t id = index->slots[pos].id - 1;
        DynSpan declaration = ast_index_span(names, stride, id);
        if (module ? dyn_module_name_equal(name, declaration, s)
                   : dyn_span_text_equal(name, declaration, s))
          return id;
      }
      return UINT32_MAX;
    }
  }
  if (module && s->modules.count > 0) {
    uint32_t use_mod;
    const char *un;
    size_t ul;
    if (!dyn_source_resolve_name(s, name.start_byte, name.end_byte, &use_mod, &un, &ul))
      return UINT32_MAX;
    bool unqualified = un == s->text + name.start_byte;
    for (uint32_t i = 0; i < count; ++i) {
      DynSpan declaration = ast_index_span(names, stride, i);
      if (declaration.end_byte - declaration.start_byte != ul ||
          memcmp(s->text + declaration.start_byte, un, ul))
        continue;
      uint32_t decl_mod = dyn_source_module_at(s, declaration.start_byte);
      if (decl_mod == use_mod || (decl_mod == DYN_MODULE_PRELUDE && unqualified))
        return i;
    }
    return UINT32_MAX;
  }
  for (uint32_t i = 0; i < count; ++i) {
    DynSpan declaration = ast_index_span(names, stride, i);
    if (module ? dyn_module_name_equal(name, declaration, s)
               : dyn_span_text_equal(name, declaration, s)) return i;
  }
  return UINT32_MAX;
}
static void ast_name_index_free(DynNameIndex *index) {
  free(index->slots);
}
const char *dyn_type_name(DynType t) {
  static const char *names[] = {
      "<infer>", "<error>", "void",       "bool",   "i8",    "i16",   "i32",
      "i64",     "u8",      "u16",        "u32",    "u64",   "isize", "usize",
      "f32",     "f64",     "str",        "rawptr", "any",   "i128",  "u128",
      "u8x16",   "i8x16",      "u16x8",  "i16x8", "u32x4", "i32x4",
      "u64x2",   "i64x2",   "f32x4",      "f64x2",  "cstr",  "region"};
  return t < DYN_TYPE_STRUCT_BASE ? names[t]
         : dyn_type_is_enum(t)    ? "enum"
         : dyn_type_is_pointer(t) ? "pointer"
         : dyn_type_is_array(t)   ? "array"
         : dyn_type_is_slice(t)   ? "slice"
                                  : "struct";
}
/* Errors inside a module with no source file for the target, such as a
   signature naming a type only another target's file declares, share that
   cause: report it once per module, as sema does for bodies. */
static _Thread_local char lowering_gap_module[4096];
void ast_diagnostic_span(DynSpan p, const DynSource *s, unsigned *errors,
                            const char *message) {
  char name[4096];
  if (dyn_source_target_gap(s, p.start_byte, name, sizeof(name))) {
    if (!strcmp(lowering_gap_module, name)) {
      ++*errors;
      return;
    }
    memcpy(lowering_gap_module, name, strlen(name) + 1);
    char gap[5300];
    if (!dyn_source_target_message(s, p.start_byte, gap, sizeof(gap)))
      snprintf(gap, sizeof(gap), "%s is not available for target %s", name, dyn_context_target(&s->context)->name);
    dyn_diagnostic_source("error", s, p.start_byte, p.end_byte, gap);
    ++*errors;
    return;
  }
  /* A type already reported as unknown shows as <error>: what follows from
     it adds nothing the reader can act on. */
  if (!(*errors && strstr(message, "<error>")))
    dyn_diagnostic_source("error", s, p.start_byte, p.end_byte, message);
  ++*errors;
}
#define diagnostic(n, s, e, m) ast_diagnostic_span((n), (s), (e), (m))
bool ast_reserve_expr(DynAstProgram *a) {
  if (a->expression_count < a->expression_capacity) {
    return true;
  }
  size_t c = a->expression_capacity ? a->expression_capacity * 2 : 32;
  void *p = realloc(a->expressions, c * sizeof(*a->expressions));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->expressions = p;
  a->expression_capacity = c;
  return true;
}
bool ast_reserve_stmt(DynAstProgram *a) {
  if (a->statement_count < a->statement_capacity) {
    return true;
  }
  size_t c = a->statement_capacity ? a->statement_capacity * 2 : 16;
  void *p = realloc(a->statements, c * sizeof(*a->statements));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->statements = p;
  a->statement_capacity = c;
  return true;
}
bool ast_reserve_pattern(DynAstProgram *a) {
  if (a->pattern_count < a->pattern_capacity) {
    return true;
  }
  size_t c = a->pattern_capacity ? a->pattern_capacity * 2 : 16;
  void *p = realloc(a->patterns, c * sizeof(*a->patterns));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->patterns = p;
  a->pattern_capacity = c;
  return true;
}
bool ast_reserve_case_arm(DynAstProgram *a) {
  if (a->case_arm_count < a->case_arm_capacity) {
    return true;
  }
  size_t c = a->case_arm_capacity ? a->case_arm_capacity * 2 : 8;
  void *p = realloc(a->case_arms, c * sizeof(*a->case_arms));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->case_arms = p;
  a->case_arm_capacity = c;
  return true;
}
bool ast_reserve_child(DynAstProgram *a) {
  if (a->child_count < a->child_capacity) {
    return true;
  }
  size_t c = a->child_capacity ? a->child_capacity * 2 : 32;
  void *p = realloc(a->children, c * sizeof(*a->children));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->children = p;
  a->child_capacity = c;
  return true;
}
bool ast_reserve_item(DynAstProgram *a) {
  if (a->item_count < a->item_capacity) {
    return true;
  }
  size_t c = a->item_capacity ? a->item_capacity * 2 : 32;
  void *p = realloc(a->items, c * sizeof(*a->items));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->items = p;
  a->item_capacity = c;
  return true;
}
bool ast_reserve_items(DynAstProgram *a, size_t count) {
  while (a->item_count + count > a->item_capacity) {
    size_t c = a->item_capacity ? a->item_capacity * 2 : 32;
    if (c < a->item_count + count)
      c = a->item_count + count;
    void *p = realloc(a->items, c * sizeof(*a->items));
    if (!p) {
      a->allocation_failed = true;
      return false;
    }
    a->items = p;
    a->item_capacity = c;
  }
  return true;
}
bool ast_reserve_field(DynAstProgram *a) {
  if (a->field_count < a->field_capacity) {
    return true;
  }
  size_t c = a->field_capacity ? a->field_capacity * 2 : 32;
  void *p = realloc(a->fields, c * sizeof(*a->fields));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->fields = p;
  a->field_capacity = c;
  return true;
}
bool ast_reserve_struct(DynAstProgram *a) {
  if (a->struct_count < a->struct_capacity) {
    return true;
  }
  size_t c = a->struct_capacity ? a->struct_capacity * 2 : 8;
  void *p = realloc(a->structs, c * sizeof(*a->structs));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->structs = p;
  a->struct_capacity = c;
  return true;
}
bool ast_reserve_enum(DynAstProgram *a) {
  if (a->enum_count < a->enum_capacity) {
    return true;
  }
  size_t c = a->enum_capacity ? a->enum_capacity * 2 : 8;
  void *p = realloc(a->enums, c * sizeof(*a->enums));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->enums = p;
  a->enum_capacity = c;
  return true;
}
bool ast_reserve_variant(DynAstProgram *a) {
  if (a->variant_count < a->variant_capacity) {
    return true;
  }
  size_t c = a->variant_capacity ? a->variant_capacity * 2 : 16;
  void *p = realloc(a->variants, c * sizeof(*a->variants));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->variants = p;
  a->variant_capacity = c;
  return true;
}
static bool reserve_variants(DynAstProgram *a, size_t extra) {
  if (a->variant_count + extra <= a->variant_capacity) return true;
  size_t c = a->variant_capacity ? a->variant_capacity * 2 : 16;
  while (c < a->variant_count + extra) c *= 2;
  void *p = realloc(a->variants, c * sizeof(*a->variants));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }
  a->variants = p;
  a->variant_capacity = c;
  return true;
}
bool ast_reserve_param(DynAstProgram *a) {
  if (a->param_count < a->param_capacity) {
    return true;
  }
  size_t c = a->param_capacity ? a->param_capacity * 2 : 16;
  void *p = realloc(a->params, c * sizeof(*a->params));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->params = p;
  a->param_capacity = c;
  return true;
}
bool ast_reserve_function(DynAstProgram *a) {
  if (a->function_count < a->function_capacity) {
    return true;
  }
  size_t c = a->function_capacity ? a->function_capacity * 2 : 8;
  void *p = realloc(a->functions, c * sizeof(*a->functions));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->functions = p;
  a->function_capacity = c;
  return true;
}
bool ast_reserve_global(DynAstProgram *a) {
  if (a->global_count < a->global_capacity) {
    return true;
  }
  size_t c = a->global_capacity ? a->global_capacity * 2 : 8;
  void *p = realloc(a->globals, c * sizeof(*a->globals));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->globals = p;
  a->global_capacity = c;
  return true;
}
static bool reserve_pointer(DynAstProgram *a) {
  if (a->pointer_count < a->pointer_capacity) {
    return true;
  }
  size_t c = a->pointer_capacity ? a->pointer_capacity * 2 : 8;
  void *p = realloc(a->pointers, c * sizeof(*a->pointers));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->pointers = p;
  a->pointer_capacity = c;
  return true;
}
static bool reserve_array(DynAstProgram *a) {
  if (a->array_count < a->array_capacity) {
    return true;
  }
  size_t c = a->array_capacity ? a->array_capacity * 2 : 8;
  void *p = realloc(a->arrays, c * sizeof(*a->arrays));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->arrays = p;
  a->array_capacity = c;
  return true;
}
static bool reserve_slice(DynAstProgram *a) {
  if (a->slice_count < a->slice_capacity) {
    return true;
  }
  size_t c = a->slice_capacity ? a->slice_capacity * 2 : 8;
  void *p = realloc(a->slices, c * sizeof(*a->slices));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->slices = p;
  a->slice_capacity = c;
  return true;
}
bool ast_reserve_string(DynAstProgram *a) {
  if (a->string_count < a->string_capacity) {
    return true;
  }
  size_t c = a->string_capacity ? a->string_capacity * 2 : 8;
  void *p = realloc(a->strings, c * sizeof(*a->strings));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->strings = p;
  a->string_capacity = c;
  return true;
}
static bool reserve_fn_type(DynAstProgram *a) {
  if (a->fn_type_count < a->fn_type_capacity) {
    return true;
  }
  size_t c = a->fn_type_capacity ? a->fn_type_capacity * 2 : 8;
  void *p = realloc(a->fn_types, c * sizeof(*a->fn_types));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->fn_types = p;
  a->fn_type_capacity = c;
  return true;
}
static bool reserve_fn_type_params(DynAstProgram *a, size_t extra) {
  if (a->fn_type_param_count + extra <= a->fn_type_param_capacity) {
    return true;
  }
  size_t c = a->fn_type_param_capacity ? a->fn_type_param_capacity * 2 : 16;
  while (c < a->fn_type_param_count + extra)
    c *= 2;
  void *p = realloc(a->fn_type_params, c * sizeof(*a->fn_type_params));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->fn_type_params = p;
  a->fn_type_param_capacity = c;
  return true;
}
bool ast_reserve_alias(DynAstProgram *a) {
  if (a->alias_count < a->alias_capacity) {
    return true;
  }
  size_t c = a->alias_capacity ? a->alias_capacity * 2 : 8;
  void *p = realloc(a->aliases, c * sizeof(*a->aliases));
  if (!p) {
    a->allocation_failed = true;
    return false;
  }

  a->aliases = p;
  a->alias_capacity = c;
  return true;
}
bool ast_reserve_meta(DynAstProgram *a) {
  if (a->meta_count < a->meta_capacity) return true;
  size_t c = a->meta_capacity ? a->meta_capacity * 2 : 16;
  void *p = realloc(a->metas, c * sizeof(*a->metas));
  if (!p) { a->allocation_failed = true; return false; }
  a->metas = p;
  a->meta_capacity = c;
  return true;
}
bool ast_push_constraint_type(DynAstProgram *a, DynType t) {
  if (a->constraint_type_count == a->constraint_type_capacity) {
    size_t c = a->constraint_type_capacity ? a->constraint_type_capacity * 2 : 16;
    void *p = realloc(a->constraint_types, c * sizeof(*a->constraint_types));
    if (!p) { a->allocation_failed = true; return false; }
    a->constraint_types = p;
    a->constraint_type_capacity = c;
  }
  a->constraint_types[a->constraint_type_count++] = t;
  return true;
}
bool ast_push_constraint_meta(DynAstProgram *a, DynType t) {
  if (a->constraint_meta_count == a->constraint_meta_capacity) {
    size_t c = a->constraint_meta_capacity ? a->constraint_meta_capacity * 2 : 8;
    void *p = realloc(a->constraint_metas, c * sizeof(*a->constraint_metas));
    if (!p) { a->allocation_failed = true; return false; }
    a->constraint_metas = p;
    a->constraint_meta_capacity = c;
  }
  a->constraint_metas[a->constraint_meta_count++] = t;
  return true;
}
bool ast_push_type_set_member(DynAstProgram *a, DynType t) {
  if (a->type_set_member_count == a->type_set_member_capacity) {
    size_t c = a->type_set_member_capacity ? a->type_set_member_capacity * 2 : 16;
    void *p = realloc(a->type_set_members, c * sizeof(*a->type_set_members));
    if (!p) { a->allocation_failed = true; return false; }
    a->type_set_members = p;
    a->type_set_member_capacity = c;
  }
  a->type_set_members[a->type_set_member_count++] = t;
  return true;
}
/* Lightweight thread-local hash indexes for hot type-interning tables.
   Activated once a table reaches 32 entries; falls back cleanly to linear scan
   on OOM so fault-injection tests never observe extra failures. */
typedef struct {
  const DynAstProgram *owner;
  uint32_t *slots; /* index + 1; 0 = empty */
  size_t capacity;
  size_t indexed;
} AstTypeHash;

static _Thread_local AstTypeHash ast_ptr_hash, ast_arr_hash, ast_slice_hash,
    ast_fn_hash, ast_fallible_hash, ast_dyn_array_hash, ast_map_entry_hash, ast_map_hash;

static void ast_type_hash_clear(AstTypeHash *h) {
  free(h->slots);
  *h = (AstTypeHash){0};
}
void ast_type_hashes_reset(void) {
  ast_type_hash_clear(&ast_ptr_hash);
  ast_type_hash_clear(&ast_arr_hash);
  ast_type_hash_clear(&ast_slice_hash);
  ast_type_hash_clear(&ast_fn_hash);
  ast_type_hash_clear(&ast_fallible_hash);
  ast_type_hash_clear(&ast_dyn_array_hash);
  ast_type_hash_clear(&ast_map_entry_hash);
  ast_type_hash_clear(&ast_map_hash);
}
static inline uint64_t ast_mix_u64(uint64_t x) {
  x ^= x >> 30;
  x *= UINT64_C(0xbf58476d1ce4e5b9);
  x ^= x >> 27;
  x *= UINT64_C(0x94d049bb133111eb);
  return x ^ (x >> 31);
}
static bool ast_type_hash_prepare(AstTypeHash *h, const DynAstProgram *a, size_t count) {
  if (count < 32) return false;
  if (h->owner != a || h->indexed > count) {
    h->owner = a;
    h->indexed = 0;
    if (h->slots) memset(h->slots, 0, h->capacity * sizeof(*h->slots));
  }
  if (count * 2 >= h->capacity) {
    size_t ncap = h->capacity ? h->capacity : 64;
    while (ncap <= count * 2 && ncap <= SIZE_MAX / 2) ncap *= 2;
    if (ncap <= count * 2 || ncap > SIZE_MAX / sizeof(*h->slots)) return false;
    uint32_t *slots = calloc(ncap, sizeof(*slots));
    if (!slots) return false;
    free(h->slots);
    h->slots = slots;
    h->capacity = ncap;
    h->indexed = 0;
  }
  return h->slots != NULL;
}
static inline void ast_type_hash_insert(AstTypeHash *h, uint64_t key_hash, uint32_t idx) {
  size_t mask = h->capacity - 1;
  size_t pos = (size_t)key_hash & mask;
  while (h->slots[pos]) pos = (pos + 1) & mask;
  h->slots[pos] = idx + 1;
}
static inline uint64_t ast_hash_pair(uint64_t a, uint64_t b) {
  return ast_mix_u64(a ^ ast_mix_u64(b + UINT64_C(0x9e3779b97f4a7c15)));
}
static uint64_t ast_hash_fn_type(const DynType *params, uint32_t count, DynType result,
                                 bool variadic, bool in_region) {
  uint64_t h = ast_hash_pair(result, ((uint64_t)count << 2) | ((uint64_t)variadic << 1) | (uint64_t)in_region);
  for (uint32_t i = 0; i < count; ++i)
    h = ast_hash_pair(h, params[i]);
  return h;
}
DynType ast_intern_pointer(DynAstProgram *a, DynType pointee,
                              bool is_const) {
  if (ast_type_hash_prepare(&ast_ptr_hash, a, a->pointer_count)) {
    for (size_t i = ast_ptr_hash.indexed; i < a->pointer_count; ++i)
      ast_type_hash_insert(&ast_ptr_hash, ast_hash_pair(a->pointers[i].pointee, a->pointers[i].is_const), (uint32_t)i);
    ast_ptr_hash.indexed = a->pointer_count;
    size_t mask = ast_ptr_hash.capacity - 1;
    for (size_t pos = (size_t)ast_hash_pair(pointee, is_const) & mask; ast_ptr_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = ast_ptr_hash.slots[pos] - 1;
      if (a->pointers[i].pointee == pointee && a->pointers[i].is_const == is_const)
        return DYN_TYPE_POINTER_BASE + i;
    }
  } else {
    for (uint32_t i = 0; i < a->pointer_count; ++i)
      if (a->pointers[i].pointee == pointee &&
          a->pointers[i].is_const == is_const) {
        return DYN_TYPE_POINTER_BASE + i;
      }
  }
  if (a->pointer_count >= DYN_TYPE_ARRAY_BASE - DYN_TYPE_POINTER_BASE) {
    a->type_capacity_exceeded = true;
    return DYN_TYPE_ERROR;
  }
  if (!reserve_pointer(a)) {
    return DYN_TYPE_ERROR;
  }
  a->pointers[a->pointer_count] = (DynAstPointer){pointee, is_const};
  return DYN_TYPE_POINTER_BASE + a->pointer_count++;
}
DynType ast_intern_array(DynAstProgram *a, DynType element,
                            uint64_t length) {
  if (ast_type_hash_prepare(&ast_arr_hash, a, a->array_count)) {
    for (size_t i = ast_arr_hash.indexed; i < a->array_count; ++i)
      if (!a->arrays[i].is_open_extent)
        ast_type_hash_insert(&ast_arr_hash, ast_hash_pair(a->arrays[i].element, a->arrays[i].length), (uint32_t)i);
    ast_arr_hash.indexed = a->array_count;
    size_t mask = ast_arr_hash.capacity - 1;
    for (size_t pos = (size_t)ast_hash_pair(element, length) & mask; ast_arr_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = ast_arr_hash.slots[pos] - 1;
      if (!a->arrays[i].is_open_extent && a->arrays[i].element == element && a->arrays[i].length == length)
        return DYN_TYPE_ARRAY_BASE + i;
    }
  } else {
    for (uint32_t i = 0; i < a->array_count; ++i)
      if (!a->arrays[i].is_open_extent && a->arrays[i].element == element && a->arrays[i].length == length) {
        return DYN_TYPE_ARRAY_BASE + i;
      }
  }
  if (a->array_count >= DYN_TYPE_SLICE_BASE - DYN_TYPE_ARRAY_BASE) {
    a->type_capacity_exceeded = true;
    return DYN_TYPE_ERROR;
  }
  if (!reserve_array(a)) {
    return DYN_TYPE_ERROR;
  }
  a->arrays[a->array_count] = (DynAstArray){.element = element, .length = length};
  return DYN_TYPE_ARRAY_BASE + a->array_count++;
}
DynType ast_intern_open_array(DynAstProgram *a, DynType element, DynAstCompactRef extent_expr, DynType const_param) {
  if (a->array_count >= DYN_TYPE_SLICE_BASE - DYN_TYPE_ARRAY_BASE) {
    a->type_capacity_exceeded = true;
    return DYN_TYPE_ERROR;
  }
  if (!reserve_array(a)) {
    return DYN_TYPE_ERROR;
  }
  a->arrays[a->array_count] = (DynAstArray){
      .element = element,
      .length = 0,
      .extent_expr = extent_expr,
      .const_param = const_param,
      .is_open_extent = true,
  };
  return DYN_TYPE_ARRAY_BASE + a->array_count++;
}
bool ast_is_const_param_type(DynType t) {
  return t == DYN_TYPE_BOOL || (t >= DYN_TYPE_I8 && t <= DYN_TYPE_USIZE);
}
DynType ast_intern_const_val(DynAstProgram *a, DynType type, uint64_t value) {
  for (uint32_t i = 0; i < a->const_val_count; ++i)
    if (a->const_vals[i].type == type && a->const_vals[i].value == value)
      return DYN_TYPE_CONST_BASE + i;
  if (a->const_val_count >= 0x07ffffffu) {
    a->type_capacity_exceeded = true;
    return DYN_TYPE_ERROR;
  }
  if (a->const_val_count == a->const_val_capacity) {
    size_t c = a->const_val_capacity ? a->const_val_capacity * 2 : 16;
    void *p = realloc(a->const_vals, c * sizeof(*a->const_vals));
    if (!p) { a->allocation_failed = true; return DYN_TYPE_ERROR; }
    a->const_vals = p;
    a->const_val_capacity = c;
  }
  uint32_t idx = (uint32_t)a->const_val_count++;
  a->const_vals[idx] = (DynAstConstVal){.type = type, .value = value};
  return DYN_TYPE_CONST_BASE + idx;
}
DynType ast_intern_slice(DynAstProgram *a, DynType element, bool is_const) {
  if (ast_type_hash_prepare(&ast_slice_hash, a, a->slice_count)) {
    for (size_t i = ast_slice_hash.indexed; i < a->slice_count; ++i)
      ast_type_hash_insert(&ast_slice_hash, ast_hash_pair(a->slices[i].element, a->slices[i].is_const), (uint32_t)i);
    ast_slice_hash.indexed = a->slice_count;
    size_t mask = ast_slice_hash.capacity - 1;
    for (size_t pos = (size_t)ast_hash_pair(element, is_const) & mask; ast_slice_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = ast_slice_hash.slots[pos] - 1;
      if (a->slices[i].element == element && a->slices[i].is_const == is_const)
        return DYN_TYPE_SLICE_BASE + i;
    }
  } else {
    for (uint32_t i = 0; i < a->slice_count; ++i)
      if (a->slices[i].element == element && a->slices[i].is_const == is_const) {
        return DYN_TYPE_SLICE_BASE + i;
      }
  }
  if (a->slice_count >= DYN_TYPE_FN_BASE - DYN_TYPE_SLICE_BASE) {
    a->type_capacity_exceeded = true;
    return DYN_TYPE_ERROR;
  }
  if (!reserve_slice(a)) {
    return DYN_TYPE_ERROR;
  }
  a->slices[a->slice_count] = (DynAstSlice){element, is_const};
  return DYN_TYPE_SLICE_BASE + a->slice_count++;
}
DynType ast_intern_fn_type_ex(DynAstProgram *a, const DynType *params,
                                 uint32_t count, DynType result, bool in_region) {
  if (ast_type_hash_prepare(&ast_fn_hash, a, a->fn_type_count)) {
    for (size_t i = ast_fn_hash.indexed; i < a->fn_type_count; ++i) {
      DynAstFnType *f = &a->fn_types[i];
      uint64_t fh = ast_hash_fn_type(f->param_count ? &a->fn_type_params[f->param_start] : NULL,
                                     f->param_count, f->return_type, f->variadic, f->in_region);
      ast_type_hash_insert(&ast_fn_hash, fh, (uint32_t)i);
    }
    ast_fn_hash.indexed = a->fn_type_count;
    size_t mask = ast_fn_hash.capacity - 1;
    uint64_t kh = ast_hash_fn_type(params, count, result, false, in_region);
    for (size_t pos = (size_t)kh & mask; ast_fn_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = ast_fn_hash.slots[pos] - 1;
      DynAstFnType *f = &a->fn_types[i];
      if (f->return_type != result || f->param_count != count || f->variadic || f->in_region != in_region)
        continue;
      bool same = true;
      for (uint32_t j = 0; j < count; ++j)
        if (a->fn_type_params[f->param_start + j] != params[j]) { same = false; break; }
      if (same) return DYN_TYPE_FN_BASE + i;
    }
  } else {
    for (uint32_t i = 0; i < a->fn_type_count; ++i) {
      DynAstFnType *f = &a->fn_types[i];
      if (f->return_type != result || f->param_count != count || f->variadic || f->in_region != in_region) {
        continue;
      }
      bool same = true;
      for (uint32_t j = 0; j < count; ++j)
        if (a->fn_type_params[f->param_start + j] != params[j]) {
          same = false;
        }
      if (same) {
        return DYN_TYPE_FN_BASE + i;
      }
    }
  }
  if (a->fn_type_count >= DYN_TYPE_PARAM_BASE - DYN_TYPE_FN_BASE) {
    a->type_capacity_exceeded = true;
    return DYN_TYPE_ERROR;
  }
  if (!reserve_fn_type(a) || !reserve_fn_type_params(a, count)) {
    return DYN_TYPE_ERROR;
  }
  uint32_t start = (uint32_t)a->fn_type_param_count;
  for (uint32_t i = 0; i < count; ++i)
    a->fn_type_params[a->fn_type_param_count++] = params[i];
  a->fn_types[a->fn_type_count] = (DynAstFnType){result, start, count, false, in_region};
  return DYN_TYPE_FN_BASE + a->fn_type_count++;
}
static DynSpan unqualified_span(DynSpan name, const DynSource *s) {
  for (uint32_t i = name.start_byte; i < name.end_byte; ++i)
    if (s->text[i] == '.') {
      name.start_byte = i + 1;
    }
  return name;
}
/* The compiler's reflection types precede a merged module's files. */
bool dyn_reflection_prelude_span(DynSpan span, const DynSource *s) {
  return s->map_count && span.end_byte <= s->maps[0].start;
}
/* Names the compiler's prelude declares, reserved in every module so a name
   means the same thing everywhere: TypeInfo, TypeMember and TypeKind, which
   #typeof returns, and the dyn_builtin_ (and DynBuiltin) names behind the
   math builtins. */
bool ast_report_reserved_name(DynSpan name, const DynSource *s, unsigned *errors) {
  if (dyn_reflection_prelude_span(name, s)) return false;
  const char *text = s->text + name.start_byte;
  size_t n = name.end_byte - name.start_byte;
  /* Module-owned names carry a dyn_m<hex>_ prefix. */
  size_t prefix = dyn_module_prefix_length(text, n);
  text += prefix;
  n -= prefix;
  char message[160];
  static const char *types[] = {"TypeInfo", "TypeMember", "TypeKind", "TypeMeta"};
  for (size_t i = 0; i < sizeof(types) / sizeof(*types); ++i)
    if (n == strlen(types[i]) && !memcmp(text, types[i], n)) {
      snprintf(message, sizeof(message), "%s is a builtin type, used by #typeof; choose another name", types[i]);
      ast_diagnostic_span(name, s, errors, message);
      return true;
    }
  if ((n >= 12 && !memcmp(text, "dyn_builtin_", 12)) || (n >= 10 && !memcmp(text, "DynBuiltin", 10))) {
    ast_diagnostic_span(name, s, errors, "names starting with dyn_builtin_ or DynBuiltin belong to the compiler; choose another name");
    return true;
  }
  return false;
}
uint32_t ast_find_struct(DynAstProgram *a, DynSpan name,
                            const DynSource *s) {
  if (!s->modules.count) name = unqualified_span(name, s);
  uint32_t id = dyn_name_index_find(&a->struct_names,
      a->struct_count ? &a->structs[0].name : NULL, sizeof(*a->structs), a->struct_count,
      name, s, true, &a->allocation_failed);
  if (id != UINT32_MAX) return id;
  id = dyn_name_index_find(&a->enum_names,
      a->enum_count ? &a->enums[0].name : NULL, sizeof(*a->enums), a->enum_count,
      name, s, true, &a->allocation_failed);
  return id == UINT32_MAX ? id : DYN_TYPE_ENUM_BASE - DYN_TYPE_STRUCT_BASE + id;
}
uint32_t ast_find_enum(DynAstProgram *a, DynSpan name, const DynSource *s) {
  if (!s->modules.count) name = unqualified_span(name, s);
  return dyn_name_index_find(&a->enum_names,
      a->enum_count ? &a->enums[0].name : NULL, sizeof(*a->enums), a->enum_count,
      name, s, true, &a->allocation_failed);
}
uint32_t ast_find_alias(DynAstProgram *a, DynSpan name, const DynSource *s) {
  if (!s->modules.count) name = unqualified_span(name, s);
  return dyn_name_index_find(&a->alias_names,
      a->alias_count ? &a->aliases[0].name : NULL, sizeof(*a->aliases), a->alias_count,
      name, s, true, &a->allocation_failed);
}
DynOperator ast_op_from(const char *s) {
  struct {
    const char *s;
    DynOperator op;
  } m[] = {{"-", DYN_OP_SUB},          {"-=", DYN_OP_SUB},
           {"!", DYN_OP_NOT},          {"~", DYN_OP_BIT_NOT},
           {"+", DYN_OP_ADD},          {"+=", DYN_OP_ADD},
           {"*", DYN_OP_MUL},          {"*=", DYN_OP_MUL},
           {"/", DYN_OP_DIV},          {"/=", DYN_OP_DIV},
           {"%", DYN_OP_REM},          {"%=", DYN_OP_REM},
           {"==", DYN_OP_EQ},          {"!=", DYN_OP_NE},
           {"<", DYN_OP_LT},           {"<=", DYN_OP_LE},
           {">", DYN_OP_GT},           {">=", DYN_OP_GE},
           {"&&", DYN_OP_LOGICAL_AND}, {"||", DYN_OP_LOGICAL_OR},
           {"&", DYN_OP_BIT_AND},      {"&=", DYN_OP_BIT_AND},
           {"|", DYN_OP_BIT_OR},       {"|=", DYN_OP_BIT_OR},
           {"^", DYN_OP_BIT_XOR},      {"^=", DYN_OP_BIT_XOR},
           {"<<", DYN_OP_SHL},         {"<<=", DYN_OP_SHL},
           {">>", DYN_OP_SHR},         {">>=", DYN_OP_SHR},
           {"in", DYN_OP_IN}};
  for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); ++i)
    if (!strcmp(s, m[i].s)) {
      return m[i].op;
    }
  return DYN_OP_NONE;
}
DynType ast_resolve_alias(DynAstProgram *a, uint32_t id,
                             const DynSource *s) {
  DynAstAlias *x = &a->aliases[id];
  if (x->state == 2) return x->target;
  if (x->state == 1) return DYN_TYPE_ERROR;
  x->state = 1;
  bool is_set = false;
  if (ast_compact_resolve_alias_set(a, id, s, &is_set)) {
    x = &a->aliases[id];
    if (is_set) {
      x->is_type_set = true;
      x->target = DYN_TYPE_VOID;
      x->state = 2;
      return DYN_TYPE_VOID;
    }
  } else {
    a->aliases[id].state = 3;
    return DYN_TYPE_ERROR;
  }
  DynType resolved = ast_compact_alias_type(a->aliases[id].compact_type, s, a);
  x = &a->aliases[id];
  x->target = resolved;
  if (x->target == DYN_TYPE_ERROR || x->target == DYN_TYPE_VOID ||
      x->target == DYN_TYPE_INFER) {
    x->state = 3;
    return DYN_TYPE_ERROR;
  }
  x->state = 2;
  return x->target;
}
uint64_t ast_parse_uint(DynSpan n, const DynSource *s, bool *ok) {
  uint32_t i = n.start_byte, e = n.end_byte;
  unsigned base = 10;
  uint64_t v = 0;
  *ok = true;
  if (e - i > 2 && s->text[i] == '0') {
    char p = s->text[i + 1];
    if (p == 'x') {
      base = 16;
      i += 2;
    } else if (p == 'b') {
      base = 2;
      i += 2;
    } else if (p == 'o') {
      base = 8;
      i += 2;
    }
  }
  for (; i < e; ++i) {
    char c = s->text[i];
    if (c == '_') {
      continue;
    }
    unsigned d = isdigit((unsigned char)c)
                     ? (unsigned)(c - '0')
                     : (unsigned)(tolower((unsigned char)c) - 'a' + 10);
    if (v > (UINT64_MAX - d) / base) {
      *ok = false;
      return 0;
    }
    v = v * base + d;
  }
  return v;
}
bool ast_parse_char(DynSpan n, const DynSource *s, uint64_t *value) {
  uint32_t i = n.start_byte + 1, e = n.end_byte - 1;
  if (i >= e) {
    return false;
  }
  const unsigned char *p = (const unsigned char *)s->text + i;
  if (*p == '\\') {
    if (i + 1 >= e) {
      return false;
    }
    char c = s->text[++i];
    if (c == 'n') {
      *value = '\n';
    } else if (c == 'r') {
      *value = '\r';
    } else if (c == 't') {
      *value = '\t';
    } else if (c == '0') {
      *value = 0;
    } else if (c == '\\' || c == '\'' || c == '"') {
      *value = (unsigned char)c;
    } else if (c == 'x' && i + 2 < e) {
      unsigned v = 0;
      for (unsigned j = 0; j < 2; ++j) {
        char h = s->text[++i];
        v = v * 16 + (unsigned)(isdigit((unsigned char)h)
                                    ? h - '0'
                                    : tolower((unsigned char)h) - 'a' + 10);
      }
      *value = v;
    } else if (c == 'u' && i + 1 < e && s->text[i + 1] == '{') {
      i += 2;
      uint64_t v = 0;
      while (i < e && s->text[i] != '}') {
        char h = s->text[i++];
        v = v * 16 + (uint64_t)(isdigit((unsigned char)h)
                                    ? h - '0'
                                    : tolower((unsigned char)h) - 'a' + 10);
      }
      if (i >= e || v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff)) {
        return false;
      }
      *value = v;
    } else {
      return false;
    }
    return true;
  }
  unsigned char c = p[0];
  if (c < 0x80) {
    *value = c;
    return i + 1 == e;
  }
  unsigned count = c >= 0xf0 ? 4 : c >= 0xe0 ? 3 : c >= 0xc0 ? 2 : 0;
  if (!count || i + count != e) {
    return false;
  }
  uint64_t v = c & ((1u << (7 - count)) - 1u);
  for (unsigned j = 1; j < count; ++j) {
    if ((p[j] & 0xc0) != 0x80) {
      return false;
    }
    v = (v << 6) | (p[j] & 0x3f);
  }
  if (v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff)) {
    return false;
  }
  *value = v;
  return true;
}
unsigned char *dyn_ast_string_alloc(DynAstProgram *a, size_t size) {
  enum { CHUNK_DEFAULT = 64 * 1024 };
  size_t need = size ? size : 1;
  DynAstStringChunk *c = a->string_chunks;
  if (c && c->capacity - c->used >= need) {
    unsigned char *p = c->data + c->used;
    c->used += need;
    return p;
  }
  size_t cap = need > CHUNK_DEFAULT / 2 ? need : CHUNK_DEFAULT;
  if (cap > SIZE_MAX - sizeof(DynAstStringChunk)) return NULL;
  DynAstStringChunk *fresh = malloc(sizeof(DynAstStringChunk) + cap);
  if (!fresh) return NULL;
  fresh->used = need;
  fresh->capacity = cap;
  if (need > CHUNK_DEFAULT / 2 && c) {
    /* Large string gets its own chunk behind the active bump chunk so small strings keep bumping. */
    fresh->next = c->next;
    c->next = fresh;
  } else {
    fresh->next = c;
    a->string_chunks = fresh;
  }
  return fresh->data;
}
void dyn_ast_string_chunks_free(DynAstStringChunk *chunks) {
  while (chunks) {
    DynAstStringChunk *next = chunks->next;
    free(chunks);
    chunks = next;
  }
}
uint32_t ast_parse_string(DynSpan n, const DynSource *s, DynAstProgram *a,
                             unsigned *errors) {
  uint32_t begin = n.start_byte + 1, end = n.end_byte - 1;
  size_t raw_len = end - begin;
  if (!ast_reserve_string(a)) {
    diagnostic(n, s, errors, "out of memory");
    return UINT32_MAX;
  }
  if (s->text[n.start_byte] == '`' || !raw_len || !memchr(s->text + begin, '\\', raw_len)) {
    unsigned char *out = dyn_ast_string_alloc(a, raw_len);
    if (!out) {
      diagnostic(n, s, errors, "out of memory");
      return UINT32_MAX;
    }
    if (raw_len) memcpy(out, s->text + begin, raw_len);
    uint32_t id = (uint32_t)a->string_count;
    a->strings[a->string_count++] = (DynAstString){out, raw_len};
    return id;
  }
  unsigned char *out = dyn_ast_string_alloc(a, raw_len + 1);
  size_t count = 0;
  if (!out) {
    diagnostic(n, s, errors, "out of memory");
    return UINT32_MAX;
  }
  for (uint32_t i = begin; i < end; ++i) {
    unsigned char c = (unsigned char)s->text[i];
    if (c != '\\') {
      out[count++] = c;
      continue;
    }
    if (++i >= end) {
      diagnostic(n, s, errors, "invalid string escape");
      return UINT32_MAX;
    }
    c = (unsigned char)s->text[i];
    if (c == 'n') {
      out[count++] = '\n';
    } else if (c == 'r') {
      out[count++] = '\r';
    } else if (c == 't') {
      out[count++] = '\t';
    } else if (c == '0') {
      out[count++] = 0;
    } else if (c == '\\' || c == '\'' || c == '"') {
      out[count++] = c;
    } else if (c == 'x' && i + 2 < end) {
      unsigned value = 0;
      for (uint32_t j = 0; j < 2; ++j) {
        char h = s->text[++i];
        value =
            value * 16 + (unsigned)(isdigit((unsigned char)h)
                                        ? h - '0'
                                        : tolower((unsigned char)h) - 'a' + 10);
      }
      out[count++] = (unsigned char)value;
    } else if (c == 'u' && i + 1 < end && s->text[i + 1] == '{') {
      i += 2;
      uint64_t value = 0;
      uint32_t digits = 0;
      while (i < end && s->text[i] != '}') {
        char h = s->text[i++];
        if (!isxdigit((unsigned char)h)) { digits = 0; break; }
        value = value * 16 + (uint64_t)(isdigit((unsigned char)h)
                                            ? h - '0'
                                            : tolower((unsigned char)h) - 'a' + 10);
        ++digits;
      }
      if (!digits || i >= end || s->text[i] != '}' || value > 0x10ffff ||
          (value >= 0xd800 && value <= 0xdfff)) {
        diagnostic(n, s, errors, "invalid unicode escape in string");
        return UINT32_MAX;
      }
      if (value < 0x80) {
        out[count++] = (unsigned char)value;
      } else if (value < 0x800) {
        out[count++] = (unsigned char)(0xc0 | (value >> 6));
        out[count++] = (unsigned char)(0x80 | (value & 0x3f));
      } else if (value < 0x10000) {
        out[count++] = (unsigned char)(0xe0 | (value >> 12));
        out[count++] = (unsigned char)(0x80 | ((value >> 6) & 0x3f));
        out[count++] = (unsigned char)(0x80 | (value & 0x3f));
      } else {
        out[count++] = (unsigned char)(0xf0 | (value >> 18));
        out[count++] = (unsigned char)(0x80 | ((value >> 12) & 0x3f));
        out[count++] = (unsigned char)(0x80 | ((value >> 6) & 0x3f));
        out[count++] = (unsigned char)(0x80 | (value & 0x3f));
      }
    } else {
      diagnostic(n, s, errors, "unsupported string escape");
      return UINT32_MAX;
    }
  }
  uint32_t id = (uint32_t)a->string_count;
  a->strings[a->string_count++] = (DynAstString){out, count};
  return id;
}


DynType ast_parse_type_name(DynSpan p, const DynSource *s, DynAstProgram *a) {
  struct {
    const char *n;
    DynType t;
  } m[] = {{"bool", DYN_TYPE_BOOL},   {"i8", DYN_TYPE_I8},
           {"i16", DYN_TYPE_I16},     {"i32", DYN_TYPE_I32},
           {"i64", DYN_TYPE_I64},     {"i128", DYN_TYPE_I128},
           {"u8", DYN_TYPE_U8},       {"u16", DYN_TYPE_U16},
           {"u32", DYN_TYPE_U32},     {"u64", DYN_TYPE_U64},
           {"u128", DYN_TYPE_U128},   {"isize", DYN_TYPE_ISIZE},
           {"usize", DYN_TYPE_USIZE},
           {"f32", DYN_TYPE_F32},     {"f64", DYN_TYPE_F64},
           {"rawptr", DYN_TYPE_RAWPTR}, {"cstr", DYN_TYPE_CSTR}, {"any", DYN_TYPE_ANY},
           {"region", DYN_TYPE_REGION},
           {"u8x16", DYN_TYPE_U8X16}, {"i8x16", DYN_TYPE_I8X16},
           {"u16x8", DYN_TYPE_U16X8}, {"i16x8", DYN_TYPE_I16X8},
           {"u32x4", DYN_TYPE_U32X4}, {"i32x4", DYN_TYPE_I32X4},
           {"u64x2", DYN_TYPE_U64X2}, {"i64x2", DYN_TYPE_I64X2},
           {"f32x4", DYN_TYPE_F32X4}, {"f64x2", DYN_TYPE_F64X2}};
  if (p.end_byte - p.start_byte == 3 && !memcmp(s->text + p.start_byte, "str", 3))
    return DYN_TYPE_STRING;
  for (size_t i = 0; i < sizeof(m) / sizeof(m[0]); ++i)
    if (p.end_byte - p.start_byte == strlen(m[i].n) &&
        !memcmp(s->text + p.start_byte, m[i].n, strlen(m[i].n))) {
      return m[i].t;
    }
  DynType bound = ast_scope_type(a, p, s, false);
  if (bound != DYN_TYPE_ERROR) return bound;
  uint32_t alias = ast_find_alias(a, p, s);
  if (alias != UINT32_MAX) {
    DynType resolved = ast_resolve_alias(a, alias, s);
    if (a->aliases[alias].is_type_set) {
      a->type_param_error = "type set can only be used as a generic constraint, as in <T: Float>";
      return DYN_TYPE_ERROR;
    }
    return resolved;
  }
  uint32_t id = ast_find_struct(a, p, s);
  return id == UINT32_MAX ? DYN_TYPE_ERROR : DYN_TYPE_STRUCT_BASE + id;
}

/* A name in the generic scope. While declaring a signature, `$T` introduces
   T as type parameter k; while lowering an instance, T is a concrete type. */
DynType ast_scope_type(DynAstProgram *a, DynSpan name, const DynSource *s,
                          bool introduce) {
  for (uint32_t i = 0; i < a->scope_count; ++i)
    if (dyn_span_text_equal(a->scope_names[i], name, s))
      return introduce ? DYN_TYPE_ERROR : a->scope_types[i];
  if (!introduce || a->scope_count == DYN_MAX_TYPE_PARAMS)
    return DYN_TYPE_ERROR;
  a->scope_names[a->scope_count] = name;
  a->scope_explicit[a->scope_count] = false;
  a->scope_types[a->scope_count] = DYN_TYPE_PARAM_BASE + a->scope_count;
  return a->scope_types[a->scope_count++];
}


void dyn_ast_program_free(DynAstProgram *a) {
  ast_type_hashes_reset();
  for (size_t i = 0; i < a->compact_body_count; ++i)
    exp_snapshot_release(a->compact_bodies[i].snapshot);
  free(a->compact_bodies);
  for (size_t i = 0; i < a->compact_declaration_count; ++i)
    exp_snapshot_release(a->compact_declarations[i].ref.snapshot);
  free(a->compact_declarations);
  ast_name_index_free(&a->struct_names);
  ast_name_index_free(&a->enum_names);
  ast_name_index_free(&a->alias_names);
  for (size_t i = 0; i < a->struct_count; ++i) ast_name_index_free(&a->structs[i].field_names);
  for (size_t i = 0; i < a->enum_count; ++i) ast_name_index_free(&a->enums[i].variant_names);
  dyn_ast_string_chunks_free(a->string_chunks);
  free(a->strings);
  free(a->int128s);
  free(a->expressions);
  free(a->items);
  free(a->fields);
  free(a->structs);
  free(a->enums);
  free(a->variants);
  free(a->params);
  free(a->functions);
  free(a->globals);
  free(a->asserts);
  free(a->global_init_order);
  free(a->pointers);
  free(a->arrays);
  free(a->const_vals);
  free(a->slices);
  free(a->fn_types);
  free(a->fn_type_params);
  free(a->aliases);
  free(a->statements);
  free(a->patterns);
  free(a->case_arms);
  free(a->children);
  free(a->locals);
  free(a->expansions);
  free(a->generics);
  free(a->generic_params);
  free(a->instances);
  free(a->dyn_array_cache);
  free(a->soa_cache);
  free(a->fallible_cache);
  free(a->constraint_types);
  free(a->constraint_metas);
  free(a->type_set_members);
  free(a->metas);
  free(a->comptime_nodes);
  free(a->comptime_vets);
  memset(a, 0, sizeof(*a));
}
DynType dyn_ast_named_type(DynAstProgram *a, DynSpan name, const DynSource *s) {
  uint32_t alias = ast_find_alias(a, name, s);
  if (alias != UINT32_MAX) {
    DynType resolved = ast_resolve_alias(a, alias, s);
    if (a->aliases[alias].is_type_set) {
      a->type_param_error = "type set can only be used as a generic constraint, as in <T: Float>";
      return DYN_TYPE_ERROR;
    }
    return resolved;
  }
  uint32_t id = ast_find_struct(a, name, s);
  return id == UINT32_MAX ? DYN_TYPE_ERROR : DYN_TYPE_STRUCT_BASE + id;
}
bool dyn_ast_type_is_open(DynAstProgram *a, DynType t) {
  if (dyn_type_is_const_val(t)) return false;
  if (dyn_type_is_param(t)) return true;
  if (dyn_type_is_pointer(t)) return dyn_ast_type_is_open(a, a->pointers[t - DYN_TYPE_POINTER_BASE].pointee);
  if (dyn_type_is_slice(t)) return dyn_ast_type_is_open(a, a->slices[t - DYN_TYPE_SLICE_BASE].element);
  if (dyn_type_is_array(t)) {
    DynAstArray ar = a->arrays[t - DYN_TYPE_ARRAY_BASE];
    return ar.is_open_extent || dyn_ast_type_is_open(a, ar.element);
  }
  if (dyn_type_is_enum(t)) return a->enums[t - DYN_TYPE_ENUM_BASE].open_instance;
  return dyn_type_is_struct(t) && a->structs[t - DYN_TYPE_STRUCT_BASE].open_instance;
}
typedef struct {
  unsigned char *s_state, *e_state;
  uint32_t s_base, e_base;
} LayoutState;
static bool layout_struct(uint32_t, DynAstProgram *, LayoutState *, const DynSource *, unsigned *);
static bool layout_enum(uint32_t, DynAstProgram *, LayoutState *, const DynSource *, unsigned *);
static void fill_instances(DynAstProgram *a) {
  if (a->filling_instances) return;
  a->filling_instances = true;
  /* Filling one instance may create more of either kind. */
  while (a->instances_filled < a->struct_count || a->enums_filled < a->enum_count) {
  for (uint32_t i = a->enums_filled; i < a->enum_count; ++i) {
    DynAstEnum en = a->enums[i];
    if (!en.template_of || en.open_instance) continue;
    DynAstEnum model = a->enums[en.template_of - 1];
    DynSpan saved_names[DYN_MAX_TYPE_PARAMS];
    DynType saved_types[DYN_MAX_TYPE_PARAMS];
    DynType saved_ctypes[DYN_MAX_TYPE_PARAMS];
    uint32_t saved_sc = a->scope_count;
    memcpy(saved_names, a->scope_names, sizeof(saved_names));
    memcpy(saved_types, a->scope_types, sizeof(saved_types));
    memcpy(saved_ctypes, a->scope_const_types, sizeof(saved_ctypes));
    memcpy(a->scope_names, model.type_param_names, sizeof(a->scope_names));
    memcpy(a->scope_types, en.type_args, sizeof(a->scope_types));
    memcpy(a->scope_const_types, model.const_param_types, sizeof(a->scope_const_types));
    a->scope_count = model.type_param_count;
    uint32_t start = (uint32_t)a->variant_count;
    for (uint32_t v = 0; v < model.variant_count && !a->allocation_failed; ++v) {
      if (!ast_reserve_variant(a)) { a->allocation_failed = true; break; }
      DynAstVariant variant = a->variants[model.variant_start + v];
      if (variant.payload_type != DYN_TYPE_VOID)
        variant.payload_type = dyn_ast_substitute(a, variant.payload_type, en.type_args);
      a->variants[a->variant_count++] = variant;
    }
    memcpy(a->scope_names, saved_names, sizeof(saved_names));
    memcpy(a->scope_types, saved_types, sizeof(saved_types));
    memcpy(a->scope_const_types, saved_ctypes, sizeof(saved_ctypes));
    a->scope_count = saved_sc;
    a->enums[i].variant_start = start;
    a->enums[i].variant_count = model.variant_count;
    a->enums[i].has_payload = model.has_payload;
    a->enums[i].tag_type = model.tag_type;
    a->enums[i].meta_start = model.meta_start;
    a->enums[i].meta_count = model.meta_count;
  }
  a->enums_filled = (uint32_t)a->enum_count;
  for (uint32_t i = a->instances_filled; i < a->struct_count; ++i) {
    DynAstStruct st = a->structs[i];
    if (st.open_instance) continue;
    if (st.is_dyn_array) {
      if (st.field_count == 0) {
        DynType data_ptr = ast_intern_pointer(a, st.elem_type, false);
        if (data_ptr == DYN_TYPE_ERROR) { a->allocation_failed = true; break; }
        uint32_t start = (uint32_t)a->field_count;
        DynType ftypes[4] = {data_ptr, DYN_TYPE_USIZE, DYN_TYPE_USIZE, DYN_TYPE_RAWPTR};
        for (uint32_t f = 0; f < 4 && !a->allocation_failed; ++f) {
          if (!ast_reserve_field(a)) { a->allocation_failed = true; break; }
          a->fields[a->field_count++] = (DynAstField){.type = ftypes[f]};
        }
        a->structs[i].field_start = start;
        a->structs[i].field_count = 4;
      }
      continue;
    }
    if (st.is_soa) continue;
    if (st.is_map_entry) {
      if (st.field_count == 0) {
        uint32_t start = (uint32_t)a->field_count;
        DynType ftypes[2] = {st.key_type, st.val_type};
        for (uint32_t f = 0; f < 2 && !a->allocation_failed; ++f) {
          if (!ast_reserve_field(a)) { a->allocation_failed = true; break; }
          a->fields[a->field_count++] = (DynAstField){.type = ftypes[f]};
        }
        a->structs[i].field_start = start;
        a->structs[i].field_count = 2;
      }
      continue;
    }
    if (st.is_map) {
      if (st.field_count == 0) {
        DynType tags_ptr = ast_intern_pointer(a, DYN_TYPE_U8, false);
        DynType ent_ptr = ast_intern_pointer(a, st.entry_type, false);
        if (tags_ptr == DYN_TYPE_ERROR || ent_ptr == DYN_TYPE_ERROR) { a->allocation_failed = true; break; }
        uint32_t start = (uint32_t)a->field_count;
        DynType ftypes[6] = {tags_ptr, ent_ptr, DYN_TYPE_USIZE, DYN_TYPE_USIZE, DYN_TYPE_U64, DYN_TYPE_RAWPTR};
        for (uint32_t f = 0; f < 6 && !a->allocation_failed; ++f) {
          if (!ast_reserve_field(a)) { a->allocation_failed = true; break; }
          a->fields[a->field_count++] = (DynAstField){.type = ftypes[f]};
        }
        a->structs[i].field_start = start;
        a->structs[i].field_count = 6;
      }
      continue;
    }
    if (!st.template_of) continue;
    DynAstStruct model = a->structs[st.template_of - 1];
    DynSpan saved_names[DYN_MAX_TYPE_PARAMS];
    DynType saved_types[DYN_MAX_TYPE_PARAMS];
    DynType saved_ctypes[DYN_MAX_TYPE_PARAMS];
    uint32_t saved_sc = a->scope_count;
    memcpy(saved_names, a->scope_names, sizeof(saved_names));
    memcpy(saved_types, a->scope_types, sizeof(saved_types));
    memcpy(saved_ctypes, a->scope_const_types, sizeof(saved_ctypes));
    memcpy(a->scope_names, model.type_param_names, sizeof(a->scope_names));
    memcpy(a->scope_types, st.type_args, sizeof(a->scope_types));
    memcpy(a->scope_const_types, model.const_param_types, sizeof(a->scope_const_types));
    a->scope_count = model.type_param_count;
    uint32_t start = (uint32_t)a->field_count;
    for (uint32_t f = 0; f < model.field_count && !a->allocation_failed; ++f) {
      if (!ast_reserve_field(a)) { a->allocation_failed = true; break; }
      DynAstField field = a->fields[model.field_start + f];
      field.type = dyn_ast_substitute(a, field.type, st.type_args);
      a->fields[a->field_count++] = field;
    }
    memcpy(a->scope_names, saved_names, sizeof(saved_names));
    memcpy(a->scope_types, saved_types, sizeof(saved_types));
    memcpy(a->scope_const_types, saved_ctypes, sizeof(saved_ctypes));
    a->scope_count = saved_sc;
    a->structs[i].field_start = start;
    a->structs[i].field_count = model.field_count;
    a->structs[i].meta_start = model.meta_start;
    a->structs[i].meta_count = model.meta_count;
    a->structs[i].is_trusted_sync = model.is_trusted_sync;
  }
  for (uint32_t i = a->instances_filled; i < a->struct_count; ++i) {
    DynAstStruct st = a->structs[i];
    if (st.open_instance || !st.is_soa || st.field_count != 0) continue;
    DynType et = st.elem_type;
    if (!dyn_type_is_struct(et)) continue;
    uint32_t eid = et - DYN_TYPE_STRUCT_BASE;
    if (eid >= a->struct_count) continue;
    DynAstStruct est = a->structs[eid];
    if (est.is_union || est.is_dyn_array || est.is_soa || est.is_map || est.is_map_entry || est.field_count == 0)
      continue;
    uint32_t kcount = est.field_count;
    uint32_t start = (uint32_t)a->field_count;
    DynType meta_types[3] = {DYN_TYPE_USIZE, DYN_TYPE_USIZE, DYN_TYPE_RAWPTR};
    for (uint32_t m = 0; m < 3 && !a->allocation_failed; ++m) {
      if (!ast_reserve_field(a)) { a->allocation_failed = true; break; }
      a->fields[a->field_count++] = (DynAstField){.type = meta_types[m]};
    }
    for (uint32_t f = 0; f < kcount && !a->allocation_failed; ++f) {
      DynAstField ef = a->fields[est.field_start + f];
      DynType cptr = ast_intern_pointer(a, ef.type, false);
      if (cptr == DYN_TYPE_ERROR) { a->allocation_failed = true; break; }
      if (!ast_reserve_field(a)) { a->allocation_failed = true; break; }
      a->fields[a->field_count++] = (DynAstField){.name = ef.name, .type = cptr};
    }
    if (!a->allocation_failed) {
      a->structs[i].field_start = start;
      a->structs[i].field_count = 3 + kcount;
    }
  }
  a->instances_filled = (uint32_t)a->struct_count;
  }
  a->filling_instances = false;
}
/* Layouts of instances created after the declaration pass. */
static void layout_instances(DynAstProgram *a) {
  uint32_t s_base = a->structs_laid_out, e_base = a->enums_laid_out;
  if (s_base > a->struct_count) s_base = 0;
  if (e_base > a->enum_count) e_base = 0;
  size_t s_new = a->struct_count - s_base;
  size_t e_new = a->enum_count - e_base;
  size_t count = s_new + e_new;
  if (!count) return;
  unsigned char stack_buf[64];
  unsigned char *heap_buf = NULL;
  unsigned char *state;
  if (count <= sizeof(stack_buf)) {
    memset(stack_buf, 0, count);
    state = stack_buf;
  } else {
    heap_buf = calloc(count, 1);
    if (!heap_buf) { a->allocation_failed = true; return; }
    state = heap_buf;
  }
  LayoutState ls = {state, state + s_new, s_base, e_base};
  for (uint32_t i = s_base; i < a->struct_count; ++i)
    if (a->structs[i].size || a->structs[i].is_template || a->structs[i].open_instance) ls.s_state[i - s_base] = 2;
  for (uint32_t i = e_base; i < a->enum_count; ++i)
    if (a->enums[i].size || a->enums[i].is_template || a->enums[i].open_instance) ls.e_state[i - e_base] = 2;
  for (uint32_t i = e_base; i < a->enum_count; ++i)
    layout_enum(i, a, &ls, a->instance_source, &a->instance_errors);
  for (uint32_t i = s_base; i < a->struct_count; ++i)
    layout_struct(i, a, &ls, a->instance_source, &a->instance_errors);
  for (uint32_t i = e_base; i < a->enum_count; ++i)
    if (!a->enums[i].size && !a->enums[i].is_template && !a->enums[i].open_instance)
      a->enums[i].size = a->enums[i].alignment = 1;
  /* A failed layout reports once. */
  for (uint32_t i = s_base; i < a->struct_count; ++i)
    if (!a->structs[i].size && !a->structs[i].is_template && !a->structs[i].open_instance)
      a->structs[i].size = a->structs[i].alignment = 1;
  a->structs_laid_out = (uint32_t)a->struct_count;
  a->enums_laid_out = (uint32_t)a->enum_count;
  free(heap_buf);
}
DynType dyn_ast_struct_instance(DynAstProgram *a, uint32_t template_id, const DynType *args) {
  uint32_t count = a->structs[template_id].type_param_count;
  for (uint32_t i = 0; i < a->struct_count; ++i)
    if (a->structs[i].template_of == template_id + 1 &&
        !memcmp(a->structs[i].type_args, args, count * sizeof(*args)))
      return DYN_TYPE_STRUCT_BASE + i;
  if (a->struct_count >= DYN_TYPE_ENUM_BASE - DYN_TYPE_STRUCT_BASE || !ast_reserve_struct(a)) {
    a->allocation_failed = true;
    return DYN_TYPE_ERROR;
  }
  DynAstStruct model = a->structs[template_id];
  DynAstStruct st = {.span = model.span, .packed = model.packed, .is_union = model.is_union,
                     .nocopy = model.nocopy, .explicit_align = model.explicit_align,
                     .is_public = model.is_public, .module_owner = model.module_owner,
                     .template_of = template_id + 1, .type_param_count = count};
  for (uint32_t i = 0; i < count; ++i) {
    st.type_args[i] = args[i];
    st.open_instance |= dyn_ast_type_is_open(a, args[i]);
  }
  uint32_t id = (uint32_t)a->struct_count;
  a->structs[a->struct_count++] = st;
  if (!a->structs_open && !a->filling_instances) {
    fill_instances(a);
    layout_instances(a);
  }
  return DYN_TYPE_STRUCT_BASE + id;
}
DynType dyn_ast_enum_instance(DynAstProgram *a, uint32_t template_id, const DynType *args) {
  uint32_t count = a->enums[template_id].type_param_count;
  for (uint32_t i = 0; i < a->enum_count; ++i)
    if (a->enums[i].template_of == template_id + 1 &&
        !memcmp(a->enums[i].type_args, args, count * sizeof(*args)))
      return DYN_TYPE_ENUM_BASE + i;
  if (a->enum_count >= DYN_TYPE_POINTER_BASE - DYN_TYPE_ENUM_BASE || !ast_reserve_enum(a)) {
    a->allocation_failed = true;
    return DYN_TYPE_ERROR;
  }
  DynAstEnum model = a->enums[template_id];
  DynAstEnum en = {.span = model.span, .tag_type = model.tag_type, .alignment = 1, .nocopy = model.nocopy,
                   .is_public = model.is_public, .module_owner = model.module_owner,
                   .template_of = template_id + 1, .type_param_count = count};
  for (uint32_t i = 0; i < count; ++i) {
    en.type_args[i] = args[i];
    en.open_instance |= dyn_ast_type_is_open(a, args[i]);
  }
  uint32_t id = (uint32_t)a->enum_count;
  a->enums[a->enum_count++] = en;
  if (!a->structs_open && !a->filling_instances) {
    fill_instances(a);
    layout_instances(a);
  }
  return DYN_TYPE_ENUM_BASE + id;
}
DynType dyn_ast_intern_error_union(DynAstProgram *a, const DynType *members, uint32_t count) {
  DynType flat[64];
  uint32_t n = 0;
  for (uint32_t i = 0; i < count; ++i) {
    DynType m = members[i];
    if (m == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
    if (dyn_type_is_enum(m)) {
      DynAstEnum *en = &a->enums[m - DYN_TYPE_ENUM_BASE];
      if (en->is_fallible || en->is_template) {
        a->type_param_error = "error union members must be concrete enum types";
        return DYN_TYPE_ERROR;
      }
      if (en->is_error_union) {
        for (uint32_t k = 0; k < en->variant_count; ++k) {
          if (n >= 64) { a->type_param_error = "error union has too many member enums"; return DYN_TYPE_ERROR; }
          flat[n++] = a->variants[en->variant_start + k].payload_type;
        }
        continue;
      }
    } else if (!dyn_type_is_param(m)) {
      a->type_param_error = "error union members must be enum types";
      return DYN_TYPE_ERROR;
    }
    if (n >= 64) { a->type_param_error = "error union has too many member enums"; return DYN_TYPE_ERROR; }
    flat[n++] = m;
  }
  if (!n) return DYN_TYPE_ERROR;
  /* Sort ascending by DynType id and deduplicate for canonical identity. */
  for (uint32_t i = 1; i < n; ++i) {
    DynType key = flat[i];
    uint32_t j = i;
    while (j > 0 && flat[j - 1] > key) { flat[j] = flat[j - 1]; --j; }
    flat[j] = key;
  }
  uint32_t unique = 1;
  for (uint32_t i = 1; i < n; ++i)
    if (flat[i] != flat[unique - 1]) flat[unique++] = flat[i];
  n = unique;
  if (n == 1) return flat[0];
  for (uint32_t i = 0; i < a->enum_count; ++i) {
    DynAstEnum *en = &a->enums[i];
    if (!en->is_error_union || en->variant_count != n) continue;
    bool same = true;
    for (uint32_t k = 0; k < n; ++k)
      if (a->variants[en->variant_start + k].payload_type != flat[k]) { same = false; break; }
    if (same) return DYN_TYPE_ENUM_BASE + i;
  }
  if (a->enum_count >= DYN_TYPE_POINTER_BASE - DYN_TYPE_ENUM_BASE || !ast_reserve_enum(a)) {
    a->allocation_failed = true;
    return DYN_TYPE_ERROR;
  }
  if (!reserve_variants(a, n)) { a->allocation_failed = true; return DYN_TYPE_ERROR; }
  uint32_t vstart = (uint32_t)a->variant_count;
  bool is_open = false;
  for (uint32_t k = 0; k < n; ++k) {
    is_open |= dyn_ast_type_is_open(a, flat[k]);
    a->variants[a->variant_count++] = (DynAstVariant){.payload_type = flat[k], .tag = k};
  }
  DynAstEnum en = {.tag_type = n <= 256 ? DYN_TYPE_U8 : DYN_TYPE_U32,
                   .variant_start = vstart, .variant_count = n,
                   .alignment = 1, .has_payload = true, .is_public = true,
                   .open_instance = is_open, .is_error_union = true};
  uint32_t id = (uint32_t)a->enum_count;
  a->enums[a->enum_count++] = en;
  if (!a->structs_open && !a->filling_instances && !is_open) {
    fill_instances(a);
    layout_instances(a);
  }
  return DYN_TYPE_ENUM_BASE + id;
}
DynType dyn_ast_intern_fallible(DynAstProgram *a, DynType ok_type, DynType err_type) {
  if (ok_type == DYN_TYPE_ERROR || err_type == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
  if (dyn_type_is_enum(ok_type) && a->enums[ok_type - DYN_TYPE_ENUM_BASE].is_fallible) {
    a->type_param_error = "nested fallible types 'T!E!E2' are not allowed";
    return DYN_TYPE_ERROR;
  }
  if (err_type != DYN_TYPE_VOID && !dyn_type_is_param(err_type)) {
    if (!dyn_type_is_enum(err_type) ||
        a->enums[err_type - DYN_TYPE_ENUM_BASE].is_fallible ||
        a->enums[err_type - DYN_TYPE_ENUM_BASE].is_template) {
      a->type_param_error = "error type after '!' must be an enum or enum union";
      return DYN_TYPE_ERROR;
    }
  }
  if (ast_type_hash_prepare(&ast_fallible_hash, a, a->fallible_cache_count)) {
    for (size_t i = ast_fallible_hash.indexed; i < a->fallible_cache_count; ++i)
      ast_type_hash_insert(&ast_fallible_hash, ast_hash_pair(a->fallible_cache[i].ok, a->fallible_cache[i].err), (uint32_t)i);
    ast_fallible_hash.indexed = a->fallible_cache_count;
    size_t mask = ast_fallible_hash.capacity - 1;
    for (size_t pos = (size_t)ast_hash_pair(ok_type, err_type) & mask; ast_fallible_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = ast_fallible_hash.slots[pos] - 1;
      if (a->fallible_cache[i].ok == ok_type && a->fallible_cache[i].err == err_type)
        return DYN_TYPE_ENUM_BASE + a->fallible_cache[i].id;
    }
  } else {
    for (size_t i = 0; i < a->fallible_cache_count; ++i) {
      if (a->fallible_cache[i].ok == ok_type && a->fallible_cache[i].err == err_type)
        return DYN_TYPE_ENUM_BASE + a->fallible_cache[i].id;
    }
  }
  if (a->enum_count >= DYN_TYPE_POINTER_BASE - DYN_TYPE_ENUM_BASE || !ast_reserve_enum(a)) {
    a->allocation_failed = true;
    return DYN_TYPE_ERROR;
  }
  if (!reserve_variants(a, 2)) { a->allocation_failed = true; return DYN_TYPE_ERROR; }
  uint32_t vstart = (uint32_t)a->variant_count;
  a->variants[a->variant_count++] = (DynAstVariant){.payload_type = ok_type, .tag = 0};
  a->variants[a->variant_count++] = (DynAstVariant){.payload_type = err_type, .tag = 1};
  bool is_open = (ok_type != DYN_TYPE_VOID && dyn_ast_type_is_open(a, ok_type)) ||
                 (err_type != DYN_TYPE_VOID && dyn_ast_type_is_open(a, err_type));
  bool has_payload = ok_type != DYN_TYPE_VOID || err_type != DYN_TYPE_VOID;
  DynAstEnum en = {.tag_type = DYN_TYPE_U8,
                   .variant_start = vstart, .variant_count = 2,
                   .alignment = 1, .has_payload = has_payload, .is_public = true,
                   .open_instance = is_open, .is_fallible = true,
                   .ok_type = ok_type, .err_type = err_type};
  uint32_t id = (uint32_t)a->enum_count;
  a->enums[a->enum_count++] = en;
  if (a->fallible_cache_count == a->fallible_cache_capacity) {
    size_t nc = a->fallible_cache_capacity ? a->fallible_cache_capacity * 2 : 16;
    struct DynAstFallibleEntry *p = realloc(a->fallible_cache, nc * sizeof(*p));
    if (!p) { a->allocation_failed = true; return DYN_TYPE_ERROR; }
    a->fallible_cache = p;
    a->fallible_cache_capacity = nc;
  }
  a->fallible_cache[a->fallible_cache_count++] = (struct DynAstFallibleEntry){ok_type, err_type, id};
  if (!a->structs_open && !a->filling_instances && !is_open) {
    fill_instances(a);
    layout_instances(a);
  }
  return DYN_TYPE_ENUM_BASE + id;
}
DynType dyn_ast_intern_dyn_array(DynAstProgram *a, DynType elem_type) {
  if (elem_type == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
  if (elem_type == DYN_TYPE_VOID) {
    a->type_param_error = "dynamic array '[..]T' requires a non-void element type";
    return DYN_TYPE_ERROR;
  }
  if (ast_type_hash_prepare(&ast_dyn_array_hash, a, a->dyn_array_cache_count)) {
    for (size_t i = ast_dyn_array_hash.indexed; i < a->dyn_array_cache_count; ++i)
      ast_type_hash_insert(&ast_dyn_array_hash, ast_mix_u64(a->dyn_array_cache[i].elem), (uint32_t)i);
    ast_dyn_array_hash.indexed = a->dyn_array_cache_count;
    size_t mask = ast_dyn_array_hash.capacity - 1;
    for (size_t pos = (size_t)ast_mix_u64(elem_type) & mask; ast_dyn_array_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = ast_dyn_array_hash.slots[pos] - 1;
      if (a->dyn_array_cache[i].elem == elem_type)
        return DYN_TYPE_STRUCT_BASE + a->dyn_array_cache[i].id;
    }
  } else {
    for (size_t i = 0; i < a->dyn_array_cache_count; ++i) {
      if (a->dyn_array_cache[i].elem == elem_type)
        return DYN_TYPE_STRUCT_BASE + a->dyn_array_cache[i].id;
    }
  }
  if (a->struct_count >= DYN_TYPE_ENUM_BASE - DYN_TYPE_STRUCT_BASE || !ast_reserve_struct(a)) {
    a->allocation_failed = true;
    return DYN_TYPE_ERROR;
  }
  bool is_open = dyn_ast_type_is_open(a, elem_type);
  DynAstStruct st = {.nocopy = true, .is_public = true, .field_start = 0, .field_count = 0,
                     .open_instance = is_open, .is_dyn_array = true, .elem_type = elem_type};
  uint32_t id = (uint32_t)a->struct_count;
  a->structs[a->struct_count++] = st;
  if (a->dyn_array_cache_count == a->dyn_array_cache_capacity) {
    size_t nc = a->dyn_array_cache_capacity ? a->dyn_array_cache_capacity * 2 : 16;
    struct DynAstDynArrayEntry *p = realloc(a->dyn_array_cache, nc * sizeof(*p));
    if (!p) { a->allocation_failed = true; return DYN_TYPE_ERROR; }
    a->dyn_array_cache = p;
    a->dyn_array_cache_capacity = nc;
  }
  a->dyn_array_cache[a->dyn_array_cache_count++] = (struct DynAstDynArrayEntry){elem_type, id};
  if (!a->structs_open && !a->filling_instances && !is_open) {
    fill_instances(a);
    layout_instances(a);
  }
  return DYN_TYPE_STRUCT_BASE + id;
}
DynType dyn_ast_intern_soa(DynAstProgram *a, DynType elem_type) {
  if (elem_type == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
  if (elem_type == DYN_TYPE_VOID) {
    a->type_param_error = "'#soa(T)' requires a struct element type";
    return DYN_TYPE_ERROR;
  }
  for (size_t i = 0; i < a->soa_cache_count; ++i) {
    if (a->soa_cache[i].elem == elem_type)
      return DYN_TYPE_STRUCT_BASE + a->soa_cache[i].id;
  }
  if (a->struct_count >= DYN_TYPE_ENUM_BASE - DYN_TYPE_STRUCT_BASE || !ast_reserve_struct(a)) {
    a->allocation_failed = true;
    return DYN_TYPE_ERROR;
  }
  bool is_open = dyn_ast_type_is_open(a, elem_type);
  DynAstStruct st = {.nocopy = true, .is_public = true, .field_start = 0, .field_count = 0,
                     .open_instance = is_open, .is_soa = true, .elem_type = elem_type};
  uint32_t id = (uint32_t)a->struct_count;
  a->structs[a->struct_count++] = st;
  if (a->soa_cache_count == a->soa_cache_capacity) {
    size_t nc = a->soa_cache_capacity ? a->soa_cache_capacity * 2 : 16;
    struct DynAstDynArrayEntry *p = realloc(a->soa_cache, nc * sizeof(*p));
    if (!p) { a->allocation_failed = true; return DYN_TYPE_ERROR; }
    a->soa_cache = p;
    a->soa_cache_capacity = nc;
  }
  a->soa_cache[a->soa_cache_count++] = (struct DynAstDynArrayEntry){elem_type, id};
  if (!a->structs_open && !a->filling_instances && !is_open) {
    fill_instances(a);
    layout_instances(a);
  }
  return DYN_TYPE_STRUCT_BASE + id;
}
static bool map_span_eq(DynSpan x, DynSpan y, const DynSource *s) {
  uint32_t lx = x.end_byte - x.start_byte, ly = y.end_byte - y.start_byte;
  if (lx != ly) return false;
  if (lx == 0) return true;
  if (!s || !s->text) return x.start_byte == y.start_byte;
  return memcmp(s->text + x.start_byte, s->text + y.start_byte, lx) == 0;
}
static DynType intern_map_entry(DynAstProgram *a, DynType key_type, DynType val_type) {
  if (ast_type_hash_prepare(&ast_map_entry_hash, a, a->struct_count)) {
    for (size_t i = ast_map_entry_hash.indexed; i < a->struct_count; ++i)
      if (a->structs[i].is_map_entry)
        ast_type_hash_insert(&ast_map_entry_hash, ast_hash_pair(a->structs[i].key_type, a->structs[i].val_type), (uint32_t)i);
    ast_map_entry_hash.indexed = a->struct_count;
    size_t mask = ast_map_entry_hash.capacity - 1;
    for (size_t pos = (size_t)ast_hash_pair(key_type, val_type) & mask; ast_map_entry_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = ast_map_entry_hash.slots[pos] - 1;
      DynAstStruct *st = &a->structs[i];
      if (st->is_map_entry && st->key_type == key_type && st->val_type == val_type)
        return DYN_TYPE_STRUCT_BASE + i;
    }
  } else {
    for (uint32_t i = 0; i < a->struct_count; ++i) {
      DynAstStruct *st = &a->structs[i];
      if (st->is_map_entry && st->key_type == key_type && st->val_type == val_type)
        return DYN_TYPE_STRUCT_BASE + i;
    }
  }
  if (a->struct_count >= DYN_TYPE_ENUM_BASE - DYN_TYPE_STRUCT_BASE || !ast_reserve_struct(a)) {
    a->allocation_failed = true;
    return DYN_TYPE_ERROR;
  }
  bool is_open = dyn_ast_type_is_open(a, key_type) || dyn_ast_type_is_open(a, val_type);
  DynAstStruct st = {.is_public = true, .open_instance = is_open,
                     .is_map_entry = true, .key_type = key_type, .val_type = val_type};
  uint32_t id = (uint32_t)a->struct_count;
  a->structs[a->struct_count++] = st;
  return DYN_TYPE_STRUCT_BASE + id;
}
DynType dyn_ast_intern_map(DynAstProgram *a, DynType key_type, DynType val_type,
                           DynSpan hash_span, DynSpan eq_span, const DynSource *s) {
  if (key_type == DYN_TYPE_ERROR || val_type == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
  if (key_type == DYN_TYPE_VOID || val_type == DYN_TYPE_VOID) {
    a->type_param_error = "map[K]V requires non-void key and value types";
    return DYN_TYPE_ERROR;
  }
  if (ast_type_hash_prepare(&ast_map_hash, a, a->struct_count)) {
    for (size_t i = ast_map_hash.indexed; i < a->struct_count; ++i)
      if (a->structs[i].is_map)
        ast_type_hash_insert(&ast_map_hash, ast_hash_pair(a->structs[i].key_type, a->structs[i].val_type), (uint32_t)i);
    ast_map_hash.indexed = a->struct_count;
    size_t mask = ast_map_hash.capacity - 1;
    for (size_t pos = (size_t)ast_hash_pair(key_type, val_type) & mask; ast_map_hash.slots[pos]; pos = (pos + 1) & mask) {
      uint32_t i = ast_map_hash.slots[pos] - 1;
      DynAstStruct *st = &a->structs[i];
      if (st->is_map && st->key_type == key_type && st->val_type == val_type &&
          map_span_eq(st->map_hash_span, hash_span, s) &&
          map_span_eq(st->map_eq_span, eq_span, s))
        return DYN_TYPE_STRUCT_BASE + i;
    }
  } else {
    for (uint32_t i = 0; i < a->struct_count; ++i) {
      DynAstStruct *st = &a->structs[i];
      if (st->is_map && st->key_type == key_type && st->val_type == val_type &&
          map_span_eq(st->map_hash_span, hash_span, s) &&
          map_span_eq(st->map_eq_span, eq_span, s))
        return DYN_TYPE_STRUCT_BASE + i;
    }
  }
  DynType entry_t = intern_map_entry(a, key_type, val_type);
  if (entry_t == DYN_TYPE_ERROR) return DYN_TYPE_ERROR;
  if (a->struct_count >= DYN_TYPE_ENUM_BASE - DYN_TYPE_STRUCT_BASE || !ast_reserve_struct(a)) {
    a->allocation_failed = true;
    return DYN_TYPE_ERROR;
  }
  bool is_open = dyn_ast_type_is_open(a, key_type) || dyn_ast_type_is_open(a, val_type);
  DynAstStruct st = {.nocopy = true, .is_public = true, .open_instance = is_open,
                     .is_map = true, .key_type = key_type, .val_type = val_type,
                     .entry_type = entry_t, .map_hash_span = hash_span, .map_eq_span = eq_span,
                     .map_hash_fn = UINT32_MAX, .map_eq_fn = UINT32_MAX};
  uint32_t id = (uint32_t)a->struct_count;
  a->structs[a->struct_count++] = st;
  if (!a->structs_open && !a->filling_instances && !is_open) {
    fill_instances(a);
    layout_instances(a);
  }
  return DYN_TYPE_STRUCT_BASE + id;
}
DynType dyn_ast_substitute(DynAstProgram *a, DynType t, const DynType *args) {
  if (dyn_type_is_param(t))
    return args[t - DYN_TYPE_PARAM_BASE];
  if (dyn_type_is_enum(t) && a->enums[t - DYN_TYPE_ENUM_BASE].open_instance) {
    DynAstEnum en = a->enums[t - DYN_TYPE_ENUM_BASE];
    if (en.is_fallible) {
      DynType ok_t = en.ok_type == DYN_TYPE_VOID ? DYN_TYPE_VOID : dyn_ast_substitute(a, en.ok_type, args);
      DynType err_t = en.err_type == DYN_TYPE_VOID ? DYN_TYPE_VOID : dyn_ast_substitute(a, en.err_type, args);
      return dyn_ast_intern_fallible(a, ok_t, err_t);
    }
    if (en.is_error_union) {
      DynType members[64];
      uint32_t n = en.variant_count < 64 ? en.variant_count : 64;
      for (uint32_t i = 0; i < n; ++i)
        members[i] = dyn_ast_substitute(a, a->variants[en.variant_start + i].payload_type, args);
      return dyn_ast_intern_error_union(a, members, n);
    }
    DynType concrete[DYN_MAX_TYPE_PARAMS];
    for (uint32_t i = 0; i < en.type_param_count; ++i)
      concrete[i] = dyn_ast_substitute(a, en.type_args[i], args);
    return dyn_ast_enum_instance(a, en.template_of - 1, concrete);
  }
  if (dyn_type_is_struct(t) && a->structs[t - DYN_TYPE_STRUCT_BASE].open_instance) {
    DynAstStruct st = a->structs[t - DYN_TYPE_STRUCT_BASE];
    if (st.is_dyn_array) {
      DynType et = dyn_ast_substitute(a, st.elem_type, args);
      return dyn_ast_intern_dyn_array(a, et);
    }
    if (st.is_soa) {
      DynType et = dyn_ast_substitute(a, st.elem_type, args);
      return dyn_ast_intern_soa(a, et);
    }
    if (st.is_map) {
      DynType kt = dyn_ast_substitute(a, st.key_type, args);
      DynType vt = dyn_ast_substitute(a, st.val_type, args);
      return dyn_ast_intern_map(a, kt, vt, st.map_hash_span, st.map_eq_span, a->instance_source);
    }
    if (st.is_map_entry) {
      DynType kt = dyn_ast_substitute(a, st.key_type, args);
      DynType vt = dyn_ast_substitute(a, st.val_type, args);
      return intern_map_entry(a, kt, vt);
    }
    DynType concrete[DYN_MAX_TYPE_PARAMS];
    for (uint32_t i = 0; i < st.type_param_count; ++i)
      concrete[i] = dyn_ast_substitute(a, st.type_args[i], args);
    return dyn_ast_struct_instance(a, st.template_of - 1, concrete);
  }
  if (dyn_type_is_pointer(t)) {
    DynAstPointer p = a->pointers[t - DYN_TYPE_POINTER_BASE];
    DynType pointee = dyn_ast_substitute(a, p.pointee, args);
    return pointee == p.pointee ? t : ast_intern_pointer(a, pointee, p.is_const);
  }
  if (dyn_type_is_slice(t)) {
    DynAstSlice p = a->slices[t - DYN_TYPE_SLICE_BASE];
    DynType element = dyn_ast_substitute(a, p.element, args);
    return element == p.element ? t : ast_intern_slice(a, element, p.is_const);
  }
  if (dyn_type_is_array(t)) {
    DynAstArray p = a->arrays[t - DYN_TYPE_ARRAY_BASE];
    DynType element = dyn_ast_substitute(a, p.element, args);
    if (p.is_open_extent) {
      if (p.const_param != DYN_TYPE_INFER && dyn_type_is_param(p.const_param)) {
        DynType sub = args[p.const_param - DYN_TYPE_PARAM_BASE];
        if (dyn_type_is_const_val(sub)) {
          uint64_t len = a->const_vals[sub - DYN_TYPE_CONST_BASE].value;
          return ast_intern_array(a, element, len);
        }
        return ast_intern_open_array(a, element, p.extent_expr, sub);
      }
      if (p.extent_expr.snapshot && a->instance_source) {
        uint64_t len = 0;
        unsigned remaining = 4096;
        if (ast_compact_extent(compact_node(p.extent_expr), a->instance_source, a, &len, 0, &remaining))
          return ast_intern_array(a, element, len);
      }
      return element == p.element ? t : ast_intern_open_array(a, element, p.extent_expr, p.const_param);
    }
    return element == p.element ? t : ast_intern_array(a, element, p.length);
  }
  if (dyn_type_is_function(t)) {
    DynAstFnType f = a->fn_types[t - DYN_TYPE_FN_BASE];
    DynType params[64];
    if (f.param_count > 64 || f.variadic)
      return t;
    bool changed = false;
    for (uint32_t i = 0; i < f.param_count; ++i) {
      params[i] = dyn_ast_substitute(a, a->fn_type_params[f.param_start + i], args);
      changed |= params[i] != a->fn_type_params[f.param_start + i];
    }
    DynType result = dyn_ast_substitute(a, f.return_type, args);
    if (!changed && result == f.return_type)
      return t;
    return ast_intern_fn_type_ex(a, params, f.param_count, result, f.in_region);
  }
  return t;
}
uint32_t dyn_ast_instantiate(DynAstProgram *a, const DynSource *s, uint32_t generic,
                             const DynType *args, uint32_t depth, DynSpan call,
                             uint64_t hash) {
  (void)s;
  DynAstGeneric g = a->generics[generic];
  if (a->instance_count == a->instance_capacity) {
    size_t c = a->instance_capacity ? a->instance_capacity * 2 : 16;
    void *p = realloc(a->instances, c * sizeof(*a->instances));
    if (!p) { a->allocation_failed = true; return UINT32_MAX; }
    a->instances = p;
    a->instance_capacity = c;
  }
  if (!ast_reserve_function(a))
    return UINT32_MAX;
  DynAstFn fn = a->functions[g.function];
  fn.is_generic = false;
  fn.interface_only = false;
  fn.is_instance = true;
  fn.body_pending = true;
  fn.instance = (uint32_t)a->instance_count;
  fn.param_start = (uint32_t)a->param_count;
  fn.param_count = 0;
  fn.region_local_id = UINT32_MAX;
  DynSpan saved_names[DYN_MAX_TYPE_PARAMS];
  DynType saved_types[DYN_MAX_TYPE_PARAMS];
  DynType saved_ctypes[DYN_MAX_TYPE_PARAMS];
  uint32_t saved_sc = a->scope_count;
  memcpy(saved_names, a->scope_names, sizeof(saved_names));
  memcpy(saved_types, a->scope_types, sizeof(saved_types));
  memcpy(saved_ctypes, a->scope_const_types, sizeof(saved_ctypes));
  memcpy(a->scope_names, g.type_names, sizeof(a->scope_names));
  memcpy(a->scope_types, args, g.type_param_count * sizeof(*args));
  memcpy(a->scope_const_types, g.const_param_types, sizeof(a->scope_const_types));
  a->scope_count = g.type_param_count;
  fn.return_type = dyn_ast_substitute(a, g.return_pattern, args);
  if (g.variadic) {
    fn.variadic = true;
    fn.variadic_name = g.variadic_name;
    fn.variadic_type = ast_intern_slice(a, dyn_ast_substitute(a, g.variadic_pattern, args), true);
    fn.variadic_local_id = UINT32_MAX;
  }
  for (uint32_t i = 0; i < g.param_count; ++i) {
    DynAstGenericParam p = a->generic_params[g.param_start + i];
    if (p.is_type)
      continue;
    if (!ast_reserve_param(a)) {
      memcpy(a->scope_names, saved_names, sizeof(saved_names));
      memcpy(a->scope_types, saved_types, sizeof(saved_types));
      memcpy(a->scope_const_types, saved_ctypes, sizeof(saved_ctypes));
      a->scope_count = saved_sc;
      return UINT32_MAX;
    }
    a->params[a->param_count++] = (DynAstParam){
        .name = p.name, .type = dyn_ast_substitute(a, p.pattern, args),
        .local_id = UINT32_MAX};
    ++fn.param_count;
  }
  memcpy(a->scope_names, saved_names, sizeof(saved_names));
  memcpy(a->scope_types, saved_types, sizeof(saved_types));
  memcpy(a->scope_const_types, saved_ctypes, sizeof(saved_ctypes));
  a->scope_count = saved_sc;
  DynAstInstance instance = {.generic = generic, .function = (uint32_t)a->function_count,
                             .depth = depth, .caller = UINT32_MAX, .call = call, .hash = hash};
  memcpy(instance.args, args, g.type_param_count * sizeof(*args));
  a->instances[a->instance_count++] = instance;
  a->functions[a->function_count] = fn;
  return (uint32_t)a->function_count++;
}
bool dyn_ast_lower_instance(DynAstProgram *a, const DynSource *s, uint32_t function,
                            unsigned *errors) {
  DynAstFn *fn = &a->functions[function];
  fn->body_pending = false;
  DynAstInstance instance = a->instances[fn->instance];
  DynAstGeneric g = a->generics[instance.generic];
  CompactNode prepared = compact_none();
  for (CompactNode c = compact_first(compact_node(g.compact_node)); !compact_null(c); c = compact_next(c))
    if (compact_kind(c) == SRC_BLOCK) prepared = c;
  memcpy(a->scope_names, g.type_names, sizeof(a->scope_names));
  memcpy(a->scope_types, instance.args, sizeof(a->scope_types));
  memcpy(a->scope_const_types, g.const_param_types, sizeof(a->scope_const_types));
  memcpy(a->scope_constraints, g.type_constraints, sizeof(a->scope_constraints));
  a->scope_count = g.type_param_count;
  uint32_t start = 0, count = 0;
  bool ok = !compact_null(prepared) &&
      ast_compact_block(prepared, s, a, errors, 0, &start, &count);
  a->scope_count = 0;
  fn = &a->functions[function];
  fn->body_start = start;
  fn->body_count = count;
  return ok;
}
uint64_t ast_declaration_owner(DynSpan name, const DynSource *s) {
  if (s->modules.count) {
    uint32_t m = dyn_source_module_at(s, name.start_byte);
    return m < s->modules.count ? s->modules.modules[m].owner_hash : 0;
  }
  const char *text = s->text + name.start_byte;
  size_t prefix = dyn_module_prefix_length(text, name.end_byte - name.start_byte);
  if (!prefix) return 0;
  char path[2048];
  dyn_module_prefix_path(text, prefix, path, sizeof(path));
  return dyn_module_owner_value(path);
}
static uint64_t type_layout(DynType t, bool alignment, DynAstProgram *a,
                            LayoutState *ls, const DynSource *s,
                            unsigned *errors);
static bool layout_enum(uint32_t id, DynAstProgram *a, LayoutState *ls,
                        const DynSource *s, unsigned *errors);
static bool layout_struct(uint32_t id, DynAstProgram *a, LayoutState *ls,
                          const DynSource *s, unsigned *errors) {
  if (id < ls->s_base)
    return a->structs[id].size != 0 || a->structs[id].is_template || a->structs[id].open_instance;
  unsigned char *slot = &ls->s_state[id - ls->s_base];
  if (*slot == 2)
    return true;
  if (*slot == 1) {
    ast_diagnostic_span(a->structs[id].span, s, errors,
                    "struct contains itself by value");
    return false;
  }
  if (a->structs[id].is_template || a->structs[id].open_instance) {
    *slot = 2;
    return true;
  }
  *slot = 1;
  DynAstStruct *st = &a->structs[id];
  if (!st->field_count) {
    /* Empty values occupy one byte (or explicit_align when aligned). This keeps
       array elements and distinct addresses representable without special
       zero-sized pointer rules. */
    st->size = st->alignment = st->explicit_align ? st->explicit_align : 1;
    *slot = 2;
    return true;
  }
  uint64_t size = 0, max_align = 1;
  uint64_t limit = dyn_target_pointer_bytes(dyn_context_target(&s->context)) == 4 ? UINT32_MAX : UINT64_MAX;
  for (uint32_t i = 0; i < st->field_count; ++i) {
    DynAstField *f = &a->fields[st->field_start + i];
    uint64_t align = st->packed
                         ? 1
                         : type_layout(f->type, true, a, ls, s, errors),
             field_size = type_layout(f->type, false, a, ls, s, errors);
    if (!align || !field_size)
      return false;
    if (align > max_align)
      max_align = align;
    if (st->is_union) {
      f->offset = 0;
      if (field_size > size)
        size = field_size;
    } else {
      if (size > limit - (align - 1)) goto oversized_struct;
      size = (size + align - 1) / align * align;
      f->offset = size;
      if (field_size > limit - size) goto oversized_struct;
      size += field_size;
    }
  }
  if (!size) size = 1;
  if (st->explicit_align > max_align)
    max_align = st->explicit_align;
  if (size > limit - (max_align - 1)) goto oversized_struct;
  size = (size + max_align - 1) / max_align * max_align;
  st->size = size;
  st->alignment = max_align;
  *slot = 2;
  return true;
oversized_struct:
  ast_diagnostic_span(st->span, s, errors, "struct layout exceeds target address space");
  return false;
}
static uint64_t type_layout(DynType t, bool alignment, DynAstProgram *a,
                            LayoutState *ls, const DynSource *s,
                            unsigned *errors) {
  if (dyn_type_is_struct(t)) {
    uint32_t id = t - DYN_TYPE_STRUCT_BASE;
    if (id >= a->struct_count || !layout_struct(id, a, ls, s, errors))
      return 0;
    return alignment ? a->structs[id].alignment : a->structs[id].size;
  }
  if (dyn_type_is_enum(t)) {
    uint32_t id = t - DYN_TYPE_ENUM_BASE;
    if (id >= a->enum_count || !layout_enum(id, a, ls, s, errors)) return 0;
    DynAstEnum *en = &a->enums[id];
    return alignment ? en->alignment : en->size;
  }
  if (dyn_type_is_array(t)) {
    DynAstArray *x = &a->arrays[t - DYN_TYPE_ARRAY_BASE];
    uint64_t unit = type_layout(x->element, alignment, a, ls, s, errors);
    uint64_t limit = dyn_target_pointer_bytes(dyn_context_target(&s->context)) == 4 ? UINT32_MAX : UINT64_MAX;
    if (!alignment && unit && x->length > limit / unit) {
      ast_diagnostic_span((DynSpan){0}, s, errors, "array layout exceeds target address space");
      return 0;
    }
    return alignment ? unit : unit * x->length;
  }
  unsigned pointer = dyn_target_pointer_bytes(dyn_context_target(&s->context));
  if (dyn_type_is_slice(t) || t == DYN_TYPE_STRING)
    return alignment ? pointer : 2 * pointer;
  if (t == DYN_TYPE_ANY) return alignment ? 8 : 16;
  if (t == DYN_TYPE_I128 || t == DYN_TYPE_U128) return 16;
  if (dyn_type_is_simd(t)) return alignment ? dyn_simd_align(t) : dyn_simd_bytes(t);
  if (dyn_type_is_pointer(t) || dyn_type_is_function(t) || t == DYN_TYPE_RAWPTR || t == DYN_TYPE_CSTR ||
      t == DYN_TYPE_REGION || t == DYN_TYPE_USIZE || t == DYN_TYPE_ISIZE) return pointer;
  uint64_t size = t == DYN_TYPE_BOOL || t == DYN_TYPE_I8 || t == DYN_TYPE_U8 ? 1
                  : t == DYN_TYPE_I16 || t == DYN_TYPE_U16 ? 2
                  : t == DYN_TYPE_I32 || t == DYN_TYPE_U32 || t == DYN_TYPE_F32
                      ? 4
                      : 8;
  return size;
}
static bool layout_enum(uint32_t id, DynAstProgram *a, LayoutState *ls,
                        const DynSource *s, unsigned *errors) {
  if (id < ls->e_base)
    return a->enums[id].size != 0 || a->enums[id].is_template || a->enums[id].open_instance;
  unsigned char *slot = &ls->e_state[id - ls->e_base];
  if (a->enums[id].is_template || a->enums[id].open_instance) *slot = 2;
  if (*slot == 2) return true;
  if (*slot == 1) {
    ast_diagnostic_span(a->enums[id].name, s, errors,
                    "enum contains itself by value");
    return false;
  }
  *slot = 1;
  DynAstEnum *en = &a->enums[id];
  uint64_t tag_size = type_layout(en->tag_type, false, a, ls, s, errors),
           tag_align = type_layout(en->tag_type, true, a, ls, s, errors);
  en->payload_alignment = 1;
  en->payload_size = 0;
  for (uint32_t j = 0; j < en->variant_count; ++j) {
    DynType p = a->variants[en->variant_start + j].payload_type;
    if (p == DYN_TYPE_VOID)
      continue;
    uint64_t pa = type_layout(p, true, a, ls, s, errors),
             ps = type_layout(p, false, a, ls, s, errors);
    if (!pa || !ps) {
      ast_diagnostic_span(a->variants[en->variant_start + j].name, s, errors,
                      "recursive or incomplete enum payload layout");
      continue;
    }
    if (pa > en->payload_alignment)
      en->payload_alignment = pa;
    if (ps > en->payload_size)
      en->payload_size = ps;
  }
  en->alignment =
      tag_align > en->payload_alignment ? tag_align : en->payload_alignment;
  uint64_t offset = (tag_size + en->payload_alignment - 1) /
                    en->payload_alignment * en->payload_alignment;
  uint64_t limit = dyn_target_pointer_bytes(dyn_context_target(&s->context)) == 4 ? UINT32_MAX : UINT64_MAX;
  if (en->payload_size > limit - offset ||
      offset + en->payload_size > limit - (en->alignment - 1)) {
    ast_diagnostic_span(en->name, s, errors, "enum layout exceeds target address space");
    return false;
  }
  en->size = (offset + en->payload_size + en->alignment - 1) / en->alignment *
             en->alignment;
  *slot = 2;
  return true;
}
static bool compute_layouts_v2(DynAstProgram *a, const DynSource *s,
                               unsigned *errors) {
  size_t count = a->struct_count + a->enum_count;
  unsigned char *state = calloc(count, 1);
  if (count && !state) {
    a->allocation_failed = true;
    return false;
  }
  LayoutState ls = {state, state + a->struct_count, 0, 0};
  for (uint32_t i = 0; i < a->enum_count; ++i)
    layout_enum(i, a, &ls, s, errors);
  for (uint32_t i = 0; i < a->struct_count; ++i)
    layout_struct(i, a, &ls, s, errors);
  a->structs_laid_out = (uint32_t)a->struct_count;
  a->enums_laid_out = (uint32_t)a->enum_count;
  free(state);
  return true;
}
uint32_t ast_find_function(DynNameIndex *index, DynAstProgram *a, DynSpan name,
                              const DynSource *s) {
  return dyn_name_index_find(index, a->function_count ? &a->functions[0].name : NULL,
                             sizeof(*a->functions), a->function_count, name, s,
                             true, &a->allocation_failed);
}
uint32_t ast_find_global(DynNameIndex *index, DynAstProgram *a, DynSpan name,
                            const DynSource *s) {
  return dyn_name_index_find(index, a->global_count ? &a->globals[0].name : NULL,
                             sizeof(*a->globals), a->global_count, name, s,
                             true, &a->allocation_failed);
}
bool ast_reserve_generic(DynAstProgram *a, size_t params) {
  if (a->generic_count == a->generic_capacity) {
    size_t c = a->generic_capacity ? a->generic_capacity * 2 : 8;
    void *p = realloc(a->generics, c * sizeof(*a->generics));
    if (!p) { a->allocation_failed = true; return false; }
    a->generics = p;
    a->generic_capacity = c;
  }
  if (a->generic_param_count + params > a->generic_param_capacity) {
    size_t c = a->generic_param_capacity ? a->generic_param_capacity * 2 : 16;
    while (c < a->generic_param_count + params) c *= 2;
    void *p = realloc(a->generic_params, c * sizeof(*a->generic_params));
    if (!p) { a->allocation_failed = true; return false; }
    a->generic_params = p;
    a->generic_param_capacity = c;
  }
  return true;
}
/* An owner key is "root", a module symbol path, or legacy "dyn_m<hex>". */
uint64_t ast_owner_key_value(const char *owner_key) {
  if (!owner_key || !strcmp(owner_key, "root"))
    return 0;
  char key[4200];
  int n = snprintf(key, sizeof(key), "%s_x", owner_key);
  size_t prefix = n > 0 && (size_t)n < sizeof(key) ? dyn_module_prefix_length(key, (size_t)n) : 0;
  if (prefix) {
    char path[2048];
    dyn_module_prefix_path(key, prefix, path, sizeof(path));
    return dyn_module_owner_value(path);
  }
  return dyn_module_owner_value(owner_key);
}

static bool compact_close_structs(DynAstProgram *a) {
  fill_instances(a);
  return !a->allocation_failed;
}
static bool compact_open_late_instances(DynAstProgram *a) {
  a->structs_open = false;
  return true;
}
static bool lower_declarations(DynSpan root, const DynSource *s, DynAstProgram *a,
                               unsigned *errors, const char *owner_key, bool lazy) {
  unsigned before = *errors;
  DynNameIndex functions = {0}, globals = {0};
  a->structs_open = true;
  a->instance_source = s;
  bool declarations_ok = ast_compact_add_enum_names(s, a, errors) &&
      ast_compact_add_struct_names(s, a, errors) && ast_compact_add_alias_names(s, a, errors) &&
      ast_compact_add_struct_fields(s, a, errors) && ast_compact_add_enum_variants(s, a, errors) &&
      compact_close_structs(a) &&
      compute_layouts_v2(a, s, errors) && compact_open_late_instances(a) && ast_compact_add_globals(s, a, errors, &globals) &&
      ast_compact_add_asserts(s, a, errors) && ast_compact_add_function_signatures(s, a, errors, &functions, &globals);
  if (!declarations_ok) {
    ast_name_index_free(&functions);
    ast_name_index_free(&globals);
    if (a->invalid_array_extent.end_byte)
      diagnostic(a->invalid_array_extent, s, errors,
          "array length requires nonnegative integer constant arithmetic (no runtime values, cycles, overflow, or division by zero)");
    if (*errors == before)
      diagnostic(root, s, errors, "out of memory");
    return false;
  }
  ast_compact_lower_function_bodies(s, a, errors, owner_key, &functions, lazy);
  /* Release syntax snapshots not needed by generic templates, deferred comptime
     statements, or constant extents before sema runs: files without any of those
     need no syntax tree after body lowering. */
  if (a->compact_declarations) {
    size_t retain_cap = a->generic_count + a->comptime_node_count;
    for (size_t i = 0; i < a->struct_count; ++i)
      if (a->structs[i].is_template && a->structs[i].template_node.snapshot) ++retain_cap;
    for (size_t i = 0; i < a->enum_count; ++i)
      if (a->enums[i].is_template && a->enums[i].template_node.snapshot) ++retain_cap;
    if (retain_cap) {
      a->compact_bodies = calloc(retain_cap, sizeof(*a->compact_bodies));
      if (!a->compact_bodies) {
        a->allocation_failed = true;
      } else {
        for (size_t i = 0; i < a->generic_count; ++i) {
          ExpSnapshot *snap = a->generics[i].compact_node.snapshot;
          if (snap && exp_snapshot_retain(snap))
            a->compact_bodies[a->compact_body_count++].snapshot = snap;
        }
        for (size_t i = 0; i < a->comptime_node_count; ++i) {
          ExpSnapshot *snap = a->comptime_nodes[i].snapshot;
          if (snap && exp_snapshot_retain(snap))
            a->compact_bodies[a->compact_body_count++].snapshot = snap;
        }
        for (size_t i = 0; i < a->struct_count; ++i) {
          ExpSnapshot *snap = a->structs[i].is_template ? a->structs[i].template_node.snapshot : NULL;
          if (snap && exp_snapshot_retain(snap))
            a->compact_bodies[a->compact_body_count++].snapshot = snap;
        }
        for (size_t i = 0; i < a->enum_count; ++i) {
          ExpSnapshot *snap = a->enums[i].is_template ? a->enums[i].template_node.snapshot : NULL;
          if (snap && exp_snapshot_retain(snap))
            a->compact_bodies[a->compact_body_count++].snapshot = snap;
        }
      }
    }
    if (!a->allocation_failed) {
      bool has_templates = a->compact_body_count > 0;
      size_t kept = 0;
      for (size_t i = 0; i < a->compact_declaration_count; ++i) {
        CompactNode d = compact_first(compact_declaration(a, i));
        if (has_templates && compact_kind(d) == SRC_CONST && ast_compact_integer_constant(d, s, a)) {
          a->compact_declarations[kept++] = a->compact_declarations[i];
        } else {
          exp_snapshot_release(a->compact_declarations[i].ref.snapshot);
        }
      }
      a->compact_declaration_count = kept;
    }
  }
  *errors += a->instance_errors;
  a->instance_errors = 0;
  if (a->invalid_array_extent.end_byte)
    diagnostic(a->invalid_array_extent, s, errors,
        "array length requires nonnegative integer constant arithmetic (no runtime values, cycles, overflow, or division by zero)");
  ast_name_index_free(&functions);
  ast_name_index_free(&globals);
  if (a->type_capacity_exceeded)
    diagnostic(root, s, errors, "interned type capacity exceeded");
  bool found = false;
  for (uint32_t i = 0; i < a->function_count; ++i)
    if (a->functions[i].is_main)
      found = true;
  return found;
}
bool dyn_ast_lower_compact(const DynSource *s, DynAstProgram *a,
                           unsigned *errors, const char *owner_key) {
  return dyn_ast_lower_compact_lazy(s, a, errors, owner_key, false);
}
bool dyn_ast_lower_compact_lazy(const DynSource *s, DynAstProgram *a,
                                unsigned *errors, const char *owner_key, bool lazy) {
  memset(a,0,sizeof(*a));
  ast_type_hashes_reset();
  lowering_gap_module[0] = 0;
  DynSpan root={s->compact_root_start,s->compact_root_end};
  size_t count=s->syntax_part_count ? s->syntax_part_count : 1;
  for (size_t i=0;i<count;++i) {
    const ExpSnapshotTree *tree=exp_snapshot_tree(s->syntax_part_count ? s->compact_parts[i] : s->compact);
    if (!tree) { diagnostic(root,s,errors,"missing validated compact source"); return false; }
    for (uint32_t child=tree->nodes[tree->root].first;child!=UINT32_MAX;child=tree->nodes[child].next) {
      if (a->decl_count==UINT32_MAX) { diagnostic(root,s,errors,"too many declarations"); return false; }
      ++a->decl_count;
    }
  }
  if (!ast_compact_prepare_bodies(a,s)) {
    a->decl_count=0;
    if (a->allocation_failed) diagnostic(root,s,errors,"out of memory");
    return false;
  }
  a->decl_count=0;
  return lower_declarations(root,s,a,errors,owner_key,lazy);
}

#undef diagnostic
