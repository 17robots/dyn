#ifndef DYN_PROFILE_H
#define DYN_PROFILE_H
/* Profile points (--profile-generate, --profile-use): what an instrumented
   program counts in a function, in a preorder walk of its body. The entry
   counts calls; an if counts its body and its else (two counters), a for
   its body, a case each arm. Both builds walk the IR after scalar folding
   and before inlining (src/native_opt.c), so the points line up. The
   backend numbers the counters (src/backend/driver.c profile_setup); the
   use build reads them back (native_opt.c profile_use_read). */
#include "ir.h"
#include <stdbool.h>
#include <stdint.h>
enum { DYN_PROFILE_ENTRY, DYN_PROFILE_IF, DYN_PROFILE_FOR, DYN_PROFILE_CASE };
typedef struct {
  uint32_t statement; /* UINT32_MAX for the entry */
  uint32_t counters;
  uint8_t kind;
} DynProfilePoint;
/* Whether f is instrumented: a body the backend emits. */
static inline bool dyn_profile_instrumented(const DynIrProgram *ir, const DynIrFunction *f) {
  size_t index = (size_t)(f - ir->functions);
  return !f->foreign && !f->generic && !f->asm_only && (!ir->live.functions || ir->live.functions[index]);
}
static inline uint64_t dyn_profile_mix(uint64_t hash, uint64_t value) {
  return (hash ^ value) * UINT64_C(0x100000001b3);
}
static inline bool dyn_profile_walk(const DynIrProgram *ir, uint32_t start, uint32_t count, DynProfilePoint *points,
                         uint32_t capacity, uint32_t *n, uint64_t *shape, unsigned depth) {
  if (depth > 256 || (uint64_t)start + count > ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) return false;
    const DynIrStmt *s = &ir->statements[id];
    *shape = dyn_profile_mix(*shape, (uint64_t)s->kind + 1);
    uint8_t kind = s->kind == DYN_STMT_IF ? DYN_PROFILE_IF : s->kind == DYN_STMT_FOR ? DYN_PROFILE_FOR
                 : s->kind == DYN_STMT_CASE ? DYN_PROFILE_CASE : DYN_PROFILE_ENTRY;
    if (kind != DYN_PROFILE_ENTRY) {
      uint32_t counters = kind == DYN_PROFILE_IF ? 2 : kind == DYN_PROFILE_FOR ? 1 : s->case_arm_count;
      if (*n >= capacity) return false;
      points[(*n)++] = (DynProfilePoint){.statement = id, .counters = counters, .kind = kind};
      *shape = dyn_profile_mix(dyn_profile_mix(*shape, kind), counters);
    }
    if (!dyn_profile_walk(ir, s->body_start, s->body_count, points, capacity, n, shape, depth + 1) ||
        !dyn_profile_walk(ir, s->else_start, s->else_count, points, capacity, n, shape, depth + 1))
      return false;
    if (s->kind == DYN_STMT_CASE) {
      if ((uint64_t)s->case_arm_start + s->case_arm_count > ir->case_arm_count) return false;
      for (uint32_t j = 0; j < s->case_arm_count; ++j) {
        const DynIrCaseArm *arm = &ir->case_arms[s->case_arm_start + j];
        if (!dyn_profile_walk(ir, arm->body_start, arm->body_count, points, capacity, n, shape, depth + 1)) return false;
      }
    }
  }
  return true;
}
static inline uint32_t dyn_profile_points(const DynIrProgram *ir, const DynIrFunction *f, DynProfilePoint *points, uint32_t capacity,
                            uint64_t *shape) {
  uint32_t n = 0;
  *shape = UINT64_C(0xcbf29ce484222325);
  if (!capacity) return UINT32_MAX;
  points[n++] = (DynProfilePoint){.statement = UINT32_MAX, .counters = 1, .kind = DYN_PROFILE_ENTRY};
  if (!dyn_profile_walk(ir, f->body_start, f->body_count, points, capacity, &n, shape, 0)) return UINT32_MAX;
  *shape = dyn_profile_mix(*shape, n);
  return n;
}
#endif
