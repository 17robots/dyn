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
  if (length < 4 || length > 5 || (text[0] != 'u' && text[0] != 'i' && text[0] != 'f'))
    return false;
  static const char *const names[] = {"u8x16", "i8x16", "u16x8", "i16x8", "u32x4",
                                      "i32x4", "u64x2", "i64x2", "f32x4", "f64x2",
                                      "u32x8", "i32x8", "f32x8", "f64x4",
                                      "u8x4", "i32x2", "i32x3", "u32x2", "u32x3",
                                      "f32x2", "f32x3", "f64x3"};
  for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i)
    if (length == strlen(names[i]) && !memcmp(text, names[i], length)) return true;
  return false;
}
static int validate_compact_ref(Resolver *r, const DynSource *s, const ExpSnapshotTree *tree,
                                uint32_t id, const char *directory, char **aliases,
                                char **targets, size_t count, const DynScopeIndex *locals) {
  const ExpNode *nodes = tree->nodes, *node = &nodes[id];
  if (node->kind == EXP_NAME && compact_reserved_vector_name(s->text + node->start, node->end - node->start) &&
      !(node->parent != UINT32_MAX && nodes[node->parent].kind == EXP_STRUCT && nodes[node->parent].first == id)) {
    char message[160];
    snprintf(message, sizeof(message), "'%.*s' is reserved for a vector type; choose another name",
             (int)(node->end - node->start), s->text + node->start);
    dyn_diagnostic_source("error", s, node->start, node->end, message);
    return 1;
  }
  uint32_t first = node->first;
  if (first == UINT32_MAX) return 0;
  if (node->kind == SRC_USE && nodes[first].next != UINT32_MAX) {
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
  int errors = 0;
  if (node->kind == EXP_FIELD) {
    if (nodes[first].kind == EXP_FIELD) return 0;
    uint32_t base = compact_ref_unwrap(tree, first);
    if (base == UINT32_MAX || nodes[base].kind != EXP_NAME) return 0;
    DynNameText qualifier_text, member_text;
    char *qualifier = compact_ref_text(&qualifier_text, s, tree, base),
         *member = compact_ref_text(&member_text, s, tree, nodes[first].next);
    if (!qualifier || !member) { dyn_name_text_free(&qualifier_text); dyn_name_text_free(&member_text); return 1; }
    if (alias_index(aliases, count, qualifier) < count &&
        !dyn_scope_local_at(locals, nodes[base].start, qualifier))
    {
      pattern_tree = tree;
      pattern_field = id;
      errors = validate_member_at(r,node->start,node->end,s,directory,aliases,targets,count,locals,qualifier,member);
      pattern_tree = NULL;
      pattern_field = UINT32_MAX;
    }
    dyn_name_text_free(&qualifier_text); dyn_name_text_free(&member_text);
  } else if (node->kind == EXP_FIELD_TYPE || node->kind == EXP_STRUCT) {
    uint32_t names = nodes[first].kind == EXP_NAME ? 1 : 0;
    if (names && nodes[first].next != UINT32_MAX && nodes[nodes[first].next].kind == EXP_NAME) names = 2;
    bool value = node->kind == EXP_FIELD_TYPE && compact_ref_value_type(tree,id);
    if (names > 1) {
      DynNameText qualifier_text, member_text;
      char *qualifier=compact_ref_text(&qualifier_text,s,tree,first), *member=compact_ref_text(&member_text,s,tree,nodes[first].next);
      if (!qualifier || !member) { dyn_name_text_free(&qualifier_text); dyn_name_text_free(&member_text); return 1; }
      if (!(value && dyn_scope_local_at(locals,node->start,qualifier)))
        errors = validate_member_at(r,node->start,node->end,s,directory,aliases,targets,count,locals,qualifier,member);
      dyn_name_text_free(&qualifier_text); dyn_name_text_free(&member_text);
    } else if (names == 1) {
      DynNameText name_text;
      char *name=compact_ref_text(&name_text,s,tree,first);
      if (!name) return 1;
      bool pub=false;
      if (!decl_named(r,directory,name,&pub) &&
          !(value && dyn_scope_local_at(locals,node->start,name)) && imported_decl(r,targets,count,name)) {
        char message[512];
        snprintf(message,sizeof(message),"imported type '%s' must be module-qualified",name);
        if (!source_gap_report(s,node->start,node->end))
          dyn_diagnostic_source("error",s,node->start,node->end,message);
        ++errors;
      }
      dyn_name_text_free(&name_text);
    }
  } else if (node->kind == EXP_CALL || (node->kind == EXP_GENERIC_TYPE && nodes[first].kind != EXP_FIELD_TYPE)) {
    uint32_t callee=compact_ref_unwrap(tree,first);
    if (callee==UINT32_MAX || nodes[callee].kind!=EXP_NAME) return 0;
    DynNameText name_text;
    char *name=compact_ref_text(&name_text,s,tree,callee);
    if (!name) return 1;
    bool pub=false;
    if (!decl_named(r,directory,name,&pub) &&
        !dyn_scope_local_at(locals,nodes[callee].start,name) && imported_decl(r,targets,count,name)) {
      char message[512];
      snprintf(message,sizeof(message),"imported %s '%s' must be module-qualified",
               node->kind == EXP_GENERIC_TYPE ? "symbol" : "function", name);
      if (!source_gap_report(s,nodes[callee].start,nodes[callee].end))
        dyn_diagnostic_source("error",s,nodes[callee].start,nodes[callee].end,message);
      ++errors;
    }
    dyn_name_text_free(&name_text);
  }
  return errors;
}
static int validate_compact_refs(Resolver *r, const DynSource *s, const ExpSnapshotTree *tree,
                                 const char *directory, char **aliases, char **targets,
                                 size_t count, const DynScopeIndex *locals) {
  int errors=0;
  uint32_t node=tree->root;
  while (node!=UINT32_MAX) {
    if (!dyn_work_step(&s->context,1)) return errors+1;
    errors += validate_compact_ref(r,s,tree,node,directory,aliases,targets,count,locals);
    if (tree->nodes[node].first!=UINT32_MAX) { node=tree->nodes[node].first; continue; }
    while (node!=UINT32_MAX && tree->nodes[node].next==UINT32_MAX) node=tree->nodes[node].parent;
    if (node!=UINT32_MAX) node=tree->nodes[node].next;
  }
  return errors;
}
#endif
