#include "asm_internal.h"

/* Thumb-2 (ARMv7E-M): data processing (16-bit forms where the unified
   syntax allows them, else 32-bit), multiply and divide, loads and stores,
   exclusive accesses, barriers, special registers, branches, push/pop and
   the system hints. Pattern letters:
     r   any register r0-r12, sp, lr     l  low register r0-r7
     i   modified immediate (or a 12-bit addw/subw one)
     h   16-bit immediate (movw/movt)    s  shift amount 0-31
     m   [rn{, #imm}] (pre/post with ! and a following #imm)   I  post-index #imm
     R   [rn, rm{, lsl #n}]              M  [rn] for exclusive accesses
     b   branch label                    B  call target (symbol)
     L   register list {r4, lr}          S  special register (primask)
     D   barrier option                  k  8-bit immediate (svc, bkpt)
     x   shift operand (lsl #n, lsr #n, asr #n, ror #n)
   A mnemonic may end in .w (32-bit encoding) or .n. */
enum {
  T_FIXED16, T_FIXED32, T_MOV, T_MOVS, T_MOVW, T_DPI, T_DPR, T_ALU3, T_ALU2, T_SHIFTI, T_SHIFTR, T_CMP, T_CMN,
  T_TST, T_MUL, T_DIV, T_MULL, T_MLA, T_LDST, T_LDSTREG, T_LDSTPOST, T_LDREX, T_STREX, T_LDRD, T_BARRIER, T_MRS,
  T_MSR, T_B, T_BCOND, T_BL, T_BX, T_CBZ, T_PUSH, T_SVC, T_EXT, T_MVN, T_NEG, T_ADDSP, T_ADDW
};
/* extra: the data-processing op (and 0 bic 1 orr 2 orn 3 eor 4 add 8 adc 10 sbc 11 sub 13 rsb 14) | flags */
#define TS 0x100u        /* sets flags (the s forms) */
#define TL 0x40000000u   /* load (ldst) */
#define TE(m, p, a, fmt, op, ex, w, mem, flow) {m, p, a, fmt, op, ex, mem, flow, 0, 0, w, false}
#define TDP(m, n, flags) TE(m, "rri", "wr-", T_DPI, 0, (n) | (flags), 0, 0, 0), TE(m, "rrr", "wrr", T_DPR, 0, (n) | (flags), 0, 0, 0), \
  TE(m, "rrrx", "wrr-", T_DPR, 0, (n) | (flags), 0, 0, 0)
#define TLD(m, op16, scale16, op32, w, load) \
  TE(m, "rm", load ? "wr" : "rr", T_LDST, op32, (scale16) << 16 | (op16) << 0 | (load ? TL : 0) | 0, w, load ? ASM_MEMORY_READ : ASM_MEMORY_WRITE, 0), \
  TE(m, "rmI", load ? "wr-" : "rr-", T_LDSTPOST, op32, (load ? TL : 0), w, load ? ASM_MEMORY_READ : ASM_MEMORY_WRITE, 0), \
  TE(m, "rR", load ? "wr" : "rr", T_LDSTREG, op32, (load ? TL : 0), w, load ? ASM_MEMORY_READ : ASM_MEMORY_WRITE, 0)

static const AsmEntry t32_table[] = {
  TE("mov", "rr", "wr", T_MOV, 0x4600, 0, 0, 0, 0),
  TE("movs", "ll", "wr", T_MOVS, 0x0000, 0, 0, 0, 0),
  TE("movs", "ri", "w-", T_MOVS, 0x2000, 0, 0, 0, 0),
  TE("mov", "ri", "w-", T_DPI, 0, 2, 0, 0, 0),
  TE("movw", "rh", "w-", T_MOVW, 0xf2400000u, 0, 0, 0, 0),
  TE("movt", "rh", "x-", T_MOVW, 0xf2c00000u, 0, 0, 0, 0),
  TE("mvn", "rr", "wr", T_MVN, 0, 3, 0, 0, 0), TE("mvns", "rr", "wr", T_MVN, 0, 3 | TS, 0, 0, 0),
  TE("mvn", "ri", "w-", T_DPI, 0, 3, 0, 0, 0),
  TE("negs", "ll", "wr", T_NEG, 0x4240, 0, 0, 0, 0),
  TE("add", "rri", "wr-", T_ALU3, 0, 8, 0, 0, 0), TE("adds", "rri", "wr-", T_ALU3, 0, 8 | TS, 0, 0, 0),
  TE("sub", "rri", "wr-", T_ALU3, 0, 13, 0, 0, 0), TE("subs", "rri", "wr-", T_ALU3, 0, 13 | TS, 0, 0, 0),
  TE("add", "rrr", "wrr", T_ALU3, 1, 8, 0, 0, 0), TE("adds", "rrr", "wrr", T_ALU3, 1, 8 | TS, 0, 0, 0),
  TE("sub", "rrr", "wrr", T_ALU3, 1, 13, 0, 0, 0), TE("subs", "rrr", "wrr", T_ALU3, 1, 13 | TS, 0, 0, 0),
  TE("add", "rrrx", "wrr-", T_DPR, 0, 8, 0, 0, 0), TE("sub", "rrrx", "wrr-", T_DPR, 0, 13, 0, 0, 0),
  TE("add", "ri", "x-", T_ADDSP, 0, 8, 0, 0, 0), TE("sub", "ri", "x-", T_ADDSP, 0, 13, 0, 0, 0),
  TE("addw", "rri", "wr-", T_ADDW, 0xf2000000u, 8, 0, 0, 0), TE("subw", "rri", "wr-", T_ADDW, 0xf2a00000u, 13, 0, 0, 0),
  TDP("and", 0, 0), TDP("ands", 0, TS), TDP("bic", 1, 0), TDP("bics", 1, TS), TDP("orr", 2, 0), TDP("orrs", 2, TS),
  TDP("orn", 3, 0), TDP("eor", 4, 0), TDP("eors", 4, TS), TDP("adc", 10, 0), TDP("adcs", 10, TS), TDP("sbc", 11, 0),
  TDP("sbcs", 11, TS), TDP("rsb", 14, 0), TDP("rsbs", 14, TS),
  TE("lsl", "rrs", "wr-", T_SHIFTI, 0, 0, 0, 0, 0), TE("lsls", "rrs", "wr-", T_SHIFTI, 0, TS, 0, 0, 0),
  TE("lsr", "rrs", "wr-", T_SHIFTI, 1, 0, 0, 0, 0), TE("lsrs", "rrs", "wr-", T_SHIFTI, 1, TS, 0, 0, 0),
  TE("asr", "rrs", "wr-", T_SHIFTI, 2, 0, 0, 0, 0), TE("asrs", "rrs", "wr-", T_SHIFTI, 2, TS, 0, 0, 0),
  TE("ror", "rrs", "wr-", T_SHIFTI, 3, 0, 0, 0, 0),
  TE("lsl", "rrr", "wrr", T_SHIFTR, 0, 0, 0, 0, 0), TE("lsr", "rrr", "wrr", T_SHIFTR, 1, 0, 0, 0, 0),
  TE("asr", "rrr", "wrr", T_SHIFTR, 2, 0, 0, 0, 0), TE("ror", "rrr", "wrr", T_SHIFTR, 3, 0, 0, 0, 0),
  TE("cmp", "rr", "rr", T_CMP, 0, 13, 0, 0, 0), TE("cmp", "ri", "r-", T_CMP, 1, 13, 0, 0, 0),
  TE("cmn", "rr", "rr", T_CMN, 0, 8, 0, 0, 0), TE("cmn", "ri", "r-", T_CMN, 1, 8, 0, 0, 0),
  TE("tst", "rr", "rr", T_TST, 0, 0, 0, 0, 0), TE("tst", "ri", "r-", T_TST, 1, 0, 0, 0, 0),
  TE("teq", "rr", "rr", T_TST, 0, 4, 0, 0, 0), TE("teq", "ri", "r-", T_TST, 1, 4, 0, 0, 0),
  TE("mul", "rrr", "wrr", T_MUL, 0xfb00f000u, 0, 0, 0, 0),
  TE("mla", "rrrr", "wrrr", T_MLA, 0xfb000000u, 0, 0, 0, 0), TE("mls", "rrrr", "wrrr", T_MLA, 0xfb000010u, 0, 0, 0, 0),
  TE("udiv", "rrr", "wrr", T_DIV, 0xfbb0f0f0u, 0, 0, 0, 0), TE("sdiv", "rrr", "wrr", T_DIV, 0xfb90f0f0u, 0, 0, 0, 0),
  TE("umull", "rrrr", "wwrr", T_MULL, 0xfba00000u, 0, 0, 0, 0), TE("smull", "rrrr", "wwrr", T_MULL, 0xfb800000u, 0, 0, 0, 0),
  TE("umlal", "rrrr", "xxrr", T_MULL, 0xfbe00000u, 0, 0, 0, 0),
  TE("uxtb", "rr", "wr", T_EXT, 0xb2c0, 0xfa5ff080u, 0, 0, 0), TE("uxth", "rr", "wr", T_EXT, 0xb280, 0xfa1ff080u, 0, 0, 0),
  TE("sxtb", "rr", "wr", T_EXT, 0xb240, 0xfa4ff080u, 0, 0, 0), TE("sxth", "rr", "wr", T_EXT, 0xb200, 0xfa0ff080u, 0, 0, 0),
  TE("rev", "rr", "wr", T_EXT, 0xba00, 0xfa90f080u, 0, 0, 0), TE("clz", "rr", "wr", T_EXT, 0, 0xfab0f080u, 0, 0, 0),
  /* loads and stores: op32 = T3 imm12 first halfword; extra = 16-bit form | scale << 16 */
  TLD("ldr", 0x6800, 2, 0xf8d0, 32, 1), TLD("str", 0x6000, 2, 0xf8c0, 32, 0),
  TLD("ldrb", 0x7800, 0, 0xf890, 8, 1), TLD("strb", 0x7000, 0, 0xf880, 8, 0),
  TLD("ldrh", 0x8800, 1, 0xf8b0, 16, 1), TLD("strh", 0x8000, 1, 0xf8a0, 16, 0),
  TLD("ldrsb", 0, 0, 0xf990, 8, 1), TLD("ldrsh", 0, 0, 0xf9b0, 16, 1),
  TE("ldrd", "rrm", "wwr", T_LDRD, 0xe9d0, 0, 64, ASM_MEMORY_READ, 0),
  TE("strd", "rrm", "rrr", T_LDRD, 0xe9c0, 0, 64, ASM_MEMORY_WRITE, 0),
  TE("ldrex", "rM", "wr", T_LDREX, 0xe8500f00u, 0, 32, ASM_MEMORY_READ, 0),
  TE("ldrexb", "rM", "wr", T_LDREX, 0xe8d00f4fu, 0, 8, ASM_MEMORY_READ, 0),
  TE("ldrexh", "rM", "wr", T_LDREX, 0xe8d00f5fu, 0, 16, ASM_MEMORY_READ, 0),
  TE("strex", "rrM", "wrr", T_STREX, 0xe8400000u, 0, 32, ASM_MEMORY_WRITE, 0),
  TE("strexb", "rrM", "wrr", T_STREX, 0xe8c00f40u, 0, 8, ASM_MEMORY_WRITE, 0),
  TE("strexh", "rrM", "wrr", T_STREX, 0xe8c00f50u, 0, 16, ASM_MEMORY_WRITE, 0),
  TE("clrex", "", "", T_FIXED32, 0xf3bf8f2fu, 0, 0, ASM_MEMORY_READ_WRITE, 0),
  TE("dmb", "D", "-", T_BARRIER, 0xf3bf8f50u, 0, 0, ASM_MEMORY_READ_WRITE, 0),
  TE("dsb", "D", "-", T_BARRIER, 0xf3bf8f40u, 0, 0, ASM_MEMORY_READ_WRITE, 0),
  TE("isb", "D", "-", T_BARRIER, 0xf3bf8f60u, 0, 0, ASM_MEMORY_READ_WRITE, 0),
  TE("dmb", "", "", T_FIXED32, 0xf3bf8f5fu, 0, 0, ASM_MEMORY_READ_WRITE, 0),
  TE("dsb", "", "", T_FIXED32, 0xf3bf8f4fu, 0, 0, ASM_MEMORY_READ_WRITE, 0),
  TE("isb", "", "", T_FIXED32, 0xf3bf8f6fu, 0, 0, ASM_MEMORY_READ_WRITE, 0),
  TE("mrs", "rS", "w-", T_MRS, 0xf3ef8000u, 0, 0, 0, 0),
  TE("msr", "Sr", "-r", T_MSR, 0xf3808800u, 0, 0, 0, 0),
  TE("cpsid", "c", "-", T_FIXED16, 0xb670, 0, 0, 0, 0),
  TE("cpsie", "c", "-", T_FIXED16, 0xb660, 0, 0, 0, 0),
  TE("b", "b", "-", T_B, 0, 0, 0, 0, ASM_FLOW_JUMP),
  TE("b", "B", "-", T_BL, 0xf0009000u, 0, 0, 0, ASM_FLOW_END),
  TE("bl", "B", "-", T_BL, 0xf000d000u, 0, 0, 0, ASM_FLOW_CALL),
  TE("bl", "b", "-", T_BL, 0xf000d000u, 0, 0, 0, ASM_FLOW_CALL),
  TE("beq", "b", "-", T_BCOND, 0, 0, 0, 0, ASM_FLOW_BRANCH), TE("bne", "b", "-", T_BCOND, 1, 0, 0, 0, ASM_FLOW_BRANCH),
  TE("bhs", "b", "-", T_BCOND, 2, 0, 0, 0, ASM_FLOW_BRANCH), TE("blo", "b", "-", T_BCOND, 3, 0, 0, 0, ASM_FLOW_BRANCH),
  TE("bmi", "b", "-", T_BCOND, 4, 0, 0, 0, ASM_FLOW_BRANCH), TE("bpl", "b", "-", T_BCOND, 5, 0, 0, 0, ASM_FLOW_BRANCH),
  TE("bvs", "b", "-", T_BCOND, 6, 0, 0, 0, ASM_FLOW_BRANCH), TE("bvc", "b", "-", T_BCOND, 7, 0, 0, 0, ASM_FLOW_BRANCH),
  TE("bhi", "b", "-", T_BCOND, 8, 0, 0, 0, ASM_FLOW_BRANCH), TE("bls", "b", "-", T_BCOND, 9, 0, 0, 0, ASM_FLOW_BRANCH),
  TE("bge", "b", "-", T_BCOND, 10, 0, 0, 0, ASM_FLOW_BRANCH), TE("blt", "b", "-", T_BCOND, 11, 0, 0, 0, ASM_FLOW_BRANCH),
  TE("bgt", "b", "-", T_BCOND, 12, 0, 0, 0, ASM_FLOW_BRANCH), TE("ble", "b", "-", T_BCOND, 13, 0, 0, 0, ASM_FLOW_BRANCH),
  TE("bcs", "b", "-", T_BCOND, 2, 0, 0, 0, ASM_FLOW_BRANCH), TE("bcc", "b", "-", T_BCOND, 3, 0, 0, 0, ASM_FLOW_BRANCH),
  TE("bx", "r", "r", T_BX, 0x4700, 0, 0, 0, ASM_FLOW_END), TE("blx", "r", "r", T_BX, 0x4780, 0, 0, 0, ASM_FLOW_CALL),
  TE("cbz", "lb", "r-", T_CBZ, 0xb100, 0, 0, 0, ASM_FLOW_BRANCH), TE("cbnz", "lb", "r-", T_CBZ, 0xb900, 0, 0, 0, ASM_FLOW_BRANCH),
  TE("push", "L", "r", T_PUSH, 0xb400, 0xe92d0000u, 0, ASM_MEMORY_WRITE, 0),
  TE("pop", "L", "w", T_PUSH, 0xbc00, 0xe8bd0000u, 0, ASM_MEMORY_READ, 0),
  /* A handler's result comes back in r0, and a semihosting call's
     (bkpt 0xab), which may also write memory. */
  {"svc", "k", "-", T_SVC, 0xdf00, 0, ASM_MEMORY_READ_WRITE, 0, 0, 0x1u, 0, false},
  {"bkpt", "k", "-", T_SVC, 0xbe00, 0, ASM_MEMORY_READ_WRITE, 0, 0, 0x1u, 0, false},
  TE("nop", "", "", T_FIXED16, 0xbf00, 0, 0, 0, 0), TE("yield", "", "", T_FIXED16, 0xbf10, 0, 0, 0, 0),
  TE("wfe", "", "", T_FIXED16, 0xbf20, 0, 0, 0, 0), TE("wfi", "", "", T_FIXED16, 0xbf30, 0, 0, 0, 0),
  TE("sev", "", "", T_FIXED16, 0xbf40, 0, 0, 0, 0),
};
const char *const asm_t32_names[16] = {"r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
                                          "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc"};
static const struct { const char *name; unsigned sysm; } t32_special[] = {
  {"apsr", 0}, {"iapsr", 1}, {"eapsr", 2}, {"xpsr", 3}, {"ipsr", 5}, {"epsr", 6}, {"iepsr", 7}, {"msp", 8},
  {"psp", 9}, {"primask", 16}, {"basepri", 17}, {"basepri_max", 18}, {"faultmask", 19}, {"control", 20}};
static const struct { const char *name; unsigned value; } t32_barriers[] = {
  {"sy", 15}, {"st", 14}, {"ld", 13}, {"ish", 11}, {"ishst", 10}, {"ishld", 9}, {"nsh", 7}, {"nshst", 6},
  {"nshld", 5}, {"osh", 3}, {"oshst", 2}, {"oshld", 1}};
static int t32_register(const char *text, size_t length) {
  char name[8];
  if (!length || length >= sizeof(name)) return -1;
  asm_lower_word(text, length, name, sizeof(name));
  for (int i = 0; i < 16; ++i)
    if (!strcmp(name, asm_t32_names[i])) return i;
  if (!strcmp(name, "fp")) return 11;
  if (!strcmp(name, "ip")) return 12;
  if (!strcmp(name, "r13")) return 13;
  if (!strcmp(name, "r14")) return 14;
  if (!strcmp(name, "r15")) return 15;
  return -1;
}
static bool t32_immediate(const char *text, size_t length, int64_t *value) {
  asm_trim(&text, &length);
  if (length && text[0] == '#') { ++text; --length; }
  return asm_parse_integer(text, length, value);
}
static bool t32_operand(AsmBlock *b, uint32_t line, const char *text, size_t length, AsmOperand *out, int *next_hole) {
  (void)b; (void)line;
  memset(out, 0, sizeof(*out));
  out->reg = out->index = out->hole = out->index_hole = out->disp_hole = -1;
  asm_trim(&text, &length);
  if (asm_parse_hole(text, length, next_hole, &out->hole) ||
      (length > 1 && text[0] == '#' && asm_parse_hole(text + 1, length - 1, next_hole, &out->hole))) {
    out->kind = ASM_OPERAND_HOLE;
    return true;
  }
  if (length && text[0] == '{') {
    if (text[length - 1] != '}') return false;
    /* a register list: {r4, r5-r7, lr} */
    const char *parts[16];
    size_t sizes[16];
    size_t count = asm_split_operands(text + 1, length - 2, parts, sizes, 16);
    if (!count || count > 16) return false;
    out->kind = ASM_OPERAND_SPECIAL;
    out->imm = 0;
    for (size_t i = 0; i < count; ++i) {
      const char *dash = memchr(parts[i], '-', sizes[i]);
      int first, last;
      if (dash) {
        first = t32_register(parts[i], (size_t)(dash - parts[i]));
        last = t32_register(dash + 1, sizes[i] - (size_t)(dash - parts[i]) - 1);
      } else first = last = t32_register(parts[i], sizes[i]);
      if (first < 0 || last < first) return false;
      for (int r = first; r <= last; ++r) out->imm |= INT64_C(1) << r;
    }
    snprintf(out->symbol, sizeof(out->symbol), "{list}");
    return true;
  }
  if (length && text[0] == '[') {
    bool pre = text[length - 1] == '!';
    size_t end = pre ? length - 1 : length;
    if (end < 2 || text[end - 1] != ']') return false;
    const char *parts[3];
    size_t sizes[3];
    size_t count = asm_split_operands(text + 1, end - 2, parts, sizes, 3);
    if (!count) return false;
    out->kind = ASM_OPERAND_MEM;
    out->writeback = pre;
    if (!asm_parse_hole(parts[0], sizes[0], next_hole, &out->hole)) {
      int reg = t32_register(parts[0], sizes[0]);
      if (reg < 0) return false;
      out->reg = (int16_t)reg;
    }
    if (count >= 2) {
      int16_t hole;
      if ((parts[1][0] == '#' && asm_parse_hole(parts[1] + 1, sizes[1] - 1, next_hole, &hole)) ||
          asm_parse_hole(parts[1], sizes[1], next_hole, &hole))
        out->disp_hole = hole;
      else if (t32_immediate(parts[1], sizes[1], &out->imm)) {}
      else {
        int reg = t32_register(parts[1], sizes[1]);
        if (reg < 0) return false;
        out->index = (int16_t)reg;
      }
    }
    if (count == 3) {
      if (out->index < 0 || sizes[2] < 4 || !asm_word_is(parts[2], 3, "lsl")) return false;
      int64_t amount;
      if (!t32_immediate(parts[2] + 3, sizes[2] - 3, &amount) || amount < 0 || amount > 3) return false;
      out->scale = (uint8_t)(amount + 1);
    }
    return true;
  }
  int reg = t32_register(text, length);
  if (reg >= 0) {
    out->kind = ASM_OPERAND_REG;
    out->reg = (int16_t)reg;
    out->cls = ASM_CLASS_GPR;
    out->width = 32;
    return true;
  }
  if (t32_immediate(text, length, &out->imm)) {
    out->kind = ASM_OPERAND_IMM;
    return true;
  }
  if (asm_parse_local_label(text, length, &out->label, &out->direction)) {
    out->kind = ASM_OPERAND_LABEL;
    return true;
  }
  char name[24];
  if (length < sizeof(name)) {
    asm_lower_word(text, length, name, sizeof(name));
    for (size_t i = 0; i < sizeof(t32_special) / sizeof(*t32_special); ++i)
      if (!strcmp(name, t32_special[i].name)) {
        out->kind = ASM_OPERAND_SPECIAL;
        out->imm = t32_special[i].sysm;
        out->reg = -2;
        snprintf(out->symbol, sizeof(out->symbol), "%s", name);
        return true;
      }
    for (size_t i = 0; i < sizeof(t32_barriers) / sizeof(*t32_barriers); ++i)
      if (!strcmp(name, t32_barriers[i].name)) {
        out->kind = ASM_OPERAND_SPECIAL;
        out->imm = t32_barriers[i].value;
        out->reg = -3;
        snprintf(out->symbol, sizeof(out->symbol), "%s", name);
        return true;
      }
    if (!strcmp(name, "i") || !strcmp(name, "f") || !strcmp(name, "if")) {
      out->kind = ASM_OPERAND_SPECIAL;
      out->imm = !strcmp(name, "i") ? 2 : !strcmp(name, "f") ? 1 : 3;
      out->reg = -4;
      snprintf(out->symbol, sizeof(out->symbol), "%s", name);
      return true;
    }
    if (length > 4 && (asm_word_is(text, 3, "lsl") || asm_word_is(text, 3, "lsr") || asm_word_is(text, 3, "asr") ||
                       asm_word_is(text, 3, "ror")) && isspace((unsigned char)text[3])) {
      int64_t amount;
      if (!t32_immediate(text + 3, length - 3, &amount) || amount < 0 || amount > 32) return false;
      out->kind = ASM_OPERAND_SPECIAL;
      out->imm = amount;
      out->reg = -5;
      out->index = (int16_t)(asm_word_is(text, 3, "lsl") ? 0 : asm_word_is(text, 3, "lsr") ? 1 : asm_word_is(text, 3, "asr") ? 2 : 3);
      snprintf(out->symbol, sizeof(out->symbol), "shift");
      return true;
    }
  }
  if (asm_parse_symbol(text, length, out->symbol, sizeof(out->symbol), &out->addend)) {
    out->kind = ASM_OPERAND_SYMBOL;
    return true;
  }
  return false;
}

/* ThumbExpandImm in reverse: the 12-bit i:imm3:imm8 for value, or -1. */
static int32_t t32_modified(uint32_t value) {
  if (value <= 0xff) return (int32_t)value;
  uint32_t b = value & 0xff;
  if (value == (b | b << 16) && b) return (int32_t)(0x100 | b);
  b = (value >> 8) & 0xff;
  if (value == (b << 8 | b << 24) && b) return (int32_t)(0x200 | b);
  b = value & 0xff;
  if (value == (b | b << 8 | b << 16 | b << 24) && b) return (int32_t)(0x300 | b);
  for (unsigned rotate = 8; rotate < 32; ++rotate) {
    uint32_t unrotated = value << rotate | value >> (32 - rotate);
    if (unrotated >= 0x80 && unrotated <= 0xff) return (int32_t)(rotate << 7 | (unrotated & 0x7f));
  }
  return -1;
}
static bool t32_reg_ok(const AsmOperand *op, bool low, const AsmHoleInfo *infos, size_t count, AsmHoleUse *uses,
                       uint8_t access) {
  if (op->kind == ASM_OPERAND_REG) return !low || op->reg < 8;
  if (op->kind != ASM_OPERAND_HOLE) return false;
  if ((size_t)op->hole < count && infos[op->hole].kind == ASM_HOLE_VALUE && infos[op->hole].width > 32) return false;
  if (!hole_as_register(infos, count, op->hole, 0, ASM_CLASS_GPR, uses, access)) return false;
  uses[op->hole].width = 32;
  return true;
}
static int64_t t32_value(const AsmOperand *op, const AsmHoleInfo *infos) {
  return op->kind == ASM_OPERAND_HOLE ? infos[op->hole].value : op->imm;
}
static bool t32_match(const AsmEntry *e, AsmInstruction *in, const AsmHoleInfo *infos, size_t count, AsmHoleUse *uses) {
  size_t n = strlen(e->pattern);
  if (in->count != n) return false;
  for (size_t k = 0; k < n; ++k) {
    AsmOperand *op = &in->operands[k];
    char p = e->pattern[k];
    uint8_t access = access_of(e, k);
    switch (p) {
    case 'r': case 'l':
      if (!t32_reg_ok(op, p == 'l', infos, count, uses, access)) return false;
      if (op->kind == ASM_OPERAND_REG && op->reg == 15 && e->format != T_BX && e->format != T_MOV) return false;
      if (op->kind == ASM_OPERAND_HOLE && e->memory && e->width && e->width <= 32 && k == 0 &&
          (size_t)op->hole < count && infos[op->hole].kind == ASM_HOLE_VALUE && infos[op->hole].width &&
          infos[op->hole].width != e->width)
        return false;
      break;
    case 'i': case 'h': case 's': case 'k': case 'I': {
      int64_t low = p == 'I' ? -255 : 0, high = p == 'h' ? 65535 : p == 's' ? 32 : p == 'k' ? 255 : p == 'I' ? 255 : UINT32_MAX;
      if (p == 'i') low = INT32_MIN;
      if (op->kind == ASM_OPERAND_IMM) { if (op->imm < low || op->imm > high) return false; }
      else if (op->kind == ASM_OPERAND_HOLE) { if (!hole_as_immediate(infos, count, op->hole, low, high, uses)) return false; }
      else return false;
      if (p == 'i') {
        uint32_t value = (uint32_t)t32_value(op, infos);
        bool addw = e->format == T_ALU3 || e->format == T_ADDSP || e->format == T_ADDW;
        if (e->format == T_ADDW && value >= 4096) return false;
        if (t32_modified(value) < 0 && !(addw && value < 4096) && !(e->format == T_MOVS && value < 256) &&
            !(e->format == T_CMP && value < 256) && !(e->format == T_DPI && e->extra == 2 && in->count == 2 && value < 65536))
          return false;
      }
      break;
    }
    case 'm': case 'M': case 'R': {
      if (op->kind != ASM_OPERAND_MEM) return false;
      if ((p == 'R') != (op->index >= 0)) return false;
      if (p == 'M' && (op->imm || op->disp_hole >= 0 || op->writeback)) return false;
      if (op->hole >= 0 && !hole_as_register(infos, count, op->hole, 0, ASM_CLASS_GPR, uses, ASM_ACCESS_READ)) return false;
      if (op->hole >= 0) uses[op->hole].width = 32;
      if (op->disp_hole >= 0 && !hole_as_immediate(infos, count, op->disp_hole, -255, 4095, uses)) return false;
      int64_t disp = op->disp_hole >= 0 ? infos[op->disp_hole].value : op->imm;
      if (e->format == T_LDRD && (disp % 4 || disp < -1020 || disp > 1020 || op->writeback)) return false;
      if (p == 'm' && (disp < -255 || disp > 4095)) return false;
      if (p == 'm' && op->writeback && (disp < -255 || disp > 255)) return false;
      break;
    }
    case 'b':
      if (op->kind == ASM_OPERAND_LABEL) break;
      return false;
    case 'B':
      if (op->kind == ASM_OPERAND_SYMBOL) break;
      if (op->kind == ASM_OPERAND_HOLE && (size_t)op->hole < count && infos[op->hole].kind == ASM_HOLE_FUNCTION) {
        uses[op->hole].as = ASM_OPERAND_SYMBOL;
        uses[op->hole].access |= ASM_ACCESS_READ;
        break;
      }
      return false;
    case 'L':
      if (op->kind == ASM_OPERAND_SPECIAL && !strcmp(op->symbol, "{list}")) break;
      return false;
    case 'S':
      if (op->kind == ASM_OPERAND_SPECIAL && op->reg == -2) break;
      return false;
    case 'D':
      if (op->kind == ASM_OPERAND_SPECIAL && op->reg == -3 && (strcmp(e->mnemonic, "isb") || op->imm == 15)) break;
      return false;
    case 'c':
      if (op->kind == ASM_OPERAND_SPECIAL && op->reg == -4) break;
      return false;
    case 'x':
      if (op->kind == ASM_OPERAND_SPECIAL && op->reg == -5 && op->imm < 32) break;
      return false;
    default:
      return false;
    }
  }
  /* post-index: [rn], #imm */
  if (e->format == T_LDSTPOST) {
    const AsmOperand *mem = &in->operands[1];
    if (mem->imm || mem->disp_hole >= 0 || mem->writeback) return false;
  }
  return true;
}
static unsigned t32_r(const AsmOperand *op, const AsmHoleValue *v) {
  return (unsigned)(op->kind == ASM_OPERAND_HOLE ? v[op->hole].reg : op->reg) & 15;
}
static unsigned t32_base(const AsmOperand *op, const AsmHoleValue *v) {
  return (unsigned)(op->hole >= 0 ? v[op->hole].reg : op->reg) & 15;
}
static int64_t t32_imm(const AsmOperand *op, const AsmHoleValue *v) {
  return op->kind == ASM_OPERAND_HOLE ? v[op->hole].imm : op->imm;
}
static int64_t t32_disp(const AsmOperand *op, const AsmHoleValue *v) {
  return op->disp_hole >= 0 ? v[op->disp_hole].imm : op->imm;
}
static void t32_emit32(AsmOutput *out, uint32_t w) {
  asm_emit16(out, w >> 16);
  asm_emit16(out, w & 0xffff);
}
static uint32_t t32_dpi(unsigned op, bool s, unsigned rn, unsigned rd, int32_t imm12) {
  return 0xf0000000u | ((uint32_t)imm12 >> 11 & 1) << 26 | op << 21 | (s ? 1u : 0u) << 20 | rn << 16 |
         ((uint32_t)imm12 >> 8 & 7) << 12 | rd << 8 | ((uint32_t)imm12 & 0xff);
}
static uint32_t t32_dpr(unsigned op, bool s, unsigned rn, unsigned rd, unsigned rm, unsigned type, unsigned amount) {
  return 0xea000000u | op << 21 | (s ? 1u : 0u) << 20 | rn << 16 | (amount >> 2 & 7) << 12 | rd << 8 |
         (amount & 3) << 6 | type << 4 | rm;
}
/* Encodes or, with a scratch output, sizes one instruction. */
static bool t32_encode_into(const AsmInstruction *in, const AsmHoleValue *v, int64_t label, bool label_known,
                            AsmOutput *out, char *error, size_t capacity, bool sizing) {
  const AsmEntry *e = in->entry;
  const AsmOperand *o = in->operands;
  unsigned op = e->extra & 15;
  bool s = (e->extra & TS) != 0;
  bool narrow = !in->wide;
  switch (e->format) {
  case T_FIXED16:
    asm_emit16(out, e->opcode | (in->count ? (unsigned)o[0].imm : 0));
    return true;
  case T_FIXED32:
    t32_emit32(out, e->opcode);
    return true;
  case T_MOV:
    if (!narrow) {
      t32_emit32(out, t32_dpr(2, false, 15, t32_r(&o[0], v), t32_r(&o[1], v), 0, 0));
      return true;
    }
    asm_emit16(out, 0x4600 | (t32_r(&o[0], v) >> 3) << 7 | t32_r(&o[1], v) << 3 | (t32_r(&o[0], v) & 7));
    return true;
  case T_MOVS:
    if (e->opcode == 0x2000) {
      uint32_t value = (uint32_t)t32_imm(&o[1], v);
      if (narrow && value < 256) asm_emit16(out, 0x2000 | t32_r(&o[0], v) << 8 | value);
      else t32_emit32(out, t32_dpi(2, true, 15, t32_r(&o[0], v), t32_modified(value)));
    } else if (narrow) asm_emit16(out, t32_r(&o[1], v) << 3 | t32_r(&o[0], v));
    else t32_emit32(out, t32_dpr(2, true, 15, t32_r(&o[0], v), t32_r(&o[1], v), 0, 0));
    return true;
  case T_MOVW: {
    unsigned imm = (unsigned)t32_imm(&o[1], v) & 0xffff;
    t32_emit32(out, e->opcode | (imm >> 12) << 16 | ((imm >> 11) & 1) << 26 | ((imm >> 8) & 7) << 12 |
                    t32_r(&o[0], v) << 8 | (imm & 255));
    return true;
  }
  case T_DPI: {
    /* mov/mvn: rn = pc; others rd, rn, #imm */
    bool move = in->count == 2;
    unsigned rd = t32_r(&o[0], v), rn = move ? 15 : t32_r(&o[1], v);
    uint32_t value = (uint32_t)t32_imm(&o[move ? 1 : 2], v);
    int32_t imm12 = t32_modified(value);
    /* mov rd, #imm: llvm-mc's choice is mov.w up to 255, movw up to 65535 */
    if (op == 2 && move && !s && ((imm12 < 0) || (narrow && value > 255 && value <= 65535))) {
      t32_emit32(out, 0xf2400000u | (value >> 12) << 16 | ((value >> 11) & 1) << 26 | ((value >> 8) & 7) << 12 | rd << 8 |
                      (value & 255));
      return true;
    }
    t32_emit32(out, t32_dpi(op, s, rn, rd, imm12));
    return true;
  }
  case T_DPR: {
    unsigned rd = t32_r(&o[0], v), rn = t32_r(&o[1], v), rm = t32_r(&o[2], v);
    unsigned type = 0, amount = 0;
    if (in->count == 4) {
      type = (unsigned)o[3].index;
      amount = (unsigned)o[3].imm & 31;
    }
    /* 16-bit forms: flag-setting ops on low registers with rd == rn and no shift. */
    static const int dp16[16] = {0, 14, 12, -1, 1, -1, -1, -1, -1, -1, 5, 6, -1, -1, -1, -1};
    if (narrow && s && in->count == 3 && rd < 8 && rm < 8 && rd == rn && dp16[op] >= 0) {
      asm_emit16(out, 0x4000 | (unsigned)dp16[op] << 6 | rm << 3 | rd);
      return true;
    }
    t32_emit32(out, t32_dpr(op, s, rn, rd, rm, type, amount));
    return true;
  }
  case T_ALU3: {
    unsigned rd = t32_r(&o[0], v), rn = t32_r(&o[1], v);
    bool add = op == 8;
    if (e->opcode == 1) { /* register */
      unsigned rm = t32_r(&o[2], v);
      if (narrow && s && rd < 8 && rn < 8 && rm < 8) {
        asm_emit16(out, (add ? 0x1800u : 0x1a00u) | rm << 6 | rn << 3 | rd);
        return true;
      }
      if (narrow && !s && add && rd == rn && rd != 13 && rm != 13) {
        asm_emit16(out, 0x4400 | (rd >> 3) << 7 | rm << 3 | (rd & 7));
        return true;
      }
      if (narrow && !s && add && rd == rm && rd != 13 && rn != 13) {
        asm_emit16(out, 0x4400 | (rd >> 3) << 7 | rn << 3 | (rd & 7));
        return true;
      }
      t32_emit32(out, t32_dpr(op, s, rn, rd, rm, 0, 0));
      return true;
    }
    uint32_t value = (uint32_t)t32_imm(&o[2], v);
    if (narrow && s && rd < 8 && rn < 8 && value < 8) {
      asm_emit16(out, (add ? 0x1c00u : 0x1e00u) | value << 6 | rn << 3 | rd);
      return true;
    }
    if (narrow && s && rd < 8 && rd == rn && value < 256) {
      asm_emit16(out, (add ? 0x3000u : 0x3800u) | rd << 8 | value);
      return true;
    }
    if (narrow && !s && rn == 13 && rd == 13 && value < 512 && !(value & 3)) {
      asm_emit16(out, (add ? 0xb000u : 0xb080u) | value >> 2);
      return true;
    }
    if (narrow && !s && add && rn == 13 && rd < 8 && value < 1024 && !(value & 3)) {
      asm_emit16(out, 0xa800 | rd << 8 | value >> 2);
      return true;
    }
    int32_t imm12 = t32_modified(value);
    if (imm12 >= 0) {
      t32_emit32(out, t32_dpi(op, s, rn, rd, imm12));
      return true;
    }
    if (!s && value < 4096) { /* addw/subw */
      t32_emit32(out, (add ? 0xf2000000u : 0xf2a00000u) | (value >> 11 & 1) << 26 | rn << 16 | (value >> 8 & 7) << 12 |
                      rd << 8 | (value & 255));
      return true;
    }
    snprintf(error, capacity, "line %u: %s: immediate cannot be encoded", in->line, e->mnemonic);
    return false;
  }
  case T_ADDW: {
    uint32_t value = (uint32_t)t32_imm(&o[2], v);
    if (value >= 4096) {
      snprintf(error, capacity, "line %u: %s takes 0 to 4095", in->line, e->mnemonic);
      return false;
    }
    t32_emit32(out, e->opcode | (value >> 11 & 1) << 26 | t32_r(&o[1], v) << 16 | (value >> 8 & 7) << 12 |
                    t32_r(&o[0], v) << 8 | (value & 255));
    return true;
  }
  case T_ADDSP: { /* add/sub rd, #imm: rd = rd op imm */
    AsmInstruction three = *in;
    three.count = 3;
    three.operands[2] = o[1];
    three.operands[1] = o[0];
    static const AsmEntry add_imm = TE("add", "rri", "wr-", T_ALU3, 0, 8, 0, 0, 0);
    static const AsmEntry sub_imm = TE("sub", "rri", "wr-", T_ALU3, 0, 13, 0, 0, 0);
    three.entry = op == 8 ? &add_imm : &sub_imm;
    return t32_encode_into(&three, v, label, label_known, out, error, capacity, sizing);
  }
  case T_SHIFTI: {
    unsigned rd = t32_r(&o[0], v), rm = t32_r(&o[1], v), amount = (unsigned)t32_imm(&o[2], v);
    unsigned type = e->opcode;
    if (narrow && s && rd < 8 && rm < 8 && type < 3 && amount < 32 && (amount || type == 0)) {
      asm_emit16(out, type << 11 | (amount & 31) << 6 | rm << 3 | rd);
      return true;
    }
    t32_emit32(out, t32_dpr(2, s, 15, rd, rm, type, amount & 31));
    return true;
  }
  case T_SHIFTR: {
    unsigned rd = t32_r(&o[0], v), rn = t32_r(&o[1], v), rm = t32_r(&o[2], v);
    t32_emit32(out, 0xfa00f000u | e->opcode << 21 | rn << 16 | rd << 8 | rm);
    return true;
  }
  case T_CMP: case T_CMN: case T_TST: {
    unsigned rn = t32_r(&o[0], v);
    if (e->opcode == 1) {
      uint32_t value = (uint32_t)t32_imm(&o[1], v);
      if (narrow && e->format == T_CMP && rn < 8 && value < 256) {
        asm_emit16(out, 0x2800 | rn << 8 | value);
        return true;
      }
      int32_t imm12 = t32_modified(value);
      if (imm12 < 0) {
        snprintf(error, capacity, "line %u: %s: immediate cannot be encoded", in->line, e->mnemonic);
        return false;
      }
      t32_emit32(out, t32_dpi(op, true, rn, 15, imm12));
      return true;
    }
    unsigned rm = t32_r(&o[1], v);
    if (narrow && rn < 8 && rm < 8) {
      unsigned code = e->format == T_CMP ? 10 : e->format == T_CMN ? 11 : op == 0 ? 8 : 99;
      if (code != 99) {
        asm_emit16(out, 0x4000 | code << 6 | rm << 3 | rn);
        return true;
      }
    } else if (narrow && e->format == T_CMP) {
      asm_emit16(out, 0x4500 | (rn >> 3) << 7 | rm << 3 | (rn & 7));
      return true;
    }
    t32_emit32(out, t32_dpr(op, true, rn, 15, rm, 0, 0));
    return true;
  }
  case T_MVN: {
    unsigned rd = t32_r(&o[0], v), rm = t32_r(&o[1], v);
    if (narrow && s && rd < 8 && rm < 8) {
      asm_emit16(out, 0x43c0 | rm << 3 | rd);
      return true;
    }
    t32_emit32(out, t32_dpr(3, s, 15, rd, rm, 0, 0));
    return true;
  }
  case T_NEG:
    asm_emit16(out, 0x4240 | t32_r(&o[1], v) << 3 | t32_r(&o[0], v));
    return true;
  case T_MUL:
    t32_emit32(out, e->opcode | t32_r(&o[1], v) << 16 | t32_r(&o[0], v) << 8 | t32_r(&o[2], v));
    return true;
  case T_DIV:
    t32_emit32(out, e->opcode | t32_r(&o[1], v) << 16 | t32_r(&o[0], v) << 8 | t32_r(&o[2], v));
    return true;
  case T_MLA:
    t32_emit32(out, e->opcode | t32_r(&o[1], v) << 16 | t32_r(&o[3], v) << 12 | t32_r(&o[0], v) << 8 | t32_r(&o[2], v));
    return true;
  case T_MULL:
    t32_emit32(out, e->opcode | t32_r(&o[2], v) << 16 | t32_r(&o[0], v) << 12 | t32_r(&o[1], v) << 8 | t32_r(&o[3], v));
    return true;
  case T_EXT: {
    unsigned rd = t32_r(&o[0], v), rm = t32_r(&o[1], v);
    if (narrow && e->opcode && rd < 8 && rm < 8) {
      asm_emit16(out, e->opcode | rm << 3 | rd);
      return true;
    }
    uint32_t w = e->extra | rd << 8 | rm;
    if ((w >> 16) == 0xfa90 || (w >> 16) == 0xfab0) w |= rm << 16; /* rev, clz: rm twice */
    t32_emit32(out, w);
    return true;
  }
  case T_LDST: case T_LDSTPOST: {
    unsigned rt = t32_r(&o[0], v), rn = t32_base(&o[1], v);
    int64_t disp = e->format == T_LDSTPOST ? t32_imm(&o[2], v) : t32_disp(&o[1], v);
    unsigned op16 = e->extra & 0xffffu, scale = (e->extra >> 16) & 0x3u;
    bool load = (e->extra & TL) != 0;
    bool word = e->width == 32 && e->opcode != 0xf990 && e->opcode != 0xf9b0;
    if (e->format == T_LDST && !o[1].writeback) {
      if (narrow && op16 && rt < 8 && rn < 8 && disp >= 0 && !(disp & ((1 << scale) - 1)) && (disp >> scale) < 32) {
        asm_emit16(out, op16 | (unsigned)(disp >> scale) << 6 | rn << 3 | rt);
        return true;
      }
      if (narrow && word && rn == 13 && rt < 8 && disp >= 0 && !(disp & 3) && disp < 1024) {
        asm_emit16(out, (load ? 0x9800u : 0x9000u) | rt << 8 | (unsigned)(disp >> 2));
        return true;
      }
      if (disp >= 0 && disp < 4096) {
        t32_emit32(out, (uint32_t)e->opcode << 16 | rn << 16 | rt << 12 | (uint32_t)disp);
        return true;
      }
    }
    /* T4: imm8 with P U W */
    bool post = e->format == T_LDSTPOST, pre = !post && o[1].writeback;
    unsigned p = post ? 0 : 1, u = disp >= 0 ? 1 : 0, w = (post || pre) ? 1 : 0;
    uint32_t magnitude = (uint32_t)(disp < 0 ? -disp : disp);
    t32_emit32(out, ((uint32_t)e->opcode & ~0x80u) << 16 | rn << 16 | rt << 12 | 1u << 11 | p << 10 | u << 9 | w << 8 |
                    (magnitude & 255));
    return true;
  }
  case T_LDSTREG: {
    unsigned rt = t32_r(&o[0], v), rn = t32_base(&o[1], v), rm = (unsigned)o[1].index;
    unsigned shift = o[1].scale ? o[1].scale - 1u : 0;
    static const struct { uint32_t op32; unsigned op16; } regs[] = {
      {0xf8d0, 0x5800}, {0xf8c0, 0x5000}, {0xf890, 0x5c00}, {0xf880, 0x5400}, {0xf8b0, 0x5a00}, {0xf8a0, 0x5200},
      {0xf990, 0x5600}, {0xf9b0, 0x5e00}};
    unsigned op16 = 0;
    for (size_t i = 0; i < sizeof(regs) / sizeof(*regs); ++i)
      if (regs[i].op32 == e->opcode) op16 = regs[i].op16;
    if (narrow && op16 && !shift && rt < 8 && rn < 8 && rm < 8) {
      asm_emit16(out, op16 | rm << 6 | rn << 3 | rt);
      return true;
    }
    t32_emit32(out, ((uint32_t)e->opcode & ~0x80u) << 16 | rn << 16 | rt << 12 | shift << 4 | rm);
    return true;
  }
  case T_LDRD: {
    unsigned rt = t32_r(&o[0], v), rt2 = t32_r(&o[1], v), rn = t32_base(&o[2], v);
    int64_t disp = t32_disp(&o[2], v);
    unsigned u = disp >= 0 ? 1 : 0;
    uint32_t magnitude = (uint32_t)(disp < 0 ? -disp : disp) >> 2;
    t32_emit32(out, ((uint32_t)e->opcode & ~0x80u) << 16 | u << 23 | rn << 16 | rt << 12 | rt2 << 8 | (magnitude & 255));
    return true;
  }
  case T_LDREX:
    t32_emit32(out, e->opcode | t32_base(&o[1], v) << 16 | t32_r(&o[0], v) << 12);
    return true;
  case T_STREX:
    if (e->width == 32) t32_emit32(out, e->opcode | t32_base(&o[2], v) << 16 | t32_r(&o[1], v) << 12 | t32_r(&o[0], v) << 8);
    else t32_emit32(out, e->opcode | t32_base(&o[2], v) << 16 | t32_r(&o[1], v) << 12 | t32_r(&o[0], v));
    return true;
  case T_BARRIER:
    t32_emit32(out, e->opcode | (uint32_t)o[0].imm);
    return true;
  case T_MRS:
    t32_emit32(out, e->opcode | t32_r(&o[0], v) << 8 | (uint32_t)o[1].imm);
    return true;
  case T_MSR:
    t32_emit32(out, e->opcode | t32_r(&o[1], v) << 16 | (uint32_t)o[0].imm);
    return true;
  case T_SVC:
    asm_emit16(out, e->opcode | ((unsigned)t32_imm(&o[0], v) & 255));
    return true;
  case T_BX:
    asm_emit16(out, e->opcode | t32_r(&o[0], v) << 3);
    return true;
  case T_CBZ: {
    if (!label_known || label < 4 || label > 130 || (label & 1)) {
      snprintf(error, capacity, "line %u: %s needs a label 4 to 130 bytes ahead", in->line, e->mnemonic);
      return false;
    }
    unsigned offset = (unsigned)(label - 4) >> 1;
    asm_emit16(out, e->opcode | (offset >> 5) << 9 | (offset & 31) << 3 | t32_r(&o[0], v));
    return true;
  }
  case T_PUSH: {
    uint32_t list = (uint32_t)o[0].imm;
    bool push = e->opcode == 0xb400;
    uint32_t extra = push ? 1u << 14 : 1u << 15;
    if (narrow && !(list & ~(0xffu | extra))) {
      asm_emit16(out, e->opcode | ((list & extra) ? 1u << 8 : 0) | (list & 0xff));
      return true;
    }
    if (narrow && __builtin_popcount(list) == 1) { /* str/ldr with writeback */
      unsigned r = (unsigned)__builtin_ctz(list);
      t32_emit32(out, push ? (0xf84d0d04u | r << 12) : (0xf85d0b04u | r << 12));
      return true;
    }
    t32_emit32(out, e->extra | list);
    return true;
  }
  case T_B: case T_BCOND: {
    if (!label_known) {
      snprintf(error, capacity, "line %u: %s needs a label in the block", in->line, e->mnemonic);
      return false;
    }
    int64_t offset = label - 4;
    bool cond = e->format == T_BCOND;
    if (narrow && (cond ? offset >= -256 && offset <= 254 : offset >= -2048 && offset <= 2046)) {
      if (cond) asm_emit16(out, 0xd000 | e->opcode << 8 | ((uint32_t)(offset >> 1) & 255));
      else asm_emit16(out, 0xe000 | ((uint32_t)(offset >> 1) & 0x7ff));
      return true;
    }
    uint32_t u = (uint32_t)offset;
    unsigned sign = (u >> 31) & 1;
    if (cond) {
      unsigned j1 = (u >> 18) & 1, j2 = (u >> 19) & 1;
      t32_emit32(out, 0xf0008000u | sign << 26 | e->opcode << 22 | ((u >> 12) & 63) << 16 | j1 << 13 | j2 << 11 |
                      ((u >> 1) & 0x7ff));
    } else {
      unsigned i1 = (u >> 23) & 1, i2 = (u >> 22) & 1, j1 = (~(i1 ^ sign)) & 1, j2 = (~(i2 ^ sign)) & 1;
      t32_emit32(out, 0xf0009000u | sign << 26 | ((u >> 12) & 0x3ff) << 16 | j1 << 13 | j2 << 11 | ((u >> 1) & 0x7ff));
    }
    return true;
  }
  case T_BL: {
    const AsmOperand *target = &o[0];
    if (target->kind != ASM_OPERAND_LABEL) {
      /* A symbol: the relocation (REL) takes the addend from the
         instruction, the target minus the PC bias. */
      const char *symbol = target->kind == ASM_OPERAND_HOLE ? v[target->hole].symbol : target->symbol;
      if (!sizing && !asm_fixup(out, (uint32_t)out->count, e->opcode == 0xf000d000u ? ASM_RELOC_ARM_THM_CALL : ASM_RELOC_ARM_THM_JUMP24,
                            symbol, target->addend))
        return false;
      label = target->addend;
      label_known = true;
    }
    {
      if (!label_known) {
        snprintf(error, capacity, "line %u: bl needs a label in the block", in->line);
        return false;
      }
      uint32_t u = (uint32_t)(label - 4);
      unsigned sign = (u >> 31) & 1, i1 = (u >> 23) & 1, i2 = (u >> 22) & 1;
      unsigned j1 = (~(i1 ^ sign)) & 1, j2 = (~(i2 ^ sign)) & 1;
      t32_emit32(out, e->opcode | sign << 26 | ((u >> 12) & 0x3ff) << 16 | j1 << 13 | j2 << 11 | ((u >> 1) & 0x7ff));
      return true;
    }
  }
  default:
    snprintf(error, capacity, "line %u: %s cannot be encoded", in->line, e->mnemonic);
    return false;
  }
}
static bool t32_encode(const AsmInstruction *in, const AsmHoleValue *v, int64_t label, bool label_known, AsmOutput *out,
                       char *error, size_t capacity) {
  return t32_encode_into(in, v, label, label_known, out, error, capacity, false);
}
static size_t t32_size(const AsmInstruction *in, const AsmHoleValue *v, int64_t distance, bool known) {
  (void)known;
  if (in->entry->format == T_B || in->entry->format == T_BCOND) {
    int64_t offset = distance - 4;
    if (distance == 0) return in->wide ? 4 : 2;
    bool cond = in->entry->format == T_BCOND;
    if (in->wide) return 4;
    return (cond ? offset >= -256 && offset <= 254 : offset >= -2048 && offset <= 2046) ? 2 : 4;
  }
  if (in->entry->format == T_CBZ) return 2;
  unsigned char buf[16];
  AsmOutput scratch = {.bytes = buf, .capacity = sizeof(buf), .borrowed = true};
  char error[64];
  t32_encode_into(in, v, 4, true, &scratch, error, sizeof(error), true);
  size_t n = scratch.count;
  asm_output_free(&scratch);
  return n ? n : 4;
}

/* Decoding: the forms the encoder writes. */
size_t asm_t32_disassemble(const unsigned char *bytes, size_t size, uint64_t address, char *text, size_t capacity) {
  if (size < 2) return 0;
  unsigned h = (unsigned)bytes[0] | (unsigned)bytes[1] << 8;
#define N(r) asm_t32_names[(r) & 15]
  bool wide = (h & 0xe000) == 0xe000 && (h & 0x1800);
  if (!wide) {
    unsigned rd = h & 7, rm = (h >> 3) & 7;
    if ((h & 0xff00) == 0x4600) { snprintf(text, capacity, "mov %s, %s", N((h >> 4 & 8) | rd), N((h >> 3) & 15)); return 2; }
    if ((h & 0xf800) == 0x2000) { snprintf(text, capacity, "movs %s, #%u", N(h >> 8 & 7), h & 255); return 2; }
    if ((h & 0xffc0) == 0x0000) { snprintf(text, capacity, "movs %s, %s", N(rd), N(rm)); return 2; }
    if ((h & 0xe000) == 0x0000 && (h & 0x1800) != 0x1800) {
      static const char *const ops[3] = {"lsls", "lsrs", "asrs"};
      snprintf(text, capacity, "%s %s, %s, #%u", ops[h >> 11 & 3], N(rd), N(rm), (h >> 6) & 31);
      return 2;
    }
    if ((h & 0xfc00) == 0x1800) {
      snprintf(text, capacity, "%s %s, %s, %s", (h & 0x200) ? "subs" : "adds", N(rd), N(rm), N(h >> 6 & 7));
      return 2;
    }
    if ((h & 0xfc00) == 0x1c00) {
      snprintf(text, capacity, "%s %s, %s, #%u", (h & 0x200) ? "subs" : "adds", N(rd), N(rm), (h >> 6) & 7);
      return 2;
    }
    if ((h & 0xf000) == 0x3000) {
      snprintf(text, capacity, "%s %s, %s, #%u", (h & 0x800) ? "subs" : "adds", N(h >> 8 & 7), N(h >> 8 & 7), h & 255);
      return 2;
    }
    if ((h & 0xf800) == 0x2800) { snprintf(text, capacity, "cmp %s, #%u", N(h >> 8 & 7), h & 255); return 2; }
    if ((h & 0xfc00) == 0x4000) {
      static const char *const ops[16] = {"ands", "eors", NULL, NULL, NULL, "adcs", "sbcs", NULL, "tst", "negs", "cmp",
                                          "cmn", "orrs", NULL, "bics", "mvns"};
      const char *m = ops[h >> 6 & 15];
      if (!m) return 0;
      if ((h >> 6 & 15) >= 8 && (h >> 6 & 15) <= 11) snprintf(text, capacity, "%s %s, %s", m, N(rd), N(rm));
      else if ((h >> 6 & 15) == 15) snprintf(text, capacity, "%s %s, %s", m, N(rd), N(rm));
      else snprintf(text, capacity, "%s %s, %s, %s", m, N(rd), N(rd), N(rm));
      return 2;
    }
    if ((h & 0xff00) == 0x4400) {
      unsigned d = (h >> 4 & 8) | rd;
      snprintf(text, capacity, "add %s, %s, %s", N(d), N(d), N((h >> 3) & 15));
      return 2;
    }
    if ((h & 0xff00) == 0x4500) { snprintf(text, capacity, "cmp %s, %s", N((h >> 4 & 8) | rd), N((h >> 3) & 15)); return 2; }
    if ((h & 0xff87) == 0x4700) { snprintf(text, capacity, "bx %s", N(h >> 3 & 15)); return 2; }
    if ((h & 0xff87) == 0x4780) { snprintf(text, capacity, "blx %s", N(h >> 3 & 15)); return 2; }
    static const struct { unsigned op; const char *m; unsigned scale; } imm16[] = {
      {0x6800, "ldr", 2}, {0x6000, "str", 2}, {0x7800, "ldrb", 0}, {0x7000, "strb", 0}, {0x8800, "ldrh", 1},
      {0x8000, "strh", 1}};
    for (size_t i = 0; i < sizeof(imm16) / sizeof(*imm16); ++i)
      if ((h & 0xf800) == imm16[i].op) {
        snprintf(text, capacity, "%s %s, [%s, #%u]", imm16[i].m, N(rd), N(rm), ((h >> 6) & 31) << imm16[i].scale);
        return 2;
      }
    static const struct { unsigned op; const char *m; } reg16[] = {
      {0x5800, "ldr"}, {0x5000, "str"}, {0x5c00, "ldrb"}, {0x5400, "strb"}, {0x5a00, "ldrh"}, {0x5200, "strh"},
      {0x5600, "ldrsb"}, {0x5e00, "ldrsh"}};
    for (size_t i = 0; i < sizeof(reg16) / sizeof(*reg16); ++i)
      if ((h & 0xfe00) == reg16[i].op) {
        snprintf(text, capacity, "%s %s, [%s, %s]", reg16[i].m, N(rd), N(rm), N(h >> 6 & 7));
        return 2;
      }
    if ((h & 0xf000) == 0x9000) {
      snprintf(text, capacity, "%s %s, [sp, #%u]", (h & 0x800) ? "ldr" : "str", N(h >> 8 & 7), (h & 255) * 4);
      return 2;
    }
    if ((h & 0xff80) == 0xb000) { snprintf(text, capacity, "add sp, sp, #%u", (h & 127) * 4); return 2; }
    if ((h & 0xff80) == 0xb080) { snprintf(text, capacity, "sub sp, sp, #%u", (h & 127) * 4); return 2; }
    if ((h & 0xf800) == 0xa800) { snprintf(text, capacity, "add %s, sp, #%u", N(h >> 8 & 7), (h & 255) * 4); return 2; }
    static const struct { unsigned op; const char *m; } ext16[] = {
      {0xb2c0, "uxtb"}, {0xb280, "uxth"}, {0xb240, "sxtb"}, {0xb200, "sxth"}, {0xba00, "rev"}};
    for (size_t i = 0; i < sizeof(ext16) / sizeof(*ext16); ++i)
      if ((h & 0xffc0) == ext16[i].op) {
        snprintf(text, capacity, "%s %s, %s", ext16[i].m, N(rd), N(rm));
        return 2;
      }
    if ((h & 0xf500) == 0xb100) {
      unsigned offset = ((h >> 9 & 1) << 5 | (h >> 3 & 31)) * 2 + 4;
      snprintf(text, capacity, "%s %s, 0x%llx", (h & 0x800) ? "cbnz" : "cbz", N(rd), (unsigned long long)(address + offset));
      return 2;
    }
    if ((h & 0xfe00) == 0xb400 || (h & 0xfe00) == 0xbc00) {
      bool push = (h & 0xfe00) == 0xb400;
      char list[96] = "";
      size_t used = 0;
      for (unsigned r = 0; r < 8; ++r)
        if (h >> r & 1) used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%s", used ? ", " : "", N(r));
      if (h & 0x100) snprintf(list + used, sizeof(list) - used, "%s%s", used ? ", " : "", push ? "lr" : "pc");
      snprintf(text, capacity, "%s {%s}", push ? "push" : "pop", list);
      return 2;
    }
    if ((h & 0xff00) == 0xdf00) { snprintf(text, capacity, "svc #%u", h & 255); return 2; }
    if ((h & 0xff00) == 0xbe00) { snprintf(text, capacity, "bkpt #%u", h & 255); return 2; }
    if ((h & 0xf000) == 0xd000 && (h & 0x0e00) != 0x0e00) {
      static const char *const conds[14] = {"eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le"};
      int64_t offset = (int64_t)(int8_t)(h & 255) * 2 + 4;
      snprintf(text, capacity, "b%s 0x%llx", conds[h >> 8 & 15], (unsigned long long)(address + (uint64_t)offset));
      return 2;
    }
    if ((h & 0xf800) == 0xe000) {
      int64_t offset = (int64_t)((int32_t)((h & 0x7ff) << 21) >> 20) + 4;
      snprintf(text, capacity, "b 0x%llx", (unsigned long long)(address + (uint64_t)offset));
      return 2;
    }
    static const struct { unsigned op; const char *m; } fixed16[] = {
      {0xbf00, "nop"}, {0xbf10, "yield"}, {0xbf20, "wfe"}, {0xbf30, "wfi"}, {0xbf40, "sev"}, {0xb672, "cpsid i"},
      {0xb662, "cpsie i"}, {0xb671, "cpsid f"}, {0xb661, "cpsie f"}, {0xb673, "cpsid if"}, {0xb663, "cpsie if"}};
    for (size_t i = 0; i < sizeof(fixed16) / sizeof(*fixed16); ++i)
      if (h == fixed16[i].op) { snprintf(text, capacity, "%s", fixed16[i].m); return 2; }
    return 0;
  }
  if (size < 4) return 0;
  uint32_t w = (uint32_t)h << 16 | (uint32_t)bytes[2] | (uint32_t)bytes[3] << 8;
  unsigned rn = (w >> 16) & 15, rd = (w >> 8) & 15, rt = (w >> 12) & 15, rm = w & 15;
  static const char *const dp[16] = {"and", "bic", "orr", "orn", "eor", NULL, NULL, NULL, "add", NULL, "adc", "sbc", NULL,
                                     "sub", "rsb", NULL};
  /* data processing, modified immediate */
  if ((w & 0xfa008000u) == 0xf0000000u) {
    unsigned op = (w >> 21) & 15, s = (w >> 20) & 1;
    unsigned imm12 = (w >> 26 & 1) << 11 | (w >> 12 & 7) << 8 | (w & 255);
    uint32_t value;
    if ((imm12 >> 10) == 0) {
      unsigned b8 = imm12 & 255, kind = imm12 >> 8 & 3;
      value = kind == 0 ? b8 : kind == 1 ? (b8 | b8 << 16) : kind == 2 ? (b8 << 8 | b8 << 24) : (b8 * 0x01010101u);
    } else {
      uint32_t unrotated = 0x80 | (imm12 & 0x7f);
      unsigned rotate = imm12 >> 7;
      value = unrotated >> rotate | unrotated << (32 - rotate);
    }
    if (rd == 15 && s && (op == 0 || op == 4 || op == 8 || op == 13)) {
      static const char *const tests[16] = {"tst", NULL, NULL, NULL, "teq", NULL, NULL, NULL, "cmn", NULL, NULL, NULL,
                                            NULL, "cmp"};
      snprintf(text, capacity, "%s %s, #%u", tests[op], N(rn), value);
      return 4;
    }
    if (rn == 15 && (op == 2 || op == 3)) {
      snprintf(text, capacity, "%s%s %s, #%u", op == 2 ? "mov" : "mvn", s ? "s" : "", N(rd), value);
      return 4;
    }
    if (!dp[op]) return 0;
    snprintf(text, capacity, "%s%s %s, %s, #%u", dp[op], s ? "s" : "", N(rd), N(rn), value);
    return 4;
  }
  if ((w & 0xfbf08000u) == 0xf2400000u || (w & 0xfbf08000u) == 0xf2c00000u) {
    unsigned imm = (w >> 16 & 15) << 12 | (w >> 26 & 1) << 11 | (w >> 12 & 7) << 8 | (w & 255);
    snprintf(text, capacity, "%s %s, #%u", (w & 0x00800000u) ? "movt" : "movw", N(rd), imm);
    return 4;
  }
  if ((w & 0xfbf08000u) == 0xf2000000u || (w & 0xfbf08000u) == 0xf2a00000u) {
    unsigned imm = (w >> 26 & 1) << 11 | (w >> 12 & 7) << 8 | (w & 255);
    snprintf(text, capacity, "%s %s, %s, #%u", (w & 0x00a00000u) == 0x00a00000u ? "subw" : "addw", N(rd), N(rn), imm);
    return 4;
  }
  /* data processing, shifted register */
  if ((w & 0xfe000000u) == 0xea000000u && !(w & 0x8000)) {
    unsigned op = (w >> 21) & 15, s = (w >> 20) & 1, type = (w >> 4) & 3, amount = (w >> 12 & 7) << 2 | (w >> 6 & 3);
    char shift[24] = "";
    static const char *const types[4] = {"lsl", "lsr", "asr", "ror"};
    if (amount) snprintf(shift, sizeof(shift), ", %s #%u", types[type], amount);
    if (rn == 15 && op == 2) {
      if (amount) snprintf(text, capacity, "%s%s %s, %s, #%u", types[type], s ? "s" : "", N(rd), N(rm), amount);
      else snprintf(text, capacity, "mov%s.w %s, %s", s ? "s" : "", N(rd), N(rm));
      return 4;
    }
    if (rn == 15 && op == 3) { snprintf(text, capacity, "mvn%s %s, %s", s ? "s" : "", N(rd), N(rm)); return 4; }
    if (rd == 15 && s && (op == 0 || op == 4 || op == 8 || op == 13)) {
      static const char *const tests[16] = {"tst", NULL, NULL, NULL, "teq", NULL, NULL, NULL, "cmn", NULL, NULL, NULL,
                                            NULL, "cmp"};
      snprintf(text, capacity, "%s.w %s, %s%s", tests[op], N(rn), N(rm), shift);
      return 4;
    }
    if (!dp[op]) return 0;
    snprintf(text, capacity, "%s%s.w %s, %s, %s%s", dp[op], s ? "s" : "", N(rd), N(rn), N(rm), shift);
    return 4;
  }
  if ((w & 0xff80f0f0u) == 0xfa00f000u) {
    static const char *const types[4] = {"lsl", "lsr", "asr", "ror"};
    snprintf(text, capacity, "%s.w %s, %s, %s", types[w >> 21 & 3], N(rd), N(rn), N(rm));
    return 4;
  }
  if ((w & 0xfff0f0f0u) == 0xfb00f000u) { snprintf(text, capacity, "mul %s, %s, %s", N(rd), N(rn), N(rm)); return 4; }
  if ((w & 0xfff000f0u) == 0xfb000000u) { snprintf(text, capacity, "mla %s, %s, %s, %s", N(rd), N(rn), N(rm), N(rt)); return 4; }
  if ((w & 0xfff000f0u) == 0xfb000010u) { snprintf(text, capacity, "mls %s, %s, %s, %s", N(rd), N(rn), N(rm), N(rt)); return 4; }
  if ((w & 0xfff0f0f0u) == 0xfbb0f0f0u) { snprintf(text, capacity, "udiv %s, %s, %s", N(rd), N(rn), N(rm)); return 4; }
  if ((w & 0xfff0f0f0u) == 0xfb90f0f0u) { snprintf(text, capacity, "sdiv %s, %s, %s", N(rd), N(rn), N(rm)); return 4; }
  if ((w & 0xfff000f0u) == 0xfba00000u) { snprintf(text, capacity, "umull %s, %s, %s, %s", N(rt), N(rd), N(rn), N(rm)); return 4; }
  if ((w & 0xfff000f0u) == 0xfb800000u) { snprintf(text, capacity, "smull %s, %s, %s, %s", N(rt), N(rd), N(rn), N(rm)); return 4; }
  if ((w & 0xfff000f0u) == 0xfbe00000u) { snprintf(text, capacity, "umlal %s, %s, %s, %s", N(rt), N(rd), N(rn), N(rm)); return 4; }
  static const struct { uint32_t op; const char *m; } ext32[] = {
    {0xfa5ff080u, "uxtb.w"}, {0xfa1ff080u, "uxth.w"}, {0xfa4ff080u, "sxtb.w"}, {0xfa0ff080u, "sxth.w"}};
  for (size_t i = 0; i < sizeof(ext32) / sizeof(*ext32); ++i)
    if ((w & 0xfffff0f0u) == ext32[i].op) { snprintf(text, capacity, "%s %s, %s", ext32[i].m, N(rd), N(rm)); return 4; }
  if ((w & 0xfff0f0f0u) == 0xfa90f080u && rn == rm) { snprintf(text, capacity, "rev.w %s, %s", N(rd), N(rm)); return 4; }
  if ((w & 0xfff0f0f0u) == 0xfab0f080u && rn == rm) { snprintf(text, capacity, "clz %s, %s", N(rd), N(rm)); return 4; }
  /* loads and stores */
  static const struct { unsigned op; const char *m; } ld32[] = {
    {0xf8d0, "ldr"}, {0xf8c0, "str"}, {0xf890, "ldrb"}, {0xf880, "strb"}, {0xf8b0, "ldrh"}, {0xf8a0, "strh"},
    {0xf990, "ldrsb"}, {0xf9b0, "ldrsh"}};
  for (size_t i = 0; i < sizeof(ld32) / sizeof(*ld32); ++i) {
    if ((h & 0xfff0) == ld32[i].op) {
      snprintf(text, capacity, "%s.w %s, [%s, #%u]", ld32[i].m, N(rt), N(rn), w & 0xfff);
      return 4;
    }
    if ((h & 0xfff0) == (ld32[i].op & ~0x80u)) {
      if (w & 0x800) {
        unsigned p = w >> 10 & 1, u = w >> 9 & 1, wb = w >> 8 & 1;
        long long imm = u ? (long long)(w & 255) : -(long long)(w & 255);
        if (!p && wb) snprintf(text, capacity, "%s %s, [%s], #%lld", ld32[i].m, N(rt), N(rn), imm);
        else if (p && wb) snprintf(text, capacity, "%s %s, [%s, #%lld]!", ld32[i].m, N(rt), N(rn), imm);
        else if (p && !u) snprintf(text, capacity, "%s %s, [%s, #%lld]", ld32[i].m, N(rt), N(rn), imm);
        else return 0;
        return 4;
      }
      if ((w & 0xfc0) == 0) {
        unsigned shift = (w >> 4) & 3;
        if (shift) snprintf(text, capacity, "%s.w %s, [%s, %s, lsl #%u]", ld32[i].m, N(rt), N(rn), N(rm), shift);
        else snprintf(text, capacity, "%s.w %s, [%s, %s]", ld32[i].m, N(rt), N(rn), N(rm));
        return 4;
      }
      return 0;
    }
  }
  if ((h & 0xff70) == 0xe950 || (h & 0xff70) == 0xe940) {
    unsigned u = h >> 7 & 1;
    long long imm = (long long)(w & 255) * 4 * (u ? 1 : -1);
    snprintf(text, capacity, "%s %s, %s, [%s, #%lld]", (h & 0x10) ? "ldrd" : "strd", N(rt), N(rd), N(rn), imm);
    return 4;
  }
  if ((w & 0xfff00fffu) == 0xe8500f00u) { snprintf(text, capacity, "ldrex %s, [%s]", N(rt), N(rn)); return 4; }
  if ((w & 0xfff00fffu) == 0xe8d00f4fu) { snprintf(text, capacity, "ldrexb %s, [%s]", N(rt), N(rn)); return 4; }
  if ((w & 0xfff00fffu) == 0xe8d00f5fu) { snprintf(text, capacity, "ldrexh %s, [%s]", N(rt), N(rn)); return 4; }
  if ((w & 0xfff000ffu) == 0xe8400000u) { snprintf(text, capacity, "strex %s, %s, [%s]", N(rd), N(rt), N(rn)); return 4; }
  if ((w & 0xfff00ff0u) == 0xe8c00f40u) { snprintf(text, capacity, "strexb %s, %s, [%s]", N(rm), N(rt), N(rn)); return 4; }
  if ((w & 0xfff00ff0u) == 0xe8c00f50u) { snprintf(text, capacity, "strexh %s, %s, [%s]", N(rm), N(rt), N(rn)); return 4; }
  if (w == 0xf3bf8f2fu) { snprintf(text, capacity, "clrex"); return 4; }
  if ((w & 0xfffffff0u) == 0xf3bf8f50u || (w & 0xfffffff0u) == 0xf3bf8f40u || (w & 0xfffffff0u) == 0xf3bf8f60u) {
    const char *m = (w & 0xf0) == 0x50 ? "dmb" : (w & 0xf0) == 0x40 ? "dsb" : "isb";
    const char *option = NULL;
    for (size_t i = 0; i < sizeof(t32_barriers) / sizeof(*t32_barriers); ++i)
      if (t32_barriers[i].value == (w & 15)) option = t32_barriers[i].name;
    if (!option) return 0;
    snprintf(text, capacity, "%s %s", m, option);
    return 4;
  }
  if ((w & 0xfffff000u) == 0xf3ef8000u) {
    for (size_t i = 0; i < sizeof(t32_special) / sizeof(*t32_special); ++i)
      if (t32_special[i].sysm == (w & 255)) { snprintf(text, capacity, "mrs %s, %s", N(rd), t32_special[i].name); return 4; }
    return 0;
  }
  if ((w & 0xfff0ff00u) == 0xf3808800u) {
    for (size_t i = 0; i < sizeof(t32_special) / sizeof(*t32_special); ++i)
      if (t32_special[i].sysm == (w & 255)) { snprintf(text, capacity, "msr %s, %s", t32_special[i].name, N(rn)); return 4; }
    return 0;
  }
  if ((w & 0xffff0000u) == 0xe92d0000u || (w & 0xffff0000u) == 0xe8bd0000u) {
    bool push = (w >> 16) == 0xe92d;
    char list[128] = "";
    size_t used = 0;
    for (unsigned r = 0; r < 16; ++r)
      if (w >> r & 1) used += (size_t)snprintf(list + used, sizeof(list) - used, "%s%s", used ? ", " : "", N(r));
    snprintf(text, capacity, "%s.w {%s}", push ? "push" : "pop", list);
    return 4;
  }
  if ((w & 0xffff0fffu) == 0xf84d0d04u) { snprintf(text, capacity, "push.w {%s}", N(rt)); return 4; }
  if ((w & 0xffff0fffu) == 0xf85d0b04u) { snprintf(text, capacity, "pop.w {%s}", N(rt)); return 4; }
  if ((w & 0xf800d000u) == 0xf000d000u || (w & 0xf800d000u) == 0xf0009000u) {
    unsigned sign = w >> 26 & 1, j1 = w >> 13 & 1, j2 = w >> 11 & 1;
    unsigned i1 = ~(j1 ^ sign) & 1, i2 = ~(j2 ^ sign) & 1;
    uint32_t u = sign << 24 | i1 << 23 | i2 << 22 | (w >> 16 & 0x3ff) << 12 | (w & 0x7ff) << 1;
    int64_t offset = (int64_t)((int32_t)(u << 7) >> 7) + 4;
    snprintf(text, capacity, "%s 0x%llx", (w & 0x4000) ? "bl" : "b.w", (unsigned long long)(address + (uint64_t)offset));
    return 4;
  }
  if ((w & 0xf800d000u) == 0xf0008000u && (w >> 22 & 15) < 14) {
    static const char *const conds[14] = {"eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le"};
    unsigned sign = w >> 26 & 1, j1 = w >> 13 & 1, j2 = w >> 11 & 1;
    uint32_t u = sign << 20 | j2 << 19 | j1 << 18 | (w >> 16 & 63) << 12 | (w & 0x7ff) << 1;
    int64_t offset = (int64_t)((int32_t)(u << 11) >> 11) + 4;
    snprintf(text, capacity, "b%s.w 0x%llx", conds[w >> 22 & 15], (unsigned long long)(address + (uint64_t)offset));
    return 4;
  }
#undef N
  return 0;
}
const ArchOps asm_t32_ops = {t32_operand, t32_match, t32_size, t32_encode, t32_table,
                                sizeof(t32_table) / sizeof(*t32_table), '@', 13};
