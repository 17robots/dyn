/* Ordered declaration phases for complete compact source partitions. Semantic
   interning, name resolution, layout and diagnostics remain shared with ast.c. */
#define compact_report(n,s,e,m) _Generic((n), CompactNode: compact_diagnostic, DynSpan: diagnostic_span)((n),(s),(e),(m))
static uint32_t compact_decl_align(CompactNode wrapper, const DynSource *s,
                                   DynAstProgram *a, unsigned *errors) {
  CompactNode d = compact_first(wrapper);
  CompactNode al = compact_null(d) ? d : compact_next(d);
  if (compact_null(al) || compact_kind(al) != SRC_ALIGN) return 0;
  CompactNode expr = compact_child(al, 0);
  uint64_t value = 0;
  unsigned remaining = 4096;
  if (compact_null(expr) ||
      !compact_extent(compact_unwrap(expr), s, a, &value, 0, &remaining)) {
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
static bool compact_add_enum_names(const DynSource *s, DynAstProgram *a,
                           unsigned *errors) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    bool is_public = compact_flag(wrapper, EXP_PUBLIC);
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
    if (report_reserved_name(ns, s, errors)) continue;
    if (find_enum(a, ns, s) != UINT32_MAX) {
      compact_report(name, s, errors, "duplicate enum declaration");
      continue;
    }
    if (a->enum_count >= DYN_TYPE_POINTER_BASE - DYN_TYPE_ENUM_BASE) {
      compact_report(d, s, errors, "enum type capacity exceeded");
      return false;
    }
    if (!reserve_enum(a)) {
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
                                      .nocopy = compact_flag(d, EXP_NOCOPY),
                                      .is_public = is_public,
                                      .module_owner = declaration_owner(ns, s),
                                      .is_template = template_parameters != 0,
                                      .template_node = compact_reference(d),
                                      .type_param_count = template_parameters};
    for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) en_decl.type_defaults[k] = DYN_TYPE_INFER;
    a->enums[a->enum_count++] = en_decl;
  }
  return true;
}
static bool compact_add_struct_names(const DynSource *s, DynAstProgram *a,
                             unsigned *errors) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    bool is_public = compact_flag(wrapper, EXP_PUBLIC);
    CompactNode d = compact_first(wrapper);
    if ((compact_kind(d) != SRC_STRUCT))
      continue;
    CompactNode name = compact_child(d, 0);
    DynSpan ns = compact_span(name);
    if (report_reserved_name(ns, s, errors)) continue;
    if (find_struct(a, ns, s) != UINT32_MAX) {
      compact_report(name, s, errors, "duplicate struct declaration");
      continue;
    }
    if (a->struct_count >= DYN_TYPE_ENUM_BASE - DYN_TYPE_STRUCT_BASE) {
      compact_report(d, s, errors, "struct type capacity exceeded");
      return false;
    }
    if (!reserve_struct(a)) {
      compact_report(d, s, errors, "out of memory");
      return false;
    }
    bool packed = compact_flag(d, EXP_PACKED);
    bool is_union = compact_flag(d, EXP_UNION);
    bool nocopy = compact_flag(d, EXP_NOCOPY);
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
                                          .module_owner = declaration_owner(ns, s)};
    for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) st_decl.type_defaults[k] = DYN_TYPE_INFER;
    a->structs[a->struct_count++] = st_decl;
  }
  return true;
}
static void compact_resolve_template_defaults(DynAstProgram *a, uint32_t id,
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
    DynType declared = scope_type(a, pname, s, true);
    if (declared == DYN_TYPE_ERROR) continue;
    a->scope_explicit[declared - DYN_TYPE_PARAM_BASE] = true;
    CompactNode next = compact_next(c);
    if (!compact_null(next) && compact_kind(next) == EXP_TYPE_DEFAULT) {
      saw_default = true;
      uint32_t cur_scope = a->scope_count;
      a->scope_count = param_index;
      a->type_param_error = NULL;
      DynType def_type = compact_type(compact_first(next), s, a);
      a->scope_count = cur_scope;
      if (def_type == DYN_TYPE_ERROR && errors) {
        if (a->type_param_error)
          compact_report(compact_first(next), s, errors, a->type_param_error);
        else
          compact_report_unknown_type(next, s, errors, "unknown default type argument");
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
static bool compact_add_alias_names(const DynSource *s, DynAstProgram *a,
                            unsigned *errors) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    bool is_public = compact_flag(wrapper, EXP_PUBLIC);
    CompactNode d = compact_first(wrapper);
    if ((compact_kind(d) != SRC_ALIAS))
      continue;
    CompactNode name = compact_child(d, 0), type = compact_child(d, 1);
    DynSpan ns = compact_span(name);
    if (find_alias(a, ns, s) != UINT32_MAX ||
        find_struct(a, ns, s) != UINT32_MAX) {
      compact_report(name, s, errors, "duplicate type declaration");
      continue;
    }
    if (a->alias_count >= DYN_TYPE_PARAM_BASE - DYN_TYPE_DISTINCT_BASE) {
      compact_report(d, s, errors, "alias type capacity exceeded");
      return false;
    }
    if (!reserve_alias(a)) {
      compact_report(d, s, errors, "out of memory");
      return false;
    }
    bool distinct = compact_flag(d, EXP_DISTINCT);
    a->aliases[a->alias_count++] =
        (DynAstAlias){.name = ns,
                      .target = DYN_TYPE_ERROR,
                      .compact_type = compact_reference(type),
                      .distinct = distinct,
                      .nocopy = compact_flag(d, EXP_NOCOPY),
                      .is_public = is_public,
                      .module_owner = declaration_owner(ns, s)};
  }
  uint32_t base_enums = (uint32_t)a->enum_count;
  uint32_t base_structs = (uint32_t)a->struct_count;
  for (uint32_t i = 0; i < base_enums; ++i)
    if (a->enums[i].is_template) compact_resolve_template_defaults(a, i, true, s, errors);
  for (uint32_t i = 0; i < base_structs; ++i)
    if (a->structs[i].is_template) compact_resolve_template_defaults(a, i, false, s, errors);
  /* Pre-create the all-defaults instance of any template whose every parameter
     has a default, so parallel body workers find it already interned. */
  for (uint32_t i = 0; i < base_enums; ++i)
    if (a->enums[i].is_template && a->enums[i].type_defaults[0] != DYN_TYPE_INFER) {
      DynType args[DYN_MAX_TYPE_PARAMS];
      for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) args[k] = DYN_TYPE_INFER;
      (void)compact_fill_template_defaults(a, i, true, s, args);
    }
  for (uint32_t i = 0; i < base_structs; ++i)
    if (a->structs[i].is_template && a->structs[i].type_defaults[0] != DYN_TYPE_INFER) {
      DynType args[DYN_MAX_TYPE_PARAMS];
      for (uint32_t k = 0; k < DYN_MAX_TYPE_PARAMS; ++k) args[k] = DYN_TYPE_INFER;
      (void)compact_fill_template_defaults(a, i, false, s, args);
    }
  for (uint32_t i = 0; i < a->alias_count; ++i)
    if (resolve_alias(a, i, s) == DYN_TYPE_ERROR)
      compact_report(a->aliases[i].name, s, errors, "invalid or cyclic type alias");
  return true;
}
static bool compact_add_struct_fields(const DynSource *s, DynAstProgram *a,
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
        DynType declared = scope_type(a, parameter, s, true);
        if (declared == DYN_TYPE_ERROR)
          compact_report(m, s, errors, "duplicate or too many type parameters");
        else
          a->scope_explicit[declared - DYN_TYPE_PARAM_BASE] = true;
      }
      if ((compact_kind(m) != SRC_STRUCT_MEMBER))
        continue;
      CompactNode tq = {0}, bw = {0}, init = {0};
      for (CompactNode c = compact_first(m); !compact_null(c); c = compact_next(c)) {
        uint16_t ck = compact_kind(c);
        /* The initializer is the one operand that is not the name, type, or bitwidth;
           a value identifier stays wrapped in primary. */
        if (ck == SRC_QUALIFIER)
          tq = c;
        else if (ck == SRC_BITWIDTH)
          bw = c;
        else if ((ck != EXP_NAME || compact_flag(c, EXP_PRIMARY)))
          init = c;
      }
      a->type_param_error = NULL;
      DynType type = compact_null(tq)
                         ? DYN_TYPE_ERROR
                         : compact_type(compact_child(tq, 0), s, a);
      st = &a->structs[struct_id]; /* an instance may have moved the table */
      if (type == DYN_TYPE_ERROR) {
        if (a->type_param_error)
          compact_report(compact_child(tq, 0), s, errors, a->type_param_error);
        else
          compact_report_unknown_type(tq, s, errors, "unknown or unsupported struct field type");
      }
      uint8_t bit_width = 0;
      if (!compact_null(bw)) {
        if (!st->packed || st->is_union) {
          compact_report(bw, s, errors, "bitfields are only allowed in packed structs");
        } else {
          uint64_t width_val = 0;
          unsigned remaining = 4096;
          CompactNode bw_expr = compact_child(bw, 0);
          if (compact_null(bw_expr) ||
              !compact_extent(compact_unwrap(bw_expr), s, a, &width_val, 0, &remaining)) {
            compact_report(bw, s, errors, "bitfield width must be a constant positive integer");
          } else {
            DynType base = type;
            unsigned depth = 0;
            while (dyn_type_is_distinct(base) && depth++ < 64 &&
                   base - DYN_TYPE_DISTINCT_BASE < a->alias_count)
              base = a->aliases[base - DYN_TYPE_DISTINCT_BASE].target;
            if (dyn_type_is_enum(base) && base - DYN_TYPE_ENUM_BASE < a->enum_count &&
                !a->enums[base - DYN_TYPE_ENUM_BASE].has_payload)
              base = a->enums[base - DYN_TYPE_ENUM_BASE].tag_type;
            unsigned max_bits = 0;
            if (base == DYN_TYPE_BOOL) max_bits = 1;
            else if (base == DYN_TYPE_I8 || base == DYN_TYPE_U8) max_bits = 8;
            else if (base == DYN_TYPE_I16 || base == DYN_TYPE_U16) max_bits = 16;
            else if (base == DYN_TYPE_I32 || base == DYN_TYPE_U32) max_bits = 32;
            else if (base == DYN_TYPE_I64 || base == DYN_TYPE_U64) max_bits = 64;
            else if (base == DYN_TYPE_ISIZE || base == DYN_TYPE_USIZE)
              max_bits = dyn_target_pointer_bytes(dyn_context_target(&s->context)) * 8;
            if (!max_bits) {
              compact_report(bw, s, errors, "bitfield type must be bool, an integer, or a plain enum");
            } else if (width_val == 0 || width_val > max_bits) {
              compact_report(bw, s, errors, "bitfield width must be between 1 and the bit width of its type");
            } else {
              bit_width = (uint8_t)width_val;
            }
          }
        }
      }
      for (CompactNode c = compact_first(m); !compact_null(c); c = compact_next(c)) {
        if (compact_kind(c) != EXP_NAME || compact_flag(c, EXP_PRIMARY))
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
        if (!reserve_field(a)) {
          compact_report(c, s, errors, "out of memory");
          return false;
        }
        DynAstField field = {.name = name, .type = type, .bit_width = bit_width, .default_value = DYN_NO_EXPR};
        if (!compact_null(init)) {
          if (st->is_union) {
            compact_report(init, s, errors, "union fields cannot have default values");
          } else {
            field.has_default = true;
            field.default_value = compact_expr(init, s, a, errors);
            st = &a->structs[struct_id];
          }
        }
        a->fields[a->field_count++] = field;
        ++st->field_count;
      }
    }
    a->scope_count = 0;
    a->declaring_generic = false;
  }
  return true;
}
static bool dyn_type_tag_signed(DynType t) {
  return t == DYN_TYPE_I8 || t == DYN_TYPE_I16 || t == DYN_TYPE_I32 ||
         t == DYN_TYPE_I64 || t == DYN_TYPE_ISIZE;
}
static bool compact_add_enum_variants(const DynSource *s, DynAstProgram *a,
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
        en->tag_type = compact_type(c, s, a);
        en = &a->enums[enum_id];
        continue;
      }
      if (!saw_name && !(k != EXP_NAME)) {
        saw_name = true;
        continue;
      }
      if (k == EXP_TYPE_PARAMETER) {
        DynSpan parameter = compact_span(c);
        DynType declared = scope_type(a, parameter, s, true);
        if (declared == DYN_TYPE_ERROR)
          compact_report(c, s, errors, "duplicate or too many type parameters");
        else
          a->scope_explicit[declared - DYN_TYPE_PARAM_BASE] = true;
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
          if (!compact_extent(operand, s, a, &explicit_value, 0, &remaining)) {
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
        payload = compact_type(compact_child(part, 0), s, a);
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
      if (!reserve_variant(a)) {
        if (vbuf != local_variants) free(vbuf);
        compact_report(d, s, errors, "out of memory");
        return false;
      }
      a->variants[a->variant_count++] = vbuf[q];
    }
    en->variant_count = vcount;
    if (vbuf != local_variants) free(vbuf);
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
static bool compact_add_globals(const DynSource *s, DynAstProgram *a,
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
    else if ((ck != EXP_NAME || compact_flag(c, EXP_PRIMARY)))
      *init = c;
  }
  return true;
}
#endif
static bool compact_add_globals_with(const DynSource *s, DynAstProgram *a, unsigned *errors, DynNameIndex *globals,
                                     GlobalRuns *runs) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    bool is_public = compact_flag(wrapper, EXP_PUBLIC);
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
    if (report_reserved_name(ns, s, errors)) continue;
    if (find_global(globals, a, ns, s) != UINT32_MAX ||
        find_struct(a, ns, s) != UINT32_MAX) {
      compact_report(name, s, errors, "duplicate declaration name");
      continue;
    }
    for (CompactNode c = compact_child(v, 1); !compact_null(c); c = compact_next(c)) {
      uint16_t ck = compact_kind(c);
      if (ck == SRC_QUALIFIER || ck == EXP_TYPE)
        tq = c;
      else if ((ck != EXP_NAME || compact_flag(c, EXP_PRIMARY)))
        init = c;
    }
    CompactNode written_type = compact_null(tq)
                                   ? (CompactNode){0}
                                   : (!(compact_kind(tq) != SRC_QUALIFIER) ? compact_child(tq, 0) : tq);
    bool type_reported = false;
    a->type_param_error = NULL;
    DynType type = compact_null(tq)
                       ? DYN_TYPE_INFER
                       : compact_type_for_init(written_type, init, !foreign && !compact_null(init),
                                               s, a, errors, &type_reported);
    if (type == DYN_TYPE_ERROR && !type_reported) {
      if (a->type_param_error)
        compact_report(written_type, s, errors, a->type_param_error);
      else
        compact_report_unknown_type(written_type, s, errors, "unknown type in global declaration");
    }
    if (!is_const && !compact_null(init) && compact_kind(compact_unwrap(init)) == EXP_ARRAY &&
        compact_count(compact_unwrap(init)) == 0)
      compact_report(init, s, errors,
                     "a declaration without an initializer is already zero; drop '= []'");
    if (!reserve_global(a)) {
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
        .is_thread_local = !foreign && !is_const && compact_flag(v, EXP_THREAD_LOCAL),
        .module_owner = declaration_owner(ns, s),
        .explicit_align = explicit_align};
  }
  return true;
}
static bool compact_add_asserts(const DynSource *s, DynAstProgram *a, unsigned *errors) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode d = compact_first(compact_declaration(a, i));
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
        .condition = compact_expr(compact_child(d, 0), s, a, errors)};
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
static int compact_tie_param_index(CompactNode n, const DynSource *s,
                                   const DynSpan *pnames, uint32_t pcount) {
  for (unsigned step = 0; !compact_null(n) && step < 16; ++step) {
    unsigned k = compact_kind(n);
    if (k == EXP_NAME) {
      DynSpan sp = compact_span(n);
      size_t len = sp.end_byte - sp.start_byte;
      for (uint32_t i = 0; i < pcount; ++i) {
        size_t plen = pnames[i].end_byte - pnames[i].start_byte;
        if (plen == len && !memcmp(s->text + pnames[i].start_byte, s->text + sp.start_byte, len))
          return (int)i;
      }
      return -1;
    }
    if (k == EXP_FIELD || k == EXP_INDEX || k == EXP_SLICE || k == EXP_DEREF ||
        k == EXP_GROUP || k == EXP_PREFIX || k == EXP_CAST) {
      n = compact_child(n, k == EXP_CAST ? 1 : 0);
      continue;
    }
    break;
  }
  return -1;
}
static void compact_scan_ties_walk(CompactNode node, const DynSource *s,
                                   const DynSpan *pnames, uint32_t pcount,
                                   DynAstFn *fn, unsigned depth) {
  if (compact_null(node) || depth > 64 || fn->tie_count >= 16) return;
  if (compact_kind(node) == EXP_TIE) {
    const ExpNode *en = &node.tree->nodes[node.id];
    bool is_ret = en->operator_length > 0;
    CompactNode c0 = compact_child(node, 0);
    CompactNode c1 = compact_child(node, 1);
    if (is_ret) {
      int dep = compact_tie_param_index(c0, s, pnames, pcount);
      if (dep >= 0 && dep < 255) {
        fn->ties[fn->tie_count].kind = 1;
        fn->ties[fn->tie_count].owner_param = 0;
        fn->ties[fn->tie_count].dep_param = (uint8_t)dep;
        fn->ties[fn->tie_count].flags = 0;
        ++fn->tie_count;
      }
    } else if (!compact_null(c1)) {
      int own = compact_tie_param_index(c0, s, pnames, pcount);
      int dep = compact_tie_param_index(c1, s, pnames, pcount);
      if (own >= 0 && own < 255 && dep >= 0 && dep < 255) {
        fn->ties[fn->tie_count].kind = 2;
        fn->ties[fn->tie_count].owner_param = (uint8_t)own;
        fn->ties[fn->tie_count].dep_param = (uint8_t)dep;
        fn->ties[fn->tie_count].flags = 0;
        ++fn->tie_count;
      }
    } else {
      int dep = compact_tie_param_index(c0, s, pnames, pcount);
      if (dep >= 0 && dep < 255) {
        fn->ties[fn->tie_count].kind = 0;
        fn->ties[fn->tie_count].owner_param = 0;
        fn->ties[fn->tie_count].dep_param = (uint8_t)dep;
        fn->ties[fn->tie_count].flags = 0;
        ++fn->tie_count;
      }
    }
    return;
  }
  for (CompactNode c = compact_first(node); !compact_null(c); c = compact_next(c))
    compact_scan_ties_walk(c, s, pnames, pcount, fn, depth + 1);
}
static bool span_mentions_tie(const DynSource *s, DynSpan span) {
  if (!s || !s->text || span.end_byte <= span.start_byte + 3 || span.end_byte > s->length)
    return false;
  const char *p = s->text + span.start_byte;
  size_t rem = (size_t)(span.end_byte - span.start_byte);
  while (rem >= 4) {
    const char *hit = memchr(p, '#', rem - 3);
    if (!hit) return false;
    if (hit[1] == 't' && hit[2] == 'i' && hit[3] == 'e') return true;
    rem -= (size_t)(hit - p) + 1;
    p = hit + 1;
  }
  return false;
}
static void compact_scan_fn_ties(CompactNode fn_node, const DynSource *s,
                                 const DynSpan *pnames, uint32_t pcount, DynAstFn *fn) {
  if (!pcount) return;
  for (CompactNode c = compact_child(fn_node, 0); !compact_null(c); c = compact_next(c)) {
    if (compact_kind(c) == SRC_BLOCK) {
      if (span_mentions_tie(s, compact_span(c)))
        compact_scan_ties_walk(c, s, pnames, pcount, fn, 0);
      break;
    }
  }
}
static bool compact_add_generic(const DynSource *s, DynAstProgram *a, unsigned *errors,
                        CompactNode d, DynSpan ns, bool is_public, uint32_t explicit_align) {
  size_t parameter_capacity = 0;
  for (CompactNode c = compact_first(d); !compact_null(c); c = compact_next(c))
    if (compact_kind(c) == SRC_FN_PARAM) parameter_capacity += compact_count(c);
  if (!reserve_generic(a, parameter_capacity)) {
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
      DynType param = scope_type(a, name, s, true);
      if (param == DYN_TYPE_ERROR) {
        compact_report(c, s, errors, "duplicate or too many type parameters");
        ok = false;
      } else {
        uint32_t pidx = param - DYN_TYPE_PARAM_BASE;
        a->scope_explicit[pidx] = true;
        CompactNode next = compact_next(c);
        if (!compact_null(next) && compact_kind(next) == EXP_TYPE_DEFAULT) {
          uint32_t cur_scope = a->scope_count;
          a->scope_count = pidx;
          a->type_param_error = NULL;
          DynType def_type = compact_type(compact_first(next), s, a);
          a->scope_count = cur_scope;
          if (def_type == DYN_TYPE_ERROR) {
            if (a->type_param_error)
              compact_report(compact_first(next), s, errors, a->type_param_error);
            else
              compact_report_unknown_type(next, s, errors, "unknown default type argument");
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
      DynType type = compact_type(written_type, s, a);
      if (type == DYN_TYPE_ERROR) {
        if (a->type_param_error)
          compact_report(written_type, s, errors, a->type_param_error);
        else
          compact_report_unknown_type(written_type, s, errors, "unknown type in parameter");
        ok = false;
      } else if (type == DYN_TYPE_VOID) {
        compact_report(written_type, s, errors, "parameter requires a non-void type");
        ok = false;
      }
      g.variadic = true;
      g.variadic_name = compact_span(compact_field(c, EXP_ROLE_NAME));
      g.variadic_pattern = type;
    } else if (!(kind != SRC_FN_PARAM)) {
      CompactNode qualifier = compact_last(c);
      CompactNode written_type = compact_child(qualifier, 0);
      a->type_param_error = NULL;
      DynType type = compact_type(written_type, s, a);
      if (type == DYN_TYPE_ERROR) {
        if (a->type_param_error)
          compact_report(written_type, s, errors, a->type_param_error);
        else
          compact_report_unknown_type(written_type, s, errors, "unknown type in parameter");
        ok = false;
      }
      for (CompactNode q = compact_child(c, 0); !compact_null(q); q = compact_next(q)) {
        if ((compact_kind(q) != EXP_NAME))
          continue;
        a->generic_params[a->generic_param_count++] =
            (DynAstGenericParam){.name = compact_span(q), .pattern = type};
        ++g.param_count;
      }
    } else if (!(kind != EXP_TYPE)) {
      a->type_param_error = NULL;
      g.return_pattern = compact_type(c, s, a);
      if (g.return_pattern == DYN_TYPE_ERROR) {
        if (a->type_param_error)
          compact_report(c, s, errors, a->type_param_error);
        else
          compact_report_unknown_type(c, s, errors, "unknown type in return signature");
        ok = false;
      }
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
  a->generics[a->generic_count] = g;
  DynAstFn gfn = (DynAstFn){
      .span = compact_span(d), .name = ns, .link_name = ns,
      .in_region = g_in_region, .region_name = g_region_name, .region_local_id = UINT32_MAX,
      .return_type = DYN_TYPE_VOID, .param_start = (uint32_t)a->param_count,
      .is_public = is_public, .interface_only = true, .is_generic = true,
      .generic = (uint32_t)a->generic_count++,
      .module_owner = declaration_owner(ns, s),
      .explicit_align = explicit_align};
  if (g.param_count > 0 && g.param_count <= 64) {
    DynSpan gpnames[64];
    uint32_t gpcount = 0;
    for (uint32_t pi = 0; pi < g.param_count; ++pi) {
      if (!a->generic_params[g.param_start + pi].is_type)
        gpnames[gpcount++] = a->generic_params[g.param_start + pi].name;
    }
    compact_scan_fn_ties(d, s, gpnames, gpcount, &gfn);
  }
  a->functions[a->function_count++] = gfn;
  return ok;
}
static bool compact_add_function_signatures(const DynSource *s,
                                    DynAstProgram *a, unsigned *errors, DynNameIndex *index,
                                    DynNameIndex *globals) {
  for (uint32_t i = 0; i < a->compact_declaration_count && dyn_work_step(&s->context, 1); ++i) {
    CompactNode wrapper = compact_declaration(a, i);
    bool is_public = compact_flag(wrapper, EXP_PUBLIC);
    CompactNode d = compact_first(wrapper);
    bool foreign = !(compact_kind(d) != SRC_EXTERN_FN);
    if ((compact_kind(d) != SRC_FN) && !foreign)
      continue;
    CompactNode name = compact_field(d, EXP_ROLE_NAME);
    DynSpan ns = compact_span(name);
    if (report_reserved_name(ns, s, errors)) continue;
    if (find_function(index, a, ns, s) != UINT32_MAX ||
        find_struct(a, ns, s) != UINT32_MAX ||
        find_global(globals, a, ns, s) != UINT32_MAX) {
      compact_report(name, s, errors, "duplicate declaration name");
      continue;
    }
    if (!reserve_function(a)) {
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
                   .module_owner = declaration_owner(ns, s),
                   .explicit_align = explicit_align};
    CompactNode link_name = compact_field(d, EXP_ROLE_LINK_NAME);
    fn.link_name = compact_null(link_name)
                       ? ns
                       : (DynSpan){compact_span(link_name).start_byte + 1,
                                   compact_span(link_name).end_byte - 1};
    fn.exported = compact_flag(d, EXP_EXPORT);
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
        CompactNode tq = {0};
        for (CompactNode q = compact_child(c, 0); !compact_null(q); q = compact_next(q)) {
          if (!(compact_kind(q) != SRC_QUALIFIER))
            tq = q;
        }
        a->type_param_error = NULL;
        DynType type = compact_null(tq)
                           ? DYN_TYPE_ERROR
                           : compact_type(compact_child(tq, 0), s, a);
        if (type == DYN_TYPE_ERROR) {
          if (a->type_param_error)
            compact_report(compact_null(tq) ? c : compact_child(tq, 0), s, errors, a->type_param_error);
          else
            compact_report_unknown_type(compact_null(tq) ? c : compact_child(tq, 0), s, errors,
                                        "unknown type in parameter");
        } else if (type == DYN_TYPE_VOID)
          compact_report(tq, s, errors, "parameter requires a non-void type");
        for (CompactNode q = compact_child(c, 0); !compact_null(q); q = compact_next(q)) {
          if ((compact_kind(q) != EXP_NAME))
            continue;
          if (!reserve_param(a)) {
            compact_report(q, s, errors, "out of memory");
            return false;
          }
          a->params[a->param_count++] = (DynAstParam){
              .name = compact_span(q), .type = type, .local_id = UINT32_MAX};
          ++fn.param_count;
        }
      } else if (!(compact_kind(c) != SRC_VARIADIC_PARAM)) {
        fn.variadic = true;
        fn.variadic_name = compact_span(compact_field(c, EXP_ROLE_NAME));
        fn.variadic_type = intern_slice(
            a, compact_type(compact_field(c, EXP_ROLE_TYPE), s, a),
            true);
      } else if (!(compact_kind(c) != SRC_VARIADIC))
        fn.variadic = true;
      else if (!(compact_kind(c) != EXP_TYPE)) {
        a->type_param_error = NULL;
        fn.return_type = compact_type(c, s, a);
        if (fn.return_type == DYN_TYPE_ERROR) {
          if (a->type_param_error)
            compact_report(c, s, errors, a->type_param_error);
          else
            compact_report_unknown_type(c, s, errors, "unknown type in return signature");
        }
      } else if (compact_kind(c) == SRC_REGION_CLAUSE) {
        fn.in_region = true;
        CompactNode rn = compact_first(c);
        if (!compact_null(rn)) fn.region_name = compact_span(rn);
      }
    }
    fn.region_local_id = UINT32_MAX;
    if (fn.param_count > 0 && fn.param_count <= 64) {
      DynSpan pnames[64];
      for (uint32_t pi = 0; pi < fn.param_count; ++pi)
        pnames[pi] = a->params[fn.param_start + pi].name;
      compact_scan_fn_ties(d, s, pnames, fn.param_count, &fn);
    }
    a->functions[a->function_count++] = fn;
  }
  return true;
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
static bool body_run_open(BodyRun *r, const DynAstProgram *a, const DynSource *s) {
  r->w = *a;
  r->source = *s;
  r->source.context.diagnostic = body_silent;
  r->source.context.diagnostic_data = NULL;
  DynAstProgram *w = &r->w;
  w->expressions = NULL; w->items = NULL; w->statements = NULL; w->children = NULL;
  w->patterns = NULL; w->case_arms = NULL; w->strings = NULL; w->string_chunks = NULL; w->int128s = NULL; w->pointers = NULL;
  w->arrays = NULL; w->slices = NULL; w->fn_types = NULL; w->fn_type_params = NULL;
  w->expression_count = w->item_count = w->statement_count = w->child_count = 0;
  w->pattern_count = w->case_arm_count = w->string_count = w->int128_count = 0;
  return body_array((void **)&w->expressions, &w->expression_capacity, 0, sizeof(*w->expressions), NULL) &&
         body_array((void **)&w->items, &w->item_capacity, 0, sizeof(*w->items), NULL) &&
         body_array((void **)&w->statements, &w->statement_capacity, 0, sizeof(*w->statements), NULL) &&
         body_array((void **)&w->children, &w->child_capacity, 0, sizeof(*w->children), NULL) &&
         body_array((void **)&w->patterns, &w->pattern_capacity, 0, sizeof(*w->patterns), NULL) &&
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
  free(r->jobs);
}
/* Whether lowering n could create a generic, union or fallible instance,
   which only the shared program may do. */
static bool compact_names_instance(CompactNode n, unsigned depth) {
  uint16_t k = compact_kind(n);
  if (depth > 1024 || k == EXP_GENERIC_TYPE || k == EXP_UNION_TYPE || k == EXP_FALLIBLE_TYPE ||
      k == EXP_MAP_TYPE || (k == EXP_ARRAY_TYPE && compact_flag(n, EXP_DYN_ARRAY))) return true;
  for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c))
    if (compact_names_instance(c, depth + 1)) return true;
  return false;
}
static void body_run(BodyRun *r) {
  if (r->expression) {
    /* Not clean: the loop lowers it in order instead. */
    if (compact_names_instance(r->jobs[0].block, 0)) ++r->errors;
    else r->jobs[0].start = compact_expr(r->jobs[0].block, &r->source, &r->w, &r->errors);
    return;
  }
  for (size_t i = 0; i < r->count; ++i)
    compact_block(r->jobs[i].block, &r->source, &r->w, &r->errors, 0, &r->jobs[i].start, &r->jobs[i].count);
}
typedef struct {
  BodyRun *runs;
  bool *done;
  size_t count;
  atomic_size_t next;
#ifndef _WIN32
  pthread_mutex_t lock;
  pthread_cond_t finished;
#endif
} BodyPool;
static void *body_worker(void *raw) {
  BodyPool *pool = raw;
  for (size_t i; (i = atomic_fetch_add(&pool->next, 1)) < pool->count;) {
    body_run(&pool->runs[i]);
#ifndef _WIN32
    pthread_mutex_lock(&pool->lock);
    pool->done[i] = true;
    pthread_cond_broadcast(&pool->finished);
    pthread_mutex_unlock(&pool->lock);
#else
    pool->done[i] = true;
#endif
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
  if (t >= DYN_TYPE_FN_BASE && t < DYN_TYPE_DISTINCT_BASE && t - DYN_TYPE_FN_BASE >= m->base->fn_types)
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
      m->pointers[ip] = intern_pointer(a, pointee, w->pointers[b->pointers + ip].is_const);
      ++ip;
      progress = true;
    }
    while (ia < na) {
      DynType element = body_type(m, w->arrays[b->arrays + ia].element);
      if (element == UINT32_MAX) break;
      m->arrays[ia] = intern_array(a, element, w->arrays[b->arrays + ia].length);
      ++ia;
      progress = true;
    }
    while (is < ns) {
      DynType element = body_type(m, w->slices[b->slices + is].element);
      if (element == UINT32_MAX) break;
      m->slices[is] = intern_slice(a, element, w->slices[b->slices + is].is_const);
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
      m->fn_types[in++] = intern_fn_type_ex(a, params, f->param_count, result, f->in_region);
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
/* Best effort: a failed shrink keeps the larger block. */
static void body_shrink(void **array, size_t *capacity, size_t count, size_t element) {
  if (!count || count >= *capacity) return;
  void *p = realloc(*array, count * element);
  if (!p) return;
  *array = p;
  *capacity = count;
}
#define BODY_SHIFT(id, from, by) ((id) != UINT32_MAX && (id) >= (from) ? (id) + (by) : (id))
static bool body_merge(DynAstProgram *a, BodyRun *r, const BodyBase *b) {
  DynAstProgram *w = &r->w;
  BodyTypes m = {b, w, NULL, NULL, NULL, NULL};
  size_t np = w->pointer_count - b->pointers, na = w->array_count - b->arrays;
  size_t ns = w->slice_count - b->slices, nf = w->fn_type_count - b->fn_types;
  m.pointers = malloc((np + 1) * sizeof(DynType));
  m.arrays = malloc((na + 1) * sizeof(DynType));
  m.slices = malloc((ns + 1) * sizeof(DynType));
  m.fn_types = malloc((nf + 1) * sizeof(DynType));
  bool ok = m.pointers && m.arrays && m.slices && m.fn_types;
  if (ok) {
    memset(m.pointers, 0xff, (np + 1) * sizeof(DynType));
    memset(m.arrays, 0xff, (na + 1) * sizeof(DynType));
    memset(m.slices, 0xff, (ns + 1) * sizeof(DynType));
    memset(m.fn_types, 0xff, (nf + 1) * sizeof(DynType));
  }
  ok = ok && body_merge_types(a, &m);
  size_t ne = w->expression_count - b->expressions, ni = w->item_count - b->items;
  size_t nst = w->statement_count - b->statements, nc = w->child_count - b->children;
  size_t npt = w->pattern_count - b->patterns, nar = w->case_arm_count - b->arms;
  size_t nstr = w->string_count - b->strings, ni128 = w->int128_count - b->int128s;
  ok = ok &&
       body_grow((void **)&a->expressions, &a->expression_capacity, a->expression_count + ne, sizeof(*a->expressions)) &&
       body_grow((void **)&a->items, &a->item_capacity, a->item_count + ni, sizeof(*a->items)) &&
       body_grow((void **)&a->statements, &a->statement_capacity, a->statement_count + nst, sizeof(*a->statements)) &&
       body_grow((void **)&a->children, &a->child_capacity, a->child_count + nc, sizeof(*a->children)) &&
       body_grow((void **)&a->patterns, &a->pattern_capacity, a->pattern_count + npt, sizeof(*a->patterns)) &&
       body_grow((void **)&a->case_arms, &a->case_arm_capacity, a->case_arm_count + nar, sizeof(*a->case_arms)) &&
       body_grow((void **)&a->strings, &a->string_capacity, a->string_count + nstr, sizeof(*a->strings)) &&
       body_grow((void **)&a->int128s, &a->int128_capacity, a->int128_count + ni128, sizeof(*a->int128s));
  if (!ok) {
    a->allocation_failed = true;
    goto done;
  }
  /* Shifts from the run's ids to the shared ones. */
  uint32_t de = (uint32_t)(a->expression_count - b->expressions), di = (uint32_t)(a->item_count - b->items);
  uint32_t ds = (uint32_t)(a->statement_count - b->statements), dc = (uint32_t)(a->child_count - b->children);
  uint32_t dp = (uint32_t)(a->pattern_count - b->patterns), da = (uint32_t)(a->case_arm_count - b->arms);
  uint32_t dstr = (uint32_t)(a->string_count - b->strings), di128 = (uint32_t)(a->int128_count - b->int128s), dl = a->loop_count - b->loops;
  uint32_t be = (uint32_t)b->expressions, bi = (uint32_t)b->items, bs = (uint32_t)b->statements;
  uint32_t bc = (uint32_t)b->children, bp = (uint32_t)b->patterns, ba = (uint32_t)b->arms;
  for (size_t k = 0; k < ne; ++k) {
    DynAstExpr e = w->expressions[b->expressions + k];
    e.type = body_type(&m, e.type);
    e.left = BODY_SHIFT(e.left, be, de);
    e.right = BODY_SHIFT(e.right, be, de);
    if (dyn_expr_has_block(&e)) e.item_start = BODY_SHIFT(e.item_start, bc, dc);
    else if (e.kind != DYN_EXPR_OFFSET) e.item_start = BODY_SHIFT(e.item_start, bi, di);
    if (e.kind == DYN_EXPR_SLICE) e.integer = BODY_SHIFT((uint32_t)e.integer, be, de);
    else if (e.kind == DYN_EXPR_STRING || e.kind == DYN_EXPR_ASM) e.integer = (uint32_t)e.integer + dstr;
    else if (e.kind == DYN_EXPR_INT128) e.integer = (uint32_t)e.integer + di128;
    else if (e.kind == DYN_EXPR_CAST || e.kind == DYN_EXPR_BITCAST || e.kind == DYN_EXPR_OFFSET ||
             ((e.kind == DYN_EXPR_SIZE || e.kind == DYN_EXPR_ALIGN || e.kind == DYN_EXPR_TYPEOF ||
               e.kind == DYN_EXPR_LIMIT || e.kind == DYN_EXPR_ALLOC || e.kind == DYN_EXPR_TRY_ALLOC) && e.boolean))
      e.integer = body_type(&m, (DynType)e.integer);
    a->expressions[a->expression_count++] = e;
  }
  for (size_t k = 0; k < ni; ++k) {
    DynAstItem item = w->items[b->items + k];
    item.expression = BODY_SHIFT(item.expression, be, de);
    a->items[a->item_count++] = item;
  }
  for (size_t k = 0; k < nst; ++k) {
    DynAstStmt st = w->statements[b->statements + k];
    st.expression = BODY_SHIFT(st.expression, be, de);
    st.target = BODY_SHIFT(st.target, be, de);
    st.declared_type = body_type(&m, st.declared_type);
    st.body_start = BODY_SHIFT(st.body_start, bc, dc);
    st.else_start = BODY_SHIFT(st.else_start, bc, dc);
    st.case_arm_start = BODY_SHIFT(st.case_arm_start, ba, da);
    if (st.kind == DYN_STMT_FOR) st.loop_id += dl;
    a->statements[a->statement_count++] = st;
  }
  for (size_t k = 0; k < nc; ++k)
    a->children[a->child_count++] = BODY_SHIFT(w->children[b->children + k], bs, ds);
  for (size_t k = 0; k < npt; ++k) {
    DynAstPattern pattern = w->patterns[b->patterns + k];
    pattern.first = BODY_SHIFT(pattern.first, be, de);
    pattern.last = BODY_SHIFT(pattern.last, be, de);
    pattern.type = body_type(&m, pattern.type);
    a->patterns[a->pattern_count++] = pattern;
  }
  for (size_t k = 0; k < nar; ++k) {
    DynAstCaseArm arm = w->case_arms[b->arms + k];
    arm.pattern_start = BODY_SHIFT(arm.pattern_start, bp, dp);
    arm.body_start = BODY_SHIFT(arm.body_start, bc, dc);
    a->case_arms[a->case_arm_count++] = arm;
  }
  for (size_t k = 0; k < nstr; ++k) a->strings[a->string_count++] = w->strings[b->strings + k];
  w->string_count = b->strings; /* ownership moved */
  if (w->string_chunks) {
    DynAstStringChunk *tail = w->string_chunks;
    while (tail->next) tail = tail->next;
    tail->next = a->string_chunks;
    a->string_chunks = w->string_chunks;
    w->string_chunks = NULL;
  }
  for (size_t k = 0; k < ni128; ++k) a->int128s[a->int128_count++] = w->int128s[b->int128s + k];
  a->loop_count += w->loop_count - b->loops;
  if (r->expression) r->jobs[0].start = BODY_SHIFT(r->jobs[0].start, be, de);
  else
    for (size_t k = 0; k < r->count; ++k) {
      DynAstFn *fn = &a->functions[r->jobs[k].function];
      fn->body_start = BODY_SHIFT(r->jobs[k].start, bc, dc);
      fn->body_count = r->jobs[k].count;
    }
done:
  free(m.pointers); free(m.arrays); free(m.slices); free(m.fn_types);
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
  return online < 2 ? 1 : online > 4 ? 4 : online;
#endif
}
#ifndef _WIN32
typedef struct {
  BodyPool *pool;
  DynAstProgram *a;
  BodyRun *runs;
  const BodyBase *base;
  size_t used;
  bool merged;
} BodyParallelTask;
static void body_parallel_fn(void *raw, unsigned id, unsigned total) {
  BodyParallelTask *task = raw;
  if (total == 1) {
    body_worker(task->pool);
    for (size_t r = 0; r < task->used && task->merged; ++r) {
      bool clean = !task->runs[r].errors && !task->runs[r].w.allocation_failed &&
                   !task->runs[r].w.type_capacity_exceeded && !task->runs[r].w.invalid_array_extent.end_byte;
      task->merged = clean && body_merge(task->a, &task->runs[r], task->base);
      body_run_close(&task->runs[r], task->base);
      task->runs[r] = (BodyRun){0};
    }
    return;
  }
  if (id > 0) {
    body_worker(task->pool);
    return;
  }
  for (size_t r = 0; r < task->used && task->merged; ++r) {
    pthread_mutex_lock(&task->pool->lock);
    while (!task->pool->done[r]) pthread_cond_wait(&task->pool->finished, &task->pool->lock);
    pthread_mutex_unlock(&task->pool->lock);
    bool clean = !task->runs[r].errors && !task->runs[r].w.allocation_failed &&
                 !task->runs[r].w.type_capacity_exceeded && !task->runs[r].w.invalid_array_extent.end_byte;
    task->merged = clean && body_merge(task->a, &task->runs[r], task->base);
    body_run_close(&task->runs[r], task->base);
    task->runs[r] = (BodyRun){0};
  }
  /* Unmerged runs still finish; the pool hands out no new ones. */
  atomic_store(&task->pool->next, task->used);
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
  (void)find_struct(a, (DynSpan){0}, s);
  (void)find_enum(a, (DynSpan){0}, s);
  (void)find_alias(a, (DynSpan){0}, s);
  if (a->allocation_failed) return false;
  BodyBase base = {0, 0, 0, 0, 0, 0, 0, 0, a->pointer_count, a->array_count, a->slice_count,
                   a->fn_type_count, a->fn_type_param_count, a->loop_count};
  /* Runs of about equal source size, a few per worker for balance. */
  size_t run_count = 8 * (size_t)workers, total = 0;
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
    ok = runs[r].jobs && body_run_open(&runs[r], a, s);
    if (runs[r].jobs) memcpy(runs[r].jobs, jobs + first, (at - first) * sizeof(*jobs));
    runs[r].count = at - first;
    used = r + 1;
  }
  /* Runs merge in order as soon as they finish, so at most the unmerged
     runs exist beside the program. Merging only appends; a run reporting a
     diagnostic truncates the program back to these counts. */
  size_t before[13] = {a->expression_count, a->item_count, a->statement_count, a->child_count,
                       a->pattern_count, a->case_arm_count, a->string_count, a->pointer_count,
                       a->array_count, a->slice_count, a->fn_type_count, a->fn_type_param_count,
                       a->int128_count};
  uint32_t loops = a->loop_count;
  BodyPool pool = {.runs = runs, .count = used, .done = calloc(used ? used : 1, sizeof(bool))};
  atomic_init(&pool.next, 0);
  bool merged = ok && pool.done;
#ifndef _WIN32
  if (merged) {
    pthread_mutex_init(&pool.lock, NULL);
    pthread_cond_init(&pool.finished, NULL);
    BodyParallelTask task = {.pool = &pool, .a = a, .runs = runs, .base = &base, .used = used, .merged = true};
    dyn_pool_run(body_parallel_fn, &task, workers + 1);
    merged = task.merged;
    pthread_mutex_destroy(&pool.lock);
    pthread_cond_destroy(&pool.finished);
  }
#else
  if (merged) {
    body_worker(&pool);
    for (size_t r = 0; r < used && merged; ++r) {
      bool clean = !runs[r].errors && !runs[r].w.allocation_failed && !runs[r].w.type_capacity_exceeded &&
                   !runs[r].w.invalid_array_extent.end_byte;
      merged = clean && body_merge(a, &runs[r], &base);
      body_run_close(&runs[r], &base);
      runs[r] = (BodyRun){0};
    }
  }
#endif
  for (size_t r = 0; r < used; ++r) body_run_close(&runs[r], &base);
  free(runs);
  free(pool.done);
  if (!merged && !a->allocation_failed) {
    a->expression_count = before[0]; a->item_count = before[1]; a->statement_count = before[2];
    a->child_count = before[3]; a->pattern_count = before[4]; a->case_arm_count = before[5];
    a->string_count = before[6]; a->pointer_count = before[7]; a->array_count = before[8];
    a->slice_count = before[9]; a->fn_type_count = before[10]; a->fn_type_param_count = before[11];
    a->int128_count = before[12];
    a->loop_count = loops;
  }
  /* Doubling while merging leaves slack the program would keep. */
  if (merged) {
    body_shrink((void **)&a->expressions, &a->expression_capacity, a->expression_count, sizeof(*a->expressions));
    body_shrink((void **)&a->items, &a->item_capacity, a->item_count, sizeof(*a->items));
    body_shrink((void **)&a->statements, &a->statement_capacity, a->statement_count, sizeof(*a->statements));
    body_shrink((void **)&a->children, &a->child_capacity, a->child_count, sizeof(*a->children));
  }
#ifdef __GLIBC__
  /* The runs grew in the workers' heap arenas, which later allocations on
     this thread never reuse; return those pages instead of holding them. */
  malloc_trim(0);
#endif
  /* A failed merge already changed the program; it reports out of memory. */
  return merged || a->allocation_failed;
}
static void compact_create_instances(CompactNode n, const DynSource *s, DynAstProgram *a, unsigned depth) {
  if (compact_null(n) || depth > 2048 || !dyn_work_step(&s->context, 1)) return;
  uint16_t k = compact_kind(n);
  if (k == EXP_GENERIC_TYPE || k == EXP_UNION_TYPE || k == EXP_FALLIBLE_TYPE ||
      k == EXP_MAP_TYPE || (k == EXP_ARRAY_TYPE && compact_flag(n, EXP_DYN_ARRAY))) (void)compact_type(n, s, a);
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
static void instance_scan_node(InstanceScan *w, CompactNode n, unsigned depth) {
  if (compact_null(n) || depth > 2048 || w->failed) return;
  uint16_t k = compact_kind(n);
  if (k == EXP_GENERIC_TYPE || k == EXP_UNION_TYPE || k == EXP_FALLIBLE_TYPE ||
      k == EXP_MAP_TYPE || (k == EXP_ARRAY_TYPE && compact_flag(n, EXP_DYN_ARRAY))) {
    if (w->count == w->capacity) {
      size_t capacity = w->capacity ? w->capacity * 2 : 64;
      CompactNode *found = realloc(w->found, capacity * sizeof(*found));
      if (!found) { w->failed = true; return; }
      w->found = found;
      w->capacity = capacity;
    }
    w->found[w->count++] = n;
  }
  for (CompactNode c = compact_first(n); !compact_null(c); c = compact_next(c))
    instance_scan_node(w, c, depth + 1);
}
static void *instance_scan(void *data) {
  InstanceScan *w = data;
  for (size_t i = w->begin; i < w->end && !w->failed; ++i) instance_scan_node(w, w->jobs[i].block, 0);
  ast_type_hashes_reset();
  return NULL;
}
static void compact_create_found(CompactNode n, const DynSource *s, DynAstProgram *a) {
  uint16_t k = compact_kind(n);
  if (k == EXP_GENERIC_TYPE || k == EXP_UNION_TYPE || k == EXP_FALLIBLE_TYPE ||
      k == EXP_MAP_TYPE || (k == EXP_ARRAY_TYPE && compact_flag(n, EXP_DYN_ARRAY))) (void)compact_type(n, s, a);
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
  (void)find_struct(a, (DynSpan){0}, s);
  (void)find_enum(a, (DynSpan){0}, s);
  (void)find_alias(a, (DynSpan){0}, s);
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
    ok = body_run_open(r, a, s);
  }
  BodyPool pool = {.runs = g->runs, .count = g->count, .done = ok ? calloc(g->count, sizeof(bool)) : NULL};
  ok = ok && pool.done && !pthread_mutex_init(&pool.lock, NULL);
  if (ok && pthread_cond_init(&pool.finished, NULL)) {
    pthread_mutex_destroy(&pool.lock);
    ok = false;
  }
  if (ok) {
    atomic_init(&pool.next, 0);
    dyn_pool_run(body_worker_pool_fn, &pool, workers > 8 ? 8 : workers);
    pthread_mutex_destroy(&pool.lock);
    pthread_cond_destroy(&pool.finished);
  }
  free(pool.done);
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
  return compact_expr(init, s, a, errors);
}
#ifndef _WIN32
typedef struct {
  const DynSource *s;
  DynAstProgram *a;
  const BodyJob *jobs;
  size_t count;
  InstanceScan scans[8];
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
  /* Build the name indexes now so the scan only reads them. */
  (void)find_struct(a, (DynSpan){0}, s);
  if (a->allocation_failed) return false;
  if (workers > 8) workers = 8;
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
static inline bool lazy_filter_may_have(const LazyFilter *f, const char *text, size_t length) {
  uint64_t h = ast_bytes_hash(text, length);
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
/* Calls found(id) for each word of span that names a function. */
#define LAZY_WORDS(s, a, index, filter, span, found)                                                      \
  do {                                                                                                    \
    const char *text_ = (s)->text;                                                                        \
    size_t i_ = (span).start_byte, end_ = (span).end_byte;                                                \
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
      if ((filter) && !lazy_filter_may_have((filter), text_ + start_, i_ - start_)) continue;             \
      uint32_t id_ = find_function(index, a, (DynSpan){.start_byte = (uint32_t)start_, .end_byte = (uint32_t)i_}, s); \
      if (id_ != UINT32_MAX) found(id_);                                                                  \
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
  (void)find_function(index, a, (DynSpan){0}, s);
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
    uint32_t id = find_function(index, a, compact_span(compact_field(d, EXP_ROLE_NAME)), s);
    if (id == UINT32_MAX) continue;
    spans[id] = span;
    if ((!lazy_text_in_library(s, span) || compact_flag(d, EXP_EXPORT)) && !reachable[id]) {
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
  free(filter);
  free(queue);
  free(spans);
  return reachable;
}
static void compact_lower_function_bodies(const DynSource *s,
                                  DynAstProgram *a, unsigned *errors,
                                  const char *owner_key, DynNameIndex *index, bool lazy) {
  uint64_t wanted = owner_key_value(owner_key);
  bool *reachable = lazy && !owner_key ? lazy_reachable(s, a, index) : NULL;
  BodyJob *jobs = calloc(a->compact_declaration_count ? a->compact_declaration_count : 1, sizeof(*jobs));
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
    uint32_t id = find_function(index, a, compact_span(name), s);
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
    jobs[count++] = (BodyJob){id, block, 0, 0};
  }
  /* Workers lower bodies on private copies and merge by id, so every struct
     instance must exist before they start. */
  unsigned workers = body_workers(s, count);
  if (!compact_create_instances_parallel(jobs, count, workers, s, a))
    for (size_t i = 0; i < count; ++i)
      compact_create_instances(jobs[i].block, s, a, 0);
  if (workers < 2 || !body_parallel(s, a, jobs, count, workers))
    for (size_t i = 0; i < count; ++i)
      compact_block(jobs[i].block, s, a, errors, 0, &a->functions[jobs[i].function].body_start,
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
