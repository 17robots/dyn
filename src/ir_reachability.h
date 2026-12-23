#ifndef DYN_IR_REACHABILITY_H
#define DYN_IR_REACHABILITY_H

#include "ir.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
  const DynIrProgram *ir;
  bool *live;
  bool *globals; /* optional: when set, only referenced globals are live */
  const unsigned char *kept_globals; /* optional: nonzero entries are roots (a board's placed globals) */
  unsigned char *expressions, *statements;
  unsigned char *case_arms; /* optional: when set, dead `case any` arms stay 0 */
  bool called_foreign; /* foreign functions are live only when called (Wasm imports) */
  size_t prelude_end;  /* functions below prelude_end are only live when called, never automatic all_roots */
  uint32_t *queue;
  size_t count;
  DynType any_types[1024];
  size_t any_type_count;
  uint32_t any_cases[128];
  size_t any_case_count;
  bool any_all, any_zero;
  /* any_reflect: live code rewrites an any's bytes, as reflect.point does.
     Such an any holds a type a TypeInfo names: a boxed type, a type that
     live code describes with #typeof(T) (reflected), or a type inside one
     of them (a field, element, pointee, payload, argument or result). */
  bool any_reflect;
  DynType reflected[256];
  size_t reflected_count;
  /* TypeInfo's struct type and the dyn_builtin_types table, whose entries
     describe boxed types; reading the table does not reflect a type. */
  DynType type_info;
  uint64_t type_table;
  bool in_type_table;
  /* Lazy per-type memo tables for reachable_type_has_any / reachable_type_refs_any:
     0 = unknown, bit 0/1 = has_any (1=false, 2=true), bit 2/3 = refs_any (4=false, 8=true). */
  uint8_t *struct_any, *enum_any, *pointer_any, *slice_any, *array_any;
} DynIrReachability;

bool dyn_ir_reachable_collect(DynIrReachability *p, bool public_roots, bool all_roots);

#endif
