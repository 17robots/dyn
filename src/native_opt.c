/* ---- Whole-program / interprocedural IR optimizer (native_opt.c) ----
 *
 * Boundary with the per-function SSA backend (src/backend/ssa_*.c):
 *   native_opt.c owns whole-program, cross-function passes over DynIrProgram
 *   that run once before backend code generation (shared by native and Wasm):
 *     1. Cross-function / const-global constant folding & pre-inline dead-branch
 *        pruning (so inline cost budgets and reachability see folded constants).
 *     2. Profile ingestion (--profile-use / sample profiles) attaching block
 *        hints and site weights to IR statements and case arms.
 *     3. Priority-ranked inlining, partial cold-guard expansion, dispatch-from-
 *        inlined-case, indirect-call devirtualization, and uniform-parameter
 *        propagation.
 *     4. Whole-program call-graph summaries (readonly_fn, nonnull_params,
 *        nonnull/aligned struct fields) consumed by per-function SSA passes.
 *
 *   Intraprocedural scalar, memory/SROA, loop, CSE/GVN, range-proving,
 *   register allocation, and target lowering passes belong exclusively in
 *   src/backend/ssa_*.c — do not add per-function scalar rewrites here.
 */
#include "native_opt.h"
#include "profile.h"
#include "dyn_timing.h"
#if defined(DYN_COMPILER_BUILD) && !defined(_WIN32)
#include "dyn_pool.h"
#include <stdatomic.h>
#endif
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_backend_intrinsic(const DynIrFunction *f) {
  return f->math_intrinsic != DYN_MATH_INTRINSIC_NONE ||
         (f->name && !strcmp(f->name, "dyn_region_thread_token_internal"));
}

/* Conservative scalar evaluation: failure means retain the original runtime
   expression, including its checks and cleanup. No host signed overflow. */
typedef struct {
  const DynIrProgram *ir;
  unsigned level, pointer_bits, remaining;
  const DynIrFunction *function;
  const uint64_t *arguments;
  const uint64_t *samples;
} Eval;
static unsigned width(Eval *c, DynType t) {
  switch (t) {
  case DYN_TYPE_BOOL:
    return 1;
  case DYN_TYPE_I8:
  case DYN_TYPE_U8:
    return 8;
  case DYN_TYPE_I16:
  case DYN_TYPE_U16:
    return 16;
  case DYN_TYPE_I32:
  case DYN_TYPE_U32:
    return 32;
  case DYN_TYPE_I64:
  case DYN_TYPE_U64:
    return 64;
  case DYN_TYPE_ISIZE:
  case DYN_TYPE_USIZE:
    return c->pointer_bits;
  default:
    return 0;
  }
}
static bool signed_type(DynType t) {
  return (t >= DYN_TYPE_I8 && t <= DYN_TYPE_I64) || t == DYN_TYPE_ISIZE;
}
static uint64_t normalize(uint64_t x, unsigned bits, bool sign) {
  uint64_t mask = UINT64_MAX >> (64 - bits), high = UINT64_C(1) << (bits - 1);
  x &= mask;
  return sign && (x & high) ? x | ~mask : x;
}
static bool value(Eval *c, DynExprId id, uint64_t *out, unsigned depth) {
  if (depth > 64 || !c->remaining || id >= c->ir->expression_count)
    return false;
  --c->remaining;
  const DynIrExpr *e = &c->ir->expressions[id];
  unsigned bits = width(c, e->type);
  if (!bits)
    return false;
  bool sign = signed_type(e->type);
  uint64_t a, b, r = 0, mask = UINT64_MAX >> (64 - bits),
                 high = UINT64_C(1) << (bits - 1);
  if (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_CHAR ||
      e->kind == DYN_EXPR_BOOL) {
    *out = normalize(e->kind == DYN_EXPR_BOOL ? e->boolean : e->integer, bits,
                     sign);
    return true;
  }
  if (e->kind == DYN_EXPR_NAME) {
    if (c->function) {
      for (unsigned i = 0; i < c->function->param_count; ++i)
        if (c->ir->params[c->function->param_start + i].local_id ==
            e->integer) {
          *out = c->arguments[i];
          return true;
        }
      return false;
    }
    if (c->level < 2 || e->integer >= c->ir->local_count ||
        !c->ir->unstable_locals || c->ir->unstable_locals[e->integer] ||
        !c->ir->local_statements)
      return false;
    uint32_t st = c->ir->local_statements[e->integer];
    return st && st <= c->ir->statement_count &&
           value(c, c->ir->statements[st - 1].expression, out, depth + 1);
  }
  if (e->kind == DYN_EXPR_GLOBAL) {
    if (e->integer >= c->ir->global_count)
      return false;
    const DynIrGlobal *g = &c->ir->globals[e->integer];
    return g->is_const && !g->foreign && g->initializer != DYN_NO_EXPR &&
           g->type == e->type && value(c, g->initializer, out, depth + 1);
  }
  if (e->kind == DYN_EXPR_CALL && c->level >= 3 && !c->function &&
      e->integer < c->ir->function_count) {
    const DynIrFunction *f = &c->ir->functions[e->integer];
    if (f->foreign || f->variadic || f->body_count != 1 ||
        f->param_count > 32 || f->param_count != e->item_count ||
        f->body_start >= c->ir->child_count || is_backend_intrinsic(f))
      return false;
    const DynIrStmt *s = &c->ir->statements[c->ir->children[f->body_start]];
    if (s->kind != DYN_STMT_RETURN)
      return false;
    uint64_t args[32];
    for (unsigned i = 0; i < f->param_count; ++i)
      if (!value(c, c->ir->items[e->item_start + i].expression, &args[i],
                 depth + 1))
        return false;
    Eval nested = *c;
    nested.function = f;
    nested.arguments = args;
    if (c->samples)
      nested.remaining = c->samples[e->integer] >= 100 ? 1024 : 16;
    bool ok = value(&nested, s->expression, out, depth + 1);
    return ok;
  }
  if (e->kind == DYN_EXPR_UNARY) {
    if (!value(c, e->left, &a, depth + 1))
      return false;
    a &= mask;
    if (e->op == DYN_OP_NOT)
      r = !a;
    else if (e->op == DYN_OP_BIT_NOT)
      r = ~a;
    else if (e->op == DYN_OP_NEG) {
      if (!e->wrap && (sign ? a == high : a != 0))
        return false;
      r = 0 - a;
    } else
      return false;
  } else if (e->kind == DYN_EXPR_BINARY) {
    if (!value(c, e->left, &a, depth + 1))
      return false;
    if (e->op == DYN_OP_LOGICAL_AND && !a) {
      *out = 0;
      return true;
    }
    if (e->op == DYN_OP_LOGICAL_OR && a) {
      *out = 1;
      return true;
    }
    if (!value(c, e->right, &b, depth + 1))
      return false;
    const DynIrExpr *left = &c->ir->expressions[e->left];
    unsigned operand_bits = width(c, left->type);
    if (e->op == DYN_OP_SHL || e->op == DYN_OP_SHR) {
      /* Counts are masked to the left operand's width; the count may have
         another integer type. */
      if (operand_bits != bits || bits < 8)
        return false;
      unsigned n = (unsigned)(b & (bits - 1));
      a &= mask;
      if (e->op == DYN_OP_SHL) {
        r = (a << n) & mask;
        int64_t back = (int64_t)normalize(r, bits, sign);
        uint64_t undone = sign ? (uint64_t)(back >> n) & mask : r >> n;
        if (undone != a && !e->wrap)
          return false;
      } else {
        r = a >> n;
        if (sign && (a & high))
          r = (r | ~(mask >> n)) & mask;
      }
      *out = normalize(r, bits, sign);
      return true;
    }
    if (!operand_bits || left->type != c->ir->expressions[e->right].type)
      return false;
    uint64_t omask = UINT64_MAX >> (64 - operand_bits),
             ohigh = UINT64_C(1) << (operand_bits - 1);
    bool osign = signed_type(left->type), overflow = false;
    a &= omask;
    b &= omask;
    switch (e->op) {
    case DYN_OP_ADD:
      r = (a + b) & mask;
      overflow = sign ? (~(a ^ b) & (a ^ r) & high) != 0 : b > mask - a;
      break;
    case DYN_OP_SUB:
      r = (a - b) & mask;
      overflow = sign ? ((a ^ b) & (a ^ r) & high) != 0 : a < b;
      break;
    case DYN_OP_MUL: {
      r = (a * b) & mask;
      uint64_t aa = sign && (a & high) ? (0 - a) & mask : a,
               bb = sign && (b & high) ? (0 - b) & mask : b;
      uint64_t limit = sign ? ((a ^ b) & high ? high : high - 1) : mask;
      overflow = bb && aa > limit / bb;
      break;
    }
    case DYN_OP_BIT_AND:
      r = a & b;
      break;
    case DYN_OP_BIT_OR:
      r = a | b;
      break;
    case DYN_OP_BIT_XOR:
      r = a ^ b;
      break;
    case DYN_OP_EQ:
      r = a == b;
      break;
    case DYN_OP_NE:
      r = a != b;
      break;
    case DYN_OP_LT:
      r = (osign ? (a ^ ohigh) : a) < (osign ? (b ^ ohigh) : b);
      break;
    case DYN_OP_LE:
      r = (osign ? (a ^ ohigh) : a) <= (osign ? (b ^ ohigh) : b);
      break;
    case DYN_OP_GT:
      r = (osign ? (a ^ ohigh) : a) > (osign ? (b ^ ohigh) : b);
      break;
    case DYN_OP_GE:
      r = (osign ? (a ^ ohigh) : a) >= (osign ? (b ^ ohigh) : b);
      break;
    case DYN_OP_LOGICAL_AND:
      r = a && b;
      break;
    case DYN_OP_LOGICAL_OR:
      r = a || b;
      break;
    default:
      return false;
    }
    if (overflow && !e->wrap)
      return false;
  } else
    return false;
  *out = normalize(r, bits, sign);
  return true;
}
/* LLVM text sample profiles have function:total:head headers and indented
   line[.discriminator]: count records. Binary/extended records are rejected;
   this backend uses function totals to budget constant-call specialization. */
static bool profile_number(char **cursor, uint64_t *out) {
  char *p = *cursor, *end;
  if (!isdigit((unsigned char)*p))
    return false;
  errno = 0;
  unsigned long long n = strtoull(p, &end, 10);
  if (errno || end == p)
    return false;
  *cursor = end;
  *out = (uint64_t)n;
  return true;
}
static bool profile_read(const char *path, const DynIrProgram *ir,
                         uint64_t *samples) {
  FILE *f = fopen(path, "r");
  if (!f)
    return false;
  char line[4096];
  bool header = false, ok = true;
  size_t records = 0;
  while (fgets(line, sizeof(line), f)) {
    size_t n = strlen(line);
    if (n == sizeof(line) - 1 && line[n - 1] != '\n') {
      ok = false;
      break;
    }
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r'))
      line[--n] = 0;
    if (!n)
      continue;
    char *p = line;
    uint64_t a, b;
    if (isspace((unsigned char)*p)) {
      if (!header) {
        ok = false;
        break;
      }
      while (isspace((unsigned char)*p))
        ++p;
      if (!profile_number(&p, &a)) {
        ok = false;
        break;
      }
      if (*p == '.') {
        ++p;
        if (!profile_number(&p, &b)) {
          ok = false;
          break;
        }
      }
      if (*p++ != ':') {
        ok = false;
        break;
      }
      while (isspace((unsigned char)*p))
        ++p;
      if (!profile_number(&p, &a)) {
        ok = false;
        break;
      }
    } else {
      char *colon = strchr(p, ':');
      if (!colon || colon == p) {
        ok = false;
        break;
      }
      *colon = 0;
      p = colon + 1;
      if (!profile_number(&p, &a) || *p++ != ':' || !profile_number(&p, &b)) {
        ok = false;
        break;
      }
      for (size_t i = 0; i < ir->function_count; ++i) {
        const DynIrFunction *fn = &ir->functions[i];
        if (!strcmp(line, fn->link_name ? fn->link_name : fn->name) ||
            !strcmp(line, fn->name))
          samples[i] = a;
      }
      header = true;
      ++records;
    }
    while (isspace((unsigned char)*p))
      ++p;
    if (*p) {
      ok = false;
      break;
    }
  }
  if (ferror(f))
    ok = false;
  fclose(f);
  return ok && records;
}
/* ---- Profiles: --profile-generate and --profile-use ----

   An instrumented program counts the points dyn_profile_points finds and
   writes them as text when main returns (runtime/support/profile.dyn):

     dyn-profile 1
     fn <symbol> <shape> <entries>
     i<point> <body> <else>
     l<point> <body>
     c<point> <arm> <arm> ...

   one fn record per instrumented function, its points in walk order. A use
   build reads the counts of each function whose symbol and shape (a hash of
   its statement kinds and points) match, and ignores the others. */
/* Counts read from a profile, by statement of the program being built:
   entries per function, and per statement the count of the region it runs
   in (UINT64_MAX where unknown). peak: a function's largest region count. */
typedef struct {
  uint64_t *entries, *peak, *regions;
  uint64_t program_peak;
  size_t matched, records;
} ProfileUse;
static void profile_use_free(ProfileUse *u) {
  free(u->entries); free(u->peak); free(u->regions);
  memset(u, 0, sizeof(*u));
}
typedef struct { uint32_t start, count, at; uint64_t region; } ProfileFrame;
/* Sets regions and hints from one function's counts. */
static void profile_apply(DynIrProgram *ir, ProfileUse *u, size_t function, const DynProfilePoint *points,
                          const uint64_t *counts, uint32_t n) {
  /* Walk in the same order; a stack of open regions gives each statement
     the count of the block it belongs to. */
  const DynIrFunction *f = &ir->functions[function];
  uint64_t entries = counts[0], peak = entries;
  u->entries[function] = entries;
  ProfileFrame stack[258];
  unsigned top = 0;
  uint32_t point = 1, counter = 1;
  stack[top++] = (ProfileFrame){f->body_start, f->body_count, 0, entries};
  while (top) {
    ProfileFrame *frame = &stack[top - 1];
    if (frame->at == frame->count) { --top; continue; }
    uint32_t id = ir->children[frame->start + frame->at++];
    DynIrStmt *s = &ir->statements[id];
    uint64_t region = frame->region;
    u->regions[id] = region;
    if (region > peak) peak = region;
    uint64_t body = region, otherwise = region;
    uint64_t *arms = NULL;
    if (point < n && points[point].statement == id) {
      const uint64_t *c = counts + counter;
      counter += points[point].counters;
      ++point;
      if (s->kind == DYN_STMT_IF) {
        body = c[0];
        otherwise = c[1];
        /* Both zero while the if ran: it was not counted (a constant
           condition); keep no hint. Also mark strongly skewed (< 1/64) arms
           cold so if-conversion skips cmov and layout moves them out-of-line. */
        if (region && c[0] + c[1]) {
          bool body_cold = !c[0] || c[0] < c[1] / 64;
          bool else_cold = !c[1] || c[1] < c[0] / 64;
          s->profile_hint = body_cold ? DYN_PROFILE_BODY_COLD : else_cold ? DYN_PROFILE_ELSE_COLD : 0;
        }
      } else if (s->kind == DYN_STMT_FOR) {
        body = c[0];
        if (region && !c[0]) s->profile_hint = DYN_PROFILE_BODY_COLD;
      } else if (s->kind == DYN_STMT_CASE) {
        arms = (uint64_t *)c;
        uint64_t total = 0;
        for (uint32_t j = 0; j < s->case_arm_count; ++j) total += c[j];
        for (uint32_t j = 0; j < s->case_arm_count; ++j)
          ir->case_arms[s->case_arm_start + j].profile_cold = region && total && (!c[j] || c[j] < total / 64);
      }
    }
    /* Pushed in reverse, so the walk visits body, else, then arms. */
    if (s->kind == DYN_STMT_CASE && top + s->case_arm_count < 256)
      for (uint32_t j = s->case_arm_count; j-- > 0;) {
        const DynIrCaseArm *arm = &ir->case_arms[s->case_arm_start + j];
        stack[top++] = (ProfileFrame){arm->body_start, arm->body_count, 0, arms ? arms[j] : region};
      }
    if (top + 2 > 256) return;
    if (s->else_count) stack[top++] = (ProfileFrame){s->else_start, s->else_count, 0, otherwise};
    if (s->body_count) stack[top++] = (ProfileFrame){s->body_start, s->body_count, 0, body};
  }
  u->peak[function] = peak;
  ir->functions[function].profile_weight = peak ? peak : entries;
  if (peak > u->program_peak) u->program_peak = peak;
  ++u->matched;
}
/* One line into *line, with its newline; -1 at the end of the file. */
static long profile_line(FILE *file, char **line, size_t *capacity) {
  size_t used = 0;
  for (int c; (c = fgetc(file)) != EOF;) {
    if (used + 2 > *capacity) {
      size_t grown = *capacity ? 2 * *capacity : 256;
      char *bigger = realloc(*line, grown);
      if (!bigger) return -1;
      *line = bigger;
      *capacity = grown;
    }
    (*line)[used++] = (char)c;
    if (c == '\n') break;
  }
  if (!used) return -1;
  (*line)[used] = 0;
  return (long)used;
}
static bool profile_text_number(char **cursor, uint64_t *out) {
  char *p = *cursor;
  while (*p == ' ') ++p;
  if (!isdigit((unsigned char)*p)) return false;
  errno = 0;
  unsigned long long value = strtoull(p, &p, 10);
  if (errno) return false;
  *out = value;
  *cursor = p;
  return true;
}
/* Reads path into u for ir. A malformed file is an error; a function whose
   record is missing or stale keeps its static estimates. */
static bool profile_use_read(const char *path, DynIrProgram *ir, ProfileUse *u, char *error, size_t error_size) {
  memset(u, 0, sizeof(*u));
  FILE *file = fopen(path, "rb");
  if (!file) { snprintf(error, error_size, "cannot read profile %s", path); return false; }
  size_t n = ir->function_count ? ir->function_count : 1;
  u->entries = malloc(n * sizeof(uint64_t));
  u->peak = calloc(n, sizeof(uint64_t));
  u->regions = malloc((ir->statement_count ? ir->statement_count : 1) * sizeof(uint64_t));
  /* Records by symbol: an open hash table of function indices. */
  size_t buckets = 16;
  while (buckets < 2 * n) buckets *= 2;
  uint32_t *table = malloc(buckets * sizeof(uint32_t));
  DynProfilePoint *points = malloc(65536 * sizeof(DynProfilePoint));
  uint64_t *counts = malloc(65536 * 4 * sizeof(uint64_t));
  char *line = NULL, *name_copy = NULL;
  size_t capacity = 0, name_capacity = 0;
  bool ok = u->entries && u->peak && u->regions && table && points && counts;
  if (ok) {
    for (size_t i = 0; i < n; ++i) u->entries[i] = UINT64_MAX;
    for (size_t i = 0; i < ir->statement_count; ++i) u->regions[i] = UINT64_MAX;
    memset(table, 0xff, buckets * sizeof(uint32_t));
    for (size_t i = 0; i < ir->function_count; ++i) {
      const DynIrFunction *f = &ir->functions[i];
      if (!dyn_profile_instrumented(ir, f)) continue;
      const char *name = f->symbol ? f->symbol : f->name;
      uint64_t h = UINT64_C(0xcbf29ce484222325);
      for (const char *c = name; *c; ++c) h = dyn_profile_mix(h, (unsigned char)*c);
      size_t at = h & (buckets - 1);
      while (table[at] != UINT32_MAX) at = (at + 1) & (buckets - 1);
      table[at] = (uint32_t)i;
    }
  }
  long length = ok ? profile_line(file, &line, &capacity) : -1;
  if (ok && (length < 0 || strcmp(line, "dyn-profile 1\n"))) {
    snprintf(error, error_size, "%s is not a Dyn profile (expected 'dyn-profile 1' first)", path);
    ok = false;
  }
  while (ok && (length = profile_line(file, &line, &capacity)) >= 0) {
    if (strncmp(line, "fn ", 3)) { snprintf(error, error_size, "%s: malformed profile record", path); ok = false; break; }
    char *p = line + 3, *space = strchr(p, ' ');
    if (!space) { snprintf(error, error_size, "%s: malformed profile record", path); ok = false; break; }
    *space = 0;
    char *name = p;
    p = space + 1;
    /* %XX escapes (spaces in instance symbols); see profile_setup. */
    char *to = name;
    for (char *from = name; *from; ++to) {
      unsigned value;
      if (*from == '%' && isxdigit((unsigned char)from[1]) && isxdigit((unsigned char)from[2]) &&
          sscanf(from + 1, "%2x", &value) == 1) {
        *to = (char)value;
        from += 3;
      } else *to = *from++;
    }
    *to = 0;
    /* The point lines reuse line. */
    size_t name_length = (size_t)(to - name) + 1;
    if (name_length > name_capacity) {
      char *bigger = realloc(name_copy, name_length);
      if (!bigger) { ok = false; break; }
      name_copy = bigger;
      name_capacity = name_length;
    }
    memcpy(name_copy, name, name_length);
    name = name_copy;
    char *end;
    errno = 0;
    uint64_t shape = strtoull(p, &end, 16);
    uint64_t entries;
    p = end;
    if (errno || !profile_text_number(&p, &entries)) { snprintf(error, error_size, "%s: malformed profile record", path); ok = false; break; }
    /* The point lines follow; read them into counts. */
    uint32_t used = 0, records = 0;
    counts[used++] = entries;
    bool fits = true;
    for (;;) {
      int c = fgetc(file);
      if (c == EOF) break;
      ungetc(c, file);
      if (c == 'f') break;
      if ((length = profile_line(file, &line, &capacity)) < 0) break;
      char *q = line + 1;
      if (line[0] != 'i' && line[0] != 'l' && line[0] != 'c') { ok = false; break; }
      while (isdigit((unsigned char)*q)) ++q;
      uint64_t value;
      while (profile_text_number(&q, &value)) {
        if (used < 65536 * 4) counts[used++] = value;
        else fits = false;
      }
      if (*q != '\n') { ok = false; break; }
      ++records;
    }
    if (!ok) { snprintf(error, error_size, "%s: malformed profile record", path); break; }
    ++u->records;
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (const char *c = name; *c; ++c) h = dyn_profile_mix(h, (unsigned char)*c);
    for (size_t at = h & (buckets - 1); fits && table[at] != UINT32_MAX; at = (at + 1) & (buckets - 1)) {
      size_t index = table[at];
      const DynIrFunction *f = &ir->functions[index];
      if (strcmp(f->symbol ? f->symbol : f->name, name) || u->entries[index] != UINT64_MAX) continue;
      uint64_t own;
      uint32_t count = dyn_profile_points(ir, f, points, 65536, &own);
      if (count == UINT32_MAX || own != shape || count != records + 1) continue;
      uint32_t needed = 0;
      for (uint32_t k = 0; k < count; ++k) needed += points[k].counters;
      if (needed != used) continue;
      profile_apply(ir, u, index, points, counts, count);
      break;
    }
  }
  if (ok && ferror(file)) { snprintf(error, error_size, "cannot read profile %s", path); ok = false; }
  if (ok && !u->matched) {
    snprintf(error, error_size, "profile %s matches no function of this program; build it again with --profile-generate", path);
    ok = false;
  }
  free(line);
  free(name_copy);
  free(table);
  free(points);
  free(counts);
  fclose(file);
  if (!ok) profile_use_free(u);
  return ok;
}
/* Direct calls in statement positions can be expanded without changing the IR
   contract. A one-shot loop supplies a lexical cleanup boundary and a common
   exit for multiple returns. Arguments are captured before entering that scope.
   A `for condition` loop's condition counts as a statement at the top of the
   loop body (see inline_one). Calls outside unconditional expression spines
   and deferred call captures remain calls. */
/* Expressions and statements are rebuilt by appending to the arrays they
   came from, so in reads the original records through view, which follows
   those arrays when they move. Never hold a pointer into them across an
   append. */
typedef struct {
  const DynIrProgram *in;
  DynIrProgram view, out;
  size_t expressions_cap, statements_cap, items_cap, children_cap, locals_cap,
      arms_cap;
  /* Loop IDs: each rebuilt or inlined body takes a fresh run as long as
     its function's span (loop_low, loop_span per function), from next_loop,
     which starts past every original ID. */
  uint32_t loop_stride, next_loop;
  uint32_t *loop_low, *loop_span;
  uint8_t *call_sites;
  unsigned expansions, constants, budget, resource_budget, reserved_growth, reserved_resources, opt_level;
  /* costs: copied records, for the growth budget. sizes: the same with
     literals and integer casts free in loop-free callees, for the checks
     that keep large callees calls (see inline_expression_cost). */
  unsigned *costs, *sizes, *base_growth;
  /* Per function: size at most INLINE_FLAT_SIZE, no loop and no call
     anywhere in the body (inline_growth). */
  bool *flat;
  /* Per function: how a partial expansion keeps part of it a call
     (InlinePartial), with costs and sizes then counting only what expands. */
  uint8_t *partial;
  uint8_t *partial_end;
  bool failed, leaf_only, uniform_params;
  /* --profile-use counts, or NULL. */
  const ProfileUse *profile;
  bool *active;
  /* Locals whose address is taken anywhere; a call may change them. */
  bool *addressed;
  /* Locals written anywhere after their declaration: assigned whole or in
     part, iterated by pointer, or a case subject (an arm may alias a
     payload). With addressed, a local neither marks keeps its first value. */
  bool *written;
  /* Locals given a new value as a whole: `p = ...`, or the subject of a
     pointer loop or case. A pointer parameter neither this nor addressed
     marks points at its argument for the whole body. */
  bool *rebound;
  /* Pure leaf calls hoisted out of the statement being rebuilt (at most 32
     per nesting level; replaces a program-sized substitute table). */
  struct { DynExprId key, value; } sub_stack[256];
  unsigned sub_count;
  bool allow_hoist;
  bool delta_mode;
  size_t base_expression, base_statement, base_item, base_child, base_local, base_case_arm;
  struct { DynExprId id; DynIrExpr value; } *uniform_edits;
  size_t uniform_edit_count, uniform_edit_capacity;
  /* Original local ID -> 0 unknown, 1 varying/unsafe, or literal ID + 2.
     Facts only describe readonly scalar parameters of private direct callees. */
  uint32_t *param_literals;
  bool *escaped;
  /* For each function-pointer type whose value is ever taken, the one function
     it can be, or UINT32_MAX when there are several. */
  DynType *guess_types;
  uint32_t *guess_functions;
  size_t guess_count, guess_capacity;
  /* The ranked plan for the caller being rebuilt; see inline_plan. */
  struct InlinePlan *plan;
  size_t plan_count, plan_capacity;
  /* The plan node a synthesized call stands for (a guarded call's direct
     expansion), when overridden. */
  uint32_t override_node;
  bool overridden;
  /* The next expansion is a case's subject: its body dispatches to the
     case's arms (see inline_dispatch). */
  const struct InlineScope *dispatch_scope;
  uint32_t dispatch_arm_start, dispatch_arm_count, dispatch_select, dispatch_shared;
  /* O(1) lookup from pointee DynType -> mutable *T pointer DynType (when pointer_count <= 1024). */
  struct { DynType pointee, ptr_type; } *mut_ptr_slots;
  size_t mut_ptr_mask;
  /* Released statement-list buffers, reused by the next lists: every block
     of every caller builds one. */
  struct { uint32_t *ids; size_t capacity; } spare[32];
  unsigned spare_count;
} Inline;
/* One possible expansion: the call at `site` within the body that node
   `parent` expands (node 0 is the caller itself). */
typedef struct InlinePlan {
  uint32_t parent, function;
  DynExprId site;
  double weight, score;
  unsigned growth, resources;
  /* Parameters (the first 32) the site passes a literal. */
  uint32_t literal_params;
  /* used: an expansion visit consumed this node. Visits follow the walk's
     order, so a site repeated in a body (shared IR) takes the next node. */
  bool chosen, closed, used;
} InlinePlan;
typedef struct InlineScope {
  const DynIrFunction *function;
  uint32_t local_base, loop_base, exit_loop, result_local, check_origin;
  /* 1 + the plan node this body belongs to, or 0 for unplanned bodies. */
  uint32_t plan;
  bool returns, expand, in_loop, in_unroll;
  /* Parameters bound to a caller's local instead of a copy: parameter
     alias_from[i] (an input local ID) is output local alias_to[i]. */
  uint32_t alias_from[8], alias_to[8];
  uint32_t alias_count;
  /* Pointer parameters given &local: parameter pointer_from[i] points at
     output local pointer_to[i], so p.* is that local and p.field its field. */
  uint32_t pointer_from[8], pointer_to[8];
  uint32_t pointer_count;
  /* Parameters given a constant (inline_constant): parameter literal_from[i]
     reads the caller's expression literal_to[i]. */
  uint32_t literal_from[8];
  DynExprId literal_to[8];
  uint32_t literal_count;
  /* The body of a call a case dispatches on (inline_dispatch): each return
     runs the arm its literal selects, rebuilt in dispatch_scope, instead of
     storing a result for the case to read. The arms are the case's, at
     dispatch_arm_start in the input. */
  const struct InlineScope *dispatch_scope;
  uint32_t dispatch_arm_start, dispatch_arm_count, dispatch_select, dispatch_shared;
} InlineScope;
typedef struct {
  uint32_t *ids;
  size_t count, capacity;
} InlineList;
static bool inline_grow(Inline *b, void **array, size_t *capacity, size_t need,
                        size_t element) {
  if (b->failed)
    return false;
  if (need <= *capacity)
    return true;
  if (need > UINT32_MAX || element > SIZE_MAX / need) {
    b->failed = true;
    return false;
  }
  size_t n = *capacity ? *capacity : 16;
  while (n < need)
    n *= 2;
  void *p = realloc(*array, n * element);
  if (!p) {
    b->failed = true;
    return false;
  }
  *array = p;
  *capacity = n;
  if (!b->delta_mode) {
    b->view.expressions = b->out.expressions;
    b->view.statements = b->out.statements;
  }
  return true;
}
static inline const DynIrExpr *inline_out_expr(const Inline *b, DynExprId id) {
  return id < b->base_expression ? &b->in->expressions[id] : &b->out.expressions[id - b->base_expression];
}
static inline DynIrStmt *inline_out_stmt(Inline *b, uint32_t id) {
  return &b->out.statements[id - b->base_statement];
}
static inline const DynIrLocal *inline_out_local(const Inline *b, uint32_t id) {
  return id < b->base_local ? &b->in->locals[id] : &b->out.locals[id - b->base_local];
}
static inline bool inline_sub_lookup(const Inline *b, DynExprId id, DynExprId *out) {
  if (!b->sub_count) return false;
  for (unsigned i = b->sub_count; i-- > 0;)
    if (b->sub_stack[i].key == id) {
      if (out) *out = b->sub_stack[i].value;
      return true;
    }
  return false;
}
#define INLINE_APPEND(b, field, cap, value, result)                                  \
  do {                                                                               \
    (result) = (uint32_t)(b)->out.field##_count;                                     \
    if (inline_grow((b), (void **)&(b)->out.field##s, &(b)->cap,                     \
                    (b)->out.field##_count - (b)->base_##field + 1,                  \
                    sizeof(*(b)->out.field##s))) {                                   \
      (b)->out.field##s[(b)->out.field##_count - (b)->base_##field] = (value);       \
      ++(b)->out.field##_count;                                                      \
    }                                                                                \
  } while (0)
static void inline_list(Inline *b, InlineList *list, uint32_t id) {
  if (!list->ids && b->spare_count) {
    --b->spare_count;
    list->ids = b->spare[b->spare_count].ids;
    list->capacity = b->spare[b->spare_count].capacity;
  }
  if (inline_grow(b, (void **)&list->ids, &list->capacity, list->count + 1,
                  sizeof(*list->ids)))
    list->ids[list->count++] = id;
}
static void inline_list_release(Inline *b, InlineList *list) {
  if (list->ids && b->spare_count < sizeof(b->spare) / sizeof(b->spare[0])) {
    b->spare[b->spare_count].ids = list->ids;
    b->spare[b->spare_count++].capacity = list->capacity;
  } else free(list->ids);
  list->ids = NULL;
  list->count = list->capacity = 0;
}
static uint32_t inline_children(Inline *b, InlineList *list) {
  uint32_t start = (uint32_t)b->out.child_count;
  if (inline_grow(b, (void **)&b->out.children, &b->children_cap,
                  b->out.child_count - b->base_child + list->count, sizeof(*b->out.children))) {
    if (list->count)
      memcpy(b->out.children + (start - b->base_child), list->ids,
             list->count * sizeof(*list->ids));
    b->out.child_count += list->count;
  }
  inline_list_release(b, list);
  return start;
}
static uint32_t inline_local(Inline *b, const InlineScope *s, uint32_t id) {
  if (id == UINT32_MAX)
    return id;
  for (uint32_t i = 0; i < s->alias_count; ++i)
    if (s->alias_from[i] == id) return s->alias_to[i];
  if (id < s->function->local_start ||
      id - s->function->local_start >= s->function->local_count) {
    b->failed = true;
    return UINT32_MAX;
  }
  return s->local_base + id - s->function->local_start;
}
static uint32_t inline_locals(Inline *b, const DynIrFunction *f) {
  uint32_t start = (uint32_t)b->out.local_count;
  if ((uint64_t)f->local_start + f->local_count > b->in->local_count) {
    b->failed = true;
    return start;
  }
  if (inline_grow(b, (void **)&b->out.locals, &b->locals_cap,
                  b->out.local_count - b->base_local + f->local_count,
                  sizeof(*b->out.locals))) {
    if (f->local_count)
      memcpy(b->out.locals + (start - b->base_local), b->in->locals + f->local_start,
             f->local_count * sizeof(*b->out.locals));
    b->out.local_count += f->local_count;
  }
  return start;
}
/* The offset that moves f's loop IDs onto a fresh run. It wraps: an ID
   plus the offset is next_loop plus the ID's place in f's span. */
/* f's index in the program, or SIZE_MAX without spans (a caller that set
   up Inline itself) or for a function outside the program's array. */
static size_t inline_loop_owner(const Inline *b, const DynIrFunction *f) {
  if (!b->loop_low || f < b->in->functions || f >= b->in->functions + b->in->function_count) return SIZE_MAX;
  return (size_t)(f - b->in->functions);
}
static uint32_t inline_loop_base(Inline *b, const DynIrFunction *f) {
  size_t index = inline_loop_owner(b, f);
  /* Without a span, every original ID shifts past every ID handed out. */
  uint32_t low = index != SIZE_MAX ? b->loop_low[index] : 0;
  uint32_t span = index != SIZE_MAX ? b->loop_span[index] : b->loop_stride;
  uint32_t base = b->next_loop - low;
  if (b->next_loop > UINT32_MAX - span - 1) b->failed = true;
  else b->next_loop += span;
  return base;
}
/* One new loop ID. */
static uint32_t inline_loop_id(Inline *b) {
  if (b->next_loop == UINT32_MAX) { b->failed = true; return 0; }
  return b->next_loop++;
}
/* The lowest and highest loop IDs a body's statements use. */
static void inline_loop_range(const DynIrProgram *ir, uint32_t start, uint32_t count, uint32_t *low, uint32_t *high,
                              bool *has_loop, unsigned depth) {
  if (depth > 32) {
    *has_loop = true;
    if (depth > 1024) return;
  }
  if ((uint64_t)start + count > ir->child_count) { *has_loop = true; return; }
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) { *has_loop = true; continue; }
    const DynIrStmt *s = &ir->statements[id];
    if (s->kind == DYN_STMT_FOR) *has_loop = true;
    uint32_t loop = s->kind == DYN_STMT_FOR ? s->loop_id
                  : s->kind == DYN_STMT_BREAK || s->kind == DYN_STMT_CONTINUE ? s->target_loop_id : UINT32_MAX;
    if (loop != UINT32_MAX) {
      if (loop < *low) *low = loop;
      if (loop > *high || *high == UINT32_MAX) *high = loop;
    }
    inline_loop_range(ir, s->body_start, s->body_count, low, high, has_loop, depth + 1);
    inline_loop_range(ir, s->else_start, s->else_count, low, high, has_loop, depth + 1);
    if ((uint64_t)s->case_arm_start + s->case_arm_count <= ir->case_arm_count) {
      for (uint32_t j = 0; j < s->case_arm_count; ++j)
        inline_loop_range(ir, ir->case_arms[s->case_arm_start + j].body_start,
                          ir->case_arms[s->case_arm_start + j].body_count, low, high, has_loop, depth + 1);
    } else {
      *has_loop = true;
    }
  }
}
/* Keep constant subtrees shared. Cloning their IR identities would duplicate
   the backend's literal pool even when the enclosing function is unchanged. */
static bool inline_shared_expr(const DynIrProgram *ir, DynExprId id,
                               unsigned depth, unsigned *remaining,
                               bool needs_origin) {
  if (id == DYN_NO_EXPR)
    return true;
  if (depth > 32 || id >= ir->expression_count || !*remaining)
    return false;
  --*remaining;
  const DynIrExpr *e = &ir->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_INT: case DYN_EXPR_FLOAT: case DYN_EXPR_BOOL:
  case DYN_EXPR_CHAR: case DYN_EXPR_STRING: case DYN_EXPR_NIL:
  case DYN_EXPR_GLOBAL: case DYN_EXPR_FUNCTION:
    return true;
  case DYN_EXPR_STRUCT:
    break;
  case DYN_EXPR_ARRAY:
    break;
  case DYN_EXPR_UNARY: case DYN_EXPR_BINARY: case DYN_EXPR_CONVERT:
  case DYN_EXPR_FIELD: case DYN_EXPR_CAST: case DYN_EXPR_BITCAST:
  case DYN_EXPR_ENUM:
    /* The regular folder has already replaced evaluable scalar constants.
       Clone the remaining operations so any failure retains its callee. */
    if (needs_origin)
      return false;
    break;
  default:
    return false;
  }
  if (!inline_shared_expr(ir, e->left, depth + 1, remaining, needs_origin) ||
      !inline_shared_expr(ir, e->right, depth + 1, remaining, needs_origin) ||
      (uint64_t)e->item_start + e->item_count > ir->item_count)
    return false;
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (!inline_shared_expr(ir, ir->items[e->item_start + i].expression,
                            depth + 1, remaining, needs_origin))
      return false;
  return true;
}
/* Collect uniform scalar arguments during the existing expression scan.
   Keep the signature and arguments unchanged: calls still evaluate everything.
   The eight-parameter cap bounds work even for unusual shared IR item ranges. */
static void inline_uniform_call(Inline *b, const DynIrExpr *call) {
  if (!b->uniform_params || call->kind != DYN_EXPR_CALL || call->integer >= b->in->function_count ||
      !b->in->unstable_locals)
    return;
  const DynIrFunction *f = &b->in->functions[call->integer];
  if (f->is_public || f->exported || f->linked || f->is_main || f->foreign || f->generic || f->variadic ||
      f->asm_kept || f->param_count > 8 || f->param_count != call->item_count ||
      (f->name && !strcmp(f->name, "dyn_region_thread_token_internal")) ||
      (uint64_t)f->param_start + f->param_count > b->in->param_count ||
      (uint64_t)call->item_start + call->item_count > b->in->item_count)
    return;
  for (uint32_t i = 0; i < f->param_count; ++i) {
    const DynIrParam *param = &b->in->params[f->param_start + i];
    if (param->local_id >= b->in->local_count) continue;
    uint32_t *fact = &b->param_literals[param->local_id];
    if (*fact == 1) continue;
    DynExprId id = b->in->items[call->item_start + i].expression;
    if (b->in->unstable_locals[param->local_id] || id >= b->in->expression_count ||
        id > UINT32_MAX - 2) { *fact = 1; continue; }
    const DynIrExpr *argument = &b->in->expressions[id];
    bool scalar = param->type == DYN_TYPE_BOOL ||
      (param->type >= DYN_TYPE_I8 && param->type <= DYN_TYPE_U64) ||
      param->type == DYN_TYPE_ISIZE || param->type == DYN_TYPE_USIZE;
    bool is_flt = param->type == DYN_TYPE_F32 || param->type == DYN_TYPE_F64;
    bool is_fn = dyn_type_is_function(param->type);
    bool is_enum = dyn_type_is_enum(param->type);
    bool ok_arg = false;
    if (argument->type == param->type) {
      if (scalar && (argument->kind == DYN_EXPR_INT || argument->kind == DYN_EXPR_BOOL || argument->kind == DYN_EXPR_CHAR))
        ok_arg = true;
      else if (is_flt && argument->kind == DYN_EXPR_FLOAT)
        ok_arg = true;
      else if (is_fn && argument->kind == DYN_EXPR_FUNCTION && argument->integer < b->in->function_count)
        ok_arg = true;
      else if (is_enum && argument->kind == DYN_EXPR_ENUM && !argument->item_count)
        ok_arg = true;
    }
    if (!ok_arg) { *fact = 1; continue; }
    if (argument->kind == DYN_EXPR_INT) {
      uint64_t bits = argument->integer;
      // Large constants may be rematerialized inside loops. Limit this target's
      // specialization to values encodable as sign-extended 32-bit immediates.
      if (bits > (uint64_t)INT32_MAX && bits < UINT64_MAX - (uint64_t)INT32_MAX) { *fact = 1; continue; }
    }
    if (*fact > 1) {
      const DynIrExpr *previous = &b->in->expressions[*fact - 2];
      bool same = previous->kind == argument->kind;
      if (same && argument->kind == DYN_EXPR_FLOAT) {
        uint64_t ab, pb;
        memcpy(&ab, &argument->floating, sizeof(ab));
        memcpy(&pb, &previous->floating, sizeof(pb));
        same = ab == pb;
      } else if (same) {
        uint64_t a = argument->kind == DYN_EXPR_BOOL ? argument->boolean : argument->integer;
        uint64_t p = previous->kind == DYN_EXPR_BOOL ? previous->boolean : previous->integer;
        same = a == p;
      }
      if (!same) *fact = 1;
    } else *fact = id + 2;
  }
}
static DynExprId inline_name(Inline *b, uint32_t local, DynSpan span);
/* An expression with no operands whose value never changes. */
static bool inline_constant(const DynIrProgram *ir, const DynIrExpr *e) {
  if (e->kind == DYN_EXPR_ENUM) return !e->item_count;
  if (e->kind == DYN_EXPR_FUNCTION) return e->integer < ir->function_count;
  if (e->kind == DYN_EXPR_BOOL || e->kind == DYN_EXPR_CHAR || e->kind == DYN_EXPR_FLOAT) return true;
  if (e->kind == DYN_EXPR_INT)
    return e->integer <= (uint64_t)INT32_MAX || e->integer >= UINT64_MAX - (uint64_t)INT32_MAX;
  if (e->kind != DYN_EXPR_GLOBAL || e->integer >= ir->global_count) return false;
  const DynIrGlobal *g = &ir->globals[e->integer];
  return g->is_const && !g->foreign && g->type == e->type;
}
/* Resolve an indirect callee expression statically to a known function index,
   or UINT32_MAX if unknown. Checks direct function refs, scope literal bindings,
   uniform function-pointer parameters, and immutable const globals. */
static uint32_t inline_known_callee(const Inline *b, const InlineScope *scope, DynExprId id) {
  for (unsigned hops = 0; hops < 8 && id < b->in->expression_count; ++hops) {
    const DynIrExpr *e = &b->in->expressions[id];
    if (e->kind == DYN_EXPR_FUNCTION && e->integer < b->in->function_count)
      return (uint32_t)e->integer;
    if (e->kind == DYN_EXPR_NAME) {
      bool stepped = false;
      if (scope) {
        for (uint32_t i = 0; i < scope->literal_count; ++i) {
          if (scope->literal_from[i] == e->integer) { id = scope->literal_to[i]; stepped = true; break; }
        }
      }
      if (stepped) continue;
      if (b->uniform_params && b->param_literals && e->integer < b->in->local_count &&
          b->param_literals[e->integer] > 1 && b->in->unstable_locals &&
          !b->in->unstable_locals[e->integer] && !b->addressed[e->integer]) {
        id = b->param_literals[e->integer] - 2;
        continue;
      }
      return UINT32_MAX;
    }
    if (e->kind == DYN_EXPR_GLOBAL && e->integer < b->in->global_count) {
      const DynIrGlobal *g = &b->in->globals[e->integer];
      if (g->is_const && !g->foreign && g->type == e->type && g->initializer < b->in->expression_count) {
        id = g->initializer;
        continue;
      }
    }
    break;
  }
  return UINT32_MAX;
}
static DynExprId inline_expr(Inline *b, const InlineScope *scope, DynExprId id, unsigned depth);
/* The output local a pointer parameter named by expression id points at,
   or UINT32_MAX. */
static uint32_t inline_pointer_target(const Inline *b, const InlineScope *scope, DynExprId id) {
  if (id >= b->in->expression_count) return UINT32_MAX;
  const DynIrExpr *x = &b->in->expressions[id];
  if (x->kind != DYN_EXPR_NAME) return UINT32_MAX;
  for (uint32_t i = 0; i < scope->pointer_count; ++i)
    if (scope->pointer_from[i] == x->integer) return scope->pointer_to[i];
  return UINT32_MAX;
}
/* p.* becomes the local, p.field its field, and a bare p &local. Returns
   DYN_NO_EXPR when e is none of these. */
static DynExprId inline_pointer_use(Inline *b, const InlineScope *scope, const DynIrExpr *e, unsigned depth) {
  uint32_t target;
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF &&
      (target = inline_pointer_target(b, scope, e->left)) != UINT32_MAX)
    return inline_name(b, target, e->span);
  if (e->kind == DYN_EXPR_FIELD && (target = inline_pointer_target(b, scope, e->left)) != UINT32_MAX) {
    DynIrExpr field = *e;
    if (!field.check_origin) field.check_origin = scope->check_origin;
    field.left = inline_name(b, target, e->span);
    field.right = inline_expr(b, scope, e->right, depth + 1);
    uint32_t result;
    INLINE_APPEND(b, expression, expressions_cap, field, result);
    return result;
  }
  if (e->kind == DYN_EXPR_NAME) {
    for (uint32_t i = 0; i < scope->pointer_count; ++i) {
      if (scope->pointer_from[i] != e->integer) continue;
      DynIrExpr address = {.kind = DYN_EXPR_UNARY, .op = DYN_OP_ADDRESS, .type = e->type,
                           .left = inline_name(b, scope->pointer_to[i], e->span), .right = DYN_NO_EXPR,
                           .span = e->span, .check_origin = e->check_origin ? e->check_origin : scope->check_origin};
      uint32_t result;
      INLINE_APPEND(b, expression, expressions_cap, address, result);
      return result;
    }
  }
  return DYN_NO_EXPR;
}
static DynExprId inline_expr(Inline *b, const InlineScope *scope, DynExprId id,
                             unsigned depth) {
  if (id == DYN_NO_EXPR || b->failed)
    return id;
  if (id >= b->in->expression_count || depth > 1024) {
    b->failed = true;
    return DYN_NO_EXPR;
  }
  DynExprId sub_val;
  if (inline_sub_lookup(b, id, &sub_val))
    return sub_val;
  unsigned shared_budget = 1024;
  if (inline_shared_expr(b->in, id, 0, &shared_budget,
                         scope->check_origin != 0))
    return id;
  DynIrExpr e = b->in->expressions[id];
  for (uint32_t i = 0; e.kind == DYN_EXPR_NAME && i < scope->literal_count; ++i) {
    if (scope->literal_from[i] != e.integer) continue;
    DynIrExpr literal = b->in->expressions[scope->literal_to[i]];
    literal.span = e.span;
    uint32_t copy;
    INLINE_APPEND(b, expression, expressions_cap, literal, copy);
    return copy;
  }
  if (scope->pointer_count) {
    DynExprId rewritten = inline_pointer_use(b, scope, &e, depth);
    if (rewritten != DYN_NO_EXPR || b->failed) return rewritten;
  }
  if (b->uniform_params && e.kind == DYN_EXPR_NAME && e.integer < b->in->local_count &&
      b->param_literals[e.integer] > 1 && b->in->unstable_locals &&
      !b->in->unstable_locals[e.integer] && !b->addressed[e.integer] &&
      b->in->expressions[b->param_literals[e.integer] - 2].type == e.type) {
    DynExprId literal = b->param_literals[e.integer] - 2;
    DynIrExpr constant = b->in->expressions[literal];
    constant.span = e.span;
    constant.check_origin = e.check_origin;
    /* This prefix is the optimizer's owned copy, not the prepared input.
       Keep uniform-only changes even when no body is expanded and rebuilt
       local/statement tables are discarded below. */
    if (b->delta_mode) {
      if (inline_grow(b, (void **)&b->uniform_edits, &b->uniform_edit_capacity,
                      b->uniform_edit_count + 1, sizeof(*b->uniform_edits))) {
        b->uniform_edits[b->uniform_edit_count].id = id;
        b->uniform_edits[b->uniform_edit_count].value = constant;
        ++b->uniform_edit_count;
      }
    } else {
      b->out.expressions[id] = constant;
    }
    ++b->constants;
    return literal;
  }
  if (!e.check_origin)
    e.check_origin = scope->check_origin;
  if (e.kind == DYN_EXPR_NAME)
    e.integer = inline_local(b, scope, (uint32_t)e.integer);
  if (e.kind == DYN_EXPR_SLICE)
    e.integer = inline_expr(b, scope, (DynExprId)e.integer, depth + 1);
  e.left = inline_expr(b, scope, e.left, depth + 1);
  e.right = inline_expr(b, scope, e.right, depth + 1);
  /* Static devirtualization: an indirect call whose callee resolved to a
     known function reference becomes a direct call. */
  if (e.kind == DYN_EXPR_INDIRECT_CALL && e.left < b->out.expression_count) {
    const DynIrExpr *callee_e = inline_out_expr(b, e.left);
    if (callee_e && callee_e->kind == DYN_EXPR_FUNCTION && callee_e->integer < b->in->function_count) {
      e.kind = DYN_EXPR_CALL;
      e.integer = callee_e->integer;
      e.left = DYN_NO_EXPR;
    }
  }
  /* A field of a constant struct (atomic.Acquire.kind, after the inliner
     gave the ordering parameter its constant) is the field's literal, so a
     case on it folds. */
  if (e.kind == DYN_EXPR_FIELD && e.left < b->out.expression_count) {
    const DynIrExpr *record = inline_out_expr(b, e.left);
    for (unsigned hops = 0; record && record->kind == DYN_EXPR_GLOBAL && hops < 8; ++hops) {
      const DynIrGlobal *g = record->integer < b->in->global_count ? &b->in->globals[record->integer] : NULL;
      record = g && g->is_const && !g->foreign && g->type == record->type && g->initializer < b->in->expression_count
                   ? &b->in->expressions[g->initializer] : NULL;
    }
    if (record && record->kind == DYN_EXPR_STRUCT && (uint64_t)record->item_start + record->item_count <= b->in->item_count)
      for (uint32_t i = 0; i < record->item_count; ++i) {
        const DynIrItem *item = &b->in->items[record->item_start + i];
        if (item->field_index != e.integer || item->expression >= b->in->expression_count) continue;
        DynIrExpr literal = b->in->expressions[item->expression];
        if ((literal.kind != DYN_EXPR_INT && literal.kind != DYN_EXPR_BOOL) || literal.type != e.type) break;
        literal.span = e.span;
        literal.check_origin = e.check_origin;
        uint32_t folded;
        INLINE_APPEND(b, expression, expressions_cap, literal, folded);
        ++b->constants;
        return folded;
      }
  }
  if ((uint64_t)e.item_start + e.item_count > b->in->item_count) {
    b->failed = true;
    return DYN_NO_EXPR;
  }
  /* Reserve each contiguous item range before recursively cloning values. */
  uint32_t start = (uint32_t)b->out.item_count;
  if (!inline_grow(b, (void **)&b->out.items, &b->items_cap,
                   b->out.item_count - b->base_item + e.item_count, sizeof(*b->out.items)))
    return DYN_NO_EXPR;
  b->out.item_count += e.item_count;
  for (uint32_t i = 0; i < e.item_count; ++i) {
    DynIrItem item = b->in->items[e.item_start + i];
    item.expression = inline_expr(b, scope, item.expression, depth + 1);
    b->out.items[(start - b->base_item) + i] = item;
  }
  e.item_start = start;
  uint32_t result;
  INLINE_APPEND(b, expression, expressions_cap, e, result);
  return result;
}
static DynExprId inline_name(Inline *b, uint32_t local, DynSpan span) {
  DynIrExpr e = {.kind = DYN_EXPR_NAME,
                 .type = inline_out_local(b, local)->type,
                 .integer = local,
                 .left = DYN_NO_EXPR,
                 .right = DYN_NO_EXPR,
                 .span = span};
  uint32_t id;
  INLINE_APPEND(b, expression, expressions_cap, e, id);
  return id;
}
static void inline_statement(Inline *b, InlineList *list, DynIrStmt s) {
  uint32_t id;
  INLINE_APPEND(b, statement, statements_cap, s, id);
  inline_list(b, list, id);
}
static DynIrStmt inline_empty(DynStmtKind kind, DynSpan span) {
  return (DynIrStmt){.kind = kind,
                     .expression = DYN_NO_EXPR,
                     .target = DYN_NO_EXPR,
                     .local_id = UINT32_MAX,
                     .span = span};
}
/* Saturating estimates include expression/item trees and dispatch records.
   Even an empty case arm costs a copied record and a dispatch alternative.
   With discount, literals and integer casts cost nothing: they become
   immediates or vanish in the backend, so a loop-free helper made of byte
   stores of a shifted value (binary.store_u64_le, which the backend turns
   into one store) counts as the few operations it is. The discounted size
   only decides whether a callee is too large to expand; the growth budget
   keeps the full count, so it changes no other choice (a cheaper callee
   that left budget over let map.locate expand into insert, which lost the
   unswitching and registers it gets on its own). A callee with a loop keeps
   the full count. */
static unsigned inline_expression_cost(const DynIrProgram *ir, DynExprId id,
                                       unsigned depth, bool discount) {
  if (id == DYN_NO_EXPR) return 0;
  if (id >= ir->expression_count || depth > 32) return 257;
  const DynIrExpr *e = &ir->expressions[id];
  bool free = discount &&
              (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_BOOL || e->kind == DYN_EXPR_CHAR ||
               e->kind == DYN_EXPR_NIL ||
               ((e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_CONVERT) && e->type < DYN_TYPE_STRUCT_BASE &&
                e->type != DYN_TYPE_F32 && e->type != DYN_TYPE_F64 &&
                e->type != DYN_TYPE_I128 && e->type != DYN_TYPE_U128 && !dyn_type_is_simd(e->type)));
  unsigned cost = e->kind == DYN_EXPR_CALL ? 8 : free ? 0 : 1;
  cost += inline_expression_cost(ir, e->left, depth + 1, discount);
  if (cost > 256) return 257;
  cost += inline_expression_cost(ir, e->right, depth + 1, discount);
  if (e->kind == DYN_EXPR_SLICE)
    cost += inline_expression_cost(ir, (DynExprId)e->integer, depth + 1, discount);
  if ((uint64_t)e->item_start + e->item_count > ir->item_count) return 257;
  for (uint32_t i = 0; i < e->item_count && cost <= 256; ++i)
    cost += 1 + inline_expression_cost(ir, ir->items[e->item_start + i].expression, depth + 1, discount);
  return cost > 256 ? 257 : cost;
}
static unsigned inline_cost(const DynIrProgram *ir, uint32_t start,
                            uint32_t count, unsigned depth, bool discount) {
  if (depth > 32 || (uint64_t)start + count > ir->child_count)
    return 257;
  unsigned cost = 0;
  for (uint32_t i = 0; i < count && cost <= 256; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count)
      return 257;
    const DynIrStmt *s = &ir->statements[id];
    cost += 1 + inline_expression_cost(ir, s->expression, 0, discount) +
            inline_expression_cost(ir, s->target, 0, discount) +
            inline_cost(ir, s->body_start, s->body_count, depth + 1, discount) +
            inline_cost(ir, s->else_start, s->else_count, depth + 1, discount);
    if ((uint64_t)s->case_arm_start + s->case_arm_count > ir->case_arm_count)
      return 257;
    /* A case on an integer variable or its field (an atomic ordering's
       kind) counts its largest arm: given a constant, it folds to that one
       arm. */
    const DynIrExpr *subject = s->kind == DYN_STMT_CASE && s->expression < ir->expression_count
                                   ? &ir->expressions[s->expression] : NULL;
    if (subject && subject->kind == DYN_EXPR_FIELD && subject->left < ir->expression_count)
      subject = &ir->expressions[subject->left];
    bool fold = subject && subject->kind == DYN_EXPR_NAME && s->expression < ir->expression_count &&
                ir->expressions[s->expression].type < DYN_TYPE_STRUCT_BASE &&
                !dyn_type_is_enum(ir->expressions[s->expression].type);
    unsigned largest = 0;
    for (uint32_t j = 0; j < s->case_arm_count && cost <= 256; ++j) {
      const DynIrCaseArm *arm = &ir->case_arms[s->case_arm_start + j];
      unsigned arm_cost = 1 + inline_cost(ir, arm->body_start, arm->body_count, depth + 1, discount);
      if (!fold) cost += arm_cost;
      else if (arm_cost > largest) largest = arm_cost;
    }
    cost += largest;
  }
  return cost;
}
static void inline_expression_cost_both(const DynIrProgram *ir, DynExprId id, unsigned depth,
                                        unsigned *raw_out, unsigned *disc_out) {
  if (id == DYN_NO_EXPR) { *raw_out = *disc_out = 0; return; }
  if (id >= ir->expression_count || depth > 32) { *raw_out = *disc_out = 257; return; }
  const DynIrExpr *e = &ir->expressions[id];
  bool free_op = e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_BOOL || e->kind == DYN_EXPR_CHAR ||
                 e->kind == DYN_EXPR_NIL ||
                 ((e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_CONVERT) && e->type < DYN_TYPE_STRUCT_BASE &&
                  e->type != DYN_TYPE_F32 && e->type != DYN_TYPE_F64 &&
                  e->type != DYN_TYPE_I128 && e->type != DYN_TYPE_U128 && !dyn_type_is_simd(e->type));
  unsigned raw = e->kind == DYN_EXPR_CALL ? 8 : 1;
  unsigned disc = e->kind == DYN_EXPR_CALL ? 8 : free_op ? 0 : 1;
  unsigned lr, ld, rr, rd;
  inline_expression_cost_both(ir, e->left, depth + 1, &lr, &ld);
  raw += lr; disc += ld;
  if (disc > 256) { *raw_out = *disc_out = 257; return; }
  inline_expression_cost_both(ir, e->right, depth + 1, &rr, &rd);
  raw += rr; disc += rd;
  if (e->kind == DYN_EXPR_SLICE && disc <= 256) {
    unsigned sr, sd;
    inline_expression_cost_both(ir, (DynExprId)e->integer, depth + 1, &sr, &sd);
    raw += sr; disc += sd;
  }
  if ((uint64_t)e->item_start + e->item_count > ir->item_count) { *raw_out = *disc_out = 257; return; }
  for (uint32_t i = 0; i < e->item_count && disc <= 256; ++i) {
    unsigned iraw, idisc;
    inline_expression_cost_both(ir, ir->items[e->item_start + i].expression, depth + 1, &iraw, &idisc);
    raw += 1 + iraw;
    disc += 1 + idisc;
  }
  *raw_out = raw > 256 ? 257 : raw;
  *disc_out = disc > 256 ? 257 : disc;
}
static void inline_cost_both(const DynIrProgram *ir, uint32_t start, uint32_t count, unsigned depth,
                             unsigned *raw_out, unsigned *disc_out) {
  if (depth > 32 || (uint64_t)start + count > ir->child_count) { *raw_out = *disc_out = 257; return; }
  unsigned raw = 0, disc = 0;
  for (uint32_t i = 0; i < count && disc <= 256; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) { *raw_out = *disc_out = 257; return; }
    const DynIrStmt *s = &ir->statements[id];
    unsigned er, ed, tr, td, br, bd, lr, ld;
    inline_expression_cost_both(ir, s->expression, 0, &er, &ed);
    inline_expression_cost_both(ir, s->target, 0, &tr, &td);
    inline_cost_both(ir, s->body_start, s->body_count, depth + 1, &br, &bd);
    inline_cost_both(ir, s->else_start, s->else_count, depth + 1, &lr, &ld);
    raw += 1 + er + tr + br + lr;
    disc += 1 + ed + td + bd + ld;
    if ((uint64_t)s->case_arm_start + s->case_arm_count > ir->case_arm_count) { *raw_out = *disc_out = 257; return; }
    const DynIrExpr *subject = s->kind == DYN_STMT_CASE && s->expression < ir->expression_count
                                   ? &ir->expressions[s->expression] : NULL;
    if (subject && subject->kind == DYN_EXPR_FIELD && subject->left < ir->expression_count)
      subject = &ir->expressions[subject->left];
    bool fold = subject && subject->kind == DYN_EXPR_NAME && s->expression < ir->expression_count &&
                ir->expressions[s->expression].type < DYN_TYPE_STRUCT_BASE &&
                !dyn_type_is_enum(ir->expressions[s->expression].type);
    unsigned largest_r = 0, largest_d = 0;
    for (uint32_t j = 0; j < s->case_arm_count && disc <= 256; ++j) {
      const DynIrCaseArm *arm = &ir->case_arms[s->case_arm_start + j];
      unsigned ar, ad;
      inline_cost_both(ir, arm->body_start, arm->body_count, depth + 1, &ar, &ad);
      ar += 1; ad += 1;
      if (!fold) { raw += ar; disc += ad; }
      else {
        if (ar > largest_r) largest_r = ar;
        if (ad > largest_d) largest_d = ad;
      }
    }
    raw += largest_r; disc += largest_d;
    if (raw > 257) raw = 257;
  }
  *raw_out = raw > 256 ? 257 : raw;
  *disc_out = disc > 256 ? 257 : disc;
}
/* Whether the statements hold a loop at any depth. */
static bool inline_has_loop(const DynIrProgram *ir, uint32_t start, uint32_t count, unsigned depth) {
  if (depth > 32 || (uint64_t)start + count > ir->child_count) return true;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) return true;
    const DynIrStmt *s = &ir->statements[id];
    if (s->kind == DYN_STMT_FOR) return true;
    if (inline_has_loop(ir, s->body_start, s->body_count, depth + 1) ||
        inline_has_loop(ir, s->else_start, s->else_count, depth + 1))
      return true;
    if ((uint64_t)s->case_arm_start + s->case_arm_count > ir->case_arm_count) return true;
    for (uint32_t j = 0; j < s->case_arm_count; ++j) {
      const DynIrCaseArm *arm = &ir->case_arms[s->case_arm_start + j];
      if (inline_has_loop(ir, arm->body_start, arm->body_count, depth + 1)) return true;
    }
  }
  return false;
}
/* Default optimization expands only small, straight-line leaves in loops.
   Count expressions, not statements: a single return can contain a large tree.
   Capturing parameters still preserves argument order, aliasing and checks. */
static bool inline_leaf_expr(const DynIrProgram *ir, DynExprId id,
                             unsigned *remaining) {
  if (id == DYN_NO_EXPR)
    return true;
  if (id >= ir->expression_count || !*remaining)
    return false;
  --*remaining;
  const DynIrExpr *e = &ir->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_INT: case DYN_EXPR_FLOAT: case DYN_EXPR_BOOL:
  case DYN_EXPR_CHAR: case DYN_EXPR_NIL: case DYN_EXPR_NAME:
    return true;
  case DYN_EXPR_UNARY:
    if (e->op == DYN_OP_ADDRESS || e->op == DYN_OP_DEREF)
      return false;
    break;
  case DYN_EXPR_BINARY: case DYN_EXPR_CONVERT: case DYN_EXPR_STRUCT:
  case DYN_EXPR_FIELD: case DYN_EXPR_CAST: case DYN_EXPR_BITCAST:
    break;
  case DYN_EXPR_CALL:
    /* #volatile_load is one instruction in place, so a function returning
       one (core/embedded/mmio) is still a leaf. */
    if (e->integer >= ir->function_count ||
        ir->functions[e->integer].math_intrinsic != DYN_MATH_INTRINSIC_VOLATILE_LOAD)
      return false;
    break;
  default:
    return false;
  }
  if (!inline_leaf_expr(ir, e->left, remaining) ||
      !inline_leaf_expr(ir, e->right, remaining) ||
      (uint64_t)e->item_start + e->item_count > ir->item_count)
    return false;
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (!inline_leaf_expr(ir, ir->items[e->item_start + i].expression,
                          remaining))
      return false;
  return true;
}
static bool inline_small_type(const DynIrProgram *ir, DynType type) {
  if (type < DYN_TYPE_STRUCT_BASE)
    return true;
  if (type < DYN_TYPE_POINTER_BASE) {
    size_t index = type - DYN_TYPE_STRUCT_BASE;
    return index < ir->struct_count && ir->structs[index].size <= 32;
  }
  return type < DYN_TYPE_ARRAY_BASE;
}
/* A function that returns, takes or keeps a struct this large by value is
   not inlined: its body is mostly the struct's zeroing and copying, so each
   inlined copy adds that code to the caller and saves only the call. Such
   functions are usually cold paths that build a large record. */
static bool inline_large_value(const DynIrProgram *ir, DynType type) {
  if (!dyn_type_is_struct(type)) return false;
  size_t index = type - DYN_TYPE_STRUCT_BASE;
  return index < ir->struct_count && ir->structs[index].size > 128;
}
static bool inline_holds_large_value(const DynIrProgram *ir, const DynIrFunction *f) {
  if (inline_large_value(ir, f->return_type)) return true;
  if ((uint64_t)f->local_start + f->local_count > ir->local_count) return true;
  for (uint32_t i = 0; i < f->local_count; ++i)
    if (inline_large_value(ir, ir->locals[f->local_start + i].type)) return true;
  return false;
}
static bool inline_leaf(const DynIrProgram *ir, const DynIrFunction *f) {
  if (f->body_count != 1 || f->param_count > 4 ||
      f->local_count != f->param_count ||
      f->body_start >= ir->child_count ||
      !inline_small_type(ir, f->return_type))
    return false;
  for (uint32_t i = 0; i < f->param_count; ++i)
    if (!inline_small_type(ir, ir->params[f->param_start + i].type))
      return false;
  uint32_t id = ir->children[f->body_start];
  if (id >= ir->statement_count || ir->statements[id].kind != DYN_STMT_RETURN)
    return false;
  unsigned remaining = 24;
  return inline_leaf_expr(ir, ir->statements[id].expression, &remaining);
}
/* A typed dereference must not strengthen a packed-field store's alignment
   requirement. Decline packed ancestry, including arrays nested in a packed
   field. Ordinary indexing relies on the same element-alignment contract as
   the original slice/array access. Bound the ancestry walk independently. */
static bool inline_target_aligned(const DynIrProgram *ir, DynExprId id,
                                   unsigned depth) {
  if (depth > 32 || id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_FIELD) {
    if (e->left >= ir->expression_count) return false;
    DynType type = ir->expressions[e->left].type;
    if (dyn_type_is_pointer(type)) {
      size_t index = (size_t)(type - DYN_TYPE_POINTER_BASE);
      if (index >= ir->pointer_count) return false;
      type = ir->pointers[index].pointee;
    }
    if (!dyn_type_is_struct(type) ||
        type - DYN_TYPE_STRUCT_BASE >= ir->struct_count ||
        ir->structs[type - DYN_TYPE_STRUCT_BASE].packed) return false;
    return inline_target_aligned(ir, e->left, depth + 1);
  }
  if (e->kind == DYN_EXPR_INDEX)
    return inline_target_aligned(ir, e->left, depth + 1);
  return true;
}
/* Reuse canonical pointer types; optimization never mutates borrowed type
   tables. Large tables retain the call instead of paying an unbounded search. */
static DynType inline_target_pointer(const DynIrProgram *ir, DynExprId id) {
  if (id >= ir->expression_count) return DYN_TYPE_VOID;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF &&
      e->left < ir->expression_count)
    return ir->expressions[e->left].type;
  if ((e->kind != DYN_EXPR_INDEX && e->kind != DYN_EXPR_FIELD) ||
      ir->pointer_count > 1024 || !inline_target_aligned(ir, id, 0))
    return DYN_TYPE_VOID;
  for (size_t i = 0; i < ir->pointer_count; ++i)
    if (ir->pointers[i].pointee == e->type && !ir->pointers[i].is_const)
      return DYN_TYPE_POINTER_BASE + (DynType)i;
  return DYN_TYPE_VOID;
}
static DynType inline_target_pointer_cached(const Inline *b, DynExprId id) {
  const DynIrProgram *ir = b->in;
  if (!b->mut_ptr_slots) return inline_target_pointer(ir, id);
  if (id >= ir->expression_count) return DYN_TYPE_VOID;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_DEREF &&
      e->left < ir->expression_count)
    return ir->expressions[e->left].type;
  if ((e->kind != DYN_EXPR_INDEX && e->kind != DYN_EXPR_FIELD) ||
      ir->pointer_count > 1024 || !inline_target_aligned(ir, id, 0))
    return DYN_TYPE_VOID;
  uint64_t h = (uint64_t)e->type * UINT64_C(0x9e3779b97f4a7c15);
  size_t mask = b->mut_ptr_mask;
  for (size_t pos = (size_t)(h ^ (h >> 32)) & mask; b->mut_ptr_slots[pos].ptr_type; pos = (pos + 1) & mask)
    if (b->mut_ptr_slots[pos].pointee == e->type) return b->mut_ptr_slots[pos].ptr_type;
  return DYN_TYPE_VOID;
}
static bool inline_simple_target(const Inline *b, DynExprId id) {
  const DynIrProgram *ir = b->in;
  if (id == DYN_NO_EXPR) return true;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  return e->kind == DYN_EXPR_NAME || e->kind == DYN_EXPR_GLOBAL ||
         inline_target_pointer_cached(b, id) != DYN_TYPE_VOID;
}
/* Snapshot the checked assignment address before argument capture. Merely
   requiring read-only arguments would still reorder null/alignment failures
   against checks in the arguments or the inlined body. */
static DynExprId inline_capture_target(Inline *b, const InlineScope *scope,
                                       DynExprId id, InlineList *list) {
  const DynIrExpr original = b->in->expressions[id], *target = &original;
  DynType pointer_type = inline_target_pointer_cached(b, id);
  DynIrLocal local = {.name = "__inline_target", .type = pointer_type};
  uint32_t local_id;
  INLINE_APPEND(b, local, locals_cap, local, local_id);
  if (b->failed)
    return DYN_NO_EXPR;
  DynIrExpr address = {.kind = DYN_EXPR_UNARY, .type = pointer_type,
                        .op = DYN_OP_ADDRESS,
                        .left = inline_expr(b, scope, id, 0),
                        .right = DYN_NO_EXPR, .span = target->span,
                        .check_origin = target->check_origin ? target->check_origin :
                                        scope->check_origin};
  uint32_t address_id;
  INLINE_APPEND(b, expression, expressions_cap, address, address_id);
  DynIrStmt capture = inline_empty(DYN_STMT_LOCAL, target->span);
  capture.local_id = local_id;
  capture.expression = address_id;
  inline_statement(b, list, capture);
  DynIrExpr dereference = {.kind = DYN_EXPR_UNARY, .op = DYN_OP_DEREF,
                            .type = target->type, .left = DYN_NO_EXPR,
                            .right = DYN_NO_EXPR, .span = target->span,
                            /* The capture above already checked this address. */
                            .boolean = true,
                            .check_origin = target->check_origin};
  if (!dereference.check_origin)
    dereference.check_origin = scope->check_origin;
  dereference.left = inline_name(b, local_id, target->span);
  uint32_t result;
  INLINE_APPEND(b, expression, expressions_cap, dereference, result);
  return result;
}
static void inline_one(Inline *, const InlineScope *, DynIrStmt, InlineList *, unsigned);
static void inline_block(Inline *, const InlineScope *, uint32_t, uint32_t,
                         InlineList *, unsigned);
static bool inline_cast_call(Inline *b, const InlineScope *scope,
                             DynExprId id, InlineList *list,
                             DynExprId *result, unsigned depth);
/* ---- Partial expansion ----

   A function that starts by testing for its slow path expands only the
   test and the fast path; the slow path calls the function itself, which
   tests again and goes on:
     `if G { S } T`, S large and calling:   if G { f(args) } else { T }
     `return G && R`, R calling (or `||`):  G && f(args)  (G || f(args))
   G has no calls and nothing runs between the two tests, so the call sees
   G as the expansion did. A writer's put (`if text.len > room { drain }
   copy`), a growable array's push and a token compare (`s.len == n &&
   equal(...)`) inline their fast path and keep the slow one out of line;
   the slow path, which calls anyway, pays one more test and call. An
   early `return` is not taken for a fast path: it is usually the error
   case (`if p.failed { return false }`), and before a large body the
   test only adds to every call (tried on the lang-compare parser: +1-3%
   instructions). */
enum { INLINE_PARTIAL_NONE, INLINE_PARTIAL_COLD, INLINE_PARTIAL_LOGICAL, INLINE_PARTIAL_EARLY_RETURN };
static bool inline_has_call(const DynIrProgram *ir, DynExprId id, unsigned *budget);
static bool inline_call_free(const DynIrProgram *ir, DynExprId id) {
  unsigned budget = 64;
  return id < ir->expression_count && !inline_has_call(ir, id, &budget);
}
/* Pure register/parameter expression with no memory loads, calls, or traps. */
static bool inline_mem_free(const DynIrProgram *ir, DynExprId id, unsigned depth) {
  if (depth > 8 || id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_INT: case DYN_EXPR_BOOL: case DYN_EXPR_CHAR: case DYN_EXPR_NIL:
  case DYN_EXPR_FLOAT: case DYN_EXPR_STRING: case DYN_EXPR_NAME:
    return true;
  case DYN_EXPR_LEN:
    return inline_mem_free(ir, e->left, depth + 1);
  case DYN_EXPR_FIELD:
    return e->left < ir->expression_count && !dyn_type_is_pointer(ir->expressions[e->left].type) &&
           inline_mem_free(ir, e->left, depth + 1);
  case DYN_EXPR_UNARY:
    return (e->op == DYN_OP_NOT || e->op == DYN_OP_BIT_NOT) && inline_mem_free(ir, e->left, depth + 1);
  case DYN_EXPR_BINARY:
    switch (e->op) {
    case DYN_OP_EQ: case DYN_OP_NE: case DYN_OP_LT: case DYN_OP_LE: case DYN_OP_GT: case DYN_OP_GE:
    case DYN_OP_LOGICAL_AND: case DYN_OP_LOGICAL_OR: case DYN_OP_BIT_AND: case DYN_OP_BIT_OR:
    case DYN_OP_BIT_XOR:
      return inline_mem_free(ir, e->left, depth + 1) && inline_mem_free(ir, e->right, depth + 1);
    default:
      return false;
    }
  default:
    return false;
  }
}
/* Whether statements contain a call, at any depth; unknown counts as yes. */
static bool inline_block_calls(const DynIrProgram *ir, uint32_t start, uint32_t count, unsigned depth) {
  if (depth > 16 || (uint64_t)start + count > ir->child_count) return true;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) return true;
    const DynIrStmt *s = &ir->statements[id];
    unsigned budget = 64;
    if (inline_has_call(ir, s->expression, &budget) || inline_has_call(ir, s->target, &budget) ||
        inline_block_calls(ir, s->body_start, s->body_count, depth + 1) ||
        inline_block_calls(ir, s->else_start, s->else_count, depth + 1) ||
        (uint64_t)s->case_arm_start + s->case_arm_count > ir->case_arm_count)
      return true;
    for (uint32_t j = 0; j < s->case_arm_count; ++j)
      if (inline_block_calls(ir, ir->case_arms[s->case_arm_start + j].body_start,
                             ir->case_arms[s->case_arm_start + j].body_count, depth + 1))
        return true;
  }
  return false;
}
static bool inline_partial_cold_if(const DynIrProgram *ir, const DynIrStmt *s, unsigned *test_cost,
                                   unsigned *body_cost) {
  if (s->kind != DYN_STMT_IF || s->else_count || !inline_call_free(ir, s->expression)) return false;
  unsigned t = s->expression < ir->expression_count ? inline_expression_cost(ir, s->expression, 0, false) : 257;
  if (t > 24 || !inline_block_calls(ir, s->body_start, s->body_count, 0)) return false;
  unsigned bc = inline_cost(ir, s->body_start, s->body_count, 0, false);
  if (bc <= 16) return false;
  if (test_cost) *test_cost = t;
  if (body_cost) *body_cost = bc;
  return true;
}
/* A call-free, memory-write-free prefix statement before a cold guard:
   either a local binding or an early-return guard `if G { return E }`. */
static bool inline_partial_pure_prefix(const DynIrProgram *ir, const DynIrStmt *s, unsigned *stmt_cost) {
  if (s->kind == DYN_STMT_LOCAL) {
    if (s->expression != DYN_NO_EXPR && !inline_call_free(ir, s->expression)) return false;
    unsigned c = 1 + (s->expression != DYN_NO_EXPR ? inline_expression_cost(ir, s->expression, 0, false) : 0);
    if (c > 16) return false;
    if (stmt_cost) *stmt_cost = c;
    return true;
  }
  if (s->kind == DYN_STMT_IF && !s->else_count && s->body_count == 1 &&
      inline_call_free(ir, s->expression) && (uint64_t)s->body_start + 1 <= ir->child_count) {
    uint32_t bid = ir->children[s->body_start];
    if (bid < ir->statement_count) {
      const DynIrStmt *r = &ir->statements[bid];
      if (r->kind == DYN_STMT_RETURN &&
          (r->expression == DYN_NO_EXPR || inline_call_free(ir, r->expression))) {
        unsigned c = 2 + inline_expression_cost(ir, s->expression, 0, false) +
                     (r->expression != DYN_NO_EXPR ? inline_expression_cost(ir, r->expression, 0, false) : 0);
        if (c <= 24) {
          if (stmt_cost) *stmt_cost = c;
          return true;
        }
      }
    }
  }
  return false;
}
/* Records in b->partial whether function's body has a partial shape that
   is worth it, and lowers its costs and sizes to the expanded part's. */
static void inline_partial_shape(Inline *b, uint32_t function) {
  const DynIrProgram *ir = b->in;
  const DynIrFunction *f = &ir->functions[function];
  if (!f->body_count || (uint64_t)f->body_start + f->body_count > ir->child_count || f->variadic ||
      is_backend_intrinsic(f) || f->asm_kept || b->costs[function] <= 24)
    return;
  uint32_t first = ir->children[f->body_start];
  if (first >= ir->statement_count) return;
  const DynIrStmt *s = &ir->statements[first];
  /* The call: one record and an argument each, as inline_expression_cost counts it. */
  unsigned call = 8 + 2 * f->param_count;
  unsigned part = 0, shape = INLINE_PARTIAL_NONE, prefix_end = 1;
  if (s->kind == DYN_STMT_RETURN && f->body_count == 1 && f->return_type == DYN_TYPE_BOOL &&
      s->expression < ir->expression_count) {
    const DynIrExpr *e = &ir->expressions[s->expression];
    if (e->kind == DYN_EXPR_BINARY && (e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR) &&
        inline_call_free(ir, e->left) && !inline_call_free(ir, e->right)) {
      unsigned left = inline_expression_cost(ir, e->left, 0, false);
      if (left <= 24) {
        shape = INLINE_PARTIAL_LOGICAL;
        part = 3 + left + call;
      }
    }
  } else if (f->body_count > 1) {
    /* Scan a short memory-write-free prefix (up to 4 statements) containing one
       or more cold-call guards `if G { S }`, followed by a small fast tail. */
    unsigned acc = 0, max_cold = 0, cold_count = 0;
    uint32_t max_scan = f->body_count - 1 < 4 ? f->body_count - 1 : 4;
    for (uint32_t i = 0; i < max_scan; ++i) {
      uint32_t sid = ir->children[f->body_start + i];
      if (sid >= ir->statement_count) break;
      const DynIrStmt *st = &ir->statements[sid];
      unsigned tc = 0, bc = 0, pc = 0;
      if (inline_partial_cold_if(ir, st, &tc, &bc)) {
        acc += 1 + tc + call;
        if (bc > max_cold) max_cold = bc;
        ++cold_count;
        unsigned rest = inline_cost(ir, f->body_start + i + 1, f->body_count - i - 1, 0, false);
        unsigned rest_limit = i == 0 ? 32 : 64;
        if (max_cold > 24 && rest <= rest_limit &&
            (i == 0 || !inline_block_calls(ir, f->body_start + i + 1, f->body_count - i - 1, 0))) {
          unsigned candidate = acc + rest;
          if (shape == INLINE_PARTIAL_NONE || candidate < part) {
            shape = INLINE_PARTIAL_COLD;
            part = candidate;
            prefix_end = i + 1;
          }
        }
      } else if (inline_partial_pure_prefix(ir, st, &pc)) {
        acc += pc;
      } else {
        break;
      }
    }
    (void)cold_count;
    if (shape == INLINE_PARTIAL_NONE && b->sizes[function] > 64 &&
        s->kind == DYN_STMT_IF && !s->else_count &&
        s->body_count == 1 && s->profile_hint != DYN_PROFILE_BODY_COLD &&
        (uint64_t)s->body_start + 1 <= ir->child_count &&
        inline_mem_free(ir, s->expression, 0)) {
      uint32_t bid = ir->children[s->body_start];
      if (bid < ir->statement_count) {
        const DynIrStmt *r = &ir->statements[bid];
        bool simple_ret = r->kind == DYN_STMT_RETURN &&
                          (r->expression == DYN_NO_EXPR ||
                           (r->expression < ir->expression_count &&
                            (ir->expressions[r->expression].kind == DYN_EXPR_BOOL ||
                             ir->expressions[r->expression].kind == DYN_EXPR_INT ||
                             ir->expressions[r->expression].kind == DYN_EXPR_CHAR ||
                             ir->expressions[r->expression].kind == DYN_EXPR_NIL ||
                             ir->expressions[r->expression].kind == DYN_EXPR_FLOAT)));
        unsigned tc = inline_expression_cost(ir, s->expression, 0, false);
        if (simple_ret && tc <= 10) {
          shape = INLINE_PARTIAL_EARLY_RETURN;
          part = 3 + tc + call;
        }
      }
    }
  }
  if (shape == INLINE_PARTIAL_NONE || part >= b->costs[function]) return;
  b->partial[function] = (uint8_t)shape;
  if (b->partial_end) b->partial_end[function] = (uint8_t)prefix_end;
  b->costs[function] = b->sizes[function] = part;
}
/* The value parameter index has in an expansion's scope. */
static DynExprId inline_param_value(Inline *b, const InlineScope *scope, uint32_t index, DynSpan span) {
  const DynIrFunction *f = scope->function;
  uint32_t local = b->in->params[f->param_start + index].local_id;
  for (uint32_t i = 0; i < scope->literal_count; ++i) {
    if (scope->literal_from[i] != local) continue;
    DynIrExpr literal = b->in->expressions[scope->literal_to[i]];
    literal.span = span;
    uint32_t id;
    INLINE_APPEND(b, expression, expressions_cap, literal, id);
    return id;
  }
  for (uint32_t i = 0; i < scope->pointer_count; ++i) {
    if (scope->pointer_from[i] != local) continue;
    DynIrExpr address = {.kind = DYN_EXPR_UNARY, .op = DYN_OP_ADDRESS, .type = b->in->locals[local].type,
                         .left = inline_name(b, scope->pointer_to[i], span), .right = DYN_NO_EXPR, .span = span,
                         .check_origin = scope->check_origin};
    uint32_t id;
    INLINE_APPEND(b, expression, expressions_cap, address, id);
    return id;
  }
  return inline_name(b, inline_local(b, scope, local), span);
}
/* Appends to list `result = f(parameters)` (or the bare call) and the exit. */
static void inline_partial_call(Inline *b, const InlineScope *scope, uint32_t function, DynSpan span, InlineList *list) {
  const DynIrFunction *f = scope->function;
  DynExprId arguments[64];
  if (f->param_count > 64) { b->failed = true; return; }
  for (uint32_t i = 0; i < f->param_count; ++i) arguments[i] = inline_param_value(b, scope, i, span);
  DynIrExpr call = {.kind = DYN_EXPR_CALL, .type = f->return_type, .integer = function, .left = DYN_NO_EXPR,
                    .right = DYN_NO_EXPR, .span = span, .check_origin = scope->check_origin,
                    .item_start = (uint32_t)b->out.item_count, .item_count = f->param_count};
  if (!inline_grow(b, (void **)&b->out.items, &b->items_cap, b->out.item_count - b->base_item + f->param_count, sizeof(*b->out.items)))
    return;
  for (uint32_t i = 0; i < f->param_count; ++i) {
    b->out.items[b->out.item_count - b->base_item] = (DynIrItem){.expression = arguments[i], .field_index = UINT32_MAX};
    ++b->out.item_count;
  }
  DynIrStmt run = inline_empty(scope->result_local == UINT32_MAX ? DYN_STMT_EXPR : DYN_STMT_ASSIGN, span);
  run.check_origin = scope->check_origin;
  run.local_id = scope->result_local;
  INLINE_APPEND(b, expression, expressions_cap, call, run.expression);
  inline_statement(b, list, run);
  DynIrStmt exit = inline_empty(DYN_STMT_BREAK, span);
  exit.target_loop_id = scope->exit_loop;
  inline_statement(b, list, exit);
}
static void inline_partial(Inline *b, const InlineScope *scope, uint32_t function, DynSpan span, InlineList *list,
                           unsigned depth) {
  const DynIrFunction *f = scope->function;
  if (b->partial[function] == INLINE_PARTIAL_LOGICAL) {
    DynIrStmt s = b->in->statements[b->in->children[f->body_start]];
    if (!s.check_origin) s.check_origin = scope->check_origin;
    DynIrStmt test = inline_empty(DYN_STMT_IF, s.span);
    test.check_origin = s.check_origin;
    InlineList yes = {0}, no = {0};
    const DynIrExpr logical = b->in->expressions[s.expression];
    test.expression = inline_expr(b, scope, logical.left, 0);
    DynIrStmt known = inline_empty(DYN_STMT_RETURN, s.span);
    known.check_origin = s.check_origin;
    DynIrExpr constant = {.kind = DYN_EXPR_BOOL, .type = DYN_TYPE_BOOL, .boolean = logical.op == DYN_OP_LOGICAL_OR,
                          .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = s.span};
    INLINE_APPEND(b, expression, expressions_cap, constant, known.expression);
    /* The constant's statement is a return of this body: rebuild it so. */
    DynIrStmt assign = inline_empty(DYN_STMT_ASSIGN, s.span);
    assign.local_id = scope->result_local;
    assign.expression = known.expression;
    DynIrStmt exit = inline_empty(DYN_STMT_BREAK, s.span);
    exit.target_loop_id = scope->exit_loop;
    InlineList *decided = logical.op == DYN_OP_LOGICAL_OR ? &yes : &no;
    inline_statement(b, decided, assign);
    inline_statement(b, decided, exit);
    inline_partial_call(b, scope, function, span, logical.op == DYN_OP_LOGICAL_OR ? &no : &yes);
    test.body_count = (uint32_t)yes.count;
    test.body_start = inline_children(b, &yes);
    test.else_count = (uint32_t)no.count;
    test.else_start = inline_children(b, &no);
    inline_statement(b, list, test);
    return;
  }
  if (b->partial[function] == INLINE_PARTIAL_EARLY_RETURN) {
    DynIrStmt s = b->in->statements[b->in->children[f->body_start]];
    if (!s.check_origin) s.check_origin = scope->check_origin;
    DynIrStmt r = b->in->statements[b->in->children[s.body_start]];
    if (!r.check_origin) r.check_origin = s.check_origin;
    DynIrStmt test = inline_empty(DYN_STMT_IF, s.span);
    test.check_origin = s.check_origin;
    InlineList yes = {0}, no = {0};
    test.expression = inline_expr(b, scope, s.expression, 0);
    if (r.expression != DYN_NO_EXPR && scope->result_local != UINT32_MAX) {
      DynIrStmt assign = inline_empty(DYN_STMT_ASSIGN, r.span);
      assign.check_origin = r.check_origin;
      assign.local_id = scope->result_local;
      assign.expression = inline_expr(b, scope, r.expression, 0);
      inline_statement(b, &yes, assign);
    }
    DynIrStmt exit = inline_empty(DYN_STMT_BREAK, r.span);
    exit.target_loop_id = scope->exit_loop;
    inline_statement(b, &yes, exit);
    inline_partial_call(b, scope, function, span, &no);
    test.body_count = (uint32_t)yes.count;
    test.body_start = inline_children(b, &yes);
    test.else_count = (uint32_t)no.count;
    test.else_start = inline_children(b, &no);
    inline_statement(b, list, test);
    return;
  }
  uint32_t prefix_end = b->partial_end && b->partial_end[function] ? b->partial_end[function] : 1;
  if (prefix_end == 1) {
    DynIrStmt s = b->in->statements[b->in->children[f->body_start]];
    if (!s.check_origin) s.check_origin = scope->check_origin;
    DynIrStmt test = inline_empty(DYN_STMT_IF, s.span);
    test.check_origin = s.check_origin;
    InlineList yes = {0}, no = {0};
    test.expression = inline_expr(b, scope, s.expression, 0);
    inline_partial_call(b, scope, function, span, &yes);
    inline_block(b, scope, f->body_start + 1, f->body_count - 1, &no, depth);
    test.body_count = (uint32_t)yes.count;
    test.body_start = inline_children(b, &yes);
    test.else_count = (uint32_t)no.count;
    test.else_start = inline_children(b, &no);
    inline_statement(b, list, test);
    return;
  }
  for (uint32_t i = 0; i < prefix_end && !b->failed; ++i) {
    DynIrStmt s = b->in->statements[b->in->children[f->body_start + i]];
    if (!s.check_origin) s.check_origin = scope->check_origin;
    if (inline_partial_cold_if(b->in, &s, NULL, NULL)) {
      DynIrStmt test = inline_empty(DYN_STMT_IF, s.span);
      test.check_origin = s.check_origin;
      test.expression = inline_expr(b, scope, s.expression, 0);
      InlineList yes = {0};
      inline_partial_call(b, scope, function, span, &yes);
      test.body_count = (uint32_t)yes.count;
      test.body_start = inline_children(b, &yes);
      test.else_start = (uint32_t)b->out.child_count;
      inline_statement(b, list, test);
    } else {
      inline_one(b, scope, s, list, depth);
    }
  }
  inline_block(b, scope, f->body_start + prefix_end, f->body_count - prefix_end, list, depth);
}
/* Whether a call of function id with count arguments may expand here. */
/* The original expression a call site is, for planning. */
static DynExprId inline_site(const Inline *b, const DynIrExpr *site) {
  if (site >= b->in->expressions && site < b->in->expressions + b->in->expression_count)
    return (DynExprId)(site - b->in->expressions);
  return DYN_NO_EXPR;
}
/* The next unconsumed plan node for site within the body of scope, or 0
   when unplanned. */
static uint32_t inline_plan_node(const Inline *b, const InlineScope *scope, DynExprId site) {
  if (!scope->plan || site == DYN_NO_EXPR) return 0;
  for (size_t i = 1; i < b->plan_count; ++i)
    if (b->plan[i].parent == scope->plan - 1 && b->plan[i].site == site && !b->plan[i].used) return (uint32_t)i;
  return 0;
}
static bool inline_admits(const Inline *b, const InlineScope *scope, uint64_t id,
                          uint32_t count, unsigned depth, uint32_t node) {
  if (!scope->expand || id >= b->in->function_count || depth > 16 || b->active[id])
    return false;
  const DynIrFunction *f = &b->in->functions[id];
  if (inline_holds_large_value(b->in, f)) return false;
  /* A function whose body is only #asm keeps its own code when its text
     may read its parameters from their argument registers (asm_kept). */
  if (f->asm_kept) return false;
  /* A planned site expands exactly when the plan chose it. */
  if (node) return b->plan[node].chosen && b->plan[node].function == id;
  if (f->foreign || f->generic || f->variadic || f->is_main ||
      f->local_count > 128 || count != f->param_count ||
      (uint64_t)f->param_start + f->param_count > b->in->param_count)
    return false;
  /* Math the backend lowers to one instruction (sqrt, fma, rounding)
     stays a call: its body is the software fallback. */
  if (is_backend_intrinsic(f))
    return false;
  if (b->leaf_only && (!scope->in_loop || !inline_leaf(b->in, f)))
    return false;
  unsigned cost = b->costs[id];
  /* Copy the entire local table, including unused entries. Each local also
     gets an unstable_locals and local_statements entry in the output. */
  unsigned growth = cost + f->param_count + 2;
  unsigned resources = 4 * cost + 3 * f->local_count +
                       2 * f->param_count + 16;
  bool hot = !scope->plan && !b->leaf_only && !scope->returns && scope->in_loop && cost <= 16;
  /* Like LLVM's threshold bonus for calls in loops: a call that repeats
     may be twice the size, still within the caller's growth budget.
     Inside #for/#case unrolled code, cap inlining to tiny leaf helpers
     so unrolling never multiplies big callees across every iteration. */
  unsigned limit = scope->in_unroll ? 16 : (scope->in_loop && !b->leaf_only ? 128 : 64);
  return !(b->sizes[id] > limit || growth > b->budget || resources > b->resource_budget ||
           (!hot && (growth > b->budget - b->reserved_growth ||
                     resources > b->resource_budget - b->reserved_resources)));
}
/* bound, when given, holds argument values already evaluated by the caller. */
static bool inline_call_bound(Inline *b, const InlineScope *scope,
                              const DynIrExpr *site, InlineList *list,
                              DynExprId *result, unsigned depth, const DynExprId *bound) {
  DynIrExpr original = *site, *call = &original;
  bool overridden = b->overridden;
  uint32_t node = overridden ? b->override_node : 0;
  b->overridden = false;
  if (call->kind == DYN_EXPR_INDIRECT_CALL && call->left < b->in->expression_count) {
    uint32_t known_fn = inline_known_callee(b, scope, call->left);
    if (known_fn != UINT32_MAX && b->in->functions[known_fn].return_type == call->type) {
      call->kind = DYN_EXPR_CALL;
      call->integer = known_fn;
      call->left = DYN_NO_EXPR;
    }
  }
  if (call->kind != DYN_EXPR_CALL || (uint64_t)call->item_start + call->item_count > b->in->item_count)
    return false;
  /* Already expanded by inline_hoist; its value is substituted. */
  DynExprId original_site = inline_site(b, site);
  if (!overridden && original_site != DYN_NO_EXPR && inline_sub_lookup(b, original_site, NULL))
    return false;
  if (!overridden && scope->expand) {
    node = inline_plan_node(b, scope, inline_site(b, site));
    if (node) b->plan[node].used = true;
  }
  if (!inline_admits(b, scope, call->integer, call->item_count, depth, node))
    return false;
  const DynIrFunction *f = &b->in->functions[call->integer];
  unsigned cost = b->costs[call->integer];
  unsigned growth = cost + f->param_count + 2;
  unsigned resources = 4 * cost + 3 * f->local_count +
                       2 * f->param_count + 16;
  /* A planned expansion spends the growth its plan reserved; one that
     charges none (inline_growth) spends records from its own allowance. */
  if (node) {
    growth = b->plan[node].growth;
    if (!growth) resources = 0;
  }
  bool hot = node || (!scope->plan && !b->leaf_only && !scope->returns && scope->in_loop && cost <= 16);
  if (hot) {
    b->reserved_growth -= growth < b->reserved_growth ? growth : b->reserved_growth;
    b->reserved_resources -= resources < b->reserved_resources ? resources : b->reserved_resources;
  }
  b->budget -= growth < b->budget ? growth : b->budget;
  b->resource_budget -= resources < b->resource_budget ? resources : b->resource_budget;
  InlineScope nested = {.function = f,
                        .local_base = inline_locals(b, f),
                        .loop_base = inline_loop_base(b, f),
                        .returns = true,
                        .check_origin = (uint32_t)call->integer + 1,
                        .expand = true,
                        .plan = node ? node + 1 : 0,
                        .result_local = UINT32_MAX};
  nested.exit_loop = inline_loop_id(b);
  nested.dispatch_scope = b->dispatch_scope;
  nested.dispatch_arm_start = b->dispatch_arm_start;
  nested.dispatch_arm_count = b->dispatch_arm_count;
  nested.dispatch_select = b->dispatch_select;
  nested.dispatch_shared = b->dispatch_shared;
  b->dispatch_scope = NULL;
  if (f->return_type != DYN_TYPE_VOID && !nested.dispatch_scope) {
    DynIrLocal local = {.name = "__inline_result", .type = f->return_type};
    INLINE_APPEND(b, local, locals_cap, local, nested.result_local);
  }
  if (b->failed)
    return true;
  for (uint32_t i = 0; i < f->param_count; ++i) {
    /* A struct or array parameter the body only reads, given a caller local
       whose address is never taken, reads that local instead of a copy:
       neither side can change it while the body runs. */
    uint32_t param = b->in->params[f->param_start + i].local_id;
    /* A constant (a payload-free enum literal or a const global, such as an
       atomic ordering) given to a parameter the body neither changes nor
       addresses is read as that constant, so the code generator sees its
       value (core/sync/atomic chooses its instructions by it). */
    DynExprId given = b->in->items[call->item_start + i].expression;
    for (uint32_t k = 0; given < b->in->expression_count && b->in->expressions[given].kind == DYN_EXPR_NAME &&
                         k < scope->literal_count; ++k)
      if (scope->literal_from[k] == b->in->expressions[given].integer) given = scope->literal_to[k];
    if (!bound && given < b->in->expression_count && b->in->expressions[given].kind == DYN_EXPR_NAME &&
        b->uniform_params && b->param_literals && b->in->expressions[given].integer < b->in->local_count &&
        b->param_literals[b->in->expressions[given].integer] > 1 && b->in->unstable_locals &&
        !b->in->unstable_locals[b->in->expressions[given].integer] && !b->addressed[b->in->expressions[given].integer])
      given = b->param_literals[b->in->expressions[given].integer] - 2;
    if (!bound && b->written && param < b->in->local_count && nested.literal_count < 8 &&
        !b->written[param] && !b->addressed[param] && given < b->in->expression_count &&
        inline_constant(b->in, &b->in->expressions[given]) &&
        b->in->expressions[given].type == b->in->locals[param].type) {
      nested.literal_from[nested.literal_count] = param;
      nested.literal_to[nested.literal_count++] = given;
      continue;
    }
    if (!bound && b->written && param < b->in->local_count && nested.alias_count < 8 &&
        !b->written[param] && !b->addressed[param] &&
        (dyn_type_is_struct(b->in->locals[param].type) || dyn_type_is_array(b->in->locals[param].type))) {
      DynExprId argument = b->in->items[call->item_start + i].expression;
      const DynIrExpr *named = argument < b->in->expression_count ? &b->in->expressions[argument] : NULL;
      if (named && named->kind == DYN_EXPR_NAME && named->integer < b->in->local_count &&
          !b->addressed[named->integer] && named->type == b->in->locals[param].type) {
        uint32_t target = inline_local(b, scope, (uint32_t)named->integer);
        if (target != UINT32_MAX) {
          nested.alias_from[nested.alias_count] = param;
          nested.alias_to[nested.alias_count++] = target;
          continue;
        }
      }
    }
    /* A pointer parameter the body never rebinds, given &local of a caller
       local, uses that local directly, so taking its address for the call
       no longer keeps it in memory. */
    DynType param_type = param < b->in->local_count ? b->in->locals[param].type : DYN_TYPE_VOID;
    if (!bound && b->rebound && param < b->in->local_count && nested.pointer_count < 8 &&
        !b->rebound[param] && !b->addressed[param] && dyn_type_is_pointer(param_type) &&
        (size_t)(param_type - DYN_TYPE_POINTER_BASE) < b->in->pointer_count) {
      DynExprId argument = b->in->items[call->item_start + i].expression;
      const DynIrExpr *address = argument < b->in->expression_count ? &b->in->expressions[argument] : NULL;
      const DynIrExpr *named = address && address->kind == DYN_EXPR_UNARY && address->op == DYN_OP_ADDRESS &&
                               address->left < b->in->expression_count ? &b->in->expressions[address->left] : NULL;
      if (named && named->kind == DYN_EXPR_NAME && named->integer < b->in->local_count &&
          named->type == b->in->pointers[param_type - DYN_TYPE_POINTER_BASE].pointee) {
        uint32_t target = inline_local(b, scope, (uint32_t)named->integer);
        if (target != UINT32_MAX) {
          nested.pointer_from[nested.pointer_count] = param;
          nested.pointer_to[nested.pointer_count++] = target;
          continue;
        }
      }
    }
    DynIrStmt s = inline_empty(DYN_STMT_LOCAL, call->span);
    s.local_id =
        inline_local(b, &nested, b->in->params[f->param_start + i].local_id);
    if (bound) {
      s.expression = bound[i];
      inline_statement(b, list, s);
      continue;
    }
    /* Arguments run in order before the body, so a call in one expands like
       a statement of the caller. */
    DynExprId argument = b->in->items[call->item_start + i].expression;
    InlineList expansion = {0};
    DynExprId value = DYN_NO_EXPR;
    bool expanded = inline_cast_call(b, scope, argument, &expansion, &value, depth + 1);
    for (size_t j = 0; j < expansion.count; ++j)
      inline_list(b, list, expansion.ids[j]);
    inline_list_release(b, &expansion);
    if (b->failed)
      return true;
    s.expression = expanded ? value : inline_expr(b, scope, argument, 0);
    inline_statement(b, list, s);
  }
  InlineList body = {0};
  b->active[call->integer] = true;
  if (b->partial && b->partial[call->integer] && !nested.dispatch_scope)
    inline_partial(b, &nested, (uint32_t)call->integer, call->span, &body, depth + 1);
  else
    inline_block(b, &nested, f->body_start, f->body_count, &body, depth + 1);
  b->active[call->integer] = false;
  DynIrStmt exit = inline_empty(DYN_STMT_BREAK, call->span);
  exit.target_loop_id = nested.exit_loop;
  inline_statement(b, &body, exit);
  DynIrStmt loop = inline_empty(DYN_STMT_FOR, call->span);
  loop.loop_id = nested.exit_loop;
  loop.body_count = (uint32_t)body.count;
  loop.body_start = inline_children(b, &body);
  inline_statement(b, list, loop);
  *result = nested.result_local == UINT32_MAX
                ? DYN_NO_EXPR
                : inline_name(b, nested.result_local, call->span);
  ++b->expansions;
  return true;
}
static bool inline_call(Inline *b, const InlineScope *scope,
                        const DynIrExpr *site, InlineList *list,
                        DynExprId *result, unsigned depth) {
  return inline_call_bound(b, scope, site, list, result, depth, NULL);
}
/* The one function a pointer of this type can hold, or UINT32_MAX. */
static uint32_t inline_guess(const Inline *b, DynType type) {
  for (size_t i = 0; i < b->guess_count; ++i)
    if (b->guess_types[i] == type) return b->guess_functions[i];
  return UINT32_MAX;
}
static DynExprId inline_call_of(Inline *b, const DynIrExpr *site, DynExprKind kind,
                                uint64_t integer, DynExprId callee,
                                const DynExprId *arguments) {
  DynIrExpr call = *site;
  call.kind = kind;
  call.integer = integer;
  call.left = callee;
  call.right = DYN_NO_EXPR;
  call.item_start = (uint32_t)b->out.item_count;
  if (!inline_grow(b, (void **)&b->out.items, &b->items_cap,
                   b->out.item_count - b->base_item + site->item_count, sizeof(*b->out.items)))
    return DYN_NO_EXPR;
  for (uint32_t i = 0; i < site->item_count; ++i) {
    DynIrItem item = b->in->items[site->item_start + i];
    item.expression = arguments[i];
    b->out.items[b->out.item_count - b->base_item] = item;
    ++b->out.item_count;
  }
  uint32_t id;
  INLINE_APPEND(b, expression, expressions_cap, call, id);
  return id;
}
/* A call through a pointer whose type only one taken function has becomes
     if pointer == that { inlined body } else { pointer(arguments) }
   The comparison keeps any other value correct; it only predicts the common
   case of a struct field that always holds the same function. Only the
   inlined branch evaluates the arguments first: the other keeps the call,
   which checks a nil pointer before its arguments' own checks. */
static bool inline_guarded_call(Inline *b, const InlineScope *scope,
                                const DynIrExpr *site, InlineList *list,
                                DynExprId *result, unsigned depth) {
  const DynIrExpr call = *site;
  if (call.kind != DYN_EXPR_INDIRECT_CALL || call.left >= b->in->expression_count ||
      call.item_count > 16 ||
      (uint64_t)call.item_start + call.item_count > b->in->item_count)
    return false;
  DynType pointer = b->in->expressions[call.left].type;
  uint32_t guess = inline_guess(b, pointer);
  uint32_t node = guess == UINT32_MAX || !scope->expand ? 0 : inline_plan_node(b, scope, inline_site(b, site));
  if (node) b->plan[node].used = true;
  if (guess == UINT32_MAX || !inline_admits(b, scope, guess, call.item_count, depth, node) ||
      b->in->functions[guess].return_type != call.type)
    return false;
  DynIrLocal holder = {.name = "__guard_callee", .type = pointer};
  uint32_t callee;
  INLINE_APPEND(b, local, locals_cap, holder, callee);
  DynIrStmt capture = inline_empty(DYN_STMT_LOCAL, call.span);
  capture.check_origin = scope->check_origin;
  capture.local_id = callee;
  capture.expression = inline_expr(b, scope, call.left, 0);
  inline_statement(b, list, capture);
  DynExprId arguments[16], names[16];
  InlineList direct = {0}, indirect = {0};
  for (uint32_t i = 0; i < call.item_count && !b->failed; ++i) {
    DynExprId argument = b->in->items[call.item_start + i].expression;
    DynIrLocal value = {.name = "__guard_argument", .type = b->in->expressions[argument].type};
    uint32_t local;
    INLINE_APPEND(b, local, locals_cap, value, local);
    DynIrStmt s = inline_empty(DYN_STMT_LOCAL, call.span);
    s.check_origin = scope->check_origin;
    s.local_id = local;
    InlineList expansion = {0};
    DynExprId expanded = DYN_NO_EXPR;
    bool done = inline_cast_call(b, scope, argument, &expansion, &expanded, depth + 1);
    for (size_t j = 0; j < expansion.count; ++j)
      inline_list(b, &direct, expansion.ids[j]);
    inline_list_release(b, &expansion);
    s.expression = done ? expanded : inline_expr(b, scope, argument, 0);
    inline_statement(b, &direct, s);
    arguments[i] = local;
  }
  uint32_t answer = UINT32_MAX;
  if (call.type != DYN_TYPE_VOID) {
    DynIrLocal value = {.name = "__guard_result", .type = call.type};
    INLINE_APPEND(b, local, locals_cap, value, answer);
  }
  if (b->failed) {
    inline_list_release(b, &direct);
    return true;
  }
  for (uint32_t i = 0; i < call.item_count; ++i) names[i] = inline_name(b, arguments[i], call.span);
  DynIrExpr known = call;
  known.kind = DYN_EXPR_CALL;
  known.integer = guess;
  DynExprId value = DYN_NO_EXPR;
  b->override_node = node;
  b->overridden = true;
  if (!inline_call_bound(b, scope, &known, &direct, &value, depth, names))
    value = inline_call_of(b, &call, DYN_EXPR_CALL, guess, DYN_NO_EXPR, names);
  for (int branch = 0; branch < 2; ++branch) {
    InlineList *into = branch ? &indirect : &direct;
    if (branch) {
      for (uint32_t i = 0; i < call.item_count; ++i)
        names[i] = inline_expr(b, scope, b->in->items[call.item_start + i].expression, 0);
      value = inline_call_of(b, &call, DYN_EXPR_INDIRECT_CALL, call.integer,
                             inline_name(b, callee, call.span), names);
    }
    DynIrStmt s = inline_empty(answer == UINT32_MAX ? DYN_STMT_EXPR : DYN_STMT_ASSIGN, call.span);
    s.check_origin = scope->check_origin;
    s.local_id = answer;
    s.expression = value;
    if (answer != UINT32_MAX || value != DYN_NO_EXPR) inline_statement(b, into, s);
  }
  DynIrExpr function = {.kind = DYN_EXPR_FUNCTION, .type = pointer, .integer = guess,
                        .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = call.span};
  DynIrExpr same = {.kind = DYN_EXPR_BINARY, .op = DYN_OP_EQ, .type = DYN_TYPE_BOOL,
                    .right = DYN_NO_EXPR, .span = call.span};
  same.left = inline_name(b, callee, call.span);
  INLINE_APPEND(b, expression, expressions_cap, function, same.right);
  DynIrStmt choice = inline_empty(DYN_STMT_IF, call.span);
  choice.check_origin = scope->check_origin;
  INLINE_APPEND(b, expression, expressions_cap, same, choice.expression);
  choice.body_count = (uint32_t)direct.count;
  choice.body_start = inline_children(b, &direct);
  choice.else_count = (uint32_t)indirect.count;
  choice.else_start = inline_children(b, &indirect);
  inline_statement(b, list, choice);
  *result = answer == UINT32_MAX ? DYN_NO_EXPR : inline_name(b, answer, call.span);
  ++b->expansions;
  return true;
}
/* Expand only an unconditional first-evaluated call spine. A literal left
   sibling permits descent into a binary right operand; logical right operands
   never do. Other siblings retain their position after the expanded call.
   The 32-node cap bounds work and keeps wrapper copying in the ordinary rebuild
   baseline: these nodes replace original nodes, not extra expansion records. */
static bool inline_literal(const DynIrExpr *e) {
  return e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_CHAR ||
         e->kind == DYN_EXPR_FLOAT || e->kind == DYN_EXPR_BOOL ||
         e->kind == DYN_EXPR_NIL || e->kind == DYN_EXPR_FUNCTION;
}
/* Evaluating a call before this operand cannot change the operand's value
   or trap order: a literal, or a local no pointer can reach. */
static bool inline_stable_operand(const DynIrProgram *ir, const bool *addressed, DynExprId id) {
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (inline_literal(e)) return true;
  return addressed && e->kind == DYN_EXPR_NAME && (uint64_t)e->integer < ir->local_count &&
         !addressed[e->integer];
}
/* Whether id may contain a call, within a small bound; unknown counts as yes. */
static bool inline_has_call(const DynIrProgram *ir, DynExprId id, unsigned *budget) {
  if (id == DYN_NO_EXPR) return false;
  if (id >= ir->expression_count || !*budget) return true;
  --*budget;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_CALL || e->kind == DYN_EXPR_INDIRECT_CALL || e->item_count) return true;
  return inline_has_call(ir, e->left, budget) || inline_has_call(ir, e->right, budget);
}
/* Whether s is `for condition { ... }` with a call in its condition. */
static bool inline_condition_loop(const Inline *b, const DynIrStmt *s) {
  unsigned budget = 32;
  return s->kind == DYN_STMT_FOR && !s->for_range && s->target == DYN_NO_EXPR &&
         s->expression < b->in->expression_count && inline_has_call(b->in, s->expression, &budget);
}
/* A scalar operand without calls: capturing it first keeps the order, and a
   call inside it is left for the spine to expand instead. */
static bool inline_scalar_operand(const DynIrProgram *ir, DynExprId id) {
  unsigned budget = 32;
  if (id >= ir->expression_count || inline_has_call(ir, id, &budget)) return false;
  DynType t = ir->expressions[id].type;
  return (t >= DYN_TYPE_BOOL && t <= DYN_TYPE_F64) || t == DYN_TYPE_RAWPTR || t == DYN_TYPE_CSTR ||
         dyn_type_is_pointer(t) || dyn_type_is_enum(t);
}
static DynExprId inline_spine(const DynIrProgram *ir, const bool *addressed, DynExprId id,
                               DynExprId wrappers[32], bool right[32],
                               unsigned *wrapper_count) {
  unsigned count = 0;
  while (id < ir->expression_count) {
    const DynIrExpr *e = &ir->expressions[id];
    bool conversion = e->kind == DYN_EXPR_CAST || e->kind == DYN_EXPR_CONVERT ||
                      e->kind == DYN_EXPR_BITCAST;
    /* A dereference of the call's result still follows the call. */
    bool unary = e->kind == DYN_EXPR_UNARY &&
                 (e->op == DYN_OP_NEG || e->op == DYN_OP_NOT || e->op == DYN_OP_BIT_NOT || e->op == DYN_OP_DEREF);
    bool binary = e->kind == DYN_EXPR_BINARY;
    if (!conversion && !unary && !binary) break;
    if (count == 32 || e->item_count || (!binary && e->right != DYN_NO_EXPR))
      return DYN_NO_EXPR;
    /* Any other scalar left operand is captured in a local first, so it is
       still read before the call runs, as SSA form orders it for LLVM. */
    bool descend_right = binary && e->op != DYN_OP_LOGICAL_AND && e->op != DYN_OP_LOGICAL_OR &&
                         (inline_stable_operand(ir, addressed, e->left) ||
                          inline_scalar_operand(ir, e->left));
    wrappers[count] = id;
    right[count++] = descend_right;
    id = descend_right ? e->right : e->left;
  }
  *wrapper_count = count;
  return id;
}
static bool inline_would_expand(const Inline *b, const InlineScope *scope, DynExprId id, unsigned depth);
static bool inline_stable_arg(const DynIrProgram *ir, const bool *addressed, DynExprId id) {
  if (inline_stable_operand(ir, addressed, id)) return true;
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  return e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS &&
         e->left < ir->expression_count && ir->expressions[e->left].kind == DYN_EXPR_NAME;
}
static bool inline_cast_call(Inline *b, const InlineScope *scope,
                             DynExprId id, InlineList *list,
                             DynExprId *result, unsigned depth) {
  DynExprId wrappers[32];
  bool right[32];
  unsigned count = 0;
  id = inline_spine(b->in, b->addressed, id, wrappers, right, &count);
  if (id >= b->in->expression_count) return false;
  bool any_rhs_expand = false;
  if (scope->expand && depth < 16) {
    for (unsigned i = count; i-- > 0;) {
      if (right[i]) continue;
      const DynIrExpr *w = &b->in->expressions[wrappers[i]];
      if (w->kind == DYN_EXPR_BINARY && w->op != DYN_OP_LOGICAL_AND && w->op != DYN_OP_LOGICAL_OR &&
          inline_would_expand(b, scope, w->right, depth + 1)) {
        any_rhs_expand = true;
        break;
      }
    }
  }
  const DynIrExpr *site = &b->in->expressions[id];
  if (site->kind != DYN_EXPR_CALL && site->kind != DYN_EXPR_INDIRECT_CALL && !any_rhs_expand) return false;
  /* Capture only for a call (or a direct call's argument, or a right binary
     sibling) that will expand, so a kept call with kept arguments costs nothing. */
  bool needs_capture = false;
  for (unsigned i = 0; i < count; ++i)
    if (right[i] && !inline_stable_operand(b->in, b->addressed, b->in->expressions[wrappers[i]].left))
      needs_capture = true;
  if (needs_capture && !any_rhs_expand && !inline_would_expand(b, scope, id, depth))
    return false;
  /* Read each unstable left operand into a local, outermost first, before the call. */
  uint32_t hoisted[32];
  InlineList captures = {0}, body = {0};
  for (unsigned i = 0; i < count && !b->failed; ++i) {
    hoisted[i] = UINT32_MAX;
    const DynIrExpr *w = &b->in->expressions[wrappers[i]];
    if (!right[i] || inline_stable_operand(b->in, b->addressed, w->left)) continue;
    DynIrLocal value = {.name = "__inline_operand", .type = b->in->expressions[w->left].type};
    INLINE_APPEND(b, local, locals_cap, value, hoisted[i]);
    if (b->failed) break;
    DynIrStmt capture = inline_empty(DYN_STMT_LOCAL, w->span);
    capture.check_origin = scope->check_origin;
    capture.local_id = hoisted[i];
    capture.expression = inline_expr(b, scope, w->left, 0);
    inline_statement(b, &captures, capture);
  }
  /* A call that does not expand leaves no captures behind unless an argument
     of a non-variadic direct call expands in left-to-right order before the
     call runs. The input shares the output's expression array, so every call
     that can grow it moves the site: read it again by id. */
  site = &b->in->expressions[id];
  bool expanded = !b->failed &&
                  (inline_call(b, scope, site, &body, result, depth) ||
                   inline_guarded_call(b, scope, &b->in->expressions[id], &body, result, depth));
  site = &b->in->expressions[id];
  if (!expanded && !b->failed && scope->expand && depth < 16 &&
      site->kind == DYN_EXPR_CALL && site->integer < b->in->function_count &&
      !b->in->functions[site->integer].variadic &&
      site->item_count > 0 && site->item_count <= 32 &&
      (uint64_t)site->item_start + site->item_count <= b->in->item_count) {
    int last_expanding = -1;
    for (uint32_t i = 0; i < site->item_count; ++i) {
      DynExprId arg = b->in->items[site->item_start + i].expression;
      if (inline_would_expand(b, scope, arg, depth + 1)) last_expanding = (int)i;
    }
    if (last_expanding >= 0) {
      DynExprId args[32];
      bool any_arg_expanded = false;
      for (uint32_t i = 0; i < site->item_count && !b->failed; ++i, site = &b->in->expressions[id]) {
        DynExprId arg = b->in->items[site->item_start + i].expression;
        DynSpan site_span = site->span;
        InlineList arg_body = {0};
        DynExprId arg_val = DYN_NO_EXPR;
        bool arg_exp = inline_cast_call(b, scope, arg, &arg_body, &arg_val, depth + 1);
        for (size_t j = 0; j < arg_body.count; ++j) inline_list(b, &body, arg_body.ids[j]);
        inline_list_release(b, &arg_body);
        if (b->failed) break;
        if (arg_exp) {
          any_arg_expanded = true;
          if ((int)i < last_expanding && arg_val < b->out.expression_count) {
            const DynIrExpr *ae = inline_out_expr(b, arg_val);
            if (ae->kind != DYN_EXPR_NAME && !inline_literal(ae)) {
              DynIrLocal holder = {.name = "__inline_arg", .type = ae->type};
              uint32_t local;
              INLINE_APPEND(b, local, locals_cap, holder, local);
              if (!b->failed) {
                DynIrStmt cap = inline_empty(DYN_STMT_LOCAL, site_span);
                cap.check_origin = scope->check_origin;
                cap.local_id = local;
                cap.expression = arg_val;
                inline_statement(b, &body, cap);
                arg_val = inline_name(b, local, site_span);
              }
            }
          }
          args[i] = arg_val;
        } else if ((int)i < last_expanding && !inline_stable_arg(b->in, b->addressed, arg)) {
          DynIrLocal holder = {.name = "__inline_arg", .type = b->in->expressions[arg].type};
          uint32_t local;
          INLINE_APPEND(b, local, locals_cap, holder, local);
          if (!b->failed) {
            DynIrStmt cap = inline_empty(DYN_STMT_LOCAL, site_span);
            cap.check_origin = scope->check_origin;
            cap.local_id = local;
            cap.expression = inline_expr(b, scope, arg, 0);
            inline_statement(b, &body, cap);
            args[i] = inline_name(b, local, site_span);
          }
        } else {
          args[i] = inline_expr(b, scope, arg, 0);
        }
      }
      site = &b->in->expressions[id];
      if (!b->failed && any_arg_expanded) {
        *result = inline_call_of(b, site, DYN_EXPR_CALL, site->integer, DYN_NO_EXPR, args);
        expanded = true;
      }
    }
  }
  if (!expanded && any_rhs_expand && !b->failed) {
    *result = inline_expr(b, scope, id, 0);
    expanded = true;
  }
  if (expanded || b->failed) {
    for (size_t i = 0; i < captures.count; ++i) inline_list(b, list, captures.ids[i]);
    for (size_t i = 0; i < body.count; ++i) inline_list(b, list, body.ids[i]);
  }
  inline_list_release(b, &captures);
  inline_list_release(b, &body);
  if (!expanded) return b->failed;
  while (count && !b->failed) {
    --count;
    DynIrExpr e = b->in->expressions[wrappers[count]];
    if (!e.check_origin) e.check_origin = scope->check_origin;
    if (right[count]) {
      e.left = hoisted[count] != UINT32_MAX ? inline_name(b, hoisted[count], e.span)
                                            : inline_expr(b, scope, e.left, 0);
      e.right = *result;
    } else if (scope->expand && depth < 16 && e.kind == DYN_EXPR_BINARY &&
               e.op != DYN_OP_LOGICAL_AND && e.op != DYN_OP_LOGICAL_OR &&
               inline_would_expand(b, scope, e.right, depth + 1)) {
      DynExprId lhs_val = *result;
      if (lhs_val < b->out.expression_count && !inline_literal(inline_out_expr(b, lhs_val))) {
        DynIrLocal holder = {.name = "__inline_lhs", .type = inline_out_expr(b, lhs_val)->type};
        uint32_t local;
        INLINE_APPEND(b, local, locals_cap, holder, local);
        if (!b->failed) {
          DynIrStmt cap = inline_empty(DYN_STMT_LOCAL, e.span);
          cap.check_origin = scope->check_origin;
          cap.local_id = local;
          cap.expression = lhs_val;
          inline_statement(b, list, cap);
          lhs_val = inline_name(b, local, e.span);
        }
      }
      InlineList rhs_body = {0};
      DynExprId rhs_val = DYN_NO_EXPR;
      DynExprId orig_right = b->in->expressions[wrappers[count]].right;
      bool rhs_exp = !b->failed && inline_cast_call(b, scope, orig_right, &rhs_body, &rhs_val, depth + 1);
      for (size_t j = 0; j < rhs_body.count; ++j) inline_list(b, list, rhs_body.ids[j]);
      inline_list_release(b, &rhs_body);
      if (b->failed) break;
      e = b->in->expressions[wrappers[count]];
      if (!e.check_origin) e.check_origin = scope->check_origin;
      e.left = lhs_val;
      e.right = rhs_exp ? rhs_val : inline_expr(b, scope, orig_right, 0);
    } else {
      e.left = *result;
      e.right = inline_expr(b, scope, e.right, 0);
    }
    INLINE_APPEND(b, expression, expressions_cap, e, *result);
  }
  return true;
}
static bool inline_logical(const DynIrProgram *ir, DynExprId id) {
  if (id >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[id];
  return e->kind == DYN_EXPR_BINARY && (e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR);
}
/* Whether the call that id's spine starts with (or, for a direct call, any of
   its arguments) would expand. It only looks at the plan and the budget, and
   changes neither. */
static bool inline_would_expand(const Inline *b, const InlineScope *scope, DynExprId id, unsigned depth) {
  if (depth > 16) return false;
  DynExprId wrappers[32];
  bool right[32];
  unsigned count = 0;
  id = inline_spine(b->in, b->addressed, id, wrappers, right, &count);
  if (id >= b->in->expression_count) return false;
  const DynIrExpr *site = &b->in->expressions[id];
  if (site->kind == DYN_EXPR_CALL || site->kind == DYN_EXPR_INDIRECT_CALL) {
    uint64_t target = site->integer;
    if (site->kind == DYN_EXPR_INDIRECT_CALL) {
      target = site->left < b->in->expression_count ? inline_known_callee(b, scope, site->left) : UINT32_MAX;
      if (target == UINT32_MAX && site->left < b->in->expression_count)
        target = inline_guess(b, b->in->expressions[site->left].type);
    }
    if (!inline_sub_lookup(b, id, NULL)) {
      if (target != UINT32_MAX &&
          inline_admits(b, scope, target, site->item_count, depth, inline_plan_node(b, scope, id)))
        return true;
      if (site->kind == DYN_EXPR_CALL && depth < 16 && site->integer < b->in->function_count &&
          !b->in->functions[site->integer].variadic && site->item_count > 0 && site->item_count <= 32 &&
          (uint64_t)site->item_start + site->item_count <= b->in->item_count) {
        for (uint32_t i = 0; i < site->item_count; ++i)
          if (inline_would_expand(b, scope, b->in->items[site->item_start + i].expression, depth + 1))
            return true;
      }
    }
  }
  if (depth < 16) {
    for (unsigned i = count; i-- > 0;) {
      if (right[i]) continue;
      const DynIrExpr *w = &b->in->expressions[wrappers[i]];
      if (w->kind == DYN_EXPR_BINARY && w->op != DYN_OP_LOGICAL_AND && w->op != DYN_OP_LOGICAL_OR &&
          inline_would_expand(b, scope, w->right, depth + 1))
        return true;
    }
  }
  return false;
}
static bool inline_short_circuit(const Inline *b, const InlineScope *scope, DynExprId id, unsigned depth,
                                 unsigned level);
/* Whether rebuilding id with inline_value expands any call. */
static bool inline_value_expands(const Inline *b, const InlineScope *scope, DynExprId id, unsigned depth,
                                 unsigned level) {
  return inline_short_circuit(b, scope, id, depth, level) || inline_would_expand(b, scope, id, depth);
}
/* Whether `L && R` or `L || R` must become control flow for a call in it to
   expand: R has one that would, or L does under a short circuit of its own.
   A call that starts L's spine expands without it. */
static bool inline_short_circuit(const Inline *b, const InlineScope *scope, DynExprId id, unsigned depth,
                                 unsigned level) {
  if (!scope->expand || b->leaf_only || level > 16 || !inline_logical(b->in, id)) return false;
  const DynIrExpr *e = &b->in->expressions[id];
  unsigned budget = 32;
  if (!inline_has_call(b->in, e->right, &budget) && !inline_logical(b->in, e->left)) return false;
  return inline_value_expands(b, scope, e->right, depth, level + 1) ||
         inline_short_circuit(b, scope, e->left, depth, level + 1);
}
/* ---- Dispatch: a case on a call that expands ----

   `try f()` and `f() catch ...` are a case on f's result, an error union
   that f returns as an enum literal at each return: `fail .Missing` returns
   the error variant, `return x` the value variant. When f expands under
   the case, each return runs the arm its literal selects right there,
   binding the arm's local to the literal's payload, then leaves the
   expansion:
     case f(a) { .Ok(v) => A  .Err(e) => B }
   becomes, for a body `if bad { fail .E } return x`,
     for { p := a  if bad { e = .E  B  break }  v = x  A  break }
   No union is stored or read back, so the branch that chose the return is
   the only test. Every return must be such a literal, and the body must end
   in a return and have no defers; anything else keeps the call (see
   inline_dispatch_shape). An arm that two returns select is copied when it
   is small and loop-free; otherwise it is shared: those returns bind its
   local and set a selector local, and the arm runs once after the
   expansion, under a test of the selector. */
/* The arm of the case whose arms start at arm_start that a literal of
   variant selects, or UINT32_MAX. */
static uint32_t inline_dispatch_arm(const DynIrProgram *ir, uint32_t arm_start, uint32_t arm_count, uint64_t variant) {
  for (uint32_t i = 0; i < arm_count; ++i) {
    const DynIrCaseArm *arm = &ir->case_arms[arm_start + i];
    if (arm->wildcard) return i;
    for (uint32_t j = 0; j < arm->pattern_count; ++j)
      if (ir->patterns[arm->pattern_start + j].variant == variant) return i;
  }
  return UINT32_MAX;
}
/* Counts in sites, per arm, the returns among the statements that select
   it; false when some return or statement does not fit (see above).
   Statements after a return in the same block never run (the `return` sema
   adds after a body's last `fail`): inline_block leaves them out, and they
   select nothing. */
static bool inline_dispatch_scan(const DynIrProgram *ir, uint32_t start, uint32_t count, DynType type,
                                 uint32_t arm_start, uint32_t arm_count, uint32_t *sites, unsigned depth,
                                 unsigned *budget) {
  if (depth > 32 || (uint64_t)start + count > ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (!*budget) return false;
    --*budget;
    uint32_t id = ir->children[start + i];
    if (id >= ir->statement_count) return false;
    const DynIrStmt *s = &ir->statements[id];
    if (s->kind == DYN_STMT_DEFER || s->kind == DYN_STMT_ERRDEFER) return false;
    if (s->kind == DYN_STMT_RETURN) {
      if (s->expression >= ir->expression_count) return false;
      const DynIrExpr *e = &ir->expressions[s->expression];
      if (e->kind != DYN_EXPR_ENUM || e->type != type || e->item_count > 1 ||
          (uint64_t)e->item_start + e->item_count > ir->item_count)
        return false;
      uint32_t arm = inline_dispatch_arm(ir, arm_start, arm_count, e->integer);
      if (arm == UINT32_MAX) return false;
      uint32_t local = ir->case_arms[arm_start + arm].local_id;
      if (local != UINT32_MAX) {
        DynExprId item = e->item_count ? ir->items[e->item_start].expression : DYN_NO_EXPR;
        if (item >= ir->expression_count || local >= ir->local_count ||
            ir->locals[local].type != ir->expressions[item].type)
          return false;
      }
      ++sites[arm];
      return true;
    }
    if (!inline_dispatch_scan(ir, s->body_start, s->body_count, type, arm_start, arm_count, sites, depth + 1, budget) ||
        !inline_dispatch_scan(ir, s->else_start, s->else_count, type, arm_start, arm_count, sites, depth + 1, budget) ||
        (uint64_t)s->case_arm_start + s->case_arm_count > ir->case_arm_count)
      return false;
    for (uint32_t j = 0; j < s->case_arm_count; ++j) {
      const DynIrCaseArm *arm = &ir->case_arms[s->case_arm_start + j];
      if (!inline_dispatch_scan(ir, arm->body_start, arm->body_count, type, arm_start, arm_count, sites, depth + 1, budget))
        return false;
    }
  }
  return true;
}
/* Whether the case s may dispatch from the body of the call it is on, apart
   from whether that call expands. shared, when given, gets a bit for each
   arm that runs after the expansion instead of at its returns. */
static bool inline_dispatch_shape(const Inline *b, const DynIrStmt *s, uint32_t *shared) {
  const DynIrProgram *ir = b->in;
  if (s->kind != DYN_STMT_CASE || s->expression >= ir->expression_count || !s->case_arm_count ||
      s->case_arm_count > 16 || (uint64_t)s->case_arm_start + s->case_arm_count > ir->case_arm_count)
    return false;
  const DynIrExpr *call = &ir->expressions[s->expression];
  if (call->kind != DYN_EXPR_CALL || call->integer >= ir->function_count || !dyn_type_is_enum(call->type))
    return false;
  const DynIrFunction *f = &ir->functions[call->integer];
  if (f->return_type != call->type || !f->body_count || (uint64_t)f->body_start + f->body_count > ir->child_count ||
      (b->partial && b->partial[call->integer]))
    return false;
  uint32_t last = ir->children[f->body_start + f->body_count - 1];
  if (last >= ir->statement_count || ir->statements[last].kind != DYN_STMT_RETURN) return false;
  for (uint32_t i = 0; i < s->case_arm_count; ++i) {
    const DynIrCaseArm *arm = &ir->case_arms[s->case_arm_start + i];
    if (arm->pointer_binding || (arm->wildcard && arm->local_id != UINT32_MAX) ||
        (uint64_t)arm->pattern_start + arm->pattern_count > ir->pattern_count)
      return false;
    for (uint32_t j = 0; j < arm->pattern_count; ++j)
      if (!ir->patterns[arm->pattern_start + j].is_enum || ir->patterns[arm->pattern_start + j].is_type) return false;
  }
  uint32_t sites[16] = {0};
  unsigned budget = 256;
  if (!inline_dispatch_scan(ir, f->body_start, f->body_count, call->type, s->case_arm_start, s->case_arm_count,
                            sites, 0, &budget))
    return false;
  /* A `T!E` function that only fails (a helper that records an error) is
     the cold path of its callers: expanding it saves nothing. */
  const DynIrEnum *result = call->type - DYN_TYPE_ENUM_BASE < ir->enum_count ? &ir->enums[call->type - DYN_TYPE_ENUM_BASE]
                                                                            : NULL;
  if (result && result->fallible && result->variant_count == 2) {
    uint32_t ok = inline_dispatch_arm(ir, s->case_arm_start, s->case_arm_count, result->variant_start);
    if (ok == UINT32_MAX || !sites[ok] ||
        ok == inline_dispatch_arm(ir, s->case_arm_start, s->case_arm_count, result->variant_start + 1))
      return false;
  }
  for (uint32_t i = 0; i < s->case_arm_count; ++i) {
    const DynIrCaseArm *arm = &ir->case_arms[s->case_arm_start + i];
    if (!sites[i]) continue;
    if ((uint64_t)arm->body_start + arm->body_count > ir->child_count) return false;
    /* The arm runs inside the expansion's block: a defer of its own would
       wait for that block. */
    for (uint32_t j = 0; j < arm->body_count; ++j) {
      uint32_t id = ir->children[arm->body_start + j];
      if (id >= ir->statement_count || ir->statements[id].kind == DYN_STMT_DEFER ||
          ir->statements[id].kind == DYN_STMT_ERRDEFER)
        return false;
    }
    /* Copies would repeat its loop IDs. */
    if (sites[i] > 1 && (inline_has_loop(ir, arm->body_start, arm->body_count, 0) ||
                         inline_cost(ir, arm->body_start, arm->body_count, 0, false) > 16) && shared)
      *shared |= 1u << i;
  }
  return true;
}
static bool inline_pure_expr(const DynIrProgram *ir, DynExprId id, unsigned *remaining);
/* The u32 literal a dispatch selector holds for an arm (0: none). */
static DynExprId inline_select_value(Inline *b, uint64_t value, DynSpan span) {
  DynIrExpr literal = {.kind = DYN_EXPR_INT, .type = DYN_TYPE_U32, .integer = value,
                       .left = DYN_NO_EXPR, .right = DYN_NO_EXPR, .span = span};
  uint32_t id;
  INLINE_APPEND(b, expression, expressions_cap, literal, id);
  return id;
}
static DynExprId inline_value(Inline *b, const InlineScope *scope, DynExprId id, InlineList *list,
                              uint32_t check_origin, unsigned depth, unsigned level);
/* A return in a dispatching body: bind the selected arm's local to the
   literal's payload, run the arm, and leave the expansion. A payload no arm
   binds still runs when it could trap or call. */
static void inline_dispatch_return(Inline *b, const InlineScope *scope, const DynIrStmt *s, InlineList *list,
                                   unsigned depth) {
  const DynIrExpr literal = b->in->expressions[s->expression];
  uint32_t index = inline_dispatch_arm(b->in, scope->dispatch_arm_start, scope->dispatch_arm_count, literal.integer);
  if (index == UINT32_MAX) {
    b->failed = true;
    return;
  }
  const DynIrCaseArm arm = b->in->case_arms[scope->dispatch_arm_start + index];
  DynExprId item = literal.item_count ? b->in->items[literal.item_start].expression : DYN_NO_EXPR;
  unsigned remaining = 64;
  if (item != DYN_NO_EXPR && (arm.local_id != UINT32_MAX || !inline_pure_expr(b->in, item, &remaining))) {
    DynIrStmt bind = inline_empty(DYN_STMT_ASSIGN, s->span);
    bind.check_origin = s->check_origin;
    bind.expression = inline_value(b, scope, item, list, s->check_origin, depth, 0);
    if (arm.local_id != UINT32_MAX) bind.local_id = inline_local(b, scope->dispatch_scope, arm.local_id);
    else {
      DynIrLocal payload = {.name = "__inline_payload", .type = b->in->expressions[item].type};
      INLINE_APPEND(b, local, locals_cap, payload, bind.local_id);
      bind.kind = DYN_STMT_LOCAL;
    }
    if (b->failed) return;
    inline_statement(b, list, bind);
  }
  if (scope->dispatch_shared >> index & 1) {
    DynIrStmt select = inline_empty(DYN_STMT_ASSIGN, s->span);
    select.check_origin = s->check_origin;
    select.local_id = scope->dispatch_select;
    select.expression = inline_select_value(b, index + 1, s->span);
    inline_statement(b, list, select);
  } else
    inline_block(b, scope->dispatch_scope, arm.body_start, arm.body_count, list, depth + 1);
  DynIrStmt exit = inline_empty(DYN_STMT_BREAK, s->span);
  exit.target_loop_id = scope->exit_loop;
  inline_statement(b, list, exit);
}
/* Whether a call that starts s's expression may expand before s: s runs
   its expression first. A case on a call expands only to dispatch (see
   above). A compound assignment to a local no pointer reaches reads the
   same value whether the call runs before or after that read. */
/* A case on a call whose result is an integer, bool or enum without
   payloads (`case kind(value)`) expands its call like a local's
   initializer: the arms only compare the value, so they bind nothing that
   could refer to the call's temporary. */
static bool inline_case_scalar(const Inline *b, const DynIrStmt *s) {
  const DynIrProgram *ir = b->in;
  if (s->kind != DYN_STMT_CASE || s->expression >= ir->expression_count ||
      (uint64_t)s->case_arm_start + s->case_arm_count > ir->case_arm_count)
    return false;
  const DynIrExpr *subject = &ir->expressions[s->expression];
  if (subject->kind != DYN_EXPR_CALL) return false;
  DynType type = subject->type;
  if (dyn_type_is_enum(type)) {
    if (type - DYN_TYPE_ENUM_BASE >= ir->enum_count || ir->enums[type - DYN_TYPE_ENUM_BASE].has_payload) return false;
  } else if (type >= DYN_TYPE_STRUCT_BASE || type == DYN_TYPE_VOID) {
    return false;
  }
  for (uint32_t i = 0; i < s->case_arm_count; ++i)
    if (ir->case_arms[s->case_arm_start + i].local_id != UINT32_MAX) return false;
  return true;
}
static bool inline_eligible(const Inline *b, const DynIrStmt *s) {
  if (s->kind == DYN_STMT_CASE) return inline_dispatch_shape(b, s, NULL) || inline_case_scalar(b, s);
  return s->kind == DYN_STMT_LOCAL || s->kind == DYN_STMT_RETURN ||
         s->kind == DYN_STMT_EXPR || s->kind == DYN_STMT_IF ||
         (s->kind == DYN_STMT_ASSIGN && s->assignment_op == DYN_OP_NONE &&
          inline_simple_target(b, s->target)) ||
         (s->kind == DYN_STMT_ASSIGN && s->assignment_op != DYN_OP_NONE &&
          inline_stable_operand(b->in, b->addressed, s->target));
}
/* Reserve at most one quarter of the existing caller allowance for tiny
   call sites actually observed in its original loops. This is admission
   priority, not additional growth. A failed bounded scan reserves nothing. */
static bool inline_reserve_hot(Inline *b, uint32_t start, uint32_t count,
                                bool in_loop, bool expand, unsigned depth,
                                unsigned *remaining) {
  if (depth > 64 || (uint64_t)start + count > b->in->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    if (!*remaining) return false;
    --*remaining;
    uint32_t id = b->in->children[start + i];
    if (id >= b->in->statement_count) return false;
    const DynIrStmt *s = &b->in->statements[id];
    bool eligible = inline_eligible(b, s);
    if (expand && in_loop && eligible && depth <= 16) {
      DynExprId wrappers[32]; bool right[32]; unsigned n = 0;
      DynExprId e = inline_spine(b->in, b->addressed, s->expression, wrappers, right, &n);
      if (e < b->in->expression_count) {
        const DynIrExpr *call = &b->in->expressions[e];
        if (call->kind == DYN_EXPR_CALL && call->integer < b->in->function_count &&
            !b->active[call->integer]) {
          const DynIrFunction *f = &b->in->functions[call->integer];
          unsigned cost = b->costs[call->integer];
          if (!f->foreign && !f->generic && !f->variadic && !f->is_main &&
              f->local_count <= 128 && cost <= 16 && call->item_count == f->param_count &&
              (uint64_t)call->item_start + call->item_count <= b->in->item_count &&
              (uint64_t)f->param_start + f->param_count <= b->in->param_count) {
            unsigned growth = cost + f->param_count + 2;
            unsigned resources = 4 * cost + 3 * f->local_count + 2 * f->param_count + 16;
            if (growth <= 128 - b->reserved_growth && resources <= 1024 - b->reserved_resources) {
              b->reserved_growth += growth;
              b->reserved_resources += resources;
            }
          }
        }
      }
    }
    bool child_expand = expand && s->kind != DYN_STMT_DEFER;
    bool child_loop = in_loop || s->kind == DYN_STMT_FOR;
    if (!inline_reserve_hot(b, s->body_start, s->body_count, child_loop, child_expand, depth + 1, remaining) ||
        !inline_reserve_hot(b, s->else_start, s->else_count, child_loop, child_expand, depth + 1, remaining)) return false;
    if ((uint64_t)s->case_arm_start + s->case_arm_count > b->in->case_arm_count) return false;
    for (uint32_t j = 0; j < s->case_arm_count; ++j) {
      if (!*remaining) return false;
      --*remaining;
      const DynIrCaseArm *arm = &b->in->case_arms[s->case_arm_start + j];
      if (!inline_reserve_hot(b, arm->body_start, arm->body_count, in_loop, expand, depth + 1, remaining)) return false;
    }
  }
  return true;
}
/* Ranked inlining, in the manner of LLVM's priority inliner. Before a
   caller is rebuilt, its possible expansions form a tree: each call site it
   would expand, and inside each callee the sites that expansion would
   expand in turn. A site's weight estimates how often it runs: 8 for each
   enclosing loop and a half for each enclosing branch, multiplied down the
   tree. Sites are chosen best first by weight over growth, a site only once
   the expansion containing it is chosen, until the caller's budget is
   spent. A rarely run call can then no longer take the budget a hot one
   needs merely because it comes first. */
enum { INLINE_PLAN_NODES = 2048, INLINE_PLAN_VISITS = 65536, INLINE_FLAT_SIZE = 28 };
/* Which parameters the call `site` passes compile-time literals: numbers,
   bools, chars, nil and strings. Used to discount growth for partial functions
   and loop-hot callees whose constant indices/flags collapse checks and unlock
   SROA/store-forwarding when inlined. */
static uint32_t inline_literal_params(const Inline *b, DynExprId site, uint32_t function, double weight) {
  const DynIrProgram *ir = b->in;
  if (site >= ir->expression_count) return 0;
  bool is_partial = b->partial && b->partial[function];
  if (!is_partial && !(weight >= 8 && b->sizes[function] <= 160)) return 0;
  const DynIrExpr *call = &ir->expressions[site];
  if (call->kind != DYN_EXPR_CALL || (uint64_t)call->item_start + call->item_count > ir->item_count) return 0;
  uint32_t mask = 0;
  for (uint32_t i = 0; i < call->item_count && i < 32; ++i) {
    DynExprId arg = ir->items[call->item_start + i].expression;
    if (arg >= ir->expression_count) continue;
    DynExprKind kind = ir->expressions[arg].kind;
    if (kind == DYN_EXPR_INT || kind == DYN_EXPR_BOOL || kind == DYN_EXPR_CHAR || kind == DYN_EXPR_NIL ||
        kind == DYN_EXPR_STRING)
      mask |= UINT32_C(1) << i;
  }
  if (!is_partial && __builtin_popcount(mask) < 2) return 0;
  return mask;
}
static bool inline_short_string_arg(const Inline *b, DynExprId site, uint64_t max_len) {
  const DynIrProgram *ir = b->in;
  if (site >= ir->expression_count) return false;
  const DynIrExpr *call = &ir->expressions[site];
  if (call->kind != DYN_EXPR_CALL || (uint64_t)call->item_start + call->item_count > ir->item_count) return false;
  for (uint32_t i = 0; i < call->item_count; ++i) {
    DynExprId arg = ir->items[call->item_start + i].expression;
    if (arg >= ir->expression_count) continue;
    const DynIrExpr *e = &ir->expressions[arg];
    if (e->kind == DYN_EXPR_STRING && e->integer < ir->string_count &&
        ir->strings[e->integer].length > 0 && ir->strings[e->integer].length <= max_len)
      return true;
  }
  return false;
}
static void inline_plan_add(Inline *b, uint32_t parent, DynExprId site, uint32_t function, double weight) {
  if (b->plan_count >= INLINE_PLAN_NODES) return;
  if (!inline_grow(b, (void **)&b->plan, &b->plan_capacity, b->plan_count + 1, sizeof(*b->plan))) return;
  uint32_t lit = inline_literal_params(b, site, function, weight);
  unsigned growth = 0, resources = 0;
  double score = 0;
  if (site != DYN_NO_EXPR && function < b->in->function_count) {
    const DynIrFunction *f = &b->in->functions[function];
    unsigned cost = b->costs[function];
    growth = b->base_growth[function];
    if (lit && f->param_count) {
      uint32_t used = f->param_count >= 32 ? UINT32_MAX : (UINT32_C(1) << f->param_count) - 1;
      uint64_t cut = (uint64_t)growth * (uint64_t)__builtin_popcount(lit & used) / f->param_count;
      growth -= (unsigned)(cut < growth / 2 ? cut : growth / 2);
    }
    /* At -O3, a small call-free callee receiving a short string literal (e.g.
       `at(p, i, "//")`, `token_is(p, "if")`) unrolls and folds down to 1-2 word
       compares in SSA, shrinking below call overhead. Draw from the bounded
       free-expansion pool instead of starving the caller's growth budget. */
    if (b->opt_level >= 3 && growth > 0 && b->sizes[function] <= 64 &&
        (!b->partial || !b->partial[function]) &&
        inline_short_string_arg(b, site, 8) &&
        !inline_block_calls(b->in, f->body_start, f->body_count, 0)) {
      growth = 0;
    } else if (b->opt_level >= 3 && growth > 4 && b->sizes[function] <= 32 &&
               (!b->partial || !b->partial[function]) &&
               inline_short_string_arg(b, site, 8)) {
      growth = growth / 4;
      if (growth < 4) growth = 4;
    } else if (b->opt_level >= 3 && growth > 4 && b->partial && b->partial[function] &&
               inline_short_string_arg(b, site, 16)) {
      growth = growth / 2;
      if (growth < 4) growth = 4;
    } else if (b->opt_level >= 3 && !b->profile && growth > 4 && b->call_sites &&
               b->call_sites[function] <= 2 && !f->exported && b->sizes[function] <= 64) {
      /* At -O3, a small non-exported helper called from 1-2 sites adds little or
         no net code size when inlined into its callers. */
      growth = growth / 4;
      if (growth < 4) growth = 4;
    }
    resources = 4 * cost + 3 * f->local_count + 2 * f->param_count + 16;
    score = growth ? weight / (double)growth : 1e18 + weight;
  }
  InlinePlan node = {.parent = parent, .function = function, .site = site, .weight = weight, .score = score,
                     .growth = growth, .resources = resources, .literal_params = lit};
  b->plan[b->plan_count++] = node;
}
/* The call an expression's spine starts with, plus nested direct-call
   arguments, as plan nodes. */
static void inline_plan_site(Inline *b, uint32_t parent, DynExprId expression, double weight, unsigned level) {
  DynExprId wrappers[32]; bool right[32]; unsigned n = 0;
  DynExprId e = inline_spine(b->in, b->addressed, expression, wrappers, right, &n);
  if (e >= b->in->expression_count) return;
  const DynIrExpr *call = &b->in->expressions[e];
  if (call->kind == DYN_EXPR_CALL && call->integer < b->in->function_count) {
    inline_plan_add(b, parent, e, (uint32_t)call->integer, weight);
    if (level < 16 && !b->in->functions[call->integer].variadic && call->item_count <= 32 &&
        (uint64_t)call->item_start + call->item_count <= b->in->item_count) {
      for (uint32_t i = 0; i < call->item_count; ++i)
        inline_plan_site(b, parent, b->in->items[call->item_start + i].expression, weight, level + 1);
    }
  } else if (level == 0 && call->kind == DYN_EXPR_INDIRECT_CALL && call->left < b->in->expression_count) {
    uint32_t guess = inline_known_callee(b, NULL, call->left);
    if (guess == UINT32_MAX) guess = inline_guess(b, b->in->expressions[call->left].type);
    if (guess != UINT32_MAX) inline_plan_add(b, parent, e, guess, weight);
  }
  if (level < 16) {
    for (unsigned i = n; i-- > 0;) {
      if (right[i]) continue;
      const DynIrExpr *w = &b->in->expressions[wrappers[i]];
      if (w->kind == DYN_EXPR_BINARY && w->op != DYN_OP_LOGICAL_AND && w->op != DYN_OP_LOGICAL_OR)
        inline_plan_site(b, parent, w->right, weight, level + 1);
    }
  }
}
/* The sites inline_value expands in id: under a short circuit with a call
   on its right, the left side's and the right side's, which runs half as
   often as a branch does; otherwise the spine's. */
static void inline_plan_value(Inline *b, uint32_t parent, DynExprId id, double weight, unsigned level) {
  unsigned budget = 32;
  if (level <= 16 && inline_logical(b->in, id) &&
      (inline_has_call(b->in, b->in->expressions[id].right, &budget) ||
       inline_logical(b->in, b->in->expressions[id].left))) {
    inline_plan_value(b, parent, b->in->expressions[id].left, weight, level + 1);
    inline_plan_value(b, parent, b->in->expressions[id].right, weight / 2, level + 1);
    return;
  }
  inline_plan_site(b, parent, id, weight, 0);
}
/* With a profile, scale turns a statement's measured region count into
   runs per call of the caller being planned (negative: no counts, so the
   static estimates below hold). A site that never ran is not planned. */
static void inline_plan_walk(Inline *b, uint32_t parent, uint32_t start, uint32_t count, double weight,
                             bool expand, unsigned depth, unsigned *visits, double scale) {
  if (depth > 64 || (uint64_t)start + count > b->in->child_count) return;
  for (uint32_t i = 0; i < count; ++i) {
    if (!*visits) return;
    --*visits;
    uint32_t id = b->in->children[start + i];
    if (id >= b->in->statement_count) return;
    const DynIrStmt *s = &b->in->statements[id];
    if (scale >= 0 && b->profile->regions[id] != UINT64_MAX) {
      weight = scale * (double)b->profile->regions[id];
      if (weight > 1e12) weight = 1e12;
    }
    bool eligible = inline_eligible(b, s);
    if (expand && eligible && s->expression < b->in->expression_count && (scale < 0 || weight > 0))
      inline_plan_value(b, parent, s->expression, weight, 0);
    double body = s->kind == DYN_STMT_FOR ? weight * 8 : s->kind == DYN_STMT_IF ? weight / 2 : weight;
    double otherwise = s->kind == DYN_STMT_IF ? weight / 2 : body;
    if (body > 1e6) body = 1e6;
    /* A loop condition runs with the body; inline_one expands it there. */
    /* A loop condition runs as often as its body, give or take one. */
    if (scale >= 0 && s->kind == DYN_STMT_FOR && s->body_count &&
        b->profile->regions[b->in->children[s->body_start]] != UINT64_MAX) {
      body = scale * (double)b->profile->regions[b->in->children[s->body_start]];
      if (body > 1e12) body = 1e12;
    }
    if (expand && inline_condition_loop(b, s) && (scale < 0 || body > 0))
      inline_plan_value(b, parent, s->expression, body, 0);
    bool child_expand = expand && s->kind != DYN_STMT_DEFER;
    inline_plan_walk(b, parent, s->body_start, s->body_count, body, child_expand, depth + 1, visits, scale);
    inline_plan_walk(b, parent, s->else_start, s->else_count, otherwise, child_expand, depth + 1, visits, scale);
    if ((uint64_t)s->case_arm_start + s->case_arm_count > b->in->case_arm_count) return;
    for (uint32_t j = 0; j < s->case_arm_count; ++j) {
      const DynIrCaseArm *arm = &b->in->case_arms[s->case_arm_start + j];
      inline_plan_walk(b, parent, arm->body_start, arm->body_count, weight / 2, expand, depth + 1, visits, scale);
    }
  }
}
/* Whether node may expand at all, apart from the budget. */
static bool inline_plan_fits(const Inline *b, uint32_t node, double caller_entries) {
  const InlinePlan *x = &b->plan[node];
  const DynIrFunction *f = &b->in->functions[x->function];
  const DynIrExpr *call = &b->in->expressions[x->site];
  if (f->foreign || f->generic || f->variadic || f->is_main || f->local_count > 128 ||
      call->item_count != f->param_count || (uint64_t)f->param_start + f->param_count > b->in->param_count ||
      is_backend_intrinsic(f) ||
      f->asm_kept)
    return false;
  /* A repeating site may be twice the size, like LLVM's bonus for loops,
     when it runs often for its size: a large callee behind a branch, such
     as a resize, stays a call. With a profile, a globally hot call site
     gets LLVM PGO's higher size ceiling. */
  unsigned size = b->sizes[x->function];
  bool pgo_hot = b->profile && caller_entries > 0 && b->profile->program_peak > 0 &&
                 caller_entries * x->weight >= (double)b->profile->program_peak / 500.0;
  if (pgo_hot) {
    if (size > 256) return false;
  } else if (!b->profile && b->opt_level >= 3) {
    if (size > 160 || (size > 64 && x->weight < 8)) return false;
  } else if (size > 160 || (size > 128 && !(x->weight >= 8 && __builtin_popcount(x->literal_params) >= 2)) ||
             (size > 64 && !(x->weight >= 8 && (x->weight * 2 >= (double)x->growth ||
                                                __builtin_popcount(x->literal_params) >= 2)))) {
    return false;
  }
  /* No recursion along the chain, and at most 16 deep. */
  unsigned depth = 0;
  for (uint32_t at = x->parent; ; at = b->plan[at].parent) {
    if (b->plan[at].function == x->function || ++depth > 16) return false;
    if (at == 0) break;
  }
  return true;
}
/* Runs per call of the planned caller of one counted run of function's
   body, when a run of it is weight runs per call; negative without counts. */
static double inline_profile_scale(const Inline *b, uint32_t function, double weight) {
  if (!b->profile || b->profile->entries[function] == UINT64_MAX || !b->profile->entries[function]) return -1;
  return weight / (double)b->profile->entries[function];
}
/* The growth an expansion of function charges to the caller's budget: what
   it adds, its records and parameter bindings, less half of the call it
   replaces (the call's own records, as inline_expression_cost counts them;
   half, because the call's argument moves stay as bindings). A callee no
   larger than its call, or a small one with no loop and no call (a bounds
   tested read, `if at >= len { return 0 } return text[at]`), costs nothing:
   once inlined, its tests and loads merge with the caller's. Charging the
   full callee left five of the eleven such reads in DCF's number calls.
   (Charging the only call of a function nothing moved it into its caller,
   which cost tests that read the callee's own code and gained nothing
   measured on lang-compare.) */
static unsigned inline_growth(const Inline *b, uint32_t function) {
  const DynIrFunction *f = &b->in->functions[function];
  bool small = (b->sizes[function] <= 8 || b->flat[function]) && f->local_count <= 8 &&
               !dyn_type_is_struct(f->return_type) && !dyn_type_is_array(f->return_type) &&
               (uint64_t)f->local_start + f->local_count <= b->in->local_count;
  /* A struct or array copy is more than a call, however few records. */
  for (uint32_t i = 0; small && i < f->local_count; ++i) {
    DynType type = b->in->locals[f->local_start + i].type;
    small = !dyn_type_is_struct(type) && !dyn_type_is_array(type);
  }
  if (small) return 0;
  unsigned added = b->costs[function] + f->param_count + 2, saved = (8 + 2 * f->param_count) / 2;
  return added > saved + 4 ? added - saved : 4;
}
static void inline_plan(Inline *b, uint32_t caller) {
  const DynIrFunction *root = &b->in->functions[caller];
  b->plan_count = 0;
  inline_plan_add(b, 0, DYN_NO_EXPR, caller, 1);
  if (!b->plan_count) return;
  b->plan[0].chosen = b->plan[0].closed = true;
  unsigned visits = INLINE_PLAN_VISITS;
  inline_plan_walk(b, 0, root->body_start, root->body_count, 1, true, 0, &visits, inline_profile_scale(b, caller, 1));
  unsigned growth_left = b->budget, resources_left = b->resource_budget;
  /* Expansions that charge no growth (inline_growth) go first and draw on
     a record allowance of their own, twice the ranked one: a lexer makes
     dozens of one-line calls. They neither crowd out the ranked expansions
     nor go unbounded. */
  unsigned free_left = 2 * b->resource_budget;
  b->reserved_growth = b->reserved_resources = 0;
  double caller_entries = b->profile && b->profile->entries[caller] != UINT64_MAX ? (double)b->profile->entries[caller] : 0;
  size_t open_start = 1;
  for (;;) {
    uint32_t best = 0;
    double best_score = 0;
    while (open_start < b->plan_count && b->plan[open_start].closed) ++open_start;
    for (size_t i = open_start; i < b->plan_count; ++i) {
      InlinePlan *x = &b->plan[i];
      if (x->closed) continue;
      unsigned *pool = x->growth ? &resources_left : &free_left;
      if (x->growth > growth_left || x->resources > *pool || !inline_plan_fits(b, (uint32_t)i, caller_entries)) {
        x->closed = true;
        continue;
      }
      if (!best || x->score > best_score) { best = (uint32_t)i; best_score = x->score; }
    }
    if (!best) break;
    InlinePlan *x = &b->plan[best];
    x->closed = true;
    unsigned *pool = x->growth ? &resources_left : &free_left;
    x->chosen = true;
    growth_left -= x->growth;
    *pool -= x->resources;
    b->reserved_growth += x->growth;
    if (x->growth) b->reserved_resources += x->resources;
    const DynIrFunction *f = &b->in->functions[x->function];
    double weight = x->weight;
    inline_plan_walk(b, best, f->body_start, f->body_count, weight, true, 0, &visits,
                     inline_profile_scale(b, x->function, weight));
  }
}
/* An expression that cannot trap or have effects: wrapping arithmetic, no
   division, no memory access but by-value fields. */
static bool inline_pure_expr(const DynIrProgram *ir, DynExprId id, unsigned *remaining) {
  if (id == DYN_NO_EXPR)
    return true;
  if (id >= ir->expression_count || !*remaining)
    return false;
  --*remaining;
  const DynIrExpr *e = &ir->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_INT: case DYN_EXPR_INT128: case DYN_EXPR_FLOAT: case DYN_EXPR_BOOL:
  case DYN_EXPR_CHAR: case DYN_EXPR_NIL: case DYN_EXPR_NAME:
    return true;
  case DYN_EXPR_UNARY:
    if (e->op != DYN_OP_NOT && e->op != DYN_OP_BIT_NOT &&
        !(e->op == DYN_OP_NEG && (e->wrap || e->type == DYN_TYPE_F32 || e->type == DYN_TYPE_F64 || dyn_type_is_simd(e->type))))
      return false;
    break;
  case DYN_EXPR_BINARY:
    if (e->op == DYN_OP_DIV || e->op == DYN_OP_REM)
      return false;
    if (dyn_op_wraps(e->op) && !e->wrap && e->type != DYN_TYPE_F32 && e->type != DYN_TYPE_F64 && !dyn_type_is_simd(e->type))
      return false;
    break;
  case DYN_EXPR_FIELD:
    /* p.x through a pointer reads memory another call may write. */
    if (e->left < ir->expression_count && dyn_type_is_pointer(ir->expressions[e->left].type))
      return false;
    break;
  case DYN_EXPR_CONVERT: case DYN_EXPR_CAST: case DYN_EXPR_BITCAST:
  case DYN_EXPR_STRUCT:
    break;
  default:
    return false;
  }
  if (!inline_pure_expr(ir, e->left, remaining) || !inline_pure_expr(ir, e->right, remaining) ||
      (uint64_t)e->item_start + e->item_count > ir->item_count)
    return false;
  for (uint32_t i = 0; i < e->item_count; ++i)
    if (!inline_pure_expr(ir, ir->items[e->item_start + i].expression, remaining))
      return false;
  return true;
}
/* A single-return leaf whose result depends only on its arguments, without
   traps: running it earlier or later than written changes nothing. */
static bool inline_pure_leaf(const DynIrProgram *ir, uint64_t function) {
  if (function >= ir->function_count) return false;
  const DynIrFunction *f = &ir->functions[function];
  if (f->foreign || f->generic || f->variadic || is_backend_intrinsic(f) ||
      !inline_leaf(ir, f)) return false;
  unsigned remaining = 24;
  return inline_pure_expr(ir, ir->statements[ir->children[f->body_start]].expression, &remaining);
}
/* Whether evaluating id earlier than written gives the same value: pure
   operations on literals, locals no pointer reaches, and pure leaf calls. */
static bool inline_hoistable(const Inline *b, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR) return true;
  if (id >= b->in->expression_count || depth > 32) return false;
  const DynIrExpr *e = &b->in->expressions[id];
  if (inline_literal(e)) return true;
  if (e->kind == DYN_EXPR_NAME)
    return (uint64_t)e->integer < b->in->local_count && !b->addressed[e->integer];
  if (e->kind == DYN_EXPR_CALL) {
    if (!inline_pure_leaf(b->in, e->integer) || (uint64_t)e->item_start + e->item_count > b->in->item_count)
      return false;
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (!inline_hoistable(b, b->in->items[e->item_start + i].expression, depth + 1)) return false;
    return true;
  }
  if (e->kind != DYN_EXPR_UNARY && e->kind != DYN_EXPR_BINARY && e->kind != DYN_EXPR_CONVERT &&
      e->kind != DYN_EXPR_CAST && e->kind != DYN_EXPR_BITCAST)
    return false;
  /* The node itself must be pure; its operands are checked recursively. */
  if (e->kind == DYN_EXPR_UNARY && e->op != DYN_OP_NOT && e->op != DYN_OP_BIT_NOT &&
      !(e->op == DYN_OP_NEG && (e->wrap || e->type == DYN_TYPE_F32 || e->type == DYN_TYPE_F64 || dyn_type_is_simd(e->type))))
    return false;
  if (e->kind == DYN_EXPR_BINARY && (e->op == DYN_OP_DIV || e->op == DYN_OP_REM ||
      (dyn_op_wraps(e->op) && !e->wrap && e->type != DYN_TYPE_F32 && e->type != DYN_TYPE_F64 && !dyn_type_is_simd(e->type))))
    return false;
  return inline_hoistable(b, e->left, depth + 1) && inline_hoistable(b, e->right, depth + 1);
}
/* Pure leaf calls in id, innermost first in evaluation order, except under
   the right operand of && and ||, which may not run. */
static void inline_hoist_sites(const Inline *b, DynExprId id, DynExprId *sites, unsigned *count, unsigned depth) {
  if (id == DYN_NO_EXPR || id >= b->in->expression_count || depth > 32 || *count >= 32) return;
  const DynIrExpr *e = &b->in->expressions[id];
  if (e->kind == DYN_EXPR_BINARY && (e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR)) {
    inline_hoist_sites(b, e->left, sites, count, depth + 1);
    return;
  }
  if (e->kind == DYN_EXPR_CALL) {
    if ((uint64_t)e->item_start + e->item_count > b->in->item_count) return;
    for (uint32_t i = 0; i < e->item_count; ++i)
      inline_hoist_sites(b, b->in->items[e->item_start + i].expression, sites, count, depth + 1);
    if (inline_hoistable(b, id, 0) && *count < 32) sites[(*count)++] = id;
    return;
  }
  if (e->kind == DYN_EXPR_SLICE) inline_hoist_sites(b, (DynExprId)e->integer, sites, count, depth + 1);
  inline_hoist_sites(b, e->left, sites, count, depth + 1);
  inline_hoist_sites(b, e->right, sites, count, depth + 1);
  if ((uint64_t)e->item_start + e->item_count > b->in->item_count) return;
  for (uint32_t i = 0; i < e->item_count; ++i)
    inline_hoist_sites(b, b->in->items[e->item_start + i].expression, sites, count, depth + 1);
}
/* The spine expands one call per statement. Pure leaf calls elsewhere in
   the statement, such as each rotr in rotr(e, 6) ^ rotr(e, 11), expand
   first into locals the rebuilt expression reads. Returns how many sites
   were substituted; inline_hoist_clear undoes them after the statement. */
static unsigned inline_hoist(Inline *b, const InlineScope *scope, DynExprId id, InlineList *list,
                             unsigned depth, DynExprId *sites) {
  unsigned count = 0;
  if (!scope->expand || !b->allow_hoist || b->leaf_only) return 0;
  inline_hoist_sites(b, id, sites, &count, 0);
  unsigned done = 0;
  for (unsigned i = 0; i < count && !b->failed; ++i) {
    if (b->sub_count >= sizeof(b->sub_stack) / sizeof(b->sub_stack[0])) break;
    DynExprId value = DYN_NO_EXPR;
    if (!inline_call(b, scope, &b->in->expressions[sites[i]], list, &value, depth) || value == DYN_NO_EXPR)
      continue;
    b->sub_stack[b->sub_count].key = sites[i];
    b->sub_stack[b->sub_count].value = value;
    ++b->sub_count;
    sites[done++] = sites[i];
  }
  return done;
}
static void inline_hoist_clear(Inline *b, const DynExprId *sites, unsigned count) {
  (void)sites;
  b->sub_count -= count;
}
/* Rebuilds the value of id into list and returns it. `L && R` and `L || R`
   (inline_short_circuit) become control flow on a new bool local, so the
   calls in R expand like a statement's, in the branch that runs R:
     t := L
     if t { t = R }           for &&
     if t {} else { t = R }   for ||
   R runs exactly when it did, after L. Any other value expands the call its
   spine starts with, after the pure leaf calls inline_hoist expands. */
static DynExprId inline_value(Inline *b, const InlineScope *scope, DynExprId id, InlineList *list,
                              uint32_t check_origin, unsigned depth, unsigned level) {
  if (inline_short_circuit(b, scope, id, depth, level)) {
    const DynIrExpr e = b->in->expressions[id];
    DynIrLocal condition = {.name = "__inline_condition", .type = e.type};
    uint32_t local;
    INLINE_APPEND(b, local, locals_cap, condition, local);
    if (b->failed) return DYN_NO_EXPR;
    DynIrStmt first = inline_empty(DYN_STMT_LOCAL, e.span);
    first.check_origin = check_origin;
    first.local_id = local;
    first.expression = inline_value(b, scope, e.left, list, check_origin, depth, level + 1);
    inline_statement(b, list, first);
    InlineList branch = {0};
    DynIrStmt second = inline_empty(DYN_STMT_ASSIGN, e.span);
    second.check_origin = check_origin;
    second.local_id = local;
    second.expression = inline_value(b, scope, e.right, &branch, check_origin, depth + 1, level + 1);
    inline_statement(b, &branch, second);
    DynIrStmt test = inline_empty(DYN_STMT_IF, e.span);
    test.check_origin = check_origin;
    test.expression = inline_name(b, local, e.span);
    uint32_t count = (uint32_t)branch.count, start = inline_children(b, &branch);
    if (e.op == DYN_OP_LOGICAL_AND) {
      test.body_start = start;
      test.body_count = count;
      test.else_start = (uint32_t)b->out.child_count;
    } else {
      test.body_start = (uint32_t)b->out.child_count;
      test.else_start = start;
      test.else_count = count;
    }
    inline_statement(b, list, test);
    return inline_name(b, local, e.span);
  }
  DynExprId hoisted[32];
  unsigned hoisted_count = inline_hoist(b, scope, id, list, depth, hoisted);
  InlineList expansion = {0};
  DynExprId value = DYN_NO_EXPR;
  bool expanded = inline_cast_call(b, scope, id, &expansion, &value, depth);
  for (size_t j = 0; j < expansion.count; ++j) inline_list(b, list, expansion.ids[j]);
  inline_list_release(b, &expansion);
  if (!expanded && !b->failed) value = inline_expr(b, scope, id, 0);
  inline_hoist_clear(b, hoisted, hoisted_count);
  return value;
}
static void inline_one(Inline *b, const InlineScope *scope, DynIrStmt s, InlineList *list, unsigned depth);
static void inline_block(Inline *b, const InlineScope *scope, uint32_t start,
                         uint32_t count, InlineList *list, unsigned depth) {
  if (b->failed)
    return;
  if (depth > 1024 || (uint64_t)start + count > b->in->child_count) {
    b->failed = true;
    return;
  }
  for (uint32_t i = 0; i < count && !b->failed; ++i) {
    uint32_t id = b->in->children[start + i];
    if (id >= b->in->statement_count) {
      b->failed = true;
      break;
    }
    DynIrStmt s = b->in->statements[id];
    if (!s.check_origin) s.check_origin = scope->check_origin;
    inline_one(b, scope, s, list, depth);
    /* What follows a return in a dispatching body never runs, and it may
       select no arm (see inline_dispatch_scan). */
    if (s.kind == DYN_STMT_RETURN && scope->returns && scope->dispatch_scope) break;
  }
}
/* Rebuilds one statement into list, expanding the calls it admits. */
static void inline_one(Inline *b, const InlineScope *scope, DynIrStmt s, InlineList *list, unsigned depth) {
  if (s.kind == DYN_STMT_RETURN && scope->returns && scope->dispatch_scope) {
    inline_dispatch_return(b, scope, &s, list, depth);
    return;
  }
  {
    DynExprId value = DYN_NO_EXPR;
    bool eligible = s.kind == DYN_STMT_CASE ? inline_case_scalar(b, &s) : inline_eligible(b, &s);
    uint32_t shared = 0;
    if (s.kind == DYN_STMT_CASE && scope->expand && inline_dispatch_shape(b, &s, &shared)) {
      uint32_t select = UINT32_MAX;
      if (shared) {
        DynIrLocal selector = {.name = "__inline_arm", .type = DYN_TYPE_U32};
        INLINE_APPEND(b, local, locals_cap, selector, select);
        if (b->failed) return;
      }
      b->dispatch_scope = scope;
      b->dispatch_arm_start = s.case_arm_start;
      b->dispatch_arm_count = s.case_arm_count;
      b->dispatch_select = select;
      b->dispatch_shared = shared;
      InlineList expansion = {0};
      DynExprId none = DYN_NO_EXPR;
      bool expanded = inline_call(b, scope, &b->in->expressions[s.expression], &expansion, &none, depth);
      b->dispatch_scope = NULL;
      if (expanded && shared && !b->failed) {
        DynIrStmt start = inline_empty(DYN_STMT_LOCAL, s.span);
        start.check_origin = s.check_origin;
        start.local_id = select;
        start.expression = inline_select_value(b, 0, s.span);
        inline_statement(b, list, start);
        /* A shared arm's local has a value on every path to its test. */
        for (uint32_t i = 0; i < s.case_arm_count; ++i) {
          uint32_t local = b->in->case_arms[s.case_arm_start + i].local_id;
          if (!(shared >> i & 1) || local == UINT32_MAX) continue;
          DynIrStmt zero = inline_empty(DYN_STMT_LOCAL, s.span);
          zero.check_origin = s.check_origin;
          zero.local_id = inline_local(b, scope, local);
          inline_statement(b, list, zero);
        }
      }
      for (size_t j = 0; j < expansion.count; ++j) inline_list(b, list, expansion.ids[j]);
      inline_list_release(b, &expansion);
      /* The shared arms, each under a test of the selector. */
      for (uint32_t i = 0; expanded && i < s.case_arm_count && !b->failed; ++i) {
        if (!(shared >> i & 1)) continue;
        const DynIrCaseArm arm = b->in->case_arms[s.case_arm_start + i];
        DynIrExpr test = {.kind = DYN_EXPR_BINARY, .op = DYN_OP_EQ, .type = DYN_TYPE_BOOL, .span = s.span};
        test.left = inline_name(b, select, s.span);
        test.right = inline_select_value(b, i + 1, s.span);
        DynIrStmt branch = inline_empty(DYN_STMT_IF, s.span);
        branch.check_origin = s.check_origin;
        INLINE_APPEND(b, expression, expressions_cap, test, branch.expression);
        InlineList body = {0};
        inline_block(b, scope, arm.body_start, arm.body_count, &body, depth + 1);
        branch.body_count = (uint32_t)body.count;
        branch.body_start = inline_children(b, &body);
        branch.else_start = (uint32_t)b->out.child_count;
        inline_statement(b, list, branch);
      }
      if (expanded || b->failed) return;
    }
    /* A short circuit with a call to expand on its right is rebuilt as
       control flow first (inline_value); the assignment target, as for any
       expansion, is captured before the value runs. */
    bool split = eligible && s.kind != DYN_STMT_EXPR && s.expression < b->in->expression_count &&
                 inline_short_circuit(b, scope, s.expression, depth, 0);
    DynExprId hoisted[32];
    unsigned hoisted_count = !split && eligible && s.expression < b->in->expression_count
                                 ? inline_hoist(b, scope, s.expression, list, depth, hoisted) : 0;
    InlineList expansion = {0};
    bool expanded = split || (eligible && s.expression < b->in->expression_count &&
                              inline_cast_call(b, scope, s.expression, &expansion,
                                               &value, depth));
    bool captured = expanded && s.kind == DYN_STMT_ASSIGN &&
                    s.target < b->in->expression_count &&
                    b->in->expressions[s.target].kind != DYN_EXPR_NAME &&
                    b->in->expressions[s.target].kind != DYN_EXPR_GLOBAL;
    if (captured)
      s.target = inline_capture_target(b, scope, s.target, list);
    if (split)
      value = inline_value(b, scope, s.expression, list, s.check_origin, depth, 0);
    for (size_t j = 0; j < expansion.count; ++j)
      inline_list(b, list, expansion.ids[j]);
    inline_list_release(b, &expansion);
    if (b->failed)
      return;
    /* An expanded call with no value has run; `_ = f()` of one is done too. */
    if (expanded && (s.kind == DYN_STMT_EXPR || s.kind == DYN_STMT_ASSIGN) && value == DYN_NO_EXPR) {
      inline_hoist_clear(b, hoisted, hoisted_count);
      return;
    }
    /* `for condition { body }` becomes `for { if condition {} else { break } body }`
       below, so calls in the condition expand like any statement's; a
       `continue` still evaluates the condition next. */
    bool rewrite = scope->expand && inline_condition_loop(b, &s);
    DynExprId condition = s.expression;
    if (rewrite) s.expression = DYN_NO_EXPR;
    else s.expression = expanded ? value : inline_expr(b, scope, s.expression, 0);
    inline_hoist_clear(b, hoisted, hoisted_count);
    if (!captured)
      s.target = inline_expr(b, scope, s.target, 0);
    if (s.kind == DYN_STMT_LOCAL || s.kind == DYN_STMT_ASSIGN ||
        s.kind == DYN_STMT_FOR) {
      /* Non-binding loops use a sentinel local id. */
      if (s.kind != DYN_STMT_FOR || s.for_range || s.target != DYN_NO_EXPR)
        s.local_id = inline_local(b, scope, s.local_id);
    }
    /* An ID outside the function's span would leave its run: give up
       rather than risk two loops sharing one. */
    size_t owner = inline_loop_owner(b, scope->function);
    uint32_t *loop = s.kind == DYN_STMT_FOR ? &s.loop_id
                   : s.kind == DYN_STMT_BREAK || s.kind == DYN_STMT_CONTINUE ? &s.target_loop_id : NULL;
    if (loop && owner != SIZE_MAX &&
        (*loop < b->loop_low[owner] || *loop - b->loop_low[owner] >= b->loop_span[owner]))
      b->failed = true;
    if (loop) *loop += scope->loop_base;
    InlineScope child = *scope;
    if (s.kind == DYN_STMT_FOR)
      child.in_loop = true;
    if (s.from_unroll)
      child.in_unroll = true;
    if (s.kind == DYN_STMT_DEFER)
      child.expand = false;
    InlineList body = {0}, otherwise = {0};
    if (rewrite) {
      DynIrStmt check = inline_empty(DYN_STMT_IF, s.span);
      check.expression = condition;
      check.check_origin = s.check_origin;
      inline_one(b, &child, check, &body, depth + 1);
      if (b->failed) {
        inline_list_release(b, &body);
        return;
      }
      if (body.count == 1) {
        /* Nothing expanded: keep the loop's own condition. */
        s.expression = inline_out_stmt(b, body.ids[0])->expression;
        body.count = 0;
      } else {
        DynIrStmt exit = inline_empty(DYN_STMT_BREAK, s.span);
        exit.target_loop_id = s.loop_id;
        exit.check_origin = s.check_origin;
        InlineList leave = {0};
        inline_statement(b, &leave, exit);
        uint32_t check_id = body.ids[body.count - 1];
        uint32_t leave_start = inline_children(b, &leave);
        inline_out_stmt(b, check_id)->else_start = leave_start;
        inline_out_stmt(b, check_id)->else_count = 1;
      }
    }
    inline_block(b, &child, s.body_start, s.body_count, &body, depth + 1);
    inline_block(b, &child, s.else_start, s.else_count, &otherwise, depth + 1);
    s.body_count = (uint32_t)body.count;
    s.body_start = inline_children(b, &body);
    s.else_count = (uint32_t)otherwise.count;
    s.else_start = inline_children(b, &otherwise);
    if ((uint64_t)s.case_arm_start + s.case_arm_count > b->in->case_arm_count) {
      b->failed = true;
      return;
    }
    uint32_t arm_start = (uint32_t)b->out.case_arm_count;
    if (!inline_grow(b, (void **)&b->out.case_arms, &b->arms_cap,
                     b->out.case_arm_count - b->base_case_arm + s.case_arm_count,
                     sizeof(*b->out.case_arms)))
      return;
    b->out.case_arm_count += s.case_arm_count;
    for (uint32_t j = 0; j < s.case_arm_count; ++j) {
      DynIrCaseArm arm = b->in->case_arms[s.case_arm_start + j];
      arm.local_id = inline_local(b, scope, arm.local_id);
      InlineList arm_body = {0};
      inline_block(b, scope, arm.body_start, arm.body_count, &arm_body,
                   depth + 1);
      arm.body_count = (uint32_t)arm_body.count;
      arm.body_start = inline_children(b, &arm_body);
      b->out.case_arms[(arm_start - b->base_case_arm) + j] = arm;
    }
    s.case_arm_start = arm_start;
    if (s.kind == DYN_STMT_RETURN && scope->returns) {
      if (scope->result_local != UINT32_MAX) {
        DynIrStmt assign = inline_empty(DYN_STMT_ASSIGN, s.span);
        assign.local_id = scope->result_local;
        assign.expression = s.expression;
        inline_statement(b, list, assign);
      }
      DynIrStmt exit = inline_empty(DYN_STMT_BREAK, s.span);
      exit.target_loop_id = scope->exit_loop;
      inline_statement(b, list, exit);
    } else
      inline_statement(b, list, s);
  }
}
static void inline_free(DynIrProgram *ir) {
  free(ir->expressions);
  free(ir->statements);
  free(ir->items);
  free(ir->children);
  free(ir->locals);
  free(ir->params);
  free(ir->functions);
  free(ir->case_arms);
  free(ir->unstable_locals);
  free(ir->local_statements);
}
static int inline_loop_compare(const void *a, const void *b) {
  uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
  return (x > y) - (x < y);
}
/* Expansion reserves disjoint loop-ID ranges, which can become sparse and
   exceed the number of output statements. Consumers index loop tables by ID;
   restore the checked IR invariant with a bounded, identity-preserving map.
   Include retained original prefixes as well as rebuilt executable bodies. */
static bool inline_dense_loops(DynIrProgram *ir) {
  if (ir->statement_count > UINT32_MAX || ir->statement_count > SIZE_MAX / sizeof(uint32_t)) return false;
  uint32_t max_loop_id = 0;
  bool any_for = false;
  for (size_t i = 0; i < ir->statement_count; ++i) {
    if (ir->statements[i].kind == DYN_STMT_FOR) {
      if (ir->statements[i].loop_id > max_loop_id) max_loop_id = ir->statements[i].loop_id;
      any_for = true;
    }
  }
  if (any_for && max_loop_id < (1u << 22)) {
    size_t table_len = (size_t)max_loop_id + 1;
    uint32_t *remap = malloc(table_len * sizeof(*remap));
    if (!remap) return false;
    memset(remap, 0xff, table_len * sizeof(*remap));
    for (size_t i = 0; i < ir->statement_count; ++i)
      if (ir->statements[i].kind == DYN_STMT_FOR) remap[ir->statements[i].loop_id] = 0;
    uint32_t next = 0;
    for (size_t i = 0; i < table_len; ++i)
      if (remap[i] != UINT32_MAX) remap[i] = next++;
    for (size_t i = 0; i < ir->statement_count; ++i) {
      DynIrStmt *s = &ir->statements[i];
      uint32_t *id = s->kind == DYN_STMT_FOR ? &s->loop_id :
                     s->kind == DYN_STMT_BREAK || s->kind == DYN_STMT_CONTINUE
                         ? &s->target_loop_id : NULL;
      if (!id) continue;
      if (*id >= table_len || remap[*id] == UINT32_MAX) { free(remap); return false; }
      *id = remap[*id];
    }
    free(remap);
    return true;
  }
  uint32_t *ids = malloc((ir->statement_count ? ir->statement_count : 1) * sizeof(*ids));
  if (!ids) return false;
  size_t count = 0;
  for (size_t i = 0; i < ir->statement_count; ++i)
    if (ir->statements[i].kind == DYN_STMT_FOR)
      ids[count++] = ir->statements[i].loop_id;
  qsort(ids, count, sizeof(*ids), inline_loop_compare);
  size_t unique = 0;
  for (size_t i = 0; i < count; ++i)
    if (!unique || ids[i] != ids[unique - 1]) ids[unique++] = ids[i];
  for (size_t i = 0; i < ir->statement_count; ++i) {
    DynIrStmt *s = &ir->statements[i];
    uint32_t *id = s->kind == DYN_STMT_FOR ? &s->loop_id :
                   s->kind == DYN_STMT_BREAK || s->kind == DYN_STMT_CONTINUE
                       ? &s->target_loop_id : NULL;
    if (!id) continue;
    size_t low = 0, high = unique;
    while (low < high) {
      size_t mid = low + (high - low) / 2;
      if (ids[mid] < *id) low = mid + 1;
      else high = mid;
    }
    if (low == unique || ids[low] != *id) { free(ids); return false; }
    *id = (uint32_t)low;
  }
  free(ids);
  return true;
}
#if defined(DYN_COMPILER_BUILD) && !defined(_WIN32)
typedef struct {
  Inline *b;
  bool leaf_only;
} InlinePreTask;
static void inline_preanalyze_worker(void *raw, unsigned id, unsigned total) {
  InlinePreTask *t = raw;
  Inline *b = t->b;
  size_t f0 = b->in->function_count * id / total;
  size_t f1 = b->in->function_count * (id + 1) / total;
  for (size_t i = f0; i < f1; ++i) {
    const DynIrFunction *f = &b->in->functions[i];
    if (f->foreign || f->generic || (b->in->live.functions && !b->in->live.functions[i])) continue;
    uint32_t low = UINT32_MAX, high = UINT32_MAX;
    bool loops = false;
    inline_loop_range(b->in, f->body_start, f->body_count, &low, &high, &loops, 0);
    b->loop_low[i] = low == UINT32_MAX ? 0 : low;
    b->loop_span[i] = low == UINT32_MAX ? 0 : high - low + 1;
    if (loops) {
      b->costs[i] = inline_cost(b->in, f->body_start, f->body_count, 0, false);
      b->sizes[i] = b->costs[i];
      b->flat[i] = false;
    } else {
      unsigned raw_cost = 0, disc = 0;
      inline_cost_both(b->in, f->body_start, f->body_count, 0, &raw_cost, &disc);
      b->costs[i] = raw_cost;
      b->sizes[i] = disc;
      b->flat[i] = disc <= INLINE_FLAT_SIZE && !inline_block_calls(b->in, f->body_start, f->body_count, 0);
    }
    if (b->partial && !t->leaf_only) inline_partial_shape(b, (uint32_t)i);
    b->base_growth[i] = inline_growth(b, (uint32_t)i);
  }
}
typedef struct {
  size_t first, last;
  DynIrExpr *expressions; size_t expression_count;
  DynIrStmt *statements; size_t statement_count;
  DynIrItem *items; size_t item_count;
  uint32_t *children; size_t child_count;
  DynIrLocal *locals; size_t local_count;
  DynIrCaseArm *case_arms; size_t case_arm_count;
  struct { DynExprId id; DynIrExpr value; } *uniform_edits; size_t uniform_edit_count;
  size_t expansions, constants;
  uint32_t loop_used;
  bool failed;
  uint32_t off_e, off_s, off_i, off_c, off_l, off_a, off_loop;
} InlineChunk;
typedef struct {
  Inline *b;
  InlineChunk *chunks;
  size_t chunk_count;
  unsigned budget;
  bool *rebuilt;
  atomic_size_t next;
  atomic_size_t prefix_next;
} InlineParTask;
static void inline_expand_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  InlineParTask *t = raw;
  Inline *main_b = t->b;
  bool *active = calloc(main_b->in->function_count ? main_b->in->function_count : 1, sizeof(*active));
  Inline w = {0};
  w.in = main_b->in;
  w.delta_mode = true;
  w.allow_hoist = true;
  w.uniform_params = main_b->uniform_params;
  w.profile = main_b->profile;
  w.opt_level = main_b->opt_level;
  w.loop_stride = main_b->loop_stride;
  w.costs = main_b->costs;
  w.sizes = main_b->sizes;
  w.base_growth = main_b->base_growth;
  w.call_sites = main_b->call_sites;
  w.flat = main_b->flat;
  w.partial = main_b->partial;
  w.partial_end = main_b->partial_end;
  w.loop_low = main_b->loop_low;
  w.loop_span = main_b->loop_span;
  w.addressed = main_b->addressed;
  w.written = main_b->written;
  w.rebound = main_b->rebound;
  w.param_literals = main_b->param_literals;
  w.escaped = main_b->escaped;
  w.guess_types = main_b->guess_types;
  w.guess_functions = main_b->guess_functions;
  w.guess_count = main_b->guess_count;
  w.active = active;
  w.base_expression = main_b->in->expression_count;
  w.base_statement = main_b->in->statement_count;
  w.base_item = main_b->in->item_count;
  w.base_child = main_b->in->child_count;
  w.base_local = main_b->in->local_count;
  w.base_case_arm = main_b->in->case_arm_count;
  for (;;) {
    size_t ci = atomic_fetch_add(&t->next, 1);
    if (ci >= t->chunk_count) break;
    InlineChunk *c = &t->chunks[ci];
    if (!active) { c->failed = true; continue; }
    w.out = (DynIrProgram){0};
    w.out.expression_count = w.base_expression;
    w.out.statement_count = w.base_statement;
    w.out.item_count = w.base_item;
    w.out.child_count = w.base_child;
    w.out.local_count = w.base_local;
    w.out.case_arm_count = w.base_case_arm;
    w.expressions_cap = w.statements_cap = w.items_cap = w.children_cap = w.locals_cap = w.arms_cap = 0;
    w.uniform_edits = NULL; w.uniform_edit_count = w.uniform_edit_capacity = 0;
    w.expansions = 0; w.constants = 0; w.failed = false; w.sub_count = 0;
    w.next_loop = main_b->loop_stride;
    for (size_t i = c->first; i < c->last && !w.failed; ++i) {
      const DynIrFunction *f = &w.in->functions[i];
      if (f->foreign || f->generic || (w.in->live.functions && !w.in->live.functions[i]))
        continue;
      InlineScope scope = {.function = f, .expand = true};
      w.budget = t->budget;
      if (w.profile && w.profile->entries[i] != UINT64_MAX) {
        if (!w.profile->peak[i]) w.budget = 0;
        else if (w.profile->peak[i] >= w.profile->program_peak / 1000) w.budget = 8 * t->budget;
      }
      w.resource_budget = 8 * w.budget;
      w.reserved_growth = w.reserved_resources = 0;
      w.active[i] = true;
      inline_plan(&w, (uint32_t)i);
      scope.plan = 1;
      bool needs_rebuild = false;
      for (size_t k = 1; k < w.plan_count; ++k) {
        if (w.plan[k].chosen) { needs_rebuild = true; break; }
      }
      if (!needs_rebuild && w.uniform_params && f->param_count <= 8 &&
          (uint64_t)f->param_start + f->param_count <= w.in->param_count) {
        for (uint32_t j = 0; j < f->param_count; ++j) {
          uint32_t loc = w.in->params[f->param_start + j].local_id;
          if (loc < w.in->local_count && w.param_literals[loc] > 1) {
            needs_rebuild = true;
            break;
          }
        }
      }
      if (!needs_rebuild) {
        w.active[i] = false;
        continue;
      }
      if (!w.expressions_cap) {
        size_t est_e = w.in->expression_count / t->chunk_count;
        if (est_e < 512) est_e = 512;
        else if (est_e > 8192) est_e = 8192;
        size_t est_s = w.in->statement_count / t->chunk_count;
        if (est_s < 256) est_s = 256;
        else if (est_s > 4096) est_s = 4096;
        (void)inline_grow(&w, (void **)&w.out.expressions, &w.expressions_cap, est_e, sizeof(*w.out.expressions));
        (void)inline_grow(&w, (void **)&w.out.statements, &w.statements_cap, est_s, sizeof(*w.out.statements));
        (void)inline_grow(&w, (void **)&w.out.children, &w.children_cap, est_s, sizeof(*w.out.children));
        if (w.failed) { w.active[i] = false; break; }
      }
      scope.local_base = inline_locals(&w, f);
      scope.loop_base = inline_loop_base(&w, f);
      InlineList body = {0};
      inline_block(&w, &scope, f->body_start, f->body_count, &body, 0);
      w.active[i] = false;
      DynIrFunction *dest = &main_b->out.functions[i];
      dest->body_count = (uint32_t)body.count;
      dest->body_start = inline_children(&w, &body);
      dest->local_start = scope.local_base;
      dest->local_count = (uint32_t)w.out.local_count - scope.local_base;
      if (f->variadic)
        dest->variadic_local_id = inline_local(&w, &scope, f->variadic_local_id);
      for (uint32_t j = 0; j < f->param_count; ++j)
        main_b->out.params[f->param_start + j].local_id =
            inline_local(&w, &scope, w.in->params[f->param_start + j].local_id);
      t->rebuilt[i] = true;
    }
    c->expressions = w.out.expressions; c->expression_count = w.out.expression_count - w.base_expression;
    c->statements = w.out.statements; c->statement_count = w.out.statement_count - w.base_statement;
    c->items = w.out.items; c->item_count = w.out.item_count - w.base_item;
    c->children = w.out.children; c->child_count = w.out.child_count - w.base_child;
    c->locals = w.out.locals; c->local_count = w.out.local_count - w.base_local;
    c->case_arms = w.out.case_arms; c->case_arm_count = w.out.case_arm_count - w.base_case_arm;
    c->uniform_edits = (void *)w.uniform_edits; c->uniform_edit_count = w.uniform_edit_count;
    c->expansions = w.expansions; c->constants = w.constants;
    c->loop_used = w.next_loop - main_b->loop_stride;
    c->failed = w.failed;
  }
  free(active);
  free(w.plan);
  while (w.spare_count) free(w.spare[--w.spare_count].ids);
}
#define INLINE_SHIFT(v, base, delta) ((v) != UINT32_MAX && (v) >= (base) ? (v) + (delta) : (v))
static void inline_merge_worker(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  InlineParTask *t = raw;
  Inline *b = t->b;
  uint32_t be = (uint32_t)b->in->expression_count, bs = (uint32_t)b->in->statement_count;
  uint32_t bi = (uint32_t)b->in->item_count, bc = (uint32_t)b->in->child_count;
  uint32_t bl = (uint32_t)b->in->local_count, ba = (uint32_t)b->in->case_arm_count;
  uint32_t bloop = b->loop_stride;
  for (;;) {
    size_t pi = atomic_fetch_add_explicit(&t->prefix_next, 1, memory_order_relaxed);
    if (pi >= 4) break;
    if (pi == 0 && b->in->item_count)
      memcpy(b->out.items, b->in->items, b->in->item_count * sizeof(*b->out.items));
    else if (pi == 1 && b->in->child_count)
      memcpy(b->out.children, b->in->children, b->in->child_count * sizeof(*b->out.children));
    else if (pi == 2 && b->in->local_count)
      memcpy(b->out.locals, b->in->locals, b->in->local_count * sizeof(*b->out.locals));
    else if (pi == 3 && b->in->case_arm_count)
      memcpy(b->out.case_arms, b->in->case_arms, b->in->case_arm_count * sizeof(*b->out.case_arms));
  }
  for (;;) {
    size_t ci = atomic_fetch_add(&t->next, 1);
    if (ci >= t->chunk_count) break;
    InlineChunk *c = &t->chunks[ci];
    uint32_t de = c->off_e, ds = c->off_s, di = c->off_i, dc = c->off_c, dl = c->off_l, da = c->off_a, dloop = c->off_loop;
    DynIrExpr *dst_e = b->out.expressions + be + de;
    for (size_t k = 0; k < c->expression_count; ++k) {
      DynIrExpr e = c->expressions[k];
      e.left = INLINE_SHIFT(e.left, be, de);
      e.right = INLINE_SHIFT(e.right, be, de);
      if ((e.kind == DYN_EXPR_CATCH && e.boolean) || e.kind == DYN_EXPR_IF || e.kind == DYN_EXPR_CASE)
        e.item_start = INLINE_SHIFT(e.item_start, bc, dc);
      else if (e.kind != DYN_EXPR_OFFSET)
        e.item_start = INLINE_SHIFT(e.item_start, bi, di);
      if (e.kind == DYN_EXPR_NAME) e.integer = INLINE_SHIFT((uint32_t)e.integer, bl, dl);
      else if (e.kind == DYN_EXPR_SLICE) e.integer = INLINE_SHIFT((uint32_t)e.integer, be, de);
      dst_e[k] = e;
    }
    DynIrItem *dst_i = b->out.items + bi + di;
    for (size_t k = 0; k < c->item_count; ++k) {
      DynIrItem it = c->items[k];
      it.expression = INLINE_SHIFT(it.expression, be, de);
      dst_i[k] = it;
    }
    uint32_t *dst_c = b->out.children + bc + dc;
    for (size_t k = 0; k < c->child_count; ++k)
      dst_c[k] = INLINE_SHIFT(c->children[k], bs, ds);
    DynIrStmt *dst_s = b->out.statements + bs + ds;
    for (size_t k = 0; k < c->statement_count; ++k) {
      DynIrStmt st = c->statements[k];
      st.expression = INLINE_SHIFT(st.expression, be, de);
      st.target = INLINE_SHIFT(st.target, be, de);
      st.local_id = INLINE_SHIFT(st.local_id, bl, dl);
      st.body_start = INLINE_SHIFT(st.body_start, bc, dc);
      st.else_start = INLINE_SHIFT(st.else_start, bc, dc);
      st.case_arm_start = INLINE_SHIFT(st.case_arm_start, ba, da);
      if (st.kind == DYN_STMT_FOR) st.loop_id = INLINE_SHIFT(st.loop_id, bloop, dloop);
      else if (st.kind == DYN_STMT_BREAK || st.kind == DYN_STMT_CONTINUE)
        st.target_loop_id = INLINE_SHIFT(st.target_loop_id, bloop, dloop);
      dst_s[k] = st;
    }
    if (c->local_count)
      memcpy(b->out.locals + bl + dl, c->locals, c->local_count * sizeof(*c->locals));
    DynIrCaseArm *dst_a = b->out.case_arms + ba + da;
    for (size_t k = 0; k < c->case_arm_count; ++k) {
      DynIrCaseArm arm = c->case_arms[k];
      arm.body_start = INLINE_SHIFT(arm.body_start, bc, dc);
      arm.local_id = INLINE_SHIFT(arm.local_id, bl, dl);
      dst_a[k] = arm;
    }
    for (size_t i = c->first; i < c->last; ++i) {
      if (!t->rebuilt[i]) continue;
      DynIrFunction *dest = &b->out.functions[i];
      dest->body_start = INLINE_SHIFT(dest->body_start, bc, dc);
      dest->local_start = INLINE_SHIFT(dest->local_start, bl, dl);
      if (dest->variadic) dest->variadic_local_id = INLINE_SHIFT(dest->variadic_local_id, bl, dl);
      for (uint32_t j = 0; j < dest->param_count; ++j)
        b->out.params[dest->param_start + j].local_id =
            INLINE_SHIFT(b->out.params[dest->param_start + j].local_id, bl, dl);
    }
    free(c->expressions); free(c->statements); free(c->items);
    free(c->children); free(c->locals); free(c->case_arms); free(c->uniform_edits);
    c->expressions = NULL; c->statements = NULL; c->items = NULL;
    c->children = NULL; c->locals = NULL; c->case_arms = NULL; c->uniform_edits = NULL;
  }
}
#undef INLINE_SHIFT
#endif
/* budget: growth allowed per caller, in cost units; see inline_admits. */
static bool inline_program_profiled(DynNativeOptimization *o, bool leaf_only, bool uniform_params, unsigned budget,
                                    const ProfileUse *profile) {
  Inline b = {.view = o->ir, .out = o->ir, .loop_stride = 1,
              .leaf_only = leaf_only, .uniform_params = uniform_params, .profile = profile,
              .opt_level = budget >= 512 ? 3u : 2u, .allow_hoist = true};
  b.in = &b.view;
  b.expressions_cap = o->ir.expression_count;
  b.statements_cap = o->ir.statement_count;
  b.out.items = NULL;
  b.out.children = NULL;
  b.out.locals = NULL;
  b.out.params = NULL;
  b.out.functions = NULL;
  b.out.case_arms = NULL;
  b.out.unstable_locals = NULL;
  b.out.local_statements = NULL;
  b.active = calloc(o->ir.function_count ? o->ir.function_count : 1,
                    sizeof(*b.active));
  b.costs = calloc(o->ir.function_count ? o->ir.function_count : 1, sizeof(*b.costs));
  b.partial = calloc(o->ir.function_count ? o->ir.function_count : 1, sizeof(*b.partial));
  b.partial_end = calloc(o->ir.function_count ? o->ir.function_count : 1, sizeof(*b.partial_end));
  b.sizes = calloc(o->ir.function_count ? o->ir.function_count : 1, sizeof(*b.sizes));
  b.base_growth = calloc(o->ir.function_count ? o->ir.function_count : 1, sizeof(*b.base_growth));
  b.flat = calloc(o->ir.function_count ? o->ir.function_count : 1, sizeof(*b.flat));
  b.loop_low = calloc(b.in->function_count ? b.in->function_count : 1, sizeof(uint32_t));
  b.loop_span = calloc(b.in->function_count ? b.in->function_count : 1, sizeof(uint32_t));
  if (!b.active || !b.costs || !b.sizes || !b.base_growth || !b.flat || !b.loop_low || !b.loop_span) {
    free(b.active); free(b.costs); free(b.sizes); free(b.base_growth); free(b.flat);
    free(b.partial); free(b.partial_end); free(b.loop_low); free(b.loop_span);
    return false;
  }
  if (b.in->pointer_count > 0 && b.in->pointer_count <= 1024) {
    size_t cap = 16;
    while (cap < b.in->pointer_count * 2) cap *= 2;
    b.mut_ptr_slots = calloc(cap, sizeof(*b.mut_ptr_slots));
    if (b.mut_ptr_slots) {
      b.mut_ptr_mask = cap - 1;
      for (size_t i = 0; i < b.in->pointer_count; ++i) {
        if (b.in->pointers[i].is_const) continue;
        DynType pt = b.in->pointers[i].pointee;
        uint64_t h = (uint64_t)pt * UINT64_C(0x9e3779b97f4a7c15);
        size_t pos = (size_t)(h ^ (h >> 32)) & b.mut_ptr_mask;
        while (b.mut_ptr_slots[pos].ptr_type && b.mut_ptr_slots[pos].pointee != pt)
          pos = (pos + 1) & b.mut_ptr_mask;
        if (!b.mut_ptr_slots[pos].ptr_type) {
          b.mut_ptr_slots[pos].pointee = pt;
          b.mut_ptr_slots[pos].ptr_type = DYN_TYPE_POINTER_BASE + (DynType)i;
        }
      }
    }
  }
#if defined(DYN_COMPILER_BUILD) && !defined(_WIN32)
  unsigned par_workers = (!leaf_only && b.in->function_count >= 128) ? dyn_pool_online() : 1;
  if (par_workers > 16) par_workers = 16;
  if (par_workers >= 2) {
    InlinePreTask pre = {.b = &b, .leaf_only = leaf_only};
    dyn_pool_run(inline_preanalyze_worker, &pre, par_workers);
  } else
#endif
  for (size_t i = 0; i < b.in->function_count; ++i) {
    const DynIrFunction *f = &b.in->functions[i];
    if (f->foreign || f->generic || (b.in->live.functions && !b.in->live.functions[i])) continue;
    uint32_t low = UINT32_MAX, high = UINT32_MAX;
    bool loops = false;
    inline_loop_range(b.in, f->body_start, f->body_count, &low, &high, &loops, 0);
    b.loop_low[i] = low == UINT32_MAX ? 0 : low;
    b.loop_span[i] = low == UINT32_MAX ? 0 : high - low + 1;
    if (loops) {
      b.costs[i] = inline_cost(b.in, f->body_start, f->body_count, 0, false);
      b.sizes[i] = b.costs[i];
      b.flat[i] = false;
    } else {
      unsigned raw = 0, disc = 0;
      inline_cost_both(b.in, f->body_start, f->body_count, 0, &raw, &disc);
      b.costs[i] = raw;
      b.sizes[i] = disc;
      b.flat[i] = disc <= INLINE_FLAT_SIZE && !inline_block_calls(b.in, f->body_start, f->body_count, 0);
    }
    if (b.partial && !leaf_only) inline_partial_shape(&b, (uint32_t)i);
    b.base_growth[i] = inline_growth(&b, (uint32_t)i);
  }
  /* Reserve the bounded 512-cost-unit O3 allowance (24 at O2) independently
     for each live caller. Nested expansions debit that same reservation.
     A shared pool consumed in declaration order lets unrelated library bodies
     starve later hot loops. Reservations need no redistribution or ordering:
     total expansion charge is at most 512 * live callers. Unreachable bodies
     cannot change any caller's decisions. The callee size, recursion and depth
     limits still apply; no caller can borrow another caller's allowance.

     Physical record bound: relative to rebuilding the original live bodies
     without expansion, added records are <= total resource charge.
     Each caller independently reserves 8 * its ordinary cost allowance.
     Count expressions, items, statements, child IDs, arms, locals and both
     local side tables. Body statements need at most four records after return
     rewriting; expression/item trees and arms are charged individually.
     Parameters add two records each (argument trees replace the original call
     arguments). The 16 fixed records cover loop/exit, result local/name and a
     possible assignment-target capture. Nested copies debit the same budget.
     Borrowed pattern/type/string tables are never cloned.
     Thus additional records <= 4096 * live callers at O3 (192 at O2).
     Expansions that charge no growth (inline_growth) spend a second
     allowance of twice those records, so the whole bound is three times
     that.
     This bounds expansion, not pre-existing DAG unfolding during rebuilding;
     retained original expression/statement/item prefixes belong to baseline.
     Geometric array capacities are less than twice used size (minimum 16). */
#define INLINE_COPY(field, count, cap)                                         \
  do {                                                                         \
    if (inline_grow(&b, (void **)&b.out.field, &b.cap, b.in->count,            \
                    sizeof(*b.out.field)) &&                                   \
        b.in->count)                                                           \
      memcpy(b.out.field, b.in->field, b.in->count * sizeof(*b.out.field));    \
  } while (0)
#if defined(DYN_COMPILER_BUILD) && !defined(_WIN32)
  bool use_parallel = par_workers >= 2 && !leaf_only;
#else
  bool use_parallel = false;
#endif
  if (!use_parallel) {
    INLINE_COPY(items, item_count, items_cap);
    INLINE_COPY(children, child_count, children_cap);
    INLINE_COPY(locals, local_count, locals_cap);
    INLINE_COPY(case_arms, case_arm_count, arms_cap);
  }
  size_t bytes = (b.in->function_count ? b.in->function_count : 1) *
                 sizeof(*b.out.functions);
  b.out.functions = malloc(bytes);
  if (b.out.functions && b.in->function_count)
    memcpy(b.out.functions, b.in->functions, bytes);
  bytes = (b.in->param_count ? b.in->param_count : 1) * sizeof(*b.out.params);
  b.out.params = malloc(bytes);
  if (b.out.params && b.in->param_count)
    memcpy(b.out.params, b.in->params, bytes);
  if (!b.out.functions || !b.out.params)
    b.failed = true;
  b.addressed = calloc(b.in->local_count ? b.in->local_count : 1, sizeof(bool));
  b.written = calloc(b.in->local_count ? b.in->local_count : 1, sizeof(bool));
  b.rebound = calloc(b.in->local_count ? b.in->local_count : 1, sizeof(bool));
  if (!b.addressed || !b.written || !b.rebound) b.failed = true;
  for (size_t i = 0; i < b.in->statement_count && !b.failed; ++i) {
    const DynIrStmt *s = &b.in->statements[i];
    if (s->kind == DYN_STMT_FOR) {
      if (s->loop_id >= b.loop_stride) {
        if (s->loop_id == UINT32_MAX) { b.failed = true; break; }
        b.loop_stride = s->loop_id + 1;
      }
      if (!s->for_pointer || (b.in->live.statements && !b.in->live.statements[i])) continue;
    } else {
      if (b.in->live.statements && !b.in->live.statements[i]) continue;
      if (s->kind != DYN_STMT_ASSIGN && s->kind != DYN_STMT_CASE) continue;
    }
    DynExprId root = DYN_NO_EXPR;
    bool for_ptr = false;
    if (s->kind == DYN_STMT_ASSIGN) {
      if (s->target == DYN_NO_EXPR) {
        if (s->local_id < b.in->local_count) b.written[s->local_id] = b.rebound[s->local_id] = true;
        continue;
      }
      root = s->target;
    } else if (s->kind == DYN_STMT_FOR) {
      root = s->expression;
      for_ptr = true;
    } else {
      /* An enum case may bind its payload by reference; a case on an
         integer, bool or text only reads its subject. */
      if (s->expression < b.in->expression_count &&
          !dyn_type_is_enum(b.in->expressions[s->expression].type) &&
          !dyn_type_is_struct(b.in->expressions[s->expression].type))
        continue;
      root = s->expression;
    }
    if (root < b.in->expression_count && b.in->expressions[root].kind == DYN_EXPR_NAME &&
        (uint64_t)b.in->expressions[root].integer < b.in->local_count)
      b.rebound[b.in->expressions[root].integer] = true;
    for (unsigned d = 0; d < 64 && root != DYN_NO_EXPR && root < b.in->expression_count; ++d) {
      const DynIrExpr *x = &b.in->expressions[root];
      if (x->kind == DYN_EXPR_NAME) {
        if ((uint64_t)x->integer < b.in->local_count) {
          b.written[x->integer] = true;
          if (for_ptr) b.addressed[x->integer] = true;
        }
        break;
      }
      if (x->kind != DYN_EXPR_FIELD && x->kind != DYN_EXPR_INDEX && x->kind != DYN_EXPR_SLICE) break;
      root = x->left;
    }
  }
  b.next_loop = b.loop_stride;
  // Uniform-parameter qualification currently covers native x86-64 SSA only;
  // other backends retain their previous optimization and allocation paths.
  if (b.uniform_params) {
    b.param_literals = calloc(b.in->local_count ? b.in->local_count : 1, sizeof(*b.param_literals));
    b.escaped = calloc(b.in->function_count ? b.in->function_count : 1, sizeof(*b.escaped));
    if (!b.param_literals || !b.escaped) b.failed = true;
  }
  if (!leaf_only && b.opt_level >= 3 && !b.profile && b.in->function_count) {
    b.call_sites = calloc(b.in->function_count, sizeof(*b.call_sites));
  }
  for (size_t i = 0; i < b.in->expression_count && !b.failed; ++i) {
    if (b.in->live.expressions && !b.in->live.expressions[i]) continue;
    const DynIrExpr *e = &b.in->expressions[i];
    if (e->kind == DYN_EXPR_CALL) {
      /* Only live calls decide a uniform argument: an unreachable caller, such
         as one in an imported module the program never calls, must not
         change how a live function compiles. */
      if (b.uniform_params) inline_uniform_call(&b, e);
      if (b.call_sites && e->integer < b.in->function_count && b.call_sites[e->integer] < 255)
        ++b.call_sites[e->integer];
      continue;
    }
    if (e->kind == DYN_EXPR_FUNCTION) {
      /* A guarded call adds a reference to its predicted function. Dead
         callbacks have no rebuilt locals, so they cannot be predictions. */
      if (b.in->live.functions && !b.in->live.functions[e->integer]) continue;
      if (b.call_sites && e->integer < b.in->function_count) b.call_sites[e->integer] = 255;
      if (b.uniform_params && e->integer < b.in->function_count && !b.escaped[e->integer]) {
        b.escaped[e->integer] = true;
        const DynIrFunction *f = &b.in->functions[e->integer];
        if (f->param_count <= 8 && (uint64_t)f->param_start + f->param_count <= b.in->param_count)
          for (uint32_t j = 0; j < f->param_count; ++j) {
            uint32_t local = b.in->params[f->param_start + j].local_id;
            if (local < b.in->local_count) b.param_literals[local] = 1;
          }
      }
      size_t k = 0;
      while (k < b.guess_count && b.guess_types[k] != e->type) ++k;
      if (k == b.guess_count) {
        if (!inline_grow(&b, (void **)&b.guess_types, &b.guess_capacity, k + 1, sizeof(*b.guess_types)))
          break;
        uint32_t *functions = realloc(b.guess_functions, b.guess_capacity * sizeof(*functions));
        if (!functions) { b.failed = true; break; }
        b.guess_functions = functions;
        b.guess_types[k] = e->type;
        b.guess_functions[k] = (uint32_t)e->integer;
        ++b.guess_count;
      } else if (b.guess_functions[k] != (uint32_t)e->integer) {
        b.guess_functions[k] = UINT32_MAX;
      }
      continue;
    }
    /* &local, &local.field, &local[i], and slices of local arrays all point
       into the local's storage. */
    if (!((e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS) || e->kind == DYN_EXPR_SLICE)) continue;
    DynExprId at = e->left;
    for (unsigned d = 0; d < 64 && at < b.in->expression_count; ++d) {
      const DynIrExpr *x = &b.in->expressions[at];
      if (x->kind == DYN_EXPR_NAME) {
        if ((uint64_t)x->integer < b.in->local_count) b.addressed[x->integer] = true;
        break;
      }
      if (x->kind != DYN_EXPR_FIELD && x->kind != DYN_EXPR_INDEX && x->kind != DYN_EXPR_SLICE) break;
      at = x->left;
    }
  }
  if (b.call_sites && !b.failed) {
    /* Also count direct calls referenced by statements so shared expression IDs
       (e.g. synthetic IR harnesses) cannot undercount call sites. */
    uint8_t *stmt_calls = calloc(b.in->function_count, sizeof(*stmt_calls));
    if (stmt_calls) {
      for (size_t i = 0; i < b.in->statement_count; ++i) {
        if (b.in->live.statements && !b.in->live.statements[i]) continue;
        DynExprId ex = b.in->statements[i].expression;
        if (ex < b.in->expression_count && b.in->expressions[ex].kind == DYN_EXPR_CALL) {
          uint64_t fn = b.in->expressions[ex].integer;
          if (fn < b.in->function_count && stmt_calls[fn] < 255) ++stmt_calls[fn];
        }
      }
      for (size_t i = 0; i < b.in->function_count; ++i)
        if (stmt_calls[i] > b.call_sites[i]) b.call_sites[i] = stmt_calls[i];
      free(stmt_calls);
    }
  }
#if defined(DYN_COMPILER_BUILD) && !defined(_WIN32)
  if (use_parallel && !b.failed) {
    size_t chunk_count = (size_t)par_workers * 4;
    if (chunk_count > b.in->function_count) chunk_count = b.in->function_count;
    InlineChunk *chunks = calloc(chunk_count ? chunk_count : 1, sizeof(*chunks));
    bool *rebuilt = calloc(b.in->function_count ? b.in->function_count : 1, sizeof(*rebuilt));
    if (!chunks || !rebuilt) {
      free(chunks); free(rebuilt);
      b.failed = true;
    } else {
      for (size_t ci = 0; ci < chunk_count; ++ci) {
        chunks[ci].first = b.in->function_count * ci / chunk_count;
        chunks[ci].last = b.in->function_count * (ci + 1) / chunk_count;
      }
      InlineParTask task = {.b = &b, .chunks = chunks, .chunk_count = chunk_count, .budget = budget, .rebuilt = rebuilt};
      atomic_init(&task.next, 0);
      dyn_pool_run(inline_expand_worker, &task, par_workers);
      size_t add_e = 0, add_s = 0, add_i = 0, add_c = 0, add_l = 0, add_a = 0;
      uint64_t add_loop = 0;
      for (size_t ci = 0; ci < chunk_count; ++ci) {
        if (chunks[ci].failed) b.failed = true;
        chunks[ci].off_e = (uint32_t)add_e; add_e += chunks[ci].expression_count;
        chunks[ci].off_s = (uint32_t)add_s; add_s += chunks[ci].statement_count;
        chunks[ci].off_i = (uint32_t)add_i; add_i += chunks[ci].item_count;
        chunks[ci].off_c = (uint32_t)add_c; add_c += chunks[ci].child_count;
        chunks[ci].off_l = (uint32_t)add_l; add_l += chunks[ci].local_count;
        chunks[ci].off_a = (uint32_t)add_a; add_a += chunks[ci].case_arm_count;
        chunks[ci].off_loop = (uint32_t)add_loop; add_loop += chunks[ci].loop_used;
        b.expansions += chunks[ci].expansions;
        b.constants += chunks[ci].constants;
      }
      if (!b.failed) {
        for (size_t ci = 0; ci < chunk_count; ++ci)
          for (size_t k = 0; k < chunks[ci].uniform_edit_count; ++k)
            b.out.expressions[chunks[ci].uniform_edits[k].id] = chunks[ci].uniform_edits[k].value;
      }
      if (!b.failed && b.expansions) {
        size_t tot_e = b.in->expression_count + add_e;
        size_t tot_s = b.in->statement_count + add_s;
        size_t tot_i = b.in->item_count + add_i;
        size_t tot_c = b.in->child_count + add_c;
        size_t tot_l = b.in->local_count + add_l;
        size_t tot_a = b.in->case_arm_count + add_a;
        if (tot_e > UINT32_MAX || tot_s > UINT32_MAX || tot_i > UINT32_MAX ||
            tot_c > UINT32_MAX || tot_l > UINT32_MAX || tot_a > UINT32_MAX ||
            (uint64_t)b.loop_stride + add_loop > UINT32_MAX) {
          b.failed = true;
        } else {
          if (tot_e > b.expressions_cap) {
            void *p = realloc(b.out.expressions, tot_e * sizeof(*b.out.expressions));
            if (!p) b.failed = true;
            else { b.out.expressions = p; b.expressions_cap = tot_e; b.view.expressions = p; }
          }
          if (!b.failed && tot_s > b.statements_cap) {
            void *p = realloc(b.out.statements, tot_s * sizeof(*b.out.statements));
            if (!p) b.failed = true;
            else { b.out.statements = p; b.statements_cap = tot_s; b.view.statements = p; }
          }
          if (!b.failed) {
            b.out.items = malloc((tot_i ? tot_i : 1) * sizeof(*b.out.items));
            b.out.children = malloc((tot_c ? tot_c : 1) * sizeof(*b.out.children));
            b.out.locals = malloc((tot_l ? tot_l : 1) * sizeof(*b.out.locals));
            b.out.case_arms = malloc((tot_a ? tot_a : 1) * sizeof(*b.out.case_arms));
            if (!b.out.items || !b.out.children || !b.out.locals || !b.out.case_arms) {
              b.failed = true;
            } else {
              b.items_cap = tot_i; b.children_cap = tot_c; b.locals_cap = tot_l; b.arms_cap = tot_a;
              b.out.expression_count = tot_e; b.out.statement_count = tot_s;
              b.out.item_count = tot_i; b.out.child_count = tot_c;
              b.out.local_count = tot_l; b.out.case_arm_count = tot_a;
              b.next_loop = b.loop_stride + (uint32_t)add_loop;
              atomic_init(&task.next, 0);
              atomic_init(&task.prefix_next, 0);
              dyn_pool_run(inline_merge_worker, &task, par_workers);
            }
          }
        }
      }
      for (size_t ci = 0; ci < chunk_count; ++ci) {
        free(chunks[ci].expressions); free(chunks[ci].statements); free(chunks[ci].items);
        free(chunks[ci].children); free(chunks[ci].locals); free(chunks[ci].case_arms);
        free(chunks[ci].uniform_edits);
      }
      free(chunks);
      free(rebuilt);
    }
  } else
#endif
  for (size_t i = 0; i < b.in->function_count && !b.failed; ++i) {
    const DynIrFunction *f = &b.in->functions[i];
    if (f->foreign || f->generic || (b.in->live.functions && !b.in->live.functions[i]))
      continue;
    InlineScope scope = {.function = f,
                         .expand = true};
    if (leaf_only) {
      scope.local_base = inline_locals(&b, f);
      scope.loop_base = inline_loop_base(&b, f);
    }
    b.budget = leaf_only ? 24 : budget;
    /* With counts: no growth in code that never ran in training, eight
       times the growth where some region ran at least a thousandth as
       often as the program's busiest one. On the lang-compare parser,
       four times gave -14% cycles, eight -19% (+15% size), sixteen no
       more. */
    if (b.profile && !leaf_only && b.profile->entries[i] != UINT64_MAX) {
      if (!b.profile->peak[i]) b.budget = 0;
      else if (b.profile->peak[i] >= b.profile->program_peak / 1000) b.budget = 8 * budget;
    }
    b.resource_budget = 8 * b.budget;
    b.reserved_growth = b.reserved_resources = 0;
    b.active[i] = true;
    /* The ranked plan replaces inline_reserve_hot's quarter reservation for
       tiny loop calls; that remains for unplanned (harness) use. */
    (void)inline_reserve_hot;
    if (!leaf_only) {
      inline_plan(&b, (uint32_t)i);
      scope.plan = 1;
      bool needs_rebuild = false;
      for (size_t k = 1; k < b.plan_count; ++k) {
        if (b.plan[k].chosen) { needs_rebuild = true; break; }
      }
      if (!needs_rebuild && b.uniform_params && f->param_count <= 8 &&
          (uint64_t)f->param_start + f->param_count <= b.in->param_count) {
        for (uint32_t j = 0; j < f->param_count; ++j) {
          uint32_t loc = b.in->params[f->param_start + j].local_id;
          if (loc < b.in->local_count && b.param_literals[loc] > 1) {
            needs_rebuild = true;
            break;
          }
        }
      }
      if (!needs_rebuild) {
        b.active[i] = false;
        continue;
      }
    }
    scope.local_base = inline_locals(&b, f);
    scope.loop_base = inline_loop_base(&b, f);
    InlineList body = {0};
    inline_block(&b, &scope, f->body_start, f->body_count, &body, 0);
    b.active[i] = false;
    DynIrFunction *dest = &b.out.functions[i];
    dest->body_count = (uint32_t)body.count;
    dest->body_start = inline_children(&b, &body);
    dest->local_start = scope.local_base;
    dest->local_count = (uint32_t)b.out.local_count - scope.local_base;
    if (f->variadic)
      dest->variadic_local_id = inline_local(&b, &scope, f->variadic_local_id);
    for (uint32_t j = 0; j < f->param_count; ++j)
      b.out.params[f->param_start + j].local_id =
          inline_local(&b, &scope, b.in->params[f->param_start + j].local_id);
  }
  if (!b.failed && b.expansions && !inline_dense_loops(&b.out)) b.failed = true;
  b.out.unstable_locals = malloc(b.out.local_count ? b.out.local_count : 1);
  b.out.local_statements = calloc(b.out.local_count ? b.out.local_count : 1,
                                  sizeof(*b.out.local_statements));
  if (!b.out.unstable_locals || !b.out.local_statements)
    b.failed = true;
  if (!b.failed)
    memset(b.out.unstable_locals, 1, b.out.local_count);
  free(b.active);
  free(b.costs);
  free(b.sizes);
  free(b.base_growth);
  free(b.flat);
  free(b.partial);
  free(b.partial_end);
  free(b.loop_low);
  free(b.loop_span);
  free(b.call_sites);
  free(b.addressed);
  free(b.written);
  free(b.rebound);
  free(b.param_literals);
  free(b.escaped);
  free(b.guess_types);
  free(b.guess_functions);
  free(b.plan);
  free(b.mut_ptr_slots);
  while (b.spare_count) free(b.spare[--b.spare_count].ids);
  /* The original records are still the prefix of the shared arrays. */
  o->ir.expressions = b.out.expressions;
  o->ir.statements = b.out.statements;
  o->propagated += b.constants;
  if (b.failed || !b.expansions) {
    b.out.expressions = NULL;
    b.out.statements = NULL;
    inline_free(&b.out);
    return !b.failed;
  }
  if (!b.failed && b.expansions) {
    /* Trim geometric doubling slack before SSA workers start. */
    if (b.expressions_cap > b.out.expression_count + b.out.expression_count / 8 && b.out.expression_count) {
      void *p = realloc(b.out.expressions, b.out.expression_count * sizeof(*b.out.expressions));
      if (p) b.out.expressions = p;
    }
    if (b.statements_cap > b.out.statement_count + b.out.statement_count / 8 && b.out.statement_count) {
      void *p = realloc(b.out.statements, b.out.statement_count * sizeof(*b.out.statements));
      if (p) b.out.statements = p;
    }
    if (b.items_cap > b.out.item_count + b.out.item_count / 8 && b.out.item_count) {
      void *p = realloc(b.out.items, b.out.item_count * sizeof(*b.out.items));
      if (p) b.out.items = p;
    }
    if (b.children_cap > b.out.child_count + b.out.child_count / 8 && b.out.child_count) {
      void *p = realloc(b.out.children, b.out.child_count * sizeof(*b.out.children));
      if (p) b.out.children = p;
    }
    if (b.locals_cap > b.out.local_count + b.out.local_count / 8 && b.out.local_count) {
      void *p = realloc(b.out.locals, b.out.local_count * sizeof(*b.out.locals));
      if (p) b.out.locals = p;
    }
  }
  o->ir = b.out;
  /* Expansion creates new expression/statement indices; function IDs stay stable. */
  o->ir.live.expressions = NULL;
  o->ir.live.statements = NULL;
  o->inlined = b.expansions;
  o->owns_expansion = true;
  return true;
#undef INLINE_COPY
}
#undef INLINE_APPEND

void dyn_native_optimization_free(DynNativeOptimization *o) {
  free(o->owned_arms);
  o->owned_arms = NULL;
  if (o->owns_expansion) {
    inline_free(&o->ir);
    memset(o, 0, sizeof(*o));
    return;
  }
  free(o->ir.expressions);
  free(o->ir.statements);
  memset(o, 0, sizeof(*o));
}
static bool optimize(const DynSource *source, const DynIrProgram *input, DynIrProgram *owned,
                     unsigned level, bool allow_ssa_intrinsics, DynNativeOptimization *o);
/* ---- Interprocedural summaries: readonly_fn and nonnull_params ----
   Computed after inlining on the final IR so SSA can skip redundant entry
   null/alignment checks on internal *T parameters and keep loads alive across
   calls to proven read-only helpers (e.g. token_is, struct_start, at). */
typedef struct {
  uint32_t *struct_align; /* 0 = unknown, else align + 1 */
  uint32_t *enum_align;   /* 0 = unknown, else align + 1 */
  uint8_t *struct_region; /* 0 = unknown, 1 = false, 2 = true */
  uint8_t *enum_region;   /* 0 = unknown, 1 = false, 2 = true */
} SummaryTypeCache;

static uint32_t summary_type_align(const DynIrProgram *ir, SummaryTypeCache *tc, DynType t,
                                   uint32_t ptr_align, unsigned depth) {
  if (depth > 32) return 0;
  switch (t) {
  case DYN_TYPE_BOOL: case DYN_TYPE_I8: case DYN_TYPE_U8: return 1;
  case DYN_TYPE_I16: case DYN_TYPE_U16: return 2;
  case DYN_TYPE_I32: case DYN_TYPE_U32: case DYN_TYPE_F32: return 4;
  case DYN_TYPE_I64: case DYN_TYPE_U64: case DYN_TYPE_F64: return 8;
  case DYN_TYPE_ISIZE: case DYN_TYPE_USIZE:
  case DYN_TYPE_RAWPTR: case DYN_TYPE_CSTR: case DYN_TYPE_REGION:
  case DYN_TYPE_STRING: case DYN_TYPE_ANY:
    return ptr_align;
  case DYN_TYPE_I128: case DYN_TYPE_U128: return 16;
  default: break;
  }
  if (dyn_type_is_simd(t)) return 16;
  if (dyn_type_is_pointer(t) || dyn_type_is_slice(t) || dyn_type_is_function(t)) return ptr_align;
  if (dyn_type_is_struct(t)) {
    size_t idx = t - DYN_TYPE_STRUCT_BASE;
    if (idx >= ir->struct_count) return 0;
    if (tc && tc->struct_align && tc->struct_align[idx]) return tc->struct_align[idx] - 1u;
    const DynIrStruct *st = &ir->structs[idx];
    uint32_t align = st->alignment ? (uint32_t)st->alignment : 1u;
    if (!st->packed) {
      for (uint32_t i = 0; i < st->field_count && st->field_start + i < ir->field_count; ++i) {
        uint32_t fa = summary_type_align(ir, tc, ir->fields[st->field_start + i].type, ptr_align, depth + 1);
        if (!fa) return 0;
        if (fa > align) align = fa;
      }
    }
    if (tc && tc->struct_align) tc->struct_align[idx] = align + 1u;
    return align;
  }
  if (dyn_type_is_enum(t)) {
    size_t idx = t - DYN_TYPE_ENUM_BASE;
    if (idx >= ir->enum_count) return 0;
    if (tc && tc->enum_align && tc->enum_align[idx]) return tc->enum_align[idx] - 1u;
    const DynIrEnum *en = &ir->enums[idx];
    uint32_t align = en->alignment ? (uint32_t)en->alignment : 1u;
    uint32_t ta = summary_type_align(ir, tc, en->tag_type, ptr_align, depth + 1);
    if (!ta) return 0;
    if (ta > align) align = ta;
    if (en->has_payload) {
      for (uint32_t i = 0; i < en->variant_count && en->variant_start + i < ir->variant_count; ++i) {
        DynType pt = ir->variants[en->variant_start + i].payload_type;
        if (pt == DYN_TYPE_VOID) continue;
        uint32_t pa = summary_type_align(ir, tc, pt, ptr_align, depth + 1);
        if (!pa) return 0;
        if (pa > align) align = pa;
      }
    }
    if (tc && tc->enum_align) tc->enum_align[idx] = align + 1u;
    return align;
  }
  if (dyn_type_is_array(t)) {
    size_t idx = t - DYN_TYPE_ARRAY_BASE;
    if (idx >= ir->array_count) return 0;
    return summary_type_align(ir, tc, ir->arrays[idx].element, ptr_align, depth + 1);
  }
  return 0;
}

static bool summary_type_has_region(const DynIrProgram *ir, SummaryTypeCache *tc, DynType t, unsigned depth) {
  if (depth > 32) return true;
  if (t == DYN_TYPE_REGION) return true;
  if (dyn_type_is_struct(t)) {
    size_t idx = t - DYN_TYPE_STRUCT_BASE;
    if (idx >= ir->struct_count) return true;
    if (tc && tc->struct_region && tc->struct_region[idx]) return tc->struct_region[idx] == 2u;
    const DynIrStruct *st = &ir->structs[idx];
    bool res = false;
    for (uint32_t i = 0; i < st->field_count && st->field_start + i < ir->field_count; ++i)
      if (summary_type_has_region(ir, tc, ir->fields[st->field_start + i].type, depth + 1)) { res = true; break; }
    if (tc && tc->struct_region) tc->struct_region[idx] = res ? 2u : 1u;
    return res;
  }
  if (dyn_type_is_enum(t)) {
    size_t idx = t - DYN_TYPE_ENUM_BASE;
    if (idx >= ir->enum_count) return true;
    if (tc && tc->enum_region && tc->enum_region[idx]) return tc->enum_region[idx] == 2u;
    const DynIrEnum *en = &ir->enums[idx];
    bool res = false;
    if (en->has_payload) {
      for (uint32_t i = 0; i < en->variant_count && en->variant_start + i < ir->variant_count; ++i) {
        DynType pt = ir->variants[en->variant_start + i].payload_type;
        if (pt != DYN_TYPE_VOID && summary_type_has_region(ir, tc, pt, depth + 1)) { res = true; break; }
      }
    }
    if (tc && tc->enum_region) tc->enum_region[idx] = res ? 2u : 1u;
    return res;
  }
  if (dyn_type_is_array(t)) {
    size_t idx = t - DYN_TYPE_ARRAY_BASE;
    if (idx >= ir->array_count) return true;
    return summary_type_has_region(ir, tc, ir->arrays[idx].element, depth + 1);
  }
  return false;
}

typedef struct {
  uint32_t caller;
  DynExprId expr;
} SummaryCallSite;

typedef struct {
  const DynIrProgram *ir;
  bool *ro_local;
  bool *escaped;
  bool *local_mut;
  DynExprId *local_init;
  uint32_t *local_init_count;
  uint32_t *call_counts;
  SummaryCallSite *calls;
  size_t call_count, call_cap;
  bool failed;
} SummaryWalk;

static void summary_record_call(SummaryWalk *w, uint32_t caller, DynExprId eid) {
  if (w->failed) return;
  if (w->call_count == w->call_cap) {
    size_t ncap = w->call_cap ? w->call_cap * 2 : 256;
    SummaryCallSite *grown = realloc(w->calls, ncap * sizeof(*grown));
    if (!grown) { w->failed = true; return; }
    w->calls = grown;
    w->call_cap = ncap;
  }
  w->calls[w->call_count++] = (SummaryCallSite){caller, eid};
}

static bool summary_assign_local_only(const DynIrProgram *ir, const DynIrFunction *f, DynExprId target, unsigned depth) {
  if (depth > 32 || target >= ir->expression_count) return false;
  const DynIrExpr *e = &ir->expressions[target];
  if (e->kind == DYN_EXPR_NAME)
    return e->integer >= f->local_start && e->integer < f->local_start + f->local_count;
  if (e->kind == DYN_EXPR_FIELD && e->left < ir->expression_count) {
    if (dyn_type_is_pointer(ir->expressions[e->left].type)) return false;
    return summary_assign_local_only(ir, f, e->left, depth + 1);
  }
  if (e->kind == DYN_EXPR_INDEX && e->left < ir->expression_count) {
    if (!dyn_type_is_array(ir->expressions[e->left].type)) return false;
    return summary_assign_local_only(ir, f, e->left, depth + 1);
  }
  return false;
}

static void summary_walk_expr(SummaryWalk *w, uint32_t fn_idx, DynExprId eid, unsigned depth) {
  if (w->failed || eid == DYN_NO_EXPR || eid >= w->ir->expression_count) return;
  if (depth > 128) {
    if (fn_idx < w->ir->function_count) w->ro_local[fn_idx] = false;
    return;
  }
  const DynIrExpr *e = &w->ir->expressions[eid];
  switch (e->kind) {
  case DYN_EXPR_CALL:
    if (e->integer < w->ir->function_count) {
      ++w->call_counts[e->integer];
      summary_record_call(w, fn_idx, eid);
    } else if (fn_idx < w->ir->function_count) {
      w->ro_local[fn_idx] = false;
    }
    break;
  case DYN_EXPR_FUNCTION:
    if (e->integer < w->ir->function_count) w->escaped[e->integer] = true;
    break;
  case DYN_EXPR_UNARY:
    if (e->op == DYN_OP_ADDRESS && e->left < w->ir->expression_count) {
      const DynIrExpr *inner = &w->ir->expressions[e->left];
      if (inner->kind == DYN_EXPR_NAME && inner->integer < w->ir->local_count)
        w->local_mut[inner->integer] = true;
    }
    break;
  case DYN_EXPR_INDIRECT_CALL:
  case DYN_EXPR_ASM:
  case DYN_EXPR_ASM_RESULT:
  case DYN_EXPR_TAKE:
  case DYN_EXPR_ALLOC:
  case DYN_EXPR_TRY_ALLOC:
  case DYN_EXPR_CLEAR:
  case DYN_EXPR_CLONE:
  case DYN_EXPR_PUSH:
  case DYN_EXPR_POP:
  case DYN_EXPR_DELETE:
  case DYN_EXPR_RESERVE:
  case DYN_EXPR_UPSERT:
  case DYN_EXPR_TIE:
  case DYN_EXPR_RACE_SYNC:
  case DYN_EXPR_METAOF:
    if (fn_idx < w->ir->function_count) w->ro_local[fn_idx] = false;
    break;
  default:
    break;
  }
  if (e->left != DYN_NO_EXPR) summary_walk_expr(w, fn_idx, e->left, depth + 1);
  if (e->right != DYN_NO_EXPR) summary_walk_expr(w, fn_idx, e->right, depth + 1);
  if (e->kind == DYN_EXPR_SLICE && e->integer != DYN_NO_EXPR)
    summary_walk_expr(w, fn_idx, (DynExprId)e->integer, depth + 1);
  for (uint32_t i = 0; i < e->item_count && e->item_start + i < w->ir->item_count; ++i) {
    DynExprId ie = w->ir->items[e->item_start + i].expression;
    if (ie != DYN_NO_EXPR) summary_walk_expr(w, fn_idx, ie, depth + 1);
  }
}

static void summary_walk_stmt(SummaryWalk *w, uint32_t fn_idx, uint32_t sid, unsigned depth) {
  if (w->failed || sid >= w->ir->statement_count) return;
  if (depth > 128) {
    w->ro_local[fn_idx] = false;
    return;
  }
  const DynIrStmt *st = &w->ir->statements[sid];
  const DynIrFunction *f = &w->ir->functions[fn_idx];
  if (st->kind == DYN_STMT_LOCAL && st->local_id < w->ir->local_count) {
    if (st->expression != DYN_NO_EXPR && w->local_init_count[st->local_id] == 0)
      w->local_init[st->local_id] = st->expression;
    ++w->local_init_count[st->local_id];
  } else if (st->kind == DYN_STMT_ASSIGN) {
    if (st->target < w->ir->expression_count) {
      const DynIrExpr *te = &w->ir->expressions[st->target];
      if (te->kind == DYN_EXPR_NAME && te->integer < w->ir->local_count)
        w->local_mut[te->integer] = true;
    }
    if (w->ro_local[fn_idx] && !summary_assign_local_only(w->ir, f, st->target, 0))
      w->ro_local[fn_idx] = false;
  }
  if (st->expression != DYN_NO_EXPR) summary_walk_expr(w, fn_idx, st->expression, 0);
  if (st->target != DYN_NO_EXPR) summary_walk_expr(w, fn_idx, st->target, 0);
  for (uint32_t i = 0; i < st->body_count && st->body_start + i < w->ir->child_count; ++i)
    summary_walk_stmt(w, fn_idx, w->ir->children[st->body_start + i], depth + 1);
  for (uint32_t i = 0; i < st->else_count && st->else_start + i < w->ir->child_count; ++i)
    summary_walk_stmt(w, fn_idx, w->ir->children[st->else_start + i], depth + 1);
  for (uint32_t i = 0; i < st->case_arm_count && st->case_arm_start + i < w->ir->case_arm_count; ++i) {
    const DynIrCaseArm *arm = &w->ir->case_arms[st->case_arm_start + i];
    for (uint32_t j = 0; j < arm->body_count && arm->body_start + j < w->ir->child_count; ++j)
      summary_walk_stmt(w, fn_idx, w->ir->children[arm->body_start + j], depth + 1);
  }
}

static void summary_mark_type_structs_bad(const DynIrProgram *ir, DynType t, bool *struct_ok, bool deep, unsigned depth) {
  if (depth > 32) return;
  if (dyn_type_is_struct(t)) {
    size_t idx = t - DYN_TYPE_STRUCT_BASE;
    if (idx >= ir->struct_count) return;
    if (!struct_ok[idx]) return;
    struct_ok[idx] = false;
    const DynIrStruct *st = &ir->structs[idx];
    for (uint32_t i = 0; i < st->field_count && st->field_start + i < ir->field_count; ++i)
      summary_mark_type_structs_bad(ir, ir->fields[st->field_start + i].type, struct_ok, deep, depth + 1);
    return;
  }
  if (dyn_type_is_array(t)) {
    size_t idx = t - DYN_TYPE_ARRAY_BASE;
    if (idx < ir->array_count) summary_mark_type_structs_bad(ir, ir->arrays[idx].element, struct_ok, deep, depth + 1);
    return;
  }
  if (dyn_type_is_enum(t)) {
    size_t idx = t - DYN_TYPE_ENUM_BASE;
    if (idx >= ir->enum_count) return;
    const DynIrEnum *en = &ir->enums[idx];
    if (!en->has_payload) return;
    for (uint32_t i = 0; i < en->variant_count && en->variant_start + i < ir->variant_count; ++i) {
      DynType pt = ir->variants[en->variant_start + i].payload_type;
      if (pt != DYN_TYPE_VOID) summary_mark_type_structs_bad(ir, pt, struct_ok, deep, depth + 1);
    }
    return;
  }
  if (!deep) return;
  if (dyn_type_is_pointer(t)) {
    size_t idx = t - DYN_TYPE_POINTER_BASE;
    if (idx < ir->pointer_count) summary_mark_type_structs_bad(ir, ir->pointers[idx].pointee, struct_ok, true, depth + 1);
    return;
  }
  if (dyn_type_is_slice(t)) {
    size_t idx = t - DYN_TYPE_SLICE_BASE;
    if (idx < ir->slice_count) summary_mark_type_structs_bad(ir, ir->slices[idx].element, struct_ok, true, depth + 1);
    return;
  }
  if (dyn_type_is_function(t)) {
    size_t idx = t - DYN_TYPE_FN_BASE;
    if (idx >= ir->fn_type_count) return;
    const DynIrFnType *ft = &ir->fn_types[idx];
    summary_mark_type_structs_bad(ir, ft->return_type, struct_ok, true, depth + 1);
    for (uint32_t i = 0; i < ft->param_count && ft->param_start + i < ir->fn_type_param_count; ++i)
      summary_mark_type_structs_bad(ir, ir->fn_type_params[ft->param_start + i], struct_ok, true, depth + 1);
    return;
  }
}

typedef struct {
  uint32_t caller;
  DynExprId expr;
} SummaryStructLit;

typedef struct {
  uint32_t caller;
  uint32_t struct_idx;
  uint32_t field_idx;
  DynExprId rhs;
} SummaryFieldWrite;

typedef struct {
  const DynIrProgram *ir;
  bool *struct_ok;
  uint64_t *field_bad;
  uint32_t *lit_counts;
  SummaryStructLit *lits;
  size_t lit_count, lit_cap;
  SummaryFieldWrite *writes;
  size_t write_count, write_cap;
  bool failed;
} SummaryStructWalk;

static void summary_record_lit(SummaryStructWalk *sw, uint32_t caller, DynExprId eid) {
  if (sw->failed) return;
  if (sw->lit_count == sw->lit_cap) {
    size_t ncap = sw->lit_cap ? sw->lit_cap * 2 : 128;
    SummaryStructLit *grown = realloc(sw->lits, ncap * sizeof(*grown));
    if (!grown) { sw->failed = true; return; }
    sw->lits = grown;
    sw->lit_cap = ncap;
  }
  sw->lits[sw->lit_count++] = (SummaryStructLit){caller, eid};
}

static void summary_record_field_write(SummaryStructWalk *sw, uint32_t caller, uint32_t sidx, uint32_t fidx, DynExprId rhs) {
  if (sw->failed) return;
  if (sw->write_count == sw->write_cap) {
    size_t ncap = sw->write_cap ? sw->write_cap * 2 : 128;
    SummaryFieldWrite *grown = realloc(sw->writes, ncap * sizeof(*grown));
    if (!grown) { sw->failed = true; return; }
    sw->writes = grown;
    sw->write_cap = ncap;
  }
  sw->writes[sw->write_count++] = (SummaryFieldWrite){caller, sidx, fidx, rhs};
}

static void summary_struct_walk_expr(SummaryStructWalk *sw, uint32_t fn_idx, DynExprId eid, unsigned depth) {
  if (sw->failed || eid == DYN_NO_EXPR || eid >= sw->ir->expression_count || depth > 128) return;
  const DynIrProgram *ir = sw->ir;
  const DynIrExpr *e = &ir->expressions[eid];
  switch (e->kind) {
  case DYN_EXPR_CAST:
  case DYN_EXPR_BITCAST:
    summary_mark_type_structs_bad(ir, e->type, sw->struct_ok, true, 0);
    if (e->left < ir->expression_count)
      summary_mark_type_structs_bad(ir, ir->expressions[e->left].type, sw->struct_ok, true, 0);
    break;
  case DYN_EXPR_CONVERT:
    if (e->type == DYN_TYPE_ANY && e->left < ir->expression_count)
      summary_mark_type_structs_bad(ir, ir->expressions[e->left].type, sw->struct_ok, true, 0);
    break;
  case DYN_EXPR_INIT:
    summary_mark_type_structs_bad(ir, e->type, sw->struct_ok, false, 0);
    break;
  case DYN_EXPR_ALLOC:
  case DYN_EXPR_TRY_ALLOC:
  case DYN_EXPR_CLONE:
  case DYN_EXPR_CLEAR:
  case DYN_EXPR_PUSH:
  case DYN_EXPR_RESERVE:
  case DYN_EXPR_UPSERT:
  case DYN_EXPR_ARRAY:
  case DYN_EXPR_TAKE:
  case DYN_EXPR_ASM:
  case DYN_EXPR_ASM_RESULT:
    summary_mark_type_structs_bad(ir, e->type, sw->struct_ok, true, 0);
    if (e->left < ir->expression_count)
      summary_mark_type_structs_bad(ir, ir->expressions[e->left].type, sw->struct_ok, true, 0);
    if (e->right < ir->expression_count)
      summary_mark_type_structs_bad(ir, ir->expressions[e->right].type, sw->struct_ok, true, 0);
    for (uint32_t i = 0; i < e->item_count && e->item_start + i < ir->item_count; ++i) {
      DynExprId ie = ir->items[e->item_start + i].expression;
      if (ie < ir->expression_count)
        summary_mark_type_structs_bad(ir, ir->expressions[ie].type, sw->struct_ok, true, 0);
    }
    break;
  case DYN_EXPR_UNARY:
    if (e->op == DYN_OP_ADDRESS && e->left < ir->expression_count) {
      const DynIrExpr *inner = &ir->expressions[e->left];
      if (inner->kind == DYN_EXPR_FIELD && inner->left < ir->expression_count && inner->integer < 64) {
        DynType bt = ir->expressions[inner->left].type;
        if (dyn_type_is_pointer(bt) && bt - DYN_TYPE_POINTER_BASE < ir->pointer_count)
          bt = ir->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
        if (dyn_type_is_struct(bt)) {
          size_t sidx = bt - DYN_TYPE_STRUCT_BASE;
          if (sidx < ir->struct_count) sw->field_bad[sidx] |= UINT64_C(1) << inner->integer;
        }
      }
    }
    break;
  case DYN_EXPR_STRUCT:
    if (dyn_type_is_struct(e->type)) {
      size_t sidx = e->type - DYN_TYPE_STRUCT_BASE;
      if (sidx < ir->struct_count) {
        ++sw->lit_counts[sidx];
        summary_record_lit(sw, fn_idx, eid);
        const DynIrStruct *st = &ir->structs[sidx];
        uint64_t present = 0;
        for (uint32_t i = 0; i < e->item_count && e->item_start + i < ir->item_count; ++i) {
          uint32_t fi = ir->items[e->item_start + i].field_index;
          if (fi < 64) present |= UINT64_C(1) << fi;
        }
        for (uint32_t fi = 0; fi < st->field_count && st->field_start + fi < ir->field_count; ++fi) {
          if (fi >= 64 || !(present >> fi & 1))
            summary_mark_type_structs_bad(ir, ir->fields[st->field_start + fi].type, sw->struct_ok, false, 0);
        }
      }
    }
    break;
  default:
    break;
  }
  if (e->left != DYN_NO_EXPR) summary_struct_walk_expr(sw, fn_idx, e->left, depth + 1);
  if (e->right != DYN_NO_EXPR) summary_struct_walk_expr(sw, fn_idx, e->right, depth + 1);
  if (e->kind == DYN_EXPR_SLICE && e->integer != DYN_NO_EXPR)
    summary_struct_walk_expr(sw, fn_idx, (DynExprId)e->integer, depth + 1);
  for (uint32_t i = 0; i < e->item_count && e->item_start + i < ir->item_count; ++i) {
    DynExprId ie = ir->items[e->item_start + i].expression;
    if (ie != DYN_NO_EXPR) summary_struct_walk_expr(sw, fn_idx, ie, depth + 1);
  }
}

static void summary_struct_walk_stmt(SummaryStructWalk *sw, uint32_t fn_idx, uint32_t sid, unsigned depth) {
  if (sw->failed || sid >= sw->ir->statement_count || depth > 128) return;
  const DynIrProgram *ir = sw->ir;
  const DynIrStmt *st = &ir->statements[sid];
  if (st->kind == DYN_STMT_LOCAL && st->expression == DYN_NO_EXPR && st->local_id < ir->local_count) {
    summary_mark_type_structs_bad(ir, ir->locals[st->local_id].type, sw->struct_ok, false, 0);
  } else if (st->kind == DYN_STMT_ASSIGN && st->target < ir->expression_count) {
    const DynIrExpr *te = &ir->expressions[st->target];
    if (te->kind == DYN_EXPR_FIELD && te->left < ir->expression_count && te->integer < 64) {
      DynType bt = ir->expressions[te->left].type;
      if (dyn_type_is_pointer(bt) && bt - DYN_TYPE_POINTER_BASE < ir->pointer_count)
        bt = ir->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
      if (dyn_type_is_struct(bt)) {
        size_t sidx = bt - DYN_TYPE_STRUCT_BASE;
        if (sidx < ir->struct_count)
          summary_record_field_write(sw, fn_idx, (uint32_t)sidx, (uint32_t)te->integer, st->expression);
      }
    }
  }
  if (st->expression != DYN_NO_EXPR) summary_struct_walk_expr(sw, fn_idx, st->expression, 0);
  if (st->target != DYN_NO_EXPR) summary_struct_walk_expr(sw, fn_idx, st->target, 0);
  for (uint32_t i = 0; i < st->body_count && st->body_start + i < ir->child_count; ++i)
    summary_struct_walk_stmt(sw, fn_idx, ir->children[st->body_start + i], depth + 1);
  for (uint32_t i = 0; i < st->else_count && st->else_start + i < ir->child_count; ++i)
    summary_struct_walk_stmt(sw, fn_idx, ir->children[st->else_start + i], depth + 1);
  for (uint32_t i = 0; i < st->case_arm_count && st->case_arm_start + i < ir->case_arm_count; ++i) {
    const DynIrCaseArm *arm = &ir->case_arms[st->case_arm_start + i];
    for (uint32_t j = 0; j < arm->body_count && arm->body_start + j < ir->child_count; ++j)
      summary_struct_walk_stmt(sw, fn_idx, ir->children[arm->body_start + j], depth + 1);
  }
}

static bool summary_arg_nonnull(const DynIrProgram *ir, SummaryTypeCache *tc, uint32_t caller_idx,
                                DynExprId arg_id, uint32_t need_align, uint32_t ptr_align,
                                const uint64_t *nonnull, const uint64_t *nonnull_fields,
                                const bool *local_mut, const DynExprId *local_init,
                                const uint32_t *local_init_count, unsigned depth) {
  if (!need_align || depth > 8) return false;
  for (unsigned unwrap = 0; unwrap < 8 && arg_id < ir->expression_count; ++unwrap) {
    const DynIrExpr *e = &ir->expressions[arg_id];
    if (e->kind == DYN_EXPR_CONVERT && dyn_type_is_pointer(e->type) &&
        e->left < ir->expression_count && dyn_type_is_pointer(ir->expressions[e->left].type)) {
      arg_id = e->left;
      continue;
    }
    /* #alloc(*T) lowers to #cast(*T, dyn_region_alloc(hdr, size, align)):
       dyn_region_alloc always returns a non-null, align-aligned pointer (even
       for size == 0) and panics on OOM rather than returning nil. */
    if (e->kind == DYN_EXPR_CAST && dyn_type_is_pointer(e->type) && e->left < ir->expression_count) {
      const DynIrExpr *ce = &ir->expressions[e->left];
      if (ce->kind == DYN_EXPR_CALL && ce->integer < ir->function_count &&
          ce->item_count == 3 && (uint64_t)ce->item_start + 3 <= ir->item_count) {
        const DynIrFunction *rf = &ir->functions[ce->integer];
        if (rf->name && !strcmp(rf->name, "dyn_region_alloc")) {
          DynExprId align_e = ir->items[ce->item_start + 2].expression;
          if (align_e < ir->expression_count && ir->expressions[align_e].kind == DYN_EXPR_INT) {
            uint64_t a = ir->expressions[align_e].integer;
            if (a >= need_align && (a & (a - 1)) == 0) return true;
          }
        }
      }
    }
    if (e->kind == DYN_EXPR_FIELD && nonnull_fields && dyn_type_is_pointer(e->type) &&
        e->left < ir->expression_count && e->integer < 64) {
      DynType bt = ir->expressions[e->left].type;
      if (dyn_type_is_pointer(bt) && bt - DYN_TYPE_POINTER_BASE < ir->pointer_count)
        bt = ir->pointers[bt - DYN_TYPE_POINTER_BASE].pointee;
      if (dyn_type_is_struct(bt)) {
        size_t sidx = bt - DYN_TYPE_STRUCT_BASE;
        if (sidx < ir->struct_count && (nonnull_fields[sidx] >> e->integer & 1)) {
          size_t pidx = e->type - DYN_TYPE_POINTER_BASE;
          if (pidx < ir->pointer_count) {
            uint32_t falign = summary_type_align(ir, tc, ir->pointers[pidx].pointee, ptr_align, 0);
            if (falign >= need_align) return true;
          }
        }
      }
      return false;
    }
    if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left < ir->expression_count) {
      DynExprId cur = e->left;
      uint32_t align = summary_type_align(ir, tc, ir->expressions[cur].type, ptr_align, 0);
      if (align < need_align) return false;
      for (unsigned hops = 0; hops < 16 && cur < ir->expression_count; ++hops) {
        const DynIrExpr *in = &ir->expressions[cur];
        if (in->kind == DYN_EXPR_NAME) return true;
        if (in->kind == DYN_EXPR_GLOBAL && in->integer < ir->global_count && !ir->globals[in->integer].foreign)
          return true;
        if (in->kind == DYN_EXPR_FIELD && in->left < ir->expression_count) {
          DynType bt = ir->expressions[in->left].type;
          if (dyn_type_is_pointer(bt)) {
            size_t pidx = bt - DYN_TYPE_POINTER_BASE;
            if (pidx >= ir->pointer_count) return false;
            DynType pt = ir->pointers[pidx].pointee;
            if (!dyn_type_is_struct(pt)) return false;
            size_t sidx = pt - DYN_TYPE_STRUCT_BASE;
            if (sidx >= ir->struct_count || ir->structs[sidx].packed) return false;
            uint32_t balign = summary_type_align(ir, tc, pt, ptr_align, 0);
            return summary_arg_nonnull(ir, tc, caller_idx, in->left, balign, ptr_align,
                                       nonnull, nonnull_fields, local_mut, local_init, local_init_count, depth + 1);
          }
          if (!dyn_type_is_struct(bt)) return false;
          size_t sidx = bt - DYN_TYPE_STRUCT_BASE;
          if (sidx >= ir->struct_count || ir->structs[sidx].packed) return false;
          cur = in->left;
          continue;
        }
        return false;
      }
      return false;
    }
    if (e->kind == DYN_EXPR_NAME && caller_idx < ir->function_count && e->integer < ir->local_count &&
        !local_mut[e->integer]) {
      const DynIrFunction *cf = &ir->functions[caller_idx];
      if (nonnull[caller_idx]) {
        for (uint32_t q = 0; q < cf->param_count && q < 64 && cf->param_start + q < ir->param_count; ++q) {
          if (ir->params[cf->param_start + q].local_id != e->integer) continue;
          if (!(nonnull[caller_idx] >> q & 1)) return false;
          DynType qt = ir->params[cf->param_start + q].type;
          if (!dyn_type_is_pointer(qt)) return false;
          size_t pidx = qt - DYN_TYPE_POINTER_BASE;
          if (pidx >= ir->pointer_count) return false;
          uint32_t qalign = summary_type_align(ir, tc, ir->pointers[pidx].pointee, ptr_align, 0);
          return qalign >= need_align;
        }
      }
      if (local_init_count[e->integer] == 1 && local_init[e->integer] != DYN_NO_EXPR) {
        arg_id = local_init[e->integer];
        continue;
      }
    }
    return false;
  }
  return false;
}

static void analyze_program_summaries(const DynSource *source, DynIrProgram *ir) {
  if (!ir->function_count) return;
  const char *arch = dyn_context_target(&source->context)->arch;
  uint32_t ptr_align = (!strcmp(arch, "riscv32") || !strcmp(arch, "thumbv7m") || !strcmp(arch, "wasm32")) ? 4u : 8u;
  size_t fc = ir->function_count;
  size_t lc = ir->local_count ? ir->local_count : 1;
  SummaryTypeCache tc = {
      .struct_align = ir->struct_count ? calloc(ir->struct_count, sizeof(uint32_t)) : NULL,
      .enum_align = ir->enum_count ? calloc(ir->enum_count, sizeof(uint32_t)) : NULL,
      .struct_region = ir->struct_count ? calloc(ir->struct_count, 1) : NULL,
      .enum_region = ir->enum_count ? calloc(ir->enum_count, 1) : NULL,
  };
  bool *ro = calloc(fc, sizeof(bool));
  bool *escaped = calloc(fc, sizeof(bool));
  bool *local_mut = calloc(lc, sizeof(bool));
  DynExprId *local_init = malloc(lc * sizeof(DynExprId));
  uint32_t *local_init_count = calloc(lc, sizeof(uint32_t));
  uint32_t *call_counts = calloc(fc, sizeof(uint32_t));
  uint64_t *nonnull = calloc(fc, sizeof(uint64_t));
  if ((ir->struct_count && (!tc.struct_align || !tc.struct_region)) ||
      (ir->enum_count && (!tc.enum_align || !tc.enum_region)) ||
      !ro || !escaped || !local_mut || !local_init || !local_init_count || !call_counts || !nonnull) {
    free(tc.struct_align); free(tc.enum_align); free(tc.struct_region); free(tc.enum_region);
    free(ro); free(escaped); free(local_mut); free(local_init); free(local_init_count); free(call_counts); free(nonnull);
    return;
  }
  for (size_t l = 0; l < lc; ++l) local_init[l] = DYN_NO_EXPR;
  for (size_t i = 0; i < fc; ++i) {
    const DynIrFunction *f = &ir->functions[i];
    if (f->foreign || f->exported || f->linked || f->is_main || f->asm_only || f->variadic || !f->body_count)
      escaped[i] = true;
    bool can_ro = !f->foreign && !f->asm_only && f->body_count > 0 &&
                  f->math_intrinsic != DYN_MATH_INTRINSIC_VOLATILE_LOAD &&
                  f->math_intrinsic != DYN_MATH_INTRINSIC_VOLATILE_STORE;
    for (uint32_t l = 0; can_ro && l < f->local_count && f->local_start + l < ir->local_count; ++l)
      if (summary_type_has_region(ir, &tc, ir->locals[f->local_start + l].type, 0)) can_ro = false;
    ro[i] = can_ro;
  }
  SummaryWalk w = {.ir = ir, .ro_local = ro, .escaped = escaped, .local_mut = local_mut,
                   .local_init = local_init, .local_init_count = local_init_count, .call_counts = call_counts};
  for (size_t i = 0; i < fc && !w.failed; ++i) {
    const DynIrFunction *f = &ir->functions[i];
    if (f->foreign || !f->body_count) continue;
    if (ir->live.functions && !ir->live.functions[i]) continue;
    for (uint32_t s = 0; s < f->body_count && f->body_start + s < ir->child_count; ++s)
      summary_walk_stmt(&w, (uint32_t)i, ir->children[f->body_start + s], 0);
  }
  for (size_t g = 0; g < ir->global_count && !w.failed; ++g) {
    if (ir->globals[g].initializer != DYN_NO_EXPR)
      summary_walk_expr(&w, UINT32_MAX, ir->globals[g].initializer, 0);
  }
  if (!w.failed) {
    /* Readonly fixed-point: clear if any direct call targets a non-readonly callee. */
    for (bool changed = true; changed;) {
      changed = false;
      for (size_t c = 0; c < w.call_count; ++c) {
        uint32_t caller = w.calls[c].caller;
        if (caller >= fc || !ro[caller]) continue;
        uint64_t callee = ir->expressions[w.calls[c].expr].integer;
        if (callee >= fc || !ro[callee]) {
          ro[caller] = false;
          changed = true;
        }
      }
    }
    /* Reachability from live roots (main, exported, linked, address-taken,
       global initializers) so dead/fully-inlined functions never poison live
       callees' nonnull_params or struct nonnull_fields summaries. */
    bool *reachable = calloc(fc, sizeof(bool));
    if (reachable) {
      for (size_t i = 0; i < fc; ++i) {
        const DynIrFunction *f = &ir->functions[i];
        if (f->is_main || f->exported || f->linked || escaped[i])
          reachable[i] = true;
      }
      for (size_t c = 0; c < w.call_count; ++c) {
        if (w.calls[c].caller >= fc) {
          uint64_t callee = ir->expressions[w.calls[c].expr].integer;
          if (callee < fc) reachable[callee] = true;
        }
      }
      for (bool rchanged = true; rchanged;) {
        rchanged = false;
        for (size_t c = 0; c < w.call_count; ++c) {
          uint32_t caller = w.calls[c].caller;
          if (caller >= fc || !reachable[caller]) continue;
          uint64_t callee = ir->expressions[w.calls[c].expr].integer;
          if (callee < fc && !reachable[callee]) {
            reachable[callee] = true;
            rchanged = true;
          }
        }
      }
      memset(call_counts, 0, fc * sizeof(uint32_t));
      for (size_t c = 0; c < w.call_count; ++c) {
        uint32_t caller = w.calls[c].caller;
        if (caller < fc && !reachable[caller]) continue;
        uint64_t callee = ir->expressions[w.calls[c].expr].integer;
        if (callee < fc) ++call_counts[callee];
      }
    }
    /* Whole-program nonnull+aligned struct field eligibility walk over
       reachable functions and globals. */
    size_t sc = ir->struct_count;
    bool *struct_ok = sc ? malloc(sc * sizeof(bool)) : NULL;
    uint64_t *field_bad = sc ? calloc(sc, sizeof(uint64_t)) : NULL;
    uint32_t *lit_counts = sc ? calloc(sc, sizeof(uint32_t)) : NULL;
    uint64_t *nonnull_fields = sc ? calloc(sc, sizeof(uint64_t)) : NULL;
    SummaryStructWalk sw = {.ir = ir, .struct_ok = struct_ok, .field_bad = field_bad, .lit_counts = lit_counts};
    if (sc && struct_ok && field_bad && lit_counts && nonnull_fields) {
      for (size_t si = 0; si < sc; ++si) {
        const DynIrStruct *st = &ir->structs[si];
        struct_ok[si] = !st->packed && !st->is_union && st->field_count > 0;
      }
      for (size_t si = 0; si < sc; ++si) {
        const DynIrStruct *st = &ir->structs[si];
        if (!st->packed && !st->is_union) continue;
        for (uint32_t fi = 0; fi < st->field_count && st->field_start + fi < ir->field_count; ++fi)
          summary_mark_type_structs_bad(ir, ir->fields[st->field_start + fi].type, struct_ok, true, 0);
      }
      for (size_t i = 0; i < fc; ++i) {
        const DynIrFunction *f = &ir->functions[i];
        if (!f->foreign && !f->exported && !f->linked && !f->asm_only && !f->variadic) continue;
        summary_mark_type_structs_bad(ir, f->return_type, struct_ok, true, 0);
        for (uint32_t p = 0; p < f->param_count && f->param_start + p < ir->param_count; ++p)
          summary_mark_type_structs_bad(ir, ir->params[f->param_start + p].type, struct_ok, true, 0);
      }
      for (size_t g = 0; g < ir->global_count; ++g) {
        if (ir->globals[g].foreign)
          summary_mark_type_structs_bad(ir, ir->globals[g].type, struct_ok, true, 0);
        else if (ir->globals[g].initializer == DYN_NO_EXPR)
          summary_mark_type_structs_bad(ir, ir->globals[g].type, struct_ok, false, 0);
      }
      for (size_t i = 0; i < fc && !sw.failed; ++i) {
        const DynIrFunction *f = &ir->functions[i];
        if (f->foreign || !f->body_count) continue;
        if (ir->live.functions && !ir->live.functions[i]) continue;
        if (reachable && !reachable[i]) continue;
        for (uint32_t s = 0; s < f->body_count && f->body_start + s < ir->child_count; ++s)
          summary_struct_walk_stmt(&sw, (uint32_t)i, ir->children[f->body_start + s], 0);
      }
      for (size_t g = 0; g < ir->global_count && !sw.failed; ++g) {
        if (ir->globals[g].initializer != DYN_NO_EXPR)
          summary_struct_walk_expr(&sw, UINT32_MAX, ir->globals[g].initializer, 0);
      }
      if (!sw.failed) {
        for (size_t si = 0; si < sc; ++si) {
          if (!struct_ok[si] || !lit_counts[si]) continue;
          const DynIrStruct *st = &ir->structs[si];
          uint64_t mask = 0;
          for (uint32_t fi = 0; fi < st->field_count && fi < 64 && st->field_start + fi < ir->field_count; ++fi) {
            if (field_bad[si] >> fi & 1) continue;
            DynType ft = ir->fields[st->field_start + fi].type;
            if (!dyn_type_is_pointer(ft)) continue;
            size_t pidx = ft - DYN_TYPE_POINTER_BASE;
            if (pidx < ir->pointer_count && summary_type_align(ir, &tc, ir->pointers[pidx].pointee, ptr_align, 0) > 0)
              mask |= UINT64_C(1) << fi;
          }
          nonnull_fields[si] = mask;
        }
      }
    }
    /* Nonnull+aligned parameter and struct-field joint fixed-point. */
    for (size_t i = 0; i < fc; ++i) {
      if (escaped[i] || !call_counts[i] || (reachable && !reachable[i])) continue;
      const DynIrFunction *f = &ir->functions[i];
      uint64_t mask = 0;
      for (uint32_t p = 0; p < f->param_count && p < 64 && f->param_start + p < ir->param_count; ++p) {
        DynType pt = ir->params[f->param_start + p].type;
        if (!dyn_type_is_pointer(pt)) continue;
        size_t pidx = pt - DYN_TYPE_POINTER_BASE;
        if (pidx < ir->pointer_count && summary_type_align(ir, &tc, ir->pointers[pidx].pointee, ptr_align, 0) > 0)
          mask |= UINT64_C(1) << p;
      }
      nonnull[i] = mask;
    }
    for (bool changed = true; changed;) {
      changed = false;
      for (size_t c = 0; c < w.call_count; ++c) {
        uint32_t caller = w.calls[c].caller;
        if (reachable && caller < fc && !reachable[caller]) continue;
        const DynIrExpr *ce = &ir->expressions[w.calls[c].expr];
        uint64_t callee = ce->integer;
        if (callee >= fc || !nonnull[callee]) continue;
        const DynIrFunction *cf = &ir->functions[callee];
        uint64_t mask = nonnull[callee];
        for (uint32_t p = 0; p < cf->param_count && p < 64 && cf->param_start + p < ir->param_count; ++p) {
          if (!(mask >> p & 1)) continue;
          bool ok = false;
          if (p < ce->item_count && ce->item_start + p < ir->item_count) {
            DynType pt = ir->params[cf->param_start + p].type;
            uint32_t need = summary_type_align(ir, &tc, ir->pointers[pt - DYN_TYPE_POINTER_BASE].pointee, ptr_align, 0);
            ok = summary_arg_nonnull(ir, &tc, caller, ir->items[ce->item_start + p].expression,
                                     need, ptr_align, nonnull, nonnull_fields,
                                     local_mut, local_init, local_init_count, 0);
          }
          if (!ok) {
            mask &= ~(UINT64_C(1) << p);
            changed = true;
          }
        }
        nonnull[callee] = mask;
      }
      if (nonnull_fields && !sw.failed) {
        for (size_t li = 0; li < sw.lit_count; ++li) {
          const DynIrExpr *le = &ir->expressions[sw.lits[li].expr];
          if (!dyn_type_is_struct(le->type)) continue;
          size_t sidx = le->type - DYN_TYPE_STRUCT_BASE;
          if (sidx >= sc || !nonnull_fields[sidx]) continue;
          const DynIrStruct *st = &ir->structs[sidx];
          uint64_t mask = nonnull_fields[sidx];
          uint64_t present = 0;
          for (uint32_t k = 0; k < le->item_count && le->item_start + k < ir->item_count; ++k) {
            uint32_t fi = ir->items[le->item_start + k].field_index;
            if (fi >= 64) continue;
            present |= UINT64_C(1) << fi;
            if (!(mask >> fi & 1)) continue;
            DynType ft = ir->fields[st->field_start + fi].type;
            uint32_t need = summary_type_align(ir, &tc, ir->pointers[ft - DYN_TYPE_POINTER_BASE].pointee, ptr_align, 0);
            if (!summary_arg_nonnull(ir, &tc, sw.lits[li].caller, ir->items[le->item_start + k].expression,
                                     need, ptr_align, nonnull, nonnull_fields,
                                     local_mut, local_init, local_init_count, 0)) {
              mask &= ~(UINT64_C(1) << fi);
              changed = true;
            }
          }
          if ((mask & ~present) != 0) {
            mask &= present;
            changed = true;
          }
          nonnull_fields[sidx] = mask;
        }
        for (size_t wi = 0; wi < sw.write_count; ++wi) {
          uint32_t sidx = sw.writes[wi].struct_idx, fi = sw.writes[wi].field_idx;
          if (sidx >= sc || fi >= 64 || !(nonnull_fields[sidx] >> fi & 1)) continue;
          const DynIrStruct *st = &ir->structs[sidx];
          DynType ft = ir->fields[st->field_start + fi].type;
          uint32_t need = summary_type_align(ir, &tc, ir->pointers[ft - DYN_TYPE_POINTER_BASE].pointee, ptr_align, 0);
          if (!summary_arg_nonnull(ir, &tc, sw.writes[wi].caller, sw.writes[wi].rhs,
                                   need, ptr_align, nonnull, nonnull_fields,
                                   local_mut, local_init, local_init_count, 0)) {
            nonnull_fields[sidx] &= ~(UINT64_C(1) << fi);
            changed = true;
          }
        }
      }
    }
    free(reachable);
    for (size_t i = 0; i < fc; ++i) {
      ir->functions[i].readonly_fn = ro[i];
      ir->functions[i].nonnull_params = nonnull[i];
    }
    if (nonnull_fields && !sw.failed) {
      for (size_t si = 0; si < sc; ++si) ir->structs[si].nonnull_fields = nonnull_fields[si];
    }
    free(sw.lits); free(sw.writes);
    free(struct_ok); free(field_bad); free(lit_counts); free(nonnull_fields);
  }
  free(w.calls);
  free(tc.struct_align); free(tc.enum_align); free(tc.struct_region); free(tc.enum_region);
  free(ro); free(escaped); free(local_mut); free(local_init); free(local_init_count); free(call_counts); free(nonnull);
}

bool dyn_native_optimize_for_emission(const DynSource *source, const DynIrProgram *input,
                         unsigned level, bool allow_ssa_intrinsics, DynNativeOptimization *o) {
  return optimize(source, input, NULL, level, allow_ssa_intrinsics, o);
}
/* Like dyn_native_optimize_for_emission, but frees the input's expressions
   and statements as soon as the optimized copy no longer reads them, so the
   two never stay alive through inlining and emission together. */
bool dyn_native_optimize_owned(const DynSource *source, DynIrProgram *input,
                               unsigned level, bool allow_ssa_intrinsics, DynNativeOptimization *o) {
  return optimize(source, input, input, level, allow_ssa_intrinsics, o);
}
#if defined(DYN_COMPILER_BUILD) && !defined(_WIN32)
typedef struct { DynExprId id; uint64_t value; } ScalarFold;
typedef struct {
  ScalarFold *folds;
  size_t count, cap;
  size_t propagated, calls, folded;
  bool oom;
} ScalarFoldBuf;
typedef struct {
  const DynIrProgram *input;
  const bool *addressed;
  Eval base;
  atomic_size_t next;
  ScalarFoldBuf bufs[16];
} ScalarOptWave;
static void scalar_opt_worker(void *raw, unsigned id, unsigned total) {
  (void)total;
  ScalarOptWave *w = raw;
  const DynIrProgram *input = w->input;
  const bool *addressed = w->addressed;
  const uint8_t *live = input->live.expressions;
  size_t n = input->expression_count;
  ScalarFoldBuf *b = &w->bufs[id];
  Eval c = w->base;
  for (;;) {
    size_t start = atomic_fetch_add_explicit(&w->next, 4096, memory_order_relaxed);
    if (start >= n) break;
    size_t end = start + 4096 < n ? start + 4096 : n;
    for (size_t i = start; i < end; ++i) {
      if (live && !live[i]) continue;
      const DynIrExpr *e = &input->expressions[i];
      if (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_BOOL ||
          e->kind == DYN_EXPR_CHAR || (e->kind == DYN_EXPR_GLOBAL && addressed[i]))
        continue;
      uint64_t result;
      c.remaining = 256;
      if (!value(&c, (DynExprId)i, &result, 0))
        continue;
      if (b->count == b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 128;
        ScalarFold *grown = realloc(b->folds, ncap * sizeof(*grown));
        if (!grown) { b->oom = true; return; }
        b->folds = grown;
        b->cap = ncap;
      }
      b->folds[b->count++] = (ScalarFold){(DynExprId)i, result};
      if (e->kind == DYN_EXPR_NAME || e->kind == DYN_EXPR_GLOBAL) ++b->propagated;
      else if (e->kind == DYN_EXPR_CALL) ++b->calls;
      else ++b->folded;
    }
  }
}
#endif
/* Fast O(E + S) post-inline devirtualization and constant-branch pruning pass.
   Runs before analyze_program_summaries so readonly_fn / nonnull_params /
   nonnull_fields see devirtualized direct calls and pruned dead branches. */
static bool post_inline_const_bool(const DynIrProgram *ir, const DynExprId *local_const,
                                   DynExprId id, bool *out, unsigned depth) {
  if (id >= ir->expression_count || depth > 8) return false;
  const DynIrExpr *e = &ir->expressions[id];
  if (e->kind == DYN_EXPR_BOOL) { *out = e->boolean; return true; }
  if (e->kind == DYN_EXPR_NAME && e->integer < ir->local_count && local_const[e->integer] != DYN_NO_EXPR)
    return post_inline_const_bool(ir, local_const, local_const[e->integer], out, depth + 1);
  if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_NOT) {
    bool v;
    if (post_inline_const_bool(ir, local_const, e->left, &v, depth + 1)) { *out = !v; return true; }
    return false;
  }
  if (e->kind == DYN_EXPR_BINARY && (e->op == DYN_OP_LOGICAL_AND || e->op == DYN_OP_LOGICAL_OR)) {
    bool lv = false, rv = false;
    bool lok = post_inline_const_bool(ir, local_const, e->left, &lv, depth + 1);
    if (lok && e->op == DYN_OP_LOGICAL_AND && !lv) { *out = false; return true; }
    if (lok && e->op == DYN_OP_LOGICAL_OR && lv) { *out = true; return true; }
    if (lok && post_inline_const_bool(ir, local_const, e->right, &rv, depth + 1)) {
      *out = e->op == DYN_OP_LOGICAL_AND ? (lv && rv) : (lv || rv);
      return true;
    }
    return false;
  }
  if (e->kind == DYN_EXPR_BINARY && (e->op == DYN_OP_EQ || e->op == DYN_OP_NE)) {
    DynExprId l = e->left, r = e->right;
    if (l < ir->expression_count && ir->expressions[l].kind == DYN_EXPR_NAME &&
        ir->expressions[l].integer < ir->local_count && local_const[ir->expressions[l].integer] != DYN_NO_EXPR)
      l = local_const[ir->expressions[l].integer];
    if (r < ir->expression_count && ir->expressions[r].kind == DYN_EXPR_NAME &&
        ir->expressions[r].integer < ir->local_count && local_const[ir->expressions[r].integer] != DYN_NO_EXPR)
      r = local_const[ir->expressions[r].integer];
    if (l < ir->expression_count && r < ir->expression_count) {
      const DynIrExpr *le = &ir->expressions[l], *re = &ir->expressions[r];
      if (le->kind == re->kind &&
          (le->kind == DYN_EXPR_INT || le->kind == DYN_EXPR_BOOL || le->kind == DYN_EXPR_CHAR ||
           (le->kind == DYN_EXPR_ENUM && !le->item_count && !re->item_count))) {
        uint64_t lv = le->kind == DYN_EXPR_BOOL ? le->boolean : le->integer;
        uint64_t rv = re->kind == DYN_EXPR_BOOL ? re->boolean : re->integer;
        *out = e->op == DYN_OP_EQ ? (lv == rv) : (lv != rv);
        return true;
      }
    }
  }
  return false;
}
static void post_inline_simplify(DynIrProgram *ir, size_t *out_devirt, size_t *out_pruned) {
  if (!ir->local_count || !ir->expression_count || !ir->statement_count) return;
  uint8_t *mut = calloc(ir->local_count, 1);
  DynExprId *linit = malloc(ir->local_count * sizeof(*linit));
  if (!mut || !linit) { free(mut); free(linit); return; }
  for (size_t i = 0; i < ir->local_count; ++i) linit[i] = DYN_NO_EXPR;
  /* Mark function parameters as non-constant (unknown runtime values). */
  for (size_t i = 0; i < ir->param_count; ++i)
    if (ir->params[i].local_id < ir->local_count) mut[ir->params[i].local_id] = 1;
  /* Mark address-taken locals as mutable. */
  for (size_t i = 0; i < ir->expression_count; ++i) {
    const DynIrExpr *e = &ir->expressions[i];
    if ((e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS) || e->kind == DYN_EXPR_SLICE) {
      DynExprId at = e->left;
      for (unsigned d = 0; d < 16 && at < ir->expression_count; ++d) {
        const DynIrExpr *x = &ir->expressions[at];
        if (x->kind == DYN_EXPR_NAME) {
          if (x->integer < ir->local_count) mut[x->integer] = 1;
          break;
        }
        if (x->kind != DYN_EXPR_FIELD && x->kind != DYN_EXPR_INDEX && x->kind != DYN_EXPR_SLICE) break;
        at = x->left;
      }
    }
  }
  /* Scan statements for single-assignment constant/fn-ptr locals. */
  for (size_t i = 0; i < ir->statement_count; ++i) {
    const DynIrStmt *s = &ir->statements[i];
    if (s->kind == DYN_STMT_LOCAL && s->local_id < ir->local_count) {
      if (linit[s->local_id] != DYN_NO_EXPR) mut[s->local_id] = 1;
      else if (s->expression < ir->expression_count) {
        const DynIrExpr *v = &ir->expressions[s->expression];
        if (v->kind == DYN_EXPR_FUNCTION || v->kind == DYN_EXPR_BOOL || v->kind == DYN_EXPR_INT ||
            v->kind == DYN_EXPR_CHAR || (v->kind == DYN_EXPR_ENUM && !v->item_count))
          linit[s->local_id] = s->expression;
        else mut[s->local_id] = 1;
      } else mut[s->local_id] = 1;
    } else if (s->kind == DYN_STMT_ASSIGN) {
      if (s->target == DYN_NO_EXPR && s->local_id < ir->local_count) mut[s->local_id] = 1;
      else if (s->target < ir->expression_count) {
        DynExprId at = s->target;
        for (unsigned d = 0; d < 16 && at < ir->expression_count; ++d) {
          const DynIrExpr *x = &ir->expressions[at];
          if (x->kind == DYN_EXPR_NAME) {
            if (x->integer < ir->local_count) mut[x->integer] = 1;
            break;
          }
          if (x->kind != DYN_EXPR_FIELD && x->kind != DYN_EXPR_INDEX && x->kind != DYN_EXPR_SLICE) break;
          at = x->left;
        }
      }
    } else if (s->kind == DYN_STMT_FOR && s->local_id < ir->local_count) {
      mut[s->local_id] = 1;
    }
  }
  for (size_t i = 0; i < ir->local_count; ++i)
    if (mut[i]) linit[i] = DYN_NO_EXPR;
  /* 1. Devirtualize indirect calls whose callee is a known single-assignment fn local. */
  for (size_t i = 0; i < ir->expression_count; ++i) {
    DynIrExpr *e = &ir->expressions[i];
    if (e->kind != DYN_EXPR_INDIRECT_CALL || e->left >= ir->expression_count) continue;
    DynExprId cid = e->left;
    for (unsigned hops = 0; hops < 4 && cid < ir->expression_count; ++hops) {
      const DynIrExpr *ce = &ir->expressions[cid];
      if (ce->kind == DYN_EXPR_FUNCTION && ce->integer < ir->function_count) {
        e->kind = DYN_EXPR_CALL;
        e->integer = ce->integer;
        e->left = DYN_NO_EXPR;
        if (out_devirt) ++*out_devirt;
        break;
      }
      if (ce->kind == DYN_EXPR_NAME && ce->integer < ir->local_count && linit[ce->integer] != DYN_NO_EXPR) {
        cid = linit[ce->integer];
        continue;
      }
      break;
    }
  }
  /* 2. Prune constant `if` branches exposed by inlining and uniform params. */
  for (size_t i = 0; i < ir->statement_count; ++i) {
    DynIrStmt *s = &ir->statements[i];
    if (s->kind != DYN_STMT_IF || s->expression >= ir->expression_count) continue;
    if (!s->body_count && !s->else_count) continue;
    bool val = false;
    if (!post_inline_const_bool(ir, linit, s->expression, &val, 0)) continue;
    DynIrExpr *cond = &ir->expressions[s->expression];
    cond->kind = DYN_EXPR_BOOL;
    cond->type = DYN_TYPE_BOOL;
    cond->boolean = val;
    cond->integer = val ? 1 : 0;
    cond->left = DYN_NO_EXPR;
    cond->right = DYN_NO_EXPR;
    if (val) {
      if (s->else_count) { s->else_count = 0; if (out_pruned) ++*out_pruned; }
    } else {
      if (s->body_count) { s->body_count = 0; if (out_pruned) ++*out_pruned; }
    }
  }
  free(mut);
  free(linit);
}
static bool optimize(const DynSource *source, const DynIrProgram *input, DynIrProgram *owned,
                     unsigned level, bool allow_ssa_intrinsics, DynNativeOptimization *o) {
  memset(o, 0, sizeof(*o));
  o->ir = *input;
  o->ir.expressions = NULL;
  o->ir.statements = NULL;
  if (level < 1 || level > 3)
    return false;
  /* An owned input's arrays become the optimized program's: copying them
     cost a full pass over a large program's expressions. Folding below reads
     the input while it runs, so its results are applied afterwards either
     way. */
  if (owned) {
    o->ir.expressions = owned->expressions;
    o->ir.statements = owned->statements;
  } else {
    o->ir.expressions =
        malloc((input->expression_count ? input->expression_count : 1) *
               sizeof(*input->expressions));
    o->ir.statements =
        malloc((input->statement_count ? input->statement_count : 1) *
               sizeof(*input->statements));
    if (!o->ir.expressions || !o->ir.statements) {
      dyn_native_optimization_free(o);
      return false;
    }
    if (input->expression_count)
      memcpy(o->ir.expressions, input->expressions,
             input->expression_count * sizeof(*input->expressions));
    if (input->statement_count)
      memcpy(o->ir.statements, input->statements,
             input->statement_count * sizeof(*input->statements));
  }
  Eval c = {.ir = input,
            .level = level,
            .pointer_bits = 8 * dyn_target_pointer_bytes(
                                    dyn_context_target(&source->context))};
  uint64_t *samples = NULL;
  const DynOptimization *policy = source->context.optimization;
  if (policy && policy->sample_profile) {
    samples = calloc(input->function_count ? input->function_count : 1,
                     sizeof(*samples));
    if (!samples || !profile_read(policy->sample_profile, input, samples)) {
      fprintf(stderr,
              "error: independent sample profile requires nonempty "
              "function:total:head text records and numeric line samples\n");
      free(samples);
      if (owned) o->ir.expressions = NULL, o->ir.statements = NULL;
      dyn_native_optimization_free(o);
      return false;
    }
    c.samples = samples;
    c.level = 3;
  }
  struct timespec optimization_time = dyn_timing_start(&source->context);
  /* A constant global whose address is taken stays a global; its uses as a
     value fold to its initializer. */
  bool *addressed = calloc(input->expression_count ? input->expression_count : 1, sizeof(*addressed));
  struct { DynExprId id; uint64_t value; } *folds = NULL;
  size_t fold_count = 0, fold_capacity = 0;
  if (!addressed) {
    free(samples);
    if (owned) o->ir.expressions = NULL, o->ir.statements = NULL;
    dyn_native_optimization_free(o);
    return false;
  }
  for (size_t i = 0; i < input->expression_count; ++i) {
    const DynIrExpr *e = &input->expressions[i];
    if (e->kind == DYN_EXPR_UNARY && e->op == DYN_OP_ADDRESS && e->left < input->expression_count)
      addressed[e->left] = true;
  }
  bool propagate = dyn_optimization_pass_on("propagate");
#if defined(DYN_COMPILER_BUILD) && !defined(_WIN32)
  unsigned s_workers = propagate && input->expression_count >= 16384 ? dyn_pool_online() : 1;
  if (s_workers > 16) s_workers = 16;
  if (s_workers > 1) {
    ScalarOptWave wave = {.input = input, .addressed = addressed, .base = c};
    atomic_init(&wave.next, 0);
    dyn_pool_run(scalar_opt_worker, &wave, s_workers);
    bool oom = false;
    for (unsigned wi = 0; wi < s_workers; ++wi) oom |= wave.bufs[wi].oom;
    if (oom) {
      for (unsigned wi = 0; wi < s_workers; ++wi) free(wave.bufs[wi].folds);
      free(addressed); free(samples);
      if (owned) o->ir.expressions = NULL, o->ir.statements = NULL;
      dyn_native_optimization_free(o);
      return false;
    }
    for (unsigned wi = 0; wi < s_workers; ++wi) {
      const ScalarFoldBuf *b = &wave.bufs[wi];
      for (size_t f = 0; f < b->count; ++f) {
        DynIrExpr *dest = &o->ir.expressions[b->folds[f].id];
        dest->kind = dest->type == DYN_TYPE_BOOL ? DYN_EXPR_BOOL : DYN_EXPR_INT;
        dest->integer = b->folds[f].value;
        dest->boolean = b->folds[f].value != 0;
      }
      o->propagated += b->propagated;
      o->calls += b->calls;
      o->folded += b->folded;
      free(wave.bufs[wi].folds);
    }
  } else
#endif
  {
    for (size_t i = 0; propagate && i < input->expression_count; ++i) {
      if (input->live.expressions && !input->live.expressions[i]) continue;
      const DynIrExpr *e = &input->expressions[i];
      if (e->kind == DYN_EXPR_INT || e->kind == DYN_EXPR_BOOL ||
          e->kind == DYN_EXPR_CHAR || (e->kind == DYN_EXPR_GLOBAL && addressed[i]))
        continue;
      uint64_t result;
      c.remaining = 256;
      if (!value(&c, (DynExprId)i, &result, 0))
        continue;
      if (fold_count == fold_capacity) {
        size_t capacity = fold_capacity ? fold_capacity * 2 : 256;
        void *grown = realloc(folds, capacity * sizeof(*folds));
        if (!grown) {
          free(folds); free(addressed); free(samples);
          if (owned) o->ir.expressions = NULL, o->ir.statements = NULL;
          dyn_native_optimization_free(o);
          return false;
        }
        folds = grown;
        fold_capacity = capacity;
      }
      folds[fold_count].id = (DynExprId)i;
      folds[fold_count++].value = result;
      if (e->kind == DYN_EXPR_NAME || e->kind == DYN_EXPR_GLOBAL)
        ++o->propagated;
      else if (e->kind == DYN_EXPR_CALL)
        ++o->calls;
      else
        ++o->folded;
    }
    for (size_t f = 0; f < fold_count; ++f) {
      DynIrExpr *dest = &o->ir.expressions[folds[f].id];
      dest->kind = dest->type == DYN_TYPE_BOOL ? DYN_EXPR_BOOL : DYN_EXPR_INT;
      dest->integer = folds[f].value;
      dest->boolean = folds[f].value != 0;
    }
  }
  free(folds);
  free(addressed);
  if (level >= 2)
    for (size_t i = 0; i < input->statement_count; ++i) {
      if (input->live.statements && !input->live.statements[i]) continue;
      DynIrStmt *s = &o->ir.statements[i];
      if (s->kind != DYN_STMT_IF || s->expression >= input->expression_count)
        continue;
      const DynIrExpr *e = &o->ir.expressions[s->expression];
      if (e->kind != DYN_EXPR_BOOL)
        continue;
      /* Preserve the chosen block's lexical scope and deferred actions. */
      if (e->boolean)
        s->else_count = 0;
      else
        s->body_count = 0;
      ++o->branches;
    }
  dyn_timing_phase(&source->context, &optimization_time, "scalar optimization");
  if (owned) {
    /* The optimized program holds the input's arrays from here on. */
    owned->expressions = NULL; owned->statements = NULL;
  }
  /* Uniform-parameter inlining serves all 64-bit SSA backends. */
  const char *arch = dyn_context_target(&source->context)->arch;
  bool uniform_params = allow_ssa_intrinsics &&
                        (!strcmp(arch, "x86_64") || !strcmp(arch, "aarch64") || !strcmp(arch, "riscv64"));
  /* O2 and O3 share the ranked inliner; O2, which plain --release uses,
     grows each caller by about a third as much. At 128, a quarter, mem.push
     inlined but the arena fast path inside it no longer fit, so every push
     stayed a call: the tree kernel ran 187 ms against 156 ms at O3. 176 is
     the smallest budget that takes it, for no measurable compile time on
     real projects and 10 percent on compile-budget's 1500-function chain
     (O3's budget costs 40 there). The leaf-only mode stays for the
     inliner's unit tests. */
  /* DYN_NO_INLINE=1 keeps every call, for tests that inspect one function's
     code or remarks. */
  const char *no_inline = getenv("DYN_NO_INLINE");
  bool inline_calls = (!no_inline || !*no_inline || !strcmp(no_inline, "0")) && dyn_optimization_pass_on("inline");
  /* --profile-generate: the backend counts the points of the program as
     folded here, so it is not inlined. --profile-use reads the counts for
     the same points: hints on the statements and arms (the arms become the
     optimized program's own), and budgets and weights for inlining. */
  ProfileUse profile = {0};
  bool profiled = false;
  if (policy && policy->profile_generate) inline_calls = false;
  if (policy && policy->profile_use && level >= 2) {
    char error[1024];
    o->owned_arms = malloc((o->ir.case_arm_count ? o->ir.case_arm_count : 1) * sizeof(*o->owned_arms));
    if (!o->owned_arms) {
      free(samples);
      dyn_native_optimization_free(o);
      return false;
    }
    if (o->ir.case_arm_count) memcpy(o->owned_arms, o->ir.case_arms, o->ir.case_arm_count * sizeof(*o->owned_arms));
    o->ir.case_arms = o->owned_arms;
    if (!profile_use_read(policy->profile_use, &o->ir, &profile, error, sizeof(error))) {
      fprintf(stderr, "error: %s\n", error);
      free(samples);
      dyn_native_optimization_free(o);
      return false;
    }
    profiled = true;
    if (policy->remarks)
      fprintf(stderr, "remark: profile %s: %zu of its %zu functions match this program\n", policy->profile_use,
              profile.matched, profile.records);
  }
  if (level >= 2 && inline_calls &&
      !inline_program_profiled(o, false, uniform_params, level == 2 ? 176 : 1024, profiled ? &profile : NULL)) {
    free(samples);
    profile_use_free(&profile);
    dyn_native_optimization_free(o);
    return false;
  }
  if (owned && o->owns_expansion) {
    /* Replaced pre-inline arrays are no longer referenced; release before SSA workers start. */
    free(owned->items); owned->items = NULL; owned->item_count = 0;
    free(owned->children); owned->children = NULL; owned->child_count = 0;
    free(owned->locals); owned->locals = NULL; owned->local_count = 0;
    free(owned->case_arms); owned->case_arms = NULL; owned->case_arm_count = 0;
    free(owned->functions); owned->functions = NULL; owned->function_count = 0;
    free(owned->params); owned->params = NULL; owned->param_count = 0;
    free(owned->unstable_locals); owned->unstable_locals = NULL;
    free(owned->local_statements); owned->local_statements = NULL;
    free(owned->live.expressions); owned->live.expressions = NULL;
    free(owned->live.statements); owned->live.statements = NULL;
  }
  profile_use_free(&profile);
  if (level >= 2 && o->owns_expansion && dyn_optimization_pass_on("ipa")) {
    size_t devirt = 0, pruned = 0;
    post_inline_simplify(&o->ir, &devirt, &pruned);
    o->branches += pruned;
    if (policy && policy->remarks && (devirt || pruned))
      fprintf(stderr, "remark: post-inline IPA: %zu indirect calls devirtualized, %zu constant branches pruned\n",
              devirt, pruned);
    analyze_program_summaries(source, &o->ir);
  }
  dyn_timing_phase(&source->context, &optimization_time, "inlining");
  if (policy && policy->remarks)
    fprintf(stderr,
            "remark: independent O%u: %zu scalar folds, %zu immutable loads, "
            "%zu constant branches, %zu constant calls\n",
            level, o->folded, o->propagated, o->branches, o->calls);
  if (samples && policy->remarks)
    fprintf(stderr, "remark: samples from profile control constant-call "
                    "budgets (hot 1024, cold 16 nodes)\n");
  if (policy && policy->remarks && level >= 2)
    fprintf(stderr,
            "remark: %zu direct calls inlined with argument capture and "
            "lexical cleanup\n",
            o->inlined);
  free(samples);
  return true;
}

bool dyn_native_optimize(const DynSource *source, const DynIrProgram *input,
                         unsigned level, DynNativeOptimization *o) {
  return dyn_native_optimize_for_emission(source, input, level, true, o);
}
