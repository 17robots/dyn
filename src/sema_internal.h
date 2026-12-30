#ifndef DYN_SEMA_INTERNAL_H
#define DYN_SEMA_INTERNAL_H

#include "sema.h"
#include "dyn_pool.h"
#include "asm.h"
#include "dyn_symbols.h"
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#endif

typedef enum {
  SEMA_CT_INT,
  SEMA_CT_FIELD,
  SEMA_CT_VARIANT,
  SEMA_CT_EXPR
} SemaComptimeKind;
typedef struct {
  DynSpan name;
  SemaComptimeKind kind;
  DynType type;
  DynType owner_type;
  uint32_t member_index;
  uint32_t rel_index;
  uint64_t int_value;
  bool is_signed;
  DynExprId expr_id;
} SemaComptimeVar;
#define DYN_COMPTIME_MAX_EXPANDED_STMTS 16384u
#define DYN_COMPTIME_VET_THRESHOLD 256u
typedef struct {
  uint32_t *buckets, *next, *mods;
  size_t mask;
  bool has_prelude;
} SemaNames;
typedef struct {
  DynAstProgram *program;
  unsigned pointer_bytes;
  SemaNames functions, globals, locals;
  size_t indexed_locals;
  uint32_t current_function, block_depth;
  DynType current_return_type;
  uint32_t *active_loops;
  size_t active_loop_count, active_loop_capacity;
  bool last_endless;
  struct SemaHoist { DynExprId call, init; uint32_t local, stmt, local_stmt; } *hoists;
  size_t hoist_count, hoist_capacity;
  uint32_t defer_depth;
  struct SemaYieldFrame {
    DynType expected;
    DynType inferred;
    uint32_t block_depth;
    uint32_t region_depth;
    uint32_t defer_depth;
    uint32_t yield_stmt_start;
    bool has_yield;
    bool forbid_yield;
    bool saw_error;
    bool inferred_untyped;
  } yield_stack[32];
  uint32_t yield_depth;
  uint32_t *yield_stmts;
  size_t yield_stmt_count, yield_stmt_capacity;
  bool union_pattern;
  bool in_case_pattern;
  bool in_cond_and;
  bool in_if_ne_guard;
  uint32_t cond_locals[64];
  uint32_t cond_local_count;
  bool allow_fallible;
  uint32_t asm_written;
  bool asm_ok, asm_writes_sp, asm_ends_flow;
  DynSpan asm_sp_span;
  bool function_writes_sp;
  DynSpan function_sp_span;
  DynExprId method_target;
  bool method_target_set;
  uint32_t method_argument_count;
  struct {
    uint32_t local_id;
    uint32_t depth;
    uint32_t owner_local;
    bool is_caller_param;
    bool is_fixed_buffer;
  } region_stack[64];
  uint32_t region_depth;
  struct {
    uint32_t borrow_local;
    uint32_t source_local;
    bool invalidated;
    bool is_enum;
  } borrows[64];
  uint32_t borrow_count;
  struct {
    DynExprId target;
    bool is_map;
  } iter_locks[32];
  uint32_t iter_lock_depth;
  SemaComptimeVar comptime_vars[64];
  uint32_t comptime_var_count;
  uint32_t comptime_expanded_stmts;
  bool comptime_budget_exceeded;
  DynSpan comptime_first_unroll_span;
  struct {
    DynSpan name;
    DynType type;
  } local_aliases[32];
  uint32_t local_alias_count;
  struct {
    DynSpan span;
    uint64_t iter;
    uint64_t total;
  } comptime_for_stack[32];
  uint32_t comptime_for_depth;
  bool discard_catch;
  DynType expected_fallible_ok;
} Sema;

#define SEMA_HOIST_PENDING UINT32_MAX
#define SEMA_HOIST_DROPPED (UINT32_MAX - 1)

typedef struct {
  DynSpan span;
  char desc[256];
} SemaComptimeFrame;

typedef struct {
  bool assert_failed;
  bool has_origin;
  DynSpan origin;
  uint32_t instance;
  char gap_module[4096];
  bool has_member_override;
  DynSpan member_target_span;
  DynSpan member_override_span;
  SemaComptimeFrame comptime_stack[16];
  uint32_t comptime_depth;
} SemaReport;

typedef struct SemaWork SemaWork;
extern DYN_THREAD_LOCAL SemaReport sema_report;
extern DYN_THREAD_LOCAL SemaWork *sema_work;

#define SEMA_SERIAL_ONLY(fail) do { if (sema_work) { sema_work_abort(); fail; } } while (0)

typedef struct {
  uint32_t stack[16];
  uint32_t *data;
  uint32_t count, cap;
} ErrStmtBuf;

typedef struct {
  Sema *sema;
  DynAstProgram *a;
  const DynSource *s;
  uint32_t fn_id;
  bool oom;

  uint32_t fn_init;
  uint32_t fn_init_buffer;
  uint32_t fn_leave;
  uint32_t fn_new;
  uint32_t fn_ensure;
  uint32_t fn_destroy;
  uint32_t fn_pin;
  uint32_t fn_unpin;
  uint32_t fn_alloc;
  uint32_t fn_try_alloc;
  uint32_t fn_set_zero_on_exit;
  uint32_t fn_alloc_buf;
  uint32_t fn_realloc_buf;
  uint32_t fn_free_buf;
  uint32_t fn_clear;
  uint32_t fn_memmove;
  uint32_t fn_map_seed;
  uint32_t fn_hash_bytes;
  uint32_t fn_bytes_eq;

  struct {
    uint32_t local_id;
    uint32_t owner_local;
  } active[64];
  uint32_t active_depth;

  uint32_t hoisted_owners[32];
  uint32_t hoisted_count;
  uint32_t in_defer;

  bool *skip_auto_drop;
  size_t skip_auto_drop_cap;
} RegLower;

typedef struct {
  bool valid, overflow;
  int64_t value;
} ConstantInt;
typedef struct {
  bool valid, overflow;
  uint64_t value;
} ConstantUInt;

/* sema.c exports */
DynType sema_check_expr(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s, unsigned *errors, DynType expected);
DynExprId sema_convert_expr(DynAstProgram *a, DynExprId source, DynType target);
bool sema_can_convert(Sema *sema, DynAstProgram *a, DynType from, DynType to);
void sema_error_out_of_memory(DynSpan span, const DynSource *s, unsigned *e);
void sema_note_span(DynSpan span, const DynSource *s, const char *m);
bool sema_signed_int(Sema *sema, DynType t);
uint32_t sema_find_local(Sema *sema, DynAstProgram *a, DynSpan name, const DynSource *s);
const SemaComptimeVar *sema_find_comptime_var(const Sema *sema, DynSpan name, const DynSource *s);
const char *sema_local_name_conflict(Sema *sema, DynAstProgram *a, DynSpan name, const DynSource *s, bool binding);
uint32_t sema_find_global_name(Sema *sema, DynAstProgram *a, DynSpan name, const DynSource *s);
bool sema_range_bound_literal(Sema *sema, DynAstProgram *a, DynExprId id, const DynSource *s);
uint32_t sema_expr_enum(DynAstProgram *a, DynExprId id, const DynSource *s);
bool sema_lossless(Sema *sema, DynType from, DynType to);
uint32_t sema_error_members(const DynAstProgram *a, DynType t, DynType out[64]);
DynExprId sema_assert_operand(DynAstProgram *a, DynExprId id);
int sema_assert_value(DynAstProgram *a, DynExprId id, unsigned depth);
ConstantInt sema_constant_int_at(DynAstProgram *a, DynExprId id, unsigned follow);
ConstantUInt sema_constant_uint_at(DynAstProgram *a, DynExprId id, unsigned follow);
uint64_t sema_reflection_type_id(const DynAstProgram *a, DynType type);
bool sema_expr_is_lvalue(const DynAstProgram *a, DynExprId id);
bool sema_mutable_case_subject(DynAstProgram *a, DynExprId id);
bool sema_block(Sema *sema, DynAstProgram *a, uint32_t start, uint32_t count, const DynSource *s, unsigned *errors, bool scoped);
bool sema_discard_name(DynSpan n, const DynSource *s);
DynAstStruct *sema_dyn_array_info(DynAstProgram *a, DynType t);
void sema_error_span(DynSpan span, const DynSource *s, unsigned *e, const char *m);
void sema_error_format(DynSpan span, const DynSource *s, unsigned *e, const char *format, ...);
bool sema_expr_captures_thread_local(const DynAstProgram *a, DynExprId id, unsigned guard);
void sema_expr_region_info(const Sema *sema, DynAstProgram *a, DynExprId id, uint32_t *out_depth, uint32_t *out_owner, unsigned guard);
bool sema_global_storage(DynAstProgram *a, DynExprId id);
bool sema_integer(Sema *sema, DynType t);
bool sema_lvalue_const(DynAstProgram *a, DynExprId id);
DynAstStruct *sema_map_info(DynAstProgram *a, DynType t);
DynAstPointer *sema_pointer_info(DynAstProgram *a, DynType t);
uint32_t sema_prelude_function(DynAstProgram *a, const DynSource *s, const char *name);
bool sema_pure_operand(const DynAstProgram *a, DynExprId id, unsigned depth);
bool sema_reserve_local(DynAstProgram *a);
void sema_check_function(Sema *sema, DynAstProgram *a, const DynSource *s, unsigned *errors, uint32_t f);
void sema_emit_tie_note(const DynAstProgram *a, const DynAstFn *fn, uint8_t kind, uint8_t own_idx, uint8_t dep_idx, bool inferred, DynExprId dep_e, const DynSource *s);
uint32_t sema_expr_root_local(const DynAstProgram *a, DynExprId id);
uint32_t sema_find_enum(DynAstProgram *a, DynSpan name, const DynSource *s);
uint32_t sema_find_field(DynAstProgram *a, uint32_t sid, DynSpan name, const DynSource *s);
uint32_t sema_find_struct(DynAstProgram *a, DynSpan name, const DynSource *s);
uint32_t sema_find_variant(DynAstProgram *a, uint32_t eid, DynSpan name, const DynSource *s);
DynType sema_intern_array(DynAstProgram *a, DynType element, uint64_t length);
DynType sema_intern_fn_type_full(DynAstProgram *a, const DynType *params, uint32_t count, DynType result, bool variadic, bool in_region);
DynType sema_intern_pointer(DynAstProgram *a, DynType pointee, bool is_const);
DynType sema_intern_slice(DynAstProgram *a, DynType element, bool is_const);
DynExprId sema_push_expr(DynAstProgram *a, DynAstExpr e);
uint32_t sema_struct_region_field(DynAstProgram *a, DynType t);
void sema_type_hashes_reset(void);
uint64_t sema_type_layout(Sema *sema, DynAstProgram *a, DynType t, bool alignment);
bool sema_span_is(DynSpan p, const DynSource *s, const char *name);
DynExprId sema_struct_compare_fields(DynAstProgram *a, DynType type, DynExprId left, DynExprId right,
                                     bool equal, DynSpan span, unsigned depth);
void sema_thread_arg_lifetime(const Sema *sema, DynAstProgram *a, DynExprId id, uint32_t *out_depth, uint32_t *out_owner, bool *out_stack_local, unsigned guard);
bool sema_type_has_pointers(DynAstProgram *a, DynType t, unsigned depth);
bool sema_type_has_region_drop(DynAstProgram *a, DynType t, unsigned depth);
bool sema_type_is_error_union(const DynAstProgram *a, DynType t);
bool sema_type_is_fallible(const DynAstProgram *a, DynType t);
bool sema_type_unique_bytes(Sema *sema, DynAstProgram *a, DynType t, unsigned depth);
DynExprId sema_typed_binary(DynAstProgram *a, DynOperator op, DynType type, DynExprId left, DynExprId right, DynSpan span);
DynExprId sema_typed_cast(DynAstProgram *a, DynExprId value, DynType type, DynSpan span);
DynExprId sema_typed_int(DynAstProgram *a, DynType type, uint64_t value, DynSpan span);
DynType sema_underlying_type(DynAstProgram *a, DynType t);
bool sema_vet_path_skipped(const char *path);
void sema_vet_note(const DynSource *s, DynSpan span, bool raw_note, const char *message);
void sema_display_type_name(DynAstProgram *a, DynType t, const DynSource *s, char *out, size_t capacity);
bool sema_type_is_nocopy(DynAstProgram *a, DynType t, unsigned depth);
bool sema_type_is_send(DynAstProgram *a, const DynSource *s, DynType t, unsigned depth);
bool sema_type_is_sync(DynAstProgram *a, const DynSource *s, DynType t, unsigned depth);
bool sema_struct_is_trusted_sync(DynAstProgram *a, const DynSource *s, uint32_t sid, unsigned depth);
DynAstSlice *sema_slice_info(DynAstProgram *a, DynType t);

/* sema_errors.c exports */
void el_buf_free(ErrStmtBuf *b);
void el_buf_init(ErrStmtBuf *b);
bool el_buf_push(ErrStmtBuf *b, uint32_t stmt_id, DynAstProgram *a);
bool el_relocate_fn_locals(DynAstProgram *a, uint32_t fn_id);
bool el_reserve_children(DynAstProgram *a, size_t extra);
bool el_reserve_item(DynAstProgram *a);
bool el_reserve_stmt(DynAstProgram *a);
void sema_lower_errors_all(Sema *sema, DynAstProgram *a, const DynSource *s);

/* sema_regions.c exports */
bool sema_struct_has_defaults(DynAstProgram *a, DynType type, unsigned depth);
DynExprId sema_fresh_struct(DynAstProgram *a, DynType type, DynSpan span);
DynExprId rl_active_reg(RegLower *rl, DynSpan span);
DynExprId rl_addr(RegLower *rl, DynExprId place, DynSpan span);
DynExprId rl_bool(RegLower *rl, bool val, DynSpan span);
DynExprId rl_call(RegLower *rl, uint32_t fn_id, const DynExprId *args, uint32_t argc, DynType ret, DynSpan span);
DynExprId rl_cast(RegLower *rl, DynExprId value, DynType target, DynSpan span);
void rl_commit_children(RegLower *rl, const ErrStmtBuf *buf, uint32_t *out_start, uint32_t *out_count);
void rl_emit_destroy_place(RegLower *rl, ErrStmtBuf *out, DynExprId ptr_expr, DynType t, DynSpan span, unsigned depth);
DynExprId rl_field(RegLower *rl, DynExprId base, uint32_t field_idx, DynType ftype, DynSpan span);
DynExprId rl_index(RegLower *rl, DynExprId base, DynExprId idx, DynType elem, DynSpan span);
DynExprId rl_int(RegLower *rl, DynType type, uint64_t val, DynSpan span);
DynExprId rl_len(RegLower *rl, DynExprId slice_or_str, DynSpan span);
void rl_lower_block(RegLower *rl, uint32_t start, uint32_t count, ErrStmtBuf *out);
DynExprId rl_lower_expr(RegLower *rl, ErrStmtBuf *pre, DynExprId id);
void rl_mark_skip_drop(RegLower *rl, uint32_t local_id);
DynExprId rl_name(RegLower *rl, uint32_t local_id, DynType type, DynSpan span);
uint32_t rl_new_local(RegLower *rl, DynType type);
DynExprId rl_nil(RegLower *rl, DynType type, DynSpan span);
DynExprId rl_push_expr(RegLower *rl, DynAstExpr e);
uint32_t rl_push_stmt(RegLower *rl, DynAstStmt st);
uint32_t rl_stmt_assign_local(RegLower *rl, uint32_t local_id, DynExprId val, DynSpan span);
uint32_t rl_stmt_assign_target(RegLower *rl, DynExprId target, DynExprId val, DynSpan span);
uint32_t rl_stmt_expr(RegLower *rl, DynExprId expr, DynSpan span);
uint32_t rl_stmt_local(RegLower *rl, uint32_t local_id, DynType type, DynExprId init, DynSpan span);
void rl_emit_panic_if(RegLower *rl, ErrStmtBuf *pre, DynExprId cond, const char *msg, DynSpan span);
void sema_lower_regions_all(Sema *sema, DynAstProgram *a, const DynSource *s);

/* sema_maps.c exports */
DynExprId rl_bin(RegLower *rl, DynOperator op, DynType type, DynExprId left, DynExprId right, bool wrap, DynSpan span);
uint32_t rl_if_stmt(RegLower *rl, DynExprId cond, const ErrStmtBuf *then_buf, const ErrStmtBuf *else_buf, DynSpan span);
DynExprId rl_map_clear(RegLower *rl, ErrStmtBuf *pre, DynExprId map_ptr_e, DynSpan span);
DynExprId rl_map_delete(RegLower *rl, ErrStmtBuf *pre, DynExprId map_ptr_e, DynExprId key_e, DynType res_t, DynSpan span);
void rl_map_destroy(RegLower *rl, ErrStmtBuf *out, DynExprId ptr_expr, const DynAstStruct *mp, DynSpan span, unsigned depth);
void rl_map_ensure_cap(RegLower *rl, ErrStmtBuf *pre, uint32_t mptr_loc, DynType mptr_t, const DynAstStruct *mp, DynExprId want_len_e, uint32_t ok_loc, DynSpan span);
void rl_map_for(RegLower *rl, uint32_t stmt_id, ErrStmtBuf *dst);
DynExprId rl_map_set(RegLower *rl, ErrStmtBuf *pre, DynExprId map_e, DynExprId key_e, DynExprId val_e, DynSpan span);
DynExprId rl_map_lookup(RegLower *rl, ErrStmtBuf *pre, DynExprId map_e, DynExprId key_e, DynType result_t, int mode, bool is_const, DynSpan span);

/* sema_parallel.c exports */
uint32_t sema_parallel(Sema *sema, DynAstProgram *a, const DynSource *s, unsigned *errors);
unsigned sema_parallel_workers(const DynAstProgram *a, const DynSource *s);
void sema_work_abort(void);
void sema_work_created(unsigned kind, uint32_t index);
void sema_work_out_of_memory(void);

/* sema_ties.c exports */
void sema_infer_and_check_ties(Sema *sema, DynAstProgram *a, const DynSource *s, unsigned *errors);
void sema_check_call_exclusivity(DynAstProgram *a, const DynSource *s, unsigned *errors);

/* sema_vet.c exports */
void sema_correctness_warn(const DynSource *s, DynSpan span, const char *message);
bool sema_vet_span_no_race_check(const DynSource *s, DynSpan span);
void sema_vet_concurrency(DynAstProgram *a, const DynSource *s, unsigned *errors);
void sema_run_correctness_passes(DynAstProgram *a, const DynSource *s);
void sema_run_vet_passes(Sema *sema, DynAstProgram *a, const DynSource *s);

/* sema_borrow.c exports */
void sema_invalidate_borrows(Sema *sema, uint32_t source_local);
void sema_check_iter_mutation(const Sema *sema, const DynAstProgram *a, const DynSource *s, DynExprId mut_target, DynSpan span, unsigned *errors);
void sema_check_iter_mutation_root(const Sema *sema, const DynAstProgram *a, const DynSource *s, uint32_t local_id, uint32_t global_id, DynSpan span, unsigned *errors);
void sema_clear_borrows_for(Sema *sema, uint32_t borrow_local);
void sema_record_borrow_kind(Sema *sema, uint32_t borrow_local, uint32_t source_local, bool is_enum);
void sema_record_borrow(Sema *sema, uint32_t borrow_local, uint32_t source_local);
bool sema_type_invalidates_borrows(DynAstProgram *a, DynType t, unsigned depth);
void sema_record_expr_borrows(Sema *sema, DynAstProgram *a, uint32_t borrow_local, DynExprId id, unsigned depth);
bool sema_expr_borrows_local(const Sema *sema, DynAstProgram *a, DynExprId id, uint32_t source_local, unsigned depth);
void sema_check_call_borrows(Sema *sema, DynAstProgram *a, DynExprId id, uint32_t fn, uint32_t count, const DynSource *s, unsigned *errors);
bool sema_region_is_active_local(const Sema *sema, const DynAstProgram *a, DynExprId id, bool *is_fixed);
void sema_check_thread_spawn_escape(Sema *sema, DynAstProgram *a, DynExprId id, uint32_t fn, const DynSource *s, unsigned *errors);
void sema_check_region_options(Sema *sema, DynAstProgram *a, DynExprId cfg_id, const DynSource *s, unsigned *errors);
bool sema_returns_local_address(Sema *sema, DynAstProgram *a, DynExprId id);
bool sema_yields_inner_local_address(Sema *sema, DynAstProgram *a, DynExprId id, uint32_t outer_depth);
void sema_vet_local_escape(Sema *sema, DynAstProgram *a, const DynSource *s, const DynAstStmt *st);

/* sema_comptime.c exports */
DynType sema_eval_type_id_cb(void *ctx, void *prog, DynExprId expr, const DynSource *s, unsigned *errors);
bool sema_expand_comptime_if(Sema *sema, DynAstProgram *a, uint32_t stmt_id, const DynSource *s, unsigned *errors);
bool sema_expand_comptime_for(Sema *sema, DynAstProgram *a, uint32_t stmt_id, const DynSource *s, unsigned *errors);
bool sema_case_v2(Sema *sema, DynAstProgram *a, DynAstStmt *st, const DynSource *s, unsigned *errors);

/* sema_ctfe.c exports */
bool sema_ctfe_eval_expr(Sema *sema, DynAstProgram *a, DynExprId expr_id, DynType target_type,
                         const DynSource *s, unsigned *errors, DynExprId *out_expr);

#endif
