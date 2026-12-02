/* RISC-V (RV64 and RV32): I, M, A, F, D, Zicsr, Zifencei and the privileged
   instructions, with the common pseudo-instructions. Pattern letters:
     d s t   rd, rs1, rs2 (integer registers)   f g h k  fd, fs1, fs2, fs3
     i       12-bit signed immediate            u        20-bit upper immediate
     j       shift amount                       z        5-bit CSR immediate
     c       CSR (name or number)               m        offset(rs1) address
     M       (rs1) address                      b        branch label
     J       jal target (label)                 S        call target (symbol)
     L       li immediate (up to 32 bits)       F        fence set (iorw)
     R       rounding mode rtz
   Access letters: r read, w write, x read and write, - neither. */
enum {
  RV_R, RV_I, RV_LOAD, RV_STORE, RV_BRANCH, RV_U, RV_JAL, RV_JALR, RV_SHIFT, RV_CSR, RV_CSRI, RV_AMO, RV_LR,
  RV_FIXED, RV_FENCE, RV_SFENCE1, RV_SFENCE2, RV_FR, RV_FR1, RV_FR4, RV_FLOAD, RV_FSTORE, RV_FTOX, RV_XTOF,
  RV_FCMP, RV_VVV, RV_VVV_MACC, RV_VV_S1, RV_VV_S2, RV_VX, RV_VLD, RV_VST,
  /* pseudo-instructions */
  RV_P_MV, RV_P_LI, RV_P_NOT, RV_P_NEG, RV_P_NEGW, RV_P_SEXTW, RV_P_SEQZ, RV_P_SNEZ, RV_P_J, RV_P_JR, RV_P_JALR1,
  RV_P_RET, RV_P_CALL, RV_P_TAIL, RV_P_BZ, RV_P_BSWAP, RV_P_CSRR, RV_P_CSRW, RV_P_CSRWI, RV_P_JAL1, RV_P_LA,
  RV_P_FMV, RV_P_FNEG, RV_P_FABS, RV_P_ZEXTB
};
#define RV_ONLY64 0x100u
#define RV_PSEUDO 0x200u
#define RVE(m, p, a, fmt, op, ex, mem, flow, w) {m, p, a, fmt, op, ex, mem, flow, 0, 0, w, false}
#define RVR(m, f7, f3, op, w) RVE(m, "dst", "wrr", RV_R, (uint32_t)(f7) << 25 | (f3) << 12 | (op), 0, 0, 0, w)
#define RVI(m, f3, op, w) RVE(m, "dsi", "wr-", RV_I, (f3) << 12 | (op), 0, 0, 0, w)
#define RVLD(m, f3, w, only) RVE(m, "dm", "wr", RV_LOAD, (f3) << 12 | 0x03, only, ASM_MEMORY_READ, 0, w)
#define RVST(m, f3, w, only) RVE(m, "tm", "rr", RV_STORE, (f3) << 12 | 0x23, only, ASM_MEMORY_WRITE, 0, w)
#define RVB(m, f3) RVE(m, "stb", "rr-", RV_BRANCH, (f3) << 12 | 0x63, 0, 0, ASM_FLOW_BRANCH, 0)
#define RVSH(m, f6, f3, op, ex, w) RVE(m, "dsj", "wr-", RV_SHIFT, (uint32_t)(f6) << 26 | (f3) << 12 | (op), ex, 0, 0, w)
#define RVAMO(m, f5, f3, w, only) \
  RVE(m, "dtM", "wrr", RV_AMO, (uint32_t)(f5) << 27 | (f3) << 12 | 0x2f, only, ASM_MEMORY_READ_WRITE, 0, w), \
  RVE(m ".aq", "dtM", "wrr", RV_AMO, (uint32_t)(f5) << 27 | 1u << 26 | (f3) << 12 | 0x2f, only, ASM_MEMORY_READ_WRITE, 0, w), \
  RVE(m ".rl", "dtM", "wrr", RV_AMO, (uint32_t)(f5) << 27 | 1u << 25 | (f3) << 12 | 0x2f, only, ASM_MEMORY_READ_WRITE, 0, w), \
  RVE(m ".aqrl", "dtM", "wrr", RV_AMO, (uint32_t)(f5) << 27 | 3u << 25 | (f3) << 12 | 0x2f, only, ASM_MEMORY_READ_WRITE, 0, w)
#define RVLR(m, f3, w, only) \
  RVE(m, "dM", "wr", RV_LR, 2u << 27 | (f3) << 12 | 0x2f, only, ASM_MEMORY_READ, 0, w), \
  RVE(m ".aq", "dM", "wr", RV_LR, 2u << 27 | 1u << 26 | (f3) << 12 | 0x2f, only, ASM_MEMORY_READ, 0, w), \
  RVE(m ".rl", "dM", "wr", RV_LR, 2u << 27 | 1u << 25 | (f3) << 12 | 0x2f, only, ASM_MEMORY_READ, 0, w), \
  RVE(m ".aqrl", "dM", "wr", RV_LR, 2u << 27 | 3u << 25 | (f3) << 12 | 0x2f, only, ASM_MEMORY_READ, 0, w)
#define RVSC(m, f3, w, only) \
  RVE(m, "dtM", "wrr", RV_AMO, 3u << 27 | (f3) << 12 | 0x2f, only, ASM_MEMORY_WRITE, 0, w), \
  RVE(m ".aq", "dtM", "wrr", RV_AMO, 3u << 27 | 1u << 26 | (f3) << 12 | 0x2f, only, ASM_MEMORY_WRITE, 0, w), \
  RVE(m ".rl", "dtM", "wrr", RV_AMO, 3u << 27 | 1u << 25 | (f3) << 12 | 0x2f, only, ASM_MEMORY_WRITE, 0, w), \
  RVE(m ".aqrl", "dtM", "wrr", RV_AMO, 3u << 27 | 3u << 25 | (f3) << 12 | 0x2f, only, ASM_MEMORY_WRITE, 0, w)
#define RVF(m, f7, f3) RVE(m, "fgh", "wrr", RV_FR, (uint32_t)(f7) << 25 | (f3) << 12 | 0x53, 0, 0, 0, 0)
#define RVF1(m, f7, rs2, f3) RVE(m, "fg", "wr", RV_FR1, (uint32_t)(f7) << 25 | (rs2) << 20 | (f3) << 12 | 0x53, 0, 0, 0, 0)
#define RVFX(m, f7, rs2, f3, w) RVE(m, "dgR", "wr-", RV_FTOX, (uint32_t)(f7) << 25 | (rs2) << 20 | 1u << 12 | 0x53, 0, 0, 0, w), \
  RVE(m, "dg", "wr", RV_FTOX, (uint32_t)(f7) << 25 | (rs2) << 20 | 7u << 12 | 0x53, 0, 0, 0, w)
#define RVXF(m, f7, rs2, f3, w) RVE(m, "fs", "wr", RV_XTOF, (uint32_t)(f7) << 25 | (rs2) << 20 | (f3) << 12 | 0x53, 0, 0, 0, w)
#define RVFC(m, f7, f3) RVE(m, "dgh", "wrr", RV_FCMP, (uint32_t)(f7) << 25 | (f3) << 12 | 0x53, 0, 0, 0, 0)
#define RVF4(m, op, fmt) RVE(m, "fghk", "wrrr", RV_FR4, (uint32_t)(fmt) << 25 | 7u << 12 | (op), 0, 0, 0, 0)
#define RVV(m, f6, f3) RVE(m, "vvv", "wrr", RV_VVV, (uint32_t)(f6) << 26 | 1u << 25 | (uint32_t)(f3) << 12 | 0x57u, 0, 0, 0, 0)
#define RVVMACC(m, f6, f3) RVE(m, "vvv", "xrr", RV_VVV_MACC, (uint32_t)(f6) << 26 | 1u << 25 | (uint32_t)(f3) << 12 | 0x57u, 0, 0, 0, 0)
#define RVVLD(m, wbits) RVE(m, "vM", "wr", RV_VLD, 1u << 25 | (uint32_t)(wbits) << 12 | 0x07u, 0, ASM_MEMORY_READ, 0, 0)
#define RVVST(m, wbits) RVE(m, "vM", "rr", RV_VST, 1u << 25 | (uint32_t)(wbits) << 12 | 0x27u, 0, ASM_MEMORY_WRITE, 0, 0)

static const AsmEntry rv_table[] = {
  /* RV32I / RV64I */
  RVE("lui", "du", "w-", RV_U, 0x37, 0, 0, 0, 0),
  RVE("auipc", "du", "w-", RV_U, 0x17, 0, 0, 0, 0),
  RVE("jal", "dJ", "w-", RV_JAL, 0x6f, 0, 0, ASM_FLOW_JUMP, 0),
  RVE("jalr", "dm", "wr", RV_JALR, 0x67, 0, 0, ASM_FLOW_END, 0),
  RVB("beq", 0), RVB("bne", 1), RVB("blt", 4), RVB("bge", 5), RVB("bltu", 6), RVB("bgeu", 7),
  RVLD("lb", 0, 8, 0), RVLD("lh", 1, 16, 0), RVLD("lw", 2, 32, 0), RVLD("lbu", 4, 8, 0), RVLD("lhu", 5, 16, 0),
  RVLD("lwu", 6, 32, RV_ONLY64), RVLD("ld", 3, 64, RV_ONLY64),
  RVST("sb", 0, 8, 0), RVST("sh", 1, 16, 0), RVST("sw", 2, 32, 0), RVST("sd", 3, 64, RV_ONLY64),
  RVI("addi", 0, 0x13, 0), RVI("slti", 2, 0x13, 0), RVI("sltiu", 3, 0x13, 0), RVI("xori", 4, 0x13, 0),
  RVI("ori", 6, 0x13, 0), RVI("andi", 7, 0x13, 0),
  RVSH("slli", 0, 1, 0x13, 0, 0), RVSH("srli", 0, 5, 0x13, 0, 0), RVSH("srai", 16, 5, 0x13, 0, 0),
  RVR("add", 0, 0, 0x33, 0), RVR("sub", 32, 0, 0x33, 0), RVR("sll", 0, 1, 0x33, 0), RVR("slt", 0, 2, 0x33, 0),
  RVR("sltu", 0, 3, 0x33, 0), RVR("xor", 0, 4, 0x33, 0), RVR("srl", 0, 5, 0x33, 0), RVR("sra", 32, 5, 0x33, 0),
  RVR("or", 0, 6, 0x33, 0), RVR("and", 0, 7, 0x33, 0),
  RVE("addiw", "dsi", "wr-", RV_I, 0x1b, RV_ONLY64, 0, 0, 32),
  RVSH("slliw", 0, 1, 0x1b, RV_ONLY64 | 32, 32), RVSH("srliw", 0, 5, 0x1b, RV_ONLY64 | 32, 32),
  RVSH("sraiw", 16, 5, 0x1b, RV_ONLY64 | 32, 32),
  RVE("addw", "dst", "wrr", RV_R, 0x3b, RV_ONLY64, 0, 0, 32), RVE("subw", "dst", "wrr", RV_R, 32u << 25 | 0x3b, RV_ONLY64, 0, 0, 32),
  RVE("sllw", "dst", "wrr", RV_R, 1u << 12 | 0x3b, RV_ONLY64, 0, 0, 32),
  RVE("srlw", "dst", "wrr", RV_R, 5u << 12 | 0x3b, RV_ONLY64, 0, 0, 32),
  RVE("sraw", "dst", "wrr", RV_R, 32u << 25 | 5u << 12 | 0x3b, RV_ONLY64, 0, 0, 32),
  RVE("fence", "FF", "--", RV_FENCE, 0x0f, 0, ASM_MEMORY_READ_WRITE, 0, 0),
  RVE("fence", "", "", RV_FIXED, 0x0ff0000f, 0, ASM_MEMORY_READ_WRITE, 0, 0),
  RVE("fence.tso", "", "", RV_FIXED, 0x8330000f, 0, ASM_MEMORY_READ_WRITE, 0, 0),
  RVE("fence.i", "", "", RV_FIXED, 0x0000100f, 0, ASM_MEMORY_READ_WRITE, 0, 0),
  /* Linux's result comes back in a0; SBI firmware's in a0:a1 (see
     asm_kernel_writes). Semihosting (slli zero, zero, 31; ebreak; srai
     zero, zero, 7) returns in a0 and may write memory. */
  {"ecall", "", "", RV_FIXED, 0x00000073, 0, ASM_MEMORY_READ_WRITE, 0, 0, 0x400u, 0, false},
  {"ebreak", "", "", RV_FIXED, 0x00100073, 0, ASM_MEMORY_READ_WRITE, 0, 0, 0x400u, 0, false},
  /* M */
  RVR("mul", 1, 0, 0x33, 0), RVR("mulh", 1, 1, 0x33, 0), RVR("mulhsu", 1, 2, 0x33, 0), RVR("mulhu", 1, 3, 0x33, 0),
  RVR("div", 1, 4, 0x33, 0), RVR("divu", 1, 5, 0x33, 0), RVR("rem", 1, 6, 0x33, 0), RVR("remu", 1, 7, 0x33, 0),
  RVE("mulw", "dst", "wrr", RV_R, 1u << 25 | 0x3b, RV_ONLY64, 0, 0, 32),
  RVE("divw", "dst", "wrr", RV_R, 1u << 25 | 4u << 12 | 0x3b, RV_ONLY64, 0, 0, 32),
  RVE("divuw", "dst", "wrr", RV_R, 1u << 25 | 5u << 12 | 0x3b, RV_ONLY64, 0, 0, 32),
  RVE("remw", "dst", "wrr", RV_R, 1u << 25 | 6u << 12 | 0x3b, RV_ONLY64, 0, 0, 32),
  RVE("remuw", "dst", "wrr", RV_R, 1u << 25 | 7u << 12 | 0x3b, RV_ONLY64, 0, 0, 32),
  /* A */
  RVLR("lr.w", 2, 32, 0), RVLR("lr.d", 3, 64, RV_ONLY64), RVSC("sc.w", 2, 32, 0), RVSC("sc.d", 3, 64, RV_ONLY64),
  RVAMO("amoswap.w", 1, 2, 32, 0), RVAMO("amoadd.w", 0, 2, 32, 0), RVAMO("amoxor.w", 4, 2, 32, 0),
  RVAMO("amoand.w", 12, 2, 32, 0), RVAMO("amoor.w", 8, 2, 32, 0), RVAMO("amomin.w", 16, 2, 32, 0),
  RVAMO("amomax.w", 20, 2, 32, 0), RVAMO("amominu.w", 24, 2, 32, 0), RVAMO("amomaxu.w", 28, 2, 32, 0),
  RVAMO("amoswap.d", 1, 3, 64, RV_ONLY64), RVAMO("amoadd.d", 0, 3, 64, RV_ONLY64), RVAMO("amoxor.d", 4, 3, 64, RV_ONLY64),
  RVAMO("amoand.d", 12, 3, 64, RV_ONLY64), RVAMO("amoor.d", 8, 3, 64, RV_ONLY64), RVAMO("amomin.d", 16, 3, 64, RV_ONLY64),
  RVAMO("amomax.d", 20, 3, 64, RV_ONLY64), RVAMO("amominu.d", 24, 3, 64, RV_ONLY64), RVAMO("amomaxu.d", 28, 3, 64, RV_ONLY64),
  /* Zicsr */
  RVE("csrrw", "dcs", "w-r", RV_CSR, 1u << 12 | 0x73, 0, 0, 0, 0),
  RVE("csrrs", "dcs", "w-r", RV_CSR, 2u << 12 | 0x73, 0, 0, 0, 0),
  RVE("csrrc", "dcs", "w-r", RV_CSR, 3u << 12 | 0x73, 0, 0, 0, 0),
  RVE("csrrwi", "dcz", "w--", RV_CSRI, 5u << 12 | 0x73, 0, 0, 0, 0),
  RVE("csrrsi", "dcz", "w--", RV_CSRI, 6u << 12 | 0x73, 0, 0, 0, 0),
  RVE("csrrci", "dcz", "w--", RV_CSRI, 7u << 12 | 0x73, 0, 0, 0, 0),
  /* Privileged */
  RVE("sret", "", "", RV_FIXED, 0x10200073, 0, 0, ASM_FLOW_END, 0),
  RVE("mret", "", "", RV_FIXED, 0x30200073, 0, 0, ASM_FLOW_END, 0),
  RVE("wfi", "", "", RV_FIXED, 0x10500073, 0, 0, 0, 0),
  RVE("sfence.vma", "", "", RV_FIXED, 0x12000073, 0, ASM_MEMORY_READ_WRITE, 0, 0),
  RVE("sfence.vma", "s", "r", RV_SFENCE1, 0x12000073, 0, ASM_MEMORY_READ_WRITE, 0, 0),
  RVE("sfence.vma", "st", "rr", RV_SFENCE2, 0x12000073, 0, ASM_MEMORY_READ_WRITE, 0, 0),
  /* F and D */
  RVE("flw", "fm", "wr", RV_FLOAD, 2u << 12 | 0x07, 0, ASM_MEMORY_READ, 0, 0),
  RVE("fld", "fm", "wr", RV_FLOAD, 3u << 12 | 0x07, 0, ASM_MEMORY_READ, 0, 0),
  RVE("fsw", "hm", "rr", RV_FSTORE, 2u << 12 | 0x27, 0, ASM_MEMORY_WRITE, 0, 0),
  RVE("fsd", "hm", "rr", RV_FSTORE, 3u << 12 | 0x27, 0, ASM_MEMORY_WRITE, 0, 0),
  RVF("fadd.s", 0, 7), RVF("fsub.s", 4, 7), RVF("fmul.s", 8, 7), RVF("fdiv.s", 12, 7),
  RVF("fadd.d", 1, 7), RVF("fsub.d", 5, 7), RVF("fmul.d", 9, 7), RVF("fdiv.d", 13, 7),
  RVF("fsgnj.s", 16, 0), RVF("fsgnjn.s", 16, 1), RVF("fsgnjx.s", 16, 2),
  RVF("fsgnj.d", 17, 0), RVF("fsgnjn.d", 17, 1), RVF("fsgnjx.d", 17, 2),
  RVF("fmin.s", 20, 0), RVF("fmax.s", 20, 1), RVF("fmin.d", 21, 0), RVF("fmax.d", 21, 1),
  RVF1("fsqrt.s", 44, 0, 7), RVF1("fsqrt.d", 45, 0, 7),
  RVF1("fcvt.s.d", 32, 1, 7), RVF1("fcvt.d.s", 33, 0, 0),
  RVFC("feq.s", 80, 2), RVFC("flt.s", 80, 1), RVFC("fle.s", 80, 0),
  RVFC("feq.d", 81, 2), RVFC("flt.d", 81, 1), RVFC("fle.d", 81, 0),
  RVFX("fcvt.w.s", 96, 0, 1, 32), RVFX("fcvt.wu.s", 96, 1, 1, 32), RVFX("fcvt.w.d", 97, 0, 1, 32),
  RVFX("fcvt.wu.d", 97, 1, 1, 32),
  RVE("fcvt.l.s", "dgR", "wr-", RV_FTOX, 96u << 25 | 2u << 20 | 1u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fcvt.l.s", "dg", "wr", RV_FTOX, 96u << 25 | 2u << 20 | 7u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fcvt.lu.s", "dgR", "wr-", RV_FTOX, 96u << 25 | 3u << 20 | 1u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fcvt.lu.s", "dg", "wr", RV_FTOX, 96u << 25 | 3u << 20 | 7u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fcvt.l.d", "dgR", "wr-", RV_FTOX, 97u << 25 | 2u << 20 | 1u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fcvt.l.d", "dg", "wr", RV_FTOX, 97u << 25 | 2u << 20 | 7u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fcvt.lu.d", "dgR", "wr-", RV_FTOX, 97u << 25 | 3u << 20 | 1u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fcvt.lu.d", "dg", "wr", RV_FTOX, 97u << 25 | 3u << 20 | 7u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVXF("fcvt.s.w", 104, 0, 7, 32), RVXF("fcvt.s.wu", 104, 1, 7, 32), RVXF("fcvt.d.w", 105, 0, 0, 32),
  RVXF("fcvt.d.wu", 105, 1, 0, 32),
  RVE("fcvt.s.l", "fs", "wr", RV_XTOF, 104u << 25 | 2u << 20 | 7u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fcvt.s.lu", "fs", "wr", RV_XTOF, 104u << 25 | 3u << 20 | 7u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fcvt.d.l", "fs", "wr", RV_XTOF, 105u << 25 | 2u << 20 | 7u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fcvt.d.lu", "fs", "wr", RV_XTOF, 105u << 25 | 3u << 20 | 7u << 12 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fmv.x.w", "dg", "wr", RV_FTOX, 112u << 25 | 0x53, 0, 0, 0, 32), RVXF("fmv.w.x", 120, 0, 0, 32),
  RVE("fmv.x.d", "dg", "wr", RV_FTOX, 113u << 25 | 0x53, RV_ONLY64, 0, 0, 64),
  RVE("fmv.d.x", "fs", "wr", RV_XTOF, 121u << 25 | 0x53, RV_ONLY64, 0, 0, 64),
  RVF4("fmadd.s", 0x43, 0), RVF4("fmsub.s", 0x47, 0), RVF4("fnmsub.s", 0x4b, 0), RVF4("fnmadd.s", 0x4f, 0),
  RVF4("fmadd.d", 0x43, 1), RVF4("fmsub.d", 0x47, 1), RVF4("fnmsub.d", 0x4b, 1), RVF4("fnmadd.d", 0x4f, 1),
  /* Pseudo-instructions: written by people; the disassembler prints base forms. */
  RVE("nop", "", "", RV_FIXED, 0x00000013, RV_PSEUDO, 0, 0, 0),
  RVE("mv", "ds", "wr", RV_P_MV, 0x13, RV_PSEUDO, 0, 0, 0),
  RVE("li", "dL", "w-", RV_P_LI, 0, RV_PSEUDO, 0, 0, 0),
  RVE("not", "ds", "wr", RV_P_NOT, 0, RV_PSEUDO, 0, 0, 0),
  RVE("neg", "ds", "wr", RV_P_NEG, 0, RV_PSEUDO, 0, 0, 0),
  RVE("negw", "ds", "wr", RV_P_NEGW, 0, RV_PSEUDO | RV_ONLY64, 0, 0, 32),
  RVE("sext.w", "ds", "wr", RV_P_SEXTW, 0, RV_PSEUDO | RV_ONLY64, 0, 0, 0),
  RVE("zext.b", "ds", "wr", RV_P_ZEXTB, 0, RV_PSEUDO, 0, 0, 0),
  RVE("seqz", "ds", "wr", RV_P_SEQZ, 0, RV_PSEUDO, 0, 0, 0),
  RVE("snez", "ds", "wr", RV_P_SNEZ, 0, RV_PSEUDO, 0, 0, 0),
  RVE("j", "J", "-", RV_P_J, 0, RV_PSEUDO, 0, ASM_FLOW_JUMP, 0),
  RVE("jal", "J", "-", RV_P_JAL1, 0, RV_PSEUDO, 0, ASM_FLOW_CALL, 0),
  RVE("jr", "s", "r", RV_P_JR, 0, RV_PSEUDO, 0, ASM_FLOW_END, 0),
  RVE("jalr", "s", "r", RV_P_JALR1, 0, RV_PSEUDO, 0, ASM_FLOW_CALL, 0),
  RVE("ret", "", "", RV_P_RET, 0, RV_PSEUDO, 0, ASM_FLOW_END, 0),
  RVE("call", "S", "-", RV_P_CALL, 0, RV_PSEUDO, 0, ASM_FLOW_CALL, 0),
  RVE("tail", "S", "-", RV_P_TAIL, 0, RV_PSEUDO, 0, ASM_FLOW_END, 0),
  RVE("la", "dS", "w-", RV_P_LA, 0, RV_PSEUDO, 0, 0, 0),
  RVE("lla", "dS", "w-", RV_P_LA, 0, RV_PSEUDO, 0, 0, 0),
  RVE("beqz", "sb", "r-", RV_P_BZ, 0 << 12 | 0x63, RV_PSEUDO, 0, ASM_FLOW_BRANCH, 0),
  RVE("bnez", "sb", "r-", RV_P_BZ, 1u << 12 | 0x63, RV_PSEUDO, 0, ASM_FLOW_BRANCH, 0),
  RVE("bltz", "sb", "r-", RV_P_BZ, 4u << 12 | 0x63, RV_PSEUDO, 0, ASM_FLOW_BRANCH, 0),
  RVE("bgez", "sb", "r-", RV_P_BZ, 5u << 12 | 0x63, RV_PSEUDO, 0, ASM_FLOW_BRANCH, 0),
  RVE("blez", "sb", "r-", RV_P_BZ, 5u << 12 | 0x63 | 1u << 31, RV_PSEUDO, 0, ASM_FLOW_BRANCH, 0),
  RVE("bgtz", "sb", "r-", RV_P_BZ, 4u << 12 | 0x63 | 1u << 31, RV_PSEUDO, 0, ASM_FLOW_BRANCH, 0),
  RVE("bgt", "stb", "rr-", RV_P_BSWAP, 4u << 12 | 0x63, RV_PSEUDO, 0, ASM_FLOW_BRANCH, 0),
  RVE("ble", "stb", "rr-", RV_P_BSWAP, 5u << 12 | 0x63, RV_PSEUDO, 0, ASM_FLOW_BRANCH, 0),
  RVE("bgtu", "stb", "rr-", RV_P_BSWAP, 6u << 12 | 0x63, RV_PSEUDO, 0, ASM_FLOW_BRANCH, 0),
  RVE("bleu", "stb", "rr-", RV_P_BSWAP, 7u << 12 | 0x63, RV_PSEUDO, 0, ASM_FLOW_BRANCH, 0),
  RVE("csrr", "dc", "w-", RV_P_CSRR, 2u << 12 | 0x73, RV_PSEUDO, 0, 0, 0),
  RVE("csrw", "cs", "-r", RV_P_CSRW, 1u << 12 | 0x73, RV_PSEUDO, 0, 0, 0),
  RVE("csrs", "cs", "-r", RV_P_CSRW, 2u << 12 | 0x73, RV_PSEUDO, 0, 0, 0),
  RVE("csrc", "cs", "-r", RV_P_CSRW, 3u << 12 | 0x73, RV_PSEUDO, 0, 0, 0),
  RVE("csrwi", "cz", "--", RV_P_CSRWI, 5u << 12 | 0x73, RV_PSEUDO, 0, 0, 0),
  RVE("csrsi", "cz", "--", RV_P_CSRWI, 6u << 12 | 0x73, RV_PSEUDO, 0, 0, 0),
  RVE("csrci", "cz", "--", RV_P_CSRWI, 7u << 12 | 0x73, RV_PSEUDO, 0, 0, 0),
  RVE("fmv.s", "fg", "wr", RV_P_FMV, 16u << 25 | 0x53, RV_PSEUDO, 0, 0, 0),
  RVE("fmv.d", "fg", "wr", RV_P_FMV, 17u << 25 | 0x53, RV_PSEUDO, 0, 0, 0),
  RVE("fneg.s", "fg", "wr", RV_P_FMV, 16u << 25 | 1u << 12 | 0x53, RV_PSEUDO, 0, 0, 0),
  RVE("fneg.d", "fg", "wr", RV_P_FMV, 17u << 25 | 1u << 12 | 0x53, RV_PSEUDO, 0, 0, 0),
  RVE("fabs.s", "fg", "wr", RV_P_FMV, 16u << 25 | 2u << 12 | 0x53, RV_PSEUDO, 0, 0, 0),
  RVE("fabs.d", "fg", "wr", RV_P_FMV, 17u << 25 | 2u << 12 | 0x53, RV_PSEUDO, 0, 0, 0),
  /* RVV 1.0 (RISC-V Vector Extension) */
  RVE("vsetvl", "dst", "wrr", RV_R, 0x80007057u, 0, 0, 0, 0),
  RVVLD("vle8.v", 0), RVVLD("vle16.v", 5), RVVLD("vle32.v", 6), RVVLD("vle64.v", 7),
  RVVST("vse8.v", 0), RVVST("vse16.v", 5), RVVST("vse32.v", 6), RVVST("vse64.v", 7),
  RVV("vadd.vv", 0x00, 0), RVV("vsub.vv", 0x02, 0),
  RVV("vminu.vv", 0x04, 0), RVV("vmin.vv", 0x05, 0), RVV("vmaxu.vv", 0x06, 0), RVV("vmax.vv", 0x07, 0),
  RVV("vand.vv", 0x09, 0), RVV("vor.vv", 0x0a, 0), RVV("vxor.vv", 0x0b, 0),
  RVV("vsll.vv", 0x25, 0), RVV("vsrl.vv", 0x28, 0), RVV("vsra.vv", 0x29, 0),
  RVV("vmul.vv", 0x25, 2), RVVMACC("vmacc.vv", 0x2d, 2),
  RVV("vfadd.vv", 0x00, 1), RVV("vfsub.vv", 0x02, 1),
  RVV("vfmin.vv", 0x04, 1), RVV("vfmax.vv", 0x06, 1),
  RVV("vfdiv.vv", 0x20, 1), RVV("vfmul.vv", 0x24, 1), RVVMACC("vfmacc.vv", 0x2c, 1),
  RVE("vmv.v.v", "vv", "wr", RV_VV_S1, 0x17u << 26 | 1u << 25 | 0x57u, 0, 0, 0, 0),
  RVE("vmv.v.x", "vs", "wr", RV_VX, 0x17u << 26 | 1u << 25 | 4u << 12 | 0x57u, 0, 0, 0, 0),
  RVE("vfsqrt.v", "vv", "wr", RV_VV_S2, 0x13u << 26 | 1u << 25 | 1u << 12 | 0x57u, 0, 0, 0, 0),
};
static const char *const rv_names[32] = {
  "zero", "ra", "sp", "gp", "tp", "t0", "t1", "t2", "s0", "s1", "a0", "a1", "a2", "a3", "a4", "a5",
  "a6", "a7", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6"};
static const char *const rv_fnames[32] = {
  "ft0", "ft1", "ft2", "ft3", "ft4", "ft5", "ft6", "ft7", "fs0", "fs1", "fa0", "fa1", "fa2", "fa3", "fa4", "fa5",
  "fa6", "fa7", "fs2", "fs3", "fs4", "fs5", "fs6", "fs7", "fs8", "fs9", "fs10", "fs11", "ft8", "ft9", "ft10", "ft11"};
static const struct { const char *name; unsigned number; } rv_csrs[] = {
  {"fflags", 0x001}, {"frm", 0x002}, {"fcsr", 0x003},
  {"cycle", 0xc00}, {"time", 0xc01}, {"instret", 0xc02}, {"cycleh", 0xc80}, {"timeh", 0xc81}, {"instreth", 0xc82},
  {"sstatus", 0x100}, {"sie", 0x104}, {"stvec", 0x105}, {"scounteren", 0x106}, {"senvcfg", 0x10a},
  {"sscratch", 0x140}, {"sepc", 0x141}, {"scause", 0x142}, {"stval", 0x143}, {"sip", 0x144}, {"stimecmp", 0x14d},
  {"satp", 0x180},
  {"mstatus", 0x300}, {"misa", 0x301}, {"medeleg", 0x302}, {"mideleg", 0x303}, {"mie", 0x304}, {"mtvec", 0x305},
  {"mcounteren", 0x306}, {"menvcfg", 0x30a}, {"mstatush", 0x310}, {"mscratch", 0x340}, {"mepc", 0x341},
  {"mcause", 0x342}, {"mtval", 0x343}, {"mip", 0x344},
  {"pmpcfg0", 0x3a0}, {"pmpcfg1", 0x3a1}, {"pmpcfg2", 0x3a2}, {"pmpcfg3", 0x3a3},
  {"pmpaddr0", 0x3b0}, {"pmpaddr1", 0x3b1}, {"pmpaddr2", 0x3b2}, {"pmpaddr3", 0x3b3},
  {"pmpaddr4", 0x3b4}, {"pmpaddr5", 0x3b5}, {"pmpaddr6", 0x3b6}, {"pmpaddr7", 0x3b7},
  {"mcycle", 0xb00}, {"minstret", 0xb02},
  {"mvendorid", 0xf11}, {"marchid", 0xf12}, {"mimpid", 0xf13}, {"mhartid", 0xf14}, {"mconfigptr", 0xf15},
};
static int rv_register(const char *text, size_t length, bool *fpr) {
  char name[8];
  if (!length || length >= sizeof(name)) return -1;
  lower_word(text, length, name, sizeof(name));
  *fpr = false;
  for (int i = 0; i < 32; ++i)
    if (!strcmp(name, rv_names[i])) return i;
  if (!strcmp(name, "fp")) return 8;
  if ((name[0] == 'x' || name[0] == 'f') && isdigit((unsigned char)name[1])) {
    int64_t n;
    if (parse_integer(name + 1, strlen(name + 1), &n) && n >= 0 && n < 32) {
      *fpr = name[0] == 'f';
      return (int)n;
    }
  }
  for (int i = 0; i < 32; ++i)
    if (!strcmp(name, rv_fnames[i])) {
      *fpr = true;
      return i;
    }
  return -1;
}
static int rv_csr_number(const char *text, size_t length) {
  char name[24];
  if (!length || length >= sizeof(name)) return -1;
  lower_word(text, length, name, sizeof(name));
  for (size_t i = 0; i < sizeof(rv_csrs) / sizeof(*rv_csrs); ++i)
    if (!strcmp(name, rv_csrs[i].name)) return (int)rv_csrs[i].number;
  return -1;
}
static const char *rv_csr_name(unsigned number) {
  for (size_t i = 0; i < sizeof(rv_csrs) / sizeof(*rv_csrs); ++i)
    if (rv_csrs[i].number == number) return rv_csrs[i].name;
  return NULL;
}
/* fence sets: any of i, o, r, w in that order. */
static int rv_fence_set(const char *text, size_t length) {
  if (!length || length > 4) return -1;
  int bits = 0;
  for (size_t i = 0; i < length; ++i) {
    char c = (char)tolower((unsigned char)text[i]);
    int bit = c == 'i' ? 8 : c == 'o' ? 4 : c == 'r' ? 2 : c == 'w' ? 1 : -1;
    if (bit < 0 || bits & bit || (bits && bit > (bits & -bits))) return -1;
    bits |= bit;
  }
  return bits;
}

static bool rv_operand(AsmBlock *b, uint32_t line, const char *text, size_t length, AsmOperand *out, int *next_hole) {
  (void)b; (void)line;
  memset(out, 0, sizeof(*out));
  out->reg = out->index = out->hole = out->index_hole = out->disp_hole = -1;
  trim(&text, &length);
  if (parse_hole(text, length, next_hole, &out->hole)) {
    out->kind = ASM_OPERAND_HOLE;
    return true;
  }
  /* offset(base), (base), {}({}), {}(sp): holes number in text order. */
  if (length && text[length - 1] == ')') {
    size_t open = length;
    while (open && text[open - 1] != '(') --open;
    if (!open) return false;
    out->kind = ASM_OPERAND_MEM;
    const char *disp = text;
    size_t disp_length = open - 1;
    trim(&disp, &disp_length);
    if (disp_length && !parse_hole(disp, disp_length, next_hole, &out->disp_hole) &&
        !parse_integer(disp, disp_length, &out->imm))
      return false;
    const char *inner = text + open;
    size_t inner_length = length - open - 1;
    trim(&inner, &inner_length);
    if (!parse_hole(inner, inner_length, next_hole, &out->hole)) {
      bool fpr;
      int reg = rv_register(inner, inner_length, &fpr);
      if (reg < 0 || fpr) return false;
      out->reg = (int16_t)reg;
    }
    return true;
  }
  bool fpr;
  int reg = rv_register(text, length, &fpr);
  if (reg >= 0) {
    out->kind = ASM_OPERAND_REG;
    out->reg = (int16_t)reg;
    out->cls = fpr ? ASM_CLASS_FPR : ASM_CLASS_GPR;
    return true;
  }
  if (length >= 2 && (text[0] == 'v' || text[0] == 'V') && isdigit((unsigned char)text[1])) {
    int64_t vn;
    if (parse_integer(text + 1, length - 1, &vn) && vn >= 0 && vn < 32) {
      out->kind = ASM_OPERAND_REG;
      out->reg = (int16_t)vn;
      out->cls = ASM_CLASS_FPR;
      out->width = 128;
      return true;
    }
  }
  if (parse_integer(text, length, &out->imm)) {
    out->kind = ASM_OPERAND_IMM;
    return true;
  }
  if (parse_local_label(text, length, &out->label, &out->direction)) {
    out->kind = ASM_OPERAND_LABEL;
    return true;
  }
  int csr = rv_csr_number(text, length);
  int fence = rv_fence_set(text, length);
  if (csr >= 0 || fence >= 0) {
    out->kind = ASM_OPERAND_SPECIAL;
    out->imm = csr;
    out->reg = (int16_t)fence; /* reused: fence set, -1 when not one */
    snprintf(out->symbol, sizeof(out->symbol), "%.*s", (int)length, text);
    return true;
  }
  if (parse_symbol(text, length, out->symbol, sizeof(out->symbol), &out->addend)) {
    out->kind = ASM_OPERAND_SYMBOL;
    return true;
  }
  return false;
}

static bool fits_signed(int64_t value, unsigned bits) {
  return value >= -(INT64_C(1) << (bits - 1)) && value < (INT64_C(1) << (bits - 1));
}
/* A hole becomes a register, an immediate or a symbol by what the
   position takes and what the operand is. */
static bool hole_as_register(const AsmHoleInfo *infos, size_t count, int16_t hole, uint8_t width, uint8_t cls,
                             AsmHoleUse *uses, uint8_t access) {
  if (hole < 0 || (size_t)hole >= count) return false;
  const AsmHoleInfo *info = &infos[hole];
  if (info->kind == ASM_HOLE_FUNCTION || info->constant == ASM_CONSTANT_IMMEDIATE) return false;
  if (width && info->width && (info->kind == ASM_HOLE_VALUE || info->constant == ASM_CONSTANT_EXACT) && info->width != width)
    return false;
  uses[hole].as = ASM_OPERAND_REG;
  uses[hole].access |= access;
  uses[hole].cls = cls;
  if (width) uses[hole].width = width;
  return true;
}
static bool hole_as_immediate(const AsmHoleInfo *infos, size_t count, int16_t hole, int64_t low, int64_t high,
                              AsmHoleUse *uses) {
  if (hole < 0 || (size_t)hole >= count) return false;
  const AsmHoleInfo *info = &infos[hole];
  if (info->kind != ASM_HOLE_CONSTANT || info->value < low || info->value > high) return false;
  uses[hole].as = ASM_OPERAND_IMM;
  uses[hole].access |= ASM_ACCESS_READ;
  return true;
}
static uint8_t access_of(const AsmEntry *e, size_t k) {
  char c = e->access[k];
  return c == 'r' ? ASM_ACCESS_READ : c == 'w' ? ASM_ACCESS_WRITE : c == 'x' ? ASM_ACCESS_READ_WRITE : 0;
}

static bool rv_match_common(const AsmEntry *e, AsmInstruction *in, const AsmHoleInfo *infos, size_t count,
                            AsmHoleUse *uses, bool rv32) {
  size_t n = strlen(e->pattern);
  unsigned xlen = rv32 ? 32 : 64;
  if (in->count != n || (rv32 && (e->extra & RV_ONLY64))) return false;
  for (size_t k = 0; k < n; ++k) {
    AsmOperand *op = &in->operands[k];
    char p = e->pattern[k];
    uint8_t access = access_of(e, k);
    switch (p) {
    case 'd': case 's': case 't': {
      uint8_t width = e->width ? e->width : 0;
      if (op->kind == ASM_OPERAND_REG) { if (op->cls != ASM_CLASS_GPR) return false; break; }
      if (op->kind == ASM_OPERAND_HOLE) {
        /* Any width up to XLEN for full-width instructions. */
        if (!width && (size_t)op->hole < count && infos[op->hole].kind == ASM_HOLE_VALUE && infos[op->hole].width > xlen)
          return false;
        if (!hole_as_register(infos, count, op->hole, width, ASM_CLASS_GPR, uses, access)) return false;
        break;
      }
      return false;
    }
    case 'f': case 'g': case 'h': case 'k':
      if (op->kind == ASM_OPERAND_REG) { if (op->cls != ASM_CLASS_FPR || op->width == 128) return false; break; }
      if (op->kind == ASM_OPERAND_HOLE && hole_as_register(infos, count, op->hole, 0, ASM_CLASS_FPR, uses, access)) break;
      return false;
    case 'v':
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_FPR && op->width == 128) break;
      return false;
    case 'i': case 'u': case 'j': case 'z': case 'L': {
      int64_t low = p == 'i' ? -2048 : 0, high = p == 'i' ? 2047 : p == 'u' ? 0xfffff : p == 'z' ? 31 :
                    p == 'j' ? (e->extra & 32 || rv32 ? 31 : 63) : 0;
      if (p == 'L') { low = INT32_MIN; high = rv32 ? (int64_t)UINT32_MAX : INT32_MAX; }
      if (op->kind == ASM_OPERAND_IMM) { if (op->imm < low || op->imm > high) return false; break; }
      if (op->kind == ASM_OPERAND_HOLE && hole_as_immediate(infos, count, op->hole, low, high, uses)) break;
      return false;
    }
    case 'c':
      if (op->kind == ASM_OPERAND_SPECIAL && op->imm >= 0) break;
      if (op->kind == ASM_OPERAND_IMM && op->imm >= 0 && op->imm < 4096) { op->kind = ASM_OPERAND_SPECIAL; break; }
      if (op->kind == ASM_OPERAND_HOLE && hole_as_immediate(infos, count, op->hole, 0, 4095, uses)) break;
      return false;
    case 'F':
      if (op->kind == ASM_OPERAND_SPECIAL && op->reg >= 0) break;
      return false;
    case 'm': case 'M':
      if (op->kind != ASM_OPERAND_MEM || (p == 'M' && (op->imm || op->disp_hole >= 0))) return false;
      if (op->hole >= 0 && !hole_as_register(infos, count, op->hole, 0, ASM_CLASS_GPR, uses, ASM_ACCESS_READ)) return false;
      if (op->disp_hole >= 0 && !hole_as_immediate(infos, count, op->disp_hole, -2048, 2047, uses)) return false;
      if (op->disp_hole < 0 && !fits_signed(op->imm, 12)) return false;
      break;
    case 'b': case 'J':
      if (op->kind == ASM_OPERAND_LABEL || (in->file && op->kind == ASM_OPERAND_SYMBOL)) break;
      return false;
    case 'R':
      if ((op->kind == ASM_OPERAND_SYMBOL || op->kind == ASM_OPERAND_SPECIAL) && !strcmp(op->symbol, "rtz")) break;
      return false;
    case 'S':
      if (op->kind == ASM_OPERAND_SPECIAL) op->kind = ASM_OPERAND_SYMBOL;
      if (op->kind == ASM_OPERAND_SYMBOL) break;
      if (op->kind == ASM_OPERAND_HOLE && (size_t)op->hole < count && infos[op->hole].kind == ASM_HOLE_FUNCTION) {
        uses[op->hole].as = ASM_OPERAND_SYMBOL;
        uses[op->hole].access |= ASM_ACCESS_READ;
        break;
      }
      return false;
    default:
      return false;
    }
  }
  return true;
}
static bool rv64_match(const AsmEntry *e, AsmInstruction *in, const AsmHoleInfo *infos, size_t count, AsmHoleUse *uses) {
  return rv_match_common(e, in, infos, count, uses, false);
}
static bool rv32_match(const AsmEntry *e, AsmInstruction *in, const AsmHoleInfo *infos, size_t count, AsmHoleUse *uses) {
  return rv_match_common(e, in, infos, count, uses, true);
}

/* Resolved values of an operand for encoding. */
static int rv_reg_of(const AsmOperand *op, const AsmHoleValue *values) {
  if (op->kind == ASM_OPERAND_HOLE) return values[op->hole].reg;
  return op->reg;
}
static int rv_base_of(const AsmOperand *op, const AsmHoleValue *values) {
  return op->hole >= 0 ? values[op->hole].reg : op->reg;
}
static int64_t rv_disp_of(const AsmOperand *op, const AsmHoleValue *values) {
  return op->disp_hole >= 0 ? values[op->disp_hole].imm : op->imm;
}
static int64_t rv_imm_of(const AsmOperand *op, const AsmHoleValue *values) {
  return op->kind == ASM_OPERAND_HOLE ? values[op->hole].imm : op->imm;
}
static const char *rv_symbol_of(const AsmOperand *op, const AsmHoleValue *values, int64_t *addend) {
  *addend = op->addend;
  return op->kind == ASM_OPERAND_HOLE ? values[op->hole].symbol : op->symbol;
}
static uint32_t rv_i_word(uint32_t op, unsigned rd, unsigned rs1, int64_t imm) {
  return op | rd << 7 | rs1 << 15 | ((uint32_t)imm & 4095) << 20;
}
static uint32_t rv_s_word(uint32_t op, unsigned rs2, unsigned rs1, int64_t imm) {
  uint32_t u = (uint32_t)imm & 4095;
  return op | (u & 31) << 7 | rs1 << 15 | rs2 << 20 | (u >> 5) << 25;
}
static uint32_t rv_b_word(uint32_t op, unsigned rs1, unsigned rs2, int64_t offset) {
  uint32_t u = (uint32_t)offset;
  return op | ((u >> 11) & 1) << 7 | ((u >> 1) & 15) << 8 | rs1 << 15 | rs2 << 20 | ((u >> 5) & 63) << 25 |
         ((u >> 12) & 1) << 31;
}
static uint32_t rv_j_word(unsigned rd, int64_t offset) {
  uint32_t u = (uint32_t)offset;
  return 0x6f | rd << 7 | ((u >> 12) & 255) << 12 | ((u >> 11) & 1) << 20 | ((u >> 1) & 1023) << 21 |
         ((u >> 20) & 1) << 31;
}
static size_t rv_li_size(int64_t value, bool rv32) {
  (void)rv32;
  if (fits_signed(value, 12)) return 4;
  int64_t low = (int64_t)((uint64_t)value << 52) >> 52;
  return low ? 8 : 4;
}
static size_t rv_size_common(const AsmInstruction *in, const AsmHoleValue *values, bool rv32) {
  switch (in->entry->format) {
  case RV_P_LI: return rv_li_size(rv_imm_of(&in->operands[1], values), rv32);
  case RV_P_CALL: case RV_P_TAIL: case RV_P_LA: return 8;
  default: return 4;
  }
}
static size_t rv64_size(const AsmInstruction *in, const AsmHoleValue *values, int64_t distance, bool known) {
  (void)distance; (void)known;
  return rv_size_common(in, values, false);
}
static size_t rv32_size(const AsmInstruction *in, const AsmHoleValue *values, int64_t distance, bool known) {
  (void)distance; (void)known;
  return rv_size_common(in, values, true);
}
static bool rv_encode_common(const AsmInstruction *in, const AsmHoleValue *v, int64_t label, bool label_known,
                             AsmOutput *out, char *error, size_t capacity, bool rv32) {
  const AsmEntry *e = in->entry;
  const AsmOperand *o = in->operands;
  uint32_t op = e->opcode;
  int64_t addend;
  const char *symbol;
  switch (e->format) {
  case RV_R: case RV_FR: case RV_FCMP:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_reg_of(&o[1], v) << 15 |
                (uint32_t)rv_reg_of(&o[2], v) << 20);
    return true;
  case RV_FR1: case RV_FTOX: case RV_XTOF:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_reg_of(&o[1], v) << 15);
    return true;
  case RV_FR4:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_reg_of(&o[1], v) << 15 |
                (uint32_t)rv_reg_of(&o[2], v) << 20 | (uint32_t)rv_reg_of(&o[3], v) << 27);
    return true;
  case RV_I:
    emit32(out, rv_i_word(op, (unsigned)rv_reg_of(&o[0], v), (unsigned)rv_reg_of(&o[1], v), rv_imm_of(&o[2], v)));
    return true;
  case RV_SHIFT:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_reg_of(&o[1], v) << 15 |
                ((uint32_t)rv_imm_of(&o[2], v) & 63) << 20);
    return true;
  case RV_LOAD: case RV_FLOAD: case RV_JALR:
    emit32(out, rv_i_word(op, (unsigned)rv_reg_of(&o[0], v), (unsigned)rv_base_of(&o[1], v), rv_disp_of(&o[1], v)));
    return true;
  case RV_STORE: case RV_FSTORE:
    emit32(out, rv_s_word(op, (unsigned)rv_reg_of(&o[0], v), (unsigned)rv_base_of(&o[1], v), rv_disp_of(&o[1], v)));
    return true;
  case RV_U:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | ((uint32_t)rv_imm_of(&o[1], v) & 0xfffff) << 12);
    return true;
  case RV_BRANCH: case RV_P_BSWAP: case RV_P_BZ: {
    const AsmOperand *target = &o[e->format == RV_P_BZ ? 1 : 2];
    if (target->kind == ASM_OPERAND_SYMBOL) {
      /* A .S file's branch to a symbol: a relocation fills the offset. */
      if (!fixup(out, (uint32_t)out->count, ASM_RELOC_RV_BRANCH, target->symbol, target->addend)) return false;
      label = 0;
      label_known = true;
    }
    if (!label_known) {
      snprintf(error, capacity, "line %u: %s needs a label in the block", in->line, e->mnemonic);
      return false;
    }
    if (!fits_signed(label, 13)) {
      snprintf(error, capacity, "line %u: %s: label out of range", in->line, e->mnemonic);
      return false;
    }
    unsigned a, b;
    if (e->format == RV_P_BZ) {
      a = (unsigned)rv_reg_of(&o[0], v);
      b = 0;
      if (op >> 31) { b = a; a = 0; }
      op &= 0x7fffffffu;
    } else {
      a = (unsigned)rv_reg_of(&o[0], v);
      b = (unsigned)rv_reg_of(&o[1], v);
      if (e->format == RV_P_BSWAP) { unsigned t = a; a = b; b = t; }
    }
    emit32(out, rv_b_word(op, a, b, label));
    return true;
  }
  case RV_JAL: case RV_P_J: case RV_P_JAL1: {
    unsigned rd = e->format == RV_JAL ? (unsigned)rv_reg_of(&o[0], v) : e->format == RV_P_JAL1 ? 1 : 0;
    const AsmOperand *target = &o[e->format == RV_JAL ? 1 : 0];
    if (target->kind == ASM_OPERAND_SYMBOL) {
      if (!fixup(out, (uint32_t)out->count, ASM_RELOC_RV_JAL, target->symbol, target->addend)) return false;
      label = 0;
      label_known = true;
    }
    if (!label_known || !fits_signed(label, 21)) {
      snprintf(error, capacity, "line %u: %s needs a label in the block within range", in->line, e->mnemonic);
      return false;
    }
    emit32(out, rv_j_word(rd, label));
    return true;
  }
  case RV_CSR:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_reg_of(&o[2], v) << 15 |
                ((uint32_t)rv_imm_of(&o[1], v) & 4095) << 20);
    return true;
  case RV_CSRI:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | ((uint32_t)rv_imm_of(&o[2], v) & 31) << 15 |
                ((uint32_t)rv_imm_of(&o[1], v) & 4095) << 20);
    return true;
  case RV_AMO: case RV_LR:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 |
                (uint32_t)rv_base_of(&o[e->format == RV_LR ? 1 : 2], v) << 15 |
                (e->format == RV_LR ? 0 : (uint32_t)rv_reg_of(&o[1], v) << 20));
    return true;
  case RV_FIXED:
    emit32(out, op);
    return true;
  case RV_FENCE:
    emit32(out, op | (uint32_t)o[0].reg << 24 | (uint32_t)o[1].reg << 20);
    return true;
  case RV_SFENCE1:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 15);
    return true;
  case RV_SFENCE2:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 15 | (uint32_t)rv_reg_of(&o[1], v) << 20);
    return true;
  case RV_P_MV:
    emit32(out, rv_i_word(0x13, (unsigned)rv_reg_of(&o[0], v), (unsigned)rv_reg_of(&o[1], v), 0));
    return true;
  case RV_P_SEXTW:
    emit32(out, rv_i_word(0x1b, (unsigned)rv_reg_of(&o[0], v), (unsigned)rv_reg_of(&o[1], v), 0));
    return true;
  case RV_P_ZEXTB:
    emit32(out, rv_i_word(0x7013, (unsigned)rv_reg_of(&o[0], v), (unsigned)rv_reg_of(&o[1], v), 255));
    return true;
  case RV_P_NOT:
    emit32(out, rv_i_word(0x4013, (unsigned)rv_reg_of(&o[0], v), (unsigned)rv_reg_of(&o[1], v), -1));
    return true;
  case RV_P_NEG: case RV_P_NEGW:
    emit32(out, (e->format == RV_P_NEG ? 0x33u : 0x3bu) | 32u << 25 | (uint32_t)rv_reg_of(&o[0], v) << 7 |
                (uint32_t)rv_reg_of(&o[1], v) << 20);
    return true;
  case RV_P_SEQZ:
    emit32(out, rv_i_word(0x3013, (unsigned)rv_reg_of(&o[0], v), (unsigned)rv_reg_of(&o[1], v), 1));
    return true;
  case RV_P_SNEZ:
    emit32(out, 0x3033u | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_reg_of(&o[1], v) << 20);
    return true;
  case RV_P_JR:
    emit32(out, rv_i_word(0x67, 0, (unsigned)rv_reg_of(&o[0], v), 0));
    return true;
  case RV_P_JALR1:
    emit32(out, rv_i_word(0x67, 1, (unsigned)rv_reg_of(&o[0], v), 0));
    return true;
  case RV_P_RET:
    emit32(out, 0x00008067);
    return true;
  case RV_P_LI: {
    unsigned rd = (unsigned)rv_reg_of(&o[0], v);
    int64_t value = rv_imm_of(&o[1], v);
    if (rv32) value = (int32_t)(uint32_t)value;
    if (fits_signed(value, 12)) {
      emit32(out, rv_i_word(0x13, rd, 0, value));
      return true;
    }
    int64_t low = (int64_t)((uint64_t)value << 52) >> 52;
    uint32_t high = (uint32_t)(((uint64_t)value - (uint64_t)low) >> 12) & 0xfffff;
    emit32(out, 0x37u | rd << 7 | high << 12);
    /* addi unless lui's sign extension makes the 64-bit sum differ (llvm-mc's choice). */
    int64_t upper = (int64_t)(int32_t)(high << 12);
    if (low) emit32(out, rv_i_word(rv32 || upper + low == value ? 0x13 : 0x1b, rd, rd, low));
    return true;
  }
  case RV_P_CALL: case RV_P_TAIL: {
    symbol = rv_symbol_of(&o[0], v, &addend);
    unsigned link = e->format == RV_P_CALL ? 1 : 6;
    if (!fixup(out, (uint32_t)out->count, ASM_RELOC_RV_CALL, symbol, addend)) return false;
    emit32(out, 0x17u | link << 7);
    emit32(out, rv_i_word(0x67, e->format == RV_P_CALL ? 1 : 0, link, 0));
    return true;
  }
  case RV_P_LA: {
    unsigned rd = (unsigned)rv_reg_of(&o[0], v);
    symbol = rv_symbol_of(&o[1], v, &addend);
    uint32_t at = (uint32_t)out->count;
    if (!fixup(out, at, ASM_RELOC_RV_PCREL_HI20, symbol, addend)) return false;
    emit32(out, 0x17u | rd << 7);
    /* The low part refers to the auipc; the consumer names that place. */
    if (!fixup(out, at + 4, ASM_RELOC_RV_PCREL_LO12_I, "", (int64_t)at)) return false;
    emit32(out, rv_i_word(0x13, rd, rd, 0));
    return true;
  }
  case RV_P_CSRR:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | ((uint32_t)rv_imm_of(&o[1], v) & 4095) << 20);
    return true;
  case RV_P_CSRW:
    emit32(out, op | (uint32_t)rv_reg_of(&o[1], v) << 15 | ((uint32_t)rv_imm_of(&o[0], v) & 4095) << 20);
    return true;
  case RV_P_CSRWI:
    emit32(out, op | ((uint32_t)rv_imm_of(&o[1], v) & 31) << 15 | ((uint32_t)rv_imm_of(&o[0], v) & 4095) << 20);
    return true;
  case RV_P_FMV: {
    unsigned d = (unsigned)rv_reg_of(&o[0], v), s = (unsigned)rv_reg_of(&o[1], v);
    emit32(out, op | d << 7 | s << 15 | s << 20);
    return true;
  }
  case RV_VVV:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_reg_of(&o[2], v) << 15 |
                (uint32_t)rv_reg_of(&o[1], v) << 20);
    return true;
  case RV_VVV_MACC:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_reg_of(&o[1], v) << 15 |
                (uint32_t)rv_reg_of(&o[2], v) << 20);
    return true;
  case RV_VV_S1: case RV_VX:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_reg_of(&o[1], v) << 15);
    return true;
  case RV_VV_S2:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_reg_of(&o[1], v) << 20);
    return true;
  case RV_VLD: case RV_VST:
    emit32(out, op | (uint32_t)rv_reg_of(&o[0], v) << 7 | (uint32_t)rv_base_of(&o[1], v) << 15);
    return true;
  default:
    snprintf(error, capacity, "line %u: %s cannot be encoded", in->line, e->mnemonic);
    return false;
  }
}
static bool rv64_encode(const AsmInstruction *in, const AsmHoleValue *v, int64_t label, bool known, AsmOutput *out,
                        char *error, size_t capacity) {
  return rv_encode_common(in, v, label, known, out, error, capacity, false);
}
static bool rv32_encode(const AsmInstruction *in, const AsmHoleValue *v, int64_t label, bool known, AsmOutput *out,
                        char *error, size_t capacity) {
  return rv_encode_common(in, v, label, known, out, error, capacity, true);
}

/* The match mask for an entry's format: the bits its operands do not set. */
static uint32_t rv_mask(const AsmEntry *e) {
  switch (e->format) {
  case RV_R: case RV_FR: case RV_FCMP: case RV_FR4: return e->format == RV_FR4 ? 0x0600707f : 0xfe00707f;
  case RV_FR1: case RV_FTOX: case RV_XTOF: return 0xfff0707f;
  case RV_I: case RV_LOAD: case RV_STORE: case RV_FLOAD: case RV_FSTORE: case RV_JALR: case RV_BRANCH: case RV_CSR:
  case RV_CSRI: return 0x0000707f;
  case RV_SHIFT: return (e->extra & 32) || (e->opcode & 0x7f) == 0x1b ? 0xfe00707f : 0xfc00707f;
  case RV_U: case RV_JAL: return 0x7f;
  case RV_AMO: return 0xfe00707f;
  case RV_LR: return 0xfff0707f;
  case RV_FIXED: return 0xffffffff;
  case RV_FENCE: return 0xf00fffff;
  case RV_SFENCE1: return 0xfff07fff;
  case RV_SFENCE2: return 0xfe007fff;
  case RV_VVV: case RV_VVV_MACC: return 0xfe00707fu;
  case RV_VV_S1: case RV_VX: return 0xfff0707fu;
  case RV_VV_S2: return 0xfe0ff07fu;
  case RV_VLD: case RV_VST: return 0xfff0707fu;
  default: return 0;
  }
}
static size_t rv_disassemble(bool rv32, const unsigned char *bytes, size_t size, uint64_t address, char *text,
                             size_t capacity) {
  if (size < 4 || (bytes[0] & 3) != 3) return 0;
  uint32_t w = (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
  const AsmEntry *found = NULL;
  for (size_t i = 0; i < sizeof(rv_table) / sizeof(*rv_table) && !found; ++i) {
    const AsmEntry *e = &rv_table[i];
    if (e->extra & RV_PSEUDO || (rv32 && (e->extra & RV_ONLY64))) continue;
    uint32_t mask = rv_mask(e);
    if (!mask || (w & mask) != e->opcode) continue;
    if (e->format == RV_SHIFT && rv32 && (w >> 25) & 1) continue;
    if (e->format == RV_FENCE && (((w >> 20) & 15) == 0 || ((w >> 24) & 15) == 0)) continue;
    found = e;
  }
  if (!found) return 0;
  unsigned rd = (w >> 7) & 31, rs1 = (w >> 15) & 31, rs2 = (w >> 20) & 31, rs3 = w >> 27;
  int64_t imm_i = (int32_t)w >> 20;
  int64_t imm_s = (int64_t)((int32_t)(w & 0xfe000000) >> 20) | ((w >> 7) & 31);
  int64_t imm_b = (int64_t)((int32_t)(w & 0x80000000) >> 19) | ((w & 0x80) << 4) | ((w >> 20) & 0x7e0) | ((w >> 7) & 0x1e);
  int64_t imm_j = (int64_t)((int32_t)(w & 0x80000000) >> 11) | (w & 0xff000) | ((w >> 9) & 0x800) | ((w >> 20) & 0x7fe);
  const char *m = found->mnemonic;
  char csr[16];
  const char *csr_name = rv_csr_name(w >> 20);
  if (!csr_name) {
    snprintf(csr, sizeof(csr), "0x%x", w >> 20);
    csr_name = csr;
  }
  switch (found->format) {
  case RV_R: snprintf(text, capacity, "%s %s, %s, %s", m, rv_names[rd], rv_names[rs1], rv_names[rs2]); break;
  case RV_FR: snprintf(text, capacity, "%s %s, %s, %s", m, rv_fnames[rd], rv_fnames[rs1], rv_fnames[rs2]); break;
  case RV_FCMP: snprintf(text, capacity, "%s %s, %s, %s", m, rv_names[rd], rv_fnames[rs1], rv_fnames[rs2]); break;
  case RV_FR4:
    snprintf(text, capacity, "%s %s, %s, %s, %s", m, rv_fnames[rd], rv_fnames[rs1], rv_fnames[rs2], rv_fnames[rs3]);
    break;
  case RV_FR1: snprintf(text, capacity, "%s %s, %s", m, rv_fnames[rd], rv_fnames[rs1]); break;
  case RV_FTOX:
    snprintf(text, capacity, "%s %s, %s%s", m, rv_names[rd], rv_fnames[rs1], strchr(found->pattern, 'R') ? ", rtz" : "");
    break;
  case RV_XTOF: snprintf(text, capacity, "%s %s, %s", m, rv_fnames[rd], rv_names[rs1]); break;
  case RV_I: snprintf(text, capacity, "%s %s, %s, %lld", m, rv_names[rd], rv_names[rs1], (long long)imm_i); break;
  case RV_SHIFT: snprintf(text, capacity, "%s %s, %s, %u", m, rv_names[rd], rv_names[rs1], (w >> 20) & 63); break;
  case RV_LOAD: case RV_JALR:
    snprintf(text, capacity, "%s %s, %lld(%s)", m, rv_names[rd], (long long)imm_i, rv_names[rs1]);
    break;
  case RV_FLOAD: snprintf(text, capacity, "%s %s, %lld(%s)", m, rv_fnames[rd], (long long)imm_i, rv_names[rs1]); break;
  case RV_STORE: snprintf(text, capacity, "%s %s, %lld(%s)", m, rv_names[rs2], (long long)imm_s, rv_names[rs1]); break;
  case RV_FSTORE: snprintf(text, capacity, "%s %s, %lld(%s)", m, rv_fnames[rs2], (long long)imm_s, rv_names[rs1]); break;
  case RV_U: snprintf(text, capacity, "%s %s, 0x%x", m, rv_names[rd], w >> 12); break;
  case RV_BRANCH:
    snprintf(text, capacity, "%s %s, %s, 0x%llx", m, rv_names[rs1], rv_names[rs2], (unsigned long long)(address + (uint64_t)imm_b));
    break;
  case RV_JAL: snprintf(text, capacity, "%s %s, 0x%llx", m, rv_names[rd], (unsigned long long)(address + (uint64_t)imm_j)); break;
  case RV_CSR: snprintf(text, capacity, "%s %s, %s, %s", m, rv_names[rd], csr_name, rv_names[rs1]); break;
  case RV_CSRI: snprintf(text, capacity, "%s %s, %s, %u", m, rv_names[rd], csr_name, rs1); break;
  case RV_AMO: snprintf(text, capacity, "%s %s, %s, (%s)", m, rv_names[rd], rv_names[rs2], rv_names[rs1]); break;
  case RV_LR: snprintf(text, capacity, "%s %s, (%s)", m, rv_names[rd], rv_names[rs1]); break;
  case RV_FIXED: snprintf(text, capacity, "%s", m); break;
  case RV_FENCE: {
    static const char *const sets[16] = {"", "w", "r", "rw", "o", "ow", "or", "orw", "i", "iw", "ir", "irw", "io", "iow",
                                         "ior", "iorw"};
    snprintf(text, capacity, "%s %s, %s", m, sets[(w >> 24) & 15], sets[(w >> 20) & 15]);
    break;
  }
  case RV_SFENCE1: snprintf(text, capacity, "%s %s", m, rv_names[rs1]); break;
  case RV_SFENCE2: snprintf(text, capacity, "%s %s, %s", m, rv_names[rs1], rv_names[rs2]); break;
  case RV_VVV: snprintf(text, capacity, "%s v%u, v%u, v%u", m, rd, rs2, rs1); break;
  case RV_VVV_MACC: snprintf(text, capacity, "%s v%u, v%u, v%u", m, rd, rs1, rs2); break;
  case RV_VV_S1: snprintf(text, capacity, "%s v%u, v%u", m, rd, rs1); break;
  case RV_VX: snprintf(text, capacity, "%s v%u, %s", m, rd, rv_names[rs1]); break;
  case RV_VV_S2: snprintf(text, capacity, "%s v%u, v%u", m, rd, rs2); break;
  case RV_VLD: case RV_VST: snprintf(text, capacity, "%s v%u, (%s)", m, rd, rv_names[rs1]); break;
  default: return 0;
  }
  return 4;
}

static const ArchOps rv64_ops = {rv_operand, rv64_match, rv64_size, rv64_encode, rv_table,
                                 sizeof(rv_table) / sizeof(*rv_table), '#', 2};
static const ArchOps rv32_ops = {rv_operand, rv32_match, rv32_size, rv32_encode, rv_table,
                                 sizeof(rv_table) / sizeof(*rv_table), '#', 2};
