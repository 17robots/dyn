#include "asm_internal.h"

/* AArch64: the integer instructions the backends emit, loads and stores
   (unsigned offset, unscaled, pre/post-index, register offset, pairs),
   exclusive and acquire/release accesses, barriers, system registers,
   exception and hint instructions. Pattern letters:
     X W   64-bit / 32-bit register or zero register (xzr, wzr)
     P Q   64-bit / 32-bit register or stack pointer (sp, wsp)
     i     12-bit unsigned immediate      h  16-bit immediate   H  "lsl #0/16/32/48"
     n     logical (bitmask) immediate    l  shift amount       k  16-bit exception immediate
     c     condition code                 b  label              B  symbol (bl/b)
     m     [Xn|sp, #offset] (scaled or unscaled)                M  [Xn|sp]
     p     [Xn|sp, #offset]! (pre-index)  I  post-index immediate after M
     r     [Xn|sp, Xm{, lsl #s}]          a  label or symbol (adr/adrp)
     S     system register                D  barrier option     F  PSTATE field
     T     test bit number                Y  a tlbi, ic, dc or at operation (a64_sysops) */
enum {
  A_ADDI, A_ADDR, A_LOGR, A_LOGI, A_MOVW, A_DP2, A_DP3, A_MUL, A_MULH, A_BFM, A_SHIFTI, A_EXTEND, A_CSEL, A_CSET,
  A_B, A_BCOND, A_CBZ, A_TBZ, A_BR, A_RET0, A_LDST, A_LDSTREG, A_LDSTPRE, A_LDSTPOST, A_LDP, A_LDPPRE, A_LDPPOST,
  A_EXCL_LOAD, A_EXCL_STORE, A_ACQ, A_BARRIER, A_ISB, A_MRS, A_MSR, A_MSRI, A_FIXED, A_EXC, A_ADR, A_MOVR,
  A_MOVSP, A_CMPI, A_CMPR, A_TSTR, A_NEG, A_MVN, A_MOVI, A_TSTI, A_SYS,
  A_SIMD3, A_SIMD2, A_SIMD3_FIXED, A_SIMD2_FIXED
};
/* A_SIMD extra flags: 1 = float (.4s/.2d), 2 = int no-.2d (mul). */
enum { A64_ARR_16B = 1, A64_ARR_8H = 2, A64_ARR_4S = 3, A64_ARR_2D = 4, A64_ARR_1Q = 5, A64_ARR_1D = 6 };
#define A64(m, p, a, fmt, op, mem, flow, w) {m, p, a, fmt, op, 0, mem, flow, 0, 0, w, false}
#define A64X(m, p, a, fmt, op, ex, mem, flow, w) {m, p, a, fmt, op, ex, mem, flow, 0, 0, w, false}
/* An entry that also writes fixed registers (a bit per register). */
#define A64F(m, p, a, fmt, op, mem, flow, w, wr) {m, p, a, fmt, op, 0, mem, flow, 0, wr, w, false}
/* A pair of entries, 64-bit then 32-bit (sf = bit 31). */
#define A64W(m, p64, p32, a, fmt, op, mem, flow) A64(m, p64, a, fmt, (op) | 0x80000000u, mem, flow, 64), \
  A64(m, p32, a, fmt, op, mem, flow, 32)
#define A64LD(m, p, a, op, mem, w, scale) A64X(m, p, a, A_LDST, op, scale, mem, 0, w), \
  A64X(m, p "I", a "-", A_LDSTPOST, op, scale, mem, 0, w)
#define A64LDALL(m, p, a, op, mem, w, scale) A64LD(m, p "m", a "r", op, mem, w, scale), \
  A64X(m, p "p", a "r", A_LDSTPRE, op, scale, mem, 0, w), A64X(m, p "r", a "r", A_LDSTREG, op, scale, mem, 0, w)

static const AsmEntry a64_table[] = {
  A64W("add", "PPi", "QQi", "wr-", A_ADDI, 0x11000000u, 0, 0),
  A64W("add", "XXX", "WWW", "wrr", A_ADDR, 0x0b000000u, 0, 0),
  A64W("adds", "XPi", "WQi", "wr-", A_ADDI, 0x31000000u, 0, 0),
  A64W("adds", "XXX", "WWW", "wrr", A_ADDR, 0x2b000000u, 0, 0),
  A64W("sub", "PPi", "QQi", "wr-", A_ADDI, 0x51000000u, 0, 0),
  A64W("sub", "XXX", "WWW", "wrr", A_ADDR, 0x4b000000u, 0, 0),
  A64W("subs", "XPi", "WQi", "wr-", A_ADDI, 0x71000000u, 0, 0),
  A64W("subs", "XXX", "WWW", "wrr", A_ADDR, 0x6b000000u, 0, 0),
  A64W("cmp", "Pi", "Qi", "r-", A_CMPI, 0x7100001fu, 0, 0),
  A64W("cmp", "XX", "WW", "rr", A_CMPR, 0x6b00001fu, 0, 0),
  A64W("cmn", "Pi", "Qi", "r-", A_CMPI, 0x3100001fu, 0, 0),
  A64W("cmn", "XX", "WW", "rr", A_CMPR, 0x2b00001fu, 0, 0),
  A64W("neg", "XX", "WW", "wr", A_NEG, 0x4b0003e0u, 0, 0),
  A64W("and", "XXX", "WWW", "wrr", A_LOGR, 0x0a000000u, 0, 0),
  A64W("orr", "XXX", "WWW", "wrr", A_LOGR, 0x2a000000u, 0, 0),
  A64W("eor", "XXX", "WWW", "wrr", A_LOGR, 0x4a000000u, 0, 0),
  A64W("ands", "XXX", "WWW", "wrr", A_LOGR, 0x6a000000u, 0, 0),
  A64W("bic", "XXX", "WWW", "wrr", A_LOGR, 0x0a200000u, 0, 0),
  A64W("orn", "XXX", "WWW", "wrr", A_LOGR, 0x2a200000u, 0, 0),
  A64W("tst", "XX", "WW", "rr", A_TSTR, 0x6a00001fu, 0, 0),
  A64W("mvn", "XX", "WW", "wr", A_MVN, 0x2a2003e0u, 0, 0),
  A64W("and", "PXn", "QWn", "wr-", A_LOGI, 0x12000000u, 0, 0),
  A64W("orr", "PXn", "QWn", "wr-", A_LOGI, 0x32000000u, 0, 0),
  A64W("eor", "PXn", "QWn", "wr-", A_LOGI, 0x52000000u, 0, 0),
  A64W("ands", "XXn", "WWn", "wr-", A_LOGI, 0x72000000u, 0, 0),
  A64W("tst", "Xn", "Wn", "r-", A_TSTI, 0x7200001fu, 0, 0),
  A64W("mov", "PP", "QQ", "wr", A_MOVSP, 0x11000000u, 0, 0),
  A64W("mov", "XX", "WW", "wr", A_MOVR, 0x2a0003e0u, 0, 0),
  A64W("mov", "Xh", "Wh", "w-", A_MOVI, 0x52800000u, 0, 0),
  A64W("movz", "Xh", "Wh", "w-", A_MOVW, 0x52800000u, 0, 0),
  A64W("movz", "XhH", "WhH", "w--", A_MOVW, 0x52800000u, 0, 0),
  A64W("movn", "Xh", "Wh", "w-", A_MOVW, 0x12800000u, 0, 0),
  A64W("movn", "XhH", "WhH", "w--", A_MOVW, 0x12800000u, 0, 0),
  A64W("movk", "Xh", "Wh", "x-", A_MOVW, 0x72800000u, 0, 0),
  A64W("movk", "XhH", "WhH", "x--", A_MOVW, 0x72800000u, 0, 0),
  A64W("udiv", "XXX", "WWW", "wrr", A_DP2, 0x1ac00800u, 0, 0),
  A64W("sdiv", "XXX", "WWW", "wrr", A_DP2, 0x1ac00c00u, 0, 0),
  A64W("lsl", "XXX", "WWW", "wrr", A_DP2, 0x1ac02000u, 0, 0),
  A64W("lsr", "XXX", "WWW", "wrr", A_DP2, 0x1ac02400u, 0, 0),
  A64W("asr", "XXX", "WWW", "wrr", A_DP2, 0x1ac02800u, 0, 0),
  A64W("ror", "XXX", "WWW", "wrr", A_DP2, 0x1ac02c00u, 0, 0),
  A64W("lsl", "XXl", "WWl", "wr-", A_SHIFTI, 0x53000000u, 0, 0),
  A64W("lsr", "XXl", "WWl", "wr-", A_SHIFTI, 0x53000000u | 1u, 0, 0),
  A64W("asr", "XXl", "WWl", "wr-", A_SHIFTI, 0x13000000u | 1u, 0, 0),
  A64W("madd", "XXXX", "WWWW", "wrrr", A_DP3, 0x1b000000u, 0, 0),
  A64W("msub", "XXXX", "WWWW", "wrrr", A_DP3, 0x1b008000u, 0, 0),
  A64W("mul", "XXX", "WWW", "wrr", A_MUL, 0x1b007c00u, 0, 0),
  A64("smulh", "XXX", "wrr", A_MULH, 0x9b407c00u, 0, 0, 64),
  A64("umulh", "XXX", "wrr", A_MULH, 0x9bc07c00u, 0, 0, 64),
  A64W("ubfm", "XXll", "WWll", "wr--", A_BFM, 0x53000000u, 0, 0),
  A64W("sbfm", "XXll", "WWll", "wr--", A_BFM, 0x13000000u, 0, 0),
  A64W("bfm", "XXll", "WWll", "xr--", A_BFM, 0x33000000u, 0, 0),
  A64("sxtb", "XW", "wr", A_EXTEND, 0x93401c00u, 0, 0, 64), A64("sxtb", "WW", "wr", A_EXTEND, 0x13001c00u, 0, 0, 32),
  A64("sxth", "XW", "wr", A_EXTEND, 0x93403c00u, 0, 0, 64), A64("sxth", "WW", "wr", A_EXTEND, 0x13003c00u, 0, 0, 32),
  A64("sxtw", "XW", "wr", A_EXTEND, 0x93407c00u, 0, 0, 64),
  A64("uxtb", "WW", "wr", A_EXTEND, 0x53001c00u, 0, 0, 32), A64("uxth", "WW", "wr", A_EXTEND, 0x53003c00u, 0, 0, 32),
  A64W("csel", "XXXc", "WWWc", "wrr-", A_CSEL, 0x1a800000u, 0, 0),
  A64W("csinc", "XXXc", "WWWc", "wrr-", A_CSEL, 0x1a800400u, 0, 0),
  A64W("csinv", "XXXc", "WWWc", "wrr-", A_CSEL, 0x5a800000u, 0, 0),
  A64W("csneg", "XXXc", "WWWc", "wrr-", A_CSEL, 0x5a800400u, 0, 0),
  A64W("cset", "Xc", "Wc", "w-", A_CSET, 0x1a9f07e0u, 0, 0),
  A64W("csetm", "Xc", "Wc", "w-", A_CSET, 0x5a9f03e0u, 0, 0),
  A64("b", "b", "-", A_B, 0x14000000u, 0, ASM_FLOW_JUMP, 0),
  A64("b", "B", "-", A_B, 0x14000000u, 0, ASM_FLOW_END, 0),
  A64("bl", "b", "-", A_B, 0x94000000u, 0, ASM_FLOW_CALL, 0),
  A64("bl", "B", "-", A_B, 0x94000000u, 0, ASM_FLOW_CALL, 0),
  A64("br", "X", "r", A_BR, 0xd61f0000u, 0, ASM_FLOW_END, 64),
  A64("blr", "X", "r", A_BR, 0xd63f0000u, 0, ASM_FLOW_CALL, 64),
  A64("ret", "", "", A_RET0, 0xd65f03c0u, 0, ASM_FLOW_END, 0),
  A64("ret", "X", "r", A_BR, 0xd65f0000u, 0, ASM_FLOW_END, 64),
  A64W("cbz", "Xb", "Wb", "r-", A_CBZ, 0x34000000u, 0, ASM_FLOW_BRANCH),
  A64W("cbnz", "Xb", "Wb", "r-", A_CBZ, 0x35000000u, 0, ASM_FLOW_BRANCH),
  A64("tbz", "XTb", "r--", A_TBZ, 0x36000000u, 0, ASM_FLOW_BRANCH, 64),
  A64("tbnz", "XTb", "r--", A_TBZ, 0x37000000u, 0, ASM_FLOW_BRANCH, 64),
  A64("tbz", "WTb", "r--", A_TBZ, 0x36000000u, 0, ASM_FLOW_BRANCH, 32),
  A64("tbnz", "WTb", "r--", A_TBZ, 0x37000000u, 0, ASM_FLOW_BRANCH, 32),
  A64("b.eq", "b", "-", A_BCOND, 0x54000000u, 0, ASM_FLOW_BRANCH, 0), A64("b.ne", "b", "-", A_BCOND, 0x54000001u, 0, ASM_FLOW_BRANCH, 0),
  A64("b.hs", "b", "-", A_BCOND, 0x54000002u, 0, ASM_FLOW_BRANCH, 0), A64("b.lo", "b", "-", A_BCOND, 0x54000003u, 0, ASM_FLOW_BRANCH, 0),
  A64("b.mi", "b", "-", A_BCOND, 0x54000004u, 0, ASM_FLOW_BRANCH, 0), A64("b.pl", "b", "-", A_BCOND, 0x54000005u, 0, ASM_FLOW_BRANCH, 0),
  A64("b.vs", "b", "-", A_BCOND, 0x54000006u, 0, ASM_FLOW_BRANCH, 0), A64("b.vc", "b", "-", A_BCOND, 0x54000007u, 0, ASM_FLOW_BRANCH, 0),
  A64("b.hi", "b", "-", A_BCOND, 0x54000008u, 0, ASM_FLOW_BRANCH, 0), A64("b.ls", "b", "-", A_BCOND, 0x54000009u, 0, ASM_FLOW_BRANCH, 0),
  A64("b.ge", "b", "-", A_BCOND, 0x5400000au, 0, ASM_FLOW_BRANCH, 0), A64("b.lt", "b", "-", A_BCOND, 0x5400000bu, 0, ASM_FLOW_BRANCH, 0),
  A64("b.gt", "b", "-", A_BCOND, 0x5400000cu, 0, ASM_FLOW_BRANCH, 0), A64("b.le", "b", "-", A_BCOND, 0x5400000du, 0, ASM_FLOW_BRANCH, 0),
  A64("b.cs", "b", "-", A_BCOND, 0x54000002u, 0, ASM_FLOW_BRANCH, 0), A64("b.cc", "b", "-", A_BCOND, 0x54000003u, 0, ASM_FLOW_BRANCH, 0),
  /* loads and stores: size<<30 | opc<<22 over the unsigned-offset base */
  A64LDALL("ldr", "X", "w", 0xf9400000u, ASM_MEMORY_READ, 64, 3),
  A64LDALL("ldr", "W", "w", 0xb9400000u, ASM_MEMORY_READ, 32, 2),
  A64LDALL("str", "X", "r", 0xf9000000u, ASM_MEMORY_WRITE, 64, 3),
  A64LDALL("str", "W", "r", 0xb9000000u, ASM_MEMORY_WRITE, 32, 2),
  A64LDALL("ldrb", "W", "w", 0x39400000u, ASM_MEMORY_READ, 8, 0),
  A64LDALL("strb", "W", "r", 0x39000000u, ASM_MEMORY_WRITE, 8, 0),
  A64LDALL("ldrh", "W", "w", 0x79400000u, ASM_MEMORY_READ, 16, 1),
  A64LDALL("strh", "W", "r", 0x79000000u, ASM_MEMORY_WRITE, 16, 1),
  A64LDALL("ldrsb", "X", "w", 0x39800000u, ASM_MEMORY_READ, 64, 0),
  A64LDALL("ldrsb", "W", "w", 0x39c00000u, ASM_MEMORY_READ, 32, 0),
  A64LDALL("ldrsh", "X", "w", 0x79800000u, ASM_MEMORY_READ, 64, 1),
  A64LDALL("ldrsh", "W", "w", 0x79c00000u, ASM_MEMORY_READ, 32, 1),
  A64LDALL("ldrsw", "X", "w", 0xb9800000u, ASM_MEMORY_READ, 64, 2),
  A64X("ldp", "XXm", "wwr", A_LDP, 0xa9400000u, 3, ASM_MEMORY_READ, 0, 64),
  A64X("ldp", "XXp", "wwr", A_LDPPRE, 0xa9c00000u, 3, ASM_MEMORY_READ, 0, 64),
  A64X("ldp", "XXMI", "wwr-", A_LDPPOST, 0xa8c00000u, 3, ASM_MEMORY_READ, 0, 64),
  A64X("stp", "XXm", "rrr", A_LDP, 0xa9000000u, 3, ASM_MEMORY_WRITE, 0, 64),
  A64X("stp", "XXp", "rrr", A_LDPPRE, 0xa9800000u, 3, ASM_MEMORY_WRITE, 0, 64),
  A64X("stp", "XXMI", "rrr-", A_LDPPOST, 0xa8800000u, 3, ASM_MEMORY_WRITE, 0, 64),
  A64X("ldp", "WWm", "wwr", A_LDP, 0x29400000u, 2, ASM_MEMORY_READ, 0, 32),
  A64X("stp", "WWm", "rrr", A_LDP, 0x29000000u, 2, ASM_MEMORY_WRITE, 0, 32),
  /* exclusive and acquire/release: size<<30 over the byte forms */
  A64("ldxrb", "WM", "wr", A_EXCL_LOAD, 0x085f7c00u, ASM_MEMORY_READ, 0, 8),
  A64("ldxrh", "WM", "wr", A_EXCL_LOAD, 0x485f7c00u, ASM_MEMORY_READ, 0, 16),
  A64("ldxr", "WM", "wr", A_EXCL_LOAD, 0x885f7c00u, ASM_MEMORY_READ, 0, 32),
  A64("ldxr", "XM", "wr", A_EXCL_LOAD, 0xc85f7c00u, ASM_MEMORY_READ, 0, 64),
  A64("ldaxrb", "WM", "wr", A_EXCL_LOAD, 0x085ffc00u, ASM_MEMORY_READ, 0, 8),
  A64("ldaxrh", "WM", "wr", A_EXCL_LOAD, 0x485ffc00u, ASM_MEMORY_READ, 0, 16),
  A64("ldaxr", "WM", "wr", A_EXCL_LOAD, 0x885ffc00u, ASM_MEMORY_READ, 0, 32),
  A64("ldaxr", "XM", "wr", A_EXCL_LOAD, 0xc85ffc00u, ASM_MEMORY_READ, 0, 64),
  A64("stxrb", "WWM", "wrr", A_EXCL_STORE, 0x08007c00u, ASM_MEMORY_WRITE, 0, 8),
  A64("stxrh", "WWM", "wrr", A_EXCL_STORE, 0x48007c00u, ASM_MEMORY_WRITE, 0, 16),
  A64("stxr", "WWM", "wrr", A_EXCL_STORE, 0x88007c00u, ASM_MEMORY_WRITE, 0, 32),
  A64("stxr", "WXM", "wrr", A_EXCL_STORE, 0xc8007c00u, ASM_MEMORY_WRITE, 0, 64),
  A64("stlxrb", "WWM", "wrr", A_EXCL_STORE, 0x0800fc00u, ASM_MEMORY_WRITE, 0, 8),
  A64("stlxrh", "WWM", "wrr", A_EXCL_STORE, 0x4800fc00u, ASM_MEMORY_WRITE, 0, 16),
  A64("stlxr", "WWM", "wrr", A_EXCL_STORE, 0x8800fc00u, ASM_MEMORY_WRITE, 0, 32),
  A64("stlxr", "WXM", "wrr", A_EXCL_STORE, 0xc800fc00u, ASM_MEMORY_WRITE, 0, 64),
  A64("ldarb", "WM", "wr", A_ACQ, 0x08dffc00u, ASM_MEMORY_READ, 0, 8),
  A64("ldarh", "WM", "wr", A_ACQ, 0x48dffc00u, ASM_MEMORY_READ, 0, 16),
  A64("ldar", "WM", "wr", A_ACQ, 0x88dffc00u, ASM_MEMORY_READ, 0, 32),
  A64("ldar", "XM", "wr", A_ACQ, 0xc8dffc00u, ASM_MEMORY_READ, 0, 64),
  A64("stlrb", "WM", "rr", A_ACQ, 0x089ffc00u, ASM_MEMORY_WRITE, 0, 8),
  A64("stlrh", "WM", "rr", A_ACQ, 0x489ffc00u, ASM_MEMORY_WRITE, 0, 16),
  A64("stlr", "WM", "rr", A_ACQ, 0x889ffc00u, ASM_MEMORY_WRITE, 0, 32),
  A64("stlr", "XM", "rr", A_ACQ, 0xc89ffc00u, ASM_MEMORY_WRITE, 0, 64),
  A64("clrex", "", "", A_FIXED, 0xd5033f5fu, ASM_MEMORY_READ_WRITE, 0, 0),
  /* barriers and system */
  A64("dmb", "D", "-", A_BARRIER, 0xd50330bfu, ASM_MEMORY_READ_WRITE, 0, 0),
  A64("dsb", "D", "-", A_BARRIER, 0xd503309fu, ASM_MEMORY_READ_WRITE, 0, 0),
  A64("isb", "", "", A_FIXED, 0xd5033fdfu, ASM_MEMORY_READ_WRITE, 0, 0),
  A64("isb", "D", "-", A_BARRIER, 0xd50330dfu, ASM_MEMORY_READ_WRITE, 0, 0),
  /* SYS aliases: TLB and cache maintenance, address translation */
  A64("tlbi", "Y", "-", A_SYS, 0xd5080000u, ASM_MEMORY_READ_WRITE, 0, 0),
  A64("tlbi", "YX", "-r", A_SYS, 0xd5080000u, ASM_MEMORY_READ_WRITE, 0, 64),
  A64("ic", "Y", "-", A_SYS, 0xd5080000u, ASM_MEMORY_READ_WRITE, 0, 0),
  A64("ic", "YX", "-r", A_SYS, 0xd5080000u, ASM_MEMORY_READ_WRITE, 0, 64),
  A64("dc", "YX", "-r", A_SYS, 0xd5080000u, ASM_MEMORY_READ_WRITE, 0, 64),
  A64("at", "YX", "-r", A_SYS, 0xd5080000u, ASM_MEMORY_READ_WRITE, 0, 64),
  A64("mrs", "XS", "w-", A_MRS, 0xd5300000u, 0, 0, 64),
  A64("msr", "SX", "-r", A_MSR, 0xd5100000u, 0, 0, 64),
  A64("msr", "Fk", "--", A_MSRI, 0xd500401fu, 0, 0, 0),
  /* A Linux system call's result comes back in x0 (other kernels write
     more: see asm_kernel_writes). A firmware call may change x0-x17: SMCCC
     1.0 leaves x4-x17 unpredictable and 1.2 returns results in them; only
     1.1 preserves them (docs/guide/bare-metal.md, "Firmware calls"). */
  A64F("svc", "k", "-", A_EXC, 0xd4000001u, ASM_MEMORY_READ_WRITE, 0, 0, 0x1u),
  A64F("hvc", "k", "-", A_EXC, 0xd4000002u, ASM_MEMORY_READ_WRITE, 0, 0, 0x3ffffu),
  A64F("smc", "k", "-", A_EXC, 0xd4000003u, ASM_MEMORY_READ_WRITE, 0, 0, 0x3ffffu),
  /* Semihosting (hlt #0xf000, or a debugger's brk) returns its result in
     x0 and may write memory the parameter block points at. */
  A64F("brk", "k", "-", A_EXC, 0xd4200000u, ASM_MEMORY_READ_WRITE, 0, 0, 0x1u),
  A64F("hlt", "k", "-", A_EXC, 0xd4400000u, ASM_MEMORY_READ_WRITE, 0, 0, 0x1u),
  A64("eret", "", "", A_FIXED, 0xd69f03e0u, 0, ASM_FLOW_END, 0),
  A64("nop", "", "", A_FIXED, 0xd503201fu, 0, 0, 0),
  A64("yield", "", "", A_FIXED, 0xd503203fu, 0, 0, 0),
  A64("wfe", "", "", A_FIXED, 0xd503205fu, 0, 0, 0),
  A64("wfi", "", "", A_FIXED, 0xd503207fu, 0, 0, 0),
  A64("sev", "", "", A_FIXED, 0xd503209fu, 0, 0, 0),
  A64("sevl", "", "", A_FIXED, 0xd50320bfu, 0, 0, 0),
  A64("adr", "Xa", "w-", A_ADR, 0x10000000u, 0, 0, 64),
  A64("adrp", "Xa", "w-", A_ADR, 0x90000000u, 0, 0, 64),
  /* NEON 128-bit vector loads/stores, arithmetic, bitwise, and ARMv8 Crypto */
  A64X("ldr", "Vm", "wr", A_LDST, 0x3dc00000u, 4, ASM_MEMORY_READ, 0, 128),
  A64X("str", "Vm", "rr", A_LDST, 0x3d800000u, 4, ASM_MEMORY_WRITE, 0, 128),
  A64X("fadd", "vvv", "wrr", A_SIMD3, 0x4e20d400u, 1, 0, 0, 128),
  A64X("fsub", "vvv", "wrr", A_SIMD3, 0x4ea0d400u, 1, 0, 0, 128),
  A64X("fmul", "vvv", "wrr", A_SIMD3, 0x6e20dc00u, 1, 0, 0, 128),
  A64X("fdiv", "vvv", "wrr", A_SIMD3, 0x6e20fc00u, 1, 0, 0, 128),
  A64X("fmla", "vvv", "xrr", A_SIMD3, 0x4e20cc00u, 1, 0, 0, 128),
  A64X("fmls", "vvv", "xrr", A_SIMD3, 0x4ea0cc00u, 1, 0, 0, 128),
  A64X("fneg", "vv", "wr", A_SIMD2, 0x6ea0f800u, 1, 0, 0, 128),
  A64X("fabs", "vv", "wr", A_SIMD2, 0x4ea0f800u, 1, 0, 0, 128),
  A64X("fsqrt", "vv", "wr", A_SIMD2, 0x6ea1f800u, 1, 0, 0, 128),
  A64X("add", "vvv", "wrr", A_SIMD3, 0x4e208400u, 0, 0, 0, 128),
  A64X("sub", "vvv", "wrr", A_SIMD3, 0x6e208400u, 0, 0, 0, 128),
  A64X("mul", "vvv", "wrr", A_SIMD3, 0x4e209c00u, 2, 0, 0, 128),
  A64X("cmeq", "vvv", "wrr", A_SIMD3, 0x6e208c00u, 0, 0, 0, 128),
  A64X("neg", "vv", "wr", A_SIMD2, 0x6e20b800u, 0, 0, 0, 128),
  A64("and", "ZZZ", "wrr", A_SIMD3_FIXED, 0x4e201c00u, 0, 0, 128),
  A64("orr", "ZZZ", "wrr", A_SIMD3_FIXED, 0x4ea01c00u, 0, 0, 128),
  A64("eor", "ZZZ", "wrr", A_SIMD3_FIXED, 0x6e201c00u, 0, 0, 128),
  A64("bic", "ZZZ", "wrr", A_SIMD3_FIXED, 0x4e601c00u, 0, 0, 128),
  A64("mvn", "ZZ", "wr", A_SIMD2_FIXED, 0x6e205800u, 0, 0, 128),
  A64("aese", "ZZ", "xr", A_SIMD2_FIXED, 0x4e284800u, 0, 0, 128),
  A64("aesd", "ZZ", "xr", A_SIMD2_FIXED, 0x4e285800u, 0, 0, 128),
  A64("aesmc", "ZZ", "wr", A_SIMD2_FIXED, 0x4e286800u, 0, 0, 128),
  A64("aesimc", "ZZ", "wr", A_SIMD2_FIXED, 0x4e287800u, 0, 0, 128),
  A64("pmull", "UEE", "wrr", A_SIMD3_FIXED, 0x0ee0e000u, 0, 0, 128),
  A64("pmull2", "Uvv", "wrr", A_SIMD3_FIXED, 0x4ee0e000u, 0, 0, 128),
  A64("sha256h", "VVJ", "xrr", A_SIMD3_FIXED, 0x5e004000u, 0, 0, 128),
  A64("sha256h2", "VVJ", "xrr", A_SIMD3_FIXED, 0x5e005000u, 0, 0, 128),
  A64("sha256su0", "JJ", "xr", A_SIMD2_FIXED, 0x5e282800u, 0, 0, 128),
  A64("sha256su1", "JJJ", "xrr", A_SIMD3_FIXED, 0x5e006000u, 0, 0, 128),
};

static const char *const a64_conditions[16] = {"eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc",
                                               "hi", "ls", "ge", "lt", "gt", "le", "al", "nv"};
static const struct { const char *name; unsigned op0, op1, crn, crm, op2; } a64_sysregs[] = {
  {"nzcv", 3, 3, 4, 2, 0}, {"daif", 3, 3, 4, 2, 1}, {"currentel", 3, 0, 4, 2, 2}, {"spsel", 3, 0, 4, 2, 0},
  {"elr_el1", 3, 0, 4, 0, 1}, {"spsr_el1", 3, 0, 4, 0, 0}, {"sp_el0", 3, 0, 4, 1, 0}, {"sp_el1", 3, 4, 4, 1, 0},
  {"sctlr_el1", 3, 0, 1, 0, 0}, {"cpacr_el1", 3, 0, 1, 0, 2}, {"tcr_el1", 3, 0, 2, 0, 2},
  {"ttbr0_el1", 3, 0, 2, 0, 0}, {"ttbr1_el1", 3, 0, 2, 0, 1}, {"mair_el1", 3, 0, 10, 2, 0},
  {"amair_el1", 3, 0, 10, 3, 0}, {"vbar_el1", 3, 0, 12, 0, 0}, {"esr_el1", 3, 0, 5, 2, 0}, {"far_el1", 3, 0, 6, 0, 0},
  {"par_el1", 3, 0, 7, 4, 0}, {"contextidr_el1", 3, 0, 13, 0, 1}, {"tpidr_el0", 3, 3, 13, 0, 2},
  {"tpidrro_el0", 3, 3, 13, 0, 3}, {"tpidr_el1", 3, 0, 13, 0, 4}, {"midr_el1", 3, 0, 0, 0, 0},
  {"mpidr_el1", 3, 0, 0, 0, 5}, {"id_aa64pfr0_el1", 3, 0, 0, 4, 0}, {"id_aa64mmfr0_el1", 3, 0, 0, 7, 0},
  {"cntfrq_el0", 3, 3, 14, 0, 0}, {"cntpct_el0", 3, 3, 14, 0, 1}, {"cntvct_el0", 3, 3, 14, 0, 2},
  {"cntp_tval_el0", 3, 3, 14, 2, 0}, {"cntp_ctl_el0", 3, 3, 14, 2, 1}, {"cntp_cval_el0", 3, 3, 14, 2, 2},
  {"cntv_tval_el0", 3, 3, 14, 3, 0}, {"cntv_ctl_el0", 3, 3, 14, 3, 1}, {"cntv_cval_el0", 3, 3, 14, 3, 2},
  {"cntkctl_el1", 3, 0, 14, 1, 0}, {"fpcr", 3, 3, 4, 4, 0}, {"fpsr", 3, 3, 4, 4, 1},
  {"elr_el2", 3, 4, 4, 0, 1}, {"spsr_el2", 3, 4, 4, 0, 0}, {"hcr_el2", 3, 4, 1, 1, 0}, {"sctlr_el2", 3, 4, 1, 0, 0},
  {"vbar_el2", 3, 4, 12, 0, 0}, {"esr_el2", 3, 4, 5, 2, 0}, {"far_el2", 3, 4, 6, 0, 0}, {"cnthctl_el2", 3, 4, 14, 1, 0},
  {"elr_el3", 3, 6, 4, 0, 1}, {"spsr_el3", 3, 6, 4, 0, 0}, {"scr_el3", 3, 6, 1, 1, 0}, {"vbar_el3", 3, 6, 12, 0, 0},
  {"mdscr_el2", 2, 0, 0, 2, 2},
  {"pmcr_el0", 3, 3, 9, 12, 0}, {"pmcntenset_el0", 3, 3, 9, 12, 1}, {"pmccntr_el0", 3, 3, 9, 13, 0},
  {"pmevtyper0_el0", 3, 3, 14, 12, 0}, {"pmevcntr0_el0", 3, 3, 14, 8, 0}, {"pmuserenr_el0", 3, 3, 9, 14, 0},
  {"cntvoff_el2", 3, 4, 14, 0, 3},
};
/* Read-only: mrs only. */
static bool a64_sysreg_read_only(int64_t packed) {
  static const char *const names[] = {"currentel", "midr_el1", "mpidr_el1", "id_aa64pfr0_el1", "id_aa64mmfr0_el1",
                                      "cntpct_el0", "cntvct_el0"};
  for (size_t i = 0; i < sizeof(a64_sysregs) / sizeof(*a64_sysregs); ++i) {
    int64_t value = (int64_t)(a64_sysregs[i].op0 << 14 | a64_sysregs[i].op1 << 11 | a64_sysregs[i].crn << 7 |
                              a64_sysregs[i].crm << 3 | a64_sysregs[i].op2);
    if (value != packed) continue;
    for (size_t k = 0; k < sizeof(names) / sizeof(*names); ++k)
      if (!strcmp(names[k], a64_sysregs[i].name)) return true;
  }
  return false;
}
/* The SYS operations tlbi, ic, dc and at take: op1, CRn, CRm, op2, and
   whether the operation names a register (an address, a page or an ASID). */
static const struct { const char *mnemonic, *name; unsigned op1, crn, crm, op2; bool reg; } a64_sysops[] = {
  {"tlbi", "vmalle1", 0, 8, 7, 0, false}, {"tlbi", "vmalle1is", 0, 8, 3, 0, false},
  {"tlbi", "vae1", 0, 8, 7, 1, true}, {"tlbi", "vae1is", 0, 8, 3, 1, true},
  {"tlbi", "aside1", 0, 8, 7, 2, true}, {"tlbi", "aside1is", 0, 8, 3, 2, true},
  {"tlbi", "vaae1", 0, 8, 7, 3, true}, {"tlbi", "vaae1is", 0, 8, 3, 3, true},
  {"tlbi", "vale1", 0, 8, 7, 5, true}, {"tlbi", "vale1is", 0, 8, 3, 5, true},
  {"tlbi", "vaale1", 0, 8, 7, 7, true}, {"tlbi", "vaale1is", 0, 8, 3, 7, true},
  {"ic", "iallu", 0, 7, 5, 0, false}, {"ic", "ialluis", 0, 7, 1, 0, false}, {"ic", "ivau", 3, 7, 5, 1, true},
  {"dc", "ivac", 0, 7, 6, 1, true}, {"dc", "isw", 0, 7, 6, 2, true}, {"dc", "csw", 0, 7, 10, 2, true},
  {"dc", "cisw", 0, 7, 14, 2, true}, {"dc", "zva", 3, 7, 4, 1, true}, {"dc", "cvac", 3, 7, 10, 1, true},
  {"dc", "cvau", 3, 7, 11, 1, true}, {"dc", "civac", 3, 7, 14, 1, true},
  {"at", "s1e1r", 0, 7, 8, 0, true}, {"at", "s1e1w", 0, 7, 8, 1, true}, {"at", "s1e0r", 0, 7, 8, 2, true},
  {"at", "s1e0w", 0, 7, 8, 3, true},
};
static int a64_sysop(const char *mnemonic, const char *name, bool reg) {
  for (size_t i = 0; i < sizeof(a64_sysops) / sizeof(*a64_sysops); ++i)
    if (!strcmp(a64_sysops[i].mnemonic, mnemonic) && !strcmp(a64_sysops[i].name, name) && a64_sysops[i].reg == reg)
      return (int)i;
  return -1;
}
static const struct { const char *name; unsigned value; } a64_barriers[] = {
  {"sy", 15}, {"st", 14}, {"ld", 13}, {"ish", 11}, {"ishst", 10}, {"ishld", 9}, {"nsh", 7}, {"nshst", 6},
  {"nshld", 5}, {"osh", 3}, {"oshst", 2}, {"oshld", 1}};
static const struct { const char *name; unsigned op1, op2; } a64_pstate[] = {
  {"daifset", 3, 6}, {"daifclr", 3, 7}, {"spsel", 0, 5}};

/* Register numbers: 0-30, 31 the zero register, 32 the stack pointer. */
enum { A64_ZR = 31, A64_SP = 32 };
static int a64_register(const char *text, size_t length, unsigned *width) {
  char name[8];
  if (!length || length >= sizeof(name)) return -1;
  asm_lower_word(text, length, name, sizeof(name));
  if (!strcmp(name, "sp")) { *width = 64; return A64_SP; }
  if (!strcmp(name, "wsp")) { *width = 32; return A64_SP; }
  if (!strcmp(name, "xzr")) { *width = 64; return A64_ZR; }
  if (!strcmp(name, "wzr")) { *width = 32; return A64_ZR; }
  if (!strcmp(name, "lr")) { *width = 64; return 30; }
  if (!strcmp(name, "fp")) { *width = 64; return 29; }
  if ((name[0] == 'x' || name[0] == 'w') && isdigit((unsigned char)name[1])) {
    int64_t n;
    if (asm_parse_integer(name + 1, strlen(name + 1), &n) && n >= 0 && n <= 30) {
      *width = name[0] == 'x' ? 64 : 32;
      return (int)n;
    }
  }
  return -1;
}
const char *asm_a64_register_name(int reg, unsigned width) {
  static const char *const x[] = {"x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
    "x13", "x14", "x15", "x16", "x17", "x18", "x19", "x20", "x21", "x22", "x23", "x24", "x25", "x26", "x27", "x28",
    "x29", "x30", "xzr", "sp"};
  static const char *const w[] = {"w0", "w1", "w2", "w3", "w4", "w5", "w6", "w7", "w8", "w9", "w10", "w11", "w12",
    "w13", "w14", "w15", "w16", "w17", "w18", "w19", "w20", "w21", "w22", "w23", "w24", "w25", "w26", "w27", "w28",
    "w29", "w30", "wzr", "wsp"};
  if (reg < 0 || reg > 32) return NULL;
  return width == 32 ? w[reg] : x[reg];
}
static bool a64_immediate(const char *text, size_t length, int64_t *value) {
  asm_trim(&text, &length);
  if (length && text[0] == '#') { ++text; --length; }
  return asm_parse_integer(text, length, value);
}
static bool a64_operand(AsmBlock *b, uint32_t line, const char *text, size_t length, AsmOperand *out, int *next_hole) {
  (void)b; (void)line;
  memset(out, 0, sizeof(*out));
  out->reg = out->index = out->hole = out->index_hole = out->disp_hole = -1;
  asm_trim(&text, &length);
  if (asm_parse_hole(text, length, next_hole, &out->hole)) {
    out->kind = ASM_OPERAND_HOLE;
    return true;
  }
  if (length && text[0] == '[') {
    bool pre = length && text[length - 1] == '!';
    size_t end = pre ? length - 1 : length;
    if (end < 2 || text[end - 1] != ']') return false;
    const char *parts[3];
    size_t sizes[3];
    size_t count = asm_split_operands(text + 1, end - 2, parts, sizes, 3);
    if (!count || count > 3) return false;
    out->kind = ASM_OPERAND_MEM;
    out->writeback = pre;
    if (!asm_parse_hole(parts[0], sizes[0], next_hole, &out->hole)) {
      unsigned width;
      int reg = a64_register(parts[0], sizes[0], &width);
      if (reg < 0 || width != 64 || reg == A64_ZR) return false;
      out->reg = (int16_t)reg;
    }
    if (count >= 2) {
      unsigned width;
      int16_t hole;
      if (parts[1][0] == '#' && asm_parse_hole(parts[1] + 1, sizes[1] - 1, next_hole, &hole)) out->disp_hole = hole;
      else if (asm_parse_hole(parts[1], sizes[1], next_hole, &hole)) out->disp_hole = hole;
      else if (a64_immediate(parts[1], sizes[1], &out->imm)) {}
      else {
        int reg = a64_register(parts[1], sizes[1], &width);
        if (reg < 0 || reg == A64_SP || width != 64) return false;
        out->index = (int16_t)reg;
      }
    }
    if (count == 3) {
      /* lsl #s on a register index */
      const char *shift = parts[2];
      size_t n = sizes[2];
      if (out->index < 0 || n < 4 || !asm_word_is(shift, 3, "lsl")) return false;
      int64_t amount;
      if (!a64_immediate(shift + 3, n - 3, &amount)) return false;
      out->scale = (uint8_t)(amount + 1);
    }
    return true;
  }
  unsigned width;
  int reg = a64_register(text, length, &width);
  if (reg >= 0) {
    out->kind = ASM_OPERAND_REG;
    out->reg = (int16_t)reg;
    out->cls = ASM_CLASS_GPR;
    out->width = (uint8_t)width;
    return true;
  }
  /* NEON / FP registers: q0-q31 and v0-v31.{16b,8h,4s,2d,1q,1d}. */
  if (length >= 2 && (text[0] == 'q' || text[0] == 'Q') && isdigit((unsigned char)text[1])) {
    int64_t n;
    if (asm_parse_integer(text + 1, length - 1, &n) && n >= 0 && n <= 31) {
      out->kind = ASM_OPERAND_REG;
      out->reg = (int16_t)n;
      out->cls = ASM_CLASS_FPR;
      out->width = 128;
      return true;
    }
  }
  if (length >= 4 && (text[0] == 'v' || text[0] == 'V') && isdigit((unsigned char)text[1])) {
    const char *dot = memchr(text, '.', length);
    if (dot) {
      int64_t n;
      char arr[8];
      size_t alen = (size_t)(text + length - (dot + 1));
      if (asm_parse_integer(text + 1, (size_t)(dot - (text + 1)), &n) && n >= 0 && n <= 31 && alen > 0 && alen < sizeof(arr)) {
        asm_lower_word(dot + 1, alen, arr, sizeof(arr));
        uint8_t tag = !strcmp(arr, "16b") ? A64_ARR_16B : !strcmp(arr, "8h") ? A64_ARR_8H :
                      !strcmp(arr, "4s") ? A64_ARR_4S : !strcmp(arr, "2d") ? A64_ARR_2D :
                      !strcmp(arr, "1q") ? A64_ARR_1Q : !strcmp(arr, "1d") ? A64_ARR_1D : 0;
        if (tag) {
          out->kind = ASM_OPERAND_REG;
          out->reg = (int16_t)n;
          out->cls = ASM_CLASS_FPR;
          out->width = 128;
          out->scale = tag;
          return true;
        }
      }
    }
  }
  /* #{} is a hole immediate. */
  if (length > 1 && text[0] == '#' && asm_parse_hole(text + 1, length - 1, next_hole, &out->hole)) {
    out->kind = ASM_OPERAND_HOLE;
    return true;
  }
  if (a64_immediate(text, length, &out->imm)) {
    out->kind = ASM_OPERAND_IMM;
    return true;
  }
  if (asm_parse_local_label(text, length, &out->label, &out->direction)) {
    out->kind = ASM_OPERAND_LABEL;
    return true;
  }
  if (length > 4 && asm_word_is(text, 3, "lsl") && isspace((unsigned char)text[3])) {
    if (!a64_immediate(text + 3, length - 3, &out->imm)) return false;
    out->kind = ASM_OPERAND_SPECIAL;
    snprintf(out->symbol, sizeof(out->symbol), "lsl");
    return true;
  }
  char name[32];
  asm_lower_word(text, length, name, sizeof(name));
  if (length < sizeof(name)) {
    out->kind = ASM_OPERAND_SPECIAL;
    out->imm = -1;
    snprintf(out->symbol, sizeof(out->symbol), "%s", name);
    for (int i = 0; i < 16; ++i)
      if (!strcmp(name, a64_conditions[i])) out->label = i + 1;
    if (!strcmp(name, "cs")) out->label = 3;
    if (!strcmp(name, "cc")) out->label = 4;
    for (size_t i = 0; i < sizeof(a64_sysregs) / sizeof(*a64_sysregs); ++i)
      if (!strcmp(name, a64_sysregs[i].name))
        out->imm = (int64_t)(a64_sysregs[i].op0 << 14 | a64_sysregs[i].op1 << 11 | a64_sysregs[i].crn << 7 |
                             a64_sysregs[i].crm << 3 | a64_sysregs[i].op2);
    /* s3_0_c15_c2_0 */
    unsigned op0, op1, crn, crm, op2;
    char tail;
    if (out->imm < 0 && sscanf(name, "s%u_%u_c%u_c%u_%u%c", &op0, &op1, &crn, &crm, &op2, &tail) == 5 && op0 >= 2 &&
        op0 <= 3 && op1 < 8 && crn < 16 && crm < 16 && op2 < 8)
      out->imm = (int64_t)(op0 << 14 | op1 << 11 | crn << 7 | crm << 3 | op2);
    for (size_t i = 0; i < sizeof(a64_barriers) / sizeof(*a64_barriers); ++i)
      if (!strcmp(name, a64_barriers[i].name)) out->reg = (int16_t)a64_barriers[i].value;
    for (size_t i = 0; i < sizeof(a64_pstate) / sizeof(*a64_pstate); ++i)
      if (!strcmp(name, a64_pstate[i].name)) out->index = (int16_t)(a64_pstate[i].op1 << 3 | a64_pstate[i].op2);
    if (out->imm >= 0 || out->label || out->reg >= 0 || out->index >= 0) return true;
  }
  memset(out, 0, sizeof(*out));
  out->reg = out->index = out->hole = out->index_hole = out->disp_hole = -1;
  if (asm_parse_symbol(text, length, out->symbol, sizeof(out->symbol), &out->addend)) {
    out->kind = ASM_OPERAND_SYMBOL;
    return true;
  }
  return false;
}

/* The logical-immediate encoding (N:immr:imms) of value at the width, or -1
   (the algorithm of LLVM's processLogicalImmediate). */
static bool a64_shifted_mask(uint64_t v) { return v && !(((v | (v - 1)) + 1) & (v | (v - 1))); }
static unsigned a64_trailing_zeros(uint64_t v) { unsigned n = 0; while (n < 64 && !((v >> n) & 1)) ++n; return n; }
static unsigned a64_trailing_ones(uint64_t v) { unsigned n = 0; while (n < 64 && ((v >> n) & 1)) ++n; return n; }
static unsigned a64_leading_ones(uint64_t v) { unsigned n = 0; while (n < 64 && ((v >> (63 - n)) & 1)) ++n; return n; }
static int64_t a64_bitmask(uint64_t value, unsigned width) {
  if (width == 32) {
    if ((value >> 32) && (value >> 32) != 0xffffffffu) return -1;
    value &= 0xffffffffu;
  }
  uint64_t all = width == 64 ? UINT64_MAX : 0xffffffffu;
  if (!value || value == all) return -1;
  unsigned size = width;
  do {
    size /= 2;
    uint64_t mask = (UINT64_C(1) << size) - 1;
    if ((value & mask) != ((value >> size) & mask)) {
      size *= 2;
      break;
    }
  } while (size > 2);
  uint64_t mask = UINT64_MAX >> (64 - size);
  value &= mask;
  unsigned rotate, ones;
  if (a64_shifted_mask(value)) {
    rotate = a64_trailing_zeros(value);
    ones = a64_trailing_ones(value >> rotate);
  } else {
    value |= ~mask;
    if (!a64_shifted_mask(~value)) return -1;
    unsigned leading = a64_leading_ones(value);
    rotate = 64 - leading;
    ones = leading + a64_trailing_ones(value) - (64 - size);
  }
  unsigned immr = (size - rotate) & (size - 1);
  uint64_t nimms = ~(uint64_t)(size - 1) << 1;
  nimms |= ones - 1;
  unsigned n = ((nimms >> 6) & 1) ^ 1;
  return (int64_t)(n << 12 | immr << 6 | (nimms & 0x3f));
}
static bool a64_reg_ok(const AsmOperand *op, char p, unsigned width_entry, const AsmHoleInfo *infos, size_t count,
                       AsmHoleUse *uses, uint8_t access) {
  unsigned width = p == 'X' || p == 'P' ? 64 : 32;
  (void)width_entry;
  if (op->kind == ASM_OPERAND_REG) {
    if (op->width != width) return false;
    if ((p == 'X' || p == 'W') && op->reg == A64_SP) return false;
    if ((p == 'P' || p == 'Q') && op->reg == A64_ZR) return false;
    return true;
  }
  if (op->kind == ASM_OPERAND_HOLE) {
    /* A 64-bit register takes any width a hole has up to 64; a 32-bit one
       only 32-bit and narrower values. */
    if ((size_t)op->hole < count && infos[op->hole].kind == ASM_HOLE_VALUE && infos[op->hole].width > width)
      return false;
    if (!hole_as_register(infos, count, op->hole, 0, ASM_CLASS_GPR, uses, access)) return false;
    uses[op->hole].width = (uint8_t)width;
    return true;
  }
  return false;
}
static bool a64_match(const AsmEntry *e, AsmInstruction *in, const AsmHoleInfo *infos, size_t count, AsmHoleUse *uses) {
  size_t n = strlen(e->pattern);
  if (in->count != n) return false;
  for (size_t k = 0; k < n; ++k) {
    AsmOperand *op = &in->operands[k];
    char p = e->pattern[k];
    uint8_t access = access_of(e, k);
    switch (p) {
    case 'X': case 'W': case 'P': case 'Q':
      if (!a64_reg_ok(op, p, e->width, infos, count, uses, access)) return false;
      /* Memory widths are exact for holes (ldr w, [..] takes a u32). */
      if (op->kind == ASM_OPERAND_HOLE && e->memory && e->width && (size_t)op->hole < count &&
          infos[op->hole].kind == ASM_HOLE_VALUE && infos[op->hole].width &&
          k == (e->format == A_EXCL_STORE ? 1u : 0u) &&
          e->format != A_LDP && e->format != A_LDPPRE && e->format != A_LDPPOST &&
          infos[op->hole].width != e->width)
        return false;
      break;
    case 'V':
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_FPR && !op->scale) break;
      return false;
    case 'v':
      if (op->kind != ASM_OPERAND_REG || op->cls != ASM_CLASS_FPR || !op->scale || op->scale > A64_ARR_2D) return false;
      if (e->extra == 1 && op->scale != A64_ARR_4S && op->scale != A64_ARR_2D) return false;
      if (e->extra == 2 && op->scale == A64_ARR_2D) return false;
      if (e->format == A_SIMD3_FIXED && op->scale != A64_ARR_2D) return false; /* pmull2 .1q, .2d, .2d */
      if ((e->format == A_SIMD3 || e->format == A_SIMD2) && k > 0 && op->scale != in->operands[0].scale) return false;
      break;
    case 'Z':
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_FPR && op->scale == A64_ARR_16B) break;
      return false;
    case 'J':
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_FPR && op->scale == A64_ARR_4S) break;
      return false;
    case 'U':
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_FPR && op->scale == A64_ARR_1Q) break;
      return false;
    case 'E':
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_FPR && op->scale == A64_ARR_1D) break;
      return false;
    case 'i': case 'h': case 'l': case 'k': case 'T': case 'I': {
      int64_t low = p == 'I' ? -256 : 0, high = p == 'i' ? 4095 : p == 'h' || p == 'k' ? 65535 :
                    p == 'I' ? 255 : p == 'T' ? (e->width == 32 ? 31 : 63) : (e->width == 32 ? 31 : 63);
      if (e->format == A_LDPPOST && p == 'I') { low = -512; high = 504; }
      if (op->kind == ASM_OPERAND_IMM) { if (op->imm < low || op->imm > high) return false; break; }
      if (op->kind == ASM_OPERAND_HOLE && hole_as_immediate(infos, count, op->hole, low, high, uses)) break;
      return false;
    }
    case 'H':
      if (op->kind == ASM_OPERAND_SPECIAL && !strcmp(op->symbol, "lsl") && op->imm % 16 == 0 && op->imm >= 0 &&
          op->imm < (e->width == 32 ? 32 : 64))
        break;
      return false;
    case 'n': {
      unsigned width = e->width ? e->width : 64;
      if (op->kind == ASM_OPERAND_IMM) { if (a64_bitmask((uint64_t)op->imm, width) < 0) return false; break; }
      if (op->kind == ASM_OPERAND_HOLE && (size_t)op->hole < count && infos[op->hole].kind == ASM_HOLE_CONSTANT &&
          a64_bitmask((uint64_t)infos[op->hole].value, width) >= 0 &&
          hole_as_immediate(infos, count, op->hole, INT64_MIN, INT64_MAX, uses))
        break;
      return false;
    }
    case 'c':
      if (op->kind == ASM_OPERAND_SPECIAL && op->label) break;
      return false;
    case 'S':
      if (op->kind == ASM_OPERAND_SPECIAL && op->imm >= 0 && !(e->format == A_MSR && a64_sysreg_read_only(op->imm)))
        break;
      return false;
    case 'D':
      if (op->kind == ASM_OPERAND_SPECIAL && op->reg >= 0 && (strcmp(e->mnemonic, "isb") || op->reg == 15)) break;
      if (op->kind == ASM_OPERAND_IMM && op->imm >= 0 && op->imm < 16) break;
      return false;
    case 'F':
      if (op->kind == ASM_OPERAND_SPECIAL && op->index >= 0) break;
      return false;
    case 'Y': {
      char name[32];
      if (op->kind != ASM_OPERAND_SPECIAL && !(op->kind == ASM_OPERAND_SYMBOL && !op->addend)) return false;
      asm_lower_word(op->symbol, strlen(op->symbol), name, sizeof(name));
      if (a64_sysop(e->mnemonic, name, e->pattern[1] == 'X') < 0) return false;
      break;
    }
    case 'm': case 'M': case 'p': case 'r': {
      if (op->kind != ASM_OPERAND_MEM) return false;
      bool reg_index = op->index >= 0;
      if (p == 'r' ? !reg_index : reg_index) return false;
      if ((p == 'p') != op->writeback) return false;
      if (p == 'M' && (op->imm || op->disp_hole >= 0)) return false;
      if (op->hole >= 0 && !hole_as_register(infos, count, op->hole, 0, ASM_CLASS_GPR, uses, ASM_ACCESS_READ)) return false;
      if (op->hole >= 0) uses[op->hole].width = 64;
      if (op->disp_hole >= 0 && !hole_as_immediate(infos, count, op->disp_hole, -4096, 32760, uses)) return false;
      int64_t disp = op->disp_hole >= 0 ? infos[op->disp_hole].value : op->imm;
      unsigned scale = e->extra;
      if (e->format == A_LDP || e->format == A_LDPPRE) {
        if (disp % (1 << scale) || disp / (1 << scale) < -64 || disp / (1 << scale) > 63) return false;
      } else if (p == 'p') {
        if (disp < -256 || disp > 255) return false;
      } else if (p == 'm') {
        bool scaled = disp >= 0 && !(disp % (1 << scale)) && disp / (1 << scale) < 4096;
        if (!scaled && (disp < -256 || disp > 255)) return false;
      } else if (p == 'r') {
        if (op->scale && op->scale - 1 != 0 && op->scale - 1 != (int)scale) return false;
      }
      break;
    }
    case 'b':
      if (op->kind == ASM_OPERAND_LABEL) break;
      return false;
    case 'B': case 'a':
      if (op->kind == ASM_OPERAND_LABEL && p == 'a') break;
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
  /* mov to or from sp is add #0; between other registers it is orr. */
  if (e->format == A_MOVSP && !(in->operands[0].kind == ASM_OPERAND_REG && in->operands[0].reg == A64_SP) &&
      !(in->operands[1].kind == ASM_OPERAND_REG && in->operands[1].reg == A64_SP))
    return false;
  /* The post-index forms are [Xn], #imm. */
  if (e->format == A_LDSTPOST || e->format == A_LDPPOST) {
    const AsmOperand *mem = &in->operands[n - 2];
    if (mem->imm || mem->disp_hole >= 0 || mem->writeback) return false;
  }
  return true;
}
static unsigned a64_reg(const AsmOperand *op, const AsmHoleValue *v) {
  int reg = op->kind == ASM_OPERAND_HOLE ? v[op->hole].reg : op->reg;
  return reg == A64_SP ? 31u : (unsigned)reg & 31;
}
static unsigned a64_base(const AsmOperand *op, const AsmHoleValue *v) {
  int reg = op->hole >= 0 ? v[op->hole].reg : op->reg;
  return reg == A64_SP ? 31u : (unsigned)reg & 31;
}
static int64_t a64_imm(const AsmOperand *op, const AsmHoleValue *v) {
  return op->kind == ASM_OPERAND_HOLE ? v[op->hole].imm : op->imm;
}
static int64_t a64_disp(const AsmOperand *op, const AsmHoleValue *v) {
  return op->disp_hole >= 0 ? v[op->disp_hole].imm : op->imm;
}
static size_t a64_size(const AsmInstruction *in, const AsmHoleValue *v, int64_t d, bool k) {
  (void)in; (void)v; (void)d; (void)k;
  return 4;
}
static bool a64_encode(const AsmInstruction *in, const AsmHoleValue *v, int64_t label, bool label_known, AsmOutput *out,
                       char *error, size_t capacity) {
  const AsmEntry *e = in->entry;
  const AsmOperand *o = in->operands;
  uint32_t w = e->opcode;
  bool wide = e->width == 64 || (w & 0x80000000u);
  switch (e->format) {
  case A_ADDI:
    w |= (uint32_t)(a64_imm(&o[2], v) & 4095) << 10 | a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_ADDR: case A_LOGR: case A_DP2: case A_MULH:
    w |= a64_reg(&o[2], v) << 16 | a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_MUL:
    w |= a64_reg(&o[2], v) << 16 | a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_DP3:
    w |= a64_reg(&o[2], v) << 16 | a64_reg(&o[3], v) << 10 | a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_CMPI:
    w |= (uint32_t)(a64_imm(&o[1], v) & 4095) << 10 | a64_reg(&o[0], v) << 5;
    break;
  case A_CMPR: case A_TSTR:
    w |= a64_reg(&o[1], v) << 16 | a64_reg(&o[0], v) << 5;
    break;
  case A_NEG: case A_MVN: case A_MOVR:
    w |= a64_reg(&o[1], v) << 16 | a64_reg(&o[0], v);
    break;
  case A_MOVSP:
    w |= a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_LOGI: case A_TSTI: {
    int64_t bits = a64_bitmask((uint64_t)a64_imm(&o[e->format == A_TSTI ? 1 : 2], v), wide ? 64 : 32);
    if (bits < 0) {
      snprintf(error, capacity, "line %u: %s: not a logical immediate", in->line, e->mnemonic);
      return false;
    }
    w |= (uint32_t)bits << 10;
    if (e->format == A_TSTI) w |= a64_reg(&o[0], v) << 5;
    else w |= a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  }
  case A_MOVW: {
    unsigned hw = in->count == 3 ? (unsigned)(o[2].imm / 16) : 0;
    w |= hw << 21 | (uint32_t)(a64_imm(&o[1], v) & 0xffff) << 5 | a64_reg(&o[0], v);
    break;
  }
  case A_MOVI: /* mov Rd, #imm16: movz */
    w |= (uint32_t)(a64_imm(&o[1], v) & 0xffff) << 5 | a64_reg(&o[0], v);
    break;
  case A_SHIFTI: {
    unsigned bits = wide ? 64 : 32, s = (unsigned)a64_imm(&o[2], v) & (bits - 1);
    bool left = !(w & 1);
    w &= ~1u;
    unsigned immr = left ? (bits - s) % bits : s, imms = left ? bits - 1 - s : bits - 1;
    w |= (wide ? 1u << 22 : 0) | immr << 16 | imms << 10 | a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  }
  case A_BFM:
    w |= (wide ? 1u << 22 : 0) | (uint32_t)(a64_imm(&o[2], v) & 63) << 16 | (uint32_t)(a64_imm(&o[3], v) & 63) << 10 |
         a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_EXTEND:
    w |= a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_CSEL:
    w |= a64_reg(&o[2], v) << 16 | (uint32_t)(o[3].label - 1) << 12 | a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_CSET:
    w |= ((uint32_t)(o[1].label - 1) ^ 1) << 12 | a64_reg(&o[0], v);
    break;
  case A_B: case A_BCOND: case A_CBZ: case A_TBZ: {
    const AsmOperand *target = &o[in->count - 1];
    if (target->kind != ASM_OPERAND_LABEL) {
      int64_t addend = target->addend;
      const char *symbol = target->kind == ASM_OPERAND_HOLE ? v[target->hole].symbol : target->symbol;
      if (!asm_fixup(out, (uint32_t)out->count, (w >> 31) ? ASM_RELOC_A64_CALL26 : ASM_RELOC_A64_JUMP26, symbol, addend))
        return false;
      break;
    }
    if (!label_known || label % 4) {
      snprintf(error, capacity, "line %u: %s needs a label in the block", in->line, e->mnemonic);
      return false;
    }
    int64_t words = label / 4;
    if (e->format == A_B) w |= (uint32_t)words & 0x3ffffff;
    else if (e->format == A_TBZ) {
      unsigned bit = (unsigned)a64_imm(&o[1], v);
      w |= (bit >> 5) << 31 | (bit & 31) << 19 | ((uint32_t)words & 0x3fff) << 5 | a64_reg(&o[0], v);
    } else {
      w |= ((uint32_t)words & 0x7ffff) << 5;
      if (e->format == A_CBZ) w |= a64_reg(&o[0], v);
    }
    break;
  }
  case A_BR:
    w |= a64_reg(&o[0], v) << 5;
    break;
  case A_RET0: case A_FIXED:
    break;
  case A_LDST: {
    int64_t disp = a64_disp(&o[1], v);
    unsigned scale = e->extra;
    if (disp >= 0 && !(disp % (1 << scale)) && disp / (1 << scale) < 4096)
      w |= (uint32_t)(disp >> scale) << 10;
    else /* ldur/stur: same size and opc, unscaled */
      w = (w & ~0x01000000u) | ((uint32_t)disp & 511) << 12;
    w |= a64_base(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  }
  case A_LDSTPRE: case A_LDSTPOST: {
    int64_t disp = e->format == A_LDSTPRE ? a64_disp(&o[1], v) : a64_imm(&o[2], v);
    w = (w & ~0x01000000u) | ((uint32_t)disp & 511) << 12 | (e->format == A_LDSTPRE ? 3u : 1u) << 10;
    w |= a64_base(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  }
  case A_LDSTREG: {
    unsigned shift = o[1].scale ? 1 : 0;
    w = (w & ~0x01000000u) | 1u << 21 | 2u << 10 | (unsigned)o[1].index << 16 | 3u << 13 | shift << 12;
    w |= a64_base(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  }
  case A_LDP: case A_LDPPRE: case A_LDPPOST: {
    int64_t disp = e->format == A_LDPPOST ? a64_imm(&o[3], v) : a64_disp(&o[2], v);
    w |= ((uint32_t)(disp >> e->extra) & 127) << 15 | a64_reg(&o[1], v) << 10 | a64_base(&o[2], v) << 5 |
         a64_reg(&o[0], v);
    break;
  }
  case A_EXCL_LOAD: case A_ACQ:
    w |= a64_base(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_EXCL_STORE:
    w |= a64_reg(&o[0], v) << 16 | a64_base(&o[2], v) << 5 | a64_reg(&o[1], v);
    break;
  case A_SIMD3: {
    unsigned sz = e->extra == 1 ? (o[0].scale == A64_ARR_2D ? 1u : 0u) : (unsigned)(o[0].scale - 1);
    w |= sz << 22 | a64_reg(&o[2], v) << 16 | a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  }
  case A_SIMD2: {
    unsigned sz = e->extra == 1 ? (o[0].scale == A64_ARR_2D ? 1u : 0u) : (unsigned)(o[0].scale - 1);
    w |= sz << 22 | a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  }
  case A_SIMD3_FIXED:
    w |= a64_reg(&o[2], v) << 16 | a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_SIMD2_FIXED:
    w |= a64_reg(&o[1], v) << 5 | a64_reg(&o[0], v);
    break;
  case A_BARRIER:
    w |= (uint32_t)(o[0].kind == ASM_OPERAND_IMM ? o[0].imm : o[0].reg) << 8;
    break;
  case A_MRS: {
    unsigned s = (unsigned)o[1].imm;
    w |= ((s >> 14) & 1) << 19 | (s & 0x3fff) << 5 | a64_reg(&o[0], v);
    break;
  }
  case A_MSR: {
    unsigned s = (unsigned)o[0].imm;
    w |= ((s >> 14) & 1) << 19 | (s & 0x3fff) << 5 | a64_reg(&o[1], v);
    break;
  }
  case A_SYS: {
    char name[32];
    asm_lower_word(o[0].symbol, strlen(o[0].symbol), name, sizeof(name));
    int k = a64_sysop(e->mnemonic, name, e->pattern[1] == 'X');
    if (k < 0) {
      snprintf(error, capacity, "line %u: unknown %s operation %s", in->line, e->mnemonic, name);
      return false;
    }
    w |= a64_sysops[k].op1 << 16 | a64_sysops[k].crn << 12 | a64_sysops[k].crm << 8 | a64_sysops[k].op2 << 5 |
         (a64_sysops[k].reg ? a64_reg(&o[1], v) : 31);
    break;
  }
  case A_MSRI: {
    unsigned field = (unsigned)o[0].index;
    w |= (field >> 3) << 16 | ((unsigned)a64_imm(&o[1], v) & 15) << 8 | (field & 7) << 5;
    break;
  }
  case A_EXC:
    w |= (uint32_t)(a64_imm(&o[0], v) & 0xffff) << 5;
    break;
  case A_ADR: {
    const AsmOperand *target = &o[1];
    if (target->kind == ASM_OPERAND_LABEL && (w >> 31) == 0) {
      if (!label_known) {
        snprintf(error, capacity, "line %u: adr needs a label in the block", in->line);
        return false;
      }
      w |= ((uint32_t)label & 3) << 29 | (((uint32_t)label >> 2) & 0x7ffff) << 5;
    } else {
      const char *symbol = target->kind == ASM_OPERAND_HOLE ? v[target->hole].symbol : target->symbol;
      if (!asm_fixup(out, (uint32_t)out->count, ASM_RELOC_A64_ADR_PAGE21, symbol, target->addend)) return false;
    }
    w |= a64_reg(&o[0], v);
    break;
  }
  default:
    snprintf(error, capacity, "line %u: %s cannot be encoded", in->line, e->mnemonic);
    return false;
  }
  asm_emit32(out, w);
  return true;
}

/* Mask of the bits an entry's operands set, for decoding. */
static uint32_t a64_mask(const AsmEntry *e) {
  switch (e->format) {
  case A_ADDI: return 0xffc00000;
  case A_ADDR: case A_LOGR: return 0xffe0fc00;
  case A_LOGI: return 0xff800000;
  case A_MOVW: return 0xff800000;
  case A_MSRI: return 0xfff8f01f;
  case A_DP2: return 0xffe0fc00;
  case A_DP3: return 0xffe08000;
  case A_MULH: return 0xffe0fc00;
  case A_BFM: return 0xff800000;
  case A_CSEL: return 0xffe00c00;
  case A_B: return 0xfc000000;
  case A_BCOND: return 0xff00001f;
  case A_CBZ: return 0xff000000;
  case A_TBZ: return 0x7f000000;
  case A_BR: return 0xfffffc1f;
  case A_RET0: case A_FIXED: return 0xffffffff;
  case A_LDST: return 0xffc00000;
  case A_EXCL_LOAD: case A_ACQ: return 0xfffffc00;
  case A_EXCL_STORE: return 0xffe0fc00;
  case A_BARRIER: return 0xfffff0ff;
  case A_MRS: case A_MSR: return 0xfff00000;
  case A_SYS: return 0xfff80000;
  case A_EXC: return 0xffe0001f;
  case A_ADR: return 0x9f000000;
  case A_LDP: case A_LDPPRE: case A_LDPPOST: return 0xffc00000;
  case A_SIMD3: return e->extra == 1 ? 0xffa0fc00u : 0xff20fc00u;
  case A_SIMD2: return e->extra == 1 ? 0xffbffc00u : 0xff3ffc00u;
  case A_SIMD3_FIXED: return 0xffe0fc00u;
  case A_SIMD2_FIXED: return 0xfffffc00u;
  default: return 0;
  }
}
size_t asm_a64_disassemble(const unsigned char *bytes, size_t size, uint64_t address, char *text, size_t capacity) {
  if (size < 4) return 0;
  uint32_t w = (uint32_t)bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
  unsigned rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31, ra = (w >> 10) & 31;
  bool sf = w >> 31;
  unsigned width = sf ? 64 : 32;
#define R(n, wd) asm_a64_register_name((int)(n), wd)
#define RSP(n, wd) asm_a64_register_name((n) == 31 ? A64_SP : (int)(n), wd)
  /* Loads and stores other than the unsigned-offset form: unscaled,
     pre/post-index and register offset share its size and opc bits. */
  if ((w & 0x3b000000u) == 0x38000000u) {
    uint32_t base = (w & 0xffc00000u) | 0x01000000u;
    for (size_t i = 0; i < sizeof(a64_table) / sizeof(*a64_table); ++i) {
      const AsmEntry *e = &a64_table[i];
      if (e->format != A_LDST || e->opcode != base) continue;
      unsigned bits = e->width == 64 ? 64 : 32;
      char rt_buf[8];
      const char *rt = e->width == 128 ? (snprintf(rt_buf, sizeof(rt_buf), "q%u", rd), rt_buf) : R(rd, bits);
      int64_t imm9 = (int64_t)((int32_t)(((w >> 12) & 511) << 23) >> 23);
      unsigned kind = (w >> 10) & 3;
      if ((w >> 21) & 1) {
        if (kind != 2 || ((w >> 13) & 7) != 3) return 0;
        if ((w >> 12) & 1)
          snprintf(text, capacity, "%s %s, [%s, %s, lsl #%u]", e->mnemonic, rt, RSP(rn, 64), R(rm, 64), e->extra);
        else snprintf(text, capacity, "%s %s, [%s, %s]", e->mnemonic, rt, RSP(rn, 64), R(rm, 64));
      } else if (kind == 0) snprintf(text, capacity, "%s %s, [%s, #%lld]", e->mnemonic, rt, RSP(rn, 64), (long long)imm9);
      else if (kind == 3) snprintf(text, capacity, "%s %s, [%s, #%lld]!", e->mnemonic, rt, RSP(rn, 64), (long long)imm9);
      else if (kind == 1) snprintf(text, capacity, "%s %s, [%s], #%lld", e->mnemonic, rt, RSP(rn, 64), (long long)imm9);
      else return 0;
      return 4;
    }
    return 0;
  }
  /* Logical immediates: decode N:immr:imms back to the value. */
  if ((w & 0x1f800000u) == 0x12000000u) {
    unsigned nbit = (w >> 22) & 1, immr = (w >> 16) & 63, imms = (w >> 10) & 63;
    unsigned combined = nbit << 6 | (~imms & 63);
    unsigned length = 0;
    for (unsigned b = 0; b < 7; ++b) if (combined >> b & 1) length = b;
    if (!length) return 0;
    unsigned size = 1u << length, levels = size - 1, s_ = imms & levels, r_ = immr & levels;
    if (s_ == levels) return 0;
    uint64_t pattern = (UINT64_C(1) << (s_ + 1)) - 1;
    if (r_) pattern = ((pattern >> r_) | (pattern << (size - r_))) & (size == 64 ? UINT64_MAX : (UINT64_C(1) << size) - 1);
    uint64_t value = 0;
    for (unsigned at = 0; at < 64; at += size) value |= pattern << at;
    if (!sf) value &= 0xffffffffu;
    static const char *const names[4] = {"and", "orr", "eor", "ands"};
    unsigned opc = (w >> 29) & 3;
    if (opc == 3 && rd == 31) snprintf(text, capacity, "tst %s, #0x%llx", R(rn, width), (unsigned long long)value);
    else snprintf(text, capacity, "%s %s, %s, #0x%llx", names[opc], opc == 3 ? R(rd, width) : RSP(rd, width), R(rn, width),
                  (unsigned long long)value);
    return 4;
  }
  for (size_t i = 0; i < sizeof(a64_table) / sizeof(*a64_table); ++i) {
    const AsmEntry *e = &a64_table[i];
    uint32_t mask = a64_mask(e);
    if (!mask || (w & mask) != (e->opcode & mask)) continue;
    const char *m = e->mnemonic;
    switch (e->format) {
    case A_ADDI:
      if ((w >> 22) & 1) continue;
      snprintf(text, capacity, "%s %s, %s, #%u", m, (w & 0x20000000u) ? R(rd, width) : RSP(rd, width), RSP(rn, width),
               (w >> 10) & 4095);
      return 4;
    case A_ADDR: case A_LOGR:
      snprintf(text, capacity, "%s %s, %s, %s", m, R(rd, width), R(rn, width), R(rm, width));
      return 4;
    case A_LOGI: continue;
    case A_MOVW:
      if (strchr(e->pattern, 'H') && (w & 0x80000000u) == (e->opcode & 0x80000000u)) {
        snprintf(text, capacity, "%s %s, #%u, lsl #%u", m, R(rd, width), (w >> 5) & 0xffff, ((w >> 21) & 3) * 16);
        return 4;
      }
      continue;
    case A_DP2: case A_MULH:
      snprintf(text, capacity, "%s %s, %s, %s", m, R(rd, width), R(rn, width), R(rm, width));
      return 4;
    case A_DP3:
      snprintf(text, capacity, "%s %s, %s, %s, %s", m, R(rd, width), R(rn, width), R(rm, width), R(ra, width));
      return 4;
    case A_BFM:
      if (((w >> 22) & 1) != sf) continue;
      snprintf(text, capacity, "%s %s, %s, #%u, #%u", m, R(rd, width), R(rn, width), (w >> 16) & 63, (w >> 10) & 63);
      return 4;
    case A_CSEL:
      snprintf(text, capacity, "%s %s, %s, %s, %s", m, R(rd, width), R(rn, width), R(rm, width),
               a64_conditions[(w >> 12) & 15]);
      return 4;
    case A_B: {
      int64_t offset = (int64_t)((int32_t)(w << 6) >> 6) * 4;
      snprintf(text, capacity, "%s 0x%llx", m, (unsigned long long)(address + (uint64_t)offset));
      return 4;
    }
    case A_BCOND: case A_CBZ: {
      int64_t offset = (int64_t)((int32_t)((w >> 5) << 13) >> 13) * 4;
      if (e->format == A_CBZ)
        snprintf(text, capacity, "%s %s, 0x%llx", m, R(rd, width), (unsigned long long)(address + (uint64_t)offset));
      else snprintf(text, capacity, "%s 0x%llx", m, (unsigned long long)(address + (uint64_t)offset));
      return 4;
    }
    case A_TBZ: {
      int64_t offset = (int64_t)((int32_t)(((w >> 5) & 0x3fff) << 18) >> 18) * 4;
      unsigned bit = (w >> 31) << 5 | ((w >> 19) & 31);
      snprintf(text, capacity, "%s %s, #%u, 0x%llx", m, R(rd, bit >= 32 ? 64 : 32), bit,
               (unsigned long long)(address + (uint64_t)offset));
      return 4;
    }
    case A_BR:
      snprintf(text, capacity, "%s %s", m, R(rn, 64));
      return 4;
    case A_RET0: case A_FIXED:
      snprintf(text, capacity, "%s", m);
      return 4;
    case A_LDST: {
      unsigned scale = e->extra, bits = e->width == 64 ? 64 : 32;
      char rt_buf[8];
      const char *rt = e->width == 128 ? (snprintf(rt_buf, sizeof(rt_buf), "q%u", rd), rt_buf) : R(rd, bits);
      snprintf(text, capacity, "%s %s, [%s, #%u]", m, rt, RSP(rn, 64), ((w >> 10) & 4095) << scale);
      return 4;
    }
    case A_EXCL_LOAD: case A_ACQ:
      snprintf(text, capacity, "%s %s, [%s]", m, R(rd, e->width == 64 ? 64 : 32), RSP(rn, 64));
      return 4;
    case A_EXCL_STORE:
      snprintf(text, capacity, "%s %s, %s, [%s]", m, R(rm, 32), R(rd, e->width == 64 ? 64 : 32), RSP(rn, 64));
      return 4;
    case A_BARRIER: {
      unsigned option = (w >> 8) & 15;
      const char *name = NULL;
      for (size_t k = 0; k < sizeof(a64_barriers) / sizeof(*a64_barriers); ++k)
        if (a64_barriers[k].value == option && (strcmp(m, "isb") || option == 15)) name = a64_barriers[k].name;
      if (name) snprintf(text, capacity, "%s %s", m, name);
      else snprintf(text, capacity, "%s #%u", m, option);
      return 4;
    }
    case A_MRS: case A_MSR: {
      unsigned op0 = 2 + ((w >> 19) & 1), op1 = (w >> 16) & 7, crn = (w >> 12) & 15, crm = (w >> 8) & 15, op2 = (w >> 5) & 7;
      char name[32];
      snprintf(name, sizeof(name), "s%u_%u_c%u_c%u_%u", op0, op1, crn, crm, op2);
      for (size_t k = 0; k < sizeof(a64_sysregs) / sizeof(*a64_sysregs); ++k)
        if (a64_sysregs[k].op0 == op0 && a64_sysregs[k].op1 == op1 && a64_sysregs[k].crn == crn &&
            a64_sysregs[k].crm == crm && a64_sysregs[k].op2 == op2)
          snprintf(name, sizeof(name), "%s", a64_sysregs[k].name);
      if (e->format == A_MRS) snprintf(text, capacity, "mrs %s, %s", R(rd, 64), name);
      else snprintf(text, capacity, "msr %s, %s", name, R(rd, 64));
      return 4;
    }
    case A_EXC:
      snprintf(text, capacity, "%s #0x%x", m, (w >> 5) & 0xffff);
      return 4;
    case A_SYS: {
      unsigned op1 = (w >> 16) & 7, crn = (w >> 12) & 15, crm = (w >> 8) & 15, op2 = (w >> 5) & 7;
      bool reg = e->pattern[1] == 'X';
      for (size_t k = 0; k < sizeof(a64_sysops) / sizeof(*a64_sysops); ++k) {
        if (strcmp(a64_sysops[k].mnemonic, m) || a64_sysops[k].reg != reg || a64_sysops[k].op1 != op1 ||
            a64_sysops[k].crn != crn || a64_sysops[k].crm != crm || a64_sysops[k].op2 != op2)
          continue;
        if (!reg && rd != 31) break;
        if (reg) snprintf(text, capacity, "%s %s, %s", m, a64_sysops[k].name, R(rd, 64));
        else snprintf(text, capacity, "%s %s", m, a64_sysops[k].name);
        return 4;
      }
      continue;
    }
    case A_MSRI: {
      unsigned op1 = (w >> 16) & 7, op2 = (w >> 5) & 7;
      for (size_t k = 0; k < sizeof(a64_pstate) / sizeof(*a64_pstate); ++k)
        if (a64_pstate[k].op1 == op1 && a64_pstate[k].op2 == op2) {
          snprintf(text, capacity, "msr %s, #%u", a64_pstate[k].name, (w >> 8) & 15);
          return 4;
        }
      return 0;
    }
    case A_LDP: case A_LDPPRE: case A_LDPPOST: {
      int64_t disp = (int64_t)((uint64_t)(int64_t)((int32_t)(((w >> 15) & 127u) << 25) >> 25) << e->extra);
      unsigned bits = e->width;
      unsigned rt2 = (w >> 10) & 31;
      if (e->format == A_LDP)
        snprintf(text, capacity, "%s %s, %s, [%s, #%lld]", m, R(rd, bits), R(rt2, bits), RSP(rn, 64), (long long)disp);
      else if (e->format == A_LDPPRE)
        snprintf(text, capacity, "%s %s, %s, [%s, #%lld]!", m, R(rd, bits), R(rt2, bits), RSP(rn, 64), (long long)disp);
      else snprintf(text, capacity, "%s %s, %s, [%s], #%lld", m, R(rd, bits), R(rt2, bits), RSP(rn, 64), (long long)disp);
      return 4;
    }
    case A_SIMD3: case A_SIMD2: {
      static const char *const int_arrs[4] = {".16b", ".8h", ".4s", ".2d"};
      unsigned sz = e->extra == 1 ? ((w >> 22) & 1) : ((w >> 22) & 3);
      if (e->extra == 2 && sz == 3) continue;
      const char *arr = e->extra == 1 ? (sz ? ".2d" : ".4s") : int_arrs[sz];
      if (e->format == A_SIMD3)
        snprintf(text, capacity, "%s v%u%s, v%u%s, v%u%s", m, rd, arr, rn, arr, rm, arr);
      else
        snprintf(text, capacity, "%s v%u%s, v%u%s", m, rd, arr, rn, arr);
      return 4;
    }
    case A_SIMD3_FIXED: case A_SIMD2_FIXED: {
      char op0[16], op1[16], op2[16];
      unsigned regs[3] = {rd, rn, rm};
      char *outs[3] = {op0, op1, op2};
      unsigned nops = e->format == A_SIMD3_FIXED ? 3u : 2u;
      for (unsigned k = 0; k < nops; ++k) {
        char pk = e->pattern[k];
        if (pk == 'V') snprintf(outs[k], 16, "q%u", regs[k]);
        else {
          const char *arr = pk == 'Z' ? ".16b" : pk == 'J' ? ".4s" : pk == 'U' ? ".1q" : pk == 'E' ? ".1d" : ".2d";
          snprintf(outs[k], 16, "v%u%s", regs[k], arr);
        }
      }
      if (nops == 3) snprintf(text, capacity, "%s %s, %s, %s", m, op0, op1, op2);
      else snprintf(text, capacity, "%s %s, %s", m, op0, op1);
      return 4;
    }
    default:
      continue;
    }
  }
#undef R
#undef RSP
  return 0;
}
const ArchOps asm_a64_ops = {a64_operand, a64_match, a64_size, a64_encode, a64_table,
                                sizeof(a64_table) / sizeof(*a64_table), '\0', A64_SP};
