#include "checker_host.h"
#include "ast_internal.h"
#include "sema_internal.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if !defined(_WIN32)
#include <dlfcn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

typedef uint32_t (*DynCheckerTriggersFn)(void);

typedef struct {
  const char *sym_path;
  const char *rel_dir;
  const char *rel_file;
  bool has_triggers;
  DynCheckerSafeEntryFn check_fn;
  DynCheckerSafeEntryFn vet_fn;
  DynCheckerTriggersFn triggers_fn;
} SdkCheckerDesc;

#ifdef DYN_HAS_SDK_CHECKERS_INC
#include "sdk_checkers.inc"
#else
static const SdkCheckerDesc SDK_CHECKERS[] = {
  { NULL, NULL, NULL, false, NULL, NULL, NULL },
};
static const size_t SDK_CHECKER_COUNT = 0u;
#endif

/* ============================================================================
 * Helpers: type/expr/stmt mapping from DynAstProgram -> stable ABI enums
 * ========================================================================== */

static uint32_t map_type_kind(DynType t) {
  if (t == DYN_TYPE_ERROR || t == DYN_TYPE_INFER) return DYN_CHK_TYPE_ERROR;
  if (t == DYN_TYPE_VOID) return DYN_CHK_TYPE_VOID;
  if (t == DYN_TYPE_BOOL) return DYN_CHK_TYPE_BOOL;
  if ((t >= DYN_TYPE_I8 && t <= DYN_TYPE_U64) || t == DYN_TYPE_ISIZE || t == DYN_TYPE_USIZE ||
      t == DYN_TYPE_I128 || t == DYN_TYPE_U128)
    return DYN_CHK_TYPE_INT;
  if (t == DYN_TYPE_F32 || t == DYN_TYPE_F64) return DYN_CHK_TYPE_FLOAT;
  if (t == DYN_TYPE_STRING) return DYN_CHK_TYPE_STR;
  if (t == DYN_TYPE_CSTR) return DYN_CHK_TYPE_CSTR;
  if (t == DYN_TYPE_RAWPTR) return DYN_CHK_TYPE_RAWPTR;
  if (t == DYN_TYPE_ANY) return DYN_CHK_TYPE_ANY;
  if (dyn_type_is_simd(t)) return DYN_CHK_TYPE_SIMD;
  if (t == DYN_TYPE_REGION) return DYN_CHK_TYPE_REGION;
  if (dyn_type_is_struct(t)) return DYN_CHK_TYPE_STRUCT;
  if (dyn_type_is_enum(t)) return DYN_CHK_TYPE_ENUM;
  if (dyn_type_is_pointer(t)) return DYN_CHK_TYPE_PTR;
  if (dyn_type_is_array(t)) return DYN_CHK_TYPE_ARRAY;
  if (dyn_type_is_slice(t)) return DYN_CHK_TYPE_SLICE;
  if (dyn_type_is_function(t)) return DYN_CHK_TYPE_FN;
  if (dyn_type_is_param(t)) return DYN_CHK_TYPE_PARAM;
  return DYN_CHK_TYPE_ERROR;
}

static const uint8_t STMT_KIND_LUT[32] = {
  [DYN_STMT_LOCAL]    = DYN_CHK_STMT_LOCAL,
  [DYN_STMT_ASSIGN]   = DYN_CHK_STMT_ASSIGN,
  [DYN_STMT_RETURN]   = DYN_CHK_STMT_RETURN,
  [DYN_STMT_EXPR]     = DYN_CHK_STMT_EXPR,
  [DYN_STMT_IF]       = DYN_CHK_STMT_IF,
  [DYN_STMT_FOR]      = DYN_CHK_STMT_FOR,
  [DYN_STMT_BREAK]    = DYN_CHK_STMT_BREAK,
  [DYN_STMT_CONTINUE] = DYN_CHK_STMT_CONTINUE,
  [DYN_STMT_CASE]     = DYN_CHK_STMT_CASE,
  [DYN_STMT_DEFER]    = DYN_CHK_STMT_DEFER,
  [DYN_STMT_PANIC]    = DYN_CHK_STMT_PANIC,
  [DYN_STMT_ASSERT]   = DYN_CHK_STMT_ASSERT,
  [DYN_STMT_FAIL]     = DYN_CHK_STMT_FAIL,
  [DYN_STMT_ERRDEFER] = DYN_CHK_STMT_ERRDEFER,
  [DYN_STMT_REGION]   = DYN_CHK_STMT_REGION,
  [DYN_STMT_IN]       = DYN_CHK_STMT_IN,
  [DYN_STMT_YIELD]    = DYN_CHK_STMT_YIELD,
};

static inline uint32_t map_stmt_kind(uint8_t k) {
  return k < 32 ? STMT_KIND_LUT[k] : DYN_CHK_STMT_INVALID;
}

static const uint8_t EXPR_KIND_LUT[64] = {
  [DYN_EXPR_INT]           = DYN_CHK_EXPR_INT,
  [DYN_EXPR_INT128]        = DYN_CHK_EXPR_INT,
  [DYN_EXPR_CHAR]          = DYN_CHK_EXPR_INT,
  [DYN_EXPR_FLOAT]         = DYN_CHK_EXPR_FLOAT,
  [DYN_EXPR_BOOL]          = DYN_CHK_EXPR_BOOL,
  [DYN_EXPR_STRING]        = DYN_CHK_EXPR_STRING,
  [DYN_EXPR_NAME]          = DYN_CHK_EXPR_LOCAL,
  [DYN_EXPR_GLOBAL]        = DYN_CHK_EXPR_GLOBAL,
  [DYN_EXPR_UNARY]         = DYN_CHK_EXPR_UNARY,
  [DYN_EXPR_BINARY]        = DYN_CHK_EXPR_BINARY,
  [DYN_EXPR_CONVERT]       = DYN_CHK_EXPR_CONVERT,
  [DYN_EXPR_CAST]          = DYN_CHK_EXPR_CAST,
  [DYN_EXPR_BITCAST]       = DYN_CHK_EXPR_CAST,
  [DYN_EXPR_STRUCT]        = DYN_CHK_EXPR_STRUCT,
  [DYN_EXPR_ARRAY]         = DYN_CHK_EXPR_ARRAY,
  [DYN_EXPR_FIELD]         = DYN_CHK_EXPR_FIELD,
  [DYN_EXPR_INDEX]         = DYN_CHK_EXPR_INDEX,
  [DYN_EXPR_SLICE]         = DYN_CHK_EXPR_SLICE,
  [DYN_EXPR_CALL]          = DYN_CHK_EXPR_CALL,
  [DYN_EXPR_INDIRECT_CALL] = DYN_CHK_EXPR_CALL_PTR,
  [DYN_EXPR_ALLOC]         = DYN_CHK_EXPR_ALLOC,
  [DYN_EXPR_ALLOC_MANY]    = DYN_CHK_EXPR_ALLOC,
  [DYN_EXPR_TRY]           = DYN_CHK_EXPR_TRY,
  [DYN_EXPR_CATCH]         = DYN_CHK_EXPR_CATCH,
  [DYN_EXPR_FUNCTION]      = DYN_CHK_EXPR_FN_REF,
  [DYN_EXPR_ENUM]          = DYN_CHK_EXPR_ENUM,
  [DYN_EXPR_TAKE]          = DYN_CHK_EXPR_TAKE,
  [DYN_EXPR_PUSH]          = DYN_CHK_EXPR_PUSH,
  [DYN_EXPR_SET]           = DYN_CHK_EXPR_SET,
  [DYN_EXPR_GET]           = DYN_CHK_EXPR_GET,
  [DYN_EXPR_RESERVE]       = DYN_CHK_EXPR_RESERVE,
  [DYN_EXPR_LEN]           = DYN_CHK_EXPR_LEN,
  [DYN_EXPR_REGION_CONFIG] = DYN_CHK_EXPR_REGION_CONFIG,
  [DYN_EXPR_CLEAR]         = DYN_CHK_EXPR_CLEAR,
  [DYN_EXPR_IF]            = DYN_CHK_EXPR_IF,
  [DYN_EXPR_CASE]          = DYN_CHK_EXPR_CASE,
};

static inline uint32_t map_expr_kind(uint8_t k) {
  return k < 64 ? EXPR_KIND_LUT[k] : DYN_CHK_EXPR_OTHER;
}

static const uint8_t OP_KIND_LUT[32] = {
  [DYN_OP_NONE]        = DYN_CHK_OP_NONE,
  [DYN_OP_NEG]         = DYN_CHK_OP_OTHER,
  [DYN_OP_NOT]         = DYN_CHK_OP_OTHER,
  [DYN_OP_BIT_NOT]     = DYN_CHK_OP_OTHER,
  [DYN_OP_ADDRESS]     = DYN_CHK_OP_ADDR,
  [DYN_OP_DEREF]       = DYN_CHK_OP_DEREF,
  [DYN_OP_ADD]         = DYN_CHK_OP_ADD,
  [DYN_OP_SUB]         = DYN_CHK_OP_SUB,
  [DYN_OP_MUL]         = DYN_CHK_OP_MUL,
  [DYN_OP_DIV]         = DYN_CHK_OP_DIV,
  [DYN_OP_REM]         = DYN_CHK_OP_MOD,
  [DYN_OP_EQ]          = DYN_CHK_OP_EQ,
  [DYN_OP_NE]          = DYN_CHK_OP_NE,
  [DYN_OP_LT]          = DYN_CHK_OP_LT,
  [DYN_OP_LE]          = DYN_CHK_OP_LE,
  [DYN_OP_GT]          = DYN_CHK_OP_GT,
  [DYN_OP_GE]          = DYN_CHK_OP_GE,
  [DYN_OP_LOGICAL_AND] = DYN_CHK_OP_OTHER,
  [DYN_OP_LOGICAL_OR]  = DYN_CHK_OP_OTHER,
  [DYN_OP_BIT_AND]     = DYN_CHK_OP_BIT_AND,
  [DYN_OP_BIT_OR]      = DYN_CHK_OP_BIT_OR,
  [DYN_OP_BIT_XOR]     = DYN_CHK_OP_BIT_XOR,
  [DYN_OP_SHL]         = DYN_CHK_OP_SHL,
  [DYN_OP_SHR]         = DYN_CHK_OP_SHR,
  [DYN_OP_IN]          = DYN_CHK_OP_IN,
};

static inline uint32_t map_op(uint8_t op) {
  return op <= DYN_OP_IN ? OP_KIND_LUT[op] : DYN_CHK_OP_OTHER;
}

/* ============================================================================
 * Shared read-only tag & generic instance index (built once per compile)
 * ========================================================================== */

typedef struct {
  uint32_t *ids;
  uint32_t count;
  uint32_t cap;
} IdVec;

static void idvec_push_unique(IdVec *v, uint32_t id) {
  if (v->count > 0 && v->ids[v->count - 1] == id) return;
  for (uint32_t i = 0; i < v->count; ++i)
    if (v->ids[i] == id) return;
  if (v->count == v->cap) {
    uint32_t ncap = v->cap ? v->cap * 2 : 8;
    uint32_t *grown = realloc(v->ids, ncap * sizeof(*grown));
    if (!grown) return;
    v->ids = grown;
    v->cap = ncap;
  }
  v->ids[v->count++] = id;
}

typedef struct {
  uint32_t tag_type;
  bool seen_in_meta;
  IdVec fns;
  IdVec types;
  IdVec fn_instances;
  IdVec touching_fns;
} TagBucket;

typedef struct {
  const DynAstProgram *ast;
  const DynSource *src;
  pthread_mutex_t mu;
  int tags_built;
  int touching_built;
  int cg_built;
  int map_in_lib_built;
  int fn_view_built;
  int local_view_built;
  int stmt_view_built;
  int expr_view_built;
  int item_exprs_built;
  TagBucket *buckets;
  size_t bucket_count;
  size_t bucket_cap;
  IdVec struct_instances;
  IdVec enum_instances;
  IdVec fn_instances;
  struct DynAstTypeArgAlias *sorted_aliases;
  size_t sorted_alias_count;
  size_t total_touching;
  /* Lazy CSR reverse call graph & per-fn global usage flags (built on first query by any checker). */
  uint32_t *caller_off;
  uint32_t *caller_ids;
  uint32_t caller_fn_count;
  uint8_t *fn_uses_global;
  /* Precomputed per-source-map library flags & lazy flat read-only node views (ABI v12). */
  uint8_t *map_in_lib;
  size_t map_in_lib_count;
  DynChkFnInfo *fn_view;
  DynChkLocalInfo *local_view;
  DynChkStmtInfo *stmt_view;
  DynChkExprInfo *expr_view;
  uint32_t *item_exprs;
} CheckerTagIndex;

static int cmp_type_arg_alias(const void *pa, const void *pb) {
  const struct DynAstTypeArgAlias *a = (const struct DynAstTypeArgAlias *)pa;
  const struct DynAstTypeArgAlias *b = (const struct DynAstTypeArgAlias *)pb;
  if (a->target_kind != b->target_kind) return a->target_kind < b->target_kind ? -1 : 1;
  if (a->target_id != b->target_id) return a->target_id < b->target_id ? -1 : 1;
  if (a->arg_idx != b->arg_idx) return a->arg_idx < b->arg_idx ? -1 : 1;
  if (a->alias_id != b->alias_id) return a->alias_id < b->alias_id ? -1 : 1;
  return 0;
}

static size_t tag_index_alias_lower_bound(const CheckerTagIndex *idx, uint8_t target_kind,
                                          uint32_t target_id) {
  size_t lo = 0, hi = idx->sorted_alias_count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2;
    const struct DynAstTypeArgAlias *e = &idx->sorted_aliases[mid];
    if (e->target_kind < target_kind ||
        (e->target_kind == target_kind && e->target_id < target_id)) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return lo;
}

static TagBucket *tag_index_get_or_add(CheckerTagIndex *idx, uint32_t tag_type) {
  if (tag_type == DYN_TYPE_ERROR) return NULL;
  for (size_t i = 0; i < idx->bucket_count; ++i)
    if (idx->buckets[i].tag_type == tag_type) return &idx->buckets[i];
  if (idx->bucket_count == idx->bucket_cap) {
    size_t ncap = idx->bucket_cap ? idx->bucket_cap * 2 : 16;
    TagBucket *grown = realloc(idx->buckets, ncap * sizeof(*grown));
    if (!grown) return NULL;
    idx->buckets = grown;
    idx->bucket_cap = ncap;
  }
  TagBucket *b = &idx->buckets[idx->bucket_count++];
  memset(b, 0, sizeof(*b));
  b->tag_type = tag_type;
  return b;
}

static const TagBucket *tag_index_find(const CheckerTagIndex *idx, uint32_t tag_type) {
  if (!idx || tag_type == DYN_TYPE_ERROR) return NULL;
  for (size_t i = 0; i < idx->bucket_count; ++i)
    if (idx->buckets[i].tag_type == tag_type) return &idx->buckets[i];
  return NULL;
}

static void tag_index_add_fn_metas(CheckerTagIndex *idx, const DynAstProgram *a,
                                   uint32_t start, uint32_t count, uint32_t fn_id) {
  for (uint32_t k = 0; k < count; ++k) {
    TagBucket *b = tag_index_get_or_add(idx, a->metas[start + k].type);
    if (b) idvec_push_unique(&b->fns, fn_id);
  }
}

static void tag_index_add_fn_alias(CheckerTagIndex *idx, const DynAstProgram *a,
                                   uint32_t source_alias, uint32_t fn_id) {
  if (!source_alias || source_alias - 1 >= a->alias_count) return;
  const DynAstAlias *al = &a->aliases[source_alias - 1];
  tag_index_add_fn_metas(idx, a, al->meta_start, al->meta_count, fn_id);
}

static size_t tag_index_bucket_idx(CheckerTagIndex *idx, uint32_t tag_type) {
  if (tag_type == DYN_TYPE_ERROR) return SIZE_MAX;
  for (size_t i = 0; i < idx->bucket_count; ++i)
    if (idx->buckets[i].tag_type == tag_type) return i;
  if (!tag_index_get_or_add(idx, tag_type)) return SIZE_MAX;
  return idx->bucket_count - 1;
}

static uint64_t tag_index_metas_mask(CheckerTagIndex *idx, const DynAstProgram *a,
                                     uint32_t start, uint32_t count) {
  uint64_t mask = 0;
  for (uint32_t k = 0; k < count; ++k) {
    size_t bi = tag_index_bucket_idx(idx, a->metas[start + k].type);
    if (bi < 64) mask |= (UINT64_C(1) << bi);
  }
  return mask;
}

static uint64_t tag_index_alias_mask(CheckerTagIndex *idx, const DynAstProgram *a,
                                     uint32_t source_alias) {
  if (!source_alias || source_alias - 1 >= a->alias_count) return 0;
  const DynAstAlias *al = &a->aliases[source_alias - 1];
  return tag_index_metas_mask(idx, a, al->meta_start, al->meta_count);
}

typedef struct {
  uint32_t *caller;
  uint32_t *callee;
  uint32_t count;
  uint32_t cap;
} ChkEdgeBuf;

static void chk_edge_push(ChkEdgeBuf *eb, uint32_t caller_fn, uint32_t callee_fn) {
  if (!eb) return;
  if (eb->count > 0 && eb->caller[eb->count - 1] == caller_fn &&
      eb->callee[eb->count - 1] == callee_fn)
    return;
  if (eb->count >= eb->cap) {
    uint32_t ncap = eb->cap ? eb->cap * 2 : 256;
    uint32_t *nc = realloc(eb->caller, (size_t)ncap * sizeof(*nc));
    if (!nc) return;
    eb->caller = nc;
    uint32_t *ne = realloc(eb->callee, (size_t)ncap * sizeof(*ne));
    if (!ne) return;
    eb->callee = ne;
    eb->cap = ncap;
  }
  eb->caller[eb->count] = caller_fn;
  eb->callee[eb->count] = callee_fn;
  eb->count++;
}

static void scan_stmt_tags(const DynAstProgram *a, uint32_t sid, uint32_t cur_fn,
                           const uint64_t *fn_mask, const uint64_t *struct_mask,
                           uint64_t *out_mask, ChkEdgeBuf *edges, uint8_t *uses_global);

static void scan_expr_tags(const DynAstProgram *a, uint32_t eid, uint32_t cur_fn,
                           const uint64_t *fn_mask, const uint64_t *struct_mask,
                           uint64_t *out_mask, ChkEdgeBuf *edges, uint8_t *uses_global) {
  if (eid == DYN_NO_EXPR || eid >= a->expression_count) return;
  const DynAstExpr *e = &a->expressions[eid];
  if (e->kind == DYN_EXPR_CALL) {
    if (e->integer < a->function_count) {
      if (fn_mask) *out_mask |= fn_mask[e->integer];
      if (edges) chk_edge_push(edges, cur_fn, (uint32_t)e->integer);
    }
  } else if (e->kind == DYN_EXPR_GLOBAL) {
    if (uses_global) *uses_global = 1;
  } else if (e->kind == DYN_EXPR_FIELD && struct_mask) {
    if (e->left != DYN_NO_EXPR && e->left < a->expression_count) {
      DynType bt = a->expressions[e->left].type;
      if (dyn_type_is_pointer(bt)) {
        uint32_t pid = bt - DYN_TYPE_POINTER_BASE;
        if (pid < a->pointer_count) bt = a->pointers[pid].pointee;
      }
      if (dyn_type_is_struct(bt)) {
        uint32_t sid = bt - DYN_TYPE_STRUCT_BASE;
        if (sid < a->struct_count) *out_mask |= struct_mask[sid];
      }
    }
  }
  if (e->left != DYN_NO_EXPR)
    scan_expr_tags(a, e->left, cur_fn, fn_mask, struct_mask, out_mask, edges, uses_global);
  if (e->right != DYN_NO_EXPR)
    scan_expr_tags(a, e->right, cur_fn, fn_mask, struct_mask, out_mask, edges, uses_global);
  if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR)
    scan_expr_tags(a, (DynExprId)e->integer, cur_fn, fn_mask, struct_mask, out_mask, edges, uses_global);
  if (dyn_expr_has_block(e)) {
    for (uint32_t i = 0; i < e->item_count; ++i)
      scan_stmt_tags(a, a->children[e->item_start + i], cur_fn, fn_mask, struct_mask, out_mask, edges, uses_global);
  } else {
    for (uint32_t i = 0; i < e->item_count; ++i)
      scan_expr_tags(a, a->items[e->item_start + i].expression, cur_fn, fn_mask, struct_mask, out_mask, edges, uses_global);
  }
}

static void scan_stmt_tags(const DynAstProgram *a, uint32_t sid, uint32_t cur_fn,
                           const uint64_t *fn_mask, const uint64_t *struct_mask,
                           uint64_t *out_mask, ChkEdgeBuf *edges, uint8_t *uses_global) {
  if (sid >= a->statement_count) return;
  const DynAstStmt *st = &a->statements[sid];
  if (st->expression != DYN_NO_EXPR)
    scan_expr_tags(a, st->expression, cur_fn, fn_mask, struct_mask, out_mask, edges, uses_global);
  if (st->target != DYN_NO_EXPR)
    scan_expr_tags(a, st->target, cur_fn, fn_mask, struct_mask, out_mask, edges, uses_global);
  for (uint32_t i = 0; i < st->body_count; ++i)
    scan_stmt_tags(a, a->children[st->body_start + i], cur_fn, fn_mask, struct_mask, out_mask, edges, uses_global);
  for (uint32_t i = 0; i < st->else_count; ++i)
    scan_stmt_tags(a, a->children[st->else_start + i], cur_fn, fn_mask, struct_mask, out_mask, edges, uses_global);
  for (uint32_t arm = 0; arm < st->case_arm_count; ++arm) {
    const DynAstCaseArm *ca = &a->case_arms[st->case_arm_start + arm];
    for (uint32_t j = 0; j < ca->body_count; ++j)
      scan_stmt_tags(a, a->children[ca->body_start + j], cur_fn, fn_mask, struct_mask, out_mask, edges, uses_global);
  }
}

static void tag_index_init(CheckerTagIndex *idx, const DynAstProgram *a, const DynSource *s) {
  memset(idx, 0, sizeof(*idx));
  idx->ast = a;
  idx->src = s;
  pthread_mutex_init(&idx->mu, NULL);
}

static void tag_index_build_tags_locked(CheckerTagIndex *idx) {
  const DynAstProgram *a = idx->ast;
  if (!a) return;

  /* 0. Record every tag type actually attached via #meta(...) anywhere in the program
        so host_touching_fn_count can return 0 in O(1) for unused tags without scanning the AST. */
  for (size_t k = 0; k < a->meta_count; ++k) {
    TagBucket *b = tag_index_get_or_add(idx, a->metas[k].type);
    if (b) b->seen_in_meta = true;
  }

  /* 1. Concrete generic struct & enum instances + tagged types. */
  for (uint32_t i = 0; i < a->struct_count; ++i) {
    const DynAstStruct *st = &a->structs[i];
    if (st->template_of != 0 && !st->open_instance)
      idvec_push_unique(&idx->struct_instances, DYN_TYPE_STRUCT_BASE + i);
    for (uint32_t k = 0; k < st->meta_count; ++k) {
      TagBucket *b = tag_index_get_or_add(idx, a->metas[st->meta_start + k].type);
      if (b) idvec_push_unique(&b->types, DYN_TYPE_STRUCT_BASE + i);
    }
  }
  for (uint32_t i = 0; i < a->enum_count; ++i) {
    const DynAstEnum *en = &a->enums[i];
    if (en->template_of != 0 && !en->open_instance)
      idvec_push_unique(&idx->enum_instances, DYN_TYPE_ENUM_BASE + i);
    for (uint32_t k = 0; k < en->meta_count; ++k) {
      TagBucket *b = tag_index_get_or_add(idx, a->metas[en->meta_start + k].type);
      if (b) idvec_push_unique(&b->types, DYN_TYPE_ENUM_BASE + i);
    }
  }

  /* 1b. Build sorted index of nested container/generic type-argument aliases for O(log K) queries. */
  if (a->type_arg_alias_count > 0) {
    idx->sorted_aliases = malloc(a->type_arg_alias_count * sizeof(*idx->sorted_aliases));
    if (idx->sorted_aliases) {
      memcpy(idx->sorted_aliases, a->type_arg_aliases,
             a->type_arg_alias_count * sizeof(*idx->sorted_aliases));
      idx->sorted_alias_count = a->type_arg_alias_count;
      qsort(idx->sorted_aliases, idx->sorted_alias_count, sizeof(*idx->sorted_aliases),
            cmp_type_arg_alias);
    }
  }

  /* 2. Functions carrying #meta directly, via return/param alias, nested type-arg alias, or generic instances. */
  for (uint32_t fid = 0; fid < a->function_count; ++fid) {
    const DynAstFn *fn = &a->functions[fid];
    if (fn->is_instance && fn->instance < a->instance_count) {
      idvec_push_unique(&idx->fn_instances, fid);
      if (a->constraint_meta_count > 0 || a->meta_count > 0) {
        uint32_t gid = a->instances[fn->instance].generic;
        if (gid < a->generic_count) {
          const DynAstGeneric *g = &a->generics[gid];
          for (uint32_t tp = 0; tp < g->type_param_count; ++tp) {
            const DynAstTypeConstraint *tc = &g->type_constraints[tp];
            for (uint32_t m = 0; m < tc->meta_count; ++m) {
              TagBucket *b = tag_index_get_or_add(idx, a->constraint_metas[tc->meta_start + m]);
              if (b) idvec_push_unique(&b->fn_instances, fid);
            }
            for (uint32_t m = 0; m < tc->attach_meta_count; ++m) {
              TagBucket *b = tag_index_get_or_add(idx, a->metas[tc->attach_meta_start + m].type);
              if (b) idvec_push_unique(&b->fn_instances, fid);
            }
          }
        }
      }
    }
    if (a->meta_count > 0) {
      if (fn->meta_count)
        tag_index_add_fn_metas(idx, a, fn->meta_start, fn->meta_count, fid);
      if (fn->return_alias)
        tag_index_add_fn_alias(idx, a, fn->return_alias, fid);
      if (idx->sorted_alias_count > 0) {
        for (size_t k = tag_index_alias_lower_bound(idx, 2, fid);
             k < idx->sorted_alias_count && idx->sorted_aliases[k].target_kind == 2 &&
             idx->sorted_aliases[k].target_id == fid;
             ++k) {
          tag_index_add_fn_alias(idx, a, idx->sorted_aliases[k].alias_id, fid);
        }
      }
      for (uint32_t p = 0; p < fn->param_count; ++p) {
        uint32_t pidx = fn->param_start + p;
        const DynAstParam *pr = &a->params[pidx];
        if (pr->meta_count)
          tag_index_add_fn_metas(idx, a, pr->meta_start, pr->meta_count, fid);
        if (pr->source_alias)
          tag_index_add_fn_alias(idx, a, pr->source_alias, fid);
        if (idx->sorted_alias_count > 0) {
          for (size_t k = tag_index_alias_lower_bound(idx, 0, pidx);
               k < idx->sorted_alias_count && idx->sorted_aliases[k].target_kind == 0 &&
               idx->sorted_aliases[k].target_id == pidx;
               ++k) {
            tag_index_add_fn_alias(idx, a, idx->sorted_aliases[k].alias_id, fid);
          }
        }
      }
    }
  }

  /* Step 3 (per-tag touching_fns AST scan) is built lazily in tag_index_build_touching_locked
     only if a checker actually calls touching_fn_count/touching_fn. */
}

static void tag_index_build_touching_locked(CheckerTagIndex *idx) {
  const DynAstProgram *a = idx->ast;
  if (!a) return;
  /* 3. Build per-tag `touching_fns` reverse index in one tight C pass. */
  if (a->meta_count > 0 && a->function_count > 0) {
    uint64_t *fn_mask = calloc(a->function_count, sizeof(*fn_mask));
    uint64_t *local_mask = calloc(a->function_count, sizeof(*local_mask));
    uint64_t *struct_mask = a->struct_count ? calloc(a->struct_count, sizeof(*struct_mask)) : NULL;
    if (fn_mask && local_mask && (!a->struct_count || struct_mask)) {
      bool any_fn_or_field = false;
      for (size_t bi = 0; bi < idx->bucket_count && bi < 64; ++bi) {
        uint64_t bit = UINT64_C(1) << bi;
        const IdVec *fv = &idx->buckets[bi].fns;
        for (uint32_t k = 0; k < fv->count; ++k) {
          if (fv->ids[k] < a->function_count) {
            fn_mask[fv->ids[k]] |= bit;
            any_fn_or_field = true;
          }
        }
      }
      for (uint32_t sid = 0; sid < a->struct_count; ++sid) {
        const DynAstStruct *st = &a->structs[sid];
        uint64_t sm = 0;
        for (uint32_t fi = 0; fi < st->field_count; ++fi) {
          uint32_t fidx = st->field_start + fi;
          const DynAstField *f = &a->fields[fidx];
          if (f->meta_count) sm |= tag_index_metas_mask(idx, a, f->meta_start, f->meta_count);
          if (f->source_alias) sm |= tag_index_alias_mask(idx, a, f->source_alias);
          if (idx->sorted_alias_count > 0) {
            for (size_t k = tag_index_alias_lower_bound(idx, 1, fidx);
                 k < idx->sorted_alias_count && idx->sorted_aliases[k].target_kind == 1 &&
                 idx->sorted_aliases[k].target_id == fidx;
                 ++k) {
              sm |= tag_index_alias_mask(idx, a, idx->sorted_aliases[k].alias_id);
            }
          }
        }
        if (sm) {
          struct_mask[sid] = sm;
          any_fn_or_field = true;
        }
      }
      if (a->has_meta_alias) {
        for (uint32_t lid = 0; lid < a->local_count; ++lid) {
          uint32_t sa = a->locals[lid].source_alias;
          if (sa && a->locals[lid].owner_function < a->function_count)
            local_mask[a->locals[lid].owner_function] |= tag_index_alias_mask(idx, a, sa);
        }
        for (size_t k = tag_index_alias_lower_bound(idx, 3, 0);
             k < idx->sorted_alias_count && idx->sorted_aliases[k].target_kind == 3; ++k) {
          uint32_t lid = idx->sorted_aliases[k].target_id;
          if (lid < a->local_count && a->locals[lid].owner_function < a->function_count)
            local_mask[a->locals[lid].owner_function] |=
                tag_index_alias_mask(idx, a, idx->sorted_aliases[k].alias_id);
        }
      }
      for (uint32_t fid = 0; fid < a->function_count; ++fid) {
        const DynAstFn *fn = &a->functions[fid];
        if (fn->is_generic || fn->foreign || fn->body_count == 0) continue;
        uint64_t m = fn_mask[fid] | local_mask[fid];
        if (any_fn_or_field) {
          for (uint32_t si = 0; si < fn->body_count; ++si)
            scan_stmt_tags(a, a->children[fn->body_start + si], fid, fn_mask, struct_mask, &m, NULL, NULL);
        }
        while (m) {
          unsigned bi = (unsigned)__builtin_ctzll(m);
          m &= m - 1;
          if (bi < idx->bucket_count) {
            idvec_push_unique(&idx->buckets[bi].touching_fns, fid);
            idx->total_touching++;
          }
        }
        for (size_t bi = 64; bi < idx->bucket_count; ++bi) {
          idvec_push_unique(&idx->buckets[bi].touching_fns, fid);
          idx->total_touching++;
        }
      }
    }
    free(fn_mask);
    free(local_mask);
    free(struct_mask);
  }
}

/* Dedicated tight call-graph scanner (avoids tag/struct-mask branches in scan_expr_tags). */
static void scan_cg_stmt(const DynAstProgram *a, uint32_t sid, uint32_t cur_fn,
                         ChkEdgeBuf *edges, uint8_t *uses_global);

static void scan_cg_expr(const DynAstProgram *a, uint32_t eid, uint32_t cur_fn,
                         ChkEdgeBuf *edges, uint8_t *uses_global) {
  while (eid != DYN_NO_EXPR && eid < a->expression_count) {
    const DynAstExpr *e = &a->expressions[eid];
    if (e->kind == DYN_EXPR_CALL) {
      if (e->integer < a->function_count)
        chk_edge_push(edges, cur_fn, (uint32_t)e->integer);
    } else if (e->kind == DYN_EXPR_GLOBAL) {
      if (uses_global) *uses_global = 1;
    } else if (e->kind == DYN_EXPR_SLICE && (DynExprId)e->integer != DYN_NO_EXPR) {
      scan_cg_expr(a, (DynExprId)e->integer, cur_fn, edges, uses_global);
    }
    if (e->right != DYN_NO_EXPR)
      scan_cg_expr(a, e->right, cur_fn, edges, uses_global);
    if (e->item_count > 0) {
      if (dyn_expr_has_block(e)) {
        for (uint32_t i = 0; i < e->item_count; ++i)
          scan_cg_stmt(a, a->children[e->item_start + i], cur_fn, edges, uses_global);
      } else {
        for (uint32_t i = 0; i < e->item_count; ++i)
          scan_cg_expr(a, a->items[e->item_start + i].expression, cur_fn, edges, uses_global);
      }
    }
    eid = e->left;
  }
}

static void scan_cg_stmt(const DynAstProgram *a, uint32_t sid, uint32_t cur_fn,
                         ChkEdgeBuf *edges, uint8_t *uses_global) {
  if (sid >= a->statement_count) return;
  const DynAstStmt *st = &a->statements[sid];
  if (st->expression != DYN_NO_EXPR)
    scan_cg_expr(a, st->expression, cur_fn, edges, uses_global);
  if (st->target != DYN_NO_EXPR)
    scan_cg_expr(a, st->target, cur_fn, edges, uses_global);
  for (uint32_t i = 0; i < st->body_count; ++i)
    scan_cg_stmt(a, a->children[st->body_start + i], cur_fn, edges, uses_global);
  for (uint32_t i = 0; i < st->else_count; ++i)
    scan_cg_stmt(a, a->children[st->else_start + i], cur_fn, edges, uses_global);
  for (uint32_t arm = 0; arm < st->case_arm_count; ++arm) {
    const DynAstCaseArm *ca = &a->case_arms[st->case_arm_start + arm];
    for (uint32_t j = 0; j < ca->body_count; ++j)
      scan_cg_stmt(a, a->children[ca->body_start + j], cur_fn, edges, uses_global);
  }
}

typedef struct {
  const DynAstProgram *ast;
  uint8_t *fn_uses_global;
  ChkEdgeBuf bufs[17];
  uint32_t next_fn;
} ParallelCgArgs;

static void cg_scan_worker(void *raw, unsigned id, unsigned total) {
  (void)total;
  ParallelCgArgs *args = (ParallelCgArgs *)raw;
  const DynAstProgram *a = args->ast;
  uint32_t n = (uint32_t)a->function_count;
  ChkEdgeBuf *eb = &args->bufs[id];
  for (;;) {
    uint32_t start = __atomic_fetch_add(&args->next_fn, 64u, __ATOMIC_RELAXED);
    if (start >= n) break;
    uint32_t end = start + 64u;
    if (end > n) end = n;
    for (uint32_t fid = start; fid < end; ++fid) {
      const DynAstFn *fn = &a->functions[fid];
      if (fn->is_generic || fn->foreign || fn->body_count == 0) continue;
      uint8_t *ug = args->fn_uses_global ? &args->fn_uses_global[fid] : NULL;
      for (uint32_t si = 0; si < fn->body_count; ++si)
        scan_cg_stmt(a, a->children[fn->body_start + si], fid, eb, ug);
    }
  }
}

static void tag_index_build_cg_locked(CheckerTagIndex *idx) {
  const DynAstProgram *a = idx->ast;
  if (!a || a->function_count == 0) return;
  uint32_t n = (uint32_t)a->function_count;
  idx->fn_uses_global = calloc(n, 1);
  idx->caller_fn_count = n;

  unsigned workers = n >= 128u ? dyn_pool_online() : 1u;
  if (workers > 16u) workers = 16u;
  ParallelCgArgs pargs;
  memset(&pargs, 0, sizeof(pargs));
  pargs.ast = a;
  pargs.fn_uses_global = idx->fn_uses_global;
  if (workers > 1u) {
    dyn_pool_run(cg_scan_worker, &pargs, workers);
  } else {
    cg_scan_worker(&pargs, 0u, 1u);
  }

  size_t total_edges = 0;
  for (unsigned w = 0; w < workers; ++w)
    total_edges += pargs.bufs[w].count;
  if (total_edges > 0) {
    idx->caller_off = calloc((size_t)n + 1, sizeof(*idx->caller_off));
    idx->caller_ids = malloc(total_edges * sizeof(*idx->caller_ids));
    if (idx->caller_off && idx->caller_ids) {
      for (unsigned w = 0; w < workers; ++w) {
        const ChkEdgeBuf *eb = &pargs.bufs[w];
        for (uint32_t i = 0; i < eb->count; ++i)
          idx->caller_off[eb->callee[i] + 1]++;
      }
      for (uint32_t f = 0; f < n; ++f)
        idx->caller_off[f + 1] += idx->caller_off[f];
      for (unsigned w = 0; w < workers; ++w) {
        const ChkEdgeBuf *eb = &pargs.bufs[w];
        for (uint32_t i = 0; i < eb->count; ++i)
          idx->caller_ids[idx->caller_off[eb->callee[i]]++] = eb->caller[i];
      }
      for (uint32_t f = n; f > 0; --f)
        idx->caller_off[f] = idx->caller_off[f - 1];
      idx->caller_off[0] = 0;
    }
  }
  for (unsigned w = 0; w < workers; ++w) {
    free(pargs.bufs[w].caller);
    free(pargs.bufs[w].callee);
  }
}

static void ensure_tag_index(CheckerTagIndex *idx) {
  if (!idx || __atomic_load_n(&idx->tags_built, __ATOMIC_ACQUIRE)) return;
  pthread_mutex_lock(&idx->mu);
  if (!idx->tags_built) {
    tag_index_build_tags_locked(idx);
    __atomic_store_n(&idx->tags_built, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&idx->mu);
}

static void ensure_touching_index(CheckerTagIndex *idx) {
  if (!idx || __atomic_load_n(&idx->touching_built, __ATOMIC_ACQUIRE)) return;
  ensure_tag_index(idx);
  pthread_mutex_lock(&idx->mu);
  if (!idx->touching_built) {
    tag_index_build_touching_locked(idx);
    __atomic_store_n(&idx->touching_built, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&idx->mu);
}

static void ensure_call_graph(CheckerTagIndex *idx) {
  if (!idx || __atomic_load_n(&idx->cg_built, __ATOMIC_ACQUIRE)) return;
  pthread_mutex_lock(&idx->mu);
  if (!idx->cg_built) {
    tag_index_build_cg_locked(idx);
    __atomic_store_n(&idx->cg_built, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&idx->mu);
}

static void tag_index_free(CheckerTagIndex *idx) {
  pthread_mutex_destroy(&idx->mu);
  for (size_t i = 0; i < idx->bucket_count; ++i) {
    free(idx->buckets[i].fns.ids);
    free(idx->buckets[i].types.ids);
    free(idx->buckets[i].fn_instances.ids);
    free(idx->buckets[i].touching_fns.ids);
  }
  free(idx->buckets);
  free(idx->struct_instances.ids);
  free(idx->enum_instances.ids);
  free(idx->fn_instances.ids);
  free(idx->sorted_aliases);
  free(idx->caller_off);
  free(idx->caller_ids);
  free(idx->fn_uses_global);
  free(idx->map_in_lib);
  free(idx->fn_view);
  free(idx->local_view);
  free(idx->stmt_view);
  free(idx->expr_view);
  free(idx->item_exprs);
  memset(idx, 0, sizeof(*idx));
}

/* ============================================================================
 * Per-checker execution context & grouped multi-span diagnostic buffer
 * ========================================================================== */

typedef struct {
  DynChkSpan span;
  char *message;
} CheckerNote;

typedef struct {
  uint8_t severity; /* 0 = error, 1 = warning, 2 = standalone note */
  DynChkSpan span;
  char *message;
  CheckerNote *notes;
  size_t note_count;
  size_t note_cap;
  bool has_fix;
  bool fix_certain;
  DynChkSpan fix_span;
  char *fix_replacement;
} CheckerDiagGroup;

typedef struct {
  const DynAstProgram *ast;
  const DynSource *src;
  CheckerTagIndex *index;
  const DynManifestPolicy *policy;
  uint64_t owner_hash; /* module_owner of the checker's own package */
  uint32_t checker_idx;
  pthread_mutex_t diag_mu;
  CheckerDiagGroup *groups;
  size_t group_count;
  size_t group_cap;
  unsigned error_count;
} CheckerRunCtx;

static char *dup_bytes(const uint8_t *msg, size_t len) {
  char *copy = malloc(len + 1);
  if (!copy) return NULL;
  if (len > 0 && msg) memcpy(copy, msg, len);
  copy[len] = '\0';
  return copy;
}

static uint32_t ctx_push_group_locked(CheckerRunCtx *c, uint8_t sev, DynChkSpan span,
                                      const uint8_t *msg, size_t len) {
  if (!c || !msg) return UINT32_MAX;
  if (c->group_count == c->group_cap) {
    size_t ncap = c->group_cap ? c->group_cap * 2 : 16;
    CheckerDiagGroup *grown = realloc(c->groups, ncap * sizeof(*grown));
    if (!grown) return UINT32_MAX;
    c->groups = grown;
    c->group_cap = ncap;
  }
  char *copy = dup_bytes(msg, len);
  if (!copy) return UINT32_MAX;
  uint32_t id = (uint32_t)c->group_count++;
  c->groups[id] = (CheckerDiagGroup){
    .severity = sev,
    .span = span,
    .message = copy,
  };
  if (sev == 0) c->error_count++;
  return id;
}

static void ctx_group_add_note_locked(CheckerRunCtx *c, uint32_t diag_id, DynChkSpan span,
                                      const uint8_t *msg, size_t len) {
  if (!c || !msg) return;
  if (diag_id >= c->group_count) {
    (void)ctx_push_group_locked(c, 2, span, msg, len);
    return;
  }
  CheckerDiagGroup *g = &c->groups[diag_id];
  if (g->note_count == g->note_cap) {
    size_t ncap = g->note_cap ? g->note_cap * 2 : 4;
    CheckerNote *grown = realloc(g->notes, ncap * sizeof(*grown));
    if (!grown) return;
    g->notes = grown;
    g->note_cap = ncap;
  }
  char *copy = dup_bytes(msg, len);
  if (!copy) return;
  g->notes[g->note_count++] = (CheckerNote){.span = span, .message = copy};
}

static uint32_t ctx_push_group(CheckerRunCtx *c, uint8_t sev, DynChkSpan span,
                               const uint8_t *msg, size_t len) {
  if (!c || !msg) return UINT32_MAX;
  pthread_mutex_lock(&c->diag_mu);
  uint32_t id = ctx_push_group_locked(c, sev, span, msg, len);
  pthread_mutex_unlock(&c->diag_mu);
  return id;
}

static void ctx_group_add_note(CheckerRunCtx *c, uint32_t diag_id, DynChkSpan span,
                               const uint8_t *msg, size_t len) {
  if (!c || !msg) return;
  pthread_mutex_lock(&c->diag_mu);
  ctx_group_add_note_locked(c, diag_id, span, msg, len);
  pthread_mutex_unlock(&c->diag_mu);
}

static void ctx_group_set_fix(CheckerRunCtx *c, uint32_t diag_id, DynChkSpan span,
                              const uint8_t *repl, size_t repl_len, bool certain) {
  if (!c) return;
  pthread_mutex_lock(&c->diag_mu);
  if (diag_id < c->group_count) {
    CheckerDiagGroup *g = &c->groups[diag_id];
    free(g->fix_replacement);
    g->fix_replacement = dup_bytes(repl, repl_len);
    if (!g->fix_replacement) {
      g->has_fix = false;
    } else {
      g->has_fix = true;
      g->fix_certain = certain;
      g->fix_span = span;
    }
  }
  pthread_mutex_unlock(&c->diag_mu);
}

static bool span_matches_bytes(const DynSource *s, DynSpan sp, const uint8_t *name, size_t len) {
  if (!s || !s->text || sp.end_byte > s->length || sp.start_byte > sp.end_byte) return false;
  size_t slen = sp.end_byte - sp.start_byte;
  return slen == len && (len == 0 || memcmp(s->text + sp.start_byte, name, len) == 0);
}

static uint32_t find_struct_in_owner(const DynAstProgram *a, const DynSource *s,
                                     uint64_t owner_hash, const uint8_t *name, size_t len) {
  for (uint32_t i = 0; i < a->struct_count; ++i) {
    const DynAstStruct *st = &a->structs[i];
    if (st->is_template || st->template_of != 0) continue;
    if (st->module_owner != owner_hash) continue;
    if (span_matches_bytes(s, st->name, name, len))
      return DYN_TYPE_STRUCT_BASE + i;
  }
  return DYN_TYPE_ERROR;
}

static uint32_t host_resolve_tag(void *raw, const uint8_t *name, size_t len) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c || !name || !len) return DYN_TYPE_ERROR;
  return find_struct_in_owner(c->ast, c->src, c->owner_hash, name, len);
}

static uint32_t host_resolve_tag_in(void *raw, const uint8_t *mod_path, size_t mod_len,
                                    const uint8_t *name, size_t len) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c || !name || !len) return DYN_TYPE_ERROR;
  if (!mod_path || mod_len == 0)
    return find_struct_in_owner(c->ast, c->src, 0, name, len);
  const DynModuleTable *mt = &c->src->modules;
  for (size_t i = 0; i < mt->count; ++i) {
    const DynModuleInfo *m = &mt->modules[i];
    if (m->symbol_path && strlen(m->symbol_path) == mod_len &&
        memcmp(m->symbol_path, mod_path, mod_len) == 0) {
      return find_struct_in_owner(c->ast, c->src, m->owner_hash, name, len);
    }
  }
  return DYN_TYPE_ERROR;
}

/* Tag-indexed queries (lazy tag index & lazy CSR reverse call graph, uniform for all checkers) */
static uint32_t host_tagged_fn_count(void *raw, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  const TagBucket *b = tag_index_find(c->index, tag_type);
  return b ? b->fns.count : 0u;
}
static uint32_t host_tagged_fn(void *raw, uint32_t tag_type, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  const TagBucket *b = tag_index_find(c->index, tag_type);
  return (b && idx < b->fns.count) ? b->fns.ids[idx] : UINT32_MAX;
}
static uint32_t host_tagged_type_count(void *raw, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  const TagBucket *b = tag_index_find(c->index, tag_type);
  return b ? b->types.count : 0u;
}
static uint32_t host_tagged_type(void *raw, uint32_t tag_type, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  const TagBucket *b = tag_index_find(c->index, tag_type);
  return (b && idx < b->types.count) ? b->types.ids[idx] : DYN_TYPE_ERROR;
}
static uint32_t host_tagged_fn_instance_count(void *raw, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  const TagBucket *b = tag_index_find(c->index, tag_type);
  return b ? b->fn_instances.count : 0u;
}
static uint32_t host_tagged_fn_instance(void *raw, uint32_t tag_type, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  const TagBucket *b = tag_index_find(c->index, tag_type);
  return (b && idx < b->fn_instances.count) ? b->fn_instances.ids[idx] : UINT32_MAX;
}
static uint32_t host_touching_fn_count(void *raw, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  const TagBucket *pre = tag_index_find(c->index, tag_type);
  if (!pre || !pre->seen_in_meta) return 0u;
  ensure_touching_index(c->index);
  const TagBucket *b = tag_index_find(c->index, tag_type);
  return b ? b->touching_fns.count : 0u;
}
static uint32_t host_touching_fn(void *raw, uint32_t tag_type, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_touching_index(c->index);
  const TagBucket *b = tag_index_find(c->index, tag_type);
  return (b && idx < b->touching_fns.count) ? b->touching_fns.ids[idx] : UINT32_MAX;
}
static uint32_t host_fn_instance_count(void *raw) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  return c->index ? c->index->fn_instances.count : 0u;
}
static uint32_t host_fn_instance(void *raw, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  return (c->index && idx < c->index->fn_instances.count) ? c->index->fn_instances.ids[idx] : UINT32_MAX;
}
static uint32_t host_fn_caller_count(void *raw, uint32_t callee_fn_id) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_call_graph(c->index);
  if (!c->index || !c->index->caller_off || callee_fn_id >= c->index->caller_fn_count) return 0u;
  return c->index->caller_off[callee_fn_id + 1] - c->index->caller_off[callee_fn_id];
}
static uint32_t host_fn_caller(void *raw, uint32_t callee_fn_id, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_call_graph(c->index);
  if (!c->index || !c->index->caller_off || callee_fn_id >= c->index->caller_fn_count) return UINT32_MAX;
  uint32_t start = c->index->caller_off[callee_fn_id];
  uint32_t end = c->index->caller_off[callee_fn_id + 1];
  if (idx >= end - start) return UINT32_MAX;
  return c->index->caller_ids[start + idx];
}
static uint32_t host_fn_uses_global(void *raw, uint32_t fn_id) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_call_graph(c->index);
  if (!c->index || !c->index->fn_uses_global || fn_id >= c->index->caller_fn_count) return 0u;
  return c->index->fn_uses_global[fn_id] ? 1u : 0u;
}

static uint32_t host_fn_count(void *raw) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  return (uint32_t)c->ast->function_count;
}

static void ensure_map_in_lib(CheckerTagIndex *idx) {
  if (!idx || !idx->src || __atomic_load_n(&idx->map_in_lib_built, __ATOMIC_ACQUIRE)) return;
  pthread_mutex_lock(&idx->mu);
  if (!idx->map_in_lib_built) {
    const DynSource *s = idx->src;
    if (s->map_count > 0) {
      idx->map_in_lib = calloc(s->map_count, 1);
      if (idx->map_in_lib) {
        idx->map_in_lib_count = s->map_count;
        for (size_t i = 0; i < s->map_count; ++i) {
          if (s->maps[i].path && sema_vet_path_skipped(s->maps[i].path))
            idx->map_in_lib[i] = 1;
        }
      }
    }
    __atomic_store_n(&idx->map_in_lib_built, 1, __ATOMIC_RELEASE);
  }
  pthread_mutex_unlock(&idx->mu);
}

static bool span_byte_in_library(CheckerTagIndex *idx, const DynSource *s, uint32_t byte_off) {
  if (!s) return false;
  if (dyn_source_in_prelude(s, byte_off)) return true;
  if (s->map_count > 0) {
    ensure_map_in_lib(idx);
    size_t mi = dyn_source_map_index(s, byte_off);
    if (mi != SIZE_MAX) {
      if (idx && idx->map_in_lib && mi < idx->map_in_lib_count)
        return idx->map_in_lib[mi] != 0;
      return s->maps[mi].path && sema_vet_path_skipped(s->maps[mi].path);
    }
  }
  const char *path = NULL, *text = NULL;
  size_t length = 0, at = 0;
  dyn_source_position(s, byte_off, &path, &text, &length, &at);
  return path && sema_vet_path_skipped(path);
}

static inline void fill_fn_info(const DynAstFn *fn, CheckerTagIndex *idx, const DynSource *s,
                                DynChkFnInfo *out) {
  out->span = (DynChkSpan){fn->span.start_byte, fn->span.end_byte};
  out->name = (DynChkSpan){fn->name.start_byte, fn->name.end_byte};
  out->return_type = fn->return_type;
  out->param_count = fn->param_count;
  out->body_count = fn->body_count;
  out->local_start = fn->local_start;
  out->local_count = fn->local_count;
  out->return_alias = fn->return_alias;
  out->region_local_id = fn->region_local_id;
  out->module_owner = fn->module_owner;
  out->body_start = fn->body_start;
  out->_pad = 0;
  uint32_t flags = 0;
  if (fn->is_main) flags |= 1u << 0;
  if (fn->foreign) flags |= 1u << 1;
  if (fn->is_public) flags |= 1u << 2;
  if (fn->in_region) flags |= 1u << 3;
  if (fn->is_generic) flags |= 1u << 4;
  if (fn->is_instance) flags |= 1u << 5;
  if (fn->is_anon) flags |= 1u << 6;
  if (fn->exported) flags |= 1u << 7;
  if (fn->interface_only) flags |= 1u << 8;
  if (fn->asm_only) flags |= 1u << 9;
  if (fn->has_region_activity) flags |= 1u << 10;
  if (span_byte_in_library(idx, s, fn->name.start_byte)) flags |= 1u << 11;
  out->flags = flags;
}

static void host_fn_info(void *raw, uint32_t fn_id, DynChkFnInfo *out) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) { memset(out, 0, sizeof(*out)); return; }
  fill_fn_info(&c->ast->functions[fn_id], c->index, c->src, out);
}

static void host_param_info(void *raw, uint32_t fn_id, uint32_t param_idx, DynChkParamInfo *out) {
  memset(out, 0, sizeof(*out));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) return;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  if (param_idx >= fn->param_count) return;
  const DynAstParam *p = &c->ast->params[fn->param_start + param_idx];
  out->name = (DynChkSpan){p->name.start_byte, p->name.end_byte};
  out->type_id = p->type;
  out->local_id = p->local_id;
  out->source_alias = p->source_alias;
}

static uint32_t host_fn_body_stmt(void *raw, uint32_t fn_id, uint32_t stmt_idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) return UINT32_MAX;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  if (stmt_idx >= fn->body_count) return UINT32_MAX;
  return c->ast->children[fn->body_start + stmt_idx];
}

static uint32_t host_fn_variadic_info(void *raw, uint32_t fn_id, uint32_t *out_type, uint32_t *out_local) {
  if (out_type) *out_type = DYN_TYPE_ERROR;
  if (out_local) *out_local = UINT32_MAX;
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) return 0u;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  if (!fn->variadic) return 0u;
  if (out_type) *out_type = fn->variadic_type;
  if (out_local) *out_local = fn->variadic_local_id;
  return 1u;
}

static uint32_t host_fn_link_name(void *raw, uint32_t fn_id, DynChkSpan *out_span) {
  if (out_span) memset(out_span, 0, sizeof(*out_span));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) return 0u;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  if (!fn->foreign) return 0u;
  if (out_span) *out_span = (DynChkSpan){fn->link_name.start_byte, fn->link_name.end_byte};
  return 1u;
}

static uint32_t host_global_count(void *raw) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  return (uint32_t)c->ast->global_count;
}

static void host_global_info(void *raw, uint32_t gid, DynChkGlobalInfo *out) {
  memset(out, 0, sizeof(*out));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (gid >= c->ast->global_count) return;
  const DynAstGlobal *g = &c->ast->globals[gid];
  out->name = (DynChkSpan){g->name.start_byte, g->name.end_byte};
  out->span = (DynChkSpan){g->name.start_byte, g->name.end_byte};
  out->type_id = g->type;
  out->init_expr = g->initializer;
  uint32_t flags = 0;
  if (g->is_const) flags |= 1u << 0;
  if (g->foreign) flags |= 1u << 1;
  if (g->is_public) flags |= 1u << 2;
  if (g->is_thread_local) flags |= 1u << 3;
  out->flags = flags;
}

static uint32_t host_local_count(void *raw) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  return (uint32_t)c->ast->local_count;
}

static uint32_t host_local_type(void *raw, uint32_t local_id) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (local_id >= c->ast->local_count) return DYN_TYPE_ERROR;
  return c->ast->locals[local_id].type;
}

static inline void fill_local_info(const DynAstLocal *l, DynChkLocalInfo *out) {
  out->name = (DynChkSpan){l->name.start_byte, l->name.end_byte};
  out->type_id = l->type;
  uint32_t flags = 0;
  if (l->used) flags |= 1u << 0;
  if (l->is_const) flags |= 1u << 1;
  if (l->from_static_typeof) flags |= 1u << 2;
  if (l->loop_variable) flags |= 1u << 3;
  out->flags = flags;
  out->depth = l->depth;
  out->region_depth = l->region_depth;
  out->region_owner = l->region_owner;
}

static void host_local_info(void *raw, uint32_t local_id, DynChkLocalInfo *out) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (local_id >= c->ast->local_count) { memset(out, 0, sizeof(*out)); return; }
  fill_local_info(&c->ast->locals[local_id], out);
}

static uint32_t host_struct_count(void *raw) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  return (uint32_t)c->ast->struct_count;
}

static uint32_t host_struct_type(void *raw, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (idx >= c->ast->struct_count) return DYN_TYPE_ERROR;
  return DYN_TYPE_STRUCT_BASE + idx;
}

static uint32_t host_stmt_count(void *raw) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  return (uint32_t)c->ast->statement_count;
}

static uint32_t host_expr_count(void *raw) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  return (uint32_t)c->ast->expression_count;
}

static uint64_t chk_type_size_rec(const DynAstProgram *a, uint64_t ptr_bytes, DynType t, unsigned depth) {
  if (depth > 64 || t == DYN_TYPE_ERROR || t == DYN_TYPE_VOID || t == DYN_TYPE_INFER) return 0;
  if (dyn_ast_type_is_open((DynAstProgram *)(uintptr_t)a, t)) return 0;
  if (t == DYN_TYPE_BOOL || t == DYN_TYPE_I8 || t == DYN_TYPE_U8) return 1;
  if (t == DYN_TYPE_I16 || t == DYN_TYPE_U16) return 2;
  if (t == DYN_TYPE_I32 || t == DYN_TYPE_U32 || t == DYN_TYPE_F32) return 4;
  if (t == DYN_TYPE_ISIZE || t == DYN_TYPE_USIZE || t == DYN_TYPE_RAWPTR || t == DYN_TYPE_CSTR ||
      t == DYN_TYPE_REGION || dyn_type_is_pointer(t) || dyn_type_is_function(t))
    return ptr_bytes;
  if (t == DYN_TYPE_I64 || t == DYN_TYPE_U64 || t == DYN_TYPE_F64) return 8;
  if (t == DYN_TYPE_I128 || t == DYN_TYPE_U128) return 16;
  if (dyn_type_is_simd(t)) return dyn_simd_bytes(t);
  if (dyn_type_is_struct(t)) {
    uint32_t sid = t - DYN_TYPE_STRUCT_BASE;
    return sid < a->struct_count ? a->structs[sid].size : 0;
  }
  if (dyn_type_is_enum(t)) {
    uint32_t eid = t - DYN_TYPE_ENUM_BASE;
    return eid < a->enum_count ? a->enums[eid].size : 0;
  }
  if (dyn_type_is_array(t)) {
    uint32_t aid = t - DYN_TYPE_ARRAY_BASE;
    if (aid >= a->array_count) return 0;
    uint64_t elem = chk_type_size_rec(a, ptr_bytes, a->arrays[aid].element, depth + 1);
    uint64_t limit = ptr_bytes == 4 ? UINT32_MAX : UINT64_MAX;
    if (elem && a->arrays[aid].length > limit / elem) return 0;
    return elem * a->arrays[aid].length;
  }
  if (dyn_type_is_slice(t) || t == DYN_TYPE_STRING) return 2 * ptr_bytes;
  if (t == DYN_TYPE_ANY) return 16;
  return 0;
}

static uint64_t host_type_size(void *raw, uint32_t tid) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  uint64_t ptr_bytes = c->src ? dyn_target_pointer_bytes(dyn_context_target(&c->src->context)) : 8;
  return chk_type_size_rec(c->ast, ptr_bytes, tid, 0);
}

static uint32_t host_type_map_entry(void *raw, uint32_t tid) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!dyn_type_is_struct(tid)) return DYN_TYPE_ERROR;
  uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
  if (sid >= c->ast->struct_count || !c->ast->structs[sid].is_map) return DYN_TYPE_ERROR;
  return c->ast->structs[sid].entry_type;
}

static void host_type_info(void *raw, uint32_t tid, DynChkTypeInfo *out) {
  memset(out, 0, sizeof(*out));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  const DynAstProgram *a = c->ast;
  out->kind = map_type_kind(tid);
  if (dyn_type_is_pointer(tid)) {
    uint32_t pid = tid - DYN_TYPE_POINTER_BASE;
    if (pid < a->pointer_count) {
      out->elem = a->pointers[pid].pointee;
      if (a->pointers[pid].is_const) out->flags |= 1u << 0;
    }
  } else if (dyn_type_is_array(tid)) {
    uint32_t aid = tid - DYN_TYPE_ARRAY_BASE;
    if (aid < a->array_count) {
      out->elem = a->arrays[aid].element;
      out->count = (uint32_t)a->arrays[aid].length;
    }
  } else if (dyn_type_is_slice(tid)) {
    uint32_t sid = tid - DYN_TYPE_SLICE_BASE;
    if (sid < a->slice_count) {
      out->elem = a->slices[sid].element;
      if (a->slices[sid].is_const) out->flags |= 1u << 0;
    }
  } else if (dyn_type_is_struct(tid)) {
    uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
    if (sid < a->struct_count) {
      const DynAstStruct *st = &a->structs[sid];
      out->count = st->field_count;
      out->elem = st->is_map ? st->val_type : st->elem_type;
      out->module_owner = st->module_owner;
      uint32_t flags = 0;
      if (st->nocopy) flags |= 1u << 1;
      if (st->is_union) flags |= 1u << 2;
      if (st->is_dyn_array) flags |= 1u << 3;
      if (st->is_map) flags |= 1u << 4;
      if (st->is_template) flags |= 1u << 7;
      if (st->template_of != 0) flags |= 1u << 8;
      if (st->open_instance) flags |= 1u << 9;
      if (st->is_map_entry) flags |= 1u << 10;
      out->flags = flags;
    }
  } else if (dyn_type_is_enum(tid)) {
    uint32_t eid = tid - DYN_TYPE_ENUM_BASE;
    if (eid < a->enum_count) {
      const DynAstEnum *en = &a->enums[eid];
      out->count = en->variant_count;
      out->elem = en->ok_type;
      out->module_owner = en->module_owner;
      uint32_t flags = 0;
      if (en->nocopy) flags |= 1u << 1;
      if (en->is_fallible) flags |= 1u << 5;
      if (en->is_template) flags |= 1u << 7;
      if (en->template_of != 0) flags |= 1u << 8;
      if (en->open_instance) flags |= 1u << 9;
      out->flags = flags;
    }
  }
}

static void host_struct_field(void *raw, uint32_t tid, uint32_t field_idx, DynChkFieldInfo *out) {
  memset(out, 0, sizeof(*out));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!dyn_type_is_struct(tid)) return;
  uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
  if (sid >= c->ast->struct_count) return;
  const DynAstStruct *st = &c->ast->structs[sid];
  if (field_idx >= st->field_count) return;
  const DynAstField *f = &c->ast->fields[st->field_start + field_idx];
  out->name = (DynChkSpan){f->name.start_byte, f->name.end_byte};
  out->type_id = f->type;
  out->source_alias = f->source_alias;
  out->default_expr = f->has_default ? f->default_value : DYN_NO_EXPR;
}

static void host_enum_variant(void *raw, uint32_t tid, uint32_t var_idx, DynChkVariantInfo *out) {
  memset(out, 0, sizeof(*out));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!dyn_type_is_enum(tid)) return;
  uint32_t eid = tid - DYN_TYPE_ENUM_BASE;
  if (eid >= c->ast->enum_count) return;
  const DynAstEnum *en = &c->ast->enums[eid];
  if (var_idx >= en->variant_count) return;
  const DynAstVariant *v = &c->ast->variants[en->variant_start + var_idx];
  out->name = (DynChkSpan){v->name.start_byte, v->name.end_byte};
  out->payload_type = v->payload_type;
  out->has_payload = v->payload_type != DYN_TYPE_VOID ? 1u : 0u;
}

static uint32_t host_type_arg_count(void *raw, uint32_t tid) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (dyn_type_is_struct(tid)) {
    uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
    if (sid < c->ast->struct_count && c->ast->structs[sid].template_of != 0)
      return c->ast->structs[sid].type_param_count;
  } else if (dyn_type_is_enum(tid)) {
    uint32_t eid = tid - DYN_TYPE_ENUM_BASE;
    if (eid < c->ast->enum_count && c->ast->enums[eid].template_of != 0)
      return c->ast->enums[eid].type_param_count;
  }
  return 0;
}

static uint32_t host_type_arg(void *raw, uint32_t tid, uint32_t arg_idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (dyn_type_is_struct(tid)) {
    uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
    if (sid < c->ast->struct_count && arg_idx < c->ast->structs[sid].type_param_count)
      return c->ast->structs[sid].type_args[arg_idx];
  } else if (dyn_type_is_enum(tid)) {
    uint32_t eid = tid - DYN_TYPE_ENUM_BASE;
    if (eid < c->ast->enum_count && arg_idx < c->ast->enums[eid].type_param_count)
      return c->ast->enums[eid].type_args[arg_idx];
  }
  return DYN_TYPE_ERROR;
}

static uint32_t host_type_name(void *raw, uint32_t tid, uint8_t *buf, size_t cap) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!buf || cap == 0) return 0;
  char tmp[256];
  tmp[0] = '\0';
  sema_display_type_name((DynAstProgram *)(uintptr_t)c->ast, tid, c->src, tmp, sizeof(tmp));
  size_t n = strlen(tmp);
  if (n > cap) n = cap;
  if (n > 0) memcpy(buf, tmp, n);
  return (uint32_t)n;
}

static void host_type_span(void *raw, uint32_t tid, DynChkSpan *out) {
  memset(out, 0, sizeof(*out));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (dyn_type_is_struct(tid)) {
    uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
    if (sid < c->ast->struct_count) {
      out->start = c->ast->structs[sid].span.start_byte;
      out->end = c->ast->structs[sid].span.end_byte;
    }
  } else if (dyn_type_is_enum(tid)) {
    uint32_t eid = tid - DYN_TYPE_ENUM_BASE;
    if (eid < c->ast->enum_count) {
      out->start = c->ast->enums[eid].span.start_byte;
      out->end = c->ast->enums[eid].span.end_byte;
    }
  }
}

static uint32_t host_type_is_no_race_check(void *raw, uint32_t tid) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!dyn_type_is_struct(tid)) return 0;
  uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
  if (sid >= c->ast->struct_count) return 0;
  return sema_vet_span_no_race_check(c->src, c->ast->structs[sid].span) ? 1u : 0u;
}

static uint32_t host_type_template_uses_param(void *raw, uint32_t tid) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!dyn_type_is_struct(tid)) return 0;
  uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
  if (sid >= c->ast->struct_count) return 0;
  const DynAstStruct *st = &c->ast->structs[sid];
  if (st->template_of == 0 || st->template_of - 1 >= c->ast->struct_count) return 0;
  const DynAstStruct *model = &c->ast->structs[st->template_of - 1];
  for (uint32_t i = 0; i < model->field_count; ++i) {
    if (dyn_ast_type_is_open((DynAstProgram *)(uintptr_t)c->ast,
                             c->ast->fields[model->field_start + i].type))
      return 1u;
  }
  return 0u;
}

static uint32_t host_struct_instance_count(void *raw) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  return c->index ? c->index->struct_instances.count : 0u;
}
static uint32_t host_struct_instance_type(void *raw, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  if (!c->index || idx >= c->index->struct_instances.count) return DYN_TYPE_ERROR;
  return c->index->struct_instances.ids[idx];
}
static uint32_t host_enum_instance_count(void *raw) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  return c->index ? c->index->enum_instances.count : 0u;
}
static uint32_t host_enum_instance_type(void *raw, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  ensure_tag_index(c->index);
  if (!c->index || idx >= c->index->enum_instances.count) return DYN_TYPE_ERROR;
  return c->index->enum_instances.ids[idx];
}

static uint32_t host_type_param_has_meta(void *raw, uint32_t tid, uint32_t tp_idx,
                                         uint32_t tag_type, DynChkSpan *out_span) {
  if (out_span) memset(out_span, 0, sizeof(*out_span));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (tag_type == DYN_TYPE_ERROR) return 0u;
  const DynAstTypeConstraint *tc = NULL;
  if (dyn_type_is_struct(tid)) {
    uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
    if (sid < c->ast->struct_count && c->ast->structs[sid].template_of != 0) {
      const DynAstStruct *tp = &c->ast->structs[c->ast->structs[sid].template_of - 1];
      if (tp_idx < tp->type_param_count) tc = &tp->type_constraints[tp_idx];
    }
  } else if (dyn_type_is_enum(tid)) {
    uint32_t eid = tid - DYN_TYPE_ENUM_BASE;
    if (eid < c->ast->enum_count && c->ast->enums[eid].template_of != 0) {
      const DynAstEnum *tp = &c->ast->enums[c->ast->enums[eid].template_of - 1];
      if (tp_idx < tp->type_param_count) tc = &tp->type_constraints[tp_idx];
    }
  }
  if (!tc) return 0u;
  for (uint32_t k = 0; k < tc->attach_meta_count; ++k) {
    if (c->ast->metas[tc->attach_meta_start + k].type == tag_type) {
      if (out_span) {
        DynSpan sp = c->ast->metas[tc->attach_meta_start + k].span;
        if (sp.end_byte == 0) sp = tc->span;
        *out_span = (DynChkSpan){sp.start_byte, sp.end_byte};
      }
      return 1u;
    }
  }
  for (uint32_t k = 0; k < tc->meta_count; ++k) {
    if (c->ast->constraint_metas[tc->meta_start + k] == tag_type) {
      if (out_span) *out_span = (DynChkSpan){tc->span.start_byte, tc->span.end_byte};
      return 1u;
    }
  }
  return 0u;
}

static inline void fill_stmt_info(const DynAstStmt *st, DynChkStmtInfo *out) {
  out->kind = map_stmt_kind(st->kind);
  out->op = map_op(st->assignment_op);
  uint32_t flags = 0;
  if (st->is_const) flags |= 1u << 0;
  if (st->for_range) flags |= 1u << 1;
  if (st->bare_block) flags |= 1u << 2;
  if (st->from_unroll) flags |= 1u << 3;
  out->flags = flags;
  out->local_id = st->local_id;
  out->expr = st->expression;
  out->target = st->target;
  out->body_count = st->body_count;
  out->else_count = st->else_count;
  out->case_arm_count = st->case_arm_count;
  out->declared_type = st->declared_type;
  out->span = (DynChkSpan){st->span.start_byte, st->span.end_byte};
  out->name = (DynChkSpan){st->name.start_byte, st->name.end_byte};
  out->body_start = st->body_start;
  out->else_start = st->else_start;
}

static void host_stmt_info(void *raw, uint32_t stmt_id, DynChkStmtInfo *out) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (stmt_id >= c->ast->statement_count) { memset(out, 0, sizeof(*out)); return; }
  fill_stmt_info(&c->ast->statements[stmt_id], out);
}

static uint32_t host_stmt_body_child(void *raw, uint32_t stmt_id, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (stmt_id >= c->ast->statement_count) return UINT32_MAX;
  const DynAstStmt *st = &c->ast->statements[stmt_id];
  if (idx >= st->body_count) return UINT32_MAX;
  return c->ast->children[st->body_start + idx];
}

static uint32_t host_stmt_else_child(void *raw, uint32_t stmt_id, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (stmt_id >= c->ast->statement_count) return UINT32_MAX;
  const DynAstStmt *st = &c->ast->statements[stmt_id];
  if (idx >= st->else_count) return UINT32_MAX;
  return c->ast->children[st->else_start + idx];
}

static uint32_t host_stmt_case_arm_body_count(void *raw, uint32_t stmt_id, uint32_t arm_idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (stmt_id >= c->ast->statement_count) return 0;
  const DynAstStmt *st = &c->ast->statements[stmt_id];
  if (arm_idx >= st->case_arm_count) return 0;
  return c->ast->case_arms[st->case_arm_start + arm_idx].body_count;
}

static uint32_t host_stmt_case_arm_body_child(void *raw, uint32_t stmt_id, uint32_t arm_idx, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (stmt_id >= c->ast->statement_count) return UINT32_MAX;
  const DynAstStmt *st = &c->ast->statements[stmt_id];
  if (arm_idx >= st->case_arm_count) return UINT32_MAX;
  const DynAstCaseArm *arm = &c->ast->case_arms[st->case_arm_start + arm_idx];
  if (idx >= arm->body_count) return UINT32_MAX;
  return c->ast->children[arm->body_start + idx];
}

static inline void fill_expr_info(const DynAstProgram *a, const DynAstExpr *e, DynChkExprInfo *out) {
  out->kind = map_expr_kind(e->kind);
  out->op = map_op(e->op);
  out->type_id = e->type;
  out->left = e->left;
  out->right = e->right;
  out->extra = (uint32_t)e->integer;
  out->extra2 = e->item_count;
  out->int_val = (int64_t)e->integer;
  out->span = (DynChkSpan){e->span.start_byte, e->span.end_byte};
  out->item_start = e->item_start;
  out->_pad = 0;
  uint32_t flags = 0;
  if ((e->kind == DYN_EXPR_CALL && e->integer < a->function_count &&
       a->functions[e->integer].in_region) ||
      (e->kind == DYN_EXPR_INDIRECT_CALL && e->integer < a->fn_type_count &&
       a->fn_types[e->integer].in_region))
    flags |= 1u << 0;
  if (e->boolean) flags |= 1u << 1;
  if (dyn_expr_has_block(e)) flags |= 1u << 2;
  out->flags = flags;
}

static void host_expr_info(void *raw, uint32_t expr_id, DynChkExprInfo *out) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (expr_id >= c->ast->expression_count) { memset(out, 0, sizeof(*out)); return; }
  fill_expr_info(c->ast, &c->ast->expressions[expr_id], out);
}

static uint32_t host_expr_item(void *raw, uint32_t expr_id, uint32_t item_idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (expr_id >= c->ast->expression_count) return DYN_NO_EXPR;
  const DynAstExpr *e = &c->ast->expressions[expr_id];
  if (dyn_expr_has_block(e) || item_idx >= e->item_count) return DYN_NO_EXPR;
  return c->ast->items[e->item_start + item_idx].expression;
}

static void host_expr_item_name(void *raw, uint32_t expr_id, uint32_t item_idx, DynChkSpan *out) {
  memset(out, 0, sizeof(*out));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (expr_id >= c->ast->expression_count) return;
  const DynAstExpr *e = &c->ast->expressions[expr_id];
  if (dyn_expr_has_block(e) || item_idx >= e->item_count) return;
  DynSpan sp = c->ast->items[e->item_start + item_idx].name;
  out->start = sp.start_byte;
  out->end = sp.end_byte;
}

static uint32_t host_expr_item_field_index(void *raw, uint32_t expr_id, uint32_t item_idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (expr_id >= c->ast->expression_count) return UINT32_MAX;
  const DynAstExpr *e = &c->ast->expressions[expr_id];
  if (dyn_expr_has_block(e) || item_idx >= e->item_count) return UINT32_MAX;
  return c->ast->items[e->item_start + item_idx].field_index;
}

static uint32_t host_expr_catch_body_count(void *raw, uint32_t expr_id) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (expr_id >= c->ast->expression_count) return 0u;
  const DynAstExpr *e = &c->ast->expressions[expr_id];
  return dyn_expr_has_block(e) ? e->item_count : 0u;
}

static uint32_t host_expr_catch_body_child(void *raw, uint32_t expr_id, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (expr_id >= c->ast->expression_count) return UINT32_MAX;
  const DynAstExpr *e = &c->ast->expressions[expr_id];
  if (!dyn_expr_has_block(e) || idx >= e->item_count) return UINT32_MAX;
  return c->ast->children[e->item_start + idx];
}

static uint32_t host_expr_string_bytes(void *raw, uint32_t expr_id, uint8_t *buf, size_t cap) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (expr_id >= c->ast->expression_count) return 0u;
  const DynAstExpr *e = &c->ast->expressions[expr_id];
  if (e->kind != DYN_EXPR_STRING || e->integer >= c->ast->string_count) return 0u;
  const DynAstString *st = &c->ast->strings[e->integer];
  size_t n = st->length;
  if (buf && cap > 0) {
    size_t copy = n < cap ? n : cap;
    if (copy > 0) memcpy(buf, st->data, copy);
  }
  return (uint32_t)n;
}

static uint32_t host_fn_type_arg_count(void *raw, uint32_t fn_id) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) return 0;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  if (!fn->is_instance || fn->instance >= c->ast->instance_count) return 0;
  uint32_t gid = c->ast->instances[fn->instance].generic;
  if (gid >= c->ast->generic_count) return 0;
  return c->ast->generics[gid].type_param_count;
}

static uint32_t host_fn_type_arg(void *raw, uint32_t fn_id, uint32_t idx) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) return DYN_TYPE_ERROR;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  if (!fn->is_instance || fn->instance >= c->ast->instance_count) return DYN_TYPE_ERROR;
  const DynAstInstance *inst = &c->ast->instances[fn->instance];
  if (inst->generic >= c->ast->generic_count) return DYN_TYPE_ERROR;
  if (idx >= c->ast->generics[inst->generic].type_param_count) return DYN_TYPE_ERROR;
  return inst->args[idx];
}

static uint32_t host_fn_type_param_has_meta(void *raw, uint32_t fn_id, uint32_t tp_idx,
                                            uint32_t tag_type, DynChkSpan *out_span) {
  if (out_span) memset(out_span, 0, sizeof(*out_span));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (tag_type == DYN_TYPE_ERROR || fn_id >= c->ast->function_count) return 0u;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  if (!fn->is_instance || fn->instance >= c->ast->instance_count) return 0u;
  uint32_t gid = c->ast->instances[fn->instance].generic;
  if (gid >= c->ast->generic_count) return 0u;
  const DynAstGeneric *g = &c->ast->generics[gid];
  if (tp_idx >= g->type_param_count) return 0u;
  const DynAstTypeConstraint *tc = &g->type_constraints[tp_idx];
  for (uint32_t k = 0; k < tc->attach_meta_count; ++k) {
    if (c->ast->metas[tc->attach_meta_start + k].type == tag_type) {
      if (out_span) {
        DynSpan sp = c->ast->metas[tc->attach_meta_start + k].span;
        if (sp.end_byte == 0) sp = tc->span;
        *out_span = (DynChkSpan){sp.start_byte, sp.end_byte};
      }
      return 1u;
    }
  }
  for (uint32_t k = 0; k < tc->meta_count; ++k) {
    if (c->ast->constraint_metas[tc->meta_start + k] == tag_type) {
      if (out_span) *out_span = (DynChkSpan){tc->span.start_byte, tc->span.end_byte};
      return 1u;
    }
  }
  return 0u;
}

static void host_fn_instance_call_span(void *raw, uint32_t fn_id, DynChkSpan *out) {
  memset(out, 0, sizeof(*out));
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) return;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  if (fn->is_instance && fn->instance < c->ast->instance_count) {
    DynSpan sp = c->ast->instances[fn->instance].call;
    if (sp.end_byte > sp.start_byte) {
      out->start = sp.start_byte;
      out->end = sp.end_byte;
      return;
    }
  }
  out->start = fn->span.start_byte;
  out->end = fn->span.end_byte;
}

static bool meta_range_has(const DynAstProgram *a, uint32_t start, uint32_t count, uint32_t tag_type) {
  if (tag_type == DYN_TYPE_ERROR || !count) return false;
  for (uint32_t i = 0; i < count; ++i)
    if (a->metas[start + i].type == tag_type) return true;
  return false;
}

static uint32_t meta_range_find(const DynAstProgram *a, uint32_t start, uint32_t count, uint32_t tag_type) {
  if (tag_type == DYN_TYPE_ERROR || !count) return UINT32_MAX;
  for (uint32_t i = 0; i < count; ++i)
    if (a->metas[start + i].type == tag_type) return start + i;
  return UINT32_MAX;
}

static uint32_t meta_range_count(const DynAstProgram *a, uint32_t start, uint32_t count, uint32_t tag_type) {
  if (tag_type == DYN_TYPE_ERROR || !count) return 0u;
  uint32_t n = 0;
  for (uint32_t i = 0; i < count; ++i)
    if (a->metas[start + i].type == tag_type) ++n;
  return n;
}

static uint32_t meta_range_find_nth(const DynAstProgram *a, uint32_t start, uint32_t count,
                                    uint32_t tag_type, uint32_t nth) {
  if (tag_type == DYN_TYPE_ERROR || !count) return UINT32_MAX;
  uint32_t seen = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (a->metas[start + i].type == tag_type) {
      if (seen == nth) return start + i;
      ++seen;
    }
  }
  return UINT32_MAX;
}

static bool alias_has_meta(const DynAstProgram *a, uint32_t source_alias, uint32_t tag_type) {
  if (!source_alias || source_alias - 1 >= a->alias_count) return false;
  const DynAstAlias *al = &a->aliases[source_alias - 1];
  return meta_range_has(a, al->meta_start, al->meta_count, tag_type);
}

static uint32_t host_fn_has_meta(void *raw, uint32_t fn_id, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) return 0;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  if (meta_range_has(c->ast, fn->meta_start, fn->meta_count, tag_type)) return 1u;
  if (fn->is_instance && fn->instance < c->ast->instance_count) {
    uint32_t gid = c->ast->instances[fn->instance].generic;
    if (gid < c->ast->generic_count) {
      const DynAstGeneric *g = &c->ast->generics[gid];
      if (meta_range_has(c->ast, g->meta_start, g->meta_count, tag_type)) return 1u;
    }
  }
  return 0u;
}

static uint32_t host_fn_return_has_meta(void *raw, uint32_t fn_id, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) return 0;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  return alias_has_meta(c->ast, fn->return_alias, tag_type) ? 1u : 0u;
}

static uint32_t host_param_has_meta(void *raw, uint32_t fn_id, uint32_t param_idx, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (fn_id >= c->ast->function_count) return 0;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  if (param_idx >= fn->param_count) return 0;
  const DynAstParam *p = &c->ast->params[fn->param_start + param_idx];
  if (meta_range_has(c->ast, p->meta_start, p->meta_count, tag_type)) return 1u;
  if (alias_has_meta(c->ast, p->source_alias, tag_type)) return 1u;
  return 0u;
}

static uint32_t find_param_index_for_local(const DynAstProgram *a, uint32_t local_id) {
  if (local_id >= a->local_count) return UINT32_MAX;
  uint32_t fid = a->locals[local_id].owner_function;
  if (fid >= a->function_count) return UINT32_MAX;
  const DynAstFn *fn = &a->functions[fid];
  for (uint32_t p = 0; p < fn->param_count; ++p) {
    uint32_t pidx = fn->param_start + p;
    if (a->params[pidx].local_id == local_id) return pidx;
  }
  return UINT32_MAX;
}

static uint32_t host_local_has_meta(void *raw, uint32_t local_id, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (local_id >= c->ast->local_count) return 0;
  if (alias_has_meta(c->ast, c->ast->locals[local_id].source_alias, tag_type)) return 1u;
  uint32_t pidx = find_param_index_for_local(c->ast, local_id);
  if (pidx != UINT32_MAX) {
    const DynAstParam *p = &c->ast->params[pidx];
    if (meta_range_has(c->ast, p->meta_start, p->meta_count, tag_type)) return 1u;
    if (alias_has_meta(c->ast, p->source_alias, tag_type)) return 1u;
  }
  return 0u;
}

static uint32_t host_type_has_meta(void *raw, uint32_t tid, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (dyn_type_is_struct(tid)) {
    uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
    if (sid < c->ast->struct_count)
      return meta_range_has(c->ast, c->ast->structs[sid].meta_start, c->ast->structs[sid].meta_count, tag_type) ? 1u : 0u;
  } else if (dyn_type_is_enum(tid)) {
    uint32_t eid = tid - DYN_TYPE_ENUM_BASE;
    if (eid < c->ast->enum_count)
      return meta_range_has(c->ast, c->ast->enums[eid].meta_start, c->ast->enums[eid].meta_count, tag_type) ? 1u : 0u;
  }
  return 0u;
}

static uint32_t host_field_has_meta(void *raw, uint32_t tid, uint32_t field_idx, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (dyn_type_is_pointer(tid)) {
    uint32_t pid = tid - DYN_TYPE_POINTER_BASE;
    if (pid < c->ast->pointer_count) tid = c->ast->pointers[pid].pointee;
  }
  if (!dyn_type_is_struct(tid)) return 0;
  uint32_t sid = tid - DYN_TYPE_STRUCT_BASE;
  if (sid >= c->ast->struct_count) return 0;
  const DynAstStruct *st = &c->ast->structs[sid];
  if (field_idx >= st->field_count) return 0;
  const DynAstField *f = &c->ast->fields[st->field_start + field_idx];
  if (meta_range_has(c->ast, f->meta_start, f->meta_count, tag_type)) return 1u;
  if (alias_has_meta(c->ast, f->source_alias, tag_type)) return 1u;
  return 0u;
}

static bool eval_const_int_expr(const DynAstProgram *a, DynExprId eid, int64_t *out) {
  if (eid == DYN_NO_EXPR || eid >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[eid];
  if (e->kind == DYN_EXPR_INT) { *out = (int64_t)e->integer; return true; }
  if (e->kind == DYN_EXPR_BOOL) { *out = e->boolean ? 1 : 0; return true; }
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST)
    return eval_const_int_expr(a, e->left, out);
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NEG) {
    int64_t v = 0;
    if (!eval_const_int_expr(a, e->left, &v)) return false;
    *out = -v;
    return true;
  }
  return false;
}

static uint32_t read_meta_int_field_at(const DynAstProgram *a, uint32_t midx,
                                       uint32_t field_idx, int64_t *out_val) {
  if (midx == UINT32_MAX) return 0u;
  const DynAstMeta *m = &a->metas[midx];
  if (m->value == DYN_NO_EXPR || m->value >= a->expression_count) return 0u;
  const DynAstExpr *e = &a->expressions[m->value];
  if (e->kind != DYN_EXPR_STRUCT) return 0u;
  for (uint32_t k = 0; k < e->item_count; ++k) {
    const DynAstItem *it = &a->items[e->item_start + k];
    if (it->field_index == field_idx) {
      int64_t val = 0;
      if (eval_const_int_expr(a, it->expression, &val)) {
        if (out_val) *out_val = val;
        return 1u;
      }
      return 0u;
    }
  }
  if (out_val) *out_val = 0;
  return 1u;
}

static bool resolve_nested_alias_target(const DynAstProgram *a, uint32_t target_kind,
                                        uint32_t id, uint32_t sub_idx,
                                        uint8_t *out_ak, uint32_t *out_aid) {
  switch (target_kind) {
  case DYN_CHK_META_PARAM:
    if (id < a->function_count && sub_idx < a->functions[id].param_count) {
      *out_ak = 0;
      *out_aid = a->functions[id].param_start + sub_idx;
      return true;
    }
    return false;
  case DYN_CHK_META_FIELD:
    if (dyn_type_is_pointer(id)) {
      uint32_t pid = id - DYN_TYPE_POINTER_BASE;
      if (pid < a->pointer_count) id = a->pointers[pid].pointee;
    }
    if (dyn_type_is_struct(id)) {
      uint32_t sid = id - DYN_TYPE_STRUCT_BASE;
      if (sid < a->struct_count && sub_idx < a->structs[sid].field_count) {
        *out_ak = 1;
        *out_aid = a->structs[sid].field_start + sub_idx;
        return true;
      }
    }
    return false;
  case DYN_CHK_META_RETURN:
    if (id < a->function_count) {
      *out_ak = 2;
      *out_aid = id;
      return true;
    }
    return false;
  case DYN_CHK_META_LOCAL:
    if (id < a->local_count) {
      *out_ak = 3;
      *out_aid = id;
      return true;
    }
    return false;
  default:
    return false;
  }
}

static uint32_t find_nested_alias_meta(const CheckerRunCtx *c, uint8_t ak, uint32_t aid,
                                       uint32_t arg_idx_filter, uint32_t tag_type) {
  const DynAstProgram *a = c->ast;
  if (a->type_arg_alias_count == 0) return UINT32_MAX;
  ensure_tag_index(c->index);
  if (!c->index || !c->index->sorted_alias_count) return UINT32_MAX;
  for (size_t k = tag_index_alias_lower_bound(c->index, ak, aid);
       k < c->index->sorted_alias_count; ++k) {
    const struct DynAstTypeArgAlias *e = &c->index->sorted_aliases[k];
    if (e->target_kind != ak || e->target_id != aid) break;
    if (arg_idx_filter != UINT32_MAX && e->arg_idx != arg_idx_filter) continue;
    if (e->alias_id && e->alias_id - 1 < a->alias_count) {
      const DynAstAlias *al = &a->aliases[e->alias_id - 1];
      uint32_t midx = meta_range_find(a, al->meta_start, al->meta_count, tag_type);
      if (midx != UINT32_MAX) return midx;
    }
  }
  return UINT32_MAX;
}

static uint32_t host_meta_int_field(void *raw, uint32_t target_kind, uint32_t id, uint32_t sub_idx,
                                    uint32_t tag_type, uint32_t field_idx, int64_t *out_val) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  const DynAstProgram *a = c->ast;
  uint32_t midx = UINT32_MAX;
  switch (target_kind) {
  case DYN_CHK_META_FN:
    if (id < a->function_count)
      midx = meta_range_find(a, a->functions[id].meta_start, a->functions[id].meta_count, tag_type);
    break;
  case DYN_CHK_META_PARAM:
    if (id < a->function_count && sub_idx < a->functions[id].param_count) {
      const DynAstParam *p = &a->params[a->functions[id].param_start + sub_idx];
      midx = meta_range_find(a, p->meta_start, p->meta_count, tag_type);
      if (midx == UINT32_MAX && p->source_alias && p->source_alias - 1 < a->alias_count) {
        const DynAstAlias *al = &a->aliases[p->source_alias - 1];
        midx = meta_range_find(a, al->meta_start, al->meta_count, tag_type);
      }
    }
    break;
  case DYN_CHK_META_RETURN:
    if (id < a->function_count && a->functions[id].return_alias &&
        a->functions[id].return_alias - 1 < a->alias_count) {
      const DynAstAlias *al = &a->aliases[a->functions[id].return_alias - 1];
      midx = meta_range_find(a, al->meta_start, al->meta_count, tag_type);
    }
    break;
  case DYN_CHK_META_LOCAL:
    if (id < a->local_count) {
      if (a->locals[id].source_alias && a->locals[id].source_alias - 1 < a->alias_count) {
        const DynAstAlias *al = &a->aliases[a->locals[id].source_alias - 1];
        midx = meta_range_find(a, al->meta_start, al->meta_count, tag_type);
      }
      if (midx == UINT32_MAX) {
        uint32_t pidx = find_param_index_for_local(a, id);
        if (pidx != UINT32_MAX) {
          const DynAstParam *p = &a->params[pidx];
          midx = meta_range_find(a, p->meta_start, p->meta_count, tag_type);
          if (midx == UINT32_MAX && p->source_alias && p->source_alias - 1 < a->alias_count) {
            const DynAstAlias *al = &a->aliases[p->source_alias - 1];
            midx = meta_range_find(a, al->meta_start, al->meta_count, tag_type);
          }
        }
      }
    }
    break;
  case DYN_CHK_META_TYPE:
    if (dyn_type_is_struct(id)) {
      uint32_t sid = id - DYN_TYPE_STRUCT_BASE;
      if (sid < a->struct_count)
        midx = meta_range_find(a, a->structs[sid].meta_start, a->structs[sid].meta_count, tag_type);
    } else if (dyn_type_is_enum(id)) {
      uint32_t eid = id - DYN_TYPE_ENUM_BASE;
      if (eid < a->enum_count)
        midx = meta_range_find(a, a->enums[eid].meta_start, a->enums[eid].meta_count, tag_type);
    }
    break;
  case DYN_CHK_META_FIELD:
    if (dyn_type_is_pointer(id)) {
      uint32_t pid = id - DYN_TYPE_POINTER_BASE;
      if (pid < a->pointer_count) id = a->pointers[pid].pointee;
    }
    if (dyn_type_is_struct(id)) {
      uint32_t sid = id - DYN_TYPE_STRUCT_BASE;
      if (sid < a->struct_count && sub_idx < a->structs[sid].field_count) {
        const DynAstField *f = &a->fields[a->structs[sid].field_start + sub_idx];
        midx = meta_range_find(a, f->meta_start, f->meta_count, tag_type);
        if (midx == UINT32_MAX && f->source_alias && f->source_alias - 1 < a->alias_count) {
          const DynAstAlias *al = &a->aliases[f->source_alias - 1];
          midx = meta_range_find(a, al->meta_start, al->meta_count, tag_type);
        }
      }
    }
    break;
  default:
    break;
  }
  return read_meta_int_field_at(a, midx, field_idx, out_val);
}

static void resolve_target_meta_ranges(const DynAstProgram *a, uint32_t target_kind,
                                       uint32_t id, uint32_t sub_idx,
                                       uint32_t *s1, uint32_t *c1, uint32_t *s2, uint32_t *c2) {
  *s1 = *c1 = *s2 = *c2 = 0u;
  switch (target_kind) {
  case DYN_CHK_META_FN:
    if (id < a->function_count) {
      *s1 = a->functions[id].meta_start; *c1 = a->functions[id].meta_count;
    }
    break;
  case DYN_CHK_META_PARAM:
    if (id < a->function_count && sub_idx < a->functions[id].param_count) {
      const DynAstParam *p = &a->params[a->functions[id].param_start + sub_idx];
      *s1 = p->meta_start; *c1 = p->meta_count;
      if (p->source_alias && p->source_alias - 1 < a->alias_count) {
        const DynAstAlias *al = &a->aliases[p->source_alias - 1];
        *s2 = al->meta_start; *c2 = al->meta_count;
      }
    }
    break;
  case DYN_CHK_META_RETURN:
    if (id < a->function_count && a->functions[id].return_alias &&
        a->functions[id].return_alias - 1 < a->alias_count) {
      const DynAstAlias *al = &a->aliases[a->functions[id].return_alias - 1];
      *s1 = al->meta_start; *c1 = al->meta_count;
    }
    break;
  case DYN_CHK_META_LOCAL:
    if (id < a->local_count) {
      if (a->locals[id].source_alias && a->locals[id].source_alias - 1 < a->alias_count) {
        const DynAstAlias *al = &a->aliases[a->locals[id].source_alias - 1];
        *s1 = al->meta_start; *c1 = al->meta_count;
      }
      uint32_t pidx = find_param_index_for_local(a, id);
      if (pidx != UINT32_MAX) {
        const DynAstParam *p = &a->params[pidx];
        *s2 = p->meta_start; *c2 = p->meta_count;
      }
    }
    break;
  case DYN_CHK_META_TYPE:
    if (dyn_type_is_struct(id)) {
      uint32_t sid = id - DYN_TYPE_STRUCT_BASE;
      if (sid < a->struct_count) { *s1 = a->structs[sid].meta_start; *c1 = a->structs[sid].meta_count; }
    } else if (dyn_type_is_enum(id)) {
      uint32_t eid = id - DYN_TYPE_ENUM_BASE;
      if (eid < a->enum_count) { *s1 = a->enums[eid].meta_start; *c1 = a->enums[eid].meta_count; }
    }
    break;
  case DYN_CHK_META_FIELD:
    if (dyn_type_is_pointer(id)) {
      uint32_t pid = id - DYN_TYPE_POINTER_BASE;
      if (pid < a->pointer_count) id = a->pointers[pid].pointee;
    }
    if (dyn_type_is_struct(id)) {
      uint32_t sid = id - DYN_TYPE_STRUCT_BASE;
      if (sid < a->struct_count && sub_idx < a->structs[sid].field_count) {
        const DynAstField *f = &a->fields[a->structs[sid].field_start + sub_idx];
        *s1 = f->meta_start; *c1 = f->meta_count;
        if (f->source_alias && f->source_alias - 1 < a->alias_count) {
          const DynAstAlias *al = &a->aliases[f->source_alias - 1];
          *s2 = al->meta_start; *c2 = al->meta_count;
        }
      }
    }
    break;
  default:
    break;
  }
}

static uint32_t host_meta_count_of(void *raw, uint32_t target_kind, uint32_t id, uint32_t sub_idx,
                                   uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  uint32_t s1, c1, s2, c2;
  resolve_target_meta_ranges(c->ast, target_kind, id, sub_idx, &s1, &c1, &s2, &c2);
  return meta_range_count(c->ast, s1, c1, tag_type) + meta_range_count(c->ast, s2, c2, tag_type);
}

static bool eval_const_str_expr(const DynAstProgram *a, DynExprId eid, const uint8_t **out_ptr, size_t *out_len) {
  if (eid == DYN_NO_EXPR || eid >= a->expression_count) return false;
  const DynAstExpr *e = &a->expressions[eid];
  if (e->kind == DYN_EXPR_STRING && e->integer < a->string_count) {
    const DynAstString *st = &a->strings[e->integer];
    *out_ptr = st->data;
    *out_len = st->length;
    return true;
  }
  if (e->kind == DYN_EXPR_CONVERT || e->kind == DYN_EXPR_CAST)
    return eval_const_str_expr(a, e->left, out_ptr, out_len);
  return false;
}

static uint32_t host_meta_str_field_nth(void *raw, uint32_t target_kind, uint32_t id, uint32_t sub_idx,
                                        uint32_t tag_type, uint32_t nth, uint32_t field_idx,
                                        uint8_t *buf, size_t cap) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  const DynAstProgram *a = c->ast;
  uint32_t s1, c1, s2, c2;
  resolve_target_meta_ranges(a, target_kind, id, sub_idx, &s1, &c1, &s2, &c2);
  uint32_t n1 = meta_range_count(a, s1, c1, tag_type);
  uint32_t midx = nth < n1 ? meta_range_find_nth(a, s1, c1, tag_type, nth)
                           : meta_range_find_nth(a, s2, c2, tag_type, nth - n1);
  if (midx == UINT32_MAX) return UINT32_MAX;
  const DynAstMeta *m = &a->metas[midx];
  if (m->value == DYN_NO_EXPR || m->value >= a->expression_count) return UINT32_MAX;
  const DynAstExpr *e = &a->expressions[m->value];
  if (e->kind != DYN_EXPR_STRUCT) return UINT32_MAX;
  for (uint32_t k = 0; k < e->item_count; ++k) {
    const DynAstItem *it = &a->items[e->item_start + k];
    if (it->field_index == field_idx) {
      const uint8_t *ptr = NULL;
      size_t len = 0;
      if (!eval_const_str_expr(a, it->expression, &ptr, &len)) return UINT32_MAX;
      if (buf && cap > 0) {
        size_t copy = len < cap ? len : cap;
        if (copy > 0) memcpy(buf, ptr, copy);
      }
      return (uint32_t)len;
    }
  }
  return 0u;
}

static uint32_t host_type_arg_alias_has_meta(void *raw, uint32_t target_kind, uint32_t id,
                                             uint32_t sub_idx, uint32_t arg_idx, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c->ast || c->ast->type_arg_alias_count == 0 || tag_type == DYN_TYPE_ERROR) return 0u;
  ensure_tag_index(c->index);
  if (!c->index || !c->index->sorted_alias_count) return 0u;
  uint8_t ak = 255;
  uint32_t aid = UINT32_MAX;
  if (!resolve_nested_alias_target(c->ast, target_kind, id, sub_idx, &ak, &aid)) return 0u;
  if (find_nested_alias_meta(c, ak, aid, arg_idx, tag_type) != UINT32_MAX) return 1u;
  if (target_kind == DYN_CHK_META_LOCAL) {
    uint32_t pidx = find_param_index_for_local(c->ast, id);
    if (pidx != UINT32_MAX && find_nested_alias_meta(c, 0, pidx, arg_idx, tag_type) != UINT32_MAX)
      return 1u;
  }
  return 0u;
}

static uint32_t host_target_has_nested_meta(void *raw, uint32_t target_kind, uint32_t id,
                                            uint32_t sub_idx, uint32_t tag_type) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (tag_type == DYN_TYPE_ERROR) return 0u;
  switch (target_kind) {
  case DYN_CHK_META_PARAM:
    if (host_param_has_meta(raw, id, sub_idx, tag_type)) return 1u;
    break;
  case DYN_CHK_META_RETURN:
    if (host_fn_return_has_meta(raw, id, tag_type)) return 1u;
    break;
  case DYN_CHK_META_LOCAL:
    if (host_local_has_meta(raw, id, tag_type)) return 1u;
    break;
  case DYN_CHK_META_FIELD:
    if (host_field_has_meta(raw, id, sub_idx, tag_type)) return 1u;
    break;
  default:
    break;
  }
  uint8_t ak = 255;
  uint32_t aid = UINT32_MAX;
  if (!resolve_nested_alias_target(c->ast, target_kind, id, sub_idx, &ak, &aid)) return 0u;
  if (find_nested_alias_meta(c, ak, aid, UINT32_MAX, tag_type) != UINT32_MAX) return 1u;
  if (target_kind == DYN_CHK_META_LOCAL) {
    uint32_t pidx = find_param_index_for_local(c->ast, id);
    if (pidx != UINT32_MAX && find_nested_alias_meta(c, 0, pidx, UINT32_MAX, tag_type) != UINT32_MAX)
      return 1u;
  }
  return 0u;
}

static uint32_t host_nested_meta_int_field(void *raw, uint32_t target_kind, uint32_t id,
                                           uint32_t sub_idx, uint32_t tag_type,
                                           uint32_t field_idx, int64_t *out_val) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c->ast || c->ast->type_arg_alias_count == 0 || tag_type == DYN_TYPE_ERROR) return 0u;
  ensure_tag_index(c->index);
  if (!c->index || !c->index->sorted_alias_count) return 0u;
  uint8_t ak = 255;
  uint32_t aid = UINT32_MAX;
  if (!resolve_nested_alias_target(c->ast, target_kind, id, sub_idx, &ak, &aid)) return 0u;
  uint32_t midx = find_nested_alias_meta(c, ak, aid, UINT32_MAX, tag_type);
  if (midx == UINT32_MAX && target_kind == DYN_CHK_META_LOCAL) {
    uint32_t pidx = find_param_index_for_local(c->ast, id);
    if (pidx != UINT32_MAX) midx = find_nested_alias_meta(c, 0, pidx, UINT32_MAX, tag_type);
  }
  return read_meta_int_field_at(c->ast, midx, field_idx, out_val);
}

static uint32_t host_span_eq(void *raw, DynChkSpan span, const uint8_t *text, size_t len) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  return span_matches_bytes(c->src, (DynSpan){span.start, span.end}, text, len) ? 1u : 0u;
}

static uint32_t host_span_text(void *raw, DynChkSpan span, uint8_t *buf, size_t cap) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!buf || cap == 0 || !c->src || !c->src->text) return 0u;
  if (span.start > span.end || span.end > c->src->length) return 0u;
  size_t n = span.end - span.start;
  if (n > cap) n = cap;
  if (n > 0) memcpy(buf, c->src->text + span.start, n);
  return (uint32_t)n;
}

static uint32_t host_span_strip_name(void *raw, DynChkSpan span, uint8_t *buf, size_t cap) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!buf || cap == 0 || !c->src || !c->src->text) return 0u;
  if (span.start > span.end || span.end > c->src->length) return 0u;
  const char *name = c->src->text + span.start;
  size_t len = span.end - span.start;
  size_t pref = dyn_module_prefix_length(name, len);
  if (pref > 0 && pref < len) {
    name += pref;
    len -= pref;
  } else if (len > 5 && !memcmp(name, "dyn_m", 5)) {
    const char *us = memchr(name + 5, '_', len - 5);
    if (us && (size_t)(us + 1 - name) < len) {
      len -= (size_t)(us + 1 - name);
      name = us + 1;
    }
  }
  if (len > cap) len = cap;
  if (len > 0) memcpy(buf, name, len);
  return (uint32_t)len;
}

static uint32_t host_span_flags(void *raw, DynChkSpan span) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c->src) return 0u;
  uint32_t flags = 0;
  if (dyn_source_span_is_raw(c->src, span.start, span.end)) flags |= 1u << 0;
  if (sema_vet_span_no_race_check(c->src, (DynSpan){span.start, span.end})) flags |= 1u << 1;
  if (span_byte_in_library(c->index, c->src, span.start)) flags |= 1u << 2;
  if (dyn_reflection_prelude_span((DynSpan){span.start, span.end}, c->src)) flags |= 1u << 3;
  return flags;
}

static uint32_t host_host_flags(void *raw) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  uint32_t flags = 0;
  if (c->src && c->src->context.vet) flags |= 1u << 0;
  if (c->src && c->src->context.vet_raw) flags |= 1u << 1;
  if (c->ast && c->ast->has_user_take) flags |= 1u << 2;
  if (c->ast && c->ast->has_user_nocopy_local) flags |= 1u << 3;
  if (c->ast && c->ast->has_os_thread_fn) flags |= 1u << 4;
  if (c->ast && c->ast->has_regions_or_ties) flags |= 1u << 5;
  return flags;
}

static uint32_t host_emit_error(void *raw, DynChkSpan span, const uint8_t *msg, size_t len) {
  return ctx_push_group((CheckerRunCtx *)raw, 0, span, msg, len);
}

static uint32_t host_emit_warn(void *raw, DynChkSpan span, const uint8_t *msg, size_t len) {
  return ctx_push_group((CheckerRunCtx *)raw, 1, span, msg, len);
}

static void host_emit_note(void *raw, DynChkSpan span, const uint8_t *msg, size_t len) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c || !msg) return;
  pthread_mutex_lock(&c->diag_mu);
  if (c->group_count > 0)
    ctx_group_add_note_locked(c, (uint32_t)(c->group_count - 1), span, msg, len);
  else
    (void)ctx_push_group_locked(c, 2, span, msg, len);
  pthread_mutex_unlock(&c->diag_mu);
}

static void host_emit_diag_note(void *raw, uint32_t diag_id, DynChkSpan span, const uint8_t *msg, size_t len) {
  ctx_group_add_note((CheckerRunCtx *)raw, diag_id, span, msg, len);
}

static void host_emit_diag_fix(void *raw, uint32_t diag_id, DynChkSpan span,
                               const uint8_t *repl, size_t repl_len, uint32_t certain) {
  ctx_group_set_fix((CheckerRunCtx *)raw, diag_id, span, repl, repl_len, certain != 0);
}

static bool allow_entry_has_cap(const DynDepAllow *a, const uint8_t *cap_ptr, size_t cap_len) {
  if (!a || !a->has_allow || !cap_ptr || cap_len == 0) return false;
  if (cap_len == 2 && !memcmp(cap_ptr, "fs", 2)) return (a->allow_mask & DYN_CAP_FS) != 0;
  if (cap_len == 3 && !memcmp(cap_ptr, "net", 3)) return (a->allow_mask & DYN_CAP_NET) != 0;
  if (cap_len == 7 && !memcmp(cap_ptr, "process", 7)) return (a->allow_mask & DYN_CAP_PROCESS) != 0;
  if (cap_len == 3 && !memcmp(cap_ptr, "env", 3)) return (a->allow_mask & DYN_CAP_ENV) != 0;
  if (cap_len == 3 && !memcmp(cap_ptr, "ffi", 3)) return (a->allow_mask & DYN_CAP_FFI) != 0;
  if (cap_len == 3 && !memcmp(cap_ptr, "raw", 3)) return (a->allow_mask & DYN_CAP_RAW) != 0;
  if (cap_len == 5 && !memcmp(cap_ptr, "check", 5)) return (a->allow_mask & DYN_CAP_CHECK) != 0;
  for (size_t i = 0; i < a->custom_allow_count; ++i) {
    if (a->custom_allows[i] && strlen(a->custom_allows[i]) == cap_len &&
        memcmp(a->custom_allows[i], cap_ptr, cap_len) == 0)
      return true;
  }
  return false;
}

static uint32_t host_fn_module_path(void *raw, uint32_t fn_id, uint8_t *buf, size_t cap) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c || !c->ast || !c->src || fn_id >= c->ast->function_count) return 0;
  const DynAstFn *fn = &c->ast->functions[fn_id];
  const char *sp = NULL;
  if (c->src->modules.count > 0) {
    uint32_t mid = dyn_source_module_at(c->src, fn->span.start_byte);
    if (mid < c->src->modules.count)
      sp = c->src->modules.modules[mid].symbol_path;
    if (!sp) {
      for (size_t i = 0; i < c->src->modules.count; ++i) {
        if (c->src->modules.modules[i].owner_hash == fn->module_owner) {
          sp = c->src->modules.modules[i].symbol_path;
          break;
        }
      }
    }
  }
  if (!sp || !sp[0]) return 0;
  if (sp[0] == '.' && sp[1] == '/' && sp[2] != '\0') sp += 2;
  size_t len = strlen(sp);
  size_t n = len < cap ? len : cap;
  if (n > 0 && buf) memcpy(buf, sp, n);
  return (uint32_t)n;
}

static uint32_t host_dep_has_allow(void *raw, const uint8_t *dep_ptr, size_t dep_len,
                                   const uint8_t *cap_ptr, size_t cap_len) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c || !c->policy || !dep_ptr || !dep_len || !cap_ptr || !cap_len) return 0;
  for (size_t i = 0; i < c->policy->dep_count; ++i) {
    const DynDepAllow *a = &c->policy->deps[i];
    if (a->name && strlen(a->name) == dep_len && memcmp(a->name, dep_ptr, dep_len) == 0)
      return allow_entry_has_cap(a, cap_ptr, cap_len) ? 1u : 0u;
  }
  return 0;
}

static uint32_t host_module_has_allow(void *raw, const uint8_t *mod_ptr, size_t mod_len,
                                      const uint8_t *cap_ptr, size_t cap_len) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c || !c->policy || !mod_ptr || !mod_len || !cap_ptr || !cap_len) return 0;
  /* Strip leading "./" if caller passed a relative path. */
  while (mod_len >= 2 && mod_ptr[0] == '.' && mod_ptr[1] == '/') {
    mod_ptr += 2;
    mod_len -= 2;
  }
  for (size_t i = 0; i < c->policy->module_count; ++i) {
    const DynDepAllow *a = &c->policy->modules[i];
    if (!a->name) continue;
    const char *an = a->name;
    while (an[0] == '.' && an[1] == '/') an += 2;
    size_t alen = strlen(an);
    bool match = (alen == mod_len && memcmp(an, mod_ptr, alen) == 0) ||
                 (alen < mod_len && memcmp(an, mod_ptr, alen) == 0 && mod_ptr[alen] == '/');
    if (match && allow_entry_has_cap(a, cap_ptr, cap_len))
      return 1u;
  }
  /* Convenience: for "deps/<name>" or "deps/<name>/...", also consult `dependencies`. */
  if (mod_len > 5 && memcmp(mod_ptr, "deps/", 5) == 0) {
    const uint8_t *rest = mod_ptr + 5;
    size_t rlen = mod_len - 5;
    const uint8_t *slash = memchr(rest, '/', rlen);
    size_t dlen = slash ? (size_t)(slash - rest) : rlen;
    return host_dep_has_allow(raw, rest, dlen, cap_ptr, cap_len);
  }
  return 0;
}

/* ============================================================================
 * Lazy parallel-built flat read-only node views & host_parallel_for (ABI v12)
 * ========================================================================== */

static const DynCheckerHost DYN_CHECKER_VTABLE;

typedef struct {
  const DynAstProgram *ast;
  const DynSource *src;
  CheckerTagIndex *idx;
  void *out;
  size_t count;
} ViewBuildArgs;

static void build_local_view_worker(void *raw, unsigned id, unsigned total) {
  ViewBuildArgs *a = (ViewBuildArgs *)raw;
  size_t start = (a->count * id) / total;
  size_t end = (a->count * (id + 1)) / total;
  DynChkLocalInfo *out = (DynChkLocalInfo *)a->out;
  for (size_t i = start; i < end; ++i)
    fill_local_info(&a->ast->locals[i], &out[i]);
}

static void build_stmt_view_worker(void *raw, unsigned id, unsigned total) {
  ViewBuildArgs *a = (ViewBuildArgs *)raw;
  size_t start = (a->count * id) / total;
  size_t end = (a->count * (id + 1)) / total;
  DynChkStmtInfo *out = (DynChkStmtInfo *)a->out;
  for (size_t i = start; i < end; ++i)
    fill_stmt_info(&a->ast->statements[i], &out[i]);
}

static void build_expr_view_worker(void *raw, unsigned id, unsigned total) {
  ViewBuildArgs *a = (ViewBuildArgs *)raw;
  size_t start = (a->count * id) / total;
  size_t end = (a->count * (id + 1)) / total;
  DynChkExprInfo *out = (DynChkExprInfo *)a->out;
  for (size_t i = start; i < end; ++i)
    fill_expr_info(a->ast, &a->ast->expressions[i], &out[i]);
}

static void build_item_exprs_worker(void *raw, unsigned id, unsigned total) {
  ViewBuildArgs *a = (ViewBuildArgs *)raw;
  size_t start = (a->count * id) / total;
  size_t end = (a->count * (id + 1)) / total;
  uint32_t *out = (uint32_t *)a->out;
  for (size_t i = start; i < end; ++i)
    out[i] = a->ast->items[i].expression;
}

static void host_fn_view(void *raw, DynChkFnSlice *out) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  out->ptr = NULL;
  out->len = 0;
  if (!c || !c->ast || !c->index || c->ast->function_count == 0) return;
  CheckerTagIndex *idx = c->index;
  if (!__atomic_load_n(&idx->fn_view_built, __ATOMIC_ACQUIRE)) {
    ensure_map_in_lib(idx);
    pthread_mutex_lock(&idx->mu);
    if (!idx->fn_view_built) {
      size_t n = c->ast->function_count;
      DynChkFnInfo *buf = malloc(n * sizeof(*buf));
      if (buf) {
        for (size_t i = 0; i < n; ++i)
          fill_fn_info(&c->ast->functions[i], idx, c->src, &buf[i]);
        idx->fn_view = buf;
      }
      __atomic_store_n(&idx->fn_view_built, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&idx->mu);
  }
  if (idx->fn_view) {
    out->ptr = idx->fn_view;
    out->len = c->ast->function_count;
  }
}

static void host_local_view(void *raw, DynChkLocalSlice *out) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  out->ptr = NULL;
  out->len = 0;
  if (!c || !c->ast || !c->index || c->ast->local_count == 0) return;
  CheckerTagIndex *idx = c->index;
  if (!__atomic_load_n(&idx->local_view_built, __ATOMIC_ACQUIRE)) {
    pthread_mutex_lock(&idx->mu);
    if (!idx->local_view_built) {
      size_t n = c->ast->local_count;
      DynChkLocalInfo *buf = malloc(n * sizeof(*buf));
      if (buf) {
        ViewBuildArgs args = {.ast = c->ast, .out = buf, .count = n};
        unsigned workers = n >= 8192 ? dyn_pool_online() : 1u;
        if (workers > 1u) dyn_pool_run(build_local_view_worker, &args, workers);
        else build_local_view_worker(&args, 0u, 1u);
        idx->local_view = buf;
      }
      __atomic_store_n(&idx->local_view_built, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&idx->mu);
  }
  if (idx->local_view) {
    out->ptr = idx->local_view;
    out->len = c->ast->local_count;
  }
}

static void host_stmt_view(void *raw, DynChkStmtSlice *out) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  out->ptr = NULL;
  out->len = 0;
  if (!c || !c->ast || !c->index || c->ast->statement_count == 0) return;
  CheckerTagIndex *idx = c->index;
  if (!__atomic_load_n(&idx->stmt_view_built, __ATOMIC_ACQUIRE)) {
    pthread_mutex_lock(&idx->mu);
    if (!idx->stmt_view_built) {
      size_t n = c->ast->statement_count;
      DynChkStmtInfo *buf = malloc(n * sizeof(*buf));
      if (buf) {
        ViewBuildArgs args = {.ast = c->ast, .out = buf, .count = n};
        unsigned workers = n >= 4096 ? dyn_pool_online() : 1u;
        if (workers > 1u) dyn_pool_run(build_stmt_view_worker, &args, workers);
        else build_stmt_view_worker(&args, 0u, 1u);
        idx->stmt_view = buf;
      }
      __atomic_store_n(&idx->stmt_view_built, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&idx->mu);
  }
  if (idx->stmt_view) {
    out->ptr = idx->stmt_view;
    out->len = c->ast->statement_count;
  }
}

static void host_expr_view(void *raw, DynChkExprSlice *out) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  out->ptr = NULL;
  out->len = 0;
  if (!c || !c->ast || !c->index || c->ast->expression_count == 0) return;
  CheckerTagIndex *idx = c->index;
  if (!__atomic_load_n(&idx->expr_view_built, __ATOMIC_ACQUIRE)) {
    pthread_mutex_lock(&idx->mu);
    if (!idx->expr_view_built) {
      size_t n = c->ast->expression_count;
      DynChkExprInfo *buf = malloc(n * sizeof(*buf));
      if (buf) {
        ViewBuildArgs args = {.ast = c->ast, .out = buf, .count = n};
        unsigned workers = n >= 4096 ? dyn_pool_online() : 1u;
        if (workers > 1u) dyn_pool_run(build_expr_view_worker, &args, workers);
        else build_expr_view_worker(&args, 0u, 1u);
        idx->expr_view = buf;
      }
      __atomic_store_n(&idx->expr_view_built, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&idx->mu);
  }
  if (idx->expr_view) {
    out->ptr = idx->expr_view;
    out->len = c->ast->expression_count;
  }
}

static void host_children_view(void *raw, DynChkU32Slice *out) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c || !c->ast || !c->ast->children || c->ast->child_count == 0) {
    out->ptr = NULL;
    out->len = 0;
    return;
  }
  out->ptr = c->ast->children;
  out->len = c->ast->child_count;
}

static void host_item_exprs_view(void *raw, DynChkU32Slice *out) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  out->ptr = NULL;
  out->len = 0;
  if (!c || !c->ast || !c->index || c->ast->item_count == 0) return;
  CheckerTagIndex *idx = c->index;
  if (!__atomic_load_n(&idx->item_exprs_built, __ATOMIC_ACQUIRE)) {
    pthread_mutex_lock(&idx->mu);
    if (!idx->item_exprs_built) {
      size_t n = c->ast->item_count;
      uint32_t *buf = malloc(n * sizeof(*buf));
      if (buf) {
        ViewBuildArgs args = {.ast = c->ast, .out = buf, .count = n};
        unsigned workers = n >= 8192 ? dyn_pool_online() : 1u;
        if (workers > 1u) dyn_pool_run(build_item_exprs_worker, &args, workers);
        else build_item_exprs_worker(&args, 0u, 1u);
        idx->item_exprs = buf;
      }
      __atomic_store_n(&idx->item_exprs_built, 1, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&idx->mu);
  }
  if (idx->item_exprs) {
    out->ptr = idx->item_exprs;
    out->len = c->ast->item_count;
  }
}

typedef struct {
  CheckerRunCtx *ctx;
  void *user_data;
  DynCheckerParallelWorkerFn worker;
  uint32_t count;
  uint32_t chunk;
  uint32_t next;
} CheckerPForArgs;

static void checker_pfor_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  CheckerPForArgs *a = (CheckerPForArgs *)raw;
  DynCheckerCtxArg arg = {.host = &DYN_CHECKER_VTABLE, .raw = a->ctx};
  for (;;) {
    uint32_t start = __atomic_fetch_add(&a->next, a->chunk, __ATOMIC_RELAXED);
    if (start >= a->count) break;
    uint32_t end = start + a->chunk;
    if (end > a->count) end = a->count;
    a->worker(&arg, a->user_data, start, end);
  }
}

static void host_parallel_for(void *raw, uint32_t count, void *user_data,
                              DynCheckerParallelWorkerFn worker) {
  CheckerRunCtx *c = (CheckerRunCtx *)raw;
  if (!c || !worker || count == 0) return;
  unsigned workers = count >= 64u ? dyn_pool_online() : 1u;
  if (workers <= 1u) {
    DynCheckerCtxArg arg = {.host = &DYN_CHECKER_VTABLE, .raw = c};
    worker(&arg, user_data, 0u, count);
    return;
  }
  uint32_t chunk = count / (workers * 8u);
  if (chunk < 16u) chunk = 16u;
  if (chunk > 256u) chunk = 256u;
  CheckerPForArgs pargs = {
    .ctx = c, .user_data = user_data, .worker = worker,
    .count = count, .chunk = chunk, .next = 0u,
  };
  dyn_pool_run(checker_pfor_worker, &pargs, workers);
}

static const DynCheckerHost DYN_CHECKER_VTABLE = {
  .abi_version                  = DYN_CHECKER_ABI_VERSION,
  .resolve_tag                  = host_resolve_tag,
  .resolve_tag_in               = host_resolve_tag_in,
  .tagged_fn_count              = host_tagged_fn_count,
  .tagged_fn                    = host_tagged_fn,
  .tagged_type_count            = host_tagged_type_count,
  .tagged_type                  = host_tagged_type,
  .tagged_fn_instance_count     = host_tagged_fn_instance_count,
  .tagged_fn_instance           = host_tagged_fn_instance,
  .touching_fn_count            = host_touching_fn_count,
  .touching_fn                  = host_touching_fn,
  .fn_instance_count            = host_fn_instance_count,
  .fn_instance                  = host_fn_instance,
  .fn_caller_count              = host_fn_caller_count,
  .fn_caller                    = host_fn_caller,
  .fn_uses_global               = host_fn_uses_global,
  .fn_count                     = host_fn_count,
  .fn_info                      = host_fn_info,
  .param_info                   = host_param_info,
  .fn_body_stmt                 = host_fn_body_stmt,
  .fn_variadic_info             = host_fn_variadic_info,
  .fn_link_name                 = host_fn_link_name,
  .global_count                 = host_global_count,
  .global_info                  = host_global_info,
  .local_count                  = host_local_count,
  .local_type                   = host_local_type,
  .local_info                   = host_local_info,
  .struct_count                 = host_struct_count,
  .struct_type                  = host_struct_type,
  .stmt_count                   = host_stmt_count,
  .expr_count                   = host_expr_count,
  .type_info                    = host_type_info,
  .type_size                    = host_type_size,
  .type_map_entry               = host_type_map_entry,
  .struct_field                 = host_struct_field,
  .enum_variant                 = host_enum_variant,
  .type_arg_count               = host_type_arg_count,
  .type_arg                     = host_type_arg,
  .type_name                    = host_type_name,
  .type_span                    = host_type_span,
  .type_is_no_race_check        = host_type_is_no_race_check,
  .type_template_uses_param     = host_type_template_uses_param,
  .struct_instance_count        = host_struct_instance_count,
  .struct_instance_type         = host_struct_instance_type,
  .enum_instance_count          = host_enum_instance_count,
  .enum_instance_type           = host_enum_instance_type,
  .type_param_has_meta          = host_type_param_has_meta,
  .fn_type_arg_count            = host_fn_type_arg_count,
  .fn_type_arg                  = host_fn_type_arg,
  .fn_type_param_has_meta       = host_fn_type_param_has_meta,
  .fn_instance_call_span        = host_fn_instance_call_span,
  .stmt_info                    = host_stmt_info,
  .stmt_body_child              = host_stmt_body_child,
  .stmt_else_child              = host_stmt_else_child,
  .stmt_case_arm_body_count     = host_stmt_case_arm_body_count,
  .stmt_case_arm_body_child     = host_stmt_case_arm_body_child,
  .expr_info                    = host_expr_info,
  .expr_item                    = host_expr_item,
  .expr_item_name               = host_expr_item_name,
  .expr_item_field_index        = host_expr_item_field_index,
  .expr_catch_body_count        = host_expr_catch_body_count,
  .expr_catch_body_child        = host_expr_catch_body_child,
  .expr_string_bytes            = host_expr_string_bytes,
  .fn_has_meta                  = host_fn_has_meta,
  .fn_return_has_meta           = host_fn_return_has_meta,
  .param_has_meta               = host_param_has_meta,
  .local_has_meta               = host_local_has_meta,
  .type_has_meta                = host_type_has_meta,
  .field_has_meta               = host_field_has_meta,
  .meta_int_field               = host_meta_int_field,
  .meta_count_of                = host_meta_count_of,
  .meta_str_field_nth           = host_meta_str_field_nth,
  .type_arg_alias_has_meta      = host_type_arg_alias_has_meta,
  .target_has_nested_meta       = host_target_has_nested_meta,
  .nested_meta_int_field        = host_nested_meta_int_field,
  .span_eq                      = host_span_eq,
  .span_text                    = host_span_text,
  .span_strip_name              = host_span_strip_name,
  .span_flags                   = host_span_flags,
  .host_flags                   = host_host_flags,
  .emit_error                   = host_emit_error,
  .emit_warn                    = host_emit_warn,
  .emit_note                    = host_emit_note,
  .emit_diag_note               = host_emit_diag_note,
  .emit_diag_fix                = host_emit_diag_fix,
  .fn_module_path               = host_fn_module_path,
  .dep_has_allow                = host_dep_has_allow,
  .module_has_allow             = host_module_has_allow,
  .fn_view                      = host_fn_view,
  .local_view                   = host_local_view,
  .stmt_view                    = host_stmt_view,
  .expr_view                    = host_expr_view,
  .children_view                = host_children_view,
  .item_exprs_view              = host_item_exprs_view,
  .parallel_for                 = host_parallel_for,
};

/* ============================================================================
 * Checker discovery, trust gating, auto-compilation & in-process handle cache
 * ========================================================================== */

static uint64_t fnv1a_bytes(uint64_t h, const void *data, size_t len) {
  const unsigned char *p = (const unsigned char *)data;
  for (size_t i = 0; i < len; ++i) {
    h ^= (uint64_t)p[i];
    h *= UINT64_C(1099511628211);
  }
  return h;
}

static bool fnv1a_file(uint64_t *h, const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  unsigned char buf[8192];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    *h = fnv1a_bytes(*h, buf, n);
  fclose(f);
  return true;
}

static int cmp_str_ptr(const void *a, const void *b) {
  const char *x = *(const char *const *)a;
  const char *y = *(const char *const *)b;
  return strcmp(x, y);
}

/* Hash every .dyn file in a directory (and nested helper subdirs up to depth 4)
   in deterministic sorted order so edits to any helper module bust the .so cache. */
static void fnv1a_dyn_dir_rec(uint64_t *h, const char *dir, int depth) {
  if (depth > 4) return;
  DIR *d = opendir(dir);
  if (!d) return;
  char **names = NULL;
  size_t count = 0, cap = 0;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (ent->d_name[0] == '.') continue;
    if (count == cap) {
      size_t ncap = cap ? cap * 2 : 16;
      char **grown = realloc(names, ncap * sizeof(*grown));
      if (!grown) break;
      names = grown;
      cap = ncap;
    }
    names[count++] = strdup(ent->d_name);
  }
  closedir(d);
  if (count > 1) qsort(names, count, sizeof(*names), cmp_str_ptr);
  for (size_t i = 0; i < count; ++i) {
    char full[4096];
    if (snprintf(full, sizeof(full), "%s/%s", dir, names[i]) < (int)sizeof(full)) {
      size_t n = strlen(names[i]);
      if (n > 4 && strcmp(names[i] + n - 4, ".dyn") == 0) {
        *h = fnv1a_bytes(*h, names[i], n + 1);
        (void)fnv1a_file(h, full);
      } else {
        struct stat st;
        if (stat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
          *h = fnv1a_bytes(*h, names[i], n + 1);
          fnv1a_dyn_dir_rec(h, full, depth + 1);
        }
      }
    }
    free(names[i]);
  }
  free(names);
}

static void fnv1a_dyn_dir(uint64_t *h, const char *dir) {
  fnv1a_dyn_dir_rec(h, dir, 0);
}

typedef struct {
  DynCheckerSafeEntryFn check_fn;
  DynCheckerSafeEntryFn vet_fn;
  DynCheckerTriggersFn triggers_fn;
} CheckerTarget;

/* In-process cache of loaded checker .so handles (0 ms reload in dyn lsp). */
typedef struct {
  uint64_t hash;
  void *dl_handle;
  CheckerTarget target;
} LoadedChecker;

static pthread_mutex_t g_checker_lock = PTHREAD_MUTEX_INITIALIZER;
static LoadedChecker *g_loaded = NULL;
static size_t g_loaded_count = 0;
static size_t g_loaded_cap = 0;

static bool get_self_exe(char *buf, size_t cap) {
#if defined(__APPLE__)
  char raw[4096];
  uint32_t rsz = (uint32_t)sizeof(raw);
  if (_NSGetExecutablePath(raw, &rsz) == 0) {
    char resolved[4096];
    if (realpath(raw, resolved) && strlen(resolved) < cap) {
      snprintf(buf, cap, "%s", resolved);
      return true;
    }
    if (strlen(raw) < cap) {
      snprintf(buf, cap, "%s", raw);
      return true;
    }
  }
  return false;
#else
  ssize_t n = readlink("/proc/self/exe", buf, cap - 1);
  if (n > 0 && (size_t)n < cap) {
    buf[n] = '\0';
    return true;
  }
  return false;
#endif
}

static void find_sdk_root(const char *self_exe, char *out, size_t cap) {
  out[0] = '\0';
  const char *env = getenv("DYN_SDK");
  if (env && env[0]) {
    snprintf(out, cap, "%s", env);
    return;
  }
  char dir[4096];
  snprintf(dir, sizeof(dir), "%s", self_exe);
  for (int up = 0; up < 4; ++up) {
    char *slash = strrchr(dir, '/');
    if (!slash || slash == dir) break;
    *slash = '\0';
    char probe[4096];
    struct stat st;
    if (snprintf(probe, sizeof(probe), "%s/std/checker/checker.dyn", dir) < (int)sizeof(probe) &&
        stat(probe, &st) == 0) {
      snprintf(out, cap, "%s", dir);
      return;
    }
  }
}

static bool ensure_secure_cache_dir(const char *path) {
  uid_t uid = getuid();
  if (mkdir(path, 0700) != 0 && errno != EEXIST) return false;
  struct stat st;
  if (lstat(path, &st) != 0) return false;
  if (!S_ISDIR(st.st_mode) || st.st_uid != uid) return false;
  if ((st.st_mode & 0077) != 0) {
    if (chmod(path, 0700) != 0) return false;
    if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != uid || (st.st_mode & 0077) != 0)
      return false;
  }
  return true;
}

static bool get_checker_cache_dir(char *out, size_t cap) {
  const char *env = getenv("DYN_CHECKER_CACHE");
  if (env && env[0]) {
    if (snprintf(out, cap, "%s", env) >= (int)cap) return false;
    return ensure_secure_cache_dir(out);
  }
  const char *tmp = getenv("TMPDIR");
  if (!tmp || !tmp[0]) tmp = "/tmp";
  if (snprintf(out, cap, "%s/dyn-checkers-%u", tmp, (unsigned)getuid()) >= (int)cap) return false;
  return ensure_secure_cache_dir(out);
}

static bool find_checker_in_dir(const char *dir, char *out, size_t cap) {
  if (!dir || !dir[0]) return false;
  DIR *d = opendir(dir);
  if (!d) return false;
  bool found = false;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    size_t n = strlen(ent->d_name);
    if (n > 12 && strcmp(ent->d_name + n - 12, "_checker.dyn") == 0) {
      if (snprintf(out, cap, "%s/%s", dir, ent->d_name) < (int)cap)
        found = true;
      break;
    }
  }
  closedir(d);
  return found;
}

typedef struct {
  bool is_module_diag;
  uint8_t severity;
  DynChkSpan span;
  uint32_t checker_idx;
  char *path;
  char *message;
  CheckerNote *notes;
  size_t note_count;
  bool has_fix;
  bool fix_certain;
  DynChkSpan fix_span;
  char *fix_replacement;
} BufferedGroup;

typedef struct {
  BufferedGroup *items;
  size_t count;
  size_t cap;
  unsigned errors;
} BufferedDiagList;

static void buf_diag_push_mod(BufferedDiagList *list, const char *path, const char *msg) {
  if (list->count == list->cap) {
    size_t ncap = list->cap ? list->cap * 2 : 8;
    BufferedGroup *grown = realloc(list->items, ncap * sizeof(*grown));
    if (!grown) return;
    list->items = grown;
    list->cap = ncap;
  }
  list->items[list->count++] = (BufferedGroup){
    .is_module_diag = true, .severity = 0,
    .path = path ? strdup(path) : NULL,
    .message = msg ? strdup(msg) : NULL,
  };
  list->errors++;
}

static void buf_diag_adopt_group(BufferedDiagList *list, CheckerDiagGroup *g, uint32_t checker_idx) {
  if (list->count == list->cap) {
    size_t ncap = list->cap ? list->cap * 2 : 16;
    BufferedGroup *grown = realloc(list->items, ncap * sizeof(*grown));
    if (!grown) return;
    list->items = grown;
    list->cap = ncap;
  }
  list->items[list->count++] = (BufferedGroup){
    .is_module_diag = false,
    .severity = g->severity,
    .span = g->span,
    .checker_idx = checker_idx,
    .message = g->message,
    .notes = g->notes,
    .note_count = g->note_count,
    .has_fix = g->has_fix,
    .fix_certain = g->fix_certain,
    .fix_span = g->fix_span,
    .fix_replacement = g->fix_replacement,
  };
  if (g->severity == 0) list->errors++;
  memset(g, 0, sizeof(*g));
}

static int cmp_buf_group(const void *a, const void *b) {
  const BufferedGroup *x = (const BufferedGroup *)a;
  const BufferedGroup *y = (const BufferedGroup *)b;
  if (x->is_module_diag != y->is_module_diag)
    return x->is_module_diag ? -1 : 1;
  if (x->span.start != y->span.start)
    return x->span.start < y->span.start ? -1 : 1;
  if (x->span.end != y->span.end)
    return x->span.end < y->span.end ? -1 : 1;
  if (x->checker_idx != y->checker_idx)
    return x->checker_idx < y->checker_idx ? -1 : 1;
  if (x->message && y->message) return strcmp(x->message, y->message);
  return 0;
}

static void buf_diag_flush(BufferedDiagList *list, const DynSource *source, unsigned *errors) {
  if (list->count > 1)
    qsort(list->items, list->count, sizeof(*list->items), cmp_buf_group);
  for (size_t i = 0; i < list->count; ++i) {
    BufferedGroup *d = &list->items[i];
    if (d->is_module_diag) {
      dyn_diagnostic_module(&source->context, "error", d->path, d->message ? d->message : "");
    } else {
      const char *sev = d->severity == 0 ? "error" : d->severity == 1 ? "warning" : "note";
      if (d->has_fix && d->fix_replacement) {
        dyn_diagnostic_fix(source, d->span.start, d->fix_span.start, d->fix_span.end,
                           d->fix_replacement, d->fix_certain);
      }
      dyn_diagnostic_source(sev, source, d->span.start, d->span.end, d->message ? d->message : "");
      if (d->severity == 1 && source->context.vet && source->context.vet_findings)
        ++*source->context.vet_findings;
      for (size_t n = 0; n < d->note_count; ++n) {
        dyn_diagnostic_source("note", source, d->notes[n].span.start, d->notes[n].span.end,
                              d->notes[n].message ? d->notes[n].message : "");
        free(d->notes[n].message);
      }
      free(d->notes);
      free(d->fix_replacement);
    }
    free(d->path);
    free(d->message);
  }
  free(list->items);
  if (errors) *errors += list->errors;
  memset(list, 0, sizeof(*list));
}

static bool find_prelinked_checker(const char *sym_path, CheckerTarget *out) {
#ifdef DYN_PRELINKED_CHECKERS
  const char *no_pre = getenv("DYN_NO_PRELINKED_CHECKERS");
  if (no_pre && no_pre[0] == '1') return false;
  if (!sym_path) return false;
  for (size_t i = 0; i < SDK_CHECKER_COUNT; ++i) {
    const SdkCheckerDesc *d = &SDK_CHECKERS[i];
    if (d->sym_path && strcmp(sym_path, d->sym_path) == 0 && (d->check_fn || d->vet_fn)) {
      *out = (CheckerTarget){
        .check_fn = d->check_fn,
        .vet_fn = d->vet_fn,
        .triggers_fn = d->triggers_fn,
      };
      return true;
    }
  }
#else
  (void)sym_path;
  (void)out;
#endif
  return false;
}

static const char *host_arch_tag(void) {
#if defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  return "aarch64";
#elif defined(__riscv) && (__riscv_xlen == 64)
  return "riscv64";
#else
  return "unknown";
#endif
}

static bool checker_load_or_compile(const DynSource *src, const char *mod_dir,
                                    const char *checker_path, BufferedDiagList *diags,
                                    CheckerTarget *out) {
  char self_exe[4096];
  if (!get_self_exe(self_exe, sizeof(self_exe))) {
    buf_diag_push_mod(diags, checker_path, "failed to locate dyn executable to compile checker");
    return false;
  }
  char sdk_root[4096];
  find_sdk_root(self_exe, sdk_root, sizeof(sdk_root));

  uint64_t h = UINT64_C(14695981039346656037);
  uint32_t abi = DYN_CHECKER_ABI_VERSION;
  h = fnv1a_bytes(h, &abi, sizeof(abi));
  h = fnv1a_bytes(h, &src->context.compiler_hash, sizeof(src->context.compiler_hash));
  const char *arch = host_arch_tag();
  h = fnv1a_bytes(h, arch, strlen(arch));
  if (!fnv1a_file(&h, checker_path)) {
    buf_diag_push_mod(diags, checker_path, "failed to read checker source");
    return false;
  }
  /* Hash every .dyn file in the checker's directory + std/checker so helper edits bust the cache. */
  if (mod_dir && mod_dir[0]) fnv1a_dyn_dir(&h, mod_dir);
  if (sdk_root[0]) {
    char std_chk_dir[4096];
    if (snprintf(std_chk_dir, sizeof(std_chk_dir), "%s/std/checker", sdk_root) < (int)sizeof(std_chk_dir))
      fnv1a_dyn_dir(&h, std_chk_dir);
  }

  /* 1. Fast path: already dlopen'd in this process (0.00 ms in dyn lsp). */
  pthread_mutex_lock(&g_checker_lock);
  for (size_t i = 0; i < g_loaded_count; ++i) {
    if (g_loaded[i].hash == h) {
      *out = g_loaded[i].target;
      pthread_mutex_unlock(&g_checker_lock);
      return true;
    }
  }
  pthread_mutex_unlock(&g_checker_lock);

  /* 2. Check disk cache for chk_<hash>.so; compile on cache miss. */
  char cache_dir[3800], so_path[4096];
  if (!get_checker_cache_dir(cache_dir, sizeof(cache_dir))) {
    buf_diag_push_mod(diags, checker_path,
                      "refusing insecure checker cache directory (must be 0700 directory owned by current user)");
    return false;
  }
  if (snprintf(so_path, sizeof(so_path), "%s/chk_%016llx.so",
               cache_dir, (unsigned long long)h) >= (int)sizeof(so_path)) {
    buf_diag_push_mod(diags, checker_path, "checker cache path too long");
    return false;
  }

  struct stat st;
  uid_t uid = getuid();
  if (lstat(so_path, &st) != 0) {
    char tmp_path[4096];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s/chk_%016llx.%d.tmp.so",
                 cache_dir, (unsigned long long)h, (int)getpid()) >= (int)sizeof(tmp_path)) {
      buf_diag_push_mod(diags, checker_path, "checker temp path too long");
      return false;
    }
    int err_pipe[2] = {-1, -1};
    bool has_pipe = (pipe(err_pipe) == 0);
    pid_t pid = fork();
    if (pid == 0) {
      if (has_pipe) {
        close(err_pipe[0]);
        dup2(err_pipe[1], STDERR_FILENO);
        close(err_pipe[1]);
      }
      setenv("DYN_SKIP_CHECKERS", "1", 1);
      setenv("DYN_CHECKER_SYMBOL", "dyn_checker_safe_entry", 1);
      unsetenv("DYN_TARGET"); /* Always compile checkers for the host CPU, even when cross-compiling! */
      if (sdk_root[0]) setenv("DYN_SDK", sdk_root, 1);
      char *argv[] = {
        self_exe, "build", "--shared", "--release", "--quiet", "--no-cache",
        (char *)checker_path, "--output", tmp_path, NULL
      };
      execv(self_exe, argv);
      _exit(127);
    } else if (pid < 0) {
      if (has_pipe) { close(err_pipe[0]); close(err_pipe[1]); }
      buf_diag_push_mod(diags, checker_path, "failed to fork compiler process for checker");
      return false;
    }
    char child_err[1024];
    size_t child_err_len = 0;
    if (has_pipe) {
      close(err_pipe[1]);
      ssize_t n;
      while (child_err_len + 1 < sizeof(child_err) &&
             (n = read(err_pipe[0], child_err + child_err_len, sizeof(child_err) - 1 - child_err_len)) > 0) {
        child_err_len += (size_t)n;
      }
      close(err_pipe[0]);
    }
    child_err[child_err_len] = '\0';
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      remove(tmp_path);
      if (child_err_len > 0) {
        /* Trim trailing newlines and extract first informative error line. */
        while (child_err_len > 0 && (child_err[child_err_len - 1] == '\n' || child_err[child_err_len - 1] == '\r'))
          child_err[--child_err_len] = '\0';
        char *nl = strchr(child_err, '\n');
        if (nl) *nl = '\0';
        char msg[1200];
        snprintf(msg, sizeof(msg), "failed to compile pluggable checker: %s", child_err);
        buf_diag_push_mod(diags, checker_path, msg);
      } else {
        buf_diag_push_mod(diags, checker_path, "failed to compile pluggable checker");
      }
      return false;
    }
    (void)chmod(tmp_path, 0700);
    if (rename(tmp_path, so_path) != 0) {
      remove(tmp_path);
      if (lstat(so_path, &st) != 0) {
        buf_diag_push_mod(diags, checker_path, "failed to install compiled checker into cache");
        return false;
      }
    }
  }
  if (lstat(so_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != uid) {
    buf_diag_push_mod(diags, checker_path,
                      "refusing to load cached checker binary (must be regular file owned by current user)");
    return false;
  }

  /* 3. dlopen + resolve check / vet / triggers entry points. */
  void *dl = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
  if (!dl) {
    char msg[512];
    snprintf(msg, sizeof(msg), "failed to load compiled checker: %s", dlerror());
    buf_diag_push_mod(diags, checker_path, msg);
    return false;
  }
  CheckerTarget target = {0};
  void *chk_sym = dlsym(dl, "dyn_checker_safe_entry");
  void *vet_sym = dlsym(dl, "dyn_checker_safe_entry_vet");
  void *trg_sym = dlsym(dl, "dyn_checker_safe_entry_triggers");
  if (!chk_sym && !vet_sym) {
    dlclose(dl);
    buf_diag_push_mod(diags, checker_path,
                      "checker is missing required `pub fn check(ctx: *const checker.Context)` or `pub fn vet(ctx: *const checker.Context)` entry point");
    return false;
  }
  if (chk_sym) memcpy(&target.check_fn, &chk_sym, sizeof(target.check_fn));
  if (vet_sym) memcpy(&target.vet_fn, &vet_sym, sizeof(target.vet_fn));
  if (trg_sym) memcpy(&target.triggers_fn, &trg_sym, sizeof(target.triggers_fn));

  pthread_mutex_lock(&g_checker_lock);
  if (g_loaded_count == g_loaded_cap) {
    size_t ncap = g_loaded_cap ? g_loaded_cap * 2 : 16;
    LoadedChecker *grown = realloc(g_loaded, ncap * sizeof(*grown));
    if (grown) { g_loaded = grown; g_loaded_cap = ncap; }
  }
  if (g_loaded_count < g_loaded_cap)
    g_loaded[g_loaded_count++] = (LoadedChecker){.hash = h, .dl_handle = dl, .target = target};
  pthread_mutex_unlock(&g_checker_lock);
  *out = target;
  return true;
}

static bool is_stdlib_symbol_path(const char *sp) {
  if (!sp) return false;
  return strncmp(sp, "std/", 4) == 0 || strncmp(sp, "core/", 5) == 0;
}

#ifdef DYN_COMPILER_BUILD
static bool extract_dep_name(const char *root_dir, const char *mod_dir, char *dep_out, size_t cap) {
  if (!root_dir || !mod_dir) return false;
  char prefix[4096];
  int n = snprintf(prefix, sizeof(prefix), "%s/deps/", root_dir);
  if (n <= 0 || (size_t)n >= sizeof(prefix)) return false;
  if (strncmp(mod_dir, prefix, (size_t)n) != 0) return false;
  const char *rest = mod_dir + n;
  const char *slash = strchr(rest, '/');
  size_t len = slash ? (size_t)(slash - rest) : strlen(rest);
  if (len == 0 || len >= cap) return false;
  memcpy(dep_out, rest, len);
  dep_out[len] = '\0';
  return true;
}
#endif

static bool check_third_party_trust(const DynSource *src, const char *mod_dir,
                                    const char *checker_path, BufferedDiagList *diags) {
#ifdef DYN_COMPILER_BUILD
  const char *root_dir = NULL;
  for (size_t i = 0; i < src->modules.count; ++i) {
    if (src->modules.modules[i].is_root && src->modules.modules[i].dir) {
      root_dir = src->modules.modules[i].dir;
      break;
    }
  }
  char dep_name[256];
  if (!root_dir || !extract_dep_name(root_dir, mod_dir, dep_name, sizeof(dep_name)))
    return true;

  DynDepAllow *allows = NULL;
  size_t allow_count = 0;
  bool ok = dyn_package_read_allows(root_dir, &allows, &allow_count);
  bool permitted = false;
  if (ok) {
    for (size_t i = 0; i < allow_count; ++i) {
      if (allows[i].name && strcmp(allows[i].name, dep_name) == 0 &&
          (allows[i].allow_mask & DYN_CAP_CHECK)) {
        permitted = true;
        break;
      }
    }
  }
  dyn_package_free_allows(allows, allow_count);
  if (!permitted) {
    char msg[512];
    snprintf(msg, sizeof(msg),
             "third-party package '%s' defines a compile-time checker; add \"check\" to its allow list in dyn.dcf",
             dep_name);
    buf_diag_push_mod(diags, checker_path, msg);
    return false;
  }
#else
  (void)src; (void)mod_dir; (void)checker_path; (void)diags;
#endif
  return true;
}

typedef struct {
  CheckerTarget target;
  bool run_check;
  bool run_vet;
  CheckerRunCtx ctx;
} ActiveCheckerJob;

typedef struct {
  ActiveCheckerJob *jobs;
  size_t *indices;
  size_t count;
} ParallelCheckerArgs;

static void invoke_checker_check(ActiveCheckerJob *job) {
  DynCheckerCtxArg arg = {.host = &DYN_CHECKER_VTABLE, .raw = &job->ctx};
  if (job->run_check && job->target.check_fn)
    job->target.check_fn(&arg);
}

static void invoke_checker_vet(ActiveCheckerJob *job) {
  DynCheckerCtxArg arg = {.host = &DYN_CHECKER_VTABLE, .raw = &job->ctx};
  if (job->run_vet && job->target.vet_fn)
    job->target.vet_fn(&arg);
}

static void checker_pool_worker(void *raw, unsigned id, unsigned total) {
  ParallelCheckerArgs *args = (ParallelCheckerArgs *)raw;
  for (size_t i = id; i < args->count; i += total) {
    invoke_checker_check(&args->jobs[args->indices[i]]);
  }
}

static uint32_t compute_prog_triggers(const DynAstProgram *ast, const DynSource *source) {
  uint32_t trigs = 0;
  if (source && source->context.vet) trigs |= DYN_CHK_TRIG_VET;
  if (ast && ast->has_user_take) trigs |= DYN_CHK_TRIG_TAKE;
  if (ast && ast->has_user_nocopy_local) trigs |= DYN_CHK_TRIG_NOCOPY;
  if (ast && ast->has_os_thread_fn) trigs |= DYN_CHK_TRIG_OS_THREAD;
  if (ast && ast->has_regions_or_ties) trigs |= DYN_CHK_TRIG_REGION;
  return trigs;
}

static bool sym_path_seen(const char *const *list, size_t count, const char *sp) {
  if (!sp) return false;
  for (size_t i = 0; i < count; ++i)
    if (list[i] && strcmp(list[i], sp) == 0) return true;
  return false;
}

static const char *checker_source_root_dir(const DynSource *source, char *buf, size_t cap) {
  if (!source) return NULL;
  for (size_t i = 0; i < source->modules.count; ++i) {
    if (source->modules.modules[i].is_root && source->modules.modules[i].dir)
      return source->modules.modules[i].dir;
  }
  if (source->path && buf && cap > 0) {
    const char *slash = strrchr(source->path, '/');
    if (slash && (size_t)(slash - source->path) < cap) {
      size_t n = (size_t)(slash - source->path);
      memcpy(buf, source->path, n);
      buf[n] = '\0';
      return buf;
    }
    snprintf(buf, cap, ".");
    return buf;
  }
  return NULL;
}

static bool checker_root_has_manifest(const DynSource *source) {
  char rbuf[4096];
  const char *rdir = checker_source_root_dir(source, rbuf, sizeof(rbuf));
  if (!rdir || !rdir[0]) return false;
  char mpath[4096];
  if (snprintf(mpath, sizeof(mpath), "%s/dyn.dcf", rdir) >= (int)sizeof(mpath)) return false;
  return access(mpath, R_OK) == 0;
}

static void run_checkers_buffered(const DynAstProgram *ast, const DynSource *source,
                                  BufferedDiagList *diags) {
  if (!ast || !source || source->context.skip_checkers || source->context.runtime_support) return;
  const char *compiling_chk = getenv("DYN_CHECKER_SYMBOL");
  if (compiling_chk && compiling_chk[0]) return; /* Never recurse while compiling a checker itself */
  uint32_t prog_trigs = compute_prog_triggers(ast, source);
  bool has_manifest = checker_root_has_manifest(source);
  if (ast->meta_count == 0 && prog_trigs == 0 && !has_manifest) return; /* O(1) zero-cost fast path */
  const char *skip_env = getenv("DYN_SKIP_CHECKERS");
  bool skip_non_core = (skip_env && skip_env[0] == '1');

  DynManifestPolicy policy = {0};
  char root_buf[4096];
  const char *root_dir = checker_source_root_dir(source, root_buf, sizeof(root_buf));
#ifdef DYN_COMPILER_BUILD
  if (has_manifest && root_dir) {
    (void)dyn_package_read_policy(root_dir, &policy);
  }
#endif
  if (ast->meta_count == 0 && prog_trigs == 0 && policy.checker_count == 0) {
#ifdef DYN_COMPILER_BUILD
    dyn_package_free_policy(&policy);
#endif
    return;
  }

  /* 1. Collect distinct module_owner hashes of `#meta(...)` structs used in this program. */
  uint64_t owners[64];
  size_t owner_count = 0;
  for (size_t i = 0; i < ast->meta_count; ++i) {
    DynType mt = ast->metas[i].type;
    if (!dyn_type_is_struct(mt)) continue;
    uint32_t sid = mt - DYN_TYPE_STRUCT_BASE;
    if (sid >= ast->struct_count) continue;
    uint64_t owner = ast->structs[sid].module_owner;
    bool seen = false;
    for (size_t k = 0; k < owner_count; ++k) {
      if (owners[k] == owner) { seen = true; break; }
    }
    if (!seen && owner_count < 64) owners[owner_count++] = owner;
  }

  /* 2a. Resolve each tag-owning module uniformly (pre-linked or dynamically compiled `.so`). */
  ActiveCheckerJob jobs[64];
  size_t job_count = 0;
  const char *handled_syms[64];
  size_t handled_sym_count = 0;
  bool trust_failed = false;
  bool vet_mode = source->context.vet;

  for (size_t oi = 0; oi < owner_count; ++oi) {
    uint64_t owner = owners[oi];
    const char *mod_dir = NULL;
    const char *sym_path = NULL;
    bool is_root = false;
    char single_dir_buf[4096];

    if (source->modules.count > 0) {
      for (size_t m = 0; m < source->modules.count; ++m) {
        const DynModuleInfo *mi = &source->modules.modules[m];
        if (mi->owner_hash == owner) {
          mod_dir = mi->dir;
          sym_path = mi->symbol_path;
          is_root = mi->is_root;
          break;
        }
      }
    } else if (owner == 0 && source->path) {
      snprintf(single_dir_buf, sizeof(single_dir_buf), "%s", source->path);
      char *slash = strrchr(single_dir_buf, '/');
      if (slash) { *slash = '\0'; mod_dir = single_dir_buf; }
      else mod_dir = ".";
      is_root = true;
    }

    if (sym_path && handled_sym_count < 64)
      handled_syms[handled_sym_count++] = sym_path;

    CheckerTarget target = {0};
    bool resolved = find_prelinked_checker(sym_path, &target);
    if (!resolved) {
      if (!mod_dir) continue;
      char checker_path[4096];
      if (!find_checker_in_dir(mod_dir, checker_path, sizeof(checker_path))) continue;

      if (!is_root && !is_stdlib_symbol_path(sym_path)) {
        if (!check_third_party_trust(source, mod_dir, checker_path, diags)) {
          trust_failed = true;
          continue;
        }
      }

      /* Security: never auto-compile/execute non-stdlib repo checkers on editor open in `dyn lsp`
         unless the user explicitly opts in via DYN_LSP_ALLOW_LOCAL_CHECKERS=1. */
      if (source->context.is_lsp && !is_stdlib_symbol_path(sym_path)) {
        const char *lsp_ok = getenv("DYN_LSP_ALLOW_LOCAL_CHECKERS");
        if (!lsp_ok || lsp_ok[0] != '1') continue;
      }

      if (!checker_load_or_compile(source, mod_dir, checker_path, diags, &target)) {
        trust_failed = true;
        continue;
      }
    }

    uint32_t trigs = target.triggers_fn ? target.triggers_fn() : DYN_CHK_TRIG_META;
    if (skip_non_core && (trigs & DYN_CHK_TRIG_CORE) == 0) continue;
    bool run_check = target.check_fn &&
                     ((trigs & (DYN_CHK_TRIG_META | prog_trigs | DYN_CHK_TRIG_ALWAYS)) != 0);
    bool run_vet = target.vet_fn && vet_mode;
    if (!run_check && !run_vet) continue;
    if (job_count < 64) {
      jobs[job_count] = (ActiveCheckerJob){
        .target = target,
        .run_check = run_check,
        .run_vet = run_vet,
        .ctx = {.ast = ast, .src = source, .owner_hash = owner, .checker_idx = (uint32_t)job_count},
      };
      job_count++;
    }
  }

  /* 2b. Data-driven trigger-based checkers (e.g. `dyn vet`, `#take`, `nocopy`, OS threads)
         discovered automatically from `sdk_checkers.inc` with zero hardcoded module names. */
  if (prog_trigs != 0) {
    char self_exe[4096] = {0};
    char sdk_root[4096] = {0};
    bool sdk_probed = false;
    for (size_t i = 0; i < SDK_CHECKER_COUNT && job_count < 64; ++i) {
      const SdkCheckerDesc *d = &SDK_CHECKERS[i];
      if (!d->has_triggers || !d->sym_path) continue;
      if (sym_path_seen(handled_syms, handled_sym_count, d->sym_path)) continue;

      CheckerTarget target = {0};
      bool resolved = find_prelinked_checker(d->sym_path, &target);
      if (!resolved) {
        if (!sdk_probed) {
          sdk_probed = true;
          if (get_self_exe(self_exe, sizeof(self_exe)))
            find_sdk_root(self_exe, sdk_root, sizeof(sdk_root));
        }
        char c_dir[4096], c_path[4096];
        if (sdk_root[0] &&
            snprintf(c_dir, sizeof(c_dir), "%s/%s", sdk_root, d->rel_dir) < (int)sizeof(c_dir) &&
            snprintf(c_path, sizeof(c_path), "%s/%s", sdk_root, d->rel_file) < (int)sizeof(c_path)) {
          resolved = checker_load_or_compile(source, c_dir, c_path, diags, &target);
        }
        if (!resolved) {
          trust_failed = true;
          continue;
        }
      }

      uint32_t trigs = target.triggers_fn ? target.triggers_fn() : 0u;
      if (skip_non_core && (trigs & DYN_CHK_TRIG_CORE) == 0) continue;
      if ((trigs & prog_trigs) == 0) continue;
      bool run_check = target.check_fn != NULL;
      bool run_vet = target.vet_fn != NULL && vet_mode;
      if (!run_check && !run_vet) continue;
      jobs[job_count] = (ActiveCheckerJob){
        .target = target,
        .run_check = run_check,
        .run_vet = run_vet,
        .ctx = {.ast = ast, .src = source, .policy = &policy, .owner_hash = 0, .checker_idx = (uint32_t)job_count},
      };
      job_count++;
    }
  }

  /* 2c. Project-wide checkers declared in `dyn.dcf` (`checkers = ["./path", "std/..."]`)
         that run automatically even on files without `#meta(...)` annotations. */
  for (size_t ci = 0; ci < policy.checker_count && job_count < 64; ++ci) {
    const char *entry = policy.checkers[ci];
    if (!entry || !entry[0]) continue;
    const char *norm = entry;
    while (norm[0] == '.' && norm[1] == '/') norm += 2;
    if (sym_path_seen(handled_syms, handled_sym_count, norm) ||
        sym_path_seen(handled_syms, handled_sym_count, entry))
      continue;

    CheckerTarget target = {0};
    bool resolved = find_prelinked_checker(norm, &target);
    if (!resolved && root_dir) {
      char cdir[4096];
      if (norm[0] == '/')
        snprintf(cdir, sizeof(cdir), "%s", norm);
      else
        snprintf(cdir, sizeof(cdir), "%s/%s", root_dir, norm);
      char cpath[4096];
      if (!find_checker_in_dir(cdir, cpath, sizeof(cpath))) {
        char msg[512];
        snprintf(msg, sizeof(msg), "dyn.dcf checker '%s' has no '*_checker.dyn' file", entry);
        buf_diag_push_mod(diags, cdir, msg);
        trust_failed = true;
        continue;
      }
      if (!is_stdlib_symbol_path(norm)) {
        if (!check_third_party_trust(source, cdir, cpath, diags)) {
          trust_failed = true;
          continue;
        }
        if (source->context.is_lsp) {
          const char *lsp_ok = getenv("DYN_LSP_ALLOW_LOCAL_CHECKERS");
          if (!lsp_ok || lsp_ok[0] != '1') continue;
        }
      }
      if (!checker_load_or_compile(source, cdir, cpath, diags, &target)) {
        trust_failed = true;
        continue;
      }
      resolved = true;
    }
    if (!resolved) continue;
    if (handled_sym_count < 64) handled_syms[handled_sym_count++] = norm;
    uint32_t trigs = target.triggers_fn ? target.triggers_fn() : DYN_CHK_TRIG_ALWAYS;
    if (skip_non_core && (trigs & DYN_CHK_TRIG_CORE) == 0) continue;
    bool run_check = target.check_fn != NULL;
    bool run_vet = target.vet_fn != NULL && vet_mode;
    if (!run_check && !run_vet) continue;
    uint64_t owner_h = 0;
    for (size_t m = 0; m < source->modules.count; ++m) {
      const DynModuleInfo *mi = &source->modules.modules[m];
      if (mi->symbol_path && strcmp(mi->symbol_path, norm) == 0) {
        owner_h = mi->owner_hash;
        break;
      }
    }
    jobs[job_count] = (ActiveCheckerJob){
      .target = target,
      .run_check = run_check,
      .run_vet = run_vet,
      .ctx = {.ast = ast, .src = source, .policy = &policy, .owner_hash = owner_h, .checker_idx = (uint32_t)job_count},
    };
    job_count++;
  }

  if (trust_failed || job_count == 0) {
#ifdef DYN_COMPILER_BUILD
    dyn_package_free_policy(&policy);
#endif
    return;
  }

  /* 3. Initialize lazy shared tag, reverse call graph & flat view index. */
  CheckerTagIndex index;
  tag_index_init(&index, ast, source);
  size_t check_indices[64];
  size_t check_count = 0;
  for (size_t i = 0; i < job_count; ++i) {
    jobs[i].ctx.index = &index;
    jobs[i].ctx.policy = &policy;
    pthread_mutex_init(&jobs[i].ctx.diag_mu, NULL);
    if (jobs[i].run_check && jobs[i].target.check_fn)
      check_indices[check_count++] = i;
  }

  /* 4a. Execute active `check` passes (fan out across thread pool when multiple run on non-trivial ASTs). */
  if (check_count == 1 || ast->function_count < 32) {
    for (size_t i = 0; i < check_count; ++i)
      invoke_checker_check(&jobs[check_indices[i]]);
  } else if (check_count > 1) {
    unsigned workers = dyn_pool_online();
    if (workers > check_count) workers = (unsigned)check_count;
    ParallelCheckerArgs pargs = {.jobs = jobs, .indices = check_indices, .count = check_count};
    dyn_pool_run(checker_pool_worker, &pargs, workers);
  }

  /* 4b. Execute `vet` passes with the global thread pool uncontended so `vet` checkers get full
         multi-core `parallel_for` and parallel flat-view builds across all cores. */
  for (size_t i = 0; i < job_count; ++i) {
    if (jobs[i].run_vet && jobs[i].target.vet_fn)
      invoke_checker_vet(&jobs[i]);
  }

  tag_index_free(&index);
#ifdef DYN_COMPILER_BUILD
  dyn_package_free_policy(&policy);
#endif

  /* 5. Adopt all grouped diagnostics for deterministic main-thread emission. */
  for (size_t i = 0; i < job_count; ++i) {
    pthread_mutex_destroy(&jobs[i].ctx.diag_mu);
    for (size_t j = 0; j < jobs[i].ctx.group_count; ++j)
      buf_diag_adopt_group(diags, &jobs[i].ctx.groups[j], (uint32_t)i);
    free(jobs[i].ctx.groups);
  }
}

bool dyn_run_checkers(const DynAstProgram *ast, const DynSource *source, unsigned *errors) {
  if (!ast || !source || source->context.skip_checkers || source->context.runtime_support ||
      (ast->meta_count == 0 && compute_prog_triggers(ast, source) == 0 && !checker_root_has_manifest(source)))
    return true;
  BufferedDiagList diags = {0};
  run_checkers_buffered(ast, source, &diags);
  bool ok = diags.errors == 0;
  buf_diag_flush(&diags, source, errors);
  return ok;
}

/* ============================================================================
 * Async overlap runner (runs checkers concurrently with ties/borrow/vet)
 * ========================================================================== */

struct DynCheckerAsync {
  const DynAstProgram *ast;
  const DynSource *source;
  pthread_t thread;
  BufferedDiagList diags;
  bool started;
};

static void *async_checker_thread(void *raw) {
  DynCheckerAsync *h = (DynCheckerAsync *)raw;
  run_checkers_buffered(h->ast, h->source, &h->diags);
  return NULL;
}

DynCheckerAsync *dyn_checkers_start_async(const DynAstProgram *ast, const DynSource *source) {
  if (!ast || !source || source->context.skip_checkers || source->context.runtime_support)
    return NULL;
  const char *compiling_chk = getenv("DYN_CHECKER_SYMBOL");
  if (compiling_chk && compiling_chk[0])
    return NULL; /* Never recurse while compiling a checker itself */
  uint32_t prog_trigs = compute_prog_triggers(ast, source);
  if (ast->meta_count == 0 && prog_trigs == 0 && !checker_root_has_manifest(source))
    return NULL; /* Zero-overhead fast path: don't even spawn a thread! */
  const char *skip_env = getenv("DYN_SKIP_CHECKERS");
  if (skip_env && skip_env[0] == '1' && (prog_trigs & DYN_CHK_TRIG_REGION) == 0)
    return NULL;
  DynCheckerAsync *h = calloc(1, sizeof(*h));
  if (!h) return NULL;
  h->ast = ast;
  h->source = source;
  if (pthread_create(&h->thread, NULL, async_checker_thread, h) == 0) {
    h->started = true;
    return h;
  }
  free(h);
  return NULL;
}

bool dyn_checkers_finish_async(DynCheckerAsync *handle, unsigned *errors) {
  if (!handle) return true;
  if (handle->started) pthread_join(handle->thread, NULL);
  bool ok = handle->diags.errors == 0;
  buf_diag_flush(&handle->diags, handle->source, errors);
  free(handle);
  return ok;
}

#else

bool dyn_run_checkers(const DynAstProgram *ast, const DynSource *source, unsigned *errors) {
  (void)ast; (void)source; (void)errors;
  return true;
}
DynCheckerAsync *dyn_checkers_start_async(const DynAstProgram *ast, const DynSource *source) {
  (void)ast; (void)source;
  return NULL;
}
bool dyn_checkers_finish_async(DynCheckerAsync *handle, unsigned *errors) {
  (void)handle; (void)errors;
  return true;
}

#endif
