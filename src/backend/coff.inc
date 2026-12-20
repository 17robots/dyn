/* COFF (x86-64 Windows) object writer, included by driver.c.

   The emitter records symbols and relocations in ELF form. This writer maps
   them onto COFF sections and moves RELA addends into the relocated bytes,
   as COFF requires. Sections: .text, .rdata (string literals), .bss (mutable
   globals), .rdata (constant globals, which carry ADDR64 relocations), .data
   (mutable globals with constant initializers, ELF .data), the
   .xdata/.pdata unwind tables Windows needs to walk native frames, and, with
   debug info, DWARF sections as MinGW toolchains and LLVM's own Windows debug
   builds use. */

enum { COFF_TEXT = 1, COFF_RODATA, COFF_DATA, COFF_CONSTANTS, COFF_INITIALIZED, COFF_XDATA, COFF_PDATA, COFF_DEBUG, COFF_DEBUG_S = COFF_DEBUG + BACKEND_DWARF_SECTION_COUNT, COFF_SECTION_LIMIT = COFF_DEBUG_S };
enum { DYN_COFF_REL_AMD64_ADDR64 = 1, DYN_COFF_REL_AMD64_ADDR32NB = 3, DYN_COFF_REL_AMD64_REL32 = 4, DYN_COFF_REL_AMD64_SECTION = 10, DYN_COFF_REL_AMD64_SECREL = 11, DYN_COFF_SYNTH_SECTION = 0xfe };

static void put16(unsigned char *p, uint16_t v) { p[0] = (unsigned char)v; p[1] = (unsigned char)(v >> 8); }
static void put32(unsigned char *p, uint32_t v) { for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(v >> 8 * i); }
static void put64(unsigned char *p, uint64_t v) { for (unsigned i = 0; i < 8; ++i) p[i] = (unsigned char)(v >> 8 * i); }

static void coff_append(Bytes *b, const void *data, size_t n) {
  if (reserve(b, b->n + n)) { memcpy(b->data + b->n, data, n); b->n += n; }
}

/* ELF section index (driver.c layout) to COFF section number; 0 is undefined. */
static int coff_section(unsigned shndx) {
  return shndx == 1 ? COFF_TEXT : shndx == 2 ? COFF_RODATA : shndx == 8 ? COFF_DATA : shndx == 11 ? COFF_CONSTANTS
       : shndx == 13 ? COFF_INITIALIZED : 0;
}

/* Relocations of one section: 10 bytes each, with the in-place addend written
   into `bytes`. A null symbol_map means the symbols are already COFF section
   symbols; there R_X86_64_32 is a section offset and type 0 an image-relative
   address. Returns false for a relocation COFF cannot express. */
static bool coff_relocations(bool a64, const Elf64_Rela *items, size_t count, unsigned char *bytes, size_t size,
                             const unsigned *symbol_map, unsigned symbol_count, unsigned char *out) {
  for (size_t i = 0; i < count; ++i) {
    const Elf64_Rela *r = &items[i];
    unsigned symbol = (unsigned)ELF64_R_SYM(r->r_info), type = (unsigned)ELF64_R_TYPE(r->r_info);
    if ((symbol_map && symbol >= symbol_count) || r->r_offset > UINT32_MAX) return false;
    unsigned coff;
    if (a64 && symbol_map) {
      if (type != R_AARCH64_ABS64 && r->r_offset + 4 > size) return false;
      uint32_t insn = type != R_AARCH64_ABS64 ? (uint32_t)bytes[r->r_offset] | (uint32_t)bytes[r->r_offset+1]<<8 | (uint32_t)bytes[r->r_offset+2]<<16 | (uint32_t)bytes[r->r_offset+3]<<24 : 0;
      switch (type) {
      case R_AARCH64_ABS64:
        if (r->r_offset+8>size) return false;
        put64(bytes+r->r_offset,(uint64_t)r->r_addend); coff=14; break;
      case R_AARCH64_CALL26: coff=3; break;
      case R_AARCH64_ADR_PREL_PG_HI21:
        if (r->r_addend<0 || r->r_addend>0x7fffff) return false;
        insn|=((uint32_t)r->r_addend & 3)<<29 | (((uint32_t)r->r_addend>>2)&0x7ffff)<<5;
        put32(bytes+r->r_offset,insn); coff=4; break;
      case R_AARCH64_ADD_ABS_LO12_NC:
        insn|=((uint32_t)r->r_addend & 0xfff)<<10; put32(bytes+r->r_offset,insn); coff=6; break;
      case R_AARCH64_TLSLE_ADD_TPREL_HI12: coff=10; break; /* IMAGE_REL_ARM64_SECREL_HIGH12A */
      case R_AARCH64_TLSLE_ADD_TPREL_LO12_NC: coff=9; break; /* IMAGE_REL_ARM64_SECREL_LOW12A */
      default: return false;
      }
      put32(out+10*i,(uint32_t)r->r_offset); put32(out+10*i+4,symbol_map[symbol]); put16(out+10*i+8,(uint16_t)coff);
      continue;
    }
    if (!symbol_map && type == DYN_COFF_SYNTH_SECTION) {
      if (r->r_offset + 2 > size) return false;
      put16(bytes + r->r_offset, 0);
      coff = a64 ? 13u : DYN_COFF_REL_AMD64_SECTION;
      put32(out + 10 * i, (uint32_t)r->r_offset); put32(out + 10 * i + 4, symbol); put16(out + 10 * i + 8, (uint16_t)coff);
      continue;
    }
    if (!symbol_map && type != R_X86_64_64) {
      if (r->r_offset + 4 > size || (type && type != R_X86_64_32)) return false;
      put32(bytes + r->r_offset, (uint32_t)r->r_addend);
      coff = type ? DYN_COFF_REL_AMD64_SECREL : DYN_COFF_REL_AMD64_ADDR32NB;
    } else if (type == R_X86_64_64) {
      if (r->r_offset + 8 > size) return false;
      put64(bytes + r->r_offset, (uint64_t)r->r_addend); coff = DYN_COFF_REL_AMD64_ADDR64;
    } else if (type == R_X86_64_PC32 || type == R_X86_64_PLT32) {
      /* COFF REL32 is relative to the end of the field; ELF folds that -4 into the addend. */
      int64_t addend = r->r_addend + 4;
      if (r->r_offset + 4 > size || addend < INT32_MIN || addend > INT32_MAX) return false;
      put32(bytes + r->r_offset, (uint32_t)addend); coff = DYN_COFF_REL_AMD64_REL32;
    } else if (type == R_X86_64_TPOFF32) {
      if (r->r_offset + 4 > size) return false;
      put32(bytes + r->r_offset, (uint32_t)r->r_addend); coff = DYN_COFF_REL_AMD64_SECREL;
    } else return false;
    if (a64) coff = coff == DYN_COFF_REL_AMD64_ADDR64 ? 14 : coff == DYN_COFF_REL_AMD64_SECREL ? 8 : 2;
    put32(out + 10 * i, (uint32_t)r->r_offset); put32(out + 10 * i + 4, symbol_map ? symbol_map[symbol] : symbol); put16(out + 10 * i + 8, (uint16_t)coff);
  }
  return true;
}

/* UNWIND_INFO for the isa_enter/SSA prologue: push rbp; mov rbp, rsp; save
   RSI/RDI/RBX/R12 in the home area; allocate the frame; optionally save
   R13-R15 below RBP; optionally save XMM6-XMM15 at [rsp + off]. Codes are
   listed last-instruction first. */
static void coff_unwind_info(Bytes *out, const uint32_t frame[5]) {
  uint32_t size = frame[2];
  unsigned char codes[128];
  unsigned n = 0;
  static const unsigned char extra_regs[] = {13, 14, 15};
  unsigned extra_saved = 0, extra_order[3];
  for (unsigned e = 0; e < 3; ++e) if (frame[3] >> (4 + e) & 1) extra_order[extra_saved++] = e;
  uint32_t extra_base_qwords = frame[3] >> 7;
  uint32_t xmm_mask = frame[4] & 0x3ffu;
  uint32_t xmm_base_owords = frame[4] >> 10;
  unsigned xmm_saved = 0, xmm_order[10];
  for (unsigned x = 0; x < 10; ++x) if (xmm_mask >> x & 1) xmm_order[xmm_saved++] = 6u + x;
  uint32_t extra_bytes = 0, xmm_bytes = 0;
  for (unsigned k = 0; k < extra_saved; ++k) {
    int32_t disp = -(int32_t)(size - 8u * extra_base_qwords) - 8 * (int32_t)k;
    extra_bytes += (disp >= -128 && disp <= 127) ? 4u : 7u;
  }
  for (unsigned k = 0; k < xmm_saved; ++k) {
    unsigned reg = xmm_order[k];
    uint32_t off = (xmm_base_owords + k) * 16u;
    xmm_bytes += (reg >= 8 ? 1u : 0u) + 4u + (off == 0 ? 0u : off <= 127u ? 1u : 4u);
  }
  uint32_t post_bytes = extra_bytes + xmm_bytes;
  uint32_t alloc_end = frame[1] >= post_bytes ? frame[1] - post_bytes : 0;
  uint32_t extra_end_off[3], xmm_end_off[10];
  uint32_t cur = alloc_end;
  for (unsigned k = 0; k < extra_saved; ++k) {
    int32_t disp = -(int32_t)(size - 8u * extra_base_qwords) - 8 * (int32_t)k;
    cur += (disp >= -128 && disp <= 127) ? 4u : 7u;
    extra_end_off[k] = cur;
  }
  for (unsigned k = 0; k < xmm_saved; ++k) {
    unsigned reg = xmm_order[k];
    uint32_t off = (xmm_base_owords + k) * 16u;
    cur += (reg >= 8 ? 1u : 0u) + 4u + (off == 0 ? 0u : off <= 127u ? 1u : 4u);
    xmm_end_off[k] = cur;
  }
  for (unsigned k = xmm_saved; k > 0; --k) {
    unsigned reg = xmm_order[k - 1];
    uint32_t slot_o = xmm_base_owords + (k - 1);
    if (slot_o <= 0xffffu) {
      codes[n++] = (unsigned char)xmm_end_off[k - 1];
      codes[n++] = (unsigned char)(8u | reg << 4); /* UWOP_SAVE_XMM128 */
      put16(codes + n, (uint16_t)slot_o); n += 2;
    } else {
      codes[n++] = (unsigned char)xmm_end_off[k - 1];
      codes[n++] = (unsigned char)(9u | reg << 4); /* UWOP_SAVE_XMM128_FAR */
      put32(codes + n, slot_o * 16u); n += 4;
    }
  }
  for (unsigned k = extra_saved; k > 0; --k) {
    unsigned reg = extra_regs[extra_order[k - 1]];
    uint32_t slot_q = extra_base_qwords - (k - 1);
    if (slot_q <= 0xffffu) {
      codes[n++] = (unsigned char)extra_end_off[k - 1];
      codes[n++] = (unsigned char)(4 | reg << 4);
      put16(codes + n, (uint16_t)slot_q); n += 2;
    } else {
      codes[n++] = (unsigned char)extra_end_off[k - 1];
      codes[n++] = (unsigned char)(5 | reg << 4);
      put32(codes + n, slot_q * 8u); n += 4;
    }
  }
  if (size > 0) {
    if (size <= 128) { codes[n++] = (unsigned char)alloc_end; codes[n++] = (unsigned char)(2 | (size - 8) / 8 << 4); }
    else if (size <= 524280) {
      codes[n++] = (unsigned char)alloc_end; codes[n++] = 1;
      put16(codes + n, (uint16_t)(size / 8)); n += 2;
    } else {
      codes[n++] = (unsigned char)alloc_end; codes[n++] = 1 | 1 << 4;
      put32(codes + n, size); n += 4;
    }
  }
  /* Home-area saves of RSI, RDI, RBX and R12 (frame[3] bits 0..3), each a
     four-byte mov after push rbp; mov rbp, rsp, newest first.
     UWOP_SAVE_NONVOL offsets are eight-byte units above RBP (or RSP after
     UWOP_ALLOC unwinds back to RBP when post_alloc_saves != 0). */
  static const unsigned char registers[] = {6, 7, 3, 12};
  unsigned saved = 0, order[4];
  for (unsigned h = 0; h < 4; ++h) if (frame[3] >> h & 1) order[saved++] = h;
  for (unsigned k = saved; k > 0; --k) {
    unsigned h = order[k - 1];
    codes[n++] = (unsigned char)(4 + 4 * k); codes[n++] = (unsigned char)(4 | registers[h] << 4);
    codes[n++] = (unsigned char)(2 + h); codes[n++] = 0;
  }
  bool post_alloc_saves = extra_saved != 0 || xmm_saved != 0;
  if (post_alloc_saves) {
    codes[n++] = 1; codes[n++] = 0 | 5 << 4;
  } else {
    const unsigned char fixed[] = {4, 3, 1, 0 | 5 << 4};
    memcpy(codes + n, fixed, sizeof(fixed)); n += sizeof(fixed);
  }
  unsigned slots = n / 2;
  unsigned char header[4] = {1, (unsigned char)frame[1], (unsigned char)slots, post_alloc_saves ? 0 : 5};
  coff_append(out, header, 4); coff_append(out, codes, n);
  if (slots & 1) { unsigned char pad[2] = {0}; coff_append(out, pad, 2); }
}

static bool coff_arm_unwind(BackendContext *ctx, Bytes *out, unsigned frame, uint32_t end) {
  const uint32_t *f=ctx->unwind_frames[frame];
  unsigned epilogues=0;
  for (unsigned i=0;i<ctx->arm_epilogue_count;++i) epilogues += ctx->arm_epilogues[i][0]==frame;
  if ((end-f[0])/4 > 0x3ffff || epilogues>65535) { backend_report(ctx,"native backend: Windows ARM64 unwind format limit exceeded (function must be below 1 MiB with at most 65535 epilogues)\n"); return false; }
  Bytes codes={0};
  uint32_t left=f[2], last=left%4080;
  while (left) {
    uint32_t chunk=last?last:4080; last=0;
    unsigned char bytes[3]={0xe3,0,0}; /* store probe has no unwind effect */
    if (chunk<512) { bytes[1]=(unsigned char)(chunk/16); coff_append(&codes,bytes,2); }
    else { bytes[1]=(unsigned char)(0xc0 | (chunk/16)>>8); bytes[2]=(unsigned char)(chunk/16); coff_append(&codes,bytes,3); }
    left-=chunk;
  }
  unsigned char tail[]={0xe1,0x81,0xe4}; /* set_fp; save_fplr_x 16; end */
  coff_append(&codes,tail,sizeof(tail));
  unsigned epilogue_index=(unsigned)codes.n;
  coff_append(&codes,tail,sizeof(tail));
  while (codes.n%4) { unsigned char pad=0xe3; coff_append(&codes,&pad,1); }
  unsigned words=(unsigned)codes.n/4;
  if (words>255 || epilogue_index>1023 || codes.failed) { backend_report(ctx,"native backend: Windows ARM64 unwind instruction record exceeds format capacity\n"); free(codes.data); return false; }
  bool extended=words>31 || epilogues>31;
  unsigned char header[8]={0};
  put32(header,(end-f[0])/4 | (extended?0:epilogues)<<22 | (extended?0:words)<<27);
  if (extended) put32(header+4,epilogues | words<<16);
  coff_append(out,header,extended?8:4);
  for (unsigned i=0;i<ctx->arm_epilogue_count;++i) if (ctx->arm_epilogues[i][0]==frame) {
    unsigned char scope[4]; put32(scope,(ctx->arm_epilogues[i][1]-f[0])/4 | epilogue_index<<22); coff_append(out,scope,4);
  }
  coff_append(out,codes.data,codes.n); free(codes.data); return !out->failed;
}

static void coff_cv_pad4(Bytes *b) {
  static const unsigned char z[4] = {0};
  size_t rem = b->n & 3u;
  if (rem) coff_append(b, z, 4u - rem);
}

static bool coff_cv_reloc(Elf64_Rela **rels, size_t *count, size_t *cap, size_t offset, unsigned sym, unsigned type, int64_t addend) {
  if (*count == *cap) {
    size_t next = *cap ? *cap * 2 : 32;
    Elf64_Rela *grown = realloc(*rels, next * sizeof(*grown));
    if (!grown) return false;
    *rels = grown;
    *cap = next;
  }
  (*rels)[(*count)++] = (Elf64_Rela){.r_offset = offset, .r_info = ELF64_R_INFO(sym, type), .r_addend = addend};
  return true;
}

/* Build CodeView v4 (.debug$S) symbols, string table, file checksums, and line
   table for Windows debuggers (WinDbg, Visual Studio, llvm-pdbutil). */
static bool coff_build_codeview(BackendContext *ctx, const char *obj_path, const Elf64_Sym *symbols, unsigned symbol_count,
                                const char *strings, Bytes *out, Elf64_Rela **rels, size_t *rel_count) {
  unsigned char sig[4];
  put32(sig, 4u); /* CV_SIGNATURE_C13 */
  coff_append(out, sig, 4);

  /* Subsection 1: DEBUG_S_SYMBOLS (0xF1) */
  Bytes syms = {0};
  size_t rel_cap = 0;
  /* S_OBJNAME (0x1101) */
  {
    (void)obj_path;
    const char *name = "dyn.obj";
    size_t nlen = strlen(name) + 1;
    size_t rec_len = 2 + 4 + nlen;
    size_t pad = (4 - ((2 + rec_len) & 3u)) & 3u;
    unsigned char hdr[8];
    put16(hdr, (uint16_t)(rec_len + pad));
    put16(hdr + 2, 0x1101u);
    put32(hdr + 4, 0u);
    coff_append(&syms, hdr, 8);
    coff_append(&syms, name, nlen);
    static const unsigned char z[4] = {0};
    if (pad) coff_append(&syms, z, pad);
  }
  /* S_COMPILE3 (0x113C) */
  {
    const char *ver = "dyn";
    size_t vlen = strlen(ver) + 1;
    size_t rec_len = 2 + 4 + 2 + 16 + vlen;
    size_t pad = (4 - ((2 + rec_len) & 3u)) & 3u;
    unsigned char hdr[26] = {0};
    put16(hdr, (uint16_t)(rec_len + pad));
    put16(hdr + 2, 0x113cu);
    put32(hdr + 4, 0u); /* flags/lang */
    put16(hdr + 8, ctx->a64 ? 0x00f6u : 0x00d0u); /* CV_CFL_ARM64 / CV_CFL_X64 */
    coff_append(&syms, hdr, 26);
    coff_append(&syms, ver, vlen);
    static const unsigned char z[4] = {0};
    if (pad) coff_append(&syms, z, pad);
  }
  size_t syms_base = out->n + 8; /* offset of DEBUG_S_SYMBOLS payload in .debug$S */
  for (unsigned i = 0; i < symbol_count; ++i) {
    const Elf64_Sym *s = &symbols[i];
    if (s->st_shndx != 1 || (s->st_info & 0xfu) != STT_FUNC) continue;
    const char *name = strings + s->st_name;
    size_t nlen = strlen(name) + 1;
    /* S_GPROC32_ID (0x1147): kind(2)+parent(4)+end(4)+next(4)+len(4)+dbg_start(4)+dbg_end(4)+type(4)+off(4)+seg(2)+flags(1)+name */
    size_t rec_len = 2 + 28 + 4 + 2 + 1 + nlen;
    size_t pad = (4 - ((2 + rec_len) & 3u)) & 3u;
    unsigned char hdr[39] = {0};
    put16(hdr, (uint16_t)(rec_len + pad));
    put16(hdr + 2, 0x1147u);
    uint32_t flen = (uint32_t)(s->st_size ? s->st_size : 1);
    put32(hdr + 16, flen);
    put32(hdr + 24, flen);
    size_t off_pos = syms_base + syms.n + 32;
    size_t seg_pos = syms_base + syms.n + 36;
    if (!coff_cv_reloc(rels, rel_count, &rel_cap, off_pos, COFF_TEXT - 1u, R_X86_64_32, (int64_t)s->st_value) ||
        !coff_cv_reloc(rels, rel_count, &rel_cap, seg_pos, COFF_TEXT - 1u, DYN_COFF_SYNTH_SECTION, 0)) {
      free(syms.data);
      return false;
    }
    coff_append(&syms, hdr, 39);
    coff_append(&syms, name, nlen);
    static const unsigned char z[4] = {0};
    if (pad) coff_append(&syms, z, pad);
    /* S_PROC_ID_END (0x114F) */
    unsigned char end_rec[4];
    put16(end_rec, 2u);
    put16(end_rec + 2, 0x114fu);
    coff_append(&syms, end_rec, 4);
  }
  unsigned char sub_hdr[8];
  put32(sub_hdr, 0xf1u);
  put32(sub_hdr + 4, (uint32_t)syms.n);
  coff_append(out, sub_hdr, 8);
  coff_append(out, syms.data, syms.n);
  free(syms.data);
  coff_cv_pad4(out);

  /* Subsection 2 & 3: DEBUG_S_STRINGTABLE (0xF3) + DEBUG_S_FILECHKSMS (0xF4) */
  const char *src_path = (ctx->debug_source && ctx->debug_source->path) ? ctx->debug_source->path : "main.dyn";
  size_t sp_len = strlen(src_path) + 1;
  put32(sub_hdr, 0xf3u);
  put32(sub_hdr + 4, (uint32_t)(1 + sp_len));
  coff_append(out, sub_hdr, 8);
  unsigned char nul = 0;
  coff_append(out, &nul, 1);
  coff_append(out, src_path, sp_len);
  coff_cv_pad4(out);

  put32(sub_hdr, 0xf4u);
  put32(sub_hdr + 4, 8u);
  coff_append(out, sub_hdr, 8);
  unsigned char chk[8] = {0};
  put32(chk, 1u); /* offset 1 in DEBUG_S_STRINGTABLE */
  coff_append(out, chk, 8);

  /* Subsection 4: DEBUG_S_LINES (0xF2) if line rows exist */
  if (ctx->trace_row_count > 0 && ctx->text.n > 0) {
    uint32_t nlines = (uint32_t)ctx->trace_row_count;
    uint32_t block_bytes = 12u + nlines * 8u;
    uint32_t sub_bytes = 12u + block_bytes;
    put32(sub_hdr, 0xf2u);
    put32(sub_hdr + 4, sub_bytes);
    coff_append(out, sub_hdr, 8);
    size_t lines_base = out->n;
    if (!coff_cv_reloc(rels, rel_count, &rel_cap, lines_base + 0, COFF_TEXT - 1u, R_X86_64_32, 0) ||
        !coff_cv_reloc(rels, rel_count, &rel_cap, lines_base + 4, COFF_TEXT - 1u, DYN_COFF_SYNTH_SECTION, 0))
      return false;
    unsigned char lhdr[24] = {0};
    put32(lhdr + 8, (uint32_t)ctx->text.n); /* cbCon */
    put32(lhdr + 12, 0u); /* file_id = offset 0 in DEBUG_S_FILECHKSMS */
    put32(lhdr + 16, nlines);
    put32(lhdr + 20, block_bytes);
    coff_append(out, lhdr, 24);
    for (uint32_t i = 0; i < nlines; ++i) {
      unsigned char row[8];
      put32(row, ctx->trace_rows[i].pc);
      put32(row + 4, (ctx->trace_rows[i].line & 0x00ffffffu) | 0x80000000u);
      coff_append(out, row, 8);
    }
    coff_cv_pad4(out);
  }
  return !out->failed;
}

static bool write_coff(BackendContext *ctx, const char *path, const Elf64_Sym *symbols, unsigned symbol_count, const char *strings,
                       const BackendDwarfOutput *debug) {
  /* COFF symbols: one static symbol per section, then every ELF symbol after the
     section symbols driver.c reserved. */
  /* Null, the .rodata section symbol and, with debug info, the .text and DWARF
     section symbols; COFF section symbols replace them all. */
  bool has_tls = ctx->tdata_image.n > 0 || ctx->tbss_size > 0;
  unsigned section_symbols = ctx->dwarf ? 3 + BACKEND_DWARF_SECTION_COUNT : 2;
  unsigned base_sections = ctx->dwarf ? COFF_SECTION_LIMIT : COFF_PDATA;
  unsigned sec_tls = has_tls ? base_sections + 1 : 0; /* 1-based COFF section number */
  unsigned section_count = base_sections + (has_tls ? 1 : 0);
  unsigned coff_count = section_count + symbol_count - section_symbols;
  unsigned *symbol_map = calloc(symbol_count, sizeof(*symbol_map));
  if (!symbol_map) return false;
  symbol_map[1] = COFF_RODATA - 1;
  for (unsigned i = section_symbols; i < symbol_count; ++i) symbol_map[i] = section_count + i - section_symbols;

  unsigned char *tls_buf = NULL;
  size_t tls_size = 0, tls_tbss_base = 0;
  if (has_tls) {
    size_t tbss_align = ctx->tbss_align > 16 ? ctx->tbss_align : 16;
    tls_tbss_base = (ctx->tdata_image.n + tbss_align - 1) & ~(tbss_align - 1);
    tls_size = tls_tbss_base + ctx->tbss_size;
    if (tls_size) {
      tls_buf = calloc(tls_size, 1);
      if (!tls_buf) { free(symbol_map); return false; }
      if (ctx->tdata_image.n) memcpy(tls_buf, ctx->tdata_image.data, ctx->tdata_image.n);
    }
  }

  /* .pdata: {begin, end, unwind info} per function, image-relative. */
  Bytes xdata = {0}, pdata = {0};
  unsigned frames = ctx->unwind_frame_count;
  Elf64_Rela *table_relocations = calloc((ctx->a64?2:3) * (size_t)frames + 1, sizeof(*table_relocations));
  if (!table_relocations) { free(tls_buf); free(symbol_map); return false; }
  for (unsigned i = 0; i < frames; ++i) {
    const uint32_t *frame = ctx->unwind_frames[i];
    uint32_t entry[3] = {frame[0], i + 1 < frames ? ctx->unwind_frames[i + 1][0] : (uint32_t)ctx->text.n, (uint32_t)xdata.n};
    unsigned fields=ctx->a64?2:3;
    for (unsigned j = 0; j < fields; ++j) {
      bool unwind=j==fields-1;
      table_relocations[fields*i+j]=(Elf64_Rela){.r_offset=4*(size_t)(fields*i+j),
        .r_info=ELF64_R_INFO(unwind?COFF_XDATA-1u:COFF_TEXT-1u,0u), .r_addend=unwind?entry[2]:entry[j]};
    }
    unsigned char zero[12]={0}; coff_append(&pdata,zero,4*fields);
    if (ctx->a64) { if (!coff_arm_unwind(ctx,&xdata,i,entry[1])) { free(tls_buf); free(table_relocations); free(symbol_map); free(xdata.data); free(pdata.data); return false; } }
    else coff_unwind_info(&xdata, frame);
  }

  enum { COFF_MAX_SECTIONS = COFF_SECTION_LIMIT + 1 };
  const unsigned char *contents[COFF_MAX_SECTIONS] = {ctx->text.data, ctx->rodata.data, ctx->globals_data.data,
    ctx->constants_data.data, ctx->data_image.data, xdata.data, pdata.data};
  size_t sizes[COFF_MAX_SECTIONS] = {ctx->text.n, ctx->rodata.n, ctx->globals_data.n, ctx->constants_data.n, ctx->data_image.n,
    xdata.n, pdata.n};
  const char *names[COFF_MAX_SECTIONS] = {".text", ".rdata", ".bss", ".rdata", ".data", ".xdata", ".pdata",
    ".debug_info", ".debug_abbrev", ".debug_line", ".debug_frame", ".debug_loc", ".debug$S"};
  uint32_t coff_aligns[5] = {
    ctx->text_align > 16 ? ctx->text_align : 16,
    ctx->rodata_align > 16 ? ctx->rodata_align : 16,
    ctx->bss_align > 16 ? ctx->bss_align : 16,
    ctx->constants_align > 16 ? ctx->constants_align : 16,
    ctx->data_align > 16 ? ctx->data_align : 16
  };
  uint32_t flags[COFF_MAX_SECTIONS] = {
    0x60500020u, /* code, execute, read, 16-byte aligned */
    0x40500040u, /* initialized data, read, 16-byte aligned */
    0xc0500080u, /* zero-filled data, read, write, 16-byte aligned */
    0x40500040u, /* constant globals, read, 16-byte aligned */
    0xc0500040u, /* .data: initialized data, read, write, 16-byte aligned */
    0x40300040u, /* .xdata: initialized data, read, 4-byte aligned */
    0x40300040u};
  for (unsigned i = 0; i < 5; ++i) {
    uint32_t a = coff_aligns[i] > 8192 ? 8192 : coff_aligns[i];
    uint32_t p = 0;
    while (a > 1) { a >>= 1; ++p; }
    flags[i] = (flags[i] & ~0x00f00000u) | ((p + 1u) << 20);
  }
  const Elf64_Rela *relocations[COFF_MAX_SECTIONS] = {ctx->relocations, NULL, NULL, ctx->constant_relocations, ctx->data_relocations,
    NULL, table_relocations};
  size_t relocation_counts[COFF_MAX_SECTIONS] = {ctx->relocation_count, 0, 0, ctx->constant_relocation_count, ctx->data_relocation_count,
    0, (ctx->a64?2:3) * (size_t)frames};
  /* DWARF relocations name DWARF sections or .text; regroup them per section. */
  Elf64_Rela *debug_relocations = calloc(debug->relocation_count + 1, sizeof(*debug_relocations));
  if (!debug_relocations) { free(tls_buf); free(symbol_map); free(table_relocations); free(xdata.data); free(pdata.data); return false; }
  for (unsigned i = COFF_DEBUG - 1, at = 0; ctx->dwarf && i < COFF_DEBUG - 1 + BACKEND_DWARF_SECTION_COUNT; ++i) {
    const BackendDwarfBytes *section = &debug->sections[i - (COFF_DEBUG - 1)];
    contents[i] = section->data; sizes[i] = section->size;
    flags[i] = 0x42100040u; /* initialized data, discardable, read, 1-byte aligned */
    relocations[i] = debug_relocations + at;
    for (size_t j = 0; j < debug->relocation_count; ++j) {
      const BackendDwarfRelocation *r = &debug->relocations[j];
      if (r->section != i - (COFF_DEBUG - 1)) continue;
      unsigned target = r->target == BACKEND_DWARF_TEXT ? COFF_TEXT : COFF_DEBUG + r->target;
      debug_relocations[at++] = (Elf64_Rela){.r_offset = r->offset, .r_info = ELF64_R_INFO(target - 1u, r->type), .r_addend = r->addend};
      ++relocation_counts[i];
    }
  }
  Bytes cv_debug_s = {0};
  Elf64_Rela *cv_relocations = NULL;
  size_t cv_relocation_count = 0;
  if (ctx->dwarf) {
    if (!coff_build_codeview(ctx, path, symbols, symbol_count, strings, &cv_debug_s, &cv_relocations, &cv_relocation_count)) {
      free(cv_debug_s.data); free(cv_relocations); free(tls_buf); free(symbol_map); free(table_relocations); free(debug_relocations); free(xdata.data); free(pdata.data);
      return false;
    }
    unsigned ci = COFF_DEBUG_S - 1;
    contents[ci] = cv_debug_s.data; sizes[ci] = cv_debug_s.n;
    flags[ci] = 0x42300040u; /* initialized data, discardable, read, 4-byte aligned */
    relocations[ci] = cv_relocations;
    relocation_counts[ci] = cv_relocation_count;
  }
  if (has_tls) {
    unsigned ti = sec_tls - 1;
    uint32_t ta = ctx->tdata_align > ctx->tbss_align ? ctx->tdata_align : ctx->tbss_align;
    if (ta < 16) ta = 16;
    if (ta > 8192) ta = 8192;
    uint32_t tp = 0;
    while (ta > 1) { ta >>= 1; ++tp; }
    names[ti] = ".tls$";
    contents[ti] = tls_buf; sizes[ti] = tls_size;
    flags[ti] = 0xc0000040u | ((tp + 1u) << 20);
    relocations[ti] = ctx->tdata_relocations;
    relocation_counts[ti] = ctx->tdata_relocation_count;
  }

  size_t header = 20 + 40 * section_count, cursor = header, raw[COFF_MAX_SECTIONS], relocation_at[COFF_MAX_SECTIONS];
  for (unsigned i = 0; i < section_count; ++i) {
    raw[i] = cursor = (cursor + 15) & ~(size_t)15;
    if (i != COFF_DATA - 1) cursor += sizes[i];
    else raw[i] = 0;
    /* Over 65535 relocations: the count moves into an extra first entry. */
    size_t entries = relocation_counts[i] + (relocation_counts[i] > 0xfffe);
    relocation_at[i] = cursor; cursor += 10 * entries;
  }
  size_t symbol_table = cursor, string_size = 4;
  for (unsigned i = 0; i < section_count; ++i) if (strlen(names[i]) > 8) string_size += strlen(names[i]) + 1;
  for (unsigned i = section_symbols; i < symbol_count; ++i) {
    size_t length = strlen(strings + symbols[i].st_name);
    if (length > 8) string_size += length + 1;
  }
  bool ok = true;
  size_t total = symbol_table + 18 * (size_t)coff_count + string_size;
  if (total > LIMIT || xdata.failed || pdata.failed) ok = false;
  unsigned char *data = ok ? calloc(total, 1) : NULL;
  if (!data) {
    free(cv_debug_s.data); free(cv_relocations); free(tls_buf); free(symbol_map); free(table_relocations); free(debug_relocations); free(xdata.data); free(pdata.data);
    return false;
  }

  put16(data, ctx->a64 ? 0xaa64 : 0x8664); put16(data + 2, section_count);
  put32(data + 8, (uint32_t)symbol_table); put32(data + 12, coff_count);
  unsigned char *table = data + symbol_table, *string_table = table + 18 * (size_t)coff_count;
  size_t string_at = 4;
  for (unsigned i = 0; i < section_count && ok; ++i) {
    unsigned char *h = data + 20 + 40 * i, *entry = table + 18 * i;
    size_t length = strlen(names[i]);
    /* Section names over eight bytes live in the string table: "/offset" in the
       header and a string table reference in the section symbol. */
    if (length <= 8) { memcpy(h, names[i], length); memcpy(entry, names[i], length); }
    else {
      snprintf((char *)h, 8, "/%zu", string_at); put32(entry + 4, (uint32_t)string_at);
      memcpy(string_table + string_at, names[i], length + 1); string_at += length + 1;
    }
    put16(entry + 12, (uint16_t)(i + 1));
    entry[16] = 3; /* IMAGE_SYM_CLASS_STATIC */
    put32(h + 16, (uint32_t)sizes[i]); put32(h + 20, sizes[i] ? (uint32_t)raw[i] : 0);
    if (sizes[i] && i != COFF_DATA - 1) memcpy(data + raw[i], contents[i], sizes[i]);
    size_t count = relocation_counts[i];
    uint32_t characteristics = flags[i];
    if (count) {
      unsigned char *out = data + relocation_at[i];
      put32(h + 24, (uint32_t)relocation_at[i]);
      if (count > 0xfffe) {
        characteristics |= 0x01000000u; /* IMAGE_SCN_LNK_NRELOC_OVFL */
        put16(h + 32, 0xffff); put32(out, (uint32_t)(count + 1)); out += 10;
      } else put16(h + 32, (uint16_t)count);
      bool raw_sec_syms = i == COFF_PDATA - 1 || (ctx->dwarf && i >= COFF_DEBUG - 1 && i < COFF_SECTION_LIMIT);
      ok = coff_relocations(ctx->a64, relocations[i], count, data + raw[i], sizes[i],
                           raw_sec_syms ? NULL : symbol_map, symbol_count, out);
    }
    put32(h + 36, characteristics);
  }

  for (unsigned i = section_symbols; i < symbol_count && ok; ++i) {
    const Elf64_Sym *symbol = &symbols[i];
    unsigned char *entry = table + 18 * (size_t)symbol_map[i];
    const char *name = strings + symbol->st_name;
    size_t length = strlen(name);
    if (length <= 8) memcpy(entry, name, length);
    else { put32(entry + 4, (uint32_t)string_at); memcpy(string_table + string_at, name, length + 1); string_at += length + 1; }
    bool is_tdata = has_tls && symbol->st_shndx == SHNDX_TDATA;
    bool is_tbss = has_tls && symbol->st_shndx == SHNDX_TBSS;
    int section = (is_tdata || is_tbss) ? (int)sec_tls : coff_section(symbol->st_shndx);
    if (symbol->st_shndx != SHN_UNDEF && !section) { ok = false; break; }
    uint32_t val = is_tbss ? (uint32_t)(tls_tbss_base + symbol->st_value) : (uint32_t)symbol->st_value;
    put32(entry + 8, val); put16(entry + 12, (uint16_t)section);
    put16(entry + 14, (symbol->st_info & 0xf) == STT_FUNC ? 0x20 : 0);
    entry[16] = ELF64_ST_BIND(symbol->st_info) == STB_GLOBAL ? 2 : 3; /* EXTERNAL or STATIC */
  }
  put32(string_table, (uint32_t)string_size);
  if (ok) ok = backend_write_object(path, data, total);
  free(data); free(cv_debug_s.data); free(cv_relocations); free(tls_buf); free(symbol_map); free(table_relocations); free(debug_relocations); free(xdata.data); free(pdata.data);
  return ok;
}
