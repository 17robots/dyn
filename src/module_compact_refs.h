#ifndef DYN_MODULE_COMPACT_REFS_H
#define DYN_MODULE_COMPACT_REFS_H
#include "dyn_name_text.h"
/* Concrete source-reference checks over immutable compact nodes. Module lookup
   and diagnostics share the production policy; recovery keeps its TS walker. */
static uint32_t compact_ref_unwrap(const ExpSnapshotTree *tree, uint32_t node) {
  while (node != UINT32_MAX && tree->nodes[node].kind != EXP_DOT_NAME &&
         tree->nodes[node].first != UINT32_MAX &&
         tree->nodes[tree->nodes[node].first].next == UINT32_MAX)
    node = tree->nodes[node].first;
  return node;
}
static char *compact_ref_text(DynNameText *t, const DynSource *s, const ExpSnapshotTree *tree, uint32_t id) {
  t->text = NULL;
  if (id == UINT32_MAX) return NULL;
  const ExpNode *node = &tree->nodes[id];
  return dyn_name_text(t, s->text + node->start, node->end - node->start);
}
static bool compact_ref_value_type(const ExpSnapshotTree *tree, uint32_t id) {
  uint32_t parent = tree->nodes[id].parent;
  while (parent != UINT32_MAX && tree->nodes[parent].kind == EXP_TYPE)
    parent = tree->nodes[parent].parent;
  return parent != UINT32_MAX && (tree->nodes[parent].kind == EXP_TYPEOF ||
    tree->nodes[parent].kind == EXP_SIZE || tree->nodes[parent].kind == EXP_ALIGN);
}
/* Names reserved for built-in vector types, so they cannot be shadowed
   by an ordinary identifier. */
static bool compact_reserved_vector_name(const char *text, size_t length) {
  if (length != 5) return false;
  switch (text[0]) {
  case 'u':
    return !memcmp(text, "u8x16", 5) || !memcmp(text, "u16x8", 5) ||
           !memcmp(text, "u32x4", 5) || !memcmp(text, "u64x2", 5);
  case 'i':
    return !memcmp(text, "i8x16", 5) || !memcmp(text, "i16x8", 5) ||
           !memcmp(text, "i32x4", 5) || !memcmp(text, "i64x2", 5);
  case 'f':
    return !memcmp(text, "f32x4", 5) || !memcmp(text, "f64x2", 5);
  default:
    return false;
  }
}
typedef struct {
  const ModuleInterface *self_iface;
  const ModuleInterface *const *target_ifaces;
  const bool *target_reshaped;
  const size_t *alias_lens;
} CompactRefCache;
static inline size_t compact_find_alias(char **aliases, const size_t *lens, size_t count,
                                        const char *text, size_t len) {
  for (size_t i = 0; i < count; ++i)
    if (lens[i] == len && !memcmp(aliases[i], text, len))
      return i;
  return count;
}
static inline bool compact_imported_decl_len(const ModuleInterface *const *ifaces, size_t count,
                                             const char *name, size_t len) {
  for (size_t i = 0; i < count; ++i) {
    bool pub = false;
    if (decl_named_iface(ifaces[i], name, len, &pub))
      return true;
  }
  return false;
}
static int validate_compact_ref(Resolver *r, const DynSource *s, const ExpSnapshotTree *tree,
                                uint32_t id, const char *directory, char **aliases,
                                char **targets, size_t count, const DynScopeIndex *locals,
                                const CompactRefCache *cache) {
  const ExpNode *nodes = tree->nodes, *node = &nodes[id];
  switch (node->kind) {
  case EXP_NAME:
    if (compact_reserved_vector_name(s->text + node->start, node->end - node->start) &&
        !(node->parent != UINT32_MAX && nodes[node->parent].kind == EXP_STRUCT && nodes[node->parent].first == id)) {
      char message[160];
      snprintf(message, sizeof(message), "'%.*s' is reserved for a vector type; choose another name",
               (int)(node->end - node->start), s->text + node->start);
      dyn_diagnostic_source("error", s, node->start, node->end, message);
      return 1;
    }
    return 0;
  case SRC_USE: {
    uint32_t first = node->first;
    if (first == UINT32_MAX || nodes[first].next == UINT32_MAX) return 0;
    /* One import per `use`: the fix gives each its own line. */
    char replacement[256];
    size_t used = 0;
    bool fits = true;
    for (uint32_t item = first; item != UINT32_MAX && fits; item = nodes[item].next) {
      int wrote = snprintf(replacement + used, sizeof(replacement) - used, "%suse %.*s", used ? "\n" : "",
                           (int)(nodes[item].end - nodes[item].start), s->text + nodes[item].start);
      fits = wrote > 0 && (size_t)wrote < sizeof(replacement) - used;
      if (fits) used += (size_t)wrote;
    }
    if (fits) dyn_diagnostic_fix(s, node->start, node->start, node->end, replacement, true);
    dyn_diagnostic_source("error", s, node->start, node->end, "one module per use: write each import on its own line");
    return 1;
  }
  case EXP_FIELD: {
    uint32_t first = node->first;
    if (!count || first == UINT32_MAX || nodes[first].kind == EXP_FIELD) return 0;
    uint32_t base = compact_ref_unwrap(tree, first);
    if (base == UINT32_MAX || nodes[base].kind != EXP_NAME) return 0;
    const ExpNode *bn = &nodes[base];
    size_t ai = compact_find_alias(aliases, cache->alias_lens, count, s->text + bn->start, bn->end - bn->start);
    if (ai >= count) return 0;
    uint32_t member_id = nodes[first].next;
    if (member_id != UINT32_MAX && cache->target_ifaces[ai] && !cache->target_reshaped[ai]) {
      const ExpNode *mn = &nodes[member_id];
      bool pub = false;
      if (decl_named_iface(cache->target_ifaces[ai], s->text + mn->start, mn->end - mn->start, &pub) && pub)
        return 0;
    }
    DynNameText qualifier_text, member_text;
    char *qualifier = compact_ref_text(&qualifier_text, s, tree, base),
         *member = compact_ref_text(&member_text, s, tree, member_id);
    if (!qualifier || !member) { dyn_name_text_free(&qualifier_text); dyn_name_text_free(&member_text); return 1; }
    int errors = 0;
    if (!dyn_scope_local_at(locals, bn->start, qualifier)) {
      pattern_tree = tree;
      pattern_field = id;
      errors = validate_member_at(r, node->start, node->end, s, directory, aliases, targets, count, locals, qualifier, member);
      pattern_tree = NULL;
      pattern_field = UINT32_MAX;
    }
    dyn_name_text_free(&qualifier_text);
    dyn_name_text_free(&member_text);
    return errors;
  }
  case EXP_FIELD_TYPE:
  case EXP_STRUCT: {
    uint32_t first = node->first;
    if (!count || first == UINT32_MAX || nodes[first].kind != EXP_NAME) return 0;
    uint32_t second = nodes[first].next;
    bool has_second = second != UINT32_MAX && nodes[second].kind == EXP_NAME;
    bool value = node->kind == EXP_FIELD_TYPE && compact_ref_value_type(tree, id);
    if (has_second) {
      const ExpNode *qn = &nodes[first], *mn = &nodes[second];
      size_t ai = compact_find_alias(aliases, cache->alias_lens, count, s->text + qn->start, qn->end - qn->start);
      if (ai < count && cache->target_ifaces[ai] && !cache->target_reshaped[ai]) {
        bool pub = false;
        if (decl_named_iface(cache->target_ifaces[ai], s->text + mn->start, mn->end - mn->start, &pub) && pub)
          return 0;
      } else if (ai >= count && !compact_imported_decl_len(cache->target_ifaces, count,
                                                           s->text + mn->start, mn->end - mn->start)) {
        return 0;
      }
      DynNameText qualifier_text, member_text;
      char *qualifier = compact_ref_text(&qualifier_text, s, tree, first),
           *member = compact_ref_text(&member_text, s, tree, second);
      if (!qualifier || !member) { dyn_name_text_free(&qualifier_text); dyn_name_text_free(&member_text); return 1; }
      int errors = 0;
      if (!(value && dyn_scope_local_at(locals, node->start, qualifier)))
        errors = validate_member_at(r, node->start, node->end, s, directory, aliases, targets, count, locals, qualifier, member);
      dyn_name_text_free(&qualifier_text);
      dyn_name_text_free(&member_text);
      return errors;
    }
    const ExpNode *fn = &nodes[first];
    const char *nt = s->text + fn->start;
    size_t nl = fn->end - fn->start;
    bool pub = false;
    if (decl_named_iface(cache->self_iface, nt, nl, &pub) ||
        !compact_imported_decl_len(cache->target_ifaces, count, nt, nl))
      return 0;
    DynNameText name_text;
    char *name = compact_ref_text(&name_text, s, tree, first);
    if (!name) return 1;
    int errors = 0;
    if (!(value && dyn_scope_local_at(locals, node->start, name))) {
      char message[512];
      snprintf(message, sizeof(message), "imported type '%s' must be module-qualified", name);
      if (!source_gap_report(s, node->start, node->end))
        dyn_diagnostic_source("error", s, node->start, node->end, message);
      ++errors;
    }
    dyn_name_text_free(&name_text);
    return errors;
  }
  case EXP_CALL:
  case EXP_GENERIC_TYPE: {
    uint32_t first = node->first;
    if (!count || first == UINT32_MAX) return 0;
    if (node->kind == EXP_GENERIC_TYPE && nodes[first].kind == EXP_FIELD_TYPE) return 0;
    uint32_t callee = compact_ref_unwrap(tree, first);
    if (callee == UINT32_MAX || nodes[callee].kind != EXP_NAME) return 0;
    const ExpNode *cn = &nodes[callee];
    const char *nt = s->text + cn->start;
    size_t nl = cn->end - cn->start;
    bool pub = false;
    if (decl_named_iface(cache->self_iface, nt, nl, &pub) ||
        !compact_imported_decl_len(cache->target_ifaces, count, nt, nl))
      return 0;
    DynNameText name_text;
    char *name = compact_ref_text(&name_text, s, tree, callee);
    if (!name) return 1;
    int errors = 0;
    if (!dyn_scope_local_at(locals, cn->start, name)) {
      char message[512];
      snprintf(message, sizeof(message), "imported %s '%s' must be module-qualified",
               node->kind == EXP_GENERIC_TYPE ? "symbol" : "function", name);
      if (!source_gap_report(s, cn->start, cn->end))
        dyn_diagnostic_source("error", s, cn->start, cn->end, message);
      ++errors;
    }
    dyn_name_text_free(&name_text);
    return errors;
  }
  default:
    return 0;
  }
}
static int validate_compact_refs(Resolver *r, const DynSource *s, const ExpSnapshotTree *tree,
                                 const char *directory, char **aliases, char **targets,
                                 size_t count, const DynScopeIndex *locals) {
  const ModuleInterface *stack_ifaces[64];
  bool stack_reshaped[64];
  size_t stack_lens[64];
  const ModuleInterface **target_ifaces = stack_ifaces;
  bool *target_reshaped = stack_reshaped;
  size_t *alias_lens = stack_lens;
  if (count > 64) {
    target_ifaces = malloc(count * sizeof(*target_ifaces));
    target_reshaped = malloc(count * sizeof(*target_reshaped));
    alias_lens = malloc(count * sizeof(*alias_lens));
    if (!target_ifaces || !target_reshaped || !alias_lens) {
      free(target_ifaces); free(target_reshaped); free(alias_lens);
      return 1;
    }
  }
  for (size_t i = 0; i < count; ++i) {
    target_ifaces[i] = mod_find_interface(r, targets[i]);
    target_reshaped[i] = target_has_reshaped(targets[i]);
    alias_lens[i] = strlen(aliases[i]);
  }
  CompactRefCache cache = {mod_find_interface(r, directory), target_ifaces, target_reshaped, alias_lens};
  int errors = 0;
  uint32_t node = tree->root;
  while (node != UINT32_MAX) {
    if (!dyn_work_step(&s->context, 1)) { errors += 1; break; }
    errors += validate_compact_ref(r, s, tree, node, directory, aliases, targets, count, locals, &cache);
    if (tree->nodes[node].first != UINT32_MAX) { node = tree->nodes[node].first; continue; }
    while (node != UINT32_MAX && tree->nodes[node].next == UINT32_MAX) node = tree->nodes[node].parent;
    if (node != UINT32_MAX) node = tree->nodes[node].next;
  }
  if (count > 64) {
    free(target_ifaces);
    free(target_reshaped);
    free(alias_lens);
  }
  return errors;
}
#endif
