#ifndef DYN_SCOPE_H
#define DYN_SCOPE_H
#include "dyn_compact.h"
#include <stdlib.h>
#include <string.h>

/* An immutable index for one tree/text revision. Names borrow source bytes;
   entries describe visibility intervals, not semantic declarations or types. */
typedef struct {
  const char *name;
  size_t length;
  uint32_t start, end, prefix_end;
} DynScopeBinding;
typedef struct DynScopeIndex {
  DynScopeBinding *items;
  size_t count, capacity;
} DynScopeIndex;
static inline int dyn_scope_name_compare(const DynScopeBinding *a, const DynScopeBinding *b) {
  size_t length = a->length < b->length ? a->length : b->length;
  int order = memcmp(a->name, b->name, length);
  return order ? order : (a->length > b->length) - (a->length < b->length);
}
static inline int dyn_scope_compare(const void *left, const void *right) {
  const DynScopeBinding *a = (DynScopeBinding*)left, *b = (DynScopeBinding*)right;
  int order = dyn_scope_name_compare(a, b);
  return order ? order : (a->start > b->start) - (a->start < b->start);
}
static inline bool dyn_scope_add_text(DynScopeIndex *index, const char *text,
                                      size_t length, uint32_t start, uint32_t end) {
  if (start >= end || !text) return true;
  if (index->count == index->capacity) {
    size_t capacity = index->capacity ? index->capacity * 2 : 32;
    if (capacity < index->capacity || capacity > SIZE_MAX / sizeof(*index->items))
      return false;
    DynScopeBinding *items = realloc(index->items, capacity * sizeof(*items));
    if (!items) return false;
    index->items = items; index->capacity = capacity;
  }
  index->items[index->count++] = (DynScopeBinding){text, length, start, end, end};
  return true;
}
static inline bool dyn_scope_compact_add(DynScopeIndex *index, const DynSource *source, const ExpSnapshotTree *tree, uint32_t name, uint32_t start, uint32_t end) {
  if (name == UINT32_MAX || tree->nodes[name].kind != EXP_NAME) return true;
  const ExpNode *node = &tree->nodes[name];
  return dyn_scope_add_text(index, source->text + node->start, node->end - node->start, start, end);
}
static inline bool dyn_scope_compact_collect(DynScopeIndex *index, const DynSource *source, const ExpSnapshotTree *tree, uint32_t id) {
  const ExpNode *nodes = tree->nodes, *scope = &nodes[id];
  bool block = scope->kind == SRC_BLOCK, function = scope->kind == SRC_FN, loop = scope->kind == SRC_FOR, arm = scope->kind == SRC_CASE_ARM;
  bool container = scope->kind == SRC_STRUCT || scope->kind == SRC_ENUM;
  bool catch_expr = scope->kind == EXP_CATCH;
  if (!block && !function && !loop && !arm && !container && !catch_expr) return true;
  if (catch_expr) {
    uint32_t err_name = scope->first != UINT32_MAX ? nodes[scope->first].next : UINT32_MAX;
    uint32_t body = err_name != UINT32_MAX ? nodes[err_name].next : UINT32_MAX;
    if (err_name != UINT32_MAX && body != UINT32_MAX &&
        nodes[err_name].kind == EXP_NAME && nodes[body].kind == SRC_BLOCK)
      return dyn_scope_compact_add(index, source, tree, err_name, nodes[body].start, nodes[body].end);
    return true;
  }
  uint32_t start = scope->start, end = scope->end;
  if (loop || arm) {
    uint32_t body = scope->first;
    for (; body != UINT32_MAX; body = nodes[body].next) {
      if (!dyn_work_step(&source->context, 1)) return false;
      if (nodes[body].kind == SRC_BLOCK) break;
    }
    if (body == UINT32_MAX) return true;
    start = nodes[body].start; end = nodes[body].end;
  }
  for (uint32_t child = scope->first; child != UINT32_MAX; child = nodes[child].next) {
    if (!dyn_work_step(&source->context, 1)) return false;
    uint32_t node = child;
    if (container) {
      if (nodes[node].kind == EXP_TYPE_PARAMETER &&
          !dyn_scope_add_text(index, source->text + nodes[node].start,
                              nodes[node].end - nodes[node].start, start, end))
        return false;
    } else if (block) {
      uint32_t visible = nodes[node].end;
      while (node != UINT32_MAX && nodes[node].kind == SRC_CONST)
        node = nodes[node].first;
      if (node != UINT32_MAX && nodes[node].kind == SRC_VARIABLE && !dyn_scope_compact_add(index, source, tree, nodes[node].first, visible, end)) return false;
    } else if (function) {
      if (nodes[node].kind == EXP_TYPE_PARAMETER) {
        if (!dyn_scope_add_text(index, source->text + nodes[node].start,
                                nodes[node].end - nodes[node].start, start, end))
          return false;
        continue;
      }
      if (nodes[node].kind != SRC_FN_PARAM && nodes[node].kind != SRC_VARIADIC_PARAM) continue;
      for (uint32_t name = nodes[node].first; name != UINT32_MAX; name = nodes[name].next) {
        if (!dyn_work_step(&source->context, 1) ||
            !dyn_scope_compact_add(index, source, tree, name, start, end)) return false;
      }
    } else if (loop) {
      if (nodes[node].kind == SRC_FOR_CONDITION && (nodes[node].flags & EXP_ITERATION) && !dyn_scope_compact_add(index, source, tree, nodes[node].first, start, end)) return false;
      if (nodes[node].kind == SRC_FOR_CONDITION && (nodes[node].flags & EXP_INDEXED) && nodes[nodes[node].first].next != UINT32_MAX &&
          !dyn_scope_compact_add(index, source, tree, nodes[nodes[node].first].next, start, end)) return false;
    } else {
      if (nodes[node].kind == SRC_TYPE_PATTERN) {
        node = nodes[node].first;
        while (node != UINT32_MAX && nodes[node].next != UINT32_MAX) {
          if (!dyn_work_step(&source->context, 1)) return false;
          node = nodes[node].next;
        }
      }
      if (!dyn_scope_compact_add(index, source, tree, node, start, end)) return false;
    }
  }
  return true;
}
static inline bool dyn_scope_compact_build(DynScopeIndex *index, const DynSource *source, const ExpSnapshotTree *tree) {
  if (!index->capacity && tree->count >= 256) {
    size_t est = tree->count / 24;
    if (est < 32) est = 32;
    if (est <= SIZE_MAX / sizeof(*index->items)) {
      DynScopeBinding *items = malloc(est * sizeof(*items));
      if (!items) return false;
      index->items = items;
      index->capacity = est;
    }
  }
  const ExpNode *nodes = tree->nodes;
  uint32_t node = tree->root;
  while (node != UINT32_MAX) {
    if (!dyn_work_step(&source->context, 1)) return false;
    switch (nodes[node].kind) {
    case SRC_BLOCK:
    case SRC_FN:
    case SRC_FOR:
    case SRC_CASE_ARM:
    case SRC_STRUCT:
    case SRC_ENUM:
    case EXP_CATCH:
      if (!dyn_scope_compact_collect(index, source, tree, node)) return false;
      break;
    default:
      break;
    }
    if (nodes[node].first != UINT32_MAX) {
      node = nodes[node].first; continue;
    }
    while (node != UINT32_MAX && nodes[node].next == UINT32_MAX) node = nodes[node].parent;
    if (node != UINT32_MAX) node = nodes[node].next;
  }
  return true;
}
static inline void dyn_scope_free(DynScopeIndex *index) {
  free(index->items); memset(index, 0, sizeof(*index));
}
static inline bool dyn_scope_finish(DynScopeIndex *index) {
  if (index->count) qsort(index->items, index->count, sizeof(*index->items), dyn_scope_compare);
  for (size_t i = 1; i < index->count; ++i)
    if (!dyn_scope_name_compare(&index->items[i - 1], &index->items[i]) && index->items[i - 1].prefix_end > index->items[i].prefix_end)
      index->items[i].prefix_end = index->items[i - 1].prefix_end;
  return true;
}
static inline bool dyn_scope_build(DynScopeIndex *index, const DynSource *source) {
  memset(index, 0, sizeof(*index));
  const ExpSnapshotTree *compact = dyn_compact_tree(source);
  if (!compact || !dyn_scope_compact_build(index, source, compact)) {
    dyn_scope_free(index); return false;
  }
  return dyn_scope_finish(index);
}
static inline bool dyn_scope_local_at(const DynScopeIndex *index, uint32_t byte, const char *name) {
  DynScopeBinding key = {.name = name, .length = strlen(name)};
  size_t first = 0, end = index->count;
  while (first < end) {
    size_t middle = first + (end - first) / 2;
    int order = dyn_scope_name_compare(&index->items[middle], &key);
    if (order < 0 || (!order && index->items[middle].start <= byte)) first = middle + 1;
    else end = middle;
  }
  /* Within one name, prefix_end answers whether any earlier-starting interval still contains this use. No scan through same-name sibling scopes. */
  return first && !dyn_scope_name_compare(&index->items[first - 1], &key) && byte < index->items[first - 1].prefix_end;
}
#endif
