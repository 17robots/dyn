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
} Reachability;
static bool reachable_any_add(Reachability *p, DynType type) {
  for (size_t i = 0; i < p->any_type_count; ++i)
    if (p->any_types[i] == type) return false;
  if (p->any_type_count < sizeof(p->any_types) / sizeof(p->any_types[0])) p->any_types[p->any_type_count++] = type;
  else p->any_all = true;
  return !p->any_all;
}
static void reachable_any_closure(Reachability *p, DynType type, unsigned depth);
/* The types inside type that a TypeInfo names. */
static void reachable_any_inside(Reachability *p, DynType type, unsigned depth) {
  const DynIrProgram *ir = p->ir;
  if (dyn_type_is_struct(type) && type - DYN_TYPE_STRUCT_BASE < ir->struct_count) {
    const DynIrStruct *st = &ir->structs[type - DYN_TYPE_STRUCT_BASE];
    if ((uint64_t)st->field_start + st->field_count > ir->field_count) p->any_all = true;
    for (uint32_t i = 0; i < st->field_count && !p->any_all; ++i)
      reachable_any_closure(p, ir->fields[st->field_start + i].type, depth + 1);
  } else if (dyn_type_is_enum(type) && type - DYN_TYPE_ENUM_BASE < ir->enum_count) {
    const DynIrEnum *en = &ir->enums[type - DYN_TYPE_ENUM_BASE];
    if ((uint64_t)en->variant_start + en->variant_count > ir->variant_count) p->any_all = true;
    for (uint32_t i = 0; i < en->variant_count && !p->any_all; ++i)
      reachable_any_closure(p, ir->variants[en->variant_start + i].payload_type, depth + 1);
  } else if (dyn_type_is_pointer(type) && type - DYN_TYPE_POINTER_BASE < ir->pointer_count) {
    reachable_any_closure(p, ir->pointers[type - DYN_TYPE_POINTER_BASE].pointee, depth + 1);
  } else if (dyn_type_is_array(type) && type - DYN_TYPE_ARRAY_BASE < ir->array_count) {
    reachable_any_closure(p, ir->arrays[type - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  } else if (dyn_type_is_slice(type) && type - DYN_TYPE_SLICE_BASE < ir->slice_count) {
    reachable_any_closure(p, ir->slices[type - DYN_TYPE_SLICE_BASE].element, depth + 1);
  } else if (dyn_type_is_function(type) && type - DYN_TYPE_FN_BASE < ir->fn_type_count) {
    const DynIrFnType *fn = &ir->fn_types[type - DYN_TYPE_FN_BASE];
    reachable_any_closure(p, fn->return_type, depth + 1);
    if ((uint64_t)fn->param_start + fn->param_count > ir->fn_type_param_count) p->any_all = true;
    for (uint32_t i = 0; i < fn->param_count && !p->any_all; ++i)
      reachable_any_closure(p, ir->fn_type_params[fn->param_start + i], depth + 1);
  } else if (type >= DYN_TYPE_STRUCT_BASE) {
    /* A type whose inside this cannot see. */
    p->any_all = true;
  }
}
/* type and, under any_reflect, every type inside it. */
static void reachable_any_closure(Reachability *p, DynType type, unsigned depth) {
  if (p->any_all || type == DYN_TYPE_ANY || type == DYN_TYPE_VOID) return;
  if (depth > 64) {
    p->any_all = true;
    return;
  }
  if (reachable_any_add(p, type) && p->any_reflect) reachable_any_inside(p, type, depth);
}
static void reachable_any_type(Reachability *p, DynType type) {
  if (!p->case_arms || p->any_all || type == DYN_TYPE_ANY) return;
  reachable_any_closure(p, type, 0);
}
/* Live code rewrites an any's bytes: from now on every boxed or reflected
   type, and every type inside one, may reach a case on any. */
static void reachable_any_rewritten(Reachability *p) {
  if (!p->case_arms || p->any_all || p->any_reflect) return;
  p->any_reflect = true;
  for (size_t i = 0, boxed = p->any_type_count; i < boxed && !p->any_all; ++i)
    reachable_any_inside(p, p->any_types[i], 0);
  for (size_t i = 0; i < p->reflected_count && !p->any_all; ++i)
    reachable_any_closure(p, p->reflected[i], 0);
}
/* A #typeof(T) result in live code names T. */
static void reachable_reflected(Reachability *p, DynType type) {
  if (!p->case_arms || p->any_all) return;
  if (p->any_reflect) {
    reachable_any_closure(p, type, 0);
    return;
  }
  for (size_t i = 0; i < p->reflected_count; ++i)
    if (p->reflected[i] == type) return;
  if (p->reflected_count < sizeof(p->reflected) / sizeof(p->reflected[0])) p->reflected[p->reflected_count++] = type;
  else p->any_all = true;
}
static bool reachable_any_seen(const Reachability *p, DynType type) {
  for (size_t i = 0; i < p->any_type_count; ++i)
    if (p->any_types[i] == type) return true;
  return false;
}
static bool reachable_type_has_any(const DynIrProgram *ir, DynType type, unsigned depth) {
  if (type == DYN_TYPE_ANY) return true;
  if (type < DYN_TYPE_STRUCT_BASE) return false;
  if (depth > 8) return true;
  if (dyn_type_is_array(type) && type - DYN_TYPE_ARRAY_BASE < ir->array_count)
    return reachable_type_has_any(ir, ir->arrays[type - DYN_TYPE_ARRAY_BASE].element, depth + 1);
  if (dyn_type_is_struct(type) && type - DYN_TYPE_STRUCT_BASE < ir->struct_count) {
    const DynIrStruct *st = &ir->structs[type - DYN_TYPE_STRUCT_BASE];
    if ((uint64_t)st->field_start + st->field_count > ir->field_count) return true;
    for (uint32_t i = 0; i < st->field_count; ++i)
      if (reachable_type_has_any(ir, ir->fields[st->field_start + i].type, depth + 1)) return true;
  }
  if (dyn_type_is_enum(type) && type - DYN_TYPE_ENUM_BASE < ir->enum_count) {
    const DynIrEnum *en = &ir->enums[type - DYN_TYPE_ENUM_BASE];
    if (en->has_payload) {
      if ((uint64_t)en->variant_start + en->variant_count > ir->variant_count) return true;
      for (uint32_t i = 0; i < en->variant_count; ++i)
        if (ir->variants[en->variant_start + i].payload_type != DYN_TYPE_VOID &&
            reachable_type_has_any(ir, ir->variants[en->variant_start + i].payload_type, depth + 1))
          return true;
    }
  }
  return false;
}
static bool reachable_type_refs_any(const DynIrProgram *ir, DynType type, unsigned depth) {
  if (type == DYN_TYPE_ANY) return true;
  if (type < DYN_TYPE_STRUCT_BASE) return false;
  if (depth > 8) return true;
  if (reachable_type_has_any(ir, type, depth)) return true;
  if (dyn_type_is_pointer(type) && type - DYN_TYPE_POINTER_BASE < ir->pointer_count)
    return reachable_type_refs_any(ir, ir->pointers[type - DYN_TYPE_POINTER_BASE].pointee, depth + 1);
  if (dyn_type_is_slice(type) && type - DYN_TYPE_SLICE_BASE < ir->slice_count)
    return reachable_type_refs_any(ir, ir->slices[type - DYN_TYPE_SLICE_BASE].element, depth + 1);
  return false;
}
static uint8_t *reachable_any_slot(Reachability *p, DynType type) {
  const DynIrProgram *ir = p->ir;
  if (dyn_type_is_struct(type) && p->struct_any && type - DYN_TYPE_STRUCT_BASE < ir->struct_count)
    return &p->struct_any[type - DYN_TYPE_STRUCT_BASE];
  if (dyn_type_is_enum(type) && p->enum_any && type - DYN_TYPE_ENUM_BASE < ir->enum_count)
    return &p->enum_any[type - DYN_TYPE_ENUM_BASE];
  if (dyn_type_is_pointer(type) && p->pointer_any && type - DYN_TYPE_POINTER_BASE < ir->pointer_count)
    return &p->pointer_any[type - DYN_TYPE_POINTER_BASE];
  if (dyn_type_is_slice(type) && p->slice_any && type - DYN_TYPE_SLICE_BASE < ir->slice_count)
    return &p->slice_any[type - DYN_TYPE_SLICE_BASE];
  if (dyn_type_is_array(type) && p->array_any && type - DYN_TYPE_ARRAY_BASE < ir->array_count)
    return &p->array_any[type - DYN_TYPE_ARRAY_BASE];
  return NULL;
}
static bool reachable_has_any_cached(Reachability *p, DynType type) {
  if (type == DYN_TYPE_ANY) return true;
  if (type < DYN_TYPE_STRUCT_BASE) return false;
  uint8_t *slot = reachable_any_slot(p, type);
  if (slot && (*slot & 3u)) return (*slot & 3u) == 2u;
  bool r = reachable_type_has_any(p->ir, type, 0);
  if (slot) *slot = (uint8_t)((*slot & ~3u) | (r ? 2u : 1u));
  return r;
}
static bool reachable_refs_any_cached(Reachability *p, DynType type) {
  if (type == DYN_TYPE_ANY) return true;
  if (type < DYN_TYPE_STRUCT_BASE) return false;
  uint8_t *slot = reachable_any_slot(p, type);
  if (slot && (*slot & 12u)) return (*slot & 12u) == 8u;
  bool r = reachable_type_refs_any(p->ir, type, 0);
  if (slot) *slot = (uint8_t)((*slot & ~12u) | (r ? 8u : 4u));
  return r;
}
static bool reachable_function(Reachability *p, uint64_t id) {
  if (id >= p->ir->function_count) return false;
  if (!p->live[id] && !p->ir->functions[id].generic) {
    p->live[id] = true;
    p->queue[p->count++] = (uint32_t)id;
    const DynIrFunction *f = &p->ir->functions[id];
    if (p->case_arms && !p->any_all && f->foreign) {
      if (reachable_refs_any_cached(p, f->return_type)) p->any_all = true;
      else if ((uint64_t)f->param_start + f->param_count <= p->ir->param_count) {
        for (uint32_t k = 0; k < f->param_count; ++k)
          if (reachable_refs_any_cached(p, p->ir->params[f->param_start + k].type)) {
            p->any_all = true;
            break;
          }
      }
    }
  }
  return true;
}
static bool reachable_expression(Reachability *p, DynExprId id, unsigned depth);
static bool reachable_global(Reachability *p, uint64_t id, unsigned depth) {
  if (id >= p->ir->global_count) return false;
  if (!p->globals || p->globals[id]) return true;
  p->globals[id] = true;
  const DynIrGlobal *g = &p->ir->globals[id];
  if (p->case_arms && !p->any_all && !p->any_zero && g->initializer == DYN_NO_EXPR && reachable_has_any_cached(p, g->type))
    p->any_zero = true;
  bool outer = p->in_type_table;
  p->in_type_table = outer || id == p->type_table;
  bool ok = reachable_expression(p, g->initializer, depth + 1);
  p->in_type_table = outer;
  return ok;
}
/* Whether evaluating an initializer may do anything besides produce its
   value: call, panic (division, a shift's count check, an index or a
   dereference) or read memory. Only globals with pure initializers may be
   dropped when nothing names them, as an unused constant is. */
static bool initializer_effects(const DynIrProgram *ir, DynExprId id, unsigned depth) {
  if (id == DYN_NO_EXPR) return false;
  if (id >= ir->expression_count || depth > 1024) return true;
  const DynIrExpr *e = &ir->expressions[id];
  switch (e->kind) {
  case DYN_EXPR_INT: case DYN_EXPR_FLOAT: case DYN_EXPR_BOOL: case DYN_EXPR_CHAR: case DYN_EXPR_STRING:
  case DYN_EXPR_NIL: case DYN_EXPR_ENUM: case DYN_EXPR_GLOBAL: case DYN_EXPR_FUNCTION:
  case DYN_EXPR_SIZE: case DYN_EXPR_ALIGN: case DYN_EXPR_LIMIT:
    return false;
  case DYN_EXPR_CONVERT: case DYN_EXPR_CAST: case DYN_EXPR_BITCAST:
    return initializer_effects(ir, e->left, depth + 1);
  case DYN_EXPR_FIELD:
    if (e->left >= ir->expression_count || dyn_type_is_pointer(ir->expressions[e->left].type)) return true;
    return initializer_effects(ir, e->left, depth + 1);
  case DYN_EXPR_UNARY:
    if (e->op == DYN_OP_DEREF) return true;
    if (e->op == DYN_OP_NEG && !e->wrap &&
        e->type != DYN_TYPE_F32 && e->type != DYN_TYPE_F64) return true;
    return initializer_effects(ir, e->left, depth + 1);
  case DYN_EXPR_BINARY:
    if (e->op == DYN_OP_DIV || e->op == DYN_OP_REM || e->op == DYN_OP_SHL || e->op == DYN_OP_SHR) return true;
    if (dyn_op_wraps(e->op) && !e->wrap &&
        e->type != DYN_TYPE_F32 && e->type != DYN_TYPE_F64) return true;
    return initializer_effects(ir, e->left, depth + 1) || initializer_effects(ir, e->right, depth + 1);
  case DYN_EXPR_STRUCT: case DYN_EXPR_ARRAY:
    if ((uint64_t)e->item_start + e->item_count > ir->item_count) return true;
    for (uint32_t i = 0; i < e->item_count; ++i)
      if (initializer_effects(ir, ir->items[e->item_start + i].expression, depth + 1)) return true;
    return false;
  default:
    return true;
  }
}
static inline bool reachable_expr_is_leaf(uint8_t kind) {
  switch (kind) {
  case DYN_EXPR_INT: case DYN_EXPR_FLOAT: case DYN_EXPR_BOOL: case DYN_EXPR_CHAR:
  case DYN_EXPR_STRING: case DYN_EXPR_NIL: case DYN_EXPR_NAME: case DYN_EXPR_INT128:
    return true;
  default:
    return false;
  }
}
static bool reachable_expression(Reachability *p, DynExprId root_id, unsigned root_depth) {
  if (root_id == DYN_NO_EXPR) return true;
  const DynIrProgram *ir = p->ir;
  const size_t ecount = ir->expression_count;
  if (root_id >= ecount || root_depth > 1024) return false;
  uint8_t *seen = p->expressions;
  if (seen[root_id]) return true;
  const DynIrExpr *exprs = ir->expressions;
  const DynIrItem *all_items = ir->items;
  const size_t icount = ir->item_count;
  const DynIrExpr *re = &exprs[root_id];
  if (reachable_expr_is_leaf(re->kind)) {
    seen[root_id] = 1;
    return true;
  }
  if (re->kind == DYN_EXPR_FUNCTION) {
    seen[root_id] = 1;
    return reachable_function(p, re->integer);
  }
  if (re->kind == DYN_EXPR_GLOBAL) {
    seen[root_id] = 1;
    return reachable_global(p, re->integer, root_depth);
  }
  typedef struct { DynExprId id; uint16_t depth; } ReachFrame;
  ReachFrame local_stack[512];
  ReachFrame *stack = local_stack;
  size_t cap = 512, top = 0;
  stack[top++] = (ReachFrame){root_id, (uint16_t)root_depth};
  bool ok = true;
  while (top > 0) {
    ReachFrame f = stack[--top];
    DynExprId id = f.id;
    unsigned depth = f.depth;
    if (seen[id]) continue;
    seen[id] = 1;
    const DynIrExpr *e = &exprs[id];
    uint8_t kind = e->kind;
    if (kind == DYN_EXPR_FUNCTION) {
      if (!reachable_function(p, e->integer)) { ok = false; break; }
      continue;
    }
    if (kind == DYN_EXPR_GLOBAL) {
      if (!reachable_global(p, e->integer, depth)) { ok = false; break; }
      continue;
    }
    if (kind == DYN_EXPR_CALL && !reachable_function(p, e->integer)) { ok = false; break; }
    if (p->case_arms && !p->any_all) {
      switch (kind) {
      case DYN_EXPR_CONVERT:
        if (e->type == DYN_TYPE_ANY && e->left < ecount)
          reachable_any_type(p, exprs[e->left].type);
        break;
      case DYN_EXPR_CALL:
        if (e->integer < ir->function_count) {
          const DynIrFunction *callee = &ir->functions[e->integer];
          if (callee->variadic && !callee->foreign && dyn_type_is_slice(callee->variadic_type) &&
              callee->variadic_type - DYN_TYPE_SLICE_BASE < ir->slice_count &&
              ir->slices[callee->variadic_type - DYN_TYPE_SLICE_BASE].element == DYN_TYPE_ANY &&
              (uint64_t)e->item_start + e->item_count <= icount) {
            for (uint32_t k = callee->param_count; k < e->item_count; ++k) {
              DynExprId arg = all_items[e->item_start + k].expression;
              if (arg < ecount) reachable_any_type(p, exprs[arg].type);
            }
          }
        }
        break;
      case DYN_EXPR_INDIRECT_CALL:
        if (e->integer < ir->fn_type_count && ir->fn_types[e->integer].variadic)
          p->any_all = true;
        break;
      case DYN_EXPR_CAST:
      case DYN_EXPR_BITCAST:
        if (reachable_refs_any_cached(p, e->type) ||
            (e->left < ecount && reachable_refs_any_cached(p, exprs[e->left].type)))
          reachable_any_rewritten(p);
        break;
      case DYN_EXPR_STRUCT:
        if (e->type == p->type_info && !p->in_type_table && e->item_count && e->item_start < icount) {
          DynExprId id_item = all_items[e->item_start].expression;
          if (id_item < ecount && exprs[id_item].kind == DYN_EXPR_INT)
            reachable_reflected(p, (DynType)exprs[id_item].integer);
          else
            reachable_any_rewritten(p);
        }
        break;
      case DYN_EXPR_UNARY:
        if (e->op == DYN_OP_DEREF && e->type == DYN_TYPE_ANY)
          p->any_all = true;
        break;
      default:
        break;
      }
    }
    uint32_t need = 3u + e->item_count;
    if (top + need > cap) {
      size_t ncap = cap * 2;
      while (ncap < top + need) ncap *= 2;
      ReachFrame *grown = stack == local_stack ? malloc(ncap * sizeof(*grown))
                                               : realloc(stack, ncap * sizeof(*grown));
      if (!grown) { ok = false; break; }
      if (stack == local_stack) memcpy(grown, local_stack, top * sizeof(*grown));
      stack = grown;
      cap = ncap;
    }
    uint16_t ndepth = (uint16_t)(depth + 1);
    if (e->item_count) {
      if ((uint64_t)e->item_start + e->item_count > icount) { ok = false; break; }
      const DynIrItem *items = all_items + e->item_start;
      for (uint32_t i = e->item_count; i-- > 0;) {
        DynExprId sub = items[i].expression;
        if (sub == DYN_NO_EXPR) continue;
        if (sub >= ecount || ndepth > 1024) { ok = false; break; }
        if (seen[sub]) continue;
        if (reachable_expr_is_leaf(exprs[sub].kind)) seen[sub] = 1;
        else stack[top++] = (ReachFrame){sub, ndepth};
      }
      if (!ok) break;
    }
    if (kind == DYN_EXPR_SLICE) {
      DynExprId hi = (DynExprId)e->integer;
      if (hi != DYN_NO_EXPR) {
        if (hi >= ecount || ndepth > 1024) { ok = false; break; }
        if (!seen[hi]) {
          if (reachable_expr_is_leaf(exprs[hi].kind)) seen[hi] = 1;
          else stack[top++] = (ReachFrame){hi, ndepth};
        }
      }
    }
    if (e->right != DYN_NO_EXPR) {
      DynExprId r = e->right;
      if (r >= ecount || ndepth > 1024) { ok = false; break; }
      if (!seen[r]) {
        if (reachable_expr_is_leaf(exprs[r].kind)) seen[r] = 1;
        else stack[top++] = (ReachFrame){r, ndepth};
      }
    }
    if (e->left != DYN_NO_EXPR) {
      DynExprId l = e->left;
      if (l >= ecount || ndepth > 1024) { ok = false; break; }
      if (!seen[l]) {
        if (reachable_expr_is_leaf(exprs[l].kind)) seen[l] = 1;
        else stack[top++] = (ReachFrame){l, ndepth};
      }
    }
  }
  if (stack != local_stack) free(stack);
  return ok;
}
static bool reachable_block(Reachability *p, uint32_t start, uint32_t count, unsigned depth) {
  if (!count) return true;
  if (depth > 1024 || (uint64_t)start + count > p->ir->child_count) return false;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t id = p->ir->children[start + i];
    if (id >= p->ir->statement_count) return false;
    if (p->statements[id]) continue;
    p->statements[id] = 1;
    const DynIrStmt *s = &p->ir->statements[id];
    if (p->case_arms && !p->any_all && !p->any_zero && s->kind == DYN_STMT_LOCAL && s->expression == DYN_NO_EXPR &&
        s->local_id < p->ir->local_count && reachable_has_any_cached(p, p->ir->locals[s->local_id].type))
      p->any_zero = true;
    if (s->expression != DYN_NO_EXPR && (s->expression >= p->ir->expression_count || !p->expressions[s->expression])) {
      if (!reachable_expression(p, s->expression, 0)) return false;
    }
    if (s->target != DYN_NO_EXPR && (s->target >= p->ir->expression_count || !p->expressions[s->target])) {
      if (!reachable_expression(p, s->target, 0)) return false;
    }
    if (s->body_count && !reachable_block(p, s->body_start, s->body_count, depth + 1)) return false;
    if (s->else_count && !reachable_block(p, s->else_start, s->else_count, depth + 1)) return false;
    if (!s->case_arm_count) continue;
    if ((uint64_t)s->case_arm_start + s->case_arm_count > p->ir->case_arm_count) return false;
    bool is_any_case = p->case_arms && s->kind == DYN_STMT_CASE && s->expression < p->ir->expression_count &&
                       p->ir->expressions[s->expression].type == DYN_TYPE_ANY;
    if (is_any_case && !p->any_all && p->any_case_count < 128) {
      p->any_cases[p->any_case_count++] = id;
    } else {
      if (is_any_case) p->any_all = true;
      for (uint32_t a = 0; a < s->case_arm_count; ++a) {
        if (p->case_arms) p->case_arms[s->case_arm_start + a] = 1;
        const DynIrCaseArm *arm = &p->ir->case_arms[s->case_arm_start + a];
        if (!reachable_block(p, arm->body_start, arm->body_count, depth + 1)) return false;
      }
    }
  }
  return true;
}
/* Public functions are roots for reusable objects and libraries. Executables
   without external link inputs can instead start at main and initializers. */
static bool reachable_collect(Reachability *p, bool public_roots, bool all_roots) {
  bool ok = p->expressions && p->statements && p->queue;
  const DynIrProgram *ir = p->ir;
  if (public_roots || all_roots) p->any_all = true;
  if (ok && p->case_arms && !p->any_all) {
    if (ir->struct_count) p->struct_any = calloc(ir->struct_count, 1);
    if (ir->enum_count) p->enum_any = calloc(ir->enum_count, 1);
    if (ir->pointer_count) p->pointer_any = calloc(ir->pointer_count, 1);
    if (ir->slice_count) p->slice_any = calloc(ir->slice_count, 1);
    if (ir->array_count) p->array_any = calloc(ir->array_count, 1);
  }
  p->type_info = DYN_TYPE_VOID;
  p->type_table = UINT64_MAX;
  for (size_t i = 0; i < ir->global_count; ++i) {
    const DynIrGlobal *g = &ir->globals[i];
    if (g->name && !strcmp(g->name, "dyn_builtin_types") && dyn_type_is_array(g->type) &&
        g->type - DYN_TYPE_ARRAY_BASE < ir->array_count) {
      p->type_table = i;
      p->type_info = ir->arrays[g->type - DYN_TYPE_ARRAY_BASE].element;
    }
  }
  for (size_t i = 0; ok && i < ir->function_count; ++i) {
    const DynIrFunction *f = &ir->functions[i];
    if (f->is_main || f->exported || f->linked || (public_roots && f->is_public) || (f->foreign && !p->called_foreign) ||
        (all_roots && f->source_offset >= p->prelude_end))
      ok = reachable_function(p, i);
  }
  /* Without a globals map every initializer is a root. With one, roots are
     public globals of libraries and initializers that may have effects;
     the rest stay only when live code names them. */
  for (size_t i = 0; ok && i < ir->global_count; ++i) {
    const DynIrGlobal *g = &ir->globals[i];
    if (!p->globals) {
      p->in_type_table = i == p->type_table;
      ok = reachable_expression(p, g->initializer, 0);
      p->in_type_table = false;
    }
    else if (all_roots || (public_roots && g->is_public) || g->foreign || (p->kept_globals && p->kept_globals[i]) ||
             (!g->is_const && initializer_effects(ir, g->initializer, 0)))
      ok = reachable_global(p, i, 0);
  }
  size_t at = 0;
  for (bool progress = true; ok && progress;) {
    bool was_all = p->any_all;
    progress = false;
    for (; ok && at < p->count; ++at) {
      const DynIrFunction *f = &ir->functions[p->queue[at]];
      if (!f->foreign) ok = reachable_block(p, f->body_start, f->body_count, 0);
    }
    if (!ok || !p->case_arms) break;
    for (size_t c = 0; ok && c < p->any_case_count; ++c) {
      const DynIrStmt *s = &ir->statements[p->any_cases[c]];
      for (uint32_t a = 0; ok && a < s->case_arm_count; ++a) {
        uint32_t arm_idx = s->case_arm_start + a;
        if (p->case_arms[arm_idx]) continue;
        const DynIrCaseArm *arm = &ir->case_arms[arm_idx];
        bool match = p->any_all;
        if (!match && !arm->wildcard) {
          if ((uint64_t)arm->pattern_start + arm->pattern_count > ir->pattern_count) { ok = false; break; }
          for (uint32_t j = 0; j < arm->pattern_count && !match; ++j) {
            const DynIrPattern *pat = &ir->patterns[arm->pattern_start + j];
            if (!pat->is_type || reachable_any_seen(p, pat->type)) match = true;
          }
        } else if (!match && arm->wildcard) {
          if (p->any_zero) match = true;
          for (size_t ti = 0; ti < p->any_type_count && !match; ++ti) {
            DynType t = p->any_types[ti];
            bool covered = false;
            for (uint32_t prev = 0; prev < a && !covered; ++prev) {
              const DynIrCaseArm *pa = &ir->case_arms[s->case_arm_start + prev];
              for (uint32_t j = 0; j < pa->pattern_count; ++j)
                if (ir->patterns[pa->pattern_start + j].is_type && ir->patterns[pa->pattern_start + j].type == t) {
                  covered = true; break;
                }
            }
            if (!covered) match = true;
          }
        }
        if (match) {
          p->case_arms[arm_idx] = 1;
          progress = true;
          ok = reachable_block(p, arm->body_start, arm->body_count, 0);
        }
      }
    }
    if (at < p->count || (p->any_all && !was_all)) progress = true;
  }
  free(p->struct_any); free(p->enum_any); free(p->pointer_any); free(p->slice_any); free(p->array_any);
  p->struct_any = p->enum_any = p->pointer_any = p->slice_any = p->array_any = NULL;
  return ok;
}
