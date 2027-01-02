#include "ast_internal.h"

/* Ordered declaration phases for complete compact source partitions. Semantic
   interning, name resolution, layout and diagnostics remain shared with ast.c. */
#define compact_report(n,s,e,m) _Generic((n), CompactNode: compact_diagnostic, DynSpan: ast_diagnostic_span)((n),(s),(e),(m))
static uint32_t compact_decl_align(CompactNode wrapper, const DynSource *s,
                                   DynAstProgram *a, unsigned *errors) {
  CompactNode d = compact_first(wrapper);
  CompactNode al = compact_null(d) ? d : compact_next(d);
  if (compact_null(al) || compact_kind(al) != SRC_ALIGN) return 0;
  CompactNode expr = compact_child(al, 0);
  uint64_t value = 0;
  unsigned remaining = 4096;
  if (compact_null(expr) ||
      !ast_compact_extent(compact_unwrap(expr), s, a, &value, 0, &remaining)) {
    compact_report(al, s, errors,
                   "align(N) requires a constant positive integer power of two");
    return 0;
  }
  if (!value || (value & (value - 1)) != 0 || value > 65536) {
    compact_report(al, s, errors,
                   "align(N) must be a power of two between 1 and 65536");
    return 0;
  }
  return (uint32_t)value;
}
bool ast_compact_add_enum_names(const DynSource *s, DynAstProgram *a,
                           unsigned *errors) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    bool is_public = ast_compact_flag(wrapper, EXP_PUBLIC);
    CompactNode d = compact_first(wrapper);
    if ((compact_kind(d) != SRC_ENUM))
      continue;
    CompactNode name = {0};
    for (CompactNode c = compact_child(d, 0); !compact_null(c); c = compact_next(c)) {
      if (!(compact_kind(c) != EXP_NAME)) {
        name = c;
        break;
      }
    }
    DynSpan ns = compact_span(name);
    if (ast_report_reserved_name(ns, s, errors)) continue;
    if (ast_find_enum(a, ns, s) != UINT32_MAX) {
      compact_report(name, s, errors, "duplicate enum declaration");
      continue;
    }
    if (a->enum_count >= DYN_TYPE_POINTER_BASE - DYN_TYPE_ENUM_BASE) {
      compact_report(d, s, errors, "enum type capacity exceeded");
      return false;
    }
    if (!ast_reserve_enum(a)) {
      compact_report(d, s, errors, "out of memory");
      return false;
    }
    uint32_t template_parameters = 0;
    for (CompactNode c = compact_next(name); !compact_null(c); c = compact_next(c))
      if (compact_kind(c) == EXP_TYPE_PARAMETER) ++template_parameters;
    if (template_parameters > DYN_MAX_TYPE_PARAMS) {
      compact_report(d, s, errors, "too many type parameters");
      continue;
    }
    DynAstEnum en_decl = (DynAstEnum){.span = compact_span(d),
                                      .name = ns,
                                      .tag_type = DYN_TYPE_U32,
                                      .alignment = 1,
                                      .nocopy = ast_compact_flag(d, EXP_NOCOPY),
                                      .is_public = is_public,
                                      .module_owner = ast_declaration_owner(ns, s),
                                      .is_template = template_parameters != 0,
                                      .template_node = compact_reference(d),
                                      .type_param_count = template_parameters};
    for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) en_decl.type_defaults[k] = DYN_TYPE_INFER;
    a->enums[a->enum_count++] = en_decl;
  }
  return true;
}
static void ast_compact_attach_file_metas(const DynSource *s, DynAstProgram *a, DynSpan decl_span,
                                          uint32_t *meta_start, uint32_t *meta_count);
bool ast_compact_add_struct_names(const DynSource *s, DynAstProgram *a,
                             unsigned *errors) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    bool is_public = ast_compact_flag(wrapper, EXP_PUBLIC);
    CompactNode d = compact_first(wrapper);
    if ((compact_kind(d) != SRC_STRUCT))
      continue;
    CompactNode name = compact_child(d, 0);
    DynSpan ns = compact_span(name);
    if (ast_report_reserved_name(ns, s, errors)) continue;
    if (ast_find_struct(a, ns, s) != UINT32_MAX) {
      compact_report(name, s, errors, "duplicate struct declaration");
      continue;
    }
    if (a->struct_count >= DYN_TYPE_ENUM_BASE - DYN_TYPE_STRUCT_BASE) {
      compact_report(d, s, errors, "struct type capacity exceeded");
      return false;
    }
    if (!ast_reserve_struct(a)) {
      compact_report(d, s, errors, "out of memory");
      return false;
    }
    bool packed = ast_compact_flag(d, EXP_PACKED);
    bool is_union = ast_compact_flag(d, EXP_UNION);
    bool nocopy = ast_compact_flag(d, EXP_NOCOPY);
    uint32_t explicit_align = compact_decl_align(wrapper, s, a, errors);
    uint32_t template_parameters = 0;
    for (CompactNode c = compact_child(d, 1); !compact_null(c); c = compact_next(c))
      if (compact_kind(c) == EXP_TYPE_PARAMETER) ++template_parameters;
    if (template_parameters > DYN_MAX_TYPE_PARAMS) {
      compact_report(d, s, errors, "too many type parameters");
      continue;
    }
    DynAstStruct st_decl = (DynAstStruct){.span = compact_span(d),
                                          .name = ns,
                                          .packed = packed,
                                          .is_union = is_union,
                                          .nocopy = nocopy,
                                          .is_template = template_parameters != 0,
                                          .template_node = compact_reference(d),
                                          .type_param_count = template_parameters,
                                          .alignment = 0,
                                          .explicit_align = explicit_align,
                                          .is_public = is_public,
                                          .module_owner = ast_declaration_owner(ns, s)};
    for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) st_decl.type_defaults[k] = DYN_TYPE_INFER;
    a->structs[a->struct_count++] = st_decl;
  }
  return true;
}
void ast_compact_resolve_template_defaults(DynAstProgram *a, uint32_t id,
                                              bool enumeration, const DynSource *s,
                                              unsigned *errors) {
  bool resolved = enumeration ? a->enums[id].defaults_resolved : a->structs[id].defaults_resolved;
  bool resolving = enumeration ? a->enums[id].defaults_resolving : a->structs[id].defaults_resolving;
  if (resolved || resolving) return;
  if (enumeration) a->enums[id].defaults_resolving = true;
  else a->structs[id].defaults_resolving = true;

  CompactNode d = compact_node(enumeration ? a->enums[id].template_node : a->structs[id].template_node);
  uint32_t saved_count = a->scope_count;
  bool saved_declaring = a->declaring_generic;
  DynSpan saved_names[DYN_MAX_TYPE_PARAMS];
  DynType saved_types[DYN_MAX_TYPE_PARAMS];
  bool saved_explicit[DYN_MAX_TYPE_PARAMS];
  memcpy(saved_names, a->scope_names, sizeof(saved_names));
  memcpy(saved_types, a->scope_types, sizeof(saved_types));
  memcpy(saved_explicit, a->scope_explicit, sizeof(saved_explicit));

  a->scope_count = 0;
  a->declaring_generic = true;
  uint32_t param_index = 0;
  bool saw_default = false;
  for (CompactNode c = compact_first(d); !compact_null(c); c = compact_next(c)) {
    if (compact_kind(c) != EXP_TYPE_PARAMETER) continue;
    DynSpan pname = compact_span(c);
    DynType declared = ast_scope_type(a, pname, s, true);
    if (declared == DYN_TYPE_ERROR) continue;
    a->scope_explicit[declared - DYN_TYPE_PARAM_BASE] = true;
    CompactNode tp_meta = {0};
    CompactNode next = compact_next(c);
    if (!compact_null(next) && compact_kind(next) == EXP_META && ast_compact_flag(next, EXP_PRIMARY)) {
      tp_meta = next;
      c = next;
      next = compact_next(c);
    }
    if (!compact_null(next) && compact_kind(next) == EXP_TYPE_CONSTRAINT) {
      DynAstTypeConstraint tc;
      ast_compact_type_constraint(next, s, a, errors, &tc);
      if (enumeration) a->enums[id].type_constraints[param_index] = tc;
      else a->structs[id].type_constraints[param_index] = tc;
      c = next;
      next = compact_next(c);
    }
    if (compact_null(tp_meta) && !compact_null(next) &&
        compact_kind(next) == EXP_META && ast_compact_flag(next, EXP_PRIMARY)) {
      tp_meta = next;
      c = next;
      next = compact_next(c);
    }
    if (!compact_null(tp_meta) && compact_kind(tp_meta) == EXP_META) {
      uint32_t ms = 0, mc = 0;
      ast_compact_meta_list(tp_meta, s, a, errors, &ms, &mc);
      DynAstTypeConstraint *tc = enumeration ? &a->enums[id].type_constraints[param_index]
                                             : &a->structs[id].type_constraints[param_index];
      tc->attach_meta_start = ms;
      tc->attach_meta_count = mc;
      if (tc->span.end_byte == 0) tc->span = compact_span(tp_meta);
    }
    if (!compact_null(next) && compact_kind(next) == EXP_TYPE_DEFAULT) {
      saw_default = true;
      uint32_t cur_scope = a->scope_count;
      a->scope_count = param_index;
      a->type_param_error = NULL;
      DynType def_type = ast_compact_type(compact_first(next), s, a);
      a->scope_count = cur_scope;
      if (def_type == DYN_TYPE_ERROR && errors) {
        if (a->type_param_error)
          compact_report(compact_first(next), s, errors, a->type_param_error);
        else
          ast_compact_report_unknown_type(next, s, errors, "unknown default type argument");
      }
      if (enumeration) a->enums[id].type_defaults[param_index] = def_type;
      else a->structs[id].type_defaults[param_index] = def_type;
      c = next;
    } else if (saw_default && errors) {
      compact_report(c, s, errors, "type parameter without a default cannot follow one with a default");
    }
    ++param_index;
  }

  a->scope_count = saved_count;
  a->declaring_generic = saved_declaring;
  memcpy(a->scope_names, saved_names, sizeof(saved_names));
  memcpy(a->scope_types, saved_types, sizeof(saved_types));
  memcpy(a->scope_explicit, saved_explicit, sizeof(saved_explicit));
  if (enumeration) {
    a->enums[id].defaults_resolving = false;
    a->enums[id].defaults_resolved = true;
  } else {
    a->structs[id].defaults_resolving = false;
    a->structs[id].defaults_resolved = true;
  }
}
bool ast_compact_add_alias_names(const DynSource *s, DynAstProgram *a,
                            unsigned *errors) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    bool is_public = ast_compact_flag(wrapper, EXP_PUBLIC);
    CompactNode d = compact_first(wrapper);
    if ((compact_kind(d) != SRC_ALIAS))
      continue;
    CompactNode name = compact_child(d, 0), type = compact_child(d, 1);
    DynSpan ns = compact_span(name);
    if (ast_find_alias(a, ns, s) != UINT32_MAX ||
        ast_find_struct(a, ns, s) != UINT32_MAX) {
      compact_report(name, s, errors, "duplicate type declaration");
      continue;
    }
    if (!ast_reserve_alias(a)) {
      compact_report(d, s, errors, "out of memory");
      return false;
    }
    a->aliases[a->alias_count++] =
        (DynAstAlias){.name = ns,
                      .target = DYN_TYPE_ERROR,
                      .compact_type = compact_reference(type),
                      .is_public = is_public,
                      .module_owner = ast_declaration_owner(ns, s)};
  }
  uint32_t base_enums = (uint32_t)a->enum_count;
  uint32_t base_structs = (uint32_t)a->struct_count;
  for (uint32_t i = 0; i < base_enums; ++i)
    if (a->enums[i].is_template) ast_compact_resolve_template_defaults(a, i, true, s, errors);
  for (uint32_t i = 0; i < base_structs; ++i)
    if (a->structs[i].is_template) ast_compact_resolve_template_defaults(a, i, false, s, errors);
  /* Pre-create the all-defaults instance of any template whose every parameter
     has a default, so parallel body workers find it already interned. */
  for (uint32_t i = 0; i < base_enums; ++i)
    if (a->enums[i].is_template && a->enums[i].type_defaults[0] != DYN_TYPE_INFER) {
      DynType args[DYN_MAX_TYPE_PARAMS];
      for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) args[k] = DYN_TYPE_INFER;
      (void)ast_compact_fill_template_defaults(a, i, true, s, args);
    }
  for (uint32_t i = 0; i < base_structs; ++i)
    if (a->structs[i].is_template && a->structs[i].type_defaults[0] != DYN_TYPE_INFER) {
      DynType args[DYN_MAX_TYPE_PARAMS];
      for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) args[k] = DYN_TYPE_INFER;
      (void)ast_compact_fill_template_defaults(a, i, false, s, args);
    }
  for (uint32_t i = 0; i < a->alias_count; ++i)
    if (ast_resolve_alias(a, i, s) == DYN_TYPE_ERROR && !a->aliases[i].is_type_set)
      compact_report(a->aliases[i].name, s, errors, "invalid or cyclic type alias");
  /* Compact #meta(...) attached to transparent type aliases. */
  uint32_t ai = 0;
  for (uint32_t i = 0; i < a->compact_declaration_count && ai < a->alias_count; ++i) {
    CompactNode d = compact_first(compact_declaration(a, i));
    if (compact_kind(d) != SRC_ALIAS) continue;
    uint32_t alias_id = ai++;
    CompactNode third = compact_child(d, 2);
    if (!compact_null(third) && compact_kind(third) == EXP_META) {
      uint32_t ms = 0, mc = 0;
      ast_compact_meta_list(third, s, a, errors, &ms, &mc);
      a->aliases[alias_id].meta_start = ms;
      a->aliases[alias_id].meta_count = mc;
      if (mc > 0) a->has_meta_alias = true;
    }
  }
  return true;
}
bool ast_compact_add_struct_fields(const DynSource *s, DynAstProgram *a,
                              unsigned *errors) {
  uint32_t si = 0;
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode d = compact_first(compact_declaration(a, i));
    if ((compact_kind(d) != SRC_STRUCT))
      continue;
    if (si >= a->struct_count)
      break;
    uint32_t struct_id = si++;
    DynAstStruct *st = &a->structs[struct_id];
    st->field_start = (uint32_t)a->field_count;
    a->scope_count = 0;
    a->declaring_generic = st->is_template;
    for (CompactNode m = compact_child(d, 1); !compact_null(m); m = compact_next(m)) {
      if (compact_kind(m) == EXP_TYPE_PARAMETER) {
        DynSpan parameter = compact_span(m);
        DynType declared = ast_scope_type(a, parameter, s, true);
        if (declared == DYN_TYPE_ERROR)
          compact_report(m, s, errors, "duplicate or too many type parameters");
        else
          a->scope_explicit[declared - DYN_TYPE_PARAM_BASE] = true;
      } else if (compact_kind(m) == EXP_META && !ast_compact_flag(m, EXP_PRIMARY)) {
        uint32_t ms = 0, mc = 0;
        ast_compact_meta_list(m, s, a, errors, &ms, &mc);
        st = &a->structs[struct_id];
        st->meta_start = ms;
        st->meta_count = mc;
        continue;
      }
      if ((compact_kind(m) != SRC_STRUCT_MEMBER))
        continue;
      CompactNode tq = {0}, init = {0}, meta_node = {0};
      for (CompactNode c = compact_first(m); !compact_null(c); c = compact_next(c)) {
        uint16_t ck = compact_kind(c);
        /* The initializer is the one operand that is not the name, type, or #meta;
           a value identifier stays wrapped in primary. */
        if (ck == SRC_QUALIFIER)
          tq = c;
        else if (ck == EXP_META)
          meta_node = c;
        else if ((ck != EXP_NAME || ast_compact_flag(c, EXP_PRIMARY)))
          init = c;
      }
      a->type_param_error = NULL;
      CompactNode ftype_node = compact_null(tq) ? tq : compact_child(tq, 0);
      uint32_t field_source_alias = 0;
      if (a->has_meta_alias && !compact_null(ftype_node)) {
        CompactNode inner_ft = ftype_node;
        while (compact_kind(inner_ft) == EXP_TYPE) inner_ft = compact_first(inner_ft);
        uint16_t ifk = compact_kind(inner_ft);
        if (ifk == EXP_NAME || ifk == EXP_FIELD || ifk == EXP_FIELD_TYPE) {
          uint32_t aid = ast_find_alias(a, compact_span(inner_ft), s);
          if (aid != UINT32_MAX && a->aliases[aid].meta_count > 0)
            field_source_alias = aid + 1;
        }
      }
      DynType type = compact_null(tq)
                         ? DYN_TYPE_ERROR
                         : ast_compact_type(ftype_node, s, a);
      st = &a->structs[struct_id]; /* an instance may have moved the table */
      if (type == DYN_TYPE_ERROR) {
        if (a->type_param_error)
          compact_report(ftype_node, s, errors, a->type_param_error);
        else
          ast_compact_report_unknown_type(tq, s, errors, "unknown or unsupported struct field type");
      }
      uint32_t fmeta_start = 0, fmeta_count = 0;
      if (!compact_null(meta_node)) {
        ast_compact_meta_list(meta_node, s, a, errors, &fmeta_start, &fmeta_count);
        st = &a->structs[struct_id];
      }
      for (CompactNode c = compact_first(m); !compact_null(c); c = compact_next(c)) {
        if (compact_kind(c) != EXP_NAME || ast_compact_flag(c, EXP_PRIMARY))
          continue;
        DynSpan name = compact_span(c);
        bool duplicate = false;
        for (uint32_t q = 0; q < st->field_count; ++q)
          if (dyn_span_text_equal(name, a->fields[st->field_start + q].name, s))
            duplicate = true;
        if (duplicate) {
          compact_report(c, s, errors, "duplicate struct field");
          continue;
        }
        if (!ast_reserve_field(a)) {
          compact_report(c, s, errors, "out of memory");
          return false;
        }
        DynAstField field = {.name = name, .type = type, .default_value = DYN_NO_EXPR,
                             .meta_start = fmeta_start, .meta_count = fmeta_count,
                             .source_alias = field_source_alias};
        if (a->has_meta_alias && !compact_null(ftype_node))
          ast_compact_record_type_arg_aliases(ftype_node, s, a, 1, (uint32_t)a->field_count);
        if (!compact_null(init)) {
          if (st->is_union) {
            compact_report(init, s, errors, "union fields cannot have default values");
          } else {
            field.has_default = true;
            field.default_value = ast_compact_expr(init, s, a, errors);
            st = &a->structs[struct_id];
          }
        }
        a->fields[a->field_count++] = field;
        ++st->field_count;
      }
    }
    if (a->file_meta_count) {
      st = &a->structs[struct_id];
      uint32_t ms = st->meta_start, mc = st->meta_count;
      ast_compact_attach_file_metas(s, a, st->span, &ms, &mc);
      st = &a->structs[struct_id];
      st->meta_start = ms;
      st->meta_count = mc;
    }
    a->scope_count = 0;
    a->declaring_generic = false;
  }
  return true;
}
static void ast_compact_attach_file_metas(const DynSource *s, DynAstProgram *a, DynSpan decl_span,
                                          uint32_t *meta_start, uint32_t *meta_count) {
  if (!a->file_meta_count) return;
  size_t mi = s->map_count ? dyn_source_map_index(s, decl_span.start_byte) : 0;
  uint32_t match_count = 0, single_idx = 0;
  for (size_t k = 0; k < a->file_meta_count; ++k) {
    if (a->file_metas[k].map_idx == mi) {
      single_idx = (uint32_t)k;
      ++match_count;
    }
  }
  if (!match_count) return;
  if (*meta_count == 0 && match_count == 1) {
    *meta_start = a->file_metas[single_idx].start;
    *meta_count = a->file_metas[single_idx].count;
    return;
  }
  DynAstMeta merged[32];
  uint32_t mcount = 0;
  for (uint32_t j = 0; j < *meta_count && mcount < 32; ++j)
    merged[mcount++] = a->metas[*meta_start + j];
  for (size_t k = 0; k < a->file_meta_count; ++k) {
    if (a->file_metas[k].map_idx != mi) continue;
    uint32_t fms = a->file_metas[k].start, fmc = a->file_metas[k].count;
    for (uint32_t j = 0; j < fmc && mcount < 32; ++j) {
      DynAstMeta fm = a->metas[fms + j];
      bool dup = false;
      if (fm.bare_tag && fm.value != DYN_NO_EXPR && fm.value < a->expression_count) {
        DynType ft = a->expressions[fm.value].type;
        for (uint32_t p = 0; p < mcount; ++p) {
          if (merged[p].bare_tag && merged[p].value != DYN_NO_EXPR &&
              merged[p].value < a->expression_count && a->expressions[merged[p].value].type == ft) {
            dup = true;
            break;
          }
        }
      }
      if (!dup) merged[mcount++] = fm;
    }
  }
  uint32_t new_start = (uint32_t)a->meta_count;
  for (uint32_t j = 0; j < mcount; ++j) {
    if (!ast_reserve_meta(a)) break;
    a->metas[a->meta_count++] = merged[j];
  }
  *meta_start = new_start;
  *meta_count = (uint32_t)a->meta_count - new_start;
}
bool ast_compact_collect_file_metas(const DynSource *s, DynAstProgram *a, unsigned *errors) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    if (compact_kind(wrapper) != EXP_META) continue;
    uint32_t ms = 0, mc = 0;
    ast_compact_meta_list(wrapper, s, a, errors, &ms, &mc);
    if (!mc) continue;
    if (a->file_meta_count == a->file_meta_capacity) {
      size_t nc = a->file_meta_capacity ? a->file_meta_capacity * 2 : 8;
      void *p = realloc(a->file_metas, nc * sizeof(*a->file_metas));
      if (!p) { a->allocation_failed = true; return false; }
      a->file_metas = p;
      a->file_meta_capacity = nc;
    }
    DynSpan sp = compact_span(wrapper);
    size_t mi = s->map_count ? dyn_source_map_index(s, sp.start_byte) : 0;
    a->file_metas[a->file_meta_count++] = (struct DynAstFileMeta){.map_idx = mi, .start = ms, .count = mc};
  }
  return true;
}
static bool dyn_type_tag_signed(DynType t) {
  return t == DYN_TYPE_I8 || t == DYN_TYPE_I16 || t == DYN_TYPE_I32 ||
         t == DYN_TYPE_I64 || t == DYN_TYPE_ISIZE;
}
bool ast_compact_add_enum_variants(const DynSource *s, DynAstProgram *a,
                              unsigned *errors) {
  uint32_t ei = 0;
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode d = compact_first(compact_declaration(a, i));
    if ((compact_kind(d) != SRC_ENUM))
      continue;
    uint32_t enum_id = ei++;
    DynAstEnum *en = &a->enums[enum_id];
    DynAstVariant local_variants[32];
    DynAstVariant *vbuf = local_variants;
    uint32_t vcap = 32, vcount = 0;
    bool saw_name = false;
    a->scope_count = 0;
    a->declaring_generic = en->is_template;
    for (CompactNode c = compact_child(d, 0); !compact_null(c); c = compact_next(c)) {
      uint16_t k = compact_kind(c);
      if (!saw_name && !(k != EXP_PRIMITIVE)) {
        en->tag_type = ast_compact_type(c, s, a);
        en = &a->enums[enum_id];
        continue;
      }
      if (!saw_name && !(k != EXP_NAME)) {
        saw_name = true;
        continue;
      }
      if (k == EXP_TYPE_PARAMETER) {
        DynSpan parameter = compact_span(c);
        DynType declared = ast_scope_type(a, parameter, s, true);
        if (declared == DYN_TYPE_ERROR)
          compact_report(c, s, errors, "duplicate or too many type parameters");
        else
          a->scope_explicit[declared - DYN_TYPE_PARAM_BASE] = true;
        continue;
      }
      if (k == EXP_META && !ast_compact_flag(c, EXP_PRIMARY)) {
        uint32_t ms = 0, mc = 0;
        ast_compact_meta_list(c, s, a, errors, &ms, &mc);
        en = &a->enums[enum_id];
        en->meta_start = ms;
        en->meta_count = mc;
        continue;
      }
      if ((k != SRC_ENUM_MEMBER))
        continue;
      CompactNode name = compact_child(c, 0);
      bool duplicate = false;
      for (uint32_t q = 0; q < vcount; ++q)
        if (dyn_span_text_equal(compact_span(name), vbuf[q].name, s))
          duplicate = true;
      if (duplicate) {
        compact_report(name, s, errors, "duplicate enum variant");
        continue;
      }
      DynType payload = DYN_TYPE_VOID;
      /* Tags count up from the previous variant; Name = value sets one. */
      uint64_t value = vcount ? vbuf[vcount - 1].tag + 1 : 0;
      for (CompactNode part = compact_child(c, 1); !compact_null(part); part = compact_next(part)) {
        if (compact_kind(part) != SRC_QUALIFIER) {
          uint64_t explicit_value = 0;
          unsigned remaining = 4096;
          CompactNode operand = compact_unwrap(part);
          bool negative = compact_kind(operand) == EXP_PREFIX &&
                          s->text[compact_span(operand).start_byte] == '-';
          if (negative) operand = compact_child(operand, 0);
          if (!ast_compact_extent(operand, s, a, &explicit_value, 0, &remaining)) {
            compact_report(part, s, errors, "an enum value must be a constant integer");
            continue;
          }
          if (negative && !dyn_type_tag_signed(en->tag_type)) {
            compact_report(part, s, errors, "a negative enum value needs a signed tag type, such as enum(i32)");
            continue;
          }
          uint64_t tag = negative ? (uint64_t)0 - explicit_value : explicit_value;
          if (!vcount && tag != 0)
            compact_report(part, s, errors, "the first enum variant must be 0, so zeroed storage is valid");
          else if (vcount && (dyn_type_tag_signed(en->tag_type)
                                  ? (int64_t)tag <= (int64_t)(value - 1)
                                  : tag < value))
            compact_report(part, s, errors, "enum values must increase in declaration order");
          value = tag;
          en->explicit_tags = true;
          continue;
        }
        payload = ast_compact_type(compact_child(part, 0), s, a);
        en = &a->enums[enum_id]; /* an instance may have moved the table */
      }
      if (vcount == vcap) {
        uint32_t next_cap = vcap * 2;
        DynAstVariant *grown = malloc(next_cap * sizeof(*grown));
        if (!grown) {
          if (vbuf != local_variants) free(vbuf);
          a->allocation_failed = true;
          compact_report(c, s, errors, "out of memory");
          return false;
        }
        memcpy(grown, vbuf, vcount * sizeof(*grown));
        if (vbuf != local_variants) free(vbuf);
        vbuf = grown;
        vcap = next_cap;
      }
      vbuf[vcount++] = (DynAstVariant){compact_span(name), payload, value};
      if (payload != DYN_TYPE_VOID)
        en->has_payload = true;
    }
    en = &a->enums[enum_id];
    en->variant_start = (uint32_t)a->variant_count;
    for (uint32_t q = 0; q < vcount; ++q) {
      if (!ast_reserve_variant(a)) {
        if (vbuf != local_variants) free(vbuf);
        compact_report(d, s, errors, "out of memory");
        return false;
      }
      a->variants[a->variant_count++] = vbuf[q];
    }
    en->variant_count = vcount;
    if (vbuf != local_variants) free(vbuf);
    if (a->file_meta_count) {
      en = &a->enums[enum_id];
      uint32_t ms = en->meta_start, mc = en->meta_count;
      ast_compact_attach_file_metas(s, a, en->span, &ms, &mc);
      en = &a->enums[enum_id];
      en->meta_start = ms;
      en->meta_count = mc;
    }
    a->scope_count = 0;
    a->declaring_generic = false;
    if (!en->variant_count)
      compact_report(d, s, errors, "enum requires at least one variant");
    unsigned width =
        en->tag_type == DYN_TYPE_I8 || en->tag_type == DYN_TYPE_U8     ? 8
        : en->tag_type == DYN_TYPE_I16 || en->tag_type == DYN_TYPE_U16 ? 16
        : en->tag_type == DYN_TYPE_I32 || en->tag_type == DYN_TYPE_U32 ? 32
                                                                       : 64;
    if (en->tag_type < DYN_TYPE_I8 || en->tag_type > DYN_TYPE_USIZE)
      compact_report(en->name, s, errors, "enum tag type must be integer");
    else if (width < 64 && en->variant_count >
             (UINT64_C(1) << (dyn_type_tag_signed(en->tag_type) ? width - 1 : width)))
      compact_report(en->name, s, errors,
                 "enum has too many variants for tag type");
    else if (en->explicit_tags && en->has_payload)
      compact_report(en->name, s, errors, "an enum with payloads cannot set variant values");
    else if (en->explicit_tags && width < 64)
      for (uint32_t v = 0; v < en->variant_count; ++v) {
        uint64_t tag = a->variants[en->variant_start + v].tag;
        bool fits = dyn_type_tag_signed(en->tag_type)
                        ? (int64_t)tag >= -(INT64_C(1) << (width - 1)) &&
                              (int64_t)tag < (INT64_C(1) << (width - 1))
                        : tag < (UINT64_C(1) << width);
        if (!fits) {
          compact_report(en->name, s, errors, "an enum value does not fit the tag type");
          break;
        }
      }
  }
  return true;
}
/* Large global initializers lowered ahead on worker threads (see
   global_runs_start), merged where the loop below reaches them. */
typedef struct GlobalRuns GlobalRuns;
static void global_runs_start(GlobalRuns **runs, const DynSource *s, DynAstProgram *a);
static DynExprId global_initializer(GlobalRuns *runs, CompactNode init, const DynSource *s, DynAstProgram *a,
                                    unsigned *errors);
static void global_runs_free(GlobalRuns *runs);
static bool compact_add_globals_with(const DynSource *s, DynAstProgram *a, unsigned *errors, DynNameIndex *globals,
                                     GlobalRuns *runs);
bool ast_compact_add_globals(const DynSource *s, DynAstProgram *a,
                        unsigned *errors, DynNameIndex *globals) {
  GlobalRuns *runs = NULL;
  global_runs_start(&runs, s, a);
  bool ok = compact_add_globals_with(s, a, errors, globals, runs);
  global_runs_free(runs);
  return ok;
}
#ifndef _WIN32
/* The parts of declaration wrapper that make a global: false when it is
   none. */
static bool compact_global_parts(CompactNode wrapper, CompactNode *v, CompactNode *tq, CompactNode *init,
                                 bool *foreign, bool *is_const) {
  CompactNode d = compact_first(wrapper);
  *foreign = !(compact_kind(d) != SRC_EXTERN_VARIABLE);
  *is_const = !(compact_kind(d) != SRC_CONST);
  *v = *is_const ? compact_child(d, 0) : d;
  *tq = *init = (CompactNode){0};
  if ((compact_kind(*v) != SRC_VARIABLE) && !*foreign) return false;
  if (*foreign) return true;
  for (CompactNode c = compact_child(*v, 1); !compact_null(c); c = compact_next(c)) {
    uint16_t ck = compact_kind(c);
    if (ck == SRC_QUALIFIER || ck == EXP_TYPE)
      *tq = c;
    else if ((ck != EXP_NAME || ast_compact_flag(c, EXP_PRIMARY)))
      *init = c;
  }
  return true;
}
#endif
static bool compact_add_globals_with(const DynSource *s, DynAstProgram *a, unsigned *errors, DynNameIndex *globals,
                                     GlobalRuns *runs) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    bool is_public = ast_compact_flag(wrapper, EXP_PUBLIC);
    CompactNode d = compact_first(wrapper);
    bool foreign = !(compact_kind(d) != SRC_EXTERN_VARIABLE);
    bool is_const = !(compact_kind(d) != SRC_CONST);
    CompactNode v = is_const ? compact_child(d, 0) : d;
    if ((compact_kind(v) != SRC_VARIABLE) && !foreign)
      continue;
    CompactNode name = foreign ? compact_field(v, EXP_ROLE_NAME)
                          : compact_child(v, 0),
           tq = {0}, init = {0};
    DynSpan ns = compact_span(name);
    if (ast_report_reserved_name(ns, s, errors)) continue;
    if (ast_find_global(globals, a, ns, s) != UINT32_MAX ||
        ast_find_struct(a, ns, s) != UINT32_MAX) {
      compact_report(name, s, errors, "duplicate declaration name");
      continue;
    }
    for (CompactNode c = compact_child(v, 1); !compact_null(c); c = compact_next(c)) {
      uint16_t ck = compact_kind(c);
      if (ck == SRC_QUALIFIER || ck == EXP_TYPE)
        tq = c;
      else if ((ck != EXP_NAME || ast_compact_flag(c, EXP_PRIMARY)))
        init = c;
    }
    CompactNode written_type = compact_null(tq)
                                   ? (CompactNode){0}
                                   : (!(compact_kind(tq) != SRC_QUALIFIER) ? compact_child(tq, 0) : tq);
    bool type_reported = false;
    a->type_param_error = NULL;
    DynType type = compact_null(tq)
                       ? DYN_TYPE_INFER
                       : ast_compact_type_for_init(written_type, init, !foreign && !compact_null(init),
                                               s, a, errors, &type_reported);
    if (type == DYN_TYPE_ERROR && !type_reported) {
      if (a->type_param_error)
        compact_report(written_type, s, errors, a->type_param_error);
      else
        ast_compact_report_unknown_type(written_type, s, errors, "unknown type in global declaration");
    }
    if (!is_const && !compact_null(init) && compact_kind(compact_unwrap(init)) == EXP_ARRAY &&
        compact_count(compact_unwrap(init)) == 0)
      compact_report(init, s, errors,
                     "a declaration without an initializer is already zero; drop '= []'");
    if (!ast_reserve_global(a)) {
      compact_report(v, s, errors, "out of memory");
      return false;
    }
    CompactNode link_name =
        foreign ? compact_field(v, EXP_ROLE_LINK_NAME) : (CompactNode){0};
    DynSpan link = compact_null(link_name)
                       ? ns
                       : (DynSpan){compact_span(link_name).start_byte + 1,
                                   compact_span(link_name).end_byte - 1};
    uint32_t explicit_align = compact_decl_align(wrapper, s, a, errors);
    a->globals[a->global_count++] = (DynAstGlobal){
        .name = ns,
        .link_name = link,
        .type = type,
        .initializer = foreign || compact_null(init) ? DYN_NO_EXPR
                                             : global_initializer(runs, init, s, a, errors),
        .is_const = is_const,
        .foreign = foreign,
        .is_public = is_public,
        .is_thread_local = !foreign && !is_const && ast_compact_flag(v, EXP_THREAD_LOCAL),
        .module_owner = ast_declaration_owner(ns, s),
        .explicit_align = explicit_align};
  }
  return true;
}
bool ast_compact_add_asserts(const DynSource *s, DynAstProgram *a, unsigned *errors) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    if (compact_kind(wrapper) == SRC_FILE_DIRECTIVE) {
      for (CompactNode item = compact_first(wrapper); !compact_null(item); item = compact_next(item)) {
        uint16_t ik = compact_kind(item);
        if (ik == SRC_LINK) {
          DynSpan sp = compact_span(item);
          if (!dyn_source_span_is_raw(s, sp.start_byte, sp.end_byte))
            compact_report(item, s, errors, "#file(link(...)) requires #file(raw) at the top of this file");
        } else if (ik == SRC_NO_RACE_CHECK) {
          DynSpan sp = compact_span(item);
          if (!dyn_source_span_is_raw(s, sp.start_byte, sp.end_byte))
            compact_report(item, s, errors, "#file(no_race_check) requires #file(raw) at the top of this file");
        }
      }
      continue;
    }
    if (compact_kind(wrapper) == EXP_META) continue;
    CompactNode d = compact_first(wrapper);
    if ((compact_kind(d) != SRC_ASSERT))
      continue;
    if (a->assert_count == a->assert_capacity) {
      size_t c = a->assert_capacity ? a->assert_capacity * 2 : 8;
      void *p = realloc(a->asserts, c * sizeof(*a->asserts));
      if (!p) {
        a->allocation_failed = true;
        compact_report(d, s, errors, "out of memory");
        return false;
      }
      a->asserts = p;
      a->assert_capacity = c;
    }
    CompactNode message = compact_child(d, 1);
    a->asserts[a->assert_count++] = (DynAstAssert){
        .span = compact_span(d),
        .message = compact_null(message)
                       ? (DynSpan){0}
                       : (DynSpan){compact_span(message).start_byte + 1,
                                   compact_span(message).end_byte - 1},
        .condition = ast_compact_expr(compact_child(d, 0), s, a, errors)};
  }
  return true;
}
/* Generic functions declare type parameters in `<T, ...>` after their name. */
static bool compact_has_type_parameter(CompactNode n, const DynSource *s) {
  (void)s;
  for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c)) {
    if (compact_kind(c) == EXP_TYPE_PARAMETER) return true;
  }
  return false;
}
static bool compact_add_generic(const DynSource *s, DynAstProgram *a, unsigned *errors,
                        CompactNode d, DynSpan ns, bool is_public, uint32_t explicit_align) {
  size_t parameter_capacity = 0;
  for (CompactNode c = compact_first(d); !compact_null(c); c = compact_next(c))
    if (compact_kind(c) == SRC_FN_PARAM) parameter_capacity += compact_count(c);
  if (!ast_reserve_generic(a, parameter_capacity)) {
    compact_report(d, s, errors, "out of memory");
    return false;
  }
  DynAstGeneric g = {.compact_node = compact_reference(d), .function = (uint32_t)a->function_count,
                     .param_start = (uint32_t)a->generic_param_count,
                     .return_pattern = DYN_TYPE_VOID};
  for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) g.type_defaults[k] = DYN_TYPE_INFER;
  a->scope_count = 0;
  a->declaring_generic = true;
  bool ok = true;
  for (CompactNode c = compact_child(d, 0); !compact_null(c); c = compact_next(c)) {
    uint16_t kind = compact_kind(c);
    if (kind == EXP_TYPE_PARAMETER) {
      DynSpan name = compact_span(c);
      DynType param = ast_scope_type(a, name, s, true);
      if (param == DYN_TYPE_ERROR) {
        compact_report(c, s, errors, "duplicate or too many type parameters");
        ok = false;
      } else {
        uint32_t pidx = param - DYN_TYPE_PARAM_BASE;
        a->scope_explicit[pidx] = true;
        CompactNode tp_meta = {0};
        CompactNode next = compact_next(c);
        if (!compact_null(next) && compact_kind(next) == EXP_META && ast_compact_flag(next, EXP_PRIMARY)) {
          tp_meta = next;
          c = next;
          next = compact_next(c);
        }
        if (!compact_null(next) && compact_kind(next) == EXP_TYPE_CONSTRAINT) {
          ast_compact_type_constraint(next, s, a, errors, &g.type_constraints[pidx]);
          c = next;
          next = compact_next(c);
        }
        if (compact_null(tp_meta) && !compact_null(next) &&
            compact_kind(next) == EXP_META && ast_compact_flag(next, EXP_PRIMARY)) {
          tp_meta = next;
          c = next;
          next = compact_next(c);
        }
        if (!compact_null(tp_meta) && compact_kind(tp_meta) == EXP_META) {
          uint32_t ms = 0, mc = 0;
          ast_compact_meta_list(tp_meta, s, a, errors, &ms, &mc);
          g.type_constraints[pidx].attach_meta_start = ms;
          g.type_constraints[pidx].attach_meta_count = mc;
          if (g.type_constraints[pidx].span.end_byte == 0)
            g.type_constraints[pidx].span = compact_span(tp_meta);
        }
        if (!compact_null(next) && compact_kind(next) == EXP_TYPE_DEFAULT) {
          uint32_t cur_scope = a->scope_count;
          a->scope_count = pidx;
          a->type_param_error = NULL;
          DynType def_type = ast_compact_type(compact_first(next), s, a);
          a->scope_count = cur_scope;
          if (def_type == DYN_TYPE_ERROR) {
            if (a->type_param_error)
              compact_report(compact_first(next), s, errors, a->type_param_error);
            else
              ast_compact_report_unknown_type(next, s, errors, "unknown default type argument");
            ok = false;
          } else {
            g.type_defaults[pidx] = def_type;
          }
          c = next;
        }
      }
    } else if (!(kind != SRC_VARIADIC_PARAM)) {
      CompactNode written_type = compact_field(c, EXP_ROLE_TYPE);
      a->type_param_error = NULL;
      DynType type = ast_compact_type(written_type, s, a);
      if (type == DYN_TYPE_ERROR) {
        if (a->type_param_error)
          compact_report(written_type, s, errors, a->type_param_error);
        else
          ast_compact_report_unknown_type(written_type, s, errors, "unknown type in parameter");
        ok = false;
      } else if (type == DYN_TYPE_VOID) {
        compact_report(written_type, s, errors, "parameter requires a non-void type");
        ok = false;
      }
      g.variadic = true;
      g.variadic_name = compact_span(compact_field(c, EXP_ROLE_NAME));
      g.variadic_pattern = type;
    } else if (!(kind != SRC_FN_PARAM)) {
      CompactNode qualifier = {0}, meta_node = {0};
      for (CompactNode q = compact_child(c, 0); !compact_null(q); q = compact_next(q)) {
        uint16_t qk = compact_kind(q);
        if (qk == SRC_QUALIFIER) qualifier = q;
        else if (qk == EXP_META) meta_node = q;
      }
      CompactNode written_type = compact_null(qualifier) ? qualifier : compact_child(qualifier, 0);
      uint32_t param_source_alias = 0;
      if (a->has_meta_alias && !compact_null(written_type)) {
        CompactNode inner_pt = written_type;
        while (compact_kind(inner_pt) == EXP_TYPE) inner_pt = compact_first(inner_pt);
        uint16_t ipk = compact_kind(inner_pt);
        if (ipk == EXP_NAME || ipk == EXP_FIELD || ipk == EXP_FIELD_TYPE) {
          uint32_t aid = ast_find_alias(a, compact_span(inner_pt), s);
          if (aid != UINT32_MAX && a->aliases[aid].meta_count > 0)
            param_source_alias = aid + 1;
        }
      }
      a->type_param_error = NULL;
      DynType type = compact_null(qualifier) ? DYN_TYPE_ERROR : ast_compact_type(written_type, s, a);
      if (type == DYN_TYPE_ERROR) {
        if (a->type_param_error)
          compact_report(written_type, s, errors, a->type_param_error);
        else
          ast_compact_report_unknown_type(written_type, s, errors, "unknown type in parameter");
        ok = false;
      }
      uint32_t pmeta_start = 0, pmeta_count = 0;
      if (!compact_null(meta_node))
        ast_compact_meta_list(meta_node, s, a, errors, &pmeta_start, &pmeta_count);
      for (CompactNode q = compact_child(c, 0); !compact_null(q); q = compact_next(q)) {
        if ((compact_kind(q) != EXP_NAME))
          continue;
        a->generic_params[a->generic_param_count++] =
            (DynAstGenericParam){.name = compact_span(q), .pattern = type,
                                 .meta_start = pmeta_start, .meta_count = pmeta_count,
                                 .source_alias = param_source_alias};
        ++g.param_count;
      }
    } else if (!(kind != EXP_TYPE)) {
      if (a->has_meta_alias) {
        CompactNode inner_rt = c;
        while (compact_kind(inner_rt) == EXP_TYPE) inner_rt = compact_first(inner_rt);
        uint16_t irk = compact_kind(inner_rt);
        if (irk == EXP_NAME || irk == EXP_FIELD || irk == EXP_FIELD_TYPE) {
          uint32_t aid = ast_find_alias(a, compact_span(inner_rt), s);
          if (aid != UINT32_MAX && a->aliases[aid].meta_count > 0)
            g.return_alias = aid + 1;
        }
      }
      a->type_param_error = NULL;
      g.return_pattern = ast_compact_type(c, s, a);
      if (g.return_pattern == DYN_TYPE_ERROR) {
        if (a->type_param_error)
          compact_report(c, s, errors, a->type_param_error);
        else
          ast_compact_report_unknown_type(c, s, errors, "unknown type in return signature");
        ok = false;
      }
    } else if (kind == EXP_META && !ast_compact_flag(c, EXP_PRIMARY)) {
      uint32_t fms = 0, fmc = 0;
      ast_compact_meta_list(c, s, a, errors, &fms, &fmc);
      g.meta_start = fms;
      g.meta_count = fmc;
    } else if (kind == SRC_REGION_CLAUSE) {
      /* recorded below on the template DynAstFn */
    }
  }
  bool g_in_region = false;
  DynSpan g_region_name = {0};
  for (CompactNode c = compact_child(d, 0); !compact_null(c); c = compact_next(c)) {
    if (compact_kind(c) == SRC_REGION_CLAUSE) {
      g_in_region = true;
      CompactNode rn = compact_first(c);
      if (!compact_null(rn)) g_region_name = compact_span(rn);
    }
  }
  g.type_param_count = a->scope_count;
  memcpy(g.type_names, a->scope_names, sizeof(g.type_names));
  a->scope_count = 0;
  a->declaring_generic = false;
  if (!ok)
    g.param_count = 0;
  if (a->file_meta_count)
    ast_compact_attach_file_metas(s, a, compact_span(d), &g.meta_start, &g.meta_count);
  a->generics[a->generic_count] = g;
  DynAstFn gfn = (DynAstFn){
      .span = compact_span(d), .name = ns, .link_name = ns,
      .in_region = g_in_region, .region_name = g_region_name, .region_local_id = UINT32_MAX,
      .return_type = DYN_TYPE_VOID, .param_start = (uint32_t)a->param_count,
      .is_public = is_public, .interface_only = true, .is_generic = true,
      .generic = (uint32_t)a->generic_count++,
      .module_owner = ast_declaration_owner(ns, s),
      .explicit_align = explicit_align,
      .meta_start = g.meta_start, .meta_count = g.meta_count,
      .return_alias = g.return_alias};
  a->functions[a->function_count++] = gfn;
  return ok;
}
bool ast_compact_add_function_signatures(const DynSource *s,
                                    DynAstProgram *a, unsigned *errors, DynNameIndex *index,
                                    DynNameIndex *globals) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    bool is_public = ast_compact_flag(wrapper, EXP_PUBLIC);
    CompactNode d = compact_first(wrapper);
    bool foreign = !(compact_kind(d) != SRC_EXTERN_FN);
    if ((compact_kind(d) != SRC_FN) && !foreign)
      continue;
    CompactNode name = compact_field(d, EXP_ROLE_NAME);
    DynSpan ns = compact_span(name);
    if (ast_report_reserved_name(ns, s, errors)) continue;
    if (ast_find_function(index, a, ns, s) != UINT32_MAX ||
        ast_find_struct(a, ns, s) != UINT32_MAX ||
        ast_find_global(globals, a, ns, s) != UINT32_MAX) {
      compact_report(name, s, errors, "duplicate declaration name");
      continue;
    }
    if (!ast_reserve_function(a)) {
      compact_report(d, s, errors, "out of memory");
      return false;
    }
    uint32_t explicit_align = compact_decl_align(wrapper, s, a, errors);
    if (!foreign && compact_has_type_parameter(d, s)) {
      /* A bad generic signature is already reported and declared with no
         parameters; keep declaring the rest so their bodies check normally. */
      (void)compact_add_generic(s, a, errors, d, ns, is_public, explicit_align);
      continue;
    }
    DynAstFn fn = {.span = compact_span(d),
                   .name = ns,
                   .return_type = DYN_TYPE_VOID,
                   .param_start = (uint32_t)a->param_count,
                   .foreign = foreign,
                   .is_public = is_public,
                   .module_owner = ast_declaration_owner(ns, s),
                   .explicit_align = explicit_align};
    CompactNode link_name = compact_field(d, EXP_ROLE_LINK_NAME);
    fn.link_name = compact_null(link_name)
                       ? ns
                       : (DynSpan){compact_span(link_name).start_byte + 1,
                                   compact_span(link_name).end_byte - 1};
    if (foreign) {
      size_t ln = fn.link_name.end_byte - fn.link_name.start_byte;
      const char *lp = s->text + fn.link_name.start_byte;
      if ((ln == 14 && !memcmp(lp, "pthread_create", 14)) ||
          (ln == 11 && !memcmp(lp, "thrd_create", 11)) ||
          (ln == 12 && !memcmp(lp, "CreateThread", 12)) ||
          (ln == 14 && !memcmp(lp, "_beginthreadex", 14)) ||
          (ln == 16 && !memcmp(lp, "bsdthread_create", 16)) ||
          (ln == 16 && !memcmp(lp, "dyn_thread_spawn", 16)) ||
          (ln == 20 && !memcmp(lp, "dyn_win_thread_spawn", 20)))
        a->has_os_thread_fn = true;
    }
    fn.exported = ast_compact_flag(d, EXP_EXPORT);
    fn.is_main = !foreign && ns.end_byte - ns.start_byte == 4 &&
                 !memcmp(s->text + ns.start_byte, "main", 4);
    if (fn.is_main && is_public) {
      /* main is the program's entry, never an export: one spelling. */
      size_t at = compact_span(d).start_byte, from = at;
      while (from && (s->text[from - 1] == ' ' || s->text[from - 1] == '\t')) --from;
      if (from >= 3 && !memcmp(s->text + from - 3, "pub", 3)) {
        from -= 3;
        dyn_diagnostic_fix(s, from, from, at, "", true);
        dyn_diagnostic_source("error", s, from, at, "main is never pub: write fn main()");
        ++*errors;
      } else
        compact_report(d, s, errors, "main is never pub: write fn main()");
    }
    for (CompactNode c = compact_child(d, 0); !compact_null(c); c = compact_next(c)) {
      if (!(compact_kind(c) != SRC_FN_PARAM)) {
        CompactNode tq = {0}, meta_node = {0};
        for (CompactNode q = compact_child(c, 0); !compact_null(q); q = compact_next(q)) {
          uint16_t qk = compact_kind(q);
          if (qk == SRC_QUALIFIER) tq = q;
          else if (qk == EXP_META) meta_node = q;
        }
        uint32_t param_source_alias = 0;
        if (a->has_meta_alias && !compact_null(tq)) {
          CompactNode inner_pt = compact_child(tq, 0);
          while (compact_kind(inner_pt) == EXP_TYPE) inner_pt = compact_first(inner_pt);
          uint16_t ipk = compact_kind(inner_pt);
          if (ipk == EXP_NAME || ipk == EXP_FIELD || ipk == EXP_FIELD_TYPE) {
            uint32_t aid = ast_find_alias(a, compact_span(inner_pt), s);
            if (aid != UINT32_MAX && a->aliases[aid].meta_count > 0)
              param_source_alias = aid + 1;
          }
        }
        a->type_param_error = NULL;
        DynType type = compact_null(tq)
                           ? DYN_TYPE_ERROR
                           : ast_compact_type(compact_child(tq, 0), s, a);
        if (type == DYN_TYPE_ERROR) {
          if (a->type_param_error)
            compact_report(compact_null(tq) ? c : compact_child(tq, 0), s, errors, a->type_param_error);
          else
            ast_compact_report_unknown_type(compact_null(tq) ? c : compact_child(tq, 0), s, errors,
                                        "unknown type in parameter");
        } else if (type == DYN_TYPE_VOID)
          compact_report(tq, s, errors, "parameter requires a non-void type");
        uint32_t pmeta_start = 0, pmeta_count = 0;
        if (!compact_null(meta_node))
          ast_compact_meta_list(meta_node, s, a, errors, &pmeta_start, &pmeta_count);
        for (CompactNode q = compact_child(c, 0); !compact_null(q); q = compact_next(q)) {
          if ((compact_kind(q) != EXP_NAME))
            continue;
          if (!ast_reserve_param(a)) {
            compact_report(q, s, errors, "out of memory");
            return false;
          }
          if (a->has_meta_alias && !compact_null(tq))
            ast_compact_record_type_arg_aliases(compact_child(tq, 0), s, a, 0, (uint32_t)a->param_count);
          a->params[a->param_count++] = (DynAstParam){
              .name = compact_span(q), .type = type, .local_id = UINT32_MAX,
              .meta_start = pmeta_start, .meta_count = pmeta_count,
              .source_alias = param_source_alias};
          ++fn.param_count;
        }
      } else if (!(compact_kind(c) != SRC_VARIADIC_PARAM)) {
        fn.variadic = true;
        fn.variadic_name = compact_span(compact_field(c, EXP_ROLE_NAME));
        fn.variadic_type = ast_intern_slice(
            a, ast_compact_type(compact_field(c, EXP_ROLE_TYPE), s, a),
            true);
      } else if (!(compact_kind(c) != SRC_VARIADIC))
        fn.variadic = true;
      else if (!(compact_kind(c) != EXP_TYPE)) {
        if (a->has_meta_alias) {
          CompactNode inner_rt = c;
          while (compact_kind(inner_rt) == EXP_TYPE) inner_rt = compact_first(inner_rt);
          uint16_t irk = compact_kind(inner_rt);
          if (irk == EXP_NAME || irk == EXP_FIELD || irk == EXP_FIELD_TYPE) {
            uint32_t aid = ast_find_alias(a, compact_span(inner_rt), s);
            if (aid != UINT32_MAX && a->aliases[aid].meta_count > 0)
              fn.return_alias = aid + 1;
          }
          ast_compact_record_type_arg_aliases(c, s, a, 2, (uint32_t)a->function_count);
        }
        a->type_param_error = NULL;
        fn.return_type = ast_compact_type(c, s, a);
        if (fn.return_type == DYN_TYPE_ERROR) {
          if (a->type_param_error)
            compact_report(c, s, errors, a->type_param_error);
          else
            ast_compact_report_unknown_type(c, s, errors, "unknown type in return signature");
        }
      } else if (compact_kind(c) == EXP_META && !ast_compact_flag(c, EXP_PRIMARY)) {
        uint32_t fms = 0, fmc = 0;
        ast_compact_meta_list(c, s, a, errors, &fms, &fmc);
        fn.meta_start = fms;
        fn.meta_count = fmc;
      } else if (compact_kind(c) == SRC_REGION_CLAUSE) {
        fn.in_region = true;
        CompactNode rn = compact_first(c);
        if (!compact_null(rn)) fn.region_name = compact_span(rn);
      }
    }
    if (a->file_meta_count)
      ast_compact_attach_file_metas(s, a, fn.span, &fn.meta_start, &fn.meta_count);
    fn.region_local_id = UINT32_MAX;
    a->functions[a->function_count++] = fn;
  }
  return true;
}
uint32_t ast_compact_register_fn_literal(CompactNode node, const DynSource *s, DynAstProgram *a,
                                         unsigned *errors, uint32_t enclosing_fn_plus1,
                                         CompactNode *out_block) {
  if (out_block) *out_block = compact_none();
  if (!ast_reserve_function(a)) {
    compact_report(node, s, errors, "out of memory");
    return UINT32_MAX;
  }
  DynSpan span = compact_span(node);
  DynSpan empty_name = {span.start_byte, span.start_byte};
  DynAstFn fn = {.span = span,
                 .name = empty_name,
                 .link_name = empty_name,
                 .return_type = DYN_TYPE_VOID,
                 .param_start = (uint32_t)a->param_count,
                 .is_anon = true,
                 .enclosing_fn_plus1 = enclosing_fn_plus1,
                 .module_owner = ast_declaration_owner(empty_name, s),
                 .region_local_id = UINT32_MAX};
  CompactNode block = compact_none();
  for (CompactNode c = compact_child(node, 0); !compact_null(c); c = compact_next(c)) {
    uint16_t ck = compact_kind(c);
    if (ck == SRC_FN_PARAM) {
      CompactNode tq = {0};
      for (CompactNode q = compact_child(c, 0); !compact_null(q); q = compact_next(q))
        if (compact_kind(q) == SRC_QUALIFIER) tq = q;
      a->type_param_error = NULL;
      DynType type = compact_null(tq) ? DYN_TYPE_ERROR : ast_compact_type(compact_child(tq, 0), s, a);
      if (type == DYN_TYPE_ERROR) {
        if (a->type_param_error)
          compact_report(compact_null(tq) ? c : compact_child(tq, 0), s, errors, a->type_param_error);
        else
          ast_compact_report_unknown_type(compact_null(tq) ? c : compact_child(tq, 0), s, errors,
                                          "unknown type in parameter");
      } else if (type == DYN_TYPE_VOID) {
        compact_report(tq, s, errors, "parameter requires a non-void type");
      }
      for (CompactNode q = compact_child(c, 0); !compact_null(q); q = compact_next(q)) {
        if (compact_kind(q) != EXP_NAME) continue;
        if (!ast_reserve_param(a)) {
          compact_report(q, s, errors, "out of memory");
          return UINT32_MAX;
        }
        a->params[a->param_count++] = (DynAstParam){
            .name = compact_span(q), .type = type, .local_id = UINT32_MAX};
        ++fn.param_count;
      }
    } else if (ck == EXP_TYPE) {
      a->type_param_error = NULL;
      fn.return_type = ast_compact_type(c, s, a);
      if (fn.return_type == DYN_TYPE_ERROR) {
        if (a->type_param_error)
          compact_report(c, s, errors, a->type_param_error);
        else
          ast_compact_report_unknown_type(c, s, errors, "unknown type in return signature");
      }
    } else if (ck == SRC_REGION_CLAUSE) {
      fn.in_region = true;
      CompactNode rn = compact_first(c);
      if (!compact_null(rn)) fn.region_name = compact_span(rn);
    } else if (ck == SRC_BLOCK) {
      block = c;
    }
  }
  uint32_t fn_id = (uint32_t)a->function_count;
  a->functions[a->function_count++] = fn;
  if (out_block) *out_block = block;
  return fn_id;
}
/* Function bodies lower independently: each appends only expressions, items,
   statements, children, patterns, case arms, strings, loop ids and interned
   types. Workers lower contiguous runs of bodies into private arrays that
   start at the shared counts. The runs merge in function order, shifting
   the appended ids and interning each new type in its creation order, which
   assigns exactly the ids a serial lowering assigns. */
typedef struct {
  size_t expressions, items, statements, children, patterns, arms, strings, int128s;
  size_t pointers, arrays, slices, fn_types, fn_type_params;
  uint32_t loops;
} BodyBase;
typedef struct {
  uint32_t function;
  CompactNode block;
  uint32_t start, count; /* body in the run's id space */
} BodyJob;
typedef struct {
  DynAstProgram w;
  DynSource source;
  unsigned errors;
  BodyJob *jobs;
  size_t count;
  size_t source_bytes;
  bool expression; /* one global initializer: jobs[0].block is the expression, .start its id */
} BodyRun;
static void body_silent(const char *severity, const char *path, unsigned line, unsigned column,
                        unsigned end_line, unsigned end_column, const char *message, void *data) {
  (void)severity; (void)path; (void)line; (void)column; (void)end_line; (void)end_column; (void)message;
  (void)data;
}
/* Interning compares against the shared types, so a run starts with a copy
   of them. Bodies never refer to earlier expressions, statements and the
   like, so a run numbers its own from zero. */
static bool body_array(void **array, size_t *capacity, size_t base, size_t element, const void *copy) {
  size_t n = base + 256;
  *array = malloc(n * element);
  if (!*array) return false;
  if (base) memcpy(*array, copy, base * element);
  *capacity = n;
  return true;
}
static bool body_reserve_exact(void **array, size_t *capacity, size_t need, size_t element) {
  if (need <= *capacity) return true;
  if (need > SIZE_MAX / element) return false;
  void *p = realloc(*array, need * element);
  if (!p) return false;
  *array = p;
  *capacity = need;
  return true;
}
static bool body_run_open(BodyRun *r, const DynAstProgram *a, const DynSource *s) {
  r->w = *a;
  r->source = *s;
  r->source.context.diagnostic = body_silent;
  r->source.context.diagnostic_data = NULL;
  DynAstProgram *w = &r->w;
  w->expressions = NULL; w->items = NULL; w->statements = NULL; w->children = NULL;
  w->patterns = NULL; w->case_arms = NULL; w->strings = NULL; w->string_chunks = NULL; w->int128s = NULL; w->pointers = NULL;
  w->arrays = NULL; w->slices = NULL; w->fn_types = NULL; w->fn_type_params = NULL;
  w->comptime_nodes = NULL; w->comptime_node_count = w->comptime_node_capacity = 0;
  w->comptime_vets = NULL; w->comptime_vet_count = w->comptime_vet_capacity = 0;
  w->stmt_aliases = NULL; w->stmt_alias_count = w->stmt_alias_capacity = 0;
  w->type_arg_aliases = NULL; w->type_arg_alias_count = w->type_arg_alias_capacity = 0;
  w->local_alias_count = 0; w->local_typeof_count = 0;
  w->expression_count = w->item_count = w->statement_count = w->child_count = 0;
  w->expression_capacity = w->item_capacity = w->statement_capacity = w->child_capacity = 0;
  w->pattern_count = w->case_arm_count = w->string_count = w->int128_count = 0;
  return body_array((void **)&w->patterns, &w->pattern_capacity, 0, sizeof(*w->patterns), NULL) &&
         body_array((void **)&w->case_arms, &w->case_arm_capacity, 0, sizeof(*w->case_arms), NULL) &&
         body_array((void **)&w->strings, &w->string_capacity, 0, sizeof(*w->strings), NULL) &&
         body_array((void **)&w->int128s, &w->int128_capacity, 0, sizeof(*w->int128s), NULL) &&
         body_array((void **)&w->pointers, &w->pointer_capacity, a->pointer_count, sizeof(*w->pointers), a->pointers) &&
         body_array((void **)&w->arrays, &w->array_capacity, a->array_count, sizeof(*w->arrays), a->arrays) &&
         body_array((void **)&w->slices, &w->slice_capacity, a->slice_count, sizeof(*w->slices), a->slices) &&
         body_array((void **)&w->fn_types, &w->fn_type_capacity, a->fn_type_count, sizeof(*w->fn_types), a->fn_types) &&
         body_array((void **)&w->fn_type_params, &w->fn_type_param_capacity, a->fn_type_param_count,
                    sizeof(*w->fn_type_params), a->fn_type_params);
}
static void body_run_close(BodyRun *r, const BodyBase *base) {
  (void)base;
  DynAstProgram *w = &r->w;
  dyn_ast_string_chunks_free(w->string_chunks);
  w->string_chunks = NULL;
  free(w->expressions); free(w->items); free(w->statements); free(w->children);
  free(w->patterns); free(w->case_arms); free(w->strings); free(w->int128s); free(w->pointers);
  free(w->arrays); free(w->slices); free(w->fn_types); free(w->fn_type_params);
  free(w->comptime_nodes); free(w->comptime_vets);
  free(w->stmt_aliases); free(w->type_arg_aliases);
  free(r->jobs);
}
/* Whether lowering n could create a generic, union or fallible instance,
   which only the shared program may do. */
static bool compact_names_instance(CompactNode n, unsigned depth) {
  uint16_t k = compact_kind(n);
  if (depth > 1024 || k == EXP_GENERIC_TYPE || k == EXP_UNION_TYPE || k == EXP_FALLIBLE_TYPE ||
      k == EXP_MAP_TYPE || (k == EXP_ARRAY_TYPE && ast_compact_flag(n, EXP_DYN_ARRAY)) ||
      ((k == SRC_IF || k == SRC_FOR || k == SRC_CASE) && ast_compact_flag(n, EXP_COMPTIME)) ||
      k == SRC_ALIAS ||
      k == EXP_META || k == EXP_HAS_META || k == EXP_METAOF || k == EXP_FN_LITERAL || k == EXP_TYPE_FROM_ID) return true;
  for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c))
    if (compact_names_instance(c, depth + 1)) return true;
  return false;
}
static void body_run(BodyRun *r) {
  if (r->expression) {
    /* Not clean: the loop lowers it in order instead. */
    if (compact_names_instance(r->jobs[0].block, 0)) ++r->errors;
    else r->jobs[0].start = ast_compact_expr(r->jobs[0].block, &r->source, &r->w, &r->errors);
    return;
  }
  if (r->source_bytes) {
    size_t ee = r->source_bytes / 9; if (ee < 256) ee = 256;
    size_t ei = r->source_bytes / 22; if (ei < 128) ei = 128;
    size_t es = r->source_bytes / 32; if (es < 128) es = 128;
    size_t ec = r->source_bytes / 30; if (ec < 128) ec = 128;
    if (!body_reserve_exact((void **)&r->w.expressions, &r->w.expression_capacity, ee, sizeof(*r->w.expressions)) ||
        !body_reserve_exact((void **)&r->w.items, &r->w.item_capacity, ei, sizeof(*r->w.items)) ||
        !body_reserve_exact((void **)&r->w.statements, &r->w.statement_capacity, es, sizeof(*r->w.statements)) ||
        !body_reserve_exact((void **)&r->w.children, &r->w.child_capacity, ec, sizeof(*r->w.children))) {
      r->w.allocation_failed = true;
      return;
    }
  }
  for (size_t i = 0; i < r->count; ++i)
    ast_compact_block(r->jobs[i].block, &r->source, &r->w, &r->errors, 0, &r->jobs[i].start, &r->jobs[i].count);
}
typedef struct {
  BodyRun *runs;
  const DynAstProgram *a;
  const DynSource *s;
  size_t count;
  atomic_size_t next;
} BodyPool;
static void *body_worker(void *raw) {
  BodyPool *pool = raw;
  for (size_t i; (i = atomic_fetch_add_explicit(&pool->next, 1, memory_order_relaxed)) < pool->count;) {
    BodyRun *r = &pool->runs[i];
    if (pool->a && !body_run_open(r, pool->a, pool->s)) {
      r->w.allocation_failed = true;
      continue;
    }
    body_run(r);
  }
  ast_type_hashes_reset();
  return NULL;
}
typedef struct {
  const BodyBase *base;
  const DynAstProgram *w;
  DynType *pointers, *arrays, *slices, *fn_types; /* new worker type -> shared type */
} BodyTypes;
/* Shared id of a worker type, or UINT32_MAX for a new one not merged yet. */
static DynType body_type(const BodyTypes *m, DynType t) {
  if (t >= DYN_TYPE_POINTER_BASE && t < DYN_TYPE_ARRAY_BASE && t - DYN_TYPE_POINTER_BASE >= m->base->pointers)
    return m->pointers[t - DYN_TYPE_POINTER_BASE - m->base->pointers];
  if (t >= DYN_TYPE_ARRAY_BASE && t < DYN_TYPE_SLICE_BASE && t - DYN_TYPE_ARRAY_BASE >= m->base->arrays)
    return m->arrays[t - DYN_TYPE_ARRAY_BASE - m->base->arrays];
  if (t >= DYN_TYPE_SLICE_BASE && t < DYN_TYPE_FN_BASE && t - DYN_TYPE_SLICE_BASE >= m->base->slices)
    return m->slices[t - DYN_TYPE_SLICE_BASE - m->base->slices];
  if (t >= DYN_TYPE_FN_BASE && t < DYN_TYPE_PARAM_BASE && t - DYN_TYPE_FN_BASE >= m->base->fn_types)
    return m->fn_types[t - DYN_TYPE_FN_BASE - m->base->fn_types];
  return t;
}
/* Interns the run's new types. Ids depend only on the order within each
   kind, and every type's parts precede it, so advancing each kind in order
   once its next type's parts are known reproduces the serial ids. */
static bool body_merge_types(DynAstProgram *a, BodyTypes *m) {
  const DynAstProgram *w = m->w;
  const BodyBase *b = m->base;
  size_t np = w->pointer_count - b->pointers, na = w->array_count - b->arrays;
  size_t ns = w->slice_count - b->slices, nf = w->fn_type_count - b->fn_types;
  size_t ip = 0, ia = 0, is = 0, in = 0;
  while (ip < np || ia < na || is < ns || in < nf) {
    bool progress = false;
    while (ip < np) {
      DynType pointee = body_type(m, w->pointers[b->pointers + ip].pointee);
      if (pointee == UINT32_MAX) break;
      m->pointers[ip] = ast_intern_pointer(a, pointee, w->pointers[b->pointers + ip].is_const);
      ++ip;
      progress = true;
    }
    while (ia < na) {
      DynType element = body_type(m, w->arrays[b->arrays + ia].element);
      if (element == UINT32_MAX) break;
      m->arrays[ia] = ast_intern_array(a, element, w->arrays[b->arrays + ia].length);
      ++ia;
      progress = true;
    }
    while (is < ns) {
      DynType element = body_type(m, w->slices[b->slices + is].element);
      if (element == UINT32_MAX) break;
      m->slices[is] = ast_intern_slice(a, element, w->slices[b->slices + is].is_const);
      ++is;
      progress = true;
    }
    while (in < nf) {
      const DynAstFnType *f = &w->fn_types[b->fn_types + in];
      DynType params[64], result = body_type(m, f->return_type);
      bool ready = result != UINT32_MAX && f->param_count <= 64 && !f->variadic;
      for (uint32_t j = 0; ready && j < f->param_count; ++j)
        ready = (params[j] = body_type(m, w->fn_type_params[f->param_start + j])) != UINT32_MAX;
      if (!ready) break;
      m->fn_types[in++] = ast_intern_fn_type_ex(a, params, f->param_count, result, f->in_region);
      progress = true;
    }
    if (!progress) return false;
  }
  return !a->allocation_failed && !a->type_capacity_exceeded;
}
static bool body_grow(void **array, size_t *capacity, size_t need, size_t element) {
  if (need <= *capacity) return true;
  size_t n = *capacity ? *capacity : 32;
  while (n < need) n *= 2;
  void *p = realloc(*array, n * element);
  if (!p) return false;
  *array = p;
  *capacity = n;
  return true;
}
#define BODY_SHIFT(id, from, by) ((id) != UINT32_MAX && (id) >= (from) ? (id) + (by) : (id))
typedef struct {
  BodyTypes types;
  DynType sp[64], sa[64], ss[64], sf[64];
  bool hp, ha, hs, hf;
  bool remap_types;
  size_t dst_e, dst_i, dst_st, dst_c, dst_p, dst_ar, dst_str, dst_i128, dst_cn, dst_sa, dst_taa;
  uint32_t dst_loop;
  size_t ne, ni, nst, nc, npt, nar, nstr, ni128, ncn, nsa, ntaa;
} BodyMergePlan;
static void body_merge_plan_free(BodyMergePlan *p) {
  if (p->hp) free(p->types.pointers);
  if (p->ha) free(p->types.arrays);
  if (p->hs) free(p->types.slices);
  if (p->hf) free(p->types.fn_types);
  p->hp = p->ha = p->hs = p->hf = false;
}
static bool body_merge_plan_init(DynAstProgram *a, BodyRun *r, const BodyBase *b, BodyMergePlan *p) {
  DynAstProgram *w = &r->w;
  p->types = (BodyTypes){b, w, NULL, NULL, NULL, NULL};
  size_t np = w->pointer_count - b->pointers, na = w->array_count - b->arrays;
  size_t ns = w->slice_count - b->slices, nf = w->fn_type_count - b->fn_types;
  p->remap_types = (np | na | ns | nf) != 0;
  p->hp = np >= 64; p->ha = na >= 64; p->hs = ns >= 64; p->hf = nf >= 64;
  p->types.pointers = p->hp ? malloc((np + 1) * sizeof(DynType)) : p->sp;
  p->types.arrays = p->ha ? malloc((na + 1) * sizeof(DynType)) : p->sa;
  p->types.slices = p->hs ? malloc((ns + 1) * sizeof(DynType)) : p->ss;
  p->types.fn_types = p->hf ? malloc((nf + 1) * sizeof(DynType)) : p->sf;
  bool ok = p->types.pointers && p->types.arrays && p->types.slices && p->types.fn_types;
  if (ok && p->remap_types) {
    if (np) memset(p->types.pointers, 0xff, (np + 1) * sizeof(DynType));
    if (na) memset(p->types.arrays, 0xff, (na + 1) * sizeof(DynType));
    if (ns) memset(p->types.slices, 0xff, (ns + 1) * sizeof(DynType));
    if (nf) memset(p->types.fn_types, 0xff, (nf + 1) * sizeof(DynType));
    ok = body_merge_types(a, &p->types);
  }
  if (!ok) {
    a->allocation_failed = true;
    return false;
  }
  p->ne = w->expression_count - b->expressions;
  p->ni = w->item_count - b->items;
  p->nst = w->statement_count - b->statements;
  p->nc = w->child_count - b->children;
  p->npt = w->pattern_count - b->patterns;
  p->nar = w->case_arm_count - b->arms;
  p->nstr = w->string_count - b->strings;
  p->ni128 = w->int128_count - b->int128s;
  p->ncn = w->comptime_node_count;
  p->nsa = w->stmt_alias_count;
  p->ntaa = w->type_arg_alias_count;
  p->dst_e = a->expression_count; a->expression_count += p->ne;
  p->dst_i = a->item_count; a->item_count += p->ni;
  p->dst_st = a->statement_count; a->statement_count += p->nst;
  p->dst_c = a->child_count; a->child_count += p->nc;
  p->dst_p = a->pattern_count; a->pattern_count += p->npt;
  p->dst_ar = a->case_arm_count; a->case_arm_count += p->nar;
  p->dst_str = a->string_count; a->string_count += p->nstr;
  p->dst_i128 = a->int128_count; a->int128_count += p->ni128;
  p->dst_cn = a->comptime_node_count; a->comptime_node_count += p->ncn;
  p->dst_sa = a->stmt_alias_count; a->stmt_alias_count += p->nsa;
  p->dst_taa = a->type_arg_alias_count; a->type_arg_alias_count += p->ntaa;
  if (w->has_local_type_arg_alias) a->has_local_type_arg_alias = true;
  p->dst_loop = a->loop_count; a->loop_count += w->loop_count - b->loops;
  if (w->string_chunks) {
    DynAstStringChunk *tail = w->string_chunks;
    while (tail->next) tail = tail->next;
    tail->next = a->string_chunks;
    a->string_chunks = w->string_chunks;
    w->string_chunks = NULL;
  }
  return true;
}
static void body_merge_copy(DynAstProgram *a, BodyRun *r, const BodyBase *b, const BodyMergePlan *p) {
  DynAstProgram *w = &r->w;
  const BodyTypes *m = &p->types;
  bool remap = p->remap_types;
  uint32_t de = (uint32_t)(p->dst_e - b->expressions), di = (uint32_t)(p->dst_i - b->items);
  uint32_t ds = (uint32_t)(p->dst_st - b->statements), dc = (uint32_t)(p->dst_c - b->children);
  uint32_t dp = (uint32_t)(p->dst_p - b->patterns), da = (uint32_t)(p->dst_ar - b->arms);
  uint32_t dstr = (uint32_t)(p->dst_str - b->strings), di128 = (uint32_t)(p->dst_i128 - b->int128s);
  uint32_t dcn = (uint32_t)p->dst_cn;
  uint32_t dl = p->dst_loop - b->loops;
  uint32_t be = (uint32_t)b->expressions, bi = (uint32_t)b->items, bs = (uint32_t)b->statements;
  uint32_t bc = (uint32_t)b->children, bp = (uint32_t)b->patterns, ba = (uint32_t)b->arms;
  DynAstExpr *out_e = a->expressions + p->dst_e;
  const DynAstExpr *in_e = w->expressions + b->expressions;
  for (size_t k = 0; k < p->ne; ++k) {
    DynAstExpr e = in_e[k];
    if (remap) e.type = body_type(m, e.type);
    e.left = BODY_SHIFT(e.left, be, de);
    e.right = BODY_SHIFT(e.right, be, de);
    if (e.kind == DYN_EXPR_METAOF || e.kind == DYN_EXPR_HAS_META) {
      if (remap) {
        e.type_arg_count = body_type(m, (DynType)e.type_arg_count);
        if (e.boolean) e.integer = body_type(m, (DynType)e.integer);
      }
    } else if (dyn_expr_has_block(&e)) e.item_start = BODY_SHIFT(e.item_start, bc, dc);
    else e.item_start = BODY_SHIFT(e.item_start, bi, di);
    if (e.kind == DYN_EXPR_SLICE) e.integer = BODY_SHIFT((uint32_t)e.integer, be, de);
    else if (e.kind == DYN_EXPR_STRING || e.kind == DYN_EXPR_ASM) e.integer = (uint32_t)e.integer + dstr;
    else if (e.kind == DYN_EXPR_INT128) e.integer = (uint32_t)e.integer + di128;
    else if (remap && (e.kind == DYN_EXPR_CAST || e.kind == DYN_EXPR_BITCAST ||
             ((e.kind == DYN_EXPR_TYPEOF || e.kind == DYN_EXPR_ALLOC ||
               e.kind == DYN_EXPR_ALLOC_MANY) && e.boolean)))
      e.integer = body_type(m, (DynType)e.integer);
    out_e[k] = e;
  }
  DynAstItem *out_i = a->items + p->dst_i;
  const DynAstItem *in_i = w->items + b->items;
  for (size_t k = 0; k < p->ni; ++k) {
    DynAstItem item = in_i[k];
    item.expression = BODY_SHIFT(item.expression, be, de);
    out_i[k] = item;
  }
  DynAstStmt *out_st = a->statements + p->dst_st;
  const DynAstStmt *in_st = w->statements + b->statements;
  for (size_t k = 0; k < p->nst; ++k) {
    DynAstStmt st = in_st[k];
    st.expression = BODY_SHIFT(st.expression, be, de);
    st.target = BODY_SHIFT(st.target, be, de);
    if (remap) st.declared_type = body_type(m, st.declared_type);
    if (st.is_comptime && (st.kind == DYN_STMT_IF || st.kind == DYN_STMT_FOR))
      st.body_start = st.body_start != UINT32_MAX ? st.body_start + dcn : UINT32_MAX;
    else
      st.body_start = BODY_SHIFT(st.body_start, bc, dc);
    st.else_start = BODY_SHIFT(st.else_start, bc, dc);
    st.case_arm_start = BODY_SHIFT(st.case_arm_start, ba, da);
    if (st.kind == DYN_STMT_FOR) st.loop_id += dl;
    out_st[k] = st;
  }
  uint32_t *out_c = a->children + p->dst_c;
  const uint32_t *in_c = w->children + b->children;
  for (size_t k = 0; k < p->nc; ++k)
    out_c[k] = BODY_SHIFT(in_c[k], bs, ds);
  DynAstPattern *out_p = a->patterns + p->dst_p;
  const DynAstPattern *in_p = w->patterns + b->patterns;
  for (size_t k = 0; k < p->npt; ++k) {
    DynAstPattern pattern = in_p[k];
    pattern.first = BODY_SHIFT(pattern.first, be, de);
    pattern.last = BODY_SHIFT(pattern.last, be, de);
    if (remap) pattern.type = body_type(m, pattern.type);
    out_p[k] = pattern;
  }
  DynAstCaseArm *out_ar = a->case_arms + p->dst_ar;
  const DynAstCaseArm *in_ar = w->case_arms + b->arms;
  for (size_t k = 0; k < p->nar; ++k) {
    DynAstCaseArm arm = in_ar[k];
    arm.pattern_start = BODY_SHIFT(arm.pattern_start, bp, dp);
    if (arm.deferred_body || arm.comptime_expand)
      arm.body_start = arm.body_start != UINT32_MAX ? arm.body_start + dcn : UINT32_MAX;
    else
      arm.body_start = BODY_SHIFT(arm.body_start, bc, dc);
    out_ar[k] = arm;
  }
  if (p->ncn) memcpy(a->comptime_nodes + p->dst_cn, w->comptime_nodes, p->ncn * sizeof(*a->comptime_nodes));
  for (size_t k = 0; k < p->nsa; ++k) {
    struct DynAstStmtAlias sa = w->stmt_aliases[k];
    sa.stmt_id = BODY_SHIFT(sa.stmt_id, bs, ds);
    a->stmt_aliases[p->dst_sa + k] = sa;
  }
  for (size_t k = 0; k < p->ntaa; ++k) {
    struct DynAstTypeArgAlias taa = w->type_arg_aliases[k];
    if (taa.target_kind == 4) taa.target_id = BODY_SHIFT(taa.target_id, bs, ds);
    a->type_arg_aliases[p->dst_taa + k] = taa;
  }
  if (p->nstr) memcpy(a->strings + p->dst_str, w->strings + b->strings, p->nstr * sizeof(*a->strings));
  w->string_count = b->strings; /* ownership moved */
  if (p->ni128) memcpy(a->int128s + p->dst_i128, w->int128s + b->int128s, p->ni128 * sizeof(*a->int128s));
  if (r->expression) r->jobs[0].start = BODY_SHIFT(r->jobs[0].start, be, de);
  else
    for (size_t k = 0; k < r->count; ++k) {
      DynAstFn *fn = &a->functions[r->jobs[k].function];
      fn->body_start = BODY_SHIFT(r->jobs[k].start, bc, dc);
      fn->body_count = r->jobs[k].count;
    }
}
static bool body_merge(DynAstProgram *a, BodyRun *r, const BodyBase *b) {
  DynAstProgram *w = &r->w;
  size_t ne = w->expression_count - b->expressions, ni = w->item_count - b->items;
  size_t nst = w->statement_count - b->statements, nc = w->child_count - b->children;
  size_t npt = w->pattern_count - b->patterns, nar = w->case_arm_count - b->arms;
  size_t nstr = w->string_count - b->strings, ni128 = w->int128_count - b->int128s;
  bool ok =
      body_grow((void **)&a->expressions, &a->expression_capacity, a->expression_count + ne, sizeof(*a->expressions)) &&
      body_grow((void **)&a->items, &a->item_capacity, a->item_count + ni, sizeof(*a->items)) &&
      body_grow((void **)&a->statements, &a->statement_capacity, a->statement_count + nst, sizeof(*a->statements)) &&
      body_grow((void **)&a->children, &a->child_capacity, a->child_count + nc, sizeof(*a->children)) &&
      body_grow((void **)&a->patterns, &a->pattern_capacity, a->pattern_count + npt, sizeof(*a->patterns)) &&
      body_grow((void **)&a->case_arms, &a->case_arm_capacity, a->case_arm_count + nar, sizeof(*a->case_arms)) &&
      body_grow((void **)&a->strings, &a->string_capacity, a->string_count + nstr, sizeof(*a->strings)) &&
      body_grow((void **)&a->int128s, &a->int128_capacity, a->int128_count + ni128, sizeof(*a->int128s)) &&
      body_grow((void **)&a->comptime_nodes, &a->comptime_node_capacity, a->comptime_node_count + w->comptime_node_count, sizeof(*a->comptime_nodes)) &&
      body_grow((void **)&a->stmt_aliases, &a->stmt_alias_capacity, a->stmt_alias_count + w->stmt_alias_count, sizeof(*a->stmt_aliases)) &&
      body_grow((void **)&a->type_arg_aliases, &a->type_arg_alias_capacity, a->type_arg_alias_count + w->type_arg_alias_count, sizeof(*a->type_arg_aliases));
  if (!ok) {
    a->allocation_failed = true;
    return false;
  }
  BodyMergePlan plan = {0};
  ok = body_merge_plan_init(a, r, b, &plan);
  if (ok) body_merge_copy(a, r, b, &plan);
  body_merge_plan_free(&plan);
  return ok;
}
static unsigned body_workers(const DynSource *s, size_t jobs) {
#ifdef _WIN32
  (void)s; (void)jobs;
  return 1;
#else
  /* Budgeted analysis charges work in order on one context. */
  if (s->context.work || jobs < 64) return 1;
  unsigned online = dyn_pool_online();
  return online < 2 ? 1 : online > 12 ? 12 : online;
#endif
}
#ifndef _WIN32
typedef struct {
  DynAstProgram *a;
  BodyRun *runs;
  BodyMergePlan *plans;
  const BodyBase *base;
  size_t used;
  atomic_size_t next;
} BodyMergeTask;
static void body_merge_pool_fn(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  BodyMergeTask *task = raw;
  for (size_t r; (r = atomic_fetch_add_explicit(&task->next, 1, memory_order_relaxed)) < task->used;) {
    body_merge_copy(task->a, &task->runs[r], task->base, &task->plans[r]);
    body_merge_plan_free(&task->plans[r]);
    body_run_close(&task->runs[r], task->base);
    task->runs[r] = (BodyRun){0};
  }
}
static void body_worker_pool_fn(void *raw, unsigned id, unsigned total) {
  (void)id; (void)total;
  body_worker(raw);
}
#endif
/* Lowers jobs on worker threads into the program; false leaves it unchanged
   so the caller lowers serially, which also reports diagnostics in order. */
static bool body_parallel(const DynSource *s, DynAstProgram *a, BodyJob *jobs, size_t count, unsigned workers) {
  /* Runs copy the program, name indexes included, and only read them: an
     index behind its count (instances were created since it was built)
     would be extended by every run at once into the arrays they share. */
  (void)ast_find_struct(a, (DynSpan){0}, s);
  (void)ast_find_enum(a, (DynSpan){0}, s);
  (void)ast_find_alias(a, (DynSpan){0}, s);
  if (a->allocation_failed) return false;
  BodyBase base = {0, 0, 0, 0, 0, 0, 0, 0, a->pointer_count, a->array_count, a->slice_count,
                   a->fn_type_count, a->fn_type_param_count, a->loop_count};
  /* Runs of about equal source size, a few per worker for balance. */
  size_t run_count = 4 * (size_t)workers, total = 0;
  for (size_t i = 0; i < count; ++i) total += compact_span(jobs[i].block).end_byte - compact_span(jobs[i].block).start_byte;
  BodyRun *runs = calloc(run_count, sizeof(*runs));
  if (!runs) return false;
  size_t used = 0, at = 0;
  bool ok = true;
  for (size_t r = 0; r < run_count && at < count && ok; ++r) {
    size_t first = at, size = 0, goal = total / run_count + 1;
    while (at < count && (size < goal || r + 1 == run_count)) {
      size += compact_span(jobs[at].block).end_byte - compact_span(jobs[at].block).start_byte;
      ++at;
    }
    runs[r].jobs = malloc((at - first) * sizeof(*runs[r].jobs));
    ok = runs[r].jobs != NULL;
    if (runs[r].jobs) memcpy(runs[r].jobs, jobs + first, (at - first) * sizeof(*jobs));
    runs[r].count = at - first;
    runs[r].source_bytes = size;
    used = r + 1;
  }
  /* Merging only appends; a run reporting a diagnostic truncates back. */
  size_t before[16] = {a->expression_count, a->item_count, a->statement_count, a->child_count,
                       a->pattern_count, a->case_arm_count, a->string_count, a->pointer_count,
                       a->array_count, a->slice_count, a->fn_type_count, a->fn_type_param_count,
                       a->int128_count, a->comptime_node_count, a->stmt_alias_count, a->type_arg_alias_count};
  uint32_t loops = a->loop_count;
  BodyPool pool = {.runs = runs, .a = a, .s = s, .count = used};
  atomic_init(&pool.next, 0);
  bool merged = ok;
  if (merged) {
#ifndef _WIN32
    dyn_pool_run(body_worker_pool_fn, &pool, workers);
#else
    body_worker(&pool);
#endif
    size_t sum_e = 0, sum_i = 0, sum_st = 0, sum_c = 0, sum_p = 0, sum_ar = 0, sum_str = 0, sum_i128 = 0, sum_cn = 0, sum_sa = 0, sum_taa = 0;
    for (size_t r = 0; r < used && merged; ++r) {
      bool clean = !runs[r].errors && !runs[r].w.allocation_failed && !runs[r].w.type_capacity_exceeded &&
                   !runs[r].w.invalid_array_extent.end_byte;
      if (!clean) { merged = false; break; }
      sum_e += runs[r].w.expression_count;
      sum_i += runs[r].w.item_count;
      sum_st += runs[r].w.statement_count;
      sum_c += runs[r].w.child_count;
      sum_p += runs[r].w.pattern_count;
      sum_ar += runs[r].w.case_arm_count;
      sum_str += runs[r].w.string_count;
      sum_i128 += runs[r].w.int128_count;
      sum_cn += runs[r].w.comptime_node_count;
      sum_sa += runs[r].w.stmt_alias_count;
      sum_taa += runs[r].w.type_arg_alias_count;
    }
    if (merged) {
      bool grew =
          body_grow((void **)&a->expressions, &a->expression_capacity, a->expression_count + sum_e, sizeof(*a->expressions)) &&
          body_grow((void **)&a->items, &a->item_capacity, a->item_count + sum_i, sizeof(*a->items)) &&
          body_grow((void **)&a->statements, &a->statement_capacity, a->statement_count + sum_st, sizeof(*a->statements)) &&
          body_grow((void **)&a->children, &a->child_capacity, a->child_count + sum_c, sizeof(*a->children)) &&
          body_grow((void **)&a->patterns, &a->pattern_capacity, a->pattern_count + sum_p, sizeof(*a->patterns)) &&
          body_grow((void **)&a->case_arms, &a->case_arm_capacity, a->case_arm_count + sum_ar, sizeof(*a->case_arms)) &&
          body_grow((void **)&a->strings, &a->string_capacity, a->string_count + sum_str, sizeof(*a->strings)) &&
          body_grow((void **)&a->int128s, &a->int128_capacity, a->int128_count + sum_i128, sizeof(*a->int128s)) &&
          body_grow((void **)&a->comptime_nodes, &a->comptime_node_capacity, a->comptime_node_count + sum_cn, sizeof(*a->comptime_nodes)) &&
          body_grow((void **)&a->stmt_aliases, &a->stmt_alias_capacity, a->stmt_alias_count + sum_sa, sizeof(*a->stmt_aliases)) &&
          body_grow((void **)&a->type_arg_aliases, &a->type_arg_alias_capacity, a->type_arg_alias_count + sum_taa, sizeof(*a->type_arg_aliases));
      if (!grew) {
        a->allocation_failed = true;
        merged = false;
      }
    }
    if (merged) {
      BodyMergePlan *plans = calloc(used ? used : 1, sizeof(*plans));
      if (!plans) {
        a->allocation_failed = true;
        merged = false;
      } else {
        for (size_t r = 0; r < used && merged; ++r)
          merged = body_merge_plan_init(a, &runs[r], &base, &plans[r]);
        if (merged) {
#ifndef _WIN32
          BodyMergeTask mtask = {.a = a, .runs = runs, .plans = plans, .base = &base, .used = used};
          atomic_init(&mtask.next, 0);
          dyn_pool_run(body_merge_pool_fn, &mtask, workers);
#else
          for (size_t r = 0; r < used; ++r) {
            body_merge_copy(a, &runs[r], &base, &plans[r]);
            body_merge_plan_free(&plans[r]);
            body_run_close(&runs[r], &base);
            runs[r] = (BodyRun){0};
          }
#endif
        } else {
          for (size_t r = 0; r < used; ++r) body_merge_plan_free(&plans[r]);
        }
        free(plans);
      }
    }
  }
  for (size_t r = 0; r < used; ++r) body_run_close(&runs[r], &base);
  free(runs);
  if (!merged && !a->allocation_failed) {
    a->expression_count = before[0]; a->item_count = before[1]; a->statement_count = before[2];
    a->child_count = before[3]; a->pattern_count = before[4]; a->case_arm_count = before[5];
    a->string_count = before[6]; a->pointer_count = before[7]; a->array_count = before[8];
    a->slice_count = before[9]; a->fn_type_count = before[10]; a->fn_type_param_count = before[11];
    a->int128_count = before[12];
    a->comptime_node_count = before[13];
    a->stmt_alias_count = before[14];
    a->type_arg_alias_count = before[15];
    a->loop_count = loops;
  }
  /* A failed merge already changed the program; it reports out of memory. */
  return merged || a->allocation_failed;
}
static void compact_create_instances(CompactNode n, const DynSource *s, DynAstProgram *a, unsigned depth) {
  if (compact_null(n) || depth > 2048 || !dyn_work_step(&s->context, 1)) return;
  uint16_t k = compact_kind(n);
  if (k == SRC_BLOCK) {
    uint32_t prev_la = a->local_alias_count;
    for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c))
      compact_create_instances(c, s, a, depth + 1);
    a->local_alias_count = prev_la;
    return;
  }
  if (k == SRC_ALIAS) {
    CompactNode name_node = compact_child(n, 0);
    CompactNode type_node = compact_child(n, 1);
    compact_create_instances(type_node, s, a, depth + 1);
    DynType resolved = ast_compact_type(type_node, s, a);
    if (resolved != DYN_TYPE_ERROR && a->local_alias_count < 32) {
      a->local_alias_names[a->local_alias_count] = compact_span(name_node);
      a->local_alias_types[a->local_alias_count] = resolved;
      ++a->local_alias_count;
    }
    return;
  }
  if (k == EXP_GENERIC_TYPE || k == EXP_UNION_TYPE || k == EXP_FALLIBLE_TYPE ||
      k == EXP_MAP_TYPE || (k == EXP_ARRAY_TYPE && ast_compact_flag(n, EXP_DYN_ARRAY))) (void)ast_compact_type(n, s, a);
  for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c))
    compact_create_instances(c, s, a, depth + 1);
}
/* Instances must exist before the body workers start, but only a few nodes
   create one. Workers find those nodes in preorder without changing the
   program; the caller then creates the instances in job order, which keeps
   type ids the same as one serial walk. */
typedef struct {
  const DynSource *s;
  DynAstProgram *a;
  const BodyJob *jobs;
  size_t begin, end, count, capacity;
  CompactNode *found;
  bool failed;
} InstanceScan;
#ifndef _WIN32 /* Windows builds scan serially (compact_create_instances_parallel). */
static void instance_scan_id(InstanceScan *w, CompactNode base, const ExpNode *nodes, uint32_t id, unsigned depth) {
  if (id == UINT32_MAX || depth > 2048 || w->failed) return;
  const ExpNode *en = &nodes[id];
  uint16_t k = en->kind;
  if (k == SRC_ALIAS) { w->failed = true; return; }
  if (k == EXP_GENERIC_TYPE || k == EXP_UNION_TYPE || k == EXP_FALLIBLE_TYPE ||
      k == EXP_MAP_TYPE || (k == EXP_ARRAY_TYPE && (en->flags & EXP_DYN_ARRAY))) {
    if (w->count == w->capacity) {
      size_t capacity = w->capacity ? w->capacity * 2 : 64;
      CompactNode *found = realloc(w->found, capacity * sizeof(*found));
      if (!found) { w->failed = true; return; }
      w->found = found;
      w->capacity = capacity;
    }
    CompactNode hit = base;
    hit.id = id;
    w->found[w->count++] = hit;
  }
  for (uint32_t c = en->first; c != UINT32_MAX; c = nodes[c].next) {
    const ExpNode *cn = &nodes[c];
    if (cn->first != UINT32_MAX || cn->kind == EXP_FALLIBLE_TYPE)
      instance_scan_id(w, base, nodes, c, depth + 1);
  }
}
static void *instance_scan(void *data) {
  InstanceScan *w = data;
  for (size_t i = w->begin; i < w->end && !w->failed; ++i) {
    CompactNode blk = w->jobs[i].block;
    if (blk.tree && blk.tree->has_compound_types && blk.id < blk.tree->count)
      instance_scan_id(w, blk, blk.tree->nodes, blk.id, 0);
  }
  ast_type_hashes_reset();
  return NULL;
}
static void compact_create_found(CompactNode n, const DynSource *s, DynAstProgram *a) {
  uint16_t k = compact_kind(n);
  if (k == EXP_GENERIC_TYPE || k == EXP_UNION_TYPE || k == EXP_FALLIBLE_TYPE ||
      k == EXP_MAP_TYPE || (k == EXP_ARRAY_TYPE && ast_compact_flag(n, EXP_DYN_ARRAY))) (void)ast_compact_type(n, s, a);
}
#endif
/* Global initializers of at least GLOBAL_RUN_BYTES (generated tables)
   lower on workers before the globals loop starts, each into a run of
   its own, from the program as it is then; nothing else changes it until
   they finish. The loop merges a run where it reaches its global, so ids
   and types come out as a serial lowering numbers them. A run that would
   create an instance or report a diagnostic is lowered in order instead. */
enum { GLOBAL_RUN_BYTES = 4096, GLOBAL_RUN_TOTAL = 64 * 1024 };
struct GlobalRuns {
  BodyRun *runs;
  BodyJob *jobs;
  size_t count, next;
  BodyBase base;
};
static void global_runs_free(GlobalRuns *g) {
  if (!g) return;
  for (size_t i = 0; i < g->count; ++i) {
    g->runs[i].jobs = NULL; /* the jobs are g's */
    body_run_close(&g->runs[i], &g->base);
  }
  free(g->runs); free(g->jobs); free(g);
}
static void global_runs_start(GlobalRuns **out, const DynSource *s, DynAstProgram *a) {
  *out = NULL;
#ifdef _WIN32
  (void)s; (void)a;
#else
  unsigned workers = body_workers(s, 64);
  if (workers < 2) return;
  size_t count = 0, total = 0;
  for (uint32_t i = 0; i < a->compact_declaration_count; ++i) {
    CompactNode v, tq, init;
    bool foreign, is_const;
    if (!compact_global_parts(compact_declaration(a, i), &v, &tq, &init, &foreign, &is_const) || foreign ||
        compact_null(init)) continue;
    DynSpan span = compact_span(init);
    if (span.end_byte - span.start_byte < GLOBAL_RUN_BYTES) continue;
    ++count;
    total += span.end_byte - span.start_byte;
  }
  if (count < 2 || total < GLOBAL_RUN_TOTAL) return;
  (void)ast_find_struct(a, (DynSpan){0}, s);
  (void)ast_find_enum(a, (DynSpan){0}, s);
  (void)ast_find_alias(a, (DynSpan){0}, s);
  if (a->allocation_failed) return;
  GlobalRuns *g = calloc(1, sizeof(*g));
  if (!g) return;
  g->runs = calloc(count, sizeof(*g->runs));
  g->jobs = calloc(count, sizeof(*g->jobs));
  g->base = (BodyBase){0, 0, 0, 0, 0, 0, 0, 0, a->pointer_count, a->array_count, a->slice_count,
                       a->fn_type_count, a->fn_type_param_count, a->loop_count};
  bool ok = g->runs && g->jobs;
  for (uint32_t i = 0; ok && i < a->compact_declaration_count; ++i) {
    CompactNode v, tq, init;
    bool foreign, is_const;
    if (!compact_global_parts(compact_declaration(a, i), &v, &tq, &init, &foreign, &is_const) || foreign ||
        compact_null(init)) continue;
    DynSpan span = compact_span(init);
    if (span.end_byte - span.start_byte < GLOBAL_RUN_BYTES) continue;
    BodyRun *r = &g->runs[g->count];
    g->jobs[g->count] = (BodyJob){UINT32_MAX, init, DYN_NO_EXPR, 0};
    r->jobs = &g->jobs[g->count];
    r->count = 1;
    r->expression = true;
    ++g->count;
  }
  if (ok) {
    BodyPool pool = {.runs = g->runs, .a = a, .s = s, .count = g->count};
    atomic_init(&pool.next, 0);
    dyn_pool_run(body_worker_pool_fn, &pool, workers > 8 ? 8 : workers);
  }
  if (!ok) {
    global_runs_free(g);
    return;
  }
  *out = g;
#endif
}
static DynExprId global_initializer(GlobalRuns *g, CompactNode init, const DynSource *s, DynAstProgram *a,
                                    unsigned *errors) {
  for (size_t i = g ? g->next : 0; g && i < g->count; ++i) {
    if (g->jobs[i].block.tree != init.tree || g->jobs[i].block.id != init.id) continue;
    g->next = i + 1;
    BodyRun *r = &g->runs[i];
    bool clean = !r->errors && !r->w.allocation_failed && !r->w.type_capacity_exceeded &&
                 !r->w.invalid_array_extent.end_byte;
    if (!clean) break;
    if (!body_merge(a, r, &g->base)) return DYN_NO_EXPR;
    return r->jobs[0].start;
  }
  return ast_compact_expr(init, s, a, errors);
}
#ifndef _WIN32
typedef struct {
  const DynSource *s;
  DynAstProgram *a;
  const BodyJob *jobs;
  size_t count;
  InstanceScan scans[16];
  unsigned active;
} InstanceScanTask;
static void instance_scan_pool_fn(void *raw, unsigned id, unsigned total) {
  InstanceScanTask *task = raw;
  if (id == 0) task->active = total;
  task->scans[id] = (InstanceScan){.s = task->s, .a = task->a, .jobs = task->jobs,
                                   .begin = task->count * id / total, .end = task->count * (id + 1) / total};
  instance_scan(&task->scans[id]);
}
#endif
/* Creates every instance the bodies name; false means the parallel scan
   could not run and the caller walks serially. */
static bool compact_create_instances_parallel(const BodyJob *jobs, size_t count, unsigned workers,
                                              const DynSource *s, DynAstProgram *a) {
#ifdef _WIN32
  (void)jobs; (void)count; (void)workers; (void)s; (void)a;
  return false;
#else
  if (workers < 2) return false;
  bool any_compound = false;
  for (size_t i = 0; i < count; ++i) {
    if (jobs[i].block.tree && jobs[i].block.tree->has_compound_types) { any_compound = true; break; }
  }
  if (!any_compound) return true;
  /* Build the name indexes now so the scan only reads them. */
  (void)ast_find_struct(a, (DynSpan){0}, s);
  if (a->allocation_failed) return false;
  if (workers > 12) workers = 12;
  InstanceScanTask task = {.s = s, .a = a, .jobs = jobs, .count = count};
  dyn_pool_run(instance_scan_pool_fn, &task, workers);
  bool ok = true;
  for (unsigned i = 0; i < task.active; ++i) ok = ok && !task.scans[i].failed;
  for (unsigned i = 0; ok && i < task.active; ++i)
    for (size_t k = 0; k < task.scans[i].count; ++k) compact_create_found(task.scans[i].found[k], s, a);
  for (unsigned i = 0; i < task.active; ++i) free(task.scans[i].found);
  return ok;
#endif
}
/* Which functions a program can reach, for lazy library checking. Roots are
   the functions outside the library (the program's own code and the
   prelude) and every declaration that is not a function. A reachable body,
   generic templates included, is scanned for words; a word that names a
   function makes it reachable. Merged sources spell cross-module names in
   full, so the lookup is exact; a word that is only a local or a field can
   only add functions, never lose one. */
static bool lazy_text_in_library(const DynSource *s, DynSpan span) {
  const char *path, *text;
  size_t length, at;
  dyn_source_position(s, span.start_byte, &path, &text, &length, &at);
  return path && dyn_path_in_library(path);
}
/* L1-resident bloom filter of function names: rejects non-function words
   (keywords, locals, fields, types) before touching the full name index. */
enum { LAZY_FILTER_BITS = 1u << 18, LAZY_FILTER_WORDS = LAZY_FILTER_BITS / 64 };
typedef struct {
  uint64_t bits[LAZY_FILTER_WORDS];
} LazyFilter;
static inline void lazy_filter_add(LazyFilter *f, const char *text, size_t length) {
  uint64_t h = ast_bytes_hash(text, length);
  uint32_t b1 = (uint32_t)(h & (LAZY_FILTER_BITS - 1));
  uint32_t b2 = (uint32_t)((h >> 22) & (LAZY_FILTER_BITS - 1));
  f->bits[b1 >> 6] |= UINT64_C(1) << (b1 & 63);
  f->bits[b2 >> 6] |= UINT64_C(1) << (b2 & 63);
}
static inline bool lazy_filter_may_have_hash(const LazyFilter *f, uint64_t h) {
  uint32_t b1 = (uint32_t)(h & (LAZY_FILTER_BITS - 1));
  if (!(f->bits[b1 >> 6] & (UINT64_C(1) << (b1 & 63)))) return false;
  uint32_t b2 = (uint32_t)((h >> 22) & (LAZY_FILTER_BITS - 1));
  return (f->bits[b2 >> 6] & (UINT64_C(1) << (b2 & 63))) != 0;
}
/* 0 = separator, 1 = digit, 2 = identifier start/continuation. */
static const uint8_t lazy_char_class[256] = {
    ['0'] = 1, ['1'] = 1, ['2'] = 1, ['3'] = 1, ['4'] = 1, ['5'] = 1, ['6'] = 1, ['7'] = 1, ['8'] = 1, ['9'] = 1,
    ['_'] = 2,
    ['A'] = 2, ['B'] = 2, ['C'] = 2, ['D'] = 2, ['E'] = 2, ['F'] = 2, ['G'] = 2, ['H'] = 2, ['I'] = 2, ['J'] = 2,
    ['K'] = 2, ['L'] = 2, ['M'] = 2, ['N'] = 2, ['O'] = 2, ['P'] = 2, ['Q'] = 2, ['R'] = 2, ['S'] = 2, ['T'] = 2,
    ['U'] = 2, ['V'] = 2, ['W'] = 2, ['X'] = 2, ['Y'] = 2, ['Z'] = 2,
    ['a'] = 2, ['b'] = 2, ['c'] = 2, ['d'] = 2, ['e'] = 2, ['f'] = 2, ['g'] = 2, ['h'] = 2, ['i'] = 2, ['j'] = 2,
    ['k'] = 2, ['l'] = 2, ['m'] = 2, ['n'] = 2, ['o'] = 2, ['p'] = 2, ['q'] = 2, ['r'] = 2, ['s'] = 2, ['t'] = 2,
    ['u'] = 2, ['v'] = 2, ['w'] = 2, ['x'] = 2, ['y'] = 2, ['z'] = 2,
};
/* Calls found(id) for each word (and dotted alias.member) of span that names a function. */
#define LAZY_WORDS(s, a, index, filter, span, found)                                                      \
  do {                                                                                                    \
    const char *text_ = (s)->text;                                                                        \
    size_t i_ = (span).start_byte, end_ = (span).end_byte;                                                \
    bool mod_fast_ = (s)->modules.count > 0 && (index)->slots != NULL &&                                  \
                     (index)->count == (a)->function_count && (a)->function_count > 0;                    \
    uint32_t span_mod_ = mod_fast_ && i_ < end_ ? dyn_source_module_at((s), i_) : 0;                      \
    const void *fn_names_ = (a)->function_count ? &(a)->functions[0].name : NULL;                         \
    while (i_ < end_) {                                                                                   \
      uint8_t cls_ = lazy_char_class[(unsigned char)text_[i_]];                                           \
      if (!cls_) {                                                                                        \
        ++i_;                                                                                             \
        continue;                                                                                         \
      }                                                                                                   \
      if (cls_ == 1) {                                                                                    \
        ++i_;                                                                                             \
        while (i_ < end_ && lazy_char_class[(unsigned char)text_[i_]]) ++i_;                              \
        continue;                                                                                         \
      }                                                                                                   \
      size_t start_ = i_++;                                                                               \
      while (i_ < end_ && lazy_char_class[(unsigned char)text_[i_]]) ++i_;                                \
      size_t len_ = i_ - start_;                                                                          \
      uint64_t h_ = ast_bytes_hash(text_ + start_, len_);                                                 \
      if (!(filter) || lazy_filter_may_have_hash((filter), h_)) {                                         \
        uint32_t id_ = mod_fast_                                                                          \
                           ? ast_name_index_find_mod((index), fn_names_, sizeof(*(a)->functions), (s),    \
                                                     span_mod_, text_ + start_, len_, h_, true)           \
                           : ast_find_function(index, a,                                                      \
                                           (DynSpan){.start_byte = (uint32_t)start_,                      \
                                                     .end_byte = (uint32_t)i_},                           \
                                           s);                                                            \
        if (id_ != UINT32_MAX) found(id_);                                                                \
      }                                                                                                   \
      while (i_ < end_ && text_[i_] == '.') {                                                             \
        size_t mstart_ = i_ + 1;                                                                          \
        if (mstart_ >= end_ || lazy_char_class[(unsigned char)text_[mstart_]] != 2) break;                \
        size_t mend_ = mstart_ + 1;                                                                       \
        while (mend_ < end_ && lazy_char_class[(unsigned char)text_[mend_]]) ++mend_;                     \
        size_t mlen_ = mend_ - mstart_;                                                                   \
        uint64_t mh_ = ast_bytes_hash(text_ + mstart_, mlen_);                                            \
        if (!(filter) || lazy_filter_may_have_hash((filter), mh_)) {                                      \
          if (mod_fast_) {                                                                                \
            uint32_t tmod_ = dyn_source_module_alias((s), span_mod_, text_ + start_, i_ - start_);        \
            if (tmod_ != UINT32_MAX) {                                                                    \
              uint32_t id_ = ast_name_index_find_mod((index), fn_names_, sizeof(*(a)->functions), (s),    \
                                                     tmod_, text_ + mstart_, mlen_, mh_, false);          \
              if (id_ != UINT32_MAX) found(id_);                                                          \
            }                                                                                             \
            uint32_t mid_ = ast_name_index_find_mod((index), fn_names_, sizeof(*(a)->functions), (s),     \
                                                    span_mod_, text_ + mstart_, mlen_, mh_, true);        \
            if (mid_ != UINT32_MAX) found(mid_);                                                          \
          } else {                                                                                        \
            uint32_t id_ = ast_find_function(index, a,                                                        \
                                         (DynSpan){.start_byte = (uint32_t)start_,                        \
                                                   .end_byte = (uint32_t)mend_},                          \
                                         s);                                                              \
            if (id_ != UINT32_MAX) found(id_);                                                            \
            uint32_t mid_ = ast_find_function(index, a,                                                       \
                                          (DynSpan){.start_byte = (uint32_t)mstart_,                      \
                                                    .end_byte = (uint32_t)mend_},                         \
                                          s);                                                             \
            if (mid_ != UINT32_MAX) found(mid_);                                                          \
          }                                                                                               \
        }                                                                                                 \
        start_ = mstart_;                                                                                 \
        i_ = mend_;                                                                                       \
      }                                                                                                   \
    }                                                                                                     \
  } while (0)
static void lazy_scan(const DynSource *s, DynAstProgram *a, DynNameIndex *index, const LazyFilter *filter,
                      DynSpan span, bool *reachable, uint32_t *queue, size_t *count) {
#define LAZY_REACH(id)               \
  do {                               \
    if (!reachable[id]) {            \
      reachable[id] = true;          \
      queue[(*count)++] = id;        \
    }                                \
  } while (0)
  LAZY_WORDS(s, a, index, filter, span, LAZY_REACH);
#undef LAZY_REACH
}
/* The scan of every body at once, on worker threads: each span's words
   that name functions, once each, into the worker's own list. The walk
   from the roots then reads the lists and reaches the same functions as
   the serial scan of reachable bodies, scanning unreachable bodies too. */
#ifndef _WIN32
typedef struct {
  const DynSource *s;
  DynAstProgram *a;
  DynNameIndex *index;
  const LazyFilter *filter;
  const DynSpan *spans;
  size_t span_count;
  atomic_size_t *next;
  uint32_t *first, *count; /* per span: its run in its worker's list */
  uint8_t *owner;          /* per span: the worker that scanned it */
  uint8_t id;
  uint32_t *found, found_count, found_capacity;
  uint32_t *seen;          /* per function: 1 + the span that last found it */
  bool failed;
} LazyWorker;
enum { LAZY_CHUNK = 32, LAZY_WORKERS = 8 };
static void *lazy_worker(void *raw) {
  LazyWorker *w = raw;
  for (size_t chunk; !w->failed && (chunk = atomic_fetch_add(w->next, LAZY_CHUNK)) < w->span_count;) {
    size_t end = chunk + LAZY_CHUNK < w->span_count ? chunk + LAZY_CHUNK : w->span_count;
    for (size_t k = chunk; k < end && !w->failed; ++k) {
      w->first[k] = w->found_count;
      w->owner[k] = w->id;
#define LAZY_FOUND(id)                                                                    \
  do {                                                                                    \
    if (w->seen[id] == (uint32_t)k + 1) break;                                            \
    w->seen[id] = (uint32_t)k + 1;                                                        \
    if (w->found_count == w->found_capacity) {                                            \
      uint32_t capacity = w->found_capacity ? 2 * w->found_capacity : 4096;               \
      uint32_t *grown = realloc(w->found, capacity * sizeof(*grown));                     \
      if (!grown) { w->failed = true; break; }                                            \
      w->found = grown; w->found_capacity = capacity;                                     \
    }                                                                                     \
    w->found[w->found_count++] = id;                                                      \
  } while (0)
      LAZY_WORDS(w->s, w->a, w->index, w->filter, w->spans[k], LAZY_FOUND);
#undef LAZY_FOUND
      w->count[k] = w->found_count - w->first[k];
    }
  }
  ast_type_hashes_reset();
  return NULL;
}
static void lazy_pool_fn(void *raw, unsigned id, unsigned total) {
  (void)total;
  LazyWorker *w = raw;
  lazy_worker(&w[id]);
}
#endif
static unsigned lazy_workers(const DynSource *s, size_t spans) {
#ifdef _WIN32
  (void)s; (void)spans;
  return 1;
#else
  /* Budgeted analysis charges work in order on one context. */
  if (s->context.work || spans < 256) return 1;
  unsigned online = dyn_pool_online();
  return online < 2 ? 1 : online > LAZY_WORKERS ? LAZY_WORKERS : online;
#endif
}
/* Spans [0, functions) are function bodies by id (empty: none), the rest
   other declarations, which are roots. Adds what they reach to queue[0,
   *count), which holds the reachable functions so far. False: nothing
   changed, scan serially. */
static bool lazy_reachable_parallel(const DynSource *s, DynAstProgram *a, DynNameIndex *index,
                                    const LazyFilter *filter, const DynSpan *spans,
                                    size_t span_count, size_t functions, bool *reachable, uint32_t *queue,
                                    size_t *count, unsigned workers) {
#ifdef _WIN32
  (void)s; (void)a; (void)index; (void)filter; (void)spans; (void)span_count; (void)functions; (void)reachable; (void)queue;
  (void)count; (void)workers;
  return false;
#else
  /* Build the index now, so the workers only read it. */
  (void)ast_find_function(index, a, (DynSpan){0}, s);
  if (a->allocation_failed || workers > LAZY_WORKERS) return false;
  LazyWorker w[LAZY_WORKERS];
  atomic_size_t next;
  atomic_init(&next, 0);
  uint32_t *first = malloc(span_count * sizeof(uint32_t)), *runs = malloc(span_count * sizeof(uint32_t));
  uint8_t *owner = malloc(span_count);
  bool ok = first && runs && owner;
  for (unsigned i = 0; i < workers; ++i) {
    w[i] = (LazyWorker){.s = s, .a = a, .index = index, .filter = filter, .spans = spans, .span_count = span_count,
                        .next = &next, .first = first, .count = runs, .owner = owner, .id = (uint8_t)i,
                        .seen = ok ? calloc(functions ? functions : 1, sizeof(uint32_t)) : NULL};
    ok = ok && w[i].seen;
  }
  if (ok) dyn_pool_run(lazy_pool_fn, w, workers);
  for (unsigned i = 0; ok && i < workers; ++i) ok = !w[i].failed;
  if (ok) {
#define LAZY_REACH(id)               \
  do {                               \
    if (!reachable[id]) {            \
      reachable[id] = true;          \
      queue[(*count)++] = id;        \
    }                                \
  } while (0)
    for (size_t k = functions; k < span_count; ++k)
      for (uint32_t j = 0; j < runs[k]; ++j) LAZY_REACH(w[owner[k]].found[first[k] + j]);
    for (size_t at = 0; at < *count; ++at) {
      size_t k = queue[at];
      if (!spans[k].end_byte) continue;
      for (uint32_t j = 0; j < runs[k]; ++j) LAZY_REACH(w[owner[k]].found[first[k] + j]);
    }
#undef LAZY_REACH
  }
  for (unsigned i = 0; i < workers; ++i) { free(w[i].seen); free(w[i].found); }
  free(first); free(runs); free(owner);
  return ok;
#endif
}
static bool *lazy_reachable(const DynSource *s, DynAstProgram *a, DynNameIndex *index) {
  size_t functions = a->function_count ? a->function_count : 1;
  bool *reachable = calloc(functions, sizeof(bool));
  uint32_t *queue = malloc(functions * sizeof(uint32_t));
  /* Bodies by function id, then the other declarations. */
  DynSpan *spans = calloc(functions + a->compact_declaration_count, sizeof(DynSpan));
  LazyFilter *filter = calloc(1, sizeof(*filter));
  if (!reachable || !queue || !spans) {
    free(reachable); free(queue); free(spans); free(filter);
    return NULL;
  }
  if (filter)
    for (uint32_t i = 0; i < a->function_count; ++i) {
      DynSpan name = a->functions[i].name;
      lazy_filter_add(filter, s->text + name.start_byte, name.end_byte - name.start_byte);
    }
  size_t count = 0, roots = functions;
  for (uint32_t i = 0; i < a->compact_declaration_count; ++i) {
    CompactNode d = compact_first(compact_declaration(a, i));
    DynSpan span = compact_span(d);
    if (compact_kind(d) != SRC_FN && compact_kind(d) != SRC_EXTERN_FN) {
      spans[roots++] = span;
      continue;
    }
    uint32_t id = ast_find_function(index, a, compact_span(compact_field(d, EXP_ROLE_NAME)), s);
    if (id == UINT32_MAX) continue;
    spans[id] = span;
    if ((!lazy_text_in_library(s, span) || ast_compact_flag(d, EXP_EXPORT)) && !reachable[id]) {
      reachable[id] = true;
      queue[count++] = id;
    }
  }
  unsigned workers = lazy_workers(s, roots);
  if (workers < 2 ||
      !lazy_reachable_parallel(s, a, index, filter, spans, roots, functions, reachable, queue, &count, workers)) {
    for (size_t k = functions; k < roots; ++k) lazy_scan(s, a, index, filter, spans[k], reachable, queue, &count);
    for (size_t next = 0; next < count; ++next)
      if (spans[queue[next]].end_byte)
        lazy_scan(s, a, index, filter, spans[queue[next]], reachable, queue, &count);
  }
  /* Keep std/console's lean *_plain fast-path siblings available whenever
     console.print/println/eprint/eprintln is reachable so IR lowering can
     specialize plain literal templates without pulling in core/fmt's parser. */
  size_t plain_start = count;
  for (size_t i = 0; i < a->function_count; ++i) {
    DynSpan nspan = a->functions[i].name;
    if (!reachable[i] || nspan.end_byte <= nspan.start_byte) continue;
    const char *n = s->text + nspan.start_byte;
    size_t nlen = nspan.end_byte - nspan.start_byte;
    const char *sibling = (nlen == 7 && !memcmp(n, "println", 7)) ? "println_plain"
                        : (nlen == 5 && !memcmp(n, "print", 5)) ? "print_plain"
                        : (nlen == 8 && !memcmp(n, "eprintln", 8)) ? "eprintln_plain"
                        : (nlen == 6 && !memcmp(n, "eprint", 6)) ? "eprint_plain" : NULL;
    if (!sibling) continue;
    size_t slen = strlen(sibling);
    for (size_t j = 0; j < a->function_count; ++j) {
      DynSpan jspan = a->functions[j].name;
      if (!reachable[j] && a->functions[j].module_owner == a->functions[i].module_owner &&
          jspan.end_byte - jspan.start_byte == slen &&
          !memcmp(s->text + jspan.start_byte, sibling, slen)) {
        reachable[j] = true;
        queue[count++] = (uint32_t)j;
      }
    }
  }
  for (size_t next = plain_start; next < count; ++next)
    if (spans[queue[next]].end_byte)
      lazy_scan(s, a, index, filter, spans[queue[next]], reachable, queue, &count);
  free(filter);
  free(queue);
  free(spans);
  return reachable;
}
static void compact_prescan_fn_literals(CompactNode node, const DynSource *s, DynAstProgram *a,
                                        unsigned *errors, uint32_t enclosing_fn_plus1,
                                        BodyJob **jobs, size_t *count, size_t *cap, unsigned depth) {
  if (compact_null(node) || depth > 512) return;
  uint16_t k = compact_kind(node);
  /* Comptime #if/#for/#case bodies are deferred until sema; do not eagerly register fn literals inside them. */
  if ((k == SRC_IF || k == SRC_FOR || k == SRC_CASE) && ast_compact_flag(node, EXP_COMPTIME))
    return;
  if (k == EXP_FN_LITERAL) {
    CompactNode block = compact_none();
    uint32_t fn_id = ast_compact_register_fn_literal(node, s, a, errors, enclosing_fn_plus1, &block);
    if (fn_id == UINT32_MAX) return;
    if (a->anon_fn_count == a->anon_fn_capacity) {
      size_t nc = a->anon_fn_capacity ? a->anon_fn_capacity * 2 : 16;
      uint32_t *p = realloc(a->anon_fn_ids, nc * sizeof(*p));
      if (!p) { a->allocation_failed = true; return; }
      a->anon_fn_ids = p;
      a->anon_fn_capacity = nc;
    }
    a->anon_fn_ids[a->anon_fn_count++] = fn_id;
    if (*count == *cap) {
      size_t nc = *cap ? *cap * 2 : 16;
      BodyJob *nj = realloc(*jobs, nc * sizeof(*nj));
      if (!nj) { a->allocation_failed = true; return; }
      *jobs = nj;
      *cap = nc;
    }
    (*jobs)[(*count)++] = (BodyJob){fn_id, block, 0, 0};
    compact_prescan_fn_literals(block, s, a, errors, fn_id + 1, jobs, count, cap, depth + 1);
    return;
  }
  for (CompactNode c = compact_first(node); !compact_null(c); c = compact_next(c))
    compact_prescan_fn_literals(c, s, a, errors, enclosing_fn_plus1, jobs, count, cap, depth + 1);
}
void ast_compact_lower_function_bodies(const DynSource *s,
                                  DynAstProgram *a, unsigned *errors,
                                  const char *owner_key, DynNameIndex *index, bool lazy) {
  uint64_t wanted = ast_owner_key_value(owner_key);
  bool *reachable = lazy && !owner_key ? lazy_reachable(s, a, index) : NULL;
  size_t job_cap = a->compact_declaration_count ? a->compact_declaration_count : 1;
  BodyJob *jobs = calloc(job_cap, sizeof(*jobs));
  if (!jobs) {
    a->allocation_failed = true;
    return;
  }
  size_t count = 0;
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode d = compact_first(compact_declaration(a, i));
    if ((compact_kind(d) != SRC_FN) && (compact_kind(d) != SRC_EXTERN_FN))
      continue;
    CompactNode name = compact_field(d, EXP_ROLE_NAME);
    uint32_t id = ast_find_function(index, a, compact_span(name), s);
    if (id == UINT32_MAX)
      continue;
    if (a->functions[id].foreign || a->functions[id].is_generic)
      continue;
    if ((owner_key && a->functions[id].module_owner != wanted) || (reachable && !reachable[id])) {
      a->functions[id].interface_only = true;
      continue;
    }
    CompactNode block = {0};
    for (CompactNode c = compact_child(d, 0); !compact_null(c); c = compact_next(c)) {
      if (!(compact_kind(c) != SRC_BLOCK)) {
        block = c;
        break;
      }
    }
    if (count == job_cap) {
      size_t nc = job_cap * 2;
      BodyJob *nj = realloc(jobs, nc * sizeof(*nj));
      if (!nj) { a->allocation_failed = true; free(jobs); free(reachable); return; }
      jobs = nj;
      job_cap = nc;
    }
    jobs[count++] = (BodyJob){id, block, 0, 0};
  }
  /* Pre-register inline function literals inside function bodies before parallel
     lowering so worker threads only emit DYN_EXPR_FUNCTION references. */
  size_t top_count = count;
  for (size_t i = 0; i < top_count; ++i)
    if (jobs[i].block.tree && jobs[i].block.tree->has_fn_literal)
      compact_prescan_fn_literals(jobs[i].block, s, a, errors, jobs[i].function + 1,
                                  &jobs, &count, &job_cap, 0);
  /* Workers lower bodies on private copies and merge by id, so every struct
     instance must exist before they start. */
  unsigned workers = body_workers(s, count);
  if (!compact_create_instances_parallel(jobs, count, workers, s, a))
    for (size_t i = 0; i < count; ++i)
      compact_create_instances(jobs[i].block, s, a, 0);
  if (workers < 2 || !body_parallel(s, a, jobs, count, workers))
    for (size_t i = 0; i < count; ++i)
      ast_compact_block(jobs[i].block, s, a, errors, 0, &a->functions[jobs[i].function].body_start,
                    &a->functions[jobs[i].function].body_count);
  for (size_t i = 0; i < count; ++i) {
    const DynAstFn *fn = &a->functions[jobs[i].function];
    if (fn->is_main) {
      a->span = fn->span;
      a->name = fn->name;
      a->parameter_count = fn->param_count;
      a->has_return_type = fn->return_type != DYN_TYPE_VOID;
      a->body_start = fn->body_start;
      a->body_count = fn->body_count;
    }
  }
  free(jobs);
  free(reachable);
}

#undef compact_report
