#include "codegen_wasm_internal.h"

/* Symbolic WebAssembly stack assembly from the same lowered bodies as objects.
   The assembly dialect is accepted by the WebAssembly integrated assembler;
   emission itself invokes no external tool. */
#include <inttypes.h>
#include <stdarg.h>

typedef struct {
  const unsigned char *p;
  size_t at, end;
  WG *g;
} WARead;
static unsigned wa_byte(WARead *r) {
  if (r->at < r->end) return r->p[r->at++];
  r->g->failed = true;
  return 0;
}
static uint64_t wa_unsigned(WARead *r) {
  uint64_t v = 0;
  unsigned shift = 0;
  while (r->at < r->end && shift < 64) {
    unsigned c = r->p[r->at++];
    v |= (uint64_t)(c & 127) << shift;
    if (!(c & 128))
      return v;
    shift += 7;
  }
  r->g->failed = true;
  return 0;
}
static int64_t wa_signed(WARead *r) {
  uint64_t v = 0;
  unsigned shift = 0, c = 0;
  do {
    if (r->at >= r->end || shift >= 64) {
      r->g->failed = true;
      return 0;
    }
    c = r->p[r->at++];
    v |= (uint64_t)(c & 127) << shift;
    shift += 7;
  } while (c & 128);
  if (shift < 64 && (c & 64))
    v |= UINT64_MAX << shift;
  return (int64_t)v;
}
static void wa_print(WB *out, const char *format, ...) {
  if (!format) {
    wasm_cg_allocation_failure();
    return;
  }
  va_list a, b;
  va_start(a, format);
  va_copy(b, a);
  int count = vsnprintf(NULL, 0, format, a);
  va_end(a);
  if (count < 0) {
    va_end(b);
    wasm_cg_allocation_failure();
  }
  char *text = malloc((size_t)count + 1);
  vsnprintf(text, (size_t)count + 1, format, b);
  va_end(b);
  wasm_cg_wn(out, text, (size_t)count);
  free(text);
}
static const char *wa_type(unsigned type) {
  return type == 0x7f   ? "i32"
         : type == 0x7e ? "i64"
         : type == 0x7d ? "f32"
         : type == 0x7c ? "f64"
         : type == 0x7b ? "v128"
                        : NULL;
}
static void wa_signature(WG *g, WB *out, unsigned index) {
  WARead r = {g->types.p, 0, g->types.n, g};
  for (unsigned i = 0; i <= index && !g->failed; ++i) {
    if (r.at >= r.end || r.p[r.at++] != 0x60) {
      g->failed = true;
      return;
    }
    unsigned n = (unsigned)wa_unsigned(&r);
    if (i == index)
      wa_print(out, "(");
    for (unsigned j = 0; j < n; ++j) {
      const char *type = r.at < r.end ? wa_type(r.p[r.at++]) : NULL;
      if (!type) {
        g->failed = true;
        return;
      }
      if (i == index)
        wa_print(out, "%s%s", j ? ", " : "", type);
    }
    if (i == index)
      wa_print(out, ") -> (");
    n = (unsigned)wa_unsigned(&r);
    for (unsigned j = 0; j < n; ++j) {
      const char *type = r.at < r.end ? wa_type(r.p[r.at++]) : NULL;
      if (!type) {
        g->failed = true;
        return;
      }
      if (i == index)
        wa_print(out, "%s%s", j ? ", " : "", type);
    }
    if (i == index)
      wa_print(out, ")");
  }
}
static const WR *wa_relocation(WG *g, size_t *cursor, size_t offset) {
  while (*cursor < g->relocs.n && g->relocs.p[*cursor].offset < offset)
    ++(*cursor);
  if (*cursor < g->relocs.n && g->relocs.p[*cursor].offset == offset)
    return &g->relocs.p[*cursor];
  return NULL;
}
static void wa_print_sym(WB *out, const char *name) {
  for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
    unsigned char c = *p;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '_' || c == '.') {
      wa_print(out, "%c", c);
    } else {
      wa_print(out, "$%02x", c);
    }
  }
}
static void wa_symbol(WG *g, WB *out, const WR *relocation) {
  if (!relocation || relocation->symbol >= g->ns) {
    g->failed = true;
    return;
  }
  wa_print_sym(out, g->symbols[relocation->symbol].name);
  if (relocation->addend)
    wa_print(out, "%+" PRId32, relocation->addend);
}
static const char *wa_numeric(unsigned opcode) {
  static const char *const names[] = {"i32.eqz",
                                      "i32.eq",
                                      "i32.ne",
                                      "i32.lt_s",
                                      "i32.lt_u",
                                      "i32.gt_s",
                                      "i32.gt_u",
                                      "i32.le_s",
                                      "i32.le_u",
                                      "i32.ge_s",
                                      "i32.ge_u",
                                      "i64.eqz",
                                      "i64.eq",
                                      "i64.ne",
                                      "i64.lt_s",
                                      "i64.lt_u",
                                      "i64.gt_s",
                                      "i64.gt_u",
                                      "i64.le_s",
                                      "i64.le_u",
                                      "i64.ge_s",
                                      "i64.ge_u",
                                      "f32.eq",
                                      "f32.ne",
                                      "f32.lt",
                                      "f32.gt",
                                      "f32.le",
                                      "f32.ge",
                                      "f64.eq",
                                      "f64.ne",
                                      "f64.lt",
                                      "f64.gt",
                                      "f64.le",
                                      "f64.ge",
                                      "i32.clz",
                                      "i32.ctz",
                                      "i32.popcnt",
                                      "i32.add",
                                      "i32.sub",
                                      "i32.mul",
                                      "i32.div_s",
                                      "i32.div_u",
                                      "i32.rem_s",
                                      "i32.rem_u",
                                      "i32.and",
                                      "i32.or",
                                      "i32.xor",
                                      "i32.shl",
                                      "i32.shr_s",
                                      "i32.shr_u",
                                      "i32.rotl",
                                      "i32.rotr",
                                      "i64.clz",
                                      "i64.ctz",
                                      "i64.popcnt",
                                      "i64.add",
                                      "i64.sub",
                                      "i64.mul",
                                      "i64.div_s",
                                      "i64.div_u",
                                      "i64.rem_s",
                                      "i64.rem_u",
                                      "i64.and",
                                      "i64.or",
                                      "i64.xor",
                                      "i64.shl",
                                      "i64.shr_s",
                                      "i64.shr_u",
                                      "i64.rotl",
                                      "i64.rotr",
                                      "f32.abs",
                                      "f32.neg",
                                      "f32.ceil",
                                      "f32.floor",
                                      "f32.trunc",
                                      "f32.nearest",
                                      "f32.sqrt",
                                      "f32.add",
                                      "f32.sub",
                                      "f32.mul",
                                      "f32.div",
                                      "f32.min",
                                      "f32.max",
                                      "f32.copysign",
                                      "f64.abs",
                                      "f64.neg",
                                      "f64.ceil",
                                      "f64.floor",
                                      "f64.trunc",
                                      "f64.nearest",
                                      "f64.sqrt",
                                      "f64.add",
                                      "f64.sub",
                                      "f64.mul",
                                      "f64.div",
                                      "f64.min",
                                      "f64.max",
                                      "f64.copysign",
                                      "i32.wrap_i64",
                                      "i32.trunc_f32_s",
                                      "i32.trunc_f32_u",
                                      "i32.trunc_f64_s",
                                      "i32.trunc_f64_u",
                                      "i64.extend_i32_s",
                                      "i64.extend_i32_u",
                                      "i64.trunc_f32_s",
                                      "i64.trunc_f32_u",
                                      "i64.trunc_f64_s",
                                      "i64.trunc_f64_u",
                                      "f32.convert_i32_s",
                                      "f32.convert_i32_u",
                                      "f32.convert_i64_s",
                                      "f32.convert_i64_u",
                                      "f32.demote_f64",
                                      "f64.convert_i32_s",
                                      "f64.convert_i32_u",
                                      "f64.convert_i64_s",
                                      "f64.convert_i64_u",
                                      "f64.promote_f32",
                                      "i32.reinterpret_f32",
                                      "i64.reinterpret_f64",
                                      "f32.reinterpret_i32",
                                      "f64.reinterpret_i64",
                                      "i32.extend8_s",
                                      "i32.extend16_s",
                                      "i64.extend8_s",
                                      "i64.extend16_s",
                                      "i64.extend32_s"};
  return opcode >= 0x45 && opcode - 0x45 < sizeof(names) / sizeof(*names)
             ? names[opcode - 0x45]
             : NULL;
}
static void wa_sig_info(WG *g, unsigned index, unsigned char *params, unsigned max_p,
                        unsigned *np_out, unsigned char *rets, unsigned max_r, unsigned *nr_out) {
  *np_out = 0; *nr_out = 0;
  WARead r = {g->types.p, 0, g->types.n, g};
  for (unsigned i = 0; i <= index && !g->failed; ++i) {
    if (r.at >= r.end || r.p[r.at++] != 0x60) return;
    unsigned np = (unsigned)wa_unsigned(&r);
    for (unsigned j = 0; j < np && r.at < r.end; ++j) {
      unsigned char vt = r.p[r.at++];
      if (i == index && params && j < max_p) params[j] = vt;
    }
    unsigned nr = (unsigned)wa_unsigned(&r);
    for (unsigned j = 0; j < nr && r.at < r.end; ++j) {
      unsigned char vt = r.p[r.at++];
      if (i == index && rets && j < max_r) rets[j] = vt;
    }
    if (i == index) { *np_out = np; *nr_out = nr; return; }
  }
}
static unsigned char wa_numeric_result(unsigned opcode, unsigned *pops_out) {
  if (opcode == 0x45 || opcode == 0x50) { *pops_out = 1; return 0x7f; } /* eqz */
  if (opcode >= 0x46 && opcode <= 0x66) { *pops_out = 2; return 0x7f; } /* cmps */
  if (opcode >= 0x67 && opcode <= 0x69) { *pops_out = 1; return 0x7f; } /* i32 clz/ctz/popcnt */
  if (opcode >= 0x6a && opcode <= 0x78) { *pops_out = 2; return 0x7f; } /* i32 binop */
  if (opcode >= 0x79 && opcode <= 0x7b) { *pops_out = 1; return 0x7e; } /* i64 clz/ctz/popcnt */
  if (opcode >= 0x7c && opcode <= 0x8a) { *pops_out = 2; return 0x7e; } /* i64 binop */
  if (opcode >= 0x8b && opcode <= 0x91) { *pops_out = 1; return 0x7d; } /* f32 unop */
  if (opcode >= 0x92 && opcode <= 0x98) { *pops_out = 2; return 0x7d; } /* f32 binop */
  if (opcode >= 0x99 && opcode <= 0x9f) { *pops_out = 1; return 0x7c; } /* f64 unop */
  if (opcode >= 0xa0 && opcode <= 0xa6) { *pops_out = 2; return 0x7c; } /* f64 binop */
  if (opcode == 0xa7 || (opcode >= 0xa8 && opcode <= 0xab) || opcode == 0xbc ||
      opcode == 0xc0 || opcode == 0xc1) { *pops_out = 1; return 0x7f; }
  if ((opcode >= 0xac && opcode <= 0xb1) || opcode == 0xbd ||
      (opcode >= 0xc2 && opcode <= 0xc4)) { *pops_out = 1; return 0x7e; }
  if ((opcode >= 0xb2 && opcode <= 0xb6) || opcode == 0xbe) { *pops_out = 1; return 0x7d; }
  if ((opcode >= 0xb7 && opcode <= 0xbb) || opcode == 0xbf) { *pops_out = 1; return 0x7c; }
  *pops_out = 0; return 0;
}
static void wa_body(WG *g, WB *out, WARead *r, size_t *reloc_cursor,
                    const WSym *symbol, unsigned type) {
  uint64_t size = wa_unsigned(r);
  if (size > r->end - r->at) {
    g->failed = true;
    return;
  }
  size_t end = r->at + (size_t)size;
  wa_print(out, "\n.section .text.");
  wa_print_sym(out, symbol->name);
  wa_print(out, ",\"\",@\n.globl ");
  wa_print_sym(out, symbol->name);
  wa_print(out, "\n.type ");
  wa_print_sym(out, symbol->name);
  wa_print(out, ",@function\n");
  if (symbol->flags & 0x20) {
    wa_print(out, ".export_name ");
    wa_print_sym(out, symbol->name);
    wa_print(out, ", %s\n", symbol->name);
  }
  wa_print_sym(out, symbol->name);
  wa_print(out, ":\n.functype ");
  wa_print_sym(out, symbol->name);
  wa_print(out, " ");
  wa_signature(g, out, type);
  wa_print(out, "\n");
  /* Track local types and operand-stack types so 0x1b emits typed select
     (i32.select / i64.select / f32.select / f64.select) for LLVM MC. */
  unsigned np = 0, nr = 0;
  unsigned char ret_vts[8] = {0};
  unsigned char param_vts[512];
  wa_sig_info(g, type, param_vts, 512, &np, ret_vts, 8, &nr);
  WB ltypes = {0};
  for (unsigned i = 0; i < np && i < 512; ++i) wasm_cg_wn(&ltypes, &param_vts[i], 1);
  unsigned groups = (unsigned)wa_unsigned(r), locals = 0;
  for (unsigned i = 0; i < groups; ++i) {
    unsigned count = (unsigned)wa_unsigned(r);
    unsigned char raw_vt = r->at < end ? r->p[r->at++] : 0;
    const char *name = raw_vt ? wa_type(raw_vt) : NULL;
    if (!name) {
      free(ltypes.p);
      g->failed = true;
      return;
    }
    for (unsigned j = 0; j < count; ++j) {
      wasm_cg_wn(&ltypes, &raw_vt, 1);
      wa_print(out, "%s%s", locals++ ? ", " : ".local ", name);
    }
  }
  if (locals)
    wa_print(out, "\n");
  unsigned blocks[1024], block_vtop[1024], block_res[1024], depth = 0;
  unsigned char vstack[2048];
  unsigned vtop = 0;
#define WA_PUSH(vt) do { if (vtop < sizeof(vstack)) vstack[vtop++] = (unsigned char)(vt); } while (0)
#define WA_POP(n_) do { unsigned p_ = (n_); vtop = vtop > p_ ? vtop - p_ : 0; } while (0)
  static const char *const memory[] = {
      "i32.load",     "i64.load",     "f32.load",     "f64.load",
      "i32.load8_s",  "i32.load8_u",  "i32.load16_s", "i32.load16_u",
      "i64.load8_s",  "i64.load8_u",  "i64.load16_s", "i64.load16_u",
      "i64.load32_s", "i64.load32_u", "i32.store",    "i64.store",
      "f32.store",    "f64.store",    "i32.store8",   "i32.store16",
      "i64.store8",   "i64.store16",  "i64.store32"};
  static const unsigned char load_vt[14] = {
      0x7f, 0x7e, 0x7d, 0x7c, 0x7f, 0x7f, 0x7f, 0x7f, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e, 0x7e};
  while (r->at < end && !g->failed) {
    unsigned opcode = r->p[r->at++];
    const WR *reloc = wa_relocation(g, reloc_cursor, r->at);
    const char *numeric = wa_numeric(opcode);
    if (numeric) {
      unsigned pops = 0;
      unsigned char res = wa_numeric_result(opcode, &pops);
      WA_POP(pops);
      if (res) WA_PUSH(res);
      wa_print(out, "\t%s\n", numeric);
      continue;
    }
    if (opcode == 0 || opcode == 1 || opcode == 5 || opcode == 0x0f ||
        opcode == 0x1a || opcode == 0x1b) {
      if (opcode == 0x1b) {
        const char *st = vtop >= 2 ? wa_type(vstack[vtop - 2]) : NULL;
        WA_POP(2);
        wa_print(out, "\t%s%sselect\n", st ? st : "", st ? "." : "");
      } else {
        if (opcode == 0x1a) WA_POP(1);
        else if (opcode == 5 && depth) vtop = block_vtop[depth - 1];
        else if (opcode == 0 || opcode == 0x0f) vtop = depth ? block_vtop[depth - 1] : 0;
        wa_print(out, "\t%s\n",
                 opcode == 0      ? "unreachable"
                 : opcode == 1    ? "nop"
                 : opcode == 5    ? "else"
                 : opcode == 0x0f ? "return"
                                  : "drop");
      }
    } else if (opcode >= 2 && opcode <= 4) {
      if (depth == 1024 || r->at == end) {
        g->failed = true;
        break;
      }
      if (opcode == 4) WA_POP(1);
      blocks[depth] = opcode;
      block_vtop[depth] = vtop;
      unsigned value = r->p[r->at++];
      block_res[depth++] = value == 0x40 ? 0 : value;
      const char *name = wa_type(value);
      if (value != 0x40 && !name) {
        g->failed = true;
        break;
      }
      wa_print(out, "\t%s%s%s\n",
               opcode == 2   ? "block"
               : opcode == 3 ? "loop"
                             : "if",
               name ? " " : "", name ? name : "");
    } else if (opcode == 0x0b) {
      unsigned block = depth ? blocks[--depth] : 0;
      if (block) {
        vtop = block_vtop[depth];
        if (block_res[depth]) WA_PUSH(block_res[depth]);
      }
      wa_print(out, "\t%s\n",
               block == 2   ? "end_block"
               : block == 3 ? "end_loop"
               : block == 4 ? "end_if"
                            : "end_function");
      if (!block && r->at != end)
        g->failed = true;
    } else if (opcode == 0x0e) {
      WA_POP(1);
      uint64_t count = wa_unsigned(r);
      wa_print(out, "\tbr_table {");
      for (uint64_t k = 0; k <= count && !g->failed; ++k)
        wa_print(out, "%s%" PRIu64, k ? ", " : "", wa_unsigned(r));
      wa_print(out, "}\n");
    } else if (opcode == 0x0c || opcode == 0x0d ||
               (opcode >= 0x20 && opcode <= 0x22)) {
      uint64_t value = wa_unsigned(r);
      if (opcode == 0x0d || opcode == 0x21) WA_POP(1);
      else if (opcode == 0x20) WA_PUSH(value < ltypes.n ? ltypes.p[value] : 0x7f);
      wa_print(out, "\t%s %" PRIu64 "\n",
               opcode == 0x0c   ? "br"
               : opcode == 0x0d ? "br_if"
               : opcode == 0x20 ? "local.get"
               : opcode == 0x21 ? "local.set"
                                : "local.tee",
               value);
    } else if (opcode == 0x10 || opcode == 0x23 || opcode == 0x24) {
      (void)wa_unsigned(r);
      if (opcode == 0x23) WA_PUSH(0x7f);
      else if (opcode == 0x24) WA_POP(1);
      else if (reloc) {
        unsigned cnp = 0, cnr = 0;
        unsigned char crets[8] = {0};
        for (size_t fi = 0; fi < g->ir->function_count; ++fi) {
          if (g->fn_symbol[fi] == reloc->symbol) {
            wa_sig_info(g, g->fn_type[fi], NULL, 0, &cnp, crets, 8, &cnr);
            break;
          }
        }
        WA_POP(cnp);
        for (unsigned ri = 0; ri < cnr && ri < 8; ++ri)
          if (crets[ri]) WA_PUSH(crets[ri]);
      }
      wa_print(out, "\t%s ",
               opcode == 0x10   ? "call"
               : opcode == 0x23 ? "global.get"
                                : "global.set");
      wa_symbol(g, out, reloc);
      wa_print(out, "\n");
    } else if (opcode == 0x11) {
      (void)wa_unsigned(r);
      unsigned table = (unsigned)wa_unsigned(r);
      if (table || !reloc || reloc->type != 6) {
        g->failed = true;
        break;
      }
      unsigned cnp = 0, cnr = 0;
      unsigned char crets[8] = {0};
      wa_sig_info(g, reloc->symbol, NULL, 0, &cnp, crets, 8, &cnr);
      WA_POP(cnp + 1);
      for (unsigned ri = 0; ri < cnr && ri < 8; ++ri)
        if (crets[ri]) WA_PUSH(crets[ri]);
      wa_print(out, "\tcall_indirect __indirect_function_table, ");
      wa_signature(g, out, reloc->symbol);
      wa_print(out, "\n");
    } else if (opcode >= 0x28 && opcode <= 0x3e) {
      uint64_t alignment = wa_unsigned(r), offset_ = wa_unsigned(r);
      if (opcode <= 0x35) { WA_POP(1); WA_PUSH(load_vt[opcode - 0x28]); }
      else WA_POP(2);
      wa_print(out, "\t%s %" PRIu64 ":p2align=%" PRIu64 "\n",
               memory[opcode - 0x28], offset_, alignment);
    } else if (opcode == 0x3f || opcode == 0x40) {
      if (wa_unsigned(r))
        g->failed = true;
      if (opcode == 0x3f) WA_PUSH(0x7f);
      wa_print(out, "\t%s 0\n", opcode == 0x3f ? "memory.size" : "memory.grow");
    } else if (opcode == 0x41 || opcode == 0x42) {
      int64_t value = wa_signed(r);
      WA_PUSH(opcode == 0x41 ? 0x7f : 0x7e);
      wa_print(out, "\t%s.const ", opcode == 0x41 ? "i32" : "i64");
      if (reloc)
        wa_symbol(g, out, reloc);
      else
        wa_print(out, "%" PRId64, value);
      wa_print(out, "\n");
    } else if (opcode == 0x43 || opcode == 0x44) {
      unsigned bytes = opcode == 0x43 ? 4 : 8;
      if (bytes > end - r->at) {
        g->failed = true;
        break;
      }
      uint64_t bits = 0;
      for (unsigned i = 0; i < bytes; ++i)
        bits |= (uint64_t)r->p[r->at++] << (8 * i);
      WA_PUSH(bytes == 4 ? 0x7d : 0x7c);
      /* Integer reinterpretation preserves every NaN payload and signed zero,
         independent of host printf floating-point spellings or locale. */
      if (bytes == 4)
        wa_print(out, "\ti32.const %" PRId32 "\n\tf32.reinterpret_i32\n",
                 (int32_t)bits);
      else
        wa_print(out, "\ti64.const %" PRId64 "\n\tf64.reinterpret_i64\n",
                 (int64_t)bits);
    } else if (opcode == 0xfc) {
      uint64_t sub = wa_unsigned(r);
      static const char *const saturating[] = {
          "i32.trunc_sat_f32_s", "i32.trunc_sat_f32_u", "i32.trunc_sat_f64_s", "i32.trunc_sat_f64_u",
          "i64.trunc_sat_f32_s", "i64.trunc_sat_f32_u", "i64.trunc_sat_f64_s", "i64.trunc_sat_f64_u"};
      if (sub < 8) {
        WA_POP(1); WA_PUSH(sub < 4 ? 0x7f : 0x7e);
        wa_print(out, "\t%s\n", saturating[sub]);
      } else if (sub == 10) {
        WA_POP(3);
        if (wa_unsigned(r) || wa_unsigned(r))
          g->failed = true;
        wa_print(out, "\tmemory.copy 0, 0\n");
      } else if (sub == 11) {
        WA_POP(3);
        if (wa_unsigned(r))
          g->failed = true;
        wa_print(out, "\tmemory.fill 0\n");
      } else
        g->failed = true;
    } else if (opcode == 0xfd) {
      uint64_t sub = wa_unsigned(r);
      if (sub == 0 || sub == 11) {
        uint64_t align = wa_unsigned(r), offset = wa_unsigned(r);
        if (sub == 0) { WA_POP(1); WA_PUSH(0x7b); } else WA_POP(2);
        wa_print(out, "\t%s %" PRIu64 " # p2align=%" PRIu64 "\n",
                 sub == 0 ? "v128.load" : "v128.store", offset, align);
      } else if (sub == 13) {
        WA_POP(2); WA_PUSH(0x7b);
        wa_print(out, "\ti8x16.shuffle ");
        for (unsigned li = 0; li < 16; ++li) {
          unsigned lb = wa_byte(r);
          wa_print(out, "%s%u", li ? ", " : "", lb);
        }
        wa_print(out, "\n");
      } else if (sub == 27 || sub == 29 || sub == 31 || sub == 33) {
        unsigned lane = wa_byte(r);
        WA_POP(1);
        WA_PUSH(sub == 27 ? 0x7f : sub == 29 ? 0x7e : sub == 31 ? 0x7d : 0x7c);
        const char *m = sub == 27 ? "i32x4.extract_lane" : sub == 29 ? "i64x2.extract_lane" :
                        sub == 31 ? "f32x4.extract_lane" : "f64x2.extract_lane";
        wa_print(out, "\t%s %u\n", m, lane);
      } else if (sub == 28 || sub == 30 || sub == 32 || sub == 34) {
        unsigned lane = wa_byte(r);
        WA_POP(2); WA_PUSH(0x7b);
        const char *m = sub == 28 ? "i32x4.replace_lane" : sub == 30 ? "i64x2.replace_lane" :
                        sub == 32 ? "f32x4.replace_lane" : "f64x2.replace_lane";
        wa_print(out, "\t%s %u\n", m, lane);
      } else {
        const char *m =
            sub == 14 ? "i8x16.swizzle" :
            sub == 15 ? "i8x16.splat" : sub == 16 ? "i16x8.splat" : sub == 17 ? "i32x4.splat" :
            sub == 18 ? "i64x2.splat" : sub == 19 ? "f32x4.splat" : sub == 20 ? "f64x2.splat" :
            sub == 35 ? "i8x16.eq" :
            sub == 55 ? "i32x4.eq" : sub == 56 ? "i32x4.ne" : sub == 57 ? "i32x4.lt_s" : sub == 59 ? "i32x4.gt_s" :
            sub == 61 ? "i32x4.le_s" : sub == 63 ? "i32x4.ge_s" :
            sub == 65 ? "f32x4.eq" : sub == 66 ? "f32x4.ne" : sub == 67 ? "f32x4.lt" : sub == 68 ? "f32x4.gt" :
            sub == 69 ? "f32x4.le" : sub == 70 ? "f32x4.ge" :
            sub == 71 ? "f64x2.eq" : sub == 72 ? "f64x2.ne" : sub == 73 ? "f64x2.lt" : sub == 74 ? "f64x2.gt" :
            sub == 75 ? "f64x2.le" : sub == 76 ? "f64x2.ge" :
            sub == 77 ? "v128.not" : sub == 78 ? "v128.and" : sub == 80 ? "v128.or" :
            sub == 81 ? "v128.xor" : sub == 82 ? "v128.bitselect" :
            sub == 96 ? "i8x16.abs" : sub == 97 ? "i8x16.neg" : sub == 100 ? "i8x16.bitmask" :
            sub == 110 ? "i8x16.add" : sub == 113 ? "i8x16.sub" :
            sub == 119 ? "i8x16.min_u" : sub == 121 ? "i8x16.max_u" :
            sub == 128 ? "i16x8.abs" : sub == 129 ? "i16x8.neg" : sub == 132 ? "i16x8.bitmask" :
            sub == 142 ? "i16x8.add" : sub == 145 ? "i16x8.sub" : sub == 149 ? "i16x8.mul" :
            sub == 150 ? "i16x8.min_s" : sub == 152 ? "i16x8.max_s" :
            sub == 160 ? "i32x4.abs" : sub == 161 ? "i32x4.neg" : sub == 164 ? "i32x4.bitmask" :
            sub == 171 ? "i32x4.shl" : sub == 172 ? "i32x4.shr_s" : sub == 173 ? "i32x4.shr_u" :
            sub == 174 ? "i32x4.add" : sub == 177 ? "i32x4.sub" : sub == 181 ? "i32x4.mul" :
            sub == 182 ? "i32x4.min_s" : sub == 183 ? "i32x4.min_u" :
            sub == 184 ? "i32x4.max_s" : sub == 185 ? "i32x4.max_u" :
            sub == 193 ? "i64x2.neg" : sub == 196 ? "i64x2.bitmask" :
            sub == 203 ? "i64x2.shl" : sub == 204 ? "i64x2.shr_s" : sub == 205 ? "i64x2.shr_u" :
            sub == 206 ? "i64x2.add" : sub == 209 ? "i64x2.sub" : sub == 213 ? "i64x2.mul" :
            sub == 214 ? "i64x2.eq" : sub == 215 ? "i64x2.ne" : sub == 217 ? "i64x2.gt_s" :
            sub == 224 ? "f32x4.abs" : sub == 225 ? "f32x4.neg" : sub == 227 ? "f32x4.sqrt" :
            sub == 228 ? "f32x4.add" : sub == 229 ? "f32x4.sub" : sub == 230 ? "f32x4.mul" :
            sub == 231 ? "f32x4.div" : sub == 232 ? "f32x4.min" : sub == 233 ? "f32x4.max" :
            sub == 236 ? "f64x2.abs" : sub == 237 ? "f64x2.neg" : sub == 239 ? "f64x2.sqrt" :
            sub == 240 ? "f64x2.add" : sub == 241 ? "f64x2.sub" : sub == 242 ? "f64x2.mul" :
            sub == 243 ? "f64x2.div" : sub == 244 ? "f64x2.min" : sub == 245 ? "f64x2.max" :
            sub == 250 ? "f32x4.convert_i32x4_s" : NULL;
        bool bitmask = sub == 100 || sub == 132 || sub == 164 || sub == 196;
        bool unary = bitmask || (sub >= 15 && sub <= 20) || sub == 77 ||
                     sub == 96 || sub == 97 || sub == 128 || sub == 129 ||
                     sub == 160 || sub == 161 || sub == 193 ||
                     sub == 224 || sub == 225 || sub == 227 ||
                     sub == 236 || sub == 237 || sub == 239 || sub == 250;
        WA_POP(sub == 82 ? 3 : unary ? 1 : 2);
        WA_PUSH(bitmask ? 0x7f : 0x7b);
        if (m) wa_print(out, "\t%s\n", m);
        else g->failed = true;
      }
    } else
      g->failed = true;
  }
#undef WA_PUSH
#undef WA_POP
  free(ltypes.p);
  if (depth || r->at != end)
    g->failed = true;
}
bool wasm_assembly_write(WG *g, const char *path, unsigned init_type) {
  WB out = {0};
  wa_print(
      &out,
      "# Dyn independent WebAssembly assembly\n.tabletype "
      "__indirect_function_table, funcref\n.globaltype __stack_pointer, i32\n");
  for (size_t i = 0; i < g->ir->function_count; ++i) {
    const DynIrFunction *f = &g->ir->functions[i];
    if (f->generic && !f->instance)
      continue;
    wa_print(&out, ".functype ");
    wa_print_sym(&out, g->symbols[g->fn_symbol[i]].name);
    wa_print(&out, " ");
    wa_signature(g, &out, g->fn_type[i]);
    wa_print(&out, "\n");
  }
  wa_print(&out, ".functype dyn_initialize () -> ()\n");
  WARead r = {g->code.p, 0, g->code.n, g};
  size_t reloc_cursor = 0;
  (void)wa_unsigned(&r);
  for (size_t i = 0; i < g->ir->function_count && !g->failed; ++i) {
    const DynIrFunction *f = &g->ir->functions[i];
    if (f->foreign || (f->generic && !f->instance))
      continue;
    wa_body(g, &out, &r, &reloc_cursor, &g->symbols[g->fn_symbol[i]],
            g->fn_type[i]);
  }
  if (!g->failed)
    wa_body(g, &out, &r, &reloc_cursor, &g->symbols[g->init_symbol], init_type);
  wa_print(&out, "\n.section .data.dyn,\"\",@\n.p2align 4\n");
  size_t pos = 0;
  for (size_t i = 0; i <= g->ns; ++i) {
    const WSym *s = i < g->ns ? &g->symbols[i] : NULL;
    if (s && (s->kind != 1 || (s->flags & 0x10)))
      continue;
    size_t stop = s ? s->offset : g->data.n;
    if (stop < pos || stop > g->data.n) {
      g->failed = true;
      break;
    }
    while (pos < stop) {
      wa_print(&out, ".ascii \"");
      for (unsigned j = 0; j < 16 && pos < stop; ++j)
        wa_print(&out, "\\%03o", g->data.p[pos++]);
      wa_print(&out, "\"\n");
    }
    if (!s)
      break;
    if (!(s->flags & 2)) {
      wa_print(&out, ".globl ");
      wa_print_sym(&out, s->name);
      wa_print(&out, "\n");
    }
    wa_print(&out, ".type ");
    wa_print_sym(&out, s->name);
    wa_print(&out, ",@object\n");
    wa_print_sym(&out, s->name);
    wa_print(&out, ":\n.size ");
    wa_print_sym(&out, s->name);
    wa_print(&out, ",%u\n", s->size);
  }
  bool ok = !g->failed && backend_write_object(path, out.p, out.n);
  free(out.p);
  return ok;
}
