#ifndef DYN_CHECKER_HOST_H
#define DYN_CHECKER_HOST_H

#include "dyn.h"
#include "dyn_ast.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DYN_CHECKER_ABI_VERSION 12u

/* Activation trigger bits returned by an optional `pub fn triggers() u32` in any checker. */
enum {
  DYN_CHK_TRIG_META      = 1u << 0,  /* Module's `#meta(...)` tag appears in AST (default) */
  DYN_CHK_TRIG_VET       = 1u << 1,  /* `dyn vet` mode is active */
  DYN_CHK_TRIG_TAKE      = 1u << 2,  /* User code contains `#take` */
  DYN_CHK_TRIG_NOCOPY    = 1u << 3,  /* User code declares a `nocopy` local */
  DYN_CHK_TRIG_OS_THREAD = 1u << 4,  /* Program declares an OS thread extern fn */
  DYN_CHK_TRIG_ALWAYS    = 1u << 5,  /* Run whenever this checker is registered */
  DYN_CHK_TRIG_REGION    = 1u << 6,  /* Program uses regions, `in region`, containers, or param `#meta` */
  DYN_CHK_TRIG_CORE      = 1u << 30, /* Mandatory core checker (not skipped by DYN_SKIP_CHECKERS=1) */
};

typedef struct {
  uint32_t start;
  uint32_t end;
} DynChkSpan;

/* Stable type kind enum exposed across the C <-> Dyn checker ABI. */
enum {
  DYN_CHK_TYPE_ERROR     = 0,
  DYN_CHK_TYPE_VOID      = 1,
  DYN_CHK_TYPE_BOOL      = 2,
  DYN_CHK_TYPE_INT       = 3,
  DYN_CHK_TYPE_FLOAT     = 4,
  DYN_CHK_TYPE_STR       = 5,
  DYN_CHK_TYPE_CSTR      = 6,
  DYN_CHK_TYPE_RAWPTR    = 7,
  DYN_CHK_TYPE_ANY       = 8,
  DYN_CHK_TYPE_SIMD      = 9,
  DYN_CHK_TYPE_REGION    = 10,
  DYN_CHK_TYPE_STRUCT    = 11,
  DYN_CHK_TYPE_ENUM      = 12,
  DYN_CHK_TYPE_PTR       = 13,
  DYN_CHK_TYPE_ARRAY     = 14,
  DYN_CHK_TYPE_SLICE     = 15,
  DYN_CHK_TYPE_FN        = 16,
  DYN_CHK_TYPE_PARAM     = 17,
};

/* Stable statement kind enum exposed across the C <-> Dyn checker ABI. */
enum {
  DYN_CHK_STMT_INVALID   = 0,
  DYN_CHK_STMT_LOCAL     = 1,
  DYN_CHK_STMT_ASSIGN    = 2,
  DYN_CHK_STMT_RETURN    = 3,
  DYN_CHK_STMT_EXPR      = 4,
  DYN_CHK_STMT_IF        = 5,
  DYN_CHK_STMT_FOR       = 6,
  DYN_CHK_STMT_BREAK     = 7,
  DYN_CHK_STMT_CONTINUE  = 8,
  DYN_CHK_STMT_CASE      = 9,
  DYN_CHK_STMT_DEFER     = 10,
  DYN_CHK_STMT_PANIC     = 11,
  DYN_CHK_STMT_ASSERT    = 12,
  DYN_CHK_STMT_FAIL      = 13,
  DYN_CHK_STMT_ERRDEFER  = 14,
  DYN_CHK_STMT_REGION    = 15,
  DYN_CHK_STMT_IN        = 16,
  DYN_CHK_STMT_YIELD     = 17,
};

/* Stable expression kind enum exposed across the C <-> Dyn checker ABI. */
enum {
  DYN_CHK_EXPR_OTHER     = 0,
  DYN_CHK_EXPR_INT       = 1,
  DYN_CHK_EXPR_FLOAT     = 2,
  DYN_CHK_EXPR_BOOL      = 3,
  DYN_CHK_EXPR_STRING    = 4,
  DYN_CHK_EXPR_LOCAL     = 5,
  DYN_CHK_EXPR_GLOBAL    = 6,
  DYN_CHK_EXPR_UNARY     = 7,
  DYN_CHK_EXPR_BINARY    = 8,
  DYN_CHK_EXPR_CONVERT   = 9,
  DYN_CHK_EXPR_CAST      = 10,
  DYN_CHK_EXPR_STRUCT    = 11,
  DYN_CHK_EXPR_ARRAY     = 12,
  DYN_CHK_EXPR_FIELD     = 13,
  DYN_CHK_EXPR_INDEX     = 14,
  DYN_CHK_EXPR_SLICE     = 15,
  DYN_CHK_EXPR_CALL      = 16,
  DYN_CHK_EXPR_CALL_PTR  = 17,
  DYN_CHK_EXPR_ALLOC     = 18,
  DYN_CHK_EXPR_TRY       = 19,
  DYN_CHK_EXPR_CATCH     = 20,
  DYN_CHK_EXPR_FN_REF    = 21,
  DYN_CHK_EXPR_ENUM      = 22,
  DYN_CHK_EXPR_TAKE      = 23,
  DYN_CHK_EXPR_PUSH      = 24,
  DYN_CHK_EXPR_SET       = 25,
  DYN_CHK_EXPR_GET       = 26,
  DYN_CHK_EXPR_RESERVE   = 27,
  DYN_CHK_EXPR_LEN       = 28,
  DYN_CHK_EXPR_REGION_CONFIG = 29,
  DYN_CHK_EXPR_CLEAR     = 30,
  DYN_CHK_EXPR_IF        = 31,
  DYN_CHK_EXPR_CASE      = 32,
};

/* Stable operator enum exposed across the C <-> Dyn checker ABI. */
enum {
  DYN_CHK_OP_NONE    = 0,
  DYN_CHK_OP_ADD     = 1,
  DYN_CHK_OP_SUB     = 2,
  DYN_CHK_OP_MUL     = 3,
  DYN_CHK_OP_DIV     = 4,
  DYN_CHK_OP_MOD     = 5,
  DYN_CHK_OP_EQ      = 6,
  DYN_CHK_OP_NE      = 7,
  DYN_CHK_OP_LT      = 8,
  DYN_CHK_OP_LE      = 9,
  DYN_CHK_OP_GT      = 10,
  DYN_CHK_OP_GE      = 11,
  DYN_CHK_OP_ADDR    = 12,
  DYN_CHK_OP_DEREF   = 13,
  DYN_CHK_OP_OTHER   = 14,
  DYN_CHK_OP_IN      = 15,
  DYN_CHK_OP_SHL     = 16,
  DYN_CHK_OP_SHR     = 17,
  DYN_CHK_OP_BIT_OR  = 18,
  DYN_CHK_OP_BIT_AND = 19,
  DYN_CHK_OP_BIT_XOR = 20,
};

/* Metadata attachment target kind for meta_int_field & type_arg_alias_has_meta. */
enum {
  DYN_CHK_META_FN       = 0,
  DYN_CHK_META_PARAM    = 1,
  DYN_CHK_META_RETURN   = 2,
  DYN_CHK_META_LOCAL    = 3,
  DYN_CHK_META_TYPE     = 4,
  DYN_CHK_META_FIELD    = 5,
};

typedef struct {
  DynChkSpan span;
  DynChkSpan name;
  uint32_t return_type;
  uint32_t param_count;
  uint32_t body_count;
  uint32_t local_start;
  uint32_t local_count;
  /* bit0=is_main, bit1=foreign, bit2=is_public, bit3=in_region,
     bit4=is_generic, bit5=is_instance, bit6=is_anon, bit7=exported, bit8=interface_only, bit9=asm_only,
     bit10=has_region_activity, bit11=in_library */
  uint32_t flags;
  uint32_t return_alias;
  uint32_t region_local_id;
  uint64_t module_owner;
  uint32_t body_start;
  uint32_t _pad;
} DynChkFnInfo;

typedef struct {
  DynChkSpan name;
  uint32_t type_id;
  uint32_t local_id;
  uint32_t source_alias;
  uint32_t _pad;
} DynChkParamInfo;

typedef struct {
  DynChkSpan name;
  uint32_t type_id;
  /* bit0=is_const, bit1=foreign, bit2=is_public, bit3=is_thread_local */
  uint32_t flags;
  uint32_t init_expr;
  uint32_t _pad;
  DynChkSpan span;
} DynChkGlobalInfo;

typedef struct {
  uint32_t kind;
  uint32_t elem;
  /* bit0=is_const, bit1=nocopy, bit2=is_union, bit3=is_dyn_array,
     bit4=is_map, bit5=is_fallible, bit6=is_trusted_sync, bit7=is_template,
     bit8=is_instance, bit9=is_open_instance, bit10=is_map_entry */
  uint32_t flags;
  uint32_t count;
  uint64_t module_owner;
} DynChkTypeInfo;

typedef struct {
  DynChkSpan name;
  uint32_t type_id;
  uint32_t source_alias;
  uint32_t default_expr;
  uint32_t _pad;
} DynChkFieldInfo;

typedef struct {
  DynChkSpan name;
  uint32_t type_id;
  /* bit0=used, bit1=is_const, bit2=from_static_typeof, bit3=loop_variable */
  uint32_t flags;
  uint32_t depth;
  uint32_t region_depth;
  uint32_t region_owner;
} DynChkLocalInfo;

typedef struct {
  DynChkSpan name;
  uint32_t payload_type;
  uint32_t has_payload;
} DynChkVariantInfo;

typedef struct {
  uint32_t kind;
  uint32_t op;
  /* bit0=is_const, bit1=for_range, bit2=bare_block, bit3=from_unroll */
  uint32_t flags;
  uint32_t local_id;
  uint32_t expr;
  uint32_t target;
  uint32_t body_count;
  uint32_t else_count;
  uint32_t case_arm_count;
  uint32_t declared_type;
  DynChkSpan span;
  DynChkSpan name;
  uint32_t body_start;
  uint32_t else_start;
} DynChkStmtInfo;

typedef struct {
  uint32_t kind;
  uint32_t op;
  uint32_t type_id;
  uint32_t left;
  uint32_t right;
  /* Call: callee fn_id; Local: local_id; Global: global_id; Field: field_index; FnRef: fn_id */
  uint32_t extra;
  /* Call: arg_count; Struct/Array: item_count; Catch block: body_count */
  uint32_t extra2;
  /* bit0=in_region_call, bit1=boolean, bit2=has_block */
  uint32_t flags;
  int64_t int_val;
  DynChkSpan span;
  uint32_t item_start;
  uint32_t _pad;
} DynChkExprInfo;

/* Read-only slice views matching Dyn's `[]const T` ABI layout `{ const T *ptr; size_t len; }`. */
typedef struct { const DynChkFnInfo *ptr;    size_t len; } DynChkFnSlice;
typedef struct { const DynChkLocalInfo *ptr; size_t len; } DynChkLocalSlice;
typedef struct { const DynChkStmtInfo *ptr;  size_t len; } DynChkStmtSlice;
typedef struct { const DynChkExprInfo *ptr;  size_t len; } DynChkExprSlice;
typedef struct { const uint32_t *ptr;        size_t len; } DynChkU32Slice;

typedef struct DynCheckerHost DynCheckerHost;

/* ABI layout matching `std/checker.Context` for safe `pub fn check(ctx: *const checker.Context)`. */
typedef struct {
  const DynCheckerHost *host;
  void *raw;
} DynCheckerCtxArg;

typedef void (*DynCheckerParallelWorkerFn)(const DynCheckerCtxArg *ctx, void *user_data,
                                           uint32_t start, uint32_t end);

struct DynCheckerHost {
  uint32_t abi_version;
  uint32_t _pad;

  /* Tag lookup: resolves a struct name in this checker's own module (or another module). */
  uint32_t (*resolve_tag)(void *raw, const uint8_t *name, size_t len);
  uint32_t (*resolve_tag_in)(void *raw, const uint8_t *mod_path, size_t mod_len,
                             const uint8_t *name, size_t len);

  /* Tag-indexed fast queries (O(tagged surface) instead of scanning whole program). */
  uint32_t (*tagged_fn_count)(void *raw, uint32_t tag_type);
  uint32_t (*tagged_fn)(void *raw, uint32_t tag_type, uint32_t idx);
  uint32_t (*tagged_type_count)(void *raw, uint32_t tag_type);
  uint32_t (*tagged_type)(void *raw, uint32_t tag_type, uint32_t idx);
  uint32_t (*tagged_fn_instance_count)(void *raw, uint32_t tag_type);
  uint32_t (*tagged_fn_instance)(void *raw, uint32_t tag_type, uint32_t idx);
  uint32_t (*touching_fn_count)(void *raw, uint32_t tag_type);
  uint32_t (*touching_fn)(void *raw, uint32_t tag_type, uint32_t idx);
  uint32_t (*fn_instance_count)(void *raw);
  uint32_t (*fn_instance)(void *raw, uint32_t idx);
  uint32_t (*fn_caller_count)(void *raw, uint32_t callee_fn_id);
  uint32_t (*fn_caller)(void *raw, uint32_t callee_fn_id, uint32_t idx);
  uint32_t (*fn_uses_global)(void *raw, uint32_t fn_id);

  /* Program & declaration queries */
  uint32_t (*fn_count)(void *raw);
  void     (*fn_info)(void *raw, uint32_t fn_id, DynChkFnInfo *out);
  void     (*param_info)(void *raw, uint32_t fn_id, uint32_t param_idx, DynChkParamInfo *out);
  uint32_t (*fn_body_stmt)(void *raw, uint32_t fn_id, uint32_t stmt_idx);
  uint32_t (*fn_variadic_info)(void *raw, uint32_t fn_id, uint32_t *out_type, uint32_t *out_local);
  uint32_t (*fn_link_name)(void *raw, uint32_t fn_id, DynChkSpan *out_span);
  uint32_t (*global_count)(void *raw);
  void     (*global_info)(void *raw, uint32_t gid, DynChkGlobalInfo *out);
  uint32_t (*local_count)(void *raw);
  uint32_t (*local_type)(void *raw, uint32_t local_id);
  void     (*local_info)(void *raw, uint32_t local_id, DynChkLocalInfo *out);
  uint32_t (*struct_count)(void *raw);
  uint32_t (*struct_type)(void *raw, uint32_t idx);
  uint32_t (*stmt_count)(void *raw);
  uint32_t (*expr_count)(void *raw);

  /* Type queries */
  void     (*type_info)(void *raw, uint32_t type_id, DynChkTypeInfo *out);
  uint64_t (*type_size)(void *raw, uint32_t type_id);
  uint32_t (*type_map_entry)(void *raw, uint32_t type_id);
  void     (*struct_field)(void *raw, uint32_t type_id, uint32_t field_idx, DynChkFieldInfo *out);
  void     (*enum_variant)(void *raw, uint32_t type_id, uint32_t var_idx, DynChkVariantInfo *out);
  uint32_t (*type_arg_count)(void *raw, uint32_t type_id);
  uint32_t (*type_arg)(void *raw, uint32_t type_id, uint32_t arg_idx);
  uint32_t (*type_name)(void *raw, uint32_t type_id, uint8_t *buf, size_t cap);
  void     (*type_span)(void *raw, uint32_t type_id, DynChkSpan *out);
  uint32_t (*type_is_no_race_check)(void *raw, uint32_t type_id);
  uint32_t (*type_template_uses_param)(void *raw, uint32_t type_id);

  /* Generic instance & type-parameter #meta queries (struct, enum, fn) */
  uint32_t (*struct_instance_count)(void *raw);
  uint32_t (*struct_instance_type)(void *raw, uint32_t idx);
  uint32_t (*enum_instance_count)(void *raw);
  uint32_t (*enum_instance_type)(void *raw, uint32_t idx);
  uint32_t (*type_param_has_meta)(void *raw, uint32_t type_id, uint32_t tp_idx, uint32_t tag_type, DynChkSpan *out_span);
  uint32_t (*fn_type_arg_count)(void *raw, uint32_t fn_id);
  uint32_t (*fn_type_arg)(void *raw, uint32_t fn_id, uint32_t idx);
  uint32_t (*fn_type_param_has_meta)(void *raw, uint32_t fn_id, uint32_t tp_idx, uint32_t tag_type, DynChkSpan *out_span);
  void     (*fn_instance_call_span)(void *raw, uint32_t fn_id, DynChkSpan *out);

  /* Statement & expression queries */
  void     (*stmt_info)(void *raw, uint32_t stmt_id, DynChkStmtInfo *out);
  uint32_t (*stmt_body_child)(void *raw, uint32_t stmt_id, uint32_t idx);
  uint32_t (*stmt_else_child)(void *raw, uint32_t stmt_id, uint32_t idx);
  uint32_t (*stmt_case_arm_body_count)(void *raw, uint32_t stmt_id, uint32_t arm_idx);
  uint32_t (*stmt_case_arm_body_child)(void *raw, uint32_t stmt_id, uint32_t arm_idx, uint32_t idx);
  void     (*expr_info)(void *raw, uint32_t expr_id, DynChkExprInfo *out);
  uint32_t (*expr_item)(void *raw, uint32_t expr_id, uint32_t item_idx);
  void     (*expr_item_name)(void *raw, uint32_t expr_id, uint32_t item_idx, DynChkSpan *out);
  uint32_t (*expr_item_field_index)(void *raw, uint32_t expr_id, uint32_t item_idx);
  uint32_t (*expr_catch_body_count)(void *raw, uint32_t expr_id);
  uint32_t (*expr_catch_body_child)(void *raw, uint32_t expr_id, uint32_t idx);
  uint32_t (*expr_string_bytes)(void *raw, uint32_t expr_id, uint8_t *buf, size_t cap);

  /* Metadata (#meta) & container/generic alias queries */
  uint32_t (*fn_has_meta)(void *raw, uint32_t fn_id, uint32_t tag_type);
  uint32_t (*fn_return_has_meta)(void *raw, uint32_t fn_id, uint32_t tag_type);
  uint32_t (*param_has_meta)(void *raw, uint32_t fn_id, uint32_t param_idx, uint32_t tag_type);
  uint32_t (*local_has_meta)(void *raw, uint32_t local_id, uint32_t tag_type);
  uint32_t (*type_has_meta)(void *raw, uint32_t type_id, uint32_t tag_type);
  uint32_t (*field_has_meta)(void *raw, uint32_t type_id, uint32_t field_idx, uint32_t tag_type);
  uint32_t (*meta_int_field)(void *raw, uint32_t target_kind, uint32_t id, uint32_t sub_idx,
                             uint32_t tag_type, uint32_t field_idx, int64_t *out_val);
  uint32_t (*meta_count_of)(void *raw, uint32_t target_kind, uint32_t id, uint32_t sub_idx,
                            uint32_t tag_type);
  uint32_t (*meta_str_field_nth)(void *raw, uint32_t target_kind, uint32_t id, uint32_t sub_idx,
                                 uint32_t tag_type, uint32_t nth, uint32_t field_idx,
                                 uint8_t *buf, size_t cap);
  uint32_t (*type_arg_alias_has_meta)(void *raw, uint32_t target_kind, uint32_t id, uint32_t sub_idx,
                                      uint32_t arg_idx, uint32_t tag_type);
  uint32_t (*target_has_nested_meta)(void *raw, uint32_t target_kind, uint32_t id, uint32_t sub_idx,
                                     uint32_t tag_type);
  uint32_t (*nested_meta_int_field)(void *raw, uint32_t target_kind, uint32_t id, uint32_t sub_idx,
                                    uint32_t tag_type, uint32_t field_idx, int64_t *out_val);

  /* Source text & context helpers */
  uint32_t (*span_eq)(void *raw, DynChkSpan span, const uint8_t *text, size_t len);
  uint32_t (*span_text)(void *raw, DynChkSpan span, uint8_t *buf, size_t cap);
  uint32_t (*span_strip_name)(void *raw, DynChkSpan span, uint8_t *buf, size_t cap);
  uint32_t (*span_flags)(void *raw, DynChkSpan span);
  uint32_t (*host_flags)(void *raw);

  /* Grouped multi-span diagnostics & fix-its */
  uint32_t (*emit_error)(void *raw, DynChkSpan span, const uint8_t *msg, size_t len);
  uint32_t (*emit_warn)(void *raw, DynChkSpan span, const uint8_t *msg, size_t len);
  void     (*emit_note)(void *raw, DynChkSpan span, const uint8_t *msg, size_t len);
  void     (*emit_diag_note)(void *raw, uint32_t diag_id, DynChkSpan span, const uint8_t *msg, size_t len);
  void     (*emit_diag_fix)(void *raw, uint32_t diag_id, DynChkSpan span,
                            const uint8_t *repl, size_t repl_len, uint32_t certain);

  /* Module path & dyn.dcf manifest capability queries (ABI v10) */
  uint32_t (*fn_module_path)(void *raw, uint32_t fn_id, uint8_t *buf, size_t cap);
  uint32_t (*dep_has_allow)(void *raw, const uint8_t *dep_ptr, size_t dep_len,
                            const uint8_t *cap_ptr, size_t cap_len);
  uint32_t (*module_has_allow)(void *raw, const uint8_t *mod_ptr, size_t mod_len,
                               const uint8_t *cap_ptr, size_t cap_len);

  /* Flat read-only node views & thread-pool parallel_for (ABI v12) */
  void     (*fn_view)(void *raw, DynChkFnSlice *out);
  void     (*local_view)(void *raw, DynChkLocalSlice *out);
  void     (*stmt_view)(void *raw, DynChkStmtSlice *out);
  void     (*expr_view)(void *raw, DynChkExprSlice *out);
  void     (*children_view)(void *raw, DynChkU32Slice *out);
  void     (*item_exprs_view)(void *raw, DynChkU32Slice *out);
  void     (*parallel_for)(void *raw, uint32_t count, void *user_data, DynCheckerParallelWorkerFn worker);
};

typedef void (*DynCheckerEntryFn)(const DynCheckerHost *host, void *raw);
typedef void (*DynCheckerSafeEntryFn)(const DynCheckerCtxArg *ctx);

/* Run all active pluggable checkers synchronously on the read-only typed AST. */
bool dyn_run_checkers(const DynAstProgram *ast, const DynSource *source, unsigned *errors);

/* Run active pluggable checkers asynchronously on a background thread (parallel with ties/vet). */
typedef struct DynCheckerAsync DynCheckerAsync;
DynCheckerAsync *dyn_checkers_start_async(const DynAstProgram *ast, const DynSource *source);
bool dyn_checkers_finish_async(DynCheckerAsync *handle, unsigned *errors);

#endif
