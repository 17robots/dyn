#ifndef DYN_AST_INTERNAL_H
#define DYN_AST_INTERNAL_H

#include "dyn_hash.h"
#include "dyn_load.h"
#include "dyn_ast.h"
#include "dyn_pool.h"
#include "dyn_compact.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#ifndef _WIN32
#include <pthread.h>
#include <unistd.h>
#endif

typedef struct {
  const ExpSnapshotTree *tree;
  uint32_t id, offset;
  ExpSnapshot *snapshot;
} CompactNode;

struct DynCompactDeclaration {
  DynAstCompactRef ref;
};

struct DynCompactBody {
  ExpSnapshot *snapshot;
  uint32_t node, offset, function_start;
};

static inline uint64_t ast_bytes_hash(const char *text, size_t length) {
  const unsigned char *p = (const unsigned char *)text;
  uint64_t h = DYN_HASH_K0 ^ (uint64_t)length;
  size_t n = length;
  while (n >= 8) {
    h = dyn_hash_lane(h, dyn_hash_word(p), DYN_HASH_K1);
    p += 8;
    n -= 8;
  }
  if (n) {
    uint64_t tail = 0;
    memcpy(&tail, p, n);
    h = dyn_hash_lane(h, tail, DYN_HASH_K2);
  }
  return dyn_hash_finish(h);
}
static inline uint64_t ast_mix_mod(uint64_t h, uint32_t mod_id) {
  return dyn_hash_finish(h ^ ((uint64_t)mod_id * UINT64_C(0x9e3779b97f4a7c15)));
}
static inline DynSpan ast_index_span(const void *names, size_t stride, size_t i) {
  DynSpan name;
  memcpy(&name, (const unsigned char *)names + stride * i, sizeof(name));
  return name;
}
static inline uint32_t ast_name_index_find_mod(const DynNameIndex *index, const void *names,
                                               size_t stride, const DynSource *s, uint32_t use_mod,
                                               const char *un, size_t ul, uint64_t base_h,
                                               bool check_prelude) {
  size_t mask = index->capacity - 1;
  uint64_t h = ast_mix_mod(base_h, use_mod);
  uint32_t h32 = (uint32_t)(h ^ (h >> 32));
  for (size_t pos = (size_t)h & mask; index->slots[pos].id; pos = (pos + 1) & mask) {
    const DynNameSlot *slot = &index->slots[pos];
    if (slot->hash != h32 || slot->mod != use_mod) continue;
    uint32_t id = slot->id - 1;
    DynSpan declaration = ast_index_span(names, stride, id);
    if (declaration.end_byte - declaration.start_byte == ul &&
        !memcmp(s->text + declaration.start_byte, un, ul))
      return id;
  }
  if (check_prelude && index->has_prelude && use_mod != DYN_MODULE_PRELUDE) {
    h = ast_mix_mod(base_h, DYN_MODULE_PRELUDE);
    h32 = (uint32_t)(h ^ (h >> 32));
    for (size_t pos = (size_t)h & mask; index->slots[pos].id; pos = (pos + 1) & mask) {
      const DynNameSlot *slot = &index->slots[pos];
      if (slot->hash != h32 || slot->mod != DYN_MODULE_PRELUDE) continue;
      uint32_t id = slot->id - 1;
      DynSpan declaration = ast_index_span(names, stride, id);
      if (declaration.end_byte - declaration.start_byte == ul &&
          !memcmp(s->text + declaration.start_byte, un, ul))
        return id;
    }
  }
  return UINT32_MAX;
}

static inline CompactNode compact_none(void) { return (CompactNode){.id = UINT32_MAX}; }
static inline bool compact_null(CompactNode n) { return !n.tree || n.id == UINT32_MAX; }
static inline const ExpNode *compact_data(CompactNode n) { return &n.tree->nodes[n.id]; }
static inline uint16_t compact_kind(CompactNode n) { return compact_null(n) ? UINT16_MAX : compact_data(n)->kind; }
static inline DynSpan compact_span(CompactNode n) {
  return compact_null(n) ? (DynSpan){0} : (DynSpan){n.offset + compact_data(n)->start, n.offset + compact_data(n)->end};
}
static inline CompactNode compact_first(CompactNode n) {
  if (!compact_null(n)) n.id = compact_data(n)->first;
  return n;
}
static inline CompactNode compact_next(CompactNode n) {
  if (!compact_null(n)) n.id = compact_data(n)->next;
  return n;
}
static inline CompactNode compact_child(CompactNode n, uint32_t at) {
  n = compact_first(n);
  while (at-- && !compact_null(n)) n = compact_next(n);
  return n;
}
static inline uint32_t compact_count(CompactNode n) {
  uint32_t count = 0;
  for (n = compact_first(n); !compact_null(n); n = compact_next(n)) ++count;
  return count;
}
static inline CompactNode compact_last(CompactNode n) {
  CompactNode last = compact_none();
  for (n = compact_first(n); !compact_null(n); n = compact_next(n)) last = n;
  return last;
}
static inline CompactNode compact_unwrap(CompactNode n) {
  while (compact_kind(n) == EXP_GROUP) n = compact_first(n);
  return n;
}
static inline DynAstCompactRef compact_reference(CompactNode n) {
  return (DynAstCompactRef){n.snapshot, n.id, n.offset};
}
static inline CompactNode compact_node(DynAstCompactRef ref) {
  return ref.snapshot ? (CompactNode){exp_snapshot_tree(ref.snapshot), ref.node, ref.offset, ref.snapshot} : compact_none();
}
static inline CompactNode compact_declaration(const DynAstProgram *a, size_t index) {
  return compact_node(a->compact_declarations[index].ref);
}
static inline CompactNode compact_field(CompactNode n, ExpField field) {
  for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c))
    if (compact_data(c)->field == field) return c;
  return compact_none();
}

/* ast.c internal functions */
void ast_diagnostic_span(DynSpan p, const DynSource *s, unsigned *errors, const char *message);
static inline void compact_diagnostic(CompactNode n, const DynSource *s, unsigned *errors, const char *message) {
  ast_diagnostic_span(compact_span(n), s, errors, message);
}
bool ast_reserve_expr(DynAstProgram *a);
bool ast_reserve_stmt(DynAstProgram *a);
bool ast_reserve_pattern(DynAstProgram *a);
bool ast_reserve_case_arm(DynAstProgram *a);
bool ast_reserve_child(DynAstProgram *a);
bool ast_reserve_item(DynAstProgram *a);
bool ast_reserve_items(DynAstProgram *a, size_t count);
bool ast_reserve_field(DynAstProgram *a);
bool ast_reserve_struct(DynAstProgram *a);
bool ast_reserve_enum(DynAstProgram *a);
bool ast_reserve_variant(DynAstProgram *a);
bool ast_reserve_param(DynAstProgram *a);
bool ast_reserve_function(DynAstProgram *a);
bool ast_reserve_global(DynAstProgram *a);
bool ast_reserve_string(DynAstProgram *a);
bool ast_reserve_alias(DynAstProgram *a);
bool ast_reserve_meta(DynAstProgram *a);
bool ast_push_constraint_type(DynAstProgram *a, DynType t);
bool ast_push_constraint_meta(DynAstProgram *a, DynType t);
bool ast_push_type_set_member(DynAstProgram *a, DynType t);
bool ast_reserve_generic(DynAstProgram *a, size_t params);
void ast_type_hashes_reset(void);
DynType ast_intern_pointer(DynAstProgram *a, DynType pointee, bool is_const);
DynType ast_intern_array(DynAstProgram *a, DynType element, uint64_t length);
DynType ast_intern_slice(DynAstProgram *a, DynType element, bool is_const);
DynType ast_intern_fn_type_ex(DynAstProgram *a, const DynType *params, uint32_t count, DynType result, bool in_region);
bool ast_report_reserved_name(DynSpan name, const DynSource *s, unsigned *errors);
uint32_t ast_find_struct(DynAstProgram *a, DynSpan name, const DynSource *s);
uint32_t ast_find_enum(DynAstProgram *a, DynSpan name, const DynSource *s);
uint32_t ast_find_alias(DynAstProgram *a, DynSpan name, const DynSource *s);
uint32_t ast_find_function(DynNameIndex *index, DynAstProgram *a, DynSpan name, const DynSource *s);
uint32_t ast_find_global(DynNameIndex *index, DynAstProgram *a, DynSpan name, const DynSource *s);
DynOperator ast_op_from(const char *s);
DynType ast_resolve_alias(DynAstProgram *a, uint32_t id, const DynSource *s);
uint64_t ast_parse_uint(DynSpan n, const DynSource *s, bool *ok);
bool ast_parse_char(DynSpan n, const DynSource *s, uint64_t *value);
uint32_t ast_parse_string(DynSpan n, const DynSource *s, DynAstProgram *a, unsigned *errors);
DynType ast_parse_type_name(DynSpan p, const DynSource *s, DynAstProgram *a);
DynType ast_scope_type(DynAstProgram *a, DynSpan name, const DynSource *s, bool introduce);
uint64_t ast_declaration_owner(DynSpan name, const DynSource *s);
uint64_t ast_owner_key_value(const char *owner_key);

/* ast_compact.c internal functions */
void ast_compact_report_unknown_type(CompactNode n, const DynSource *s, unsigned *errors, const char *fallback);
bool ast_compact_flag(CompactNode n, unsigned flag);
DynType ast_compact_type(CompactNode n, const DynSource *s, DynAstProgram *a);
void ast_compact_record_type_arg_aliases(CompactNode n, const DynSource *s, DynAstProgram *a,
                                         uint8_t target_kind, uint32_t target_id);
DynType ast_compact_type_for_init(CompactNode type_node, CompactNode init_node, bool has_init,
                                  const DynSource *s, DynAstProgram *a, unsigned *errors, bool *reported);
DynExprId ast_compact_expr(CompactNode node, const DynSource *s, DynAstProgram *a, unsigned *errors);
bool ast_compact_integer_constant(CompactNode declaration, const DynSource *s, DynAstProgram *a);
bool ast_compact_extent(CompactNode n, const DynSource *s, DynAstProgram *a, uint64_t *value, unsigned depth, unsigned *remaining);
void ast_compact_resolve_template_defaults(DynAstProgram *a, uint32_t id, bool enumeration, const DynSource *s, unsigned *errors);
DynType ast_compact_fill_template_defaults(DynAstProgram *a, uint32_t id, bool enumeration, const DynSource *s, DynType *args);
bool ast_compact_block(CompactNode block, const DynSource *s, DynAstProgram *a,
                       unsigned *errors, uint32_t loop_depth, uint32_t *start, uint32_t *count);
uint32_t ast_add_comptime_node(DynAstProgram *a, CompactNode n);
bool ast_lower_comptime_block(DynAstProgram *a, const DynSource *s, uint32_t fn_id,
                              uint32_t ref_idx, uint32_t loop_depth, bool from_unroll,
                              unsigned *errors, uint32_t *out_start, uint32_t *out_count);
uint32_t ast_lower_comptime_if_branch(DynAstProgram *a, const DynSource *s, uint32_t fn_id,
                                      uint32_t ref_idx, bool take_then, uint32_t loop_depth,
                                      bool from_unroll, unsigned *errors,
                                      uint32_t *out_start, uint32_t *out_count);
void ast_record_comptime_vet(DynAstProgram *a, DynAstComptimeVet entry);
DynType ast_compact_alias_type(DynAstCompactRef ref, const DynSource *s, DynAstProgram *a);
bool ast_compact_resolve_alias_set(DynAstProgram *a, uint32_t alias_id, const DynSource *s, bool *is_set);
void ast_compact_type_constraint(CompactNode node, const DynSource *s, DynAstProgram *a,
                                 unsigned *errors, DynAstTypeConstraint *out);
void ast_compact_meta_list(CompactNode node, const DynSource *s, DynAstProgram *a,
                           unsigned *errors, uint32_t *out_start, uint32_t *out_count);
bool ast_compact_prepare_bodies(DynAstProgram *a, const DynSource *s);
void ast_compact_build_const_index(DynAstProgram *a, const DynSource *s);

/* ast_compact_declarations.c internal functions */
bool ast_compact_add_enum_names(const DynSource *s, DynAstProgram *a, unsigned *errors);
bool ast_compact_add_struct_names(const DynSource *s, DynAstProgram *a, unsigned *errors);
bool ast_compact_add_alias_names(const DynSource *s, DynAstProgram *a, unsigned *errors);
bool ast_compact_add_struct_fields(const DynSource *s, DynAstProgram *a, unsigned *errors);
bool ast_compact_add_enum_variants(const DynSource *s, DynAstProgram *a, unsigned *errors);
bool ast_compact_add_globals(const DynSource *s, DynAstProgram *a, unsigned *errors, DynNameIndex *globals);
bool ast_compact_collect_file_metas(const DynSource *s, DynAstProgram *a, unsigned *errors);
bool ast_compact_add_asserts(const DynSource *s, DynAstProgram *a, unsigned *errors);
bool ast_compact_add_function_signatures(const DynSource *s, DynAstProgram *a, unsigned *errors, DynNameIndex *index, DynNameIndex *globals);
void ast_compact_lower_function_bodies(const DynSource *s, DynAstProgram *a, unsigned *errors, const char *owner_key, DynNameIndex *index, bool lazy);
uint32_t ast_compact_register_fn_literal(CompactNode node, const DynSource *s, DynAstProgram *a,
                                         unsigned *errors, uint32_t enclosing_fn_plus1,
                                         CompactNode *out_block);

#endif
