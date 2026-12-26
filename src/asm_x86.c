#include "asm_internal.h"

/* x86-64 in Intel syntax: integer instructions, the SSE2 scalar subset the
   backends emit, and the system instructions ring-0 code needs. Pattern
   letters (the entry's width applies to r, E, A, i):
     r   general register           E   register or memory ("dword ptr [..]")
     m   memory of the entry width  M   memory of any size (lea, lgdt, invlpg)
     i   immediate of the width     b   immediate that fits in a signed byte
     u   unsigned byte immediate    q   64-bit immediate (movabs)
     1   the constant 1 (shift by one)
     A   the accumulator (al/ax/eax/rax)   C  cl   D  dx
     K   control register cr0-cr8   L   call/jmp target (label or symbol)
     J   branch label               x   xmm register   X  xmm or memory
     g   32/64-bit register for SSE conversions (width from the entry)
     8   byte register or memory (movzx/movsx source, setcc)
     6   word register or memory (movzx/movsx source, ltr) */
enum {
  X_FIXED, X_RM, X_MR, X_MI, X_M, X_O, X_OI, X_AI, X_JCC, X_JMP, X_CALL, X_PUSHI, X_IMUL3, X_SHIFT1, X_CR, X_SSE,
  X_SSE_STORE, X_SSE_IMM, X_VEX, X_INOUT, X_XCHG
};
/* extra: low 3 bits the ModRM digit; flags above. */
#define XD 0x8u          /* has a /digit */
#define X66 0x10u        /* 66 prefix (16-bit operand or SSE) */
#define XF2 0x20u
#define XF3 0x40u
#define XW 0x80u         /* REX.W */
#define XDEF64 0x100u    /* default 64-bit operand (push, call r/m) */
#define XL1 0x000u
#define XL2 0x200u       /* opcode length 2 (0F xx) */
#define XL3 0x400u       /* opcode length 3 (0F 38 xx, 0F 3A xx) */
#define XIB 0x800u       /* SSE/VEX entry with a trailing imm8 */
#define XRIGHT 0x1000u   /* in/out: port operand on the right (in) */
#define XV1 0x2000u      /* VEX map 1 (0F) */
#define XV2 0x4000u      /* VEX map 2 (0F 38) */
#define XV3 0x6000u      /* VEX map 3 (0F 3A) */
#define XVL 0x8000u      /* VEX.L = 1 (256-bit ymm) */
#define XV_STORE 0x10000u /* VEX memory store: m, y (vvvv=0) */
#define XV_2OP 0x20000u   /* VEX 2-operand load/move: y, Y (vvvv=0) */
#define RAX 1u
#define RCX 2u
#define RDX 4u
#define RBX 8u
#define XE(m, p, a, fmt, op, ex, w, mem, flow, rd, wr) {m, p, a, fmt, op, ex, mem, flow, rd, wr, w, false}
/* add/or/adc/sbb/and/sub/xor/cmp: n is the operation number */
#define XALU(m, n, a2) \
  XE(m, "Er", a2, X_MR, (n) * 8 + 0, 0, 8, 0, 0, 0, 0), XE(m, "Er", a2, X_MR, (n) * 8 + 1, X66, 16, 0, 0, 0, 0), \
  XE(m, "Er", a2, X_MR, (n) * 8 + 1, 0, 32, 0, 0, 0, 0), XE(m, "Er", a2, X_MR, (n) * 8 + 1, XW, 64, 0, 0, 0, 0), \
  XE(m, "rE", a2, X_RM, (n) * 8 + 2, 0, 8, 0, 0, 0, 0), XE(m, "rE", a2, X_RM, (n) * 8 + 3, X66, 16, 0, 0, 0, 0), \
  XE(m, "rE", a2, X_RM, (n) * 8 + 3, 0, 32, 0, 0, 0, 0), XE(m, "rE", a2, X_RM, (n) * 8 + 3, XW, 64, 0, 0, 0, 0), \
  XE(m, "Ai", a2 "", X_AI, (n) * 8 + 4, 0, 8, 0, 0, 0, 0), \
  XE(m, "Eb", a2, X_MI, 0x83, XD | (n), 16, 0, 0, 0, 0) /* 66 added by width */, \
  XE(m, "Eb", a2, X_MI, 0x83, XD | (n), 32, 0, 0, 0, 0), XE(m, "Eb", a2, X_MI, 0x83, XD | XW | (n), 64, 0, 0, 0, 0), \
  XE(m, "Ai", a2, X_AI, (n) * 8 + 5, X66, 16, 0, 0, 0, 0), XE(m, "Ai", a2, X_AI, (n) * 8 + 5, 0, 32, 0, 0, 0, 0), \
  XE(m, "Ai", a2, X_AI, (n) * 8 + 5, XW, 64, 0, 0, 0, 0), \
  XE(m, "Ei", a2, X_MI, 0x80, XD | (n), 8, 0, 0, 0, 0), XE(m, "Ei", a2, X_MI, 0x81, XD | X66 | (n), 16, 0, 0, 0, 0), \
  XE(m, "Ei", a2, X_MI, 0x81, XD | (n), 32, 0, 0, 0, 0), XE(m, "Ei", a2, X_MI, 0x81, XD | XW | (n), 64, 0, 0, 0, 0)
/* one-operand r/m group (F6/F7 or FE/FF /n) */
#define XUNARY(m, op8, op, n, a, rd, wr) \
  XE(m, "E", a, X_M, op8, XD | (n), 8, 0, 0, rd, wr), XE(m, "E", a, X_M, op, XD | X66 | (n), 16, 0, 0, rd, wr), \
  XE(m, "E", a, X_M, op, XD | (n), 32, 0, 0, rd, wr), XE(m, "E", a, X_M, op, XD | XW | (n), 64, 0, 0, rd, wr)
#define XSHIFT(m, n) \
  XE(m, "E1", "x-", X_SHIFT1, 0xd0, XD | (n), 8, 0, 0, 0, 0), XE(m, "E1", "x-", X_SHIFT1, 0xd1, XD | X66 | (n), 16, 0, 0, 0, 0), \
  XE(m, "E1", "x-", X_SHIFT1, 0xd1, XD | (n), 32, 0, 0, 0, 0), XE(m, "E1", "x-", X_SHIFT1, 0xd1, XD | XW | (n), 64, 0, 0, 0, 0), \
  XE(m, "Eu", "x-", X_MI, 0xc0, XD | (n), 8, 0, 0, 0, 0), XE(m, "Eu", "x-", X_MI, 0xc1, XD | X66 | (n), 16, 0, 0, 0, 0), \
  XE(m, "Eu", "x-", X_MI, 0xc1, XD | (n), 32, 0, 0, 0, 0), XE(m, "Eu", "x-", X_MI, 0xc1, XD | XW | (n), 64, 0, 0, 0, 0), \
  XE(m, "EC", "xr", X_M, 0xd2, XD | (n), 8, 0, 0, RCX, 0), XE(m, "EC", "xr", X_M, 0xd3, XD | X66 | (n), 16, 0, 0, RCX, 0), \
  XE(m, "EC", "xr", X_M, 0xd3, XD | (n), 32, 0, 0, RCX, 0), XE(m, "EC", "xr", X_M, 0xd3, XD | XW | (n), 64, 0, 0, RCX, 0)
#define XRM3(m, p, a, op, ex) XE(m, p, a, X_RM, op, (ex) | X66, 16, 0, 0, 0, 0), XE(m, p, a, X_RM, op, ex, 32, 0, 0, 0, 0), \
  XE(m, p, a, X_RM, op, (ex) | XW, 64, 0, 0, 0, 0)
#define XCC(m, cc) XE("j" m, "J", "-", X_JCC, 0x70 + (cc), 0, 0, 0, ASM_FLOW_BRANCH, 0, 0), \
  XE("set" m, "8", "w", X_M, 0x0f90 + (cc), XL2 | XD, 8, 0, 0, 0, 0), \
  XRM3("cmov" m, "rE", "xr", 0x0f40 + (cc), XL2)
#define XSSE(m, pfx, op, p, a) XE(m, p, a, X_SSE, 0x0f00 | (op), XL2 | (pfx), 0, 0, 0, 0, 0)

static const AsmEntry x86_table[] = {
  XALU("add", 0, "xr"), XALU("or", 1, "xr"), XALU("adc", 2, "xr"), XALU("sbb", 3, "xr"), XALU("and", 4, "xr"),
  XALU("sub", 5, "xr"), XALU("xor", 6, "xr"), XALU("cmp", 7, "rr"),
  XE("test", "Er", "rr", X_MR, 0x84, 0, 8, 0, 0, 0, 0), XE("test", "Er", "rr", X_MR, 0x85, X66, 16, 0, 0, 0, 0),
  XE("test", "Er", "rr", X_MR, 0x85, 0, 32, 0, 0, 0, 0), XE("test", "Er", "rr", X_MR, 0x85, XW, 64, 0, 0, 0, 0),
  XE("test", "Ai", "r-", X_AI, 0xa8, 0, 8, 0, 0, 0, 0), XE("test", "Ai", "r-", X_AI, 0xa9, X66, 16, 0, 0, 0, 0),
  XE("test", "Ai", "r-", X_AI, 0xa9, 0, 32, 0, 0, 0, 0), XE("test", "Ai", "r-", X_AI, 0xa9, XW, 64, 0, 0, 0, 0),
  XE("test", "Ei", "r-", X_MI, 0xf6, XD | 0, 8, 0, 0, 0, 0), XE("test", "Ei", "r-", X_MI, 0xf7, XD | X66, 16, 0, 0, 0, 0),
  XE("test", "Ei", "r-", X_MI, 0xf7, XD, 32, 0, 0, 0, 0), XE("test", "Ei", "r-", X_MI, 0xf7, XD | XW, 64, 0, 0, 0, 0),
  /* mov */
  XE("mov", "Er", "wr", X_MR, 0x88, 0, 8, 0, 0, 0, 0), XE("mov", "Er", "wr", X_MR, 0x89, X66, 16, 0, 0, 0, 0),
  XE("mov", "Er", "wr", X_MR, 0x89, 0, 32, 0, 0, 0, 0), XE("mov", "Er", "wr", X_MR, 0x89, XW, 64, 0, 0, 0, 0),
  XE("mov", "rE", "wr", X_RM, 0x8a, 0, 8, 0, 0, 0, 0), XE("mov", "rE", "wr", X_RM, 0x8b, X66, 16, 0, 0, 0, 0),
  XE("mov", "rE", "wr", X_RM, 0x8b, 0, 32, 0, 0, 0, 0), XE("mov", "rE", "wr", X_RM, 0x8b, XW, 64, 0, 0, 0, 0),
  XE("mov", "ri", "w-", X_OI, 0xb0, 0, 8, 0, 0, 0, 0), XE("mov", "ri", "w-", X_OI, 0xb8, X66, 16, 0, 0, 0, 0),
  XE("mov", "ri", "w-", X_OI, 0xb8, 0, 32, 0, 0, 0, 0),
  XE("mov", "Ei", "w-", X_MI, 0xc6, XD, 8, 0, 0, 0, 0), XE("mov", "Ei", "w-", X_MI, 0xc7, XD | X66, 16, 0, 0, 0, 0),
  XE("mov", "Ei", "w-", X_MI, 0xc7, XD, 32, 0, 0, 0, 0), XE("mov", "Ei", "w-", X_MI, 0xc7, XD | XW, 64, 0, 0, 0, 0),
  XE("mov", "rq", "w-", X_OI, 0xb8, XW, 64, 0, 0, 0, 0), XE("movabs", "rq", "w-", X_OI, 0xb8, XW, 64, 0, 0, 0, 0),
  XE("mov", "rK", "w-", X_CR, 0x0f20, XL2, 64, 0, 0, 0, 0), XE("mov", "Kr", "-r", X_CR, 0x0f22, XL2, 64, 0, 0, 0, 0),
  /* Segment registers: mov r, sreg (8c) and mov sreg, r (8e). */
  XE("mov", "rS", "w-", X_CR, 0x8c, 0, 32, 0, 0, 0, 0), XE("mov", "rS", "w-", X_CR, 0x8c, XW, 64, 0, 0, 0, 0),
  XE("mov", "rS", "w-", X_CR, 0x8c, 0, 16, 0, 0, 0, 0), XE("mov", "Sr", "-r", X_CR, 0x8e, 0, 32, 0, 0, 0, 0),
  XE("movzx", "r8", "wr", X_RM, 0x0fb6, XL2 | X66, 16, 0, 0, 0, 0), XE("movzx", "r8", "wr", X_RM, 0x0fb6, XL2, 32, 0, 0, 0, 0),
  XE("movzx", "r8", "wr", X_RM, 0x0fb6, XL2 | XW, 64, 0, 0, 0, 0), XE("movzx", "r6", "wr", X_RM, 0x0fb7, XL2, 32, 0, 0, 0, 0),
  XE("movzx", "r6", "wr", X_RM, 0x0fb7, XL2 | XW, 64, 0, 0, 0, 0),
  XE("movsx", "r8", "wr", X_RM, 0x0fbe, XL2 | X66, 16, 0, 0, 0, 0), XE("movsx", "r8", "wr", X_RM, 0x0fbe, XL2, 32, 0, 0, 0, 0),
  XE("movsx", "r8", "wr", X_RM, 0x0fbe, XL2 | XW, 64, 0, 0, 0, 0), XE("movsx", "r6", "wr", X_RM, 0x0fbf, XL2, 32, 0, 0, 0, 0),
  XE("movsx", "r6", "wr", X_RM, 0x0fbf, XL2 | XW, 64, 0, 0, 0, 0),
  XE("movsxd", "r4", "wr", X_RM, 0x63, XW, 64, 0, 0, 0, 0),
  XE("lea", "rM", "w-", X_RM, 0x8d, X66, 16, 0, 0, 0, 0), XE("lea", "rM", "w-", X_RM, 0x8d, 0, 32, 0, 0, 0, 0),
  XE("lea", "rM", "w-", X_RM, 0x8d, XW, 64, 0, 0, 0, 0),
  XE("xchg", "Er", "xx", X_XCHG, 0x86, 0, 8, 0, 0, 0, 0), XE("xchg", "Er", "xx", X_XCHG, 0x87, X66, 16, 0, 0, 0, 0),
  XE("xchg", "Er", "xx", X_XCHG, 0x87, 0, 32, 0, 0, 0, 0), XE("xchg", "Er", "xx", X_XCHG, 0x87, XW, 64, 0, 0, 0, 0),
  XE("xadd", "Er", "xx", X_MR, 0x0fc0, XL2, 8, 0, 0, 0, 0), XE("xadd", "Er", "xx", X_MR, 0x0fc1, XL2 | X66, 16, 0, 0, 0, 0),
  XE("xadd", "Er", "xx", X_MR, 0x0fc1, XL2, 32, 0, 0, 0, 0), XE("xadd", "Er", "xx", X_MR, 0x0fc1, XL2 | XW, 64, 0, 0, 0, 0),
  XE("cmpxchg", "Er", "xr", X_MR, 0x0fb0, XL2, 8, 0, 0, RAX, RAX),
  XE("cmpxchg", "Er", "xr", X_MR, 0x0fb1, XL2 | X66, 16, 0, 0, RAX, RAX),
  XE("cmpxchg", "Er", "xr", X_MR, 0x0fb1, XL2, 32, 0, 0, RAX, RAX),
  XE("cmpxchg", "Er", "xr", X_MR, 0x0fb1, XL2 | XW, 64, 0, 0, RAX, RAX),
  XUNARY("not", 0xf6, 0xf7, 2, "x", 0, 0), XUNARY("neg", 0xf6, 0xf7, 3, "x", 0, 0),
  XUNARY("mul", 0xf6, 0xf7, 4, "r", RAX, RAX | RDX), XUNARY("imul", 0xf6, 0xf7, 5, "r", RAX, RAX | RDX),
  XUNARY("div", 0xf6, 0xf7, 6, "r", RAX | RDX, RAX | RDX), XUNARY("idiv", 0xf6, 0xf7, 7, "r", RAX | RDX, RAX | RDX),
  XUNARY("inc", 0xfe, 0xff, 0, "x", 0, 0), XUNARY("dec", 0xfe, 0xff, 1, "x", 0, 0),
  XRM3("imul", "rE", "xr", 0x0faf, XL2),
  XE("imul", "rEb", "wr-", X_IMUL3, 0x6b, X66, 16, 0, 0, 0, 0), XE("imul", "rEb", "wr-", X_IMUL3, 0x6b, 0, 32, 0, 0, 0, 0),
  XE("imul", "rEb", "wr-", X_IMUL3, 0x6b, XW, 64, 0, 0, 0, 0),
  XE("imul", "rEi", "wr-", X_IMUL3, 0x69, X66, 16, 0, 0, 0, 0), XE("imul", "rEi", "wr-", X_IMUL3, 0x69, 0, 32, 0, 0, 0, 0),
  XE("imul", "rEi", "wr-", X_IMUL3, 0x69, XW, 64, 0, 0, 0, 0),
  XSHIFT("rol", 0), XSHIFT("ror", 1), XSHIFT("shl", 4), XSHIFT("shr", 5), XSHIFT("sal", 4), XSHIFT("sar", 7),
  XRM3("bsf", "rE", "wr", 0x0fbc, XL2), XRM3("bsr", "rE", "wr", 0x0fbd, XL2),
  XRM3("tzcnt", "rE", "wr", 0x0fbc, XL2 | XF3), XRM3("lzcnt", "rE", "wr", 0x0fbd, XL2 | XF3),
  XRM3("popcnt", "rE", "wr", 0x0fb8, XL2 | XF3),
  XE("bswap", "r", "x", X_O, 0x0fc8, XL2, 32, 0, 0, 0, 0), XE("bswap", "r", "x", X_O, 0x0fc8, XL2 | XW, 64, 0, 0, 0, 0),
  XE("cdq", "", "", X_FIXED, 0x99, 0, 0, 0, 0, RAX, RDX), XE("cqo", "", "", X_FIXED, 0x99, XW, 0, 0, 0, RAX, RDX),
  XE("cdqe", "", "", X_FIXED, 0x98, XW, 0, 0, 0, RAX, RAX), XE("cwde", "", "", X_FIXED, 0x98, 0, 0, 0, 0, RAX, RAX),
  /* stack and control flow */
  XE("push", "r", "r", X_O, 0x50, XDEF64, 64, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("pop", "r", "w", X_O, 0x58, XDEF64, 64, ASM_MEMORY_READ, 0, 0, 0),
  XE("push", "b", "-", X_PUSHI, 0x6a, 0, 0, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("push", "i", "-", X_PUSHI, 0x68, 0, 32, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("push", "m", "r", X_M, 0xff, XD | XDEF64 | 6, 64, ASM_MEMORY_READ_WRITE, 0, 0, 0),
  XE("pop", "m", "w", X_M, 0x8f, XD | XDEF64 | 0, 64, ASM_MEMORY_READ_WRITE, 0, 0, 0),
  XE("pushfq", "", "", X_FIXED, 0x9c, 0, 0, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("popfq", "", "", X_FIXED, 0x9d, 0, 0, ASM_MEMORY_READ, 0, 0, 0),
  XE("call", "L", "-", X_CALL, 0xe8, 0, 0, 0, ASM_FLOW_CALL, 0, 0),
  XE("call", "E", "r", X_M, 0xff, XD | XDEF64 | 2, 64, 0, ASM_FLOW_CALL, 0, 0),
  XE("jmp", "J", "-", X_JMP, 0xeb, 0, 0, 0, ASM_FLOW_JUMP, 0, 0),
  XE("jmp", "L", "-", X_CALL, 0xe9, 0, 0, 0, ASM_FLOW_END, 0, 0),
  XE("jmp", "E", "r", X_M, 0xff, XD | XDEF64 | 4, 64, 0, ASM_FLOW_END, 0, 0),
  XE("ret", "", "", X_FIXED, 0xc3, 0, 0, 0, ASM_FLOW_END, 0, 0),
  XE("iretq", "", "", X_FIXED, 0xcf, XW, 0, 0, ASM_FLOW_END, 0, 0),
  XE("sysretq", "", "", X_FIXED, 0x0f07, XL2 | XW, 0, 0, ASM_FLOW_END, 0, 0),
  /* Linux's result is in rax; rcx and r11 hold the return address and
     flags. Other kernels write more: see asm_kernel_writes. */
  XE("syscall", "", "", X_FIXED, 0x0f05, XL2, 0, ASM_MEMORY_READ_WRITE, 0, 0, RAX | RCX | 0x800u),
  XE("leave", "", "", X_FIXED, 0xc9, 0, 0, ASM_MEMORY_READ, 0, 0, 0),
  XCC("o", 0), XCC("no", 1), XCC("b", 2), XCC("ae", 3), XCC("e", 4), XCC("ne", 5), XCC("be", 6), XCC("a", 7),
  XCC("s", 8), XCC("ns", 9), XCC("p", 10), XCC("np", 11), XCC("l", 12), XCC("ge", 13), XCC("le", 14), XCC("g", 15),
  XE("jc", "J", "-", X_JCC, 0x72, 0, 0, 0, ASM_FLOW_BRANCH, 0, 0), XE("jnc", "J", "-", X_JCC, 0x73, 0, 0, 0, ASM_FLOW_BRANCH, 0, 0),
  XE("jz", "J", "-", X_JCC, 0x74, 0, 0, 0, ASM_FLOW_BRANCH, 0, 0), XE("jnz", "J", "-", X_JCC, 0x75, 0, 0, 0, ASM_FLOW_BRANCH, 0, 0),
  /* system */
  XE("in", "Au", "w-", X_INOUT, 0xe4, XRIGHT, 8, 0, 0, 0, 0), XE("in", "Au", "w-", X_INOUT, 0xe5, XRIGHT | X66, 16, 0, 0, 0, 0),
  XE("in", "Au", "w-", X_INOUT, 0xe5, XRIGHT, 32, 0, 0, 0, 0),
  XE("in", "AD", "wr", X_INOUT, 0xec, XRIGHT, 8, 0, 0, 0, 0), XE("in", "AD", "wr", X_INOUT, 0xed, XRIGHT | X66, 16, 0, 0, 0, 0),
  XE("in", "AD", "wr", X_INOUT, 0xed, XRIGHT, 32, 0, 0, 0, 0),
  XE("out", "uA", "-r", X_INOUT, 0xe6, 0, 8, 0, 0, 0, 0), XE("out", "uA", "-r", X_INOUT, 0xe7, X66, 16, 0, 0, 0, 0),
  XE("out", "uA", "-r", X_INOUT, 0xe7, 0, 32, 0, 0, 0, 0),
  XE("out", "DA", "rr", X_INOUT, 0xee, 0, 8, 0, 0, 0, 0), XE("out", "DA", "rr", X_INOUT, 0xef, X66, 16, 0, 0, 0, 0),
  XE("out", "DA", "rr", X_INOUT, 0xef, 0, 32, 0, 0, 0, 0),
  XE("cpuid", "", "", X_FIXED, 0x0fa2, XL2, 0, 0, 0, RAX | RCX, RAX | RBX | RCX | RDX),
  XE("rdtsc", "", "", X_FIXED, 0x0f31, XL2, 0, 0, 0, 0, RAX | RDX),
  XE("rdtscp", "", "", X_FIXED, 0x0f01f9, XL3, 0, 0, 0, 0, RAX | RCX | RDX),
  XE("rdmsr", "", "", X_FIXED, 0x0f32, XL2, 0, 0, 0, RCX, RAX | RDX),
  XE("wrmsr", "", "", X_FIXED, 0x0f30, XL2, 0, 0, 0, RAX | RCX | RDX, 0),
  XE("lgdt", "M", "r", X_M, 0x0f01, XL2 | XD | 2, 0, ASM_MEMORY_READ, 0, 0, 0),
  XE("lidt", "M", "r", X_M, 0x0f01, XL2 | XD | 3, 0, ASM_MEMORY_READ, 0, 0, 0),
  XE("sgdt", "M", "r", X_M, 0x0f01, XL2 | XD | 0, 0, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("sidt", "M", "r", X_M, 0x0f01, XL2 | XD | 1, 0, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("ltr", "6", "r", X_M, 0x0f00, XL2 | XD | 3, 0, 0, 0, 0, 0),
  XE("invlpg", "M", "r", X_M, 0x0f01, XL2 | XD | 7, 0, ASM_MEMORY_READ_WRITE, 0, 0, 0),
  XE("cli", "", "", X_FIXED, 0xfa, 0, 0, 0, 0, 0, 0), XE("sti", "", "", X_FIXED, 0xfb, 0, 0, 0, 0, 0, 0),
  XE("hlt", "", "", X_FIXED, 0xf4, 0, 0, 0, 0, 0, 0), XE("pause", "", "", X_FIXED, 0xf390, XL2, 0, 0, 0, 0, 0),
  XE("nop", "", "", X_FIXED, 0x90, 0, 0, 0, 0, 0, 0), XE("int3", "", "", X_FIXED, 0xcc, 0, 0, 0, 0, 0, 0),
  XE("cld", "", "", X_FIXED, 0xfc, 0, 0, 0, 0, 0, 0), XE("std", "", "", X_FIXED, 0xfd, 0, 0, 0, 0, 0, 0),
  XE("int", "u", "-", X_PUSHI, 0xcd, 0, 0, ASM_MEMORY_READ_WRITE, 0, 0, RAX), /* a handler's result (int 0x80) */
  XE("ud2", "", "", X_FIXED, 0x0f0b, XL2, 0, 0, ASM_FLOW_END, 0, 0),
  XE("swapgs", "", "", X_FIXED, 0x0f01f8, XL3, 0, 0, 0, 0, 0),
  XE("wbinvd", "", "", X_FIXED, 0x0f09, XL2, 0, ASM_MEMORY_READ_WRITE, 0, 0, 0),
  XE("mfence", "", "", X_FIXED, 0x0faef0, XL3, 0, ASM_MEMORY_READ_WRITE, 0, 0, 0),
  XE("lfence", "", "", X_FIXED, 0x0faee8, XL3, 0, ASM_MEMORY_READ_WRITE, 0, 0, 0),
  XE("sfence", "", "", X_FIXED, 0x0faef8, XL3, 0, ASM_MEMORY_READ_WRITE, 0, 0, 0),
  XE("clts", "", "", X_FIXED, 0x0f06, XL2, 0, 0, 0, 0, 0),
  /* SSE2 scalar */
  XSSE("movsd", XF2, 0x10, "xX", "wr"), XE("movsd", "mx", "wr", X_SSE_STORE, 0x0f11, XL2 | XF2, 64, ASM_MEMORY_WRITE, 0, 0, 0),
  XSSE("movss", XF3, 0x10, "xX", "wr"), XE("movss", "mx", "wr", X_SSE_STORE, 0x0f11, XL2 | XF3, 32, ASM_MEMORY_WRITE, 0, 0, 0),
  XSSE("movapd", X66, 0x28, "xX", "wr"), XSSE("movaps", 0, 0x28, "xX", "wr"),
  XSSE("addsd", XF2, 0x58, "xX", "xr"), XSSE("mulsd", XF2, 0x59, "xX", "xr"), XSSE("subsd", XF2, 0x5c, "xX", "xr"),
  XSSE("divsd", XF2, 0x5e, "xX", "xr"), XSSE("sqrtsd", XF2, 0x51, "xX", "wr"), XSSE("minsd", XF2, 0x5d, "xX", "xr"),
  XSSE("maxsd", XF2, 0x5f, "xX", "xr"),
  XSSE("addss", XF3, 0x58, "xX", "xr"), XSSE("mulss", XF3, 0x59, "xX", "xr"), XSSE("subss", XF3, 0x5c, "xX", "xr"),
  XSSE("divss", XF3, 0x5e, "xX", "xr"), XSSE("sqrtss", XF3, 0x51, "xX", "wr"), XSSE("minss", XF3, 0x5d, "xX", "xr"),
  XSSE("maxss", XF3, 0x5f, "xX", "xr"),
  XSSE("ucomisd", X66, 0x2e, "xX", "rr"), XSSE("comisd", X66, 0x2f, "xX", "rr"), XSSE("ucomiss", 0, 0x2e, "xX", "rr"),
  XSSE("comiss", 0, 0x2f, "xX", "rr"),
  XSSE("cvtsd2ss", XF2, 0x5a, "xX", "wr"), XSSE("cvtss2sd", XF3, 0x5a, "xX", "wr"),
  XSSE("xorpd", X66, 0x57, "xX", "xr"), XSSE("xorps", 0, 0x57, "xX", "xr"), XSSE("andpd", X66, 0x54, "xX", "xr"),
  XSSE("andnpd", X66, 0x55, "xX", "xr"), XSSE("orpd", X66, 0x56, "xX", "xr"), XSSE("pxor", X66, 0xef, "xX", "xr"),
  XE("cvtsi2sd", "xg", "wr", X_SSE, 0x0f2a, XL2 | XF2, 32, 0, 0, 0, 0),
  XE("cvtsi2sd", "xg", "wr", X_SSE, 0x0f2a, XL2 | XF2 | XW, 64, 0, 0, 0, 0),
  XE("cvtsi2ss", "xg", "wr", X_SSE, 0x0f2a, XL2 | XF3, 32, 0, 0, 0, 0),
  XE("cvtsi2ss", "xg", "wr", X_SSE, 0x0f2a, XL2 | XF3 | XW, 64, 0, 0, 0, 0),
  XE("cvttsd2si", "gX", "wr", X_SSE, 0x0f2c, XL2 | XF2, 32, 0, 0, 0, 0),
  XE("cvttsd2si", "gX", "wr", X_SSE, 0x0f2c, XL2 | XF2 | XW, 64, 0, 0, 0, 0),
  XE("cvttss2si", "gX", "wr", X_SSE, 0x0f2c, XL2 | XF3, 32, 0, 0, 0, 0),
  XE("cvttss2si", "gX", "wr", X_SSE, 0x0f2c, XL2 | XF3 | XW, 64, 0, 0, 0, 0),
  XE("movq", "xg", "wr", X_SSE, 0x0f6e, XL2 | X66 | XW, 64, 0, 0, 0, 0),
  XE("movq", "gx", "wr", X_SSE_STORE, 0x0f7e, XL2 | X66 | XW, 64, 0, 0, 0, 0),
  XE("movd", "xg", "wr", X_SSE, 0x0f6e, XL2 | X66, 32, 0, 0, 0, 0),
  XE("movd", "gx", "wr", X_SSE_STORE, 0x0f7e, XL2 | X66, 32, 0, 0, 0, 0),
  XE("roundsd", "xXu", "wr-", X_SSE, 0x0f3a0b, XL3 | X66 | XIB, 0, 0, 0, 0, 0),
  XE("roundss", "xXu", "wr-", X_SSE, 0x0f3a0a, XL3 | X66 | XIB, 0, 0, 0, 0, 0),
  /* SSE2 / SSSE3 / SSE4.1 packed vector & crypto (AES-NI, PCLMUL, SHA-NI) */
  XSSE("movdqu", XF3, 0x6f, "xX", "wr"), XE("movdqu", "mx", "wr", X_SSE_STORE, 0x0f7f, XL2 | XF3, 128, ASM_MEMORY_WRITE, 0, 0, 0),
  XSSE("movdqa", X66, 0x6f, "xX", "wr"), XE("movdqa", "mx", "wr", X_SSE_STORE, 0x0f7f, XL2 | X66, 128, ASM_MEMORY_WRITE, 0, 0, 0),
  XSSE("movups", 0, 0x10, "xX", "wr"), XE("movups", "mx", "wr", X_SSE_STORE, 0x0f11, XL2, 128, ASM_MEMORY_WRITE, 0, 0, 0),
  XSSE("movupd", X66, 0x10, "xX", "wr"), XE("movupd", "mx", "wr", X_SSE_STORE, 0x0f11, XL2 | X66, 128, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("movaps", "mx", "wr", X_SSE_STORE, 0x0f29, XL2, 128, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("movapd", "mx", "wr", X_SSE_STORE, 0x0f29, XL2 | X66, 128, ASM_MEMORY_WRITE, 0, 0, 0),
  XSSE("addps", 0, 0x58, "xX", "xr"), XSSE("subps", 0, 0x5c, "xX", "xr"), XSSE("mulps", 0, 0x59, "xX", "xr"),
  XSSE("divps", 0, 0x5e, "xX", "xr"), XSSE("sqrtps", 0, 0x51, "xX", "wr"), XSSE("minps", 0, 0x5d, "xX", "xr"),
  XSSE("maxps", 0, 0x5f, "xX", "xr"), XSSE("andps", 0, 0x54, "xX", "xr"), XSSE("andnps", 0, 0x55, "xX", "xr"),
  XSSE("orps", 0, 0x56, "xX", "xr"),
  XSSE("addpd", X66, 0x58, "xX", "xr"), XSSE("subpd", X66, 0x5c, "xX", "xr"), XSSE("mulpd", X66, 0x59, "xX", "xr"),
  XSSE("divpd", X66, 0x5e, "xX", "xr"), XSSE("sqrtpd", X66, 0x51, "xX", "wr"), XSSE("minpd", X66, 0x5d, "xX", "xr"),
  XSSE("maxpd", X66, 0x5f, "xX", "xr"),
  XSSE("paddb", X66, 0xfc, "xX", "xr"), XSSE("paddw", X66, 0xfd, "xX", "xr"), XSSE("paddd", X66, 0xfe, "xX", "xr"),
  XSSE("paddq", X66, 0xd4, "xX", "xr"), XSSE("psubb", X66, 0xf8, "xX", "xr"), XSSE("psubw", X66, 0xf9, "xX", "xr"),
  XSSE("psubd", X66, 0xfa, "xX", "xr"), XSSE("psubq", X66, 0xfb, "xX", "xr"),
  XSSE("pmullw", X66, 0xd5, "xX", "xr"), XSSE("pmuludq", X66, 0xf4, "xX", "xr"),
  XSSE("pand", X66, 0xdb, "xX", "xr"), XSSE("pandn", X66, 0xdf, "xX", "xr"), XSSE("por", X66, 0xeb, "xX", "xr"),
  XSSE("pcmpeqb", X66, 0x74, "xX", "xr"), XSSE("pcmpeqw", X66, 0x75, "xX", "xr"), XSSE("pcmpeqd", X66, 0x76, "xX", "xr"),
  XSSE("punpcklbw", X66, 0x60, "xX", "xr"), XSSE("punpckhbw", X66, 0x68, "xX", "xr"),
  XSSE("punpcklwd", X66, 0x61, "xX", "xr"), XSSE("punpckhwd", X66, 0x69, "xX", "xr"),
  XSSE("punpckldq", X66, 0x62, "xX", "xr"), XSSE("punpckhdq", X66, 0x6a, "xX", "xr"),
  XSSE("packuswb", X66, 0x67, "xX", "xr"),
  XE("pmovmskb", "gx", "wr", X_SSE, 0x0fd7, XL2 | X66, 32, 0, 0, 0, 0),
  XE("movmskps", "gx", "wr", X_SSE, 0x0f50, XL2, 32, 0, 0, 0, 0),
  XE("movmskpd", "gx", "wr", X_SSE, 0x0f50, XL2 | X66, 32, 0, 0, 0, 0),
  XE("pshufd", "xXu", "wr-", X_SSE, 0x0f70, XL2 | X66 | XIB, 0, 0, 0, 0, 0),
  XE("pshufb", "xX", "xr", X_SSE, 0x0f3800, XL3 | X66, 0, 0, 0, 0, 0),
  XE("palignr", "xXu", "xr-", X_SSE, 0x0f3a0f, XL3 | X66 | XIB, 0, 0, 0, 0, 0),
  XE("pmulld", "xX", "xr", X_SSE, 0x0f3840, XL3 | X66, 0, 0, 0, 0, 0),
  XE("psrlw", "xu", "x-", X_SSE_IMM, 0x0f71, XL2 | X66 | XD | 2, 0, 0, 0, 0, 0),
  XE("psllw", "xu", "x-", X_SSE_IMM, 0x0f71, XL2 | X66 | XD | 6, 0, 0, 0, 0, 0),
  XE("psrld", "xu", "x-", X_SSE_IMM, 0x0f72, XL2 | X66 | XD | 2, 0, 0, 0, 0, 0),
  XE("pslld", "xu", "x-", X_SSE_IMM, 0x0f72, XL2 | X66 | XD | 6, 0, 0, 0, 0, 0),
  XE("psrlq", "xu", "x-", X_SSE_IMM, 0x0f73, XL2 | X66 | XD | 2, 0, 0, 0, 0, 0),
  XE("psllq", "xu", "x-", X_SSE_IMM, 0x0f73, XL2 | X66 | XD | 6, 0, 0, 0, 0, 0),
  XE("psrldq", "xu", "x-", X_SSE_IMM, 0x0f73, XL2 | X66 | XD | 3, 0, 0, 0, 0, 0),
  XE("pslldq", "xu", "x-", X_SSE_IMM, 0x0f73, XL2 | X66 | XD | 7, 0, 0, 0, 0, 0),
  /* AES-NI, PCLMULQDQ, SHA-NI */
  XE("aesenc", "xX", "xr", X_SSE, 0x0f38dc, XL3 | X66, 0, 0, 0, 0, 0),
  XE("aesenclast", "xX", "xr", X_SSE, 0x0f38dd, XL3 | X66, 0, 0, 0, 0, 0),
  XE("aesdec", "xX", "xr", X_SSE, 0x0f38de, XL3 | X66, 0, 0, 0, 0, 0),
  XE("aesdeclast", "xX", "xr", X_SSE, 0x0f38df, XL3 | X66, 0, 0, 0, 0, 0),
  XE("aesimc", "xX", "wr", X_SSE, 0x0f38db, XL3 | X66, 0, 0, 0, 0, 0),
  XE("aeskeygenassist", "xXu", "wr-", X_SSE, 0x0f3adf, XL3 | X66 | XIB, 0, 0, 0, 0, 0),
  XE("pclmulqdq", "xXu", "xr-", X_SSE, 0x0f3a44, XL3 | X66 | XIB, 0, 0, 0, 0, 0),
  XE("sha256rnds2", "xX", "xr", X_SSE, 0x0f38cb, XL3, 0, 0, 0, 0, 0),
  XE("sha256msg1", "xX", "xr", X_SSE, 0x0f38cc, XL3, 0, 0, 0, 0, 0),
  XE("sha256msg2", "xX", "xr", X_SSE, 0x0f38cd, XL3, 0, 0, 0, 0, 0),
  /* AVX / AVX2 / FMA3 (256-bit ymm) */
  XE("vzeroupper", "", "", X_FIXED, 0xc5f877, XL3, 0, 0, 0, 0, 0),
  XE("vmovdqu", "yY", "wr", X_VEX, 0x6f, XF3 | XV1 | XVL | XV_2OP, 0, 0, 0, 0, 0),
  XE("vmovdqu", "my", "wr", X_VEX, 0x7f, XF3 | XV1 | XVL | XV_STORE, 255, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("vmovdqa", "yY", "wr", X_VEX, 0x6f, X66 | XV1 | XVL | XV_2OP, 0, 0, 0, 0, 0),
  XE("vmovdqa", "my", "wr", X_VEX, 0x7f, X66 | XV1 | XVL | XV_STORE, 255, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("vmovups", "yY", "wr", X_VEX, 0x10, XV1 | XVL | XV_2OP, 0, 0, 0, 0, 0),
  XE("vmovups", "my", "wr", X_VEX, 0x11, XV1 | XVL | XV_STORE, 255, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("vmovaps", "yY", "wr", X_VEX, 0x28, XV1 | XVL | XV_2OP, 0, 0, 0, 0, 0),
  XE("vmovaps", "my", "wr", X_VEX, 0x29, XV1 | XVL | XV_STORE, 255, ASM_MEMORY_WRITE, 0, 0, 0),
  XE("vaddps", "yyY", "wrr", X_VEX, 0x58, XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vsubps", "yyY", "wrr", X_VEX, 0x5c, XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vmulps", "yyY", "wrr", X_VEX, 0x59, XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vdivps", "yyY", "wrr", X_VEX, 0x5e, XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vaddpd", "yyY", "wrr", X_VEX, 0x58, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vsubpd", "yyY", "wrr", X_VEX, 0x5c, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vmulpd", "yyY", "wrr", X_VEX, 0x59, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vdivpd", "yyY", "wrr", X_VEX, 0x5e, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vfmadd231ps", "yyY", "xrr", X_VEX, 0xb8, X66 | XV2 | XVL, 0, 0, 0, 0, 0),
  XE("vfmadd231pd", "yyY", "xrr", X_VEX, 0xb8, X66 | XV2 | XVL | XW, 0, 0, 0, 0, 0),
  XE("vpaddb", "yyY", "wrr", X_VEX, 0xfc, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpaddw", "yyY", "wrr", X_VEX, 0xfd, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpaddd", "yyY", "wrr", X_VEX, 0xfe, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpaddq", "yyY", "wrr", X_VEX, 0xd4, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpsubb", "yyY", "wrr", X_VEX, 0xf8, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpsubw", "yyY", "wrr", X_VEX, 0xf9, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpsubd", "yyY", "wrr", X_VEX, 0xfa, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpsubq", "yyY", "wrr", X_VEX, 0xfb, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpmullw", "yyY", "wrr", X_VEX, 0xd5, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpmulld", "yyY", "wrr", X_VEX, 0x40, X66 | XV2 | XVL, 0, 0, 0, 0, 0),
  XE("vpand", "yyY", "wrr", X_VEX, 0xdb, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpor", "yyY", "wrr", X_VEX, 0xeb, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpxor", "yyY", "wrr", X_VEX, 0xef, X66 | XV1 | XVL, 0, 0, 0, 0, 0),
  XE("vpshufb", "yyY", "wrr", X_VEX, 0x00, X66 | XV2 | XVL, 0, 0, 0, 0, 0),
};

static const char *const x86_names64[16] = {"rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
                                            "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15"};
static const char *const x86_names32[16] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
                                            "r8d", "r9d", "r10d", "r11d", "r12d", "r13d", "r14d", "r15d"};
static const char *const x86_names16[16] = {"ax", "cx", "dx", "bx", "sp", "bp", "si", "di",
                                            "r8w", "r9w", "r10w", "r11w", "r12w", "r13w", "r14w", "r15w"};
static const char *const x86_names8[16] = {"al", "cl", "dl", "bl", "spl", "bpl", "sil", "dil",
                                           "r8b", "r9b", "r10b", "r11b", "r12b", "r13b", "r14b", "r15b"};
static const char *const x86_segment_names[6] = {"es", "cs", "ss", "ds", "fs", "gs"};
const char *asm_x86_register_name(int reg, unsigned width) {
  if (reg < 0 || reg > 15) return NULL;
  return width == 8 ? x86_names8[reg] : width == 16 ? x86_names16[reg] : width == 32 ? x86_names32[reg] : x86_names64[reg];
}
enum { X86_RIP = 16 };
/* GPR (cls GPR, width), control register (cls CONTROL), xmm (cls FPR). */
static int x86_register(const char *text, size_t length, uint8_t *cls, unsigned *width) {
  char name[8];
  if (!length || length >= sizeof(name)) return -1;
  asm_lower_word(text, length, name, sizeof(name));
  *cls = ASM_CLASS_GPR;
  for (int i = 0; i < 16; ++i) {
    if (!strcmp(name, x86_names64[i])) { *width = 64; return i; }
    if (!strcmp(name, x86_names32[i])) { *width = 32; return i; }
    if (!strcmp(name, x86_names16[i])) { *width = 16; return i; }
    if (!strcmp(name, x86_names8[i])) { *width = 8; return i; }
  }
  if (!strcmp(name, "rip")) { *width = 64; return X86_RIP; }
  int64_t n;
  for (int i = 0; i < 6; ++i)
    if (!strcmp(name, x86_segment_names[i])) {
      *cls = ASM_CLASS_SYSTEM;
      *width = 16;
      return i;
    }
  if (!strncmp(name, "cr", 2) && asm_parse_integer(name + 2, strlen(name + 2), &n) && n >= 0 && n <= 8) {
    *cls = ASM_CLASS_CONTROL;
    *width = 64;
    return (int)n;
  }
  if (!strncmp(name, "xmm", 3) && asm_parse_integer(name + 3, strlen(name + 3), &n) && n >= 0 && n <= 15) {
    *cls = ASM_CLASS_FPR;
    *width = 128;
    return (int)n;
  }
  if (!strncmp(name, "ymm", 3) && asm_parse_integer(name + 3, strlen(name + 3), &n) && n >= 0 && n <= 15) {
    *cls = ASM_CLASS_FPR;
    *width = 255; /* sentinel for 256-bit YMM register */
    return (int)n;
  }
  return -1;
}
/* [base + index*scale + disp], with holes for base, index and disp, and
   rip-relative symbols: [rip + name]. */
static bool x86_memory(const char *text, size_t length, AsmOperand *out, int *next_hole) {
  if (length < 2 || text[0] != '[' || text[length - 1] != ']') return false;
  const char *p = text + 1, *end = text + length - 1;
  out->kind = ASM_OPERAND_MEM;
  out->reg = out->index = -1;
  out->scale = 1;
  bool negative = false;
  while (p < end) {
    while (p < end && isspace((unsigned char)*p)) ++p;
    if (p >= end) break;
    if (*p == '+' || *p == '-') {
      negative = *p == '-';
      ++p;
      continue;
    }
    const char *term = p;
    int depth = 0;
    while (p < end && (depth || (*p != '+' && *p != '-'))) {
      if (*p == '{') ++depth;
      if (*p == '}') --depth;
      ++p;
    }
    size_t n = (size_t)(p - term);
    asm_trim(&term, &n);
    const char *star = memchr(term, '*', n);
    int16_t hole;
    uint8_t cls;
    unsigned width;
    if (star) {
      const char *reg_text = term;
      size_t reg_length = (size_t)(star - term);
      asm_trim(&reg_text, &reg_length);
      int64_t scale;
      if (!asm_parse_integer(star + 1, n - (size_t)(star - term) - 1, &scale) || (scale != 1 && scale != 2 && scale != 4 && scale != 8))
        return false;
      out->scale = (uint8_t)scale;
      if (asm_parse_hole(reg_text, reg_length, next_hole, &hole)) out->index_hole = hole;
      else {
        int reg = x86_register(reg_text, reg_length, &cls, &width);
        if (reg < 0 || reg == 4 || cls != ASM_CLASS_GPR || width != 64) return false;
        out->index = (int16_t)reg;
      }
    } else if (asm_parse_hole(term, n, next_hole, &hole)) {
      /* The first register-like hole is the base; a later one after a base is the displacement. */
      if (out->hole < 0 && out->reg < 0 && !negative) out->hole = hole;
      else out->disp_hole = hole;
    } else {
      int reg = x86_register(term, n, &cls, &width);
      int64_t value;
      if (reg >= 0) {
        if (cls != ASM_CLASS_GPR || width != 64 || negative) return false;
        if (out->reg < 0 && out->hole < 0) out->reg = (int16_t)reg;
        else if (out->index < 0 && out->index_hole < 0 && reg != 4) out->index = (int16_t)reg;
        else return false;
      } else if (asm_parse_integer(term, n, &value)) {
        out->imm += negative ? -value : value;
      } else if (asm_parse_symbol(term, n, out->symbol, sizeof(out->symbol), &out->addend)) {
        if (negative) return false;
      } else return false;
    }
    negative = false;
  }
  return true;
}
static bool x86_operand(AsmBlock *b, uint32_t line, const char *text, size_t length, AsmOperand *out, int *next_hole) {
  (void)b; (void)line;
  memset(out, 0, sizeof(*out));
  out->reg = out->index = out->hole = out->index_hole = out->disp_hole = -1;
  asm_trim(&text, &length);
  if (asm_parse_hole(text, length, next_hole, &out->hole)) {
    out->kind = ASM_OPERAND_HOLE;
    return true;
  }
  /* "dword ptr [..]" */
  static const struct { const char *word; uint8_t bits; } sizes[] = {
    {"byte", 8}, {"word", 16}, {"dword", 32}, {"qword", 64}, {"xmmword", 128}, {"ymmword", 255}};
  for (size_t i = 0; i < sizeof(sizes) / sizeof(*sizes); ++i) {
    size_t n = strlen(sizes[i].word);
    if (length > n && asm_word_is(text, n, sizes[i].word) && isspace((unsigned char)text[n])) {
      const char *rest = text + n;
      size_t rest_length = length - n;
      asm_trim(&rest, &rest_length);
      if (rest_length > 3 && asm_word_is(rest, 3, "ptr")) {
        rest += 3;
        rest_length -= 3;
        asm_trim(&rest, &rest_length);
      }
      if (!x86_memory(rest, rest_length, out, next_hole)) return false;
      out->mem_width = sizes[i].bits;
      return true;
    }
  }
  if (length && text[0] == '[') return x86_memory(text, length, out, next_hole);
  uint8_t cls;
  unsigned width;
  int reg = x86_register(text, length, &cls, &width);
  if (reg >= 0 && reg != X86_RIP) {
    out->kind = ASM_OPERAND_REG;
    out->reg = (int16_t)reg;
    out->cls = cls;
    out->width = (uint8_t)width;
    return true;
  }
  if (asm_parse_integer(text, length, &out->imm)) {
    out->kind = ASM_OPERAND_IMM;
    return true;
  }
  if (asm_parse_local_label(text, length, &out->label, &out->direction)) {
    out->kind = ASM_OPERAND_LABEL;
    return true;
  }
  if (asm_parse_symbol(text, length, out->symbol, sizeof(out->symbol), &out->addend)) {
    out->kind = ASM_OPERAND_SYMBOL;
    return true;
  }
  return false;
}

static bool x86_gpr_ok(const AsmOperand *op, unsigned width, const AsmHoleInfo *infos, size_t count, AsmHoleUse *uses,
                       uint8_t access, int16_t fixed) {
  if (op->kind == ASM_OPERAND_REG) return op->cls == ASM_CLASS_GPR && op->width == width && (fixed < 0 || op->reg == fixed);
  if (op->kind != ASM_OPERAND_HOLE) return false;
  if (!hole_as_register(infos, count, op->hole, (uint8_t)width, ASM_CLASS_GPR, uses, access)) return false;
  if (fixed >= 0) uses[op->hole].fixed = fixed;
  return true;
}
static bool x86_memory_ok(const AsmOperand *op, unsigned width, const AsmHoleInfo *infos, size_t count, AsmHoleUse *uses) {
  if (op->kind != ASM_OPERAND_MEM) return false;
  if (width && op->mem_width && op->mem_width != width) return false;
  if (op->hole >= 0 && !hole_as_register(infos, count, op->hole, 0, ASM_CLASS_GPR, uses, ASM_ACCESS_READ)) return false;
  if (op->hole >= 0) uses[op->hole].width = 64;
  if (op->index_hole >= 0 && !hole_as_register(infos, count, op->index_hole, 0, ASM_CLASS_GPR, uses, ASM_ACCESS_READ))
    return false;
  if (op->index_hole >= 0) uses[op->index_hole].width = 64;
  if (op->disp_hole >= 0 && !hole_as_immediate(infos, count, op->disp_hole, INT32_MIN, INT32_MAX, uses)) return false;
  return true;
}
/* An immediate as the instruction sees it at its width (0xffff is -1 in a
   16-bit add), for choosing the sign-extended byte form. */
static int64_t x86_signed(int64_t value, unsigned width) {
  if (width == 16 && value >= 32768 && value <= 65535) return value - 65536;
  if (width == 32 && value >= INT64_C(0x80000000) && value <= INT64_C(0xffffffff)) return value - INT64_C(0x100000000);
  return value;
}
static bool x86_match(const AsmEntry *e, AsmInstruction *in, const AsmHoleInfo *infos, size_t count, AsmHoleUse *uses) {
  size_t n = strlen(e->pattern);
  if (in->count != n) return false;
  unsigned width = e->width;
  bool has_register = false;
  for (size_t k = 0; k < n; ++k) {
    AsmOperand *op = &in->operands[k];
    char p = e->pattern[k];
    uint8_t access = access_of(e, k);
    switch (p) {
    case 'r':
      if (!x86_gpr_ok(op, width, infos, count, uses, access, -1)) return false;
      has_register = true;
      break;
    case 'g':
      if (!x86_gpr_ok(op, width, infos, count, uses, access, -1)) return false;
      break;
    case 'A': case 'C': case 'D': {
      /* add/test/... rax, imm are shorter encodings of the r/m forms, not
         a need for rax: a {} takes the r/m form. */
      if (e->format == X_AI && op->kind == ASM_OPERAND_HOLE) return false;
      int16_t fixed = p == 'A' ? 0 : p == 'C' ? 1 : 2;
      unsigned w = p == 'A' ? width : p == 'C' ? 8 : 16;
      if (!x86_gpr_ok(op, w, infos, count, uses, access, fixed)) return false;
      has_register = true;
      break;
    }
    case 'E':
      if (op->kind == ASM_OPERAND_MEM) {
        if (!x86_memory_ok(op, width, infos, count, uses)) return false;
        if (!op->mem_width && !has_register && !strchr(e->pattern, 'r') && !strchr(e->pattern, 'A')) return false;
        break;
      }
      if (!x86_gpr_ok(op, width, infos, count, uses, access, -1)) return false;
      has_register = true;
      break;
    case '8': case '6': case '4': {
      unsigned w = p == '8' ? 8 : p == '6' ? 16 : 32;
      if (op->kind == ASM_OPERAND_MEM) {
        if (!x86_memory_ok(op, w, infos, count, uses) || !op->mem_width) return false;
        break;
      }
      if (!x86_gpr_ok(op, w, infos, count, uses, access, -1)) return false;
      break;
    }
    case 'm':
      if (!x86_memory_ok(op, width, infos, count, uses)) return false;
      if (!op->mem_width && width && e->format != X_SSE_STORE && e->format != X_VEX) return false;
      break;
    case 'M':
      if (!x86_memory_ok(op, 0, infos, count, uses)) return false;
      break;
    case 'x':
      if (op->kind == ASM_OPERAND_REG) { if (op->cls != ASM_CLASS_FPR || op->width != 128) return false; break; }
      if (op->kind == ASM_OPERAND_HOLE && hole_as_register(infos, count, op->hole, 0, ASM_CLASS_FPR, uses, access)) break;
      return false;
    case 'X':
      if (op->kind == ASM_OPERAND_REG) { if (op->cls != ASM_CLASS_FPR || op->width != 128) return false; break; }
      if (op->kind == ASM_OPERAND_MEM && x86_memory_ok(op, 0, infos, count, uses)) break;
      if (op->kind == ASM_OPERAND_HOLE && hole_as_register(infos, count, op->hole, 0, ASM_CLASS_FPR, uses, access)) break;
      return false;
    case 'y':
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_FPR && op->width == 255) break;
      return false;
    case 'Y':
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_FPR && op->width == 255) break;
      if (op->kind == ASM_OPERAND_MEM && x86_memory_ok(op, 0, infos, count, uses)) break;
      return false;
    case 'K':
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_CONTROL) break;
      return false;
    case 'S':
      if (op->kind == ASM_OPERAND_REG && op->cls == ASM_CLASS_SYSTEM) break;
      return false;
    case 'i': case 'b': case 'u': case 'q': case '1': {
      int64_t low, high;
      if (p == 'b' && (width == 16 || width == 32)) {
        int64_t value = op->kind == ASM_OPERAND_HOLE && (size_t)op->hole < count ? infos[op->hole].value : op->imm;
        if (op->kind == ASM_OPERAND_HOLE && (size_t)op->hole < count && infos[op->hole].kind != ASM_HOLE_CONSTANT) return false;
        int64_t limit = width == 16 ? 65535 : INT64_C(0xffffffff);
        if (value < -128 || value > limit || x86_signed(value, width) < -128 || x86_signed(value, width) > 127) return false;
        if (op->kind == ASM_OPERAND_HOLE) hole_as_immediate(infos, count, op->hole, INT64_MIN, INT64_MAX, uses);
        break;
      }
      if (p == 'b') { low = -128; high = 127; }
      else if (p == 'u') { low = 0; high = 255; }
      else if (p == '1') { low = high = 1; }
      else if (p == 'q') { low = INT64_MIN; high = INT64_MAX; }
      else if (width == 8) { low = -128; high = 255; }
      else if (width == 16) { low = -32768; high = 65535; }
      else if (width == 32 && e->format == X_OI) { low = INT32_MIN; high = UINT32_MAX; }
      else { low = INT32_MIN; high = width == 32 ? UINT32_MAX : INT32_MAX; }
      if (op->kind == ASM_OPERAND_IMM) {
        if (op->imm < low || op->imm > high) return false;
        /* mov r64, imm: C7 for a sign-extended 32-bit value, movabs otherwise. */
        if (p == 'q' && !strcmp(e->mnemonic, "mov") && op->imm >= INT32_MIN && op->imm <= INT32_MAX) return false;
        break;
      }
      if (op->kind == ASM_OPERAND_HOLE && hole_as_immediate(infos, count, op->hole, low, high, uses)) {
        if (p == 'q' && !strcmp(e->mnemonic, "mov") && infos[op->hole].value >= INT32_MIN && infos[op->hole].value <= INT32_MAX)
          return false;
        break;
      }
      return false;
    }
    case 'J':
      if (op->kind == ASM_OPERAND_LABEL || (in->file && op->kind == ASM_OPERAND_SYMBOL)) break;
      return false;
    case 'L':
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
  /* push imm8 vs imm32, imul imm8 vs imm32: the byte form when it fits. */
  if (e->format == X_PUSHI && e->opcode == 0x68) {
    const AsmOperand *op = &in->operands[0];
    int64_t value = op->kind == ASM_OPERAND_HOLE ? infos[op->hole].value : op->imm;
    if (value >= -128 && value <= 127) return false;
  }
  /* add r/m, imm: the accumulator form only when the byte form does not fit. */
  if (e->format == X_AI && e->width != 8 && strcmp(e->mnemonic, "test")) {
    const AsmOperand *op = &in->operands[1];
    int64_t value = x86_signed(op->kind == ASM_OPERAND_HOLE ? infos[op->hole].value : op->imm, e->width);
    if (value >= -128 && value <= 127) return false;
  }
  if (e->format == X_IMUL3 && e->opcode == 0x69) {
    const AsmOperand *op = &in->operands[2];
    int64_t value = x86_signed(op->kind == ASM_OPERAND_HOLE ? infos[op->hole].value : op->imm, e->width);
    if (value >= -128 && value <= 127) return false;
  }
  /* xchg between a register and itself, or two registers one of them the accumulator, has the short form. */
  return true;
}

/* REX, ModRM and SIB for reg (a register number or digit) and the r/m operand. */
typedef struct {
  int base, index;
  uint8_t scale;
  int64_t disp;
  bool memory, rip, absolute;
  const char *symbol;
  int64_t addend;
} X86Rm;
static X86Rm x86_rm_of(const AsmOperand *op, const AsmHoleValue *v) {
  X86Rm r;
  memset(&r, 0, sizeof(r));
  r.base = r.index = -1;
  if (op->kind == ASM_OPERAND_REG) {
    r.base = op->reg;
    return r;
  }
  if (op->kind == ASM_OPERAND_HOLE) {
    r.base = v[op->hole].reg;
    return r;
  }
  r.memory = true;
  r.base = op->hole >= 0 ? v[op->hole].reg : op->reg;
  r.index = op->index_hole >= 0 ? v[op->index_hole].reg : op->index;
  r.scale = op->scale ? op->scale : 1;
  r.disp = op->imm + (op->disp_hole >= 0 ? v[op->disp_hole].imm : 0);
  r.rip = r.base == X86_RIP;
  r.absolute = r.base < 0 && r.index < 0 && !op->symbol[0];
  r.symbol = op->symbol[0] ? op->symbol : NULL;
  r.addend = op->addend;
  if (r.symbol && r.base < 0) r.rip = true; /* [name] is rip-relative */
  return r;
}
static unsigned x86_imm_bytes(const AsmEntry *e, size_t k) {
  char p = e->pattern[k];
  if (p == 'b' || p == 'u') return 1;
  if (p == 'q') return 8;
  if (p == 'i') return e->width == 8 ? 1 : e->width == 16 ? 2 : 4;
  return 0;
}
static bool x86_needs_rex_byte(int reg, unsigned width) { return width == 8 && reg >= 4 && reg <= 7; }
static void x86_emit_rm(AsmOutput *out, unsigned reg, const X86Rm *r, unsigned trailing) {
  if (!r->memory) {
    asm_emit_byte(out, 0xc0 | (reg & 7) << 3 | ((unsigned)r->base & 7));
    return;
  }
  if (r->rip) {
    asm_emit_byte(out, 0x05 | (reg & 7) << 3);
    if (r->symbol) asm_fixup(out, (uint32_t)out->count, ASM_RELOC_X86_PC32, r->symbol, r->addend - 4 - (int64_t)trailing);
    asm_emit32(out, (uint32_t)(r->symbol ? 0 : r->disp));
    return;
  }
  if (r->absolute || r->base < 0) {
    asm_emit_byte(out, 0x04 | (reg & 7) << 3);
    asm_emit_byte(out, (r->index >= 0 ? ((unsigned)r->index & 7) << 3 | (r->scale == 2 ? 1u : r->scale == 4 ? 2u : r->scale == 8 ? 3u : 0u) << 6
                                  : 0x20u) | 5u);
    asm_emit32(out, (uint32_t)r->disp);
    return;
  }
  unsigned mod = r->disp == 0 && (r->base & 7) != 5 ? 0 : r->disp >= -128 && r->disp <= 127 ? 1 : 2;
  bool sib = r->index >= 0 || (r->base & 7) == 4;
  asm_emit_byte(out, mod << 6 | (reg & 7) << 3 | (sib ? 4u : (unsigned)r->base & 7));
  if (sib) {
    unsigned ss = r->scale == 2 ? 1 : r->scale == 4 ? 2 : r->scale == 8 ? 3 : 0;
    asm_emit_byte(out, ss << 6 | (r->index >= 0 ? ((unsigned)r->index & 7) : 4u) << 3 | ((unsigned)r->base & 7));
  }
  if (mod == 1) asm_emit_byte(out, (unsigned)r->disp & 255);
  else if (mod == 2) asm_emit32(out, (uint32_t)r->disp);
}
static void x86_prefixes(AsmOutput *out, const AsmEntry *e, bool lock, bool w, unsigned rex_r, const X86Rm *rm,
                         bool force_rex) {
  if (lock) asm_emit_byte(out, 0xf0);
  unsigned ex = e->extra;
  /* A 16-bit operand takes 66, except a segment register move (mov ax, cs
     is 8c c8, as llvm-mc writes it). */
  if ((ex & X66) || (e->width == 16 && e->format != X_SSE && e->format != X_SSE_STORE && e->format != X_CR))
    asm_emit_byte(out, 0x66);
  if (ex & XF2) asm_emit_byte(out, 0xf2);
  if (ex & XF3) asm_emit_byte(out, 0xf3);
  unsigned rex = (w ? 8u : 0u) | (rex_r ? 4u : 0u);
  if (rm) {
    if (rm->index >= 8) rex |= 2;
    if (rm->base >= 8 && rm->base < 16) rex |= 1;
  }
  if (rex || force_rex) asm_emit_byte(out, 0x40 | rex);
}
static void x86_opcode(AsmOutput *out, const AsmEntry *e, unsigned add) {
  unsigned length = e->extra & XL3 ? 3 : e->extra & XL2 ? 2 : 1;
  uint32_t op = e->opcode + add;
  if (length == 3) asm_emit_byte(out, (op >> 16) & 255);
  if (length >= 2) asm_emit_byte(out, (op >> 8) & 255);
  asm_emit_byte(out, op & 255);
}
static void x86_imm(AsmOutput *out, int64_t value, unsigned bytes) {
  for (unsigned i = 0; i < bytes; ++i) asm_emit_byte(out, (unsigned)((uint64_t)value >> (8 * i)) & 255);
}
static int64_t x86_imm_of(const AsmOperand *op, const AsmHoleValue *v) {
  return op->kind == ASM_OPERAND_HOLE ? v[op->hole].imm : op->imm;
}
static int x86_reg_of(const AsmOperand *op, const AsmHoleValue *v) {
  return op->kind == ASM_OPERAND_HOLE ? v[op->hole].reg : op->reg;
}
/* Encodes into out, or just counts when out is NULL-like (scratch buffer). */
static bool x86_encode_into(const AsmInstruction *in, const AsmHoleValue *v, int64_t label, bool label_known,
                            AsmOutput *out, char *error, size_t capacity, bool sizing) {
  const AsmEntry *e = in->entry;
  const AsmOperand *o = in->operands;
  bool w = (e->extra & XW) != 0;
  unsigned width = e->width;
  switch (e->format) {
  case X_FIXED: {
    x86_prefixes(out, e, in->lock, w, 0, NULL, false);
    x86_opcode(out, e, 0);
    return true;
  }
  case X_RM: case X_MR: case X_XCHG: case X_SSE: case X_SSE_STORE: case X_CR: case X_IMUL3: {
    size_t reg_index, rm_index;
    char first = e->pattern[0];
    bool reg_first = e->format == X_RM || e->format == X_IMUL3 || (e->format == X_SSE && first != 'm') ||
                     (e->format == X_CR && (first == 'K' || first == 'S'));
    if (e->format == X_SSE_STORE || e->format == X_MR || e->format == X_XCHG) reg_first = false;
    if (e->format == X_CR) reg_first = first == 'K' || first == 'S';
    if (e->format == X_SSE && first == 'g') reg_first = true;
    reg_index = reg_first ? 0 : 1;
    rm_index = reg_first ? 1 : 0;
    if (e->format == X_SSE_STORE && first == 'g') { reg_index = 1; rm_index = 0; }
    if (e->format == X_XCHG && o[0].kind != ASM_OPERAND_MEM) { reg_index = 0; rm_index = 1; }
    int reg = x86_reg_of(&o[reg_index], v);
    X86Rm rm = x86_rm_of(&o[rm_index], v);
    /* xchg with the accumulator between registers: 90+r */
    if (e->format == X_XCHG && !rm.memory && width != 8 && (reg == 0 || rm.base == 0)) {
      int other = reg == 0 ? rm.base : reg;
      x86_prefixes(out, e, in->lock, w, 0, &(X86Rm){.base = other, .index = -1}, false);
      asm_emit_byte(out, 0x90 + ((unsigned)other & 7));
      return true;
    }
    unsigned reg_width = e->format == X_SSE || e->format == X_SSE_STORE ? 0 : width;
    bool force = x86_needs_rex_byte(reg, reg_width) ||
                 (!rm.memory && x86_needs_rex_byte(rm.base, e->pattern[rm_index] == '8' ? 8 : reg_width));
    if (e->format == X_RM && e->pattern[rm_index] == '8' && !rm.memory && rm.base >= 4 && rm.base <= 7) force = true;
    x86_prefixes(out, e, in->lock, w, reg >= 8, &rm, force);
    x86_opcode(out, e, 0);
    unsigned trailing = e->format == X_IMUL3 ? x86_imm_bytes(e, 2) : (e->extra & XIB) ? 1 : 0;
    x86_emit_rm(out, (unsigned)reg, &rm, trailing);
    if (e->format == X_IMUL3) x86_imm(out, x86_imm_of(&o[2], v), trailing);
    if (e->extra & XIB) x86_imm(out, x86_imm_of(&o[2], v), 1);
    return true;
  }
  case X_SSE_IMM: {
    X86Rm rm = x86_rm_of(&o[0], v);
    x86_prefixes(out, e, in->lock, false, 0, &rm, false);
    x86_opcode(out, e, 0);
    x86_emit_rm(out, e->extra & 7, &rm, 1);
    x86_imm(out, x86_imm_of(&o[1], v), 1);
    return true;
  }
  case X_VEX: {
    unsigned ex = e->extra;
    bool store_op = (ex & XV_STORE) != 0;
    bool two_op = (ex & XV_2OP) != 0 || store_op;
    int reg = x86_reg_of(&o[store_op ? 1 : 0], v);
    unsigned vvvv = two_op ? 0u : (unsigned)x86_reg_of(&o[1], v);
    X86Rm rm = x86_rm_of(&o[store_op ? 0 : (two_op ? 1 : 2)], v);
    unsigned map = (ex & XV3) == XV3 ? 3u : (ex & XV2) ? 2u : 1u;
    unsigned pp = (ex & X66) ? 1u : (ex & XF3) ? 2u : (ex & XF2) ? 3u : 0u;
    unsigned vop = e->opcode & 0xffu;
    if (two_op && !store_op && !rm.memory && map == 1u && !w && reg < 8 && rm.base >= 8 &&
        (vop == 0x6fu || vop == 0x10u || vop == 0x28u)) {
      int tmp = reg;
      reg = rm.base;
      rm.base = tmp;
      vop = vop == 0x6fu ? 0x7fu : vop + 1u;
    }
    unsigned r_bit = reg >= 8 ? 0u : 1u;
    unsigned x_bit = (rm.memory && rm.index >= 8) ? 0u : 1u;
    unsigned b_bit = (rm.base >= 8 && rm.base < 16) ? 0u : 1u;
    if (map == 1u && x_bit == 1u && b_bit == 1u && !w) {
      asm_emit_byte(out, 0xc5);
      asm_emit_byte(out, (r_bit << 7) | (((~vvvv) & 0xfu) << 3) | ((ex & XVL) ? 4u : 0u) | pp);
    } else {
      asm_emit_byte(out, 0xc4);
      asm_emit_byte(out, (r_bit << 7) | (x_bit << 6) | (b_bit << 5) | map);
      asm_emit_byte(out, ((w ? 1u : 0u) << 7) | (((~vvvv) & 0xfu) << 3) | ((ex & XVL) ? 4u : 0u) | pp);
    }
    asm_emit_byte(out, vop);
    unsigned trailing = (ex & XIB) ? 1u : 0u;
    x86_emit_rm(out, (unsigned)reg, &rm, trailing);
    if (trailing) x86_imm(out, x86_imm_of(&o[two_op ? 2 : 3], v), 1);
    return true;
  }
  case X_MI: case X_M: case X_SHIFT1: {
    X86Rm rm = x86_rm_of(&o[0], v);
    unsigned w8 = e->pattern[0] == '8' ? 8 : width;
    bool force = !rm.memory && x86_needs_rex_byte(rm.base, w8);
    x86_prefixes(out, e, in->lock, w, 0, &rm, force);
    x86_opcode(out, e, 0);
    unsigned trailing = e->format == X_MI ? x86_imm_bytes(e, 1) : 0;
    x86_emit_rm(out, e->extra & 7, &rm, trailing);
    if (e->format == X_MI) x86_imm(out, x86_imm_of(&o[1], v), trailing);
    return true;
  }
  case X_O: {
    int reg = x86_reg_of(&o[0], v);
    X86Rm rm = {.base = reg, .index = -1};
    x86_prefixes(out, e, in->lock, w, 0, &rm, false);
    x86_opcode(out, e, (unsigned)reg & 7);
    return true;
  }
  case X_OI: {
    int reg = x86_reg_of(&o[0], v);
    X86Rm rm = {.base = reg, .index = -1};
    x86_prefixes(out, e, in->lock, w, 0, &rm, x86_needs_rex_byte(reg, width));
    x86_opcode(out, e, (unsigned)reg & 7);
    x86_imm(out, x86_imm_of(&o[1], v), x86_imm_bytes(e, 1));
    return true;
  }
  case X_AI:
    x86_prefixes(out, e, in->lock, w, 0, NULL, false);
    x86_opcode(out, e, 0);
    x86_imm(out, x86_imm_of(&o[1], v), x86_imm_bytes(e, 1));
    return true;
  case X_PUSHI:
    x86_opcode(out, e, 0);
    x86_imm(out, x86_imm_of(&o[0], v), e->opcode == 0x68 ? 4 : 1);
    return true;
  case X_INOUT: {
    x86_prefixes(out, e, false, false, 0, NULL, false);
    x86_opcode(out, e, 0);
    const AsmOperand *port = &o[(e->extra & XRIGHT) ? 1 : 0];
    if (strchr(e->pattern, 'u')) x86_imm(out, x86_imm_of(port, v), 1);
    return true;
  }
  case X_JCC: case X_JMP: {
    if (o[0].kind == ASM_OPERAND_SYMBOL) {
      /* A .S file's jump to a symbol: the rel32 form and a relocation. */
      if (e->format == X_JMP) asm_emit_byte(out, 0xe9);
      else {
        asm_emit_byte(out, 0x0f);
        asm_emit_byte(out, e->opcode + 0x10);
      }
      asm_fixup(out, (uint32_t)out->count, ASM_RELOC_X86_PLT32, o[0].symbol, o[0].addend - 4);
      asm_emit32(out, 0);
      return true;
    }
    if (!label_known) {
      snprintf(error, capacity, "line %u: %s needs a label in the block", in->line, e->mnemonic);
      return false;
    }
    bool short_form = label - 2 >= -128 && label - 2 <= 127;
    if (sizing && label == INT64_MIN) short_form = true;
    if (short_form) {
      asm_emit_byte(out, e->opcode);
      asm_emit_byte(out, (unsigned)(label - 2) & 255);
    } else if (e->format == X_JMP) {
      asm_emit_byte(out, 0xe9);
      asm_emit32(out, (uint32_t)(label - 5));
    } else {
      asm_emit_byte(out, 0x0f);
      asm_emit_byte(out, e->opcode + 0x10);
      asm_emit32(out, (uint32_t)(label - 6));
    }
    return true;
  }
  case X_CALL: {
    const AsmOperand *target = &o[0];
    const char *symbol = target->kind == ASM_OPERAND_HOLE ? v[target->hole].symbol : target->symbol;
    asm_emit_byte(out, e->opcode);
    asm_fixup(out, (uint32_t)out->count, ASM_RELOC_X86_PLT32, symbol, target->addend - 4);
    asm_emit32(out, 0);
    return true;
  }
  default:
    snprintf(error, capacity, "line %u: %s cannot be encoded", in->line, e->mnemonic);
    return false;
  }
}
static bool x86_encode(const AsmInstruction *in, const AsmHoleValue *v, int64_t label, bool label_known, AsmOutput *out,
                       char *error, size_t capacity) {
  return x86_encode_into(in, v, label, label_known, out, error, capacity, false);
}
static size_t x86_size(const AsmInstruction *in, const AsmHoleValue *v, int64_t distance, bool known) {
  (void)known;
  if (in->entry->format == X_JCC || in->entry->format == X_JMP) {
    if (in->operands[0].kind == ASM_OPERAND_SYMBOL) return in->entry->format == X_JMP ? 5 : 6;
    /* distance is from this instruction's start to the label */
    if (distance == 0 || (distance - 2 >= -128 && distance - 2 <= 127)) return 2;
    return in->entry->format == X_JMP ? 5 : 6;
  }
  unsigned char buf[32];
  AsmOutput scratch = {.bytes = buf, .capacity = sizeof(buf), .borrowed = true};
  char error[64];
  x86_encode_into(in, v, 0, true, &scratch, error, sizeof(error), true);
  size_t n = scratch.count;
  asm_output_free(&scratch);
  return n;
}

/* --- decoding ----------------------------------------------------------- */
static void x86_print_rm(char *text, size_t capacity, const X86Rm *r, unsigned width, bool sized, uint8_t cls) {
  if (!r->memory) {
    if (cls == ASM_CLASS_FPR) snprintf(text, capacity, "%s%d", width == 255 ? "ymm" : "xmm", r->base);
    else snprintf(text, capacity, "%s", asm_x86_register_name(r->base, width));
    return;
  }
  const char *size = !sized ? "" : width == 8 ? "byte ptr " : width == 16 ? "word ptr " : width == 32 ? "dword ptr " :
                     width == 64 ? "qword ptr " : width == 128 ? "xmmword ptr " : width == 255 ? "ymmword ptr " : "";
  char inner[64] = "";
  size_t used = 0;
  if (r->rip) used += (size_t)snprintf(inner + used, sizeof(inner) - used, "rip");
  else if (r->base >= 0) used += (size_t)snprintf(inner + used, sizeof(inner) - used, "%s", x86_names64[r->base]);
  if (r->index >= 0)
    used += (size_t)snprintf(inner + used, sizeof(inner) - used, "%s%s*%u", used ? " + " : "", x86_names64[r->index], r->scale);
  if (r->disp || !used)
    snprintf(inner + used, sizeof(inner) - used, "%s%lld", used ? (r->disp < 0 ? " - " : " + ") : "",
             (long long)(used && r->disp < 0 ? -r->disp : r->disp));
  snprintf(text, capacity, "%s[%s]", size, inner);
}
static size_t x86_decode_rm(const unsigned char *p, size_t size, unsigned rex, X86Rm *r, unsigned *reg) {
  memset(r, 0, sizeof(*r));
  r->base = r->index = -1;
  if (!size) return 0;
  unsigned modrm = p[0], mod = modrm >> 6, rm = modrm & 7;
  *reg = ((modrm >> 3) & 7) | ((rex & 4) ? 8 : 0);
  size_t n = 1;
  if (mod == 3) {
    r->base = (int)(rm | ((rex & 1) ? 8 : 0));
    return n;
  }
  r->memory = true;
  r->scale = 1;
  if (rm == 4) {
    if (size < 2) return 0;
    unsigned sib = p[1];
    n = 2;
    unsigned index = ((sib >> 3) & 7) | ((rex & 2) ? 8 : 0), base = sib & 7;
    r->scale = (uint8_t)(1u << (sib >> 6));
    if (index != 4) r->index = (int)index;
    if (base == 5 && mod == 0) {
      if (size < n + 4) return 0;
      r->disp = (int32_t)((uint32_t)p[n] | (uint32_t)p[n + 1] << 8 | (uint32_t)p[n + 2] << 16 | (uint32_t)p[n + 3] << 24);
      if (r->index < 0) r->absolute = true;
      return n + 4;
    }
    r->base = (int)(base | ((rex & 1) ? 8 : 0));
  } else if (rm == 5 && mod == 0) {
    if (size < 5) return 0;
    r->rip = true;
    r->disp = (int32_t)((uint32_t)p[1] | (uint32_t)p[2] << 8 | (uint32_t)p[3] << 16 | (uint32_t)p[4] << 24);
    return 5;
  } else r->base = (int)(rm | ((rex & 1) ? 8 : 0));
  if (mod == 1) {
    if (size < n + 1) return 0;
    r->disp = (int8_t)p[n];
    return n + 1;
  }
  if (mod == 2) {
    if (size < n + 4) return 0;
    r->disp = (int32_t)((uint32_t)p[n] | (uint32_t)p[n + 1] << 8 | (uint32_t)p[n + 2] << 16 | (uint32_t)p[n + 3] << 24);
    return n + 4;
  }
  return n;
}
static int64_t x86_read_imm(const unsigned char *p, unsigned bytes) {
  uint64_t v = 0;
  for (unsigned i = 0; i < bytes; ++i) v |= (uint64_t)p[i] << (8 * i);
  if (bytes < 8 && (v >> (8 * bytes - 1)) & 1) v |= ~UINT64_C(0) << (8 * bytes);
  return (int64_t)v;
}
size_t asm_x86_disassemble(const unsigned char *bytes, size_t size, uint64_t address, char *text, size_t capacity) {
  size_t at = 0;
  bool lock = false, p66 = false, pf2 = false, pf3 = false;
  while (at < size && (bytes[at] == 0xf0 || bytes[at] == 0x66 || bytes[at] == 0xf2 || bytes[at] == 0xf3)) {
    if (bytes[at] == 0xf0) lock = true;
    if (bytes[at] == 0x66) p66 = true;
    if (bytes[at] == 0xf2) pf2 = true;
    if (bytes[at] == 0xf3) pf3 = true;
    ++at;
  }
  unsigned rex = 0;
  /* VEX-encoded AVX/AVX2/FMA instructions (2-byte 0xc5 or 3-byte 0xc4). */
  if (!lock && !p66 && !pf2 && !pf3 && at + 2 < size && (bytes[at] == 0xc5 || (bytes[at] == 0xc4 && at + 3 < size))) {
    unsigned vex_r, vex_x = 1, vex_b = 1, vex_map = 1, vex_w = 0, vex_vvvv, vex_l, vex_pp;
    size_t vpos = at;
    if (bytes[vpos] == 0xc5) {
      unsigned b1 = bytes[vpos + 1];
      vex_r = (b1 >> 7) & 1;
      vex_vvvv = (~(b1 >> 3)) & 0xfu;
      vex_l = (b1 >> 2) & 1;
      vex_pp = b1 & 3;
      vpos += 2;
    } else {
      unsigned b1 = bytes[vpos + 1], b2 = bytes[vpos + 2];
      vex_r = (b1 >> 7) & 1;
      vex_x = (b1 >> 6) & 1;
      vex_b = (b1 >> 5) & 1;
      vex_map = b1 & 0x1f;
      vex_w = (b2 >> 7) & 1;
      vex_vvvv = (~(b2 >> 3)) & 0xfu;
      vex_l = (b2 >> 2) & 1;
      vex_pp = b2 & 3;
      vpos += 3;
    }
    if (vpos < size) {
      unsigned vop = bytes[vpos++];
      unsigned vrex = (vex_w << 3) | ((vex_r ? 0u : 1u) << 2) | ((vex_x ? 0u : 1u) << 1) | (vex_b ? 0u : 1u);
      X86Rm rm;
      unsigned reg;
      size_t used = x86_decode_rm(bytes + vpos, size - vpos, vrex, &rm, &reg);
      if (used) {
        for (size_t i = 0; i < sizeof(x86_table) / sizeof(*x86_table); ++i) {
          const AsmEntry *e = &x86_table[i];
          if (e->format != X_VEX) continue;
          unsigned ex = e->extra;
          unsigned emap = (ex & XV3) == XV3 ? 3u : (ex & XV2) ? 2u : 1u;
          unsigned epp = (ex & X66) ? 1u : (ex & XF3) ? 2u : (ex & XF2) ? 3u : 0u;
          unsigned el = (ex & XVL) ? 1u : 0u;
          unsigned ew = (ex & XW) ? 1u : 0u;
          if ((e->opcode & 0xffu) != vop || emap != vex_map || epp != vex_pp || el != vex_l || ew != vex_w) continue;
          bool store_op = (ex & XV_STORE) != 0;
          bool two_op = (ex & XV_2OP) != 0 || store_op;
          if (two_op && vex_vvvv != 0) continue;
          size_t end = vpos + used;
          if ((ex & XIB) && end + 1 > size) continue;
          unsigned rwidth = vex_l ? 255u : 128u;
          const char *rp = vex_l ? "ymm" : "xmm";
          char rmbuf[64];
          x86_print_rm(rmbuf, sizeof(rmbuf), &rm, rwidth, true, ASM_CLASS_FPR);
          if (store_op) snprintf(text, capacity, "%s %s, %s%u", e->mnemonic, rmbuf, rp, reg);
          else if (two_op && (ex & XIB)) snprintf(text, capacity, "%s %s%u, %s, %u", e->mnemonic, rp, reg, rmbuf, bytes[end]);
          else if (two_op) snprintf(text, capacity, "%s %s%u, %s", e->mnemonic, rp, reg, rmbuf);
          else if (ex & XIB) snprintf(text, capacity, "%s %s%u, %s%u, %s, %u", e->mnemonic, rp, reg, rp, vex_vvvv, rmbuf, bytes[end]);
          else snprintf(text, capacity, "%s %s%u, %s%u, %s", e->mnemonic, rp, reg, rp, vex_vvvv, rmbuf);
          return end + ((ex & XIB) ? 1u : 0u);
        }
      }
    }
  }
  if (at < size && (bytes[at] & 0xf0) == 0x40) rex = bytes[at++];
  bool w = (rex & 8) != 0;
  /* xchg with the accumulator: 90+r (90 alone is nop) */
  if (at < size && (bytes[at] & 0xf8) == 0x90 && !pf2 && !pf3 && !lock && (bytes[at] != 0x90 || (rex & 1))) {
    unsigned width = w ? 64 : p66 ? 16 : 32;
    int other = (int)((bytes[at] & 7) | ((rex & 1) ? 8 : 0));
    snprintf(text, capacity, "xchg %s, %s", asm_x86_register_name(0, width), asm_x86_register_name(other, width));
    return at + 1;
  }
  for (size_t i = 0; i < sizeof(x86_table) / sizeof(*x86_table); ++i) {
    const AsmEntry *e = &x86_table[i];
    unsigned length = e->extra & XL3 ? 3 : e->extra & XL2 ? 2 : 1;
    uint32_t op = e->opcode;
    bool sse = e->format == X_SSE || e->format == X_SSE_STORE || e->format == X_SSE_IMM;
    /* the mandatory prefixes and operand size */
    bool want66 = (e->extra & X66) || (e->width == 16 && !sse);
    if (want66 != p66 || ((e->extra & XF2) != 0) != pf2 || ((e->extra & XF3) != 0) != pf3) {
      if (!(e->format == X_FIXED && e->opcode == 0xf390 && pf3)) continue;
    }
    if (((e->extra & XW) != 0) != w) continue;
    if (e->format == X_JCC || e->format == X_JMP) {
      if (at >= size) continue;
      if (bytes[at] == op && at + 2 <= size) {
        int64_t d = (int8_t)bytes[at + 1];
        snprintf(text, capacity, "%s 0x%llx", e->mnemonic, (unsigned long long)(address + at + 2 + (uint64_t)d));
        return at + 2;
      }
      bool long_form = e->format == X_JMP ? bytes[at] == 0xe9 : at + 1 < size && bytes[at] == 0x0f && bytes[at + 1] == op + 0x10;
      size_t opn = e->format == X_JMP ? 1 : 2;
      if (long_form && at + opn + 4 <= size) {
        int64_t d = x86_read_imm(bytes + at + opn, 4);
        snprintf(text, capacity, "%s 0x%llx", e->mnemonic, (unsigned long long)(address + at + opn + 4 + (uint64_t)d));
        return at + opn + 4;
      }
      continue;
    }
    size_t pos = at;
    bool ok = true;
    unsigned add = 0;
    if (e->format == X_FIXED && e->opcode == 0xf390) {
      if (!(pf3 && pos < size && bytes[pos] == 0x90)) continue;
      snprintf(text, capacity, "pause");
      return pos + 1;
    }
    for (unsigned k = length; k-- > 0 && ok;) {
      unsigned want = (op >> (8 * k)) & 255;
      if (pos >= size) ok = false;
      else if (k == 0 && (e->format == X_O || e->format == X_OI)) {
        if ((bytes[pos] & 0xf8) != want) ok = false;
        else add = bytes[pos] & 7;
      } else if (bytes[pos] != want) ok = false;
      ++pos;
    }
    if (!ok) continue;
    const char *m = e->mnemonic;
    unsigned width = e->width;
    X86Rm rm;
    unsigned reg;
    switch (e->format) {
    case X_FIXED:
      if (length == 3 && e->opcode >> 8 == 0x0f01) {}
      snprintf(text, capacity, "%s%s", lock ? "lock " : "", m);
      return pos;
    case X_O: {
      int r = (int)(add | ((rex & 1) ? 8 : 0));
      snprintf(text, capacity, "%s %s", m, asm_x86_register_name(r, width));
      return pos;
    }
    case X_OI: {
      int r = (int)(add | ((rex & 1) ? 8 : 0));
      unsigned bytes_n = width == 8 ? 1 : width == 16 ? 2 : width == 32 ? 4 : 8;
      if (pos + bytes_n > size) continue;
      int64_t value = x86_read_imm(bytes + pos, bytes_n);
      if (width == 64) snprintf(text, capacity, "movabs %s, %lld", asm_x86_register_name(r, 64), (long long)value);
      else snprintf(text, capacity, "mov %s, %lld", asm_x86_register_name(r, width), (long long)value);
      return pos + bytes_n;
    }
    case X_AI: {
      unsigned bytes_n = x86_imm_bytes(e, 1);
      if (pos + bytes_n > size) continue;
      snprintf(text, capacity, "%s %s, %lld", m, asm_x86_register_name(0, width), (long long)x86_read_imm(bytes + pos, bytes_n));
      return pos + bytes_n;
    }
    case X_PUSHI: {
      unsigned bytes_n = e->opcode == 0x68 ? 4 : 1;
      if (pos + bytes_n > size) continue;
      int64_t value = e->opcode == 0xcd ? bytes[pos] : x86_read_imm(bytes + pos, bytes_n);
      snprintf(text, capacity, "%s %lld", m, (long long)value);
      return pos + bytes_n;
    }
    case X_CALL: {
      if (pos + 4 > size) continue;
      int64_t d = x86_read_imm(bytes + pos, 4);
      snprintf(text, capacity, "%s 0x%llx", m, (unsigned long long)(address + pos + 4 + (uint64_t)d));
      return pos + 4;
    }
    case X_INOUT: {
      bool imm = strchr(e->pattern, 'u') != NULL;
      if (imm && pos + 1 > size) continue;
      const char *acc = asm_x86_register_name(0, width);
      char port[8];
      if (imm) snprintf(port, sizeof(port), "%u", bytes[pos]);
      else snprintf(port, sizeof(port), "dx");
      if (e->extra & XRIGHT) snprintf(text, capacity, "in %s, %s", acc, port);
      else snprintf(text, capacity, "out %s, %s", port, acc);
      return pos + (imm ? 1 : 0);
    }
    default: break;
    }
    size_t used = x86_decode_rm(bytes + pos, size - pos, rex, &rm, &reg);
    if (!used) continue;
    if ((e->extra & XD) && (reg & 7) != (e->extra & 7)) continue;
    bool needs_memory = strchr(e->pattern, 'm') || strchr(e->pattern, 'M');
    if (needs_memory && !rm.memory) continue;
    char a[64], b[64];
    size_t end = pos + used;
    switch (e->format) {
    case X_RM: case X_MR: case X_XCHG: {
      if (e->format == X_XCHG && !rm.memory && width != 8 && (reg == 0 || rm.base == 0)) continue;
      char rmp = e->pattern[e->format == X_RM ? 1 : 0];
      unsigned rm_width = rmp == '8' ? 8 : rmp == '6' ? 16 : rmp == '4' ? 32 : width;
      if (rmp == 'M') rm_width = 0;
      x86_print_rm(a, sizeof(a), &rm, rm_width, rmp != 'M', ASM_CLASS_GPR);
      snprintf(b, sizeof(b), "%s", asm_x86_register_name((int)reg, width));
      if (e->format == X_RM || (e->format == X_XCHG && !rm.memory)) snprintf(text, capacity, "%s%s %s, %s", lock ? "lock " : "", m, b, a);
      else snprintf(text, capacity, "%s%s %s, %s", lock ? "lock " : "", m, a, b);
      return end;
    }
    case X_IMUL3: {
      unsigned bytes_n = x86_imm_bytes(e, 2);
      if (end + bytes_n > size) continue;
      x86_print_rm(a, sizeof(a), &rm, width, true, ASM_CLASS_GPR);
      snprintf(text, capacity, "%s %s, %s, %lld", m, asm_x86_register_name((int)reg, width), a,
               (long long)x86_read_imm(bytes + end, bytes_n));
      return end + bytes_n;
    }
    case X_MI: {
      unsigned bytes_n = x86_imm_bytes(e, 1);
      if (end + bytes_n > size) continue;
      int64_t value = e->pattern[1] == 'u' ? bytes[end] : x86_read_imm(bytes + end, bytes_n);
      x86_print_rm(a, sizeof(a), &rm, width, true, ASM_CLASS_GPR);
      snprintf(text, capacity, "%s%s %s, %lld", lock ? "lock " : "", m, a, (long long)value);
      return end + bytes_n;
    }
    case X_SHIFT1:
      x86_print_rm(a, sizeof(a), &rm, width, true, ASM_CLASS_GPR);
      snprintf(text, capacity, "%s %s, 1", m, a);
      return end;
    case X_M: {
      char p0 = e->pattern[0];
      unsigned rm_width = p0 == '8' ? 8 : p0 == '6' ? 16 : p0 == 'M' ? 0 : width;
      x86_print_rm(a, sizeof(a), &rm, rm_width, p0 != 'M' && (p0 != 'E' || rm.memory), ASM_CLASS_GPR);
      if (e->pattern[1] == 'C') snprintf(text, capacity, "%s %s, cl", m, a);
      else snprintf(text, capacity, "%s%s %s", lock ? "lock " : "", m, a);
      return end;
    }
    case X_CR:
      if (rm.memory) continue;
      if (e->pattern[0] == 'S' || e->pattern[1] == 'S') {
        if (reg > 5) continue;
        const char *gpr = e->width == 16 ? x86_names16[rm.base] : e->width == 32 ? x86_names32[rm.base] : x86_names64[rm.base];
        if (e->pattern[0] == 'S') snprintf(text, capacity, "mov %s, %s", x86_segment_names[reg], gpr);
        else snprintf(text, capacity, "mov %s, %s", gpr, x86_segment_names[reg]);
        return end;
      }
      if (e->pattern[0] == 'K') snprintf(text, capacity, "mov cr%u, %s", reg, x86_names64[rm.base]);
      else snprintf(text, capacity, "mov %s, cr%u", x86_names64[rm.base], reg);
      return end;
    case X_SSE: case X_SSE_STORE: {
      char p0 = e->pattern[0], p1 = e->pattern[1];
      unsigned gw = e->width ? e->width : 64;
      if (e->format == X_SSE_STORE) {
        if (p0 == 'm' && !rm.memory) continue;
        if (p0 == 'g') snprintf(a, sizeof(a), "%s", asm_x86_register_name(rm.base, gw));
        else x86_print_rm(a, sizeof(a), &rm, gw, true, ASM_CLASS_FPR);
        snprintf(text, capacity, "%s %s, xmm%u", m, a, reg);
        return end;
      }
      if (p1 == 'g') {
        if (rm.memory) x86_print_rm(b, sizeof(b), &rm, gw, true, ASM_CLASS_GPR);
        else snprintf(b, sizeof(b), "%s", asm_x86_register_name(rm.base, gw));
        snprintf(text, capacity, "%s xmm%u, %s", m, reg, b);
        return end;
      }
      if (p0 == 'g') {
        x86_print_rm(b, sizeof(b), &rm, strstr(m, "sd") ? 64 : 32, true, ASM_CLASS_FPR);
        snprintf(text, capacity, "%s %s, %s", m, asm_x86_register_name((int)reg, gw), b);
        return end;
      }
      unsigned mw = strstr(m, "sd") || !strcmp(m, "movsd") || !strcmp(m, "comisd") || !strcmp(m, "ucomisd") ? 64 :
                    strstr(m, "ss") ? 32 : 128;
      x86_print_rm(b, sizeof(b), &rm, mw, true, ASM_CLASS_FPR);
      if (e->extra & XIB) {
        if (end + 1 > size) continue;
        snprintf(text, capacity, "%s xmm%u, %s, %u", m, reg, b, bytes[end]);
        return end + 1;
      }
      snprintf(text, capacity, "%s xmm%u, %s", m, reg, b);
      return end;
    }
    case X_SSE_IMM: {
      if (rm.memory || end + 1 > size) continue;
      snprintf(text, capacity, "%s xmm%d, %u", m, rm.base, bytes[end]);
      return end + 1;
    }
    default:
      continue;
    }
  }
  return 0;
}
const ArchOps asm_x86_ops = {x86_operand, x86_match, x86_size, x86_encode, x86_table,
                                sizeof(x86_table) / sizeof(*x86_table), '#', 4};
