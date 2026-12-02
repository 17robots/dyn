#!/usr/bin/env python3
"""The built-in assembler against llvm-mc, byte for byte, for every table
entry on every architecture, and round trips: our disassembly of each
encoding assembles back to the same bytes.

build/asm-tool lists the table (-l), assembles lines and disassembles bytes
(-d). For each entry the test writes instances from the operand pattern
(several registers and immediates per entry), assembles them with llvm-mc
--show-encoding and with asm-tool, and compares. Entries llvm-mc spells
differently are listed in SPELLING; none are skipped.

RISC-V li is a pseudo-instruction whose expansion changed across LLVM
releases (LLVM 19 ends lui with addiw where later releases use addi, and
both are right for a value that fits in 32 bits). When the bytes differ for
li, the test runs both sequences and passes only if each loads the stated
value into the named register, writes no other register, and ours is no
longer than llvm-mc's."""
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
TOOL = BUILD / 'asm-tool'

LLVM = {
    'riscv64': ['--triple=riscv64', '-mattr=+m,+a,+f,+d,+v,+zicsr,+zifencei'],
    'riscv32': ['--triple=riscv32', '-mattr=+m,+a,+f,+d,+v,+zicsr,+zifencei'],
    'aarch64': ['--triple=aarch64', '-mattr=+v8a,+aes,+sha2'],
    'x86_64': ['--triple=x86_64', '-x86-asm-syntax=intel', '-output-asm-variant=1'],
    'thumbv7em': ['--triple=thumbv7em', '-mattr=+fp-armv8d16'],
}


def elf_sections(data):
    """name -> bytes of each section of a little-endian ELF object."""
    import struct
    wide = data[4] == 2
    if wide:
        shoff, = struct.unpack_from('<Q', data, 0x28)
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x3a)
    else:
        shoff, = struct.unpack_from('<I', data, 0x20)
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', data, 0x2e)
    headers = []
    for i in range(shnum):
        at = shoff + i * shentsize
        if wide:
            name, kind, flags, addr, offset, size = struct.unpack_from('<IIQQQQ', data, at)
        else:
            name, kind, flags, addr, offset, size = struct.unpack_from('<IIIIII', data, at)
        headers.append((name, kind, offset, size))
    strings = headers[shstrndx]
    result = {}
    for name, kind, offset, size in headers:
        start = strings[2] + name
        label = data[start:data.index(b'\0', start)].decode()
        result[label] = data[offset:offset + size] if kind != 8 else bytes(size)
    return result


def llvm_encode(arch, lines):
    """Bytes per line from llvm-mc (each line in its own section), or None
    for a line it rejects."""
    import tempfile
    source = ''.join(f'.section .text.c{i},"ax"\n{line}\n' for i, line in enumerate(lines))
    extra = ['-mattr=-relax'] if arch.startswith('riscv') else []
    with tempfile.TemporaryDirectory() as work:
        obj = Path(work) / 'out.o'
        result = subprocess.run(['llvm-mc', *LLVM[arch], *extra, '-filetype=obj', '-o', str(obj)], input=source,
                                capture_output=True, text=True)
        if result.returncode:
            if len(lines) == 1:
                return [None]
            half = len(lines) // 2
            return llvm_encode(arch, lines[:half]) + llvm_encode(arch, lines[half:])
        sections = elf_sections(obj.read_bytes())
    return [sections.get(f'.text.c{i}') for i in range(len(lines))]


def ours(arch, lines, flag=None):
    args = [str(TOOL), arch] + ([flag] if flag else [])
    result = subprocess.run(args, input='\n'.join(lines) + '\n', capture_output=True, text=True, check=True)
    return result.stdout.splitlines()


def table(arch):
    rows = []
    for line in ours(arch, [], '-l'):
        mnemonic, pattern, access, extra, width, fmt = line.split('\t')
        rows.append((mnemonic, pattern, access, int(extra), int(width), int(fmt)))
    return rows


# --- RISC-V operand samples per pattern letter ---------------------------------
RV_REGS = ['a0', 't1', 's11', 'zero', 'sp']
RV_FREGS = ['fa0', 'ft3', 'fs11']


def rv_samples(mnemonic, pattern, xlen):
    variants = []
    for n in range(3):
        ops = []
        for k, p in enumerate(pattern):
            r = RV_REGS[(n + k) % len(RV_REGS)]
            fr = RV_FREGS[(n + k) % len(RV_FREGS)]
            if p in 'dst':
                ops.append(r)
            elif p in 'fghk':
                ops.append(fr)
            elif p == 'i':
                ops.append(['-2048', '0', '2047'][n])
            elif p == 'u':
                ops.append(['0', '0x12345', '0xfffff'][n])
            elif p == 'j':
                ops.append(['0', '7', str(31 if xlen == 32 or mnemonic.endswith('w') else 63)][n])
            elif p == 'z':
                ops.append(['0', '5', '31'][n])
            elif p == 'c':
                ops.append(['sstatus', 'mepc', '0x7c0'][n])
            elif p == 'm':
                ops.append([f'0({r})', f'-8({r})', f'2047({r})'][n])
            elif p == 'M':
                ops.append(f'({r})')
            elif p == 'L':
                ops.append(['5', '-2048', '0x12345678'][n])
            elif p == 'F':
                ops.append(['iorw', 'rw', 'w'][(n + k) % 3])
            elif p == 'R':
                ops.append('rtz')
            elif p in 'bJ':
                ops.append('1b')
            elif p == 'S':
                ops.append('target')
            elif p == 'v':
                ops.append(['v1', 'v7', 'v17'][(n + k) % 3])
            else:
                raise SystemExit(f'riscv: no sample for {p} in {mnemonic}')
        text = f'{mnemonic} {", ".join(ops)}'.strip()
        if 'b' in pattern or 'J' in pattern:
            text = f'1: {text}'
        variants.append(text)
    return variants


RV_ABI = ['zero', 'ra', 'sp', 'gp', 'tp', 't0', 't1', 't2', 's0', 's1',
          *[f'a{i}' for i in range(8)], *[f's{i}' for i in range(2, 12)], 't3', 't4', 't5', 't6']


def rv_run(data, xlen):
    """Registers written by a straight-line lui/addi/addiw/slli sequence
    starting from zero, or None if it uses anything else."""
    mask = (1 << xlen) - 1
    def sext(value, bits):
        value &= (1 << bits) - 1
        return value - (1 << bits) if value >> (bits - 1) else value
    regs = {}
    for at in range(0, len(data), 4):
        word = int.from_bytes(data[at:at + 4], 'little')
        opcode, rd, funct3 = word & 0x7f, (word >> 7) & 31, (word >> 12) & 7
        rs1, imm = (word >> 15) & 31, sext(word >> 20, 12)
        source = regs.get(rs1, 0) if rs1 else 0
        if opcode == 0x37:
            value = sext(word & 0xfffff000, 32)
        elif opcode == 0x13 and funct3 == 0:
            value = source + imm
        elif opcode == 0x13 and funct3 == 1 and word >> 26 == 0:
            value = source << ((word >> 20) & (xlen - 1))
        elif opcode == 0x1b and funct3 == 0 and xlen == 64:
            value = sext(source + imm, 32)
        else:
            return None
        if rd:
            regs[rd] = value & mask
    return regs


def li_equivalent(arch, text, got_hex, want):
    """True when our li and llvm-mc's both load the stated value (see the
    module docstring)."""
    match = re.fullmatch(r'li (\w+), (\S+)', text)
    if not match or not arch.startswith('riscv') or match[1] not in RV_ABI:
        return False
    xlen = 64 if arch == 'riscv64' else 32
    got = bytes.fromhex(got_hex)
    if len(got) > len(want):
        return False
    rd, value = RV_ABI.index(match[1]), int(match[2], 0) & ((1 << xlen) - 1)
    return all(regs is not None and regs == ({rd: value} if rd else {})
               for regs in (rv_run(got, xlen), rv_run(want, xlen)))


def llvm_line(arch, text):
    """The text llvm-mc reads for one of our lines: labels become an anchor."""
    return text


def compare(arch, cases):
    """cases: list of (entry, text). Returns failures."""
    texts = [t for _, t in cases]
    mine = ours(arch, texts)
    llvm = llvm_encode(arch, [llvm_line(arch, t) for t in texts])
    failures = []
    for (entry, text), got, want in zip(cases, mine, llvm):
        if got.startswith('error:'):
            failures.append(f'{arch}: {text}: ours: {got}')
            continue
        got_bytes = got.split('|')[0].strip()
        if want is None:
            failures.append(f'{arch}: {text}: llvm-mc rejects it (ours {got_bytes})')
            continue
        want_hex = ' '.join(f'{b:02x}' for b in want)
        if got_bytes != want_hex and not (entry[0] == 'li' and li_equivalent(arch, text, got_bytes, want)):
            failures.append(f'{arch}: {text}: ours {got_bytes}, llvm-mc {want_hex}')
    return failures, mine


def round_trip(arch, cases, mine):
    """Disassemble our bytes and assemble the text again."""
    singles = [(t, m.split('|')[0].strip()) for (_, t), m in zip(cases, mine)
               if not m.startswith('error') and '|' not in m and ';' not in t]
    if not singles:
        return [], 0
    texts = ours(arch, [h for _, h in singles], '-d')
    failures, checked = [], 0
    again = ours(arch, [t if t != '?' else 'nop' for t in texts])
    for (source, hex_bytes), text, back in zip(singles, texts, again):
        if text == '?':
            failures.append(f'{arch}: no disassembly for {hex_bytes} ({source})')
            continue
        checked += 1
        if back.split('|')[0].strip() != hex_bytes:
            # Branches print absolute targets; those do not reassemble alone.
            if re.search(r'0x[0-9a-f]+$', text) and any(b in source for b in ('1b', '1f')):
                continue
            failures.append(f'{arch}: round trip {hex_bytes} -> {text} -> {back}')
    return failures, checked


# --- AArch64 -------------------------------------------------------------------
A64_X = ['x0', 'x9', 'x30', 'xzr']
A64_W = ['w0', 'w9', 'w30', 'wzr']


# Operations of tlbi, ic, dc and at, without and with a register.
A64_SYSOPS = {('tlbi', False): ['vmalle1', 'vmalle1is', 'vmalle1'], ('tlbi', True): ['vae1is', 'vaae1', 'aside1is'],
              ('ic', False): ['iallu', 'ialluis', 'iallu'], ('ic', True): ['ivau', 'ivau', 'ivau'],
              ('dc', True): ['civac', 'zva', 'cvac'], ('at', True): ['s1e1r', 's1e0w', 's1e1w']}


def a64_samples(mnemonic, pattern, extra, width):
    variants = []
    for n in range(3):
        ops = []
        for k, p in enumerate(pattern):
            if p == 'X':
                ops.append(A64_X[(n + k) % 3] if 'P' in pattern or mnemonic in ('ldr', 'str', 'ldp', 'stp') else A64_X[(n + k) % 4])
            elif p == 'W':
                ops.append(A64_W[(n + k) % 3] if 'Q' in pattern else A64_W[(n + k) % 4])
            elif p == 'P':
                ops.append(['x1', 'sp', 'x17'][(n + k) % 3])
            elif p == 'Q':
                ops.append(['w1', 'wsp', 'w17'][(n + k) % 3])
            elif p == 'i':
                ops.append(['#0', '#1', '#4095'][n])
            elif p == 'h':
                ops.append(['#0', '#0x1234', '#65535'][n])
            elif p == 'k':
                ops.append(['#0', '#1', '#0xffff'][n])
            elif p == 'H':
                ops.append(['lsl #0', 'lsl #16', 'lsl #16' if width == 32 else 'lsl #48'][n])
            elif p == 'n':
                ops.append(['#0xff', '#0xf0f0f0f0' if width == 32 else '#0xf0f0f0f0f0f0f0f0',
                            '#0x7fffffff' if width == 32 else '#0xfffffffffffffffe'][n])
            elif p == 'l':
                limit = 31 if width == 32 else 63
                ops.append(['#0', '#3', f'#{limit}'][n])
            elif p == 'T':
                ops.append(['#0', '#5', '#31' if width == 32 else '#63'][n])
            elif p == 'c':
                ops.append(['eq', 'hs', 'le'][n])
            elif p == 'm':
                scale = extra
                ops.append(['[x1]', f'[sp, #{8 << scale}]', '[x2, #-8]'][n] if mnemonic not in ('ldp', 'stp')
                           else ['[x1]', '[sp, #16]', '[x2, #-64]'][n])
            elif p == 'M':
                ops.append(['[x1]', '[sp]', '[x30]'][n])
            elif p == 'p':
                ops.append(['[x1, #8]!', '[sp, #-16]!', '[x2, #-8]!'][n])
            elif p == 'I':
                ops.append(['#8', '#16', '#-8'][n])
            elif p == 'r':
                ops.append(['[x1, x2]', f'[sp, x3, lsl #{extra}]', '[x4, x5]'][n])
            elif p == 'S':
                ops.append(['sctlr_el1', 'currentel', 'cntvct_el0'][n])
            elif p == 'D':
                ops.append(['sy', 'ish', 'ishld'][n])
            elif p == 'F':
                ops.append(['daifset', 'daifclr', 'spsel'][n])
            elif p == 'Y':
                ops.append(A64_SYSOPS[mnemonic, 'X' in pattern][n])
            elif p == 'V':
                ops.append(['q0', 'q7', 'q17'][(n + k) % 3])
            elif p == 'v':
                arr = '.2d' if mnemonic == 'pmull2' else (
                    ['.4s', '.2d', '.4s'][n] if extra == 1 else (
                    ['.16b', '.8h', '.4s'][n] if extra == 2 else ['.16b', '.4s', '.2d'][n]))
                ops.append(['v0', 'v7', 'v17'][(n + k) % 3] + arr)
            elif p == 'Z':
                ops.append(['v0.16b', 'v7.16b', 'v17.16b'][(n + k) % 3])
            elif p == 'J':
                ops.append(['v0.4s', 'v7.4s', 'v17.4s'][(n + k) % 3])
            elif p == 'U':
                ops.append(['v0.1q', 'v7.1q', 'v17.1q'][(n + k) % 3])
            elif p == 'E':
                ops.append(['v0.1d', 'v7.1d', 'v17.1d'][(n + k) % 3])
            elif p == 'b':
                ops.append('1b')
            elif p in 'Ba':
                ops.append('target')
            else:
                raise SystemExit(f'aarch64: no sample for {p} in {mnemonic}')
        if pattern.endswith('mI'):
            ops[-2] = ['[x1]', '[sp]', '[x2]'][n]
        if mnemonic == 'isb' and pattern == 'D':
            ops = ['sy', '#1', '#15'][n:n + 1]
        if mnemonic == 'msr' and pattern == 'SX':
            ops[0] = ['sctlr_el1', 'vbar_el1', 'tpidr_el0'][n]
        if mnemonic in ('ldp', 'stp') and pattern == 'XXMI':
            ops[2] = ['[x1]', '[sp]', '[x2]'][n]
        if mnemonic == 'msr' and pattern == 'Fk':
            ops[1] = ['#2', '#15', '#1'][n]
        if mnemonic in ('stxr', 'stlxr', 'stxrb', 'stxrh', 'stlxrb', 'stlxrh'):
            ops[0] = ['w5', 'w6', 'w7'][n]
        if mnemonic in ('ldp', 'stp') and ops[0] == ops[1]:
            ops[1] = 'x8' if width == 64 else 'w8'
        if mnemonic == 'ldp' and (ops[0] in ops[2] or ops[1] in ops[2]):
            ops[2] = ops[2].replace('x1', 'x3')
        if mnemonic == 'mov' and pattern in ('PP', 'QQ'):
            ops = [ops[0], 'sp' if width == 64 else 'wsp'] if 'sp' not in ops[0] else ops
        text = f'{mnemonic} {", ".join(ops)}'.strip()
        if 'b' in pattern:
            text = f'1: {text}'
        variants.append(text)
    return variants


# --- x86-64 (Intel syntax) -------------------------------------------------------
X86 = {64: ['rax', 'rbx', 'r9', 'r15', 'rsp', 'rbp'], 32: ['eax', 'ebx', 'r9d', 'r15d', 'esp', 'ebp'],
       16: ['ax', 'bx', 'r9w', 'r15w', 'sp', 'bp'], 8: ['al', 'bl', 'r9b', 'r15b', 'spl', 'sil']}
X86_SIZE = {8: 'byte', 16: 'word', 32: 'dword', 64: 'qword', 128: 'xmmword', 255: 'ymmword'}
X86_MEM = ['[rdi]', '[rsp + 8]', '[rbp - 0x80]', '[r12 + rcx*4 + 0x1000]', '[r13]', '[rip + 16]']


def x86_samples(mnemonic, pattern, width):
    variants = []
    for n in range(4):
        ops = []
        for k, p in enumerate(pattern):
            regs = X86.get(width or 64)
            mem = X86_MEM[(n + k) % len(X86_MEM)]
            if p == 'r':
                ops.append(regs[(n + k) % 4])
            elif p == 'g':
                ops.append(X86[width or 64][(n + k) % 4])
            elif p == 'E':
                ops.append(regs[(n + k) % 4] if n % 2 == 0 else f'{X86_SIZE[width]} ptr {mem}')
            elif p == '8':
                ops.append(X86[8][(n + k) % 4] if n % 2 == 0 else f'byte ptr {mem}')
            elif p == '6':
                ops.append(X86[16][(n + k) % 4] if n % 2 == 0 else f'word ptr {mem}')
            elif p == '4':
                ops.append(X86[32][(n + k) % 4] if n % 2 == 0 else f'dword ptr {mem}')
            elif p == 'm':
                ops.append(f'{X86_SIZE[width]} ptr {mem}' if width else mem)
            elif p == 'M':
                ops.append(mem)
            elif p == 'A':
                ops.append(X86[width][0])
            elif p == 'C':
                ops.append('cl')
            elif p == 'D':
                ops.append('dx')
            elif p == 'K':
                ops.append(['cr0', 'cr3', 'cr4', 'cr8'][n])
            elif p == 'S':
                ops.append(['es', 'cs', 'ss', 'ds'][n] if k == 1 else ['es', 'ss', 'ds', 'fs'][n])
            elif p == 'x':
                ops.append(['xmm0', 'xmm7', 'xmm8', 'xmm15'][(n + k) % 4])
            elif p == 'X':
                bits = 128
                if mnemonic.endswith('sd') or mnemonic.startswith(('cvttsd', 'cvtsd')):
                    bits = 64
                if mnemonic.endswith('ss') or mnemonic.startswith(('cvttss', 'cvtss')):
                    bits = 32
                if mnemonic in ('cvtsd2ss',):
                    bits = 64
                if mnemonic in ('cvtss2sd',):
                    bits = 32
                if mnemonic.startswith('round'):
                    bits = 64 if mnemonic.endswith('sd') else 32
                ops.append(['xmm1', 'xmm9'][n % 2] if n < 2 else f'{X86_SIZE[bits]} ptr {mem}')
            elif p == 'y':
                ops.append(['ymm0', 'ymm7', 'ymm8', 'ymm15'][(n + k) % 4])
            elif p == 'Y':
                ops.append(['ymm1', 'ymm9'][n % 2] if n < 2 else f'ymmword ptr {mem}')
            elif p == 'i':
                ops.append({8: ['1', '-128', '255', '0x7f'], 16: ['1', '-32768', '0x1234', '65535'],
                            32: ['0x1000', '-1', '0x12345678', '0xffffffff' if mnemonic == 'mov' else '0x7fffffff'],
                            64: ['0x1000', '-1', '0x12345678', '-0x80000000']}.get(width, ['0x1000', '-1', '0x12345678', '0x100'])[n])
            elif p == 'b':
                ops.append(['1', '-1', '127', '-128'][n])
            elif p == 'u':
                ops.append(['0', '1', '0x60', '255'][n])
            elif p == 'q':
                ops.append(['0x123456789', '-0x80000001', '0x7fffffffffffffff', '0x100000000'][n])
            elif p == '1':
                ops.append('1')
            elif p == 'J':
                ops.append('1b')
            elif p == 'L':
                ops.append('target')
            else:
                raise SystemExit(f'x86: no sample for {p} in {mnemonic}')
        if mnemonic in ('push', 'pop') and pattern == 'm':
            ops = [f'qword ptr {X86_MEM[n % len(X86_MEM)]}']
        if mnemonic in ('call', 'jmp') and pattern == 'E':
            ops = [['rax', 'qword ptr [rdi]', 'r11', 'qword ptr [rip + 16]'][n]]
        text = f'{mnemonic} {", ".join(ops)}'.strip()
        if 'J' in pattern:
            text = f'1: {text}'
        variants.append(text)
    return variants


# --- Thumb-2 -------------------------------------------------------------------
T32_R = ['r0', 'r7', 'r8', 'r12', 'lr']
T32_LOW = ['r0', 'r3', 'r7']


def t32_samples(mnemonic, pattern, width):
    variants = []
    for n in range(4):
        ops = []
        for k, p in enumerate(pattern):
            if p == 'r':
                ops.append(T32_R[(n + k) % len(T32_R)])
            elif p == 'l':
                ops.append(T32_LOW[(n + k) % 3])
            elif p == 'i':
                ops.append(['#1', '#255', '#0x1100', '#0xff00ff00'][n] if mnemonic not in ('movs', 'cmp') or n < 2
                           else ['#1', '#200', '#0x3fc', '#0xff00ff00'][n])
            elif p == 'h':
                ops.append(['#0', '#1', '#0x1234', '#65535'][n])
            elif p == 's':
                ops.append(['#1', '#5', '#31', '#16'][n])
            elif p == 'k':
                ops.append(['#0', '#1', '#100', '#255'][n])
            elif p == 'm':
                ops.append(['[r1]', '[r2, #4]', '[r9, #4095]', '[r3, #-8]', '[sp, #8]', '[r4, #8]!'][n + (k % 2)])
            elif p == 'I':
                ops.append(['#4', '#-4', '#255', '#-255'][n])
            elif p == 'R':
                ops.append(['[r1, r2]', '[r8, r9]', '[r1, r2, lsl #2]', '[r3, r4]'][n])
            elif p == 'M':
                ops.append(['[r1]', '[r9]', '[r4]', '[sp]'][n])
            elif p == 'b':
                ops.append('1b')
            elif p == 'B':
                ops.append('target')
            elif p == 'L':
                ops.append(['{r4, lr}', '{r0-r7}', '{r4-r11, lr}', '{r8}'][n] if mnemonic == 'push'
                           else ['{r4, pc}', '{r0-r7}', '{r4-r11, pc}', '{r8}'][n])
            elif p == 'S':
                ops.append(['primask', 'basepri', 'control', 'psp'][n])
            elif p == 'D':
                ops.append(['sy', 'ish', 'ishst', 'osh'][n])
            elif p == 'c':
                ops.append(['i', 'f', 'i', 'f'][n])
            elif p == 'x':
                ops.append('lsl #1')
            else:
                raise SystemExit(f'thumb: no sample for {p} in {mnemonic}')
        if pattern == 'rrrx':
            ops[3] = ['lsl #1', 'lsr #5', 'asr #31', 'ror #8'][n]
        if mnemonic in ('addw', 'subw'):
            ops[2] = ['#1', '#255', '#4095', '#0x123'][n]
        if mnemonic == 'isb' and pattern == 'D':
            ops = ['sy']
        if pattern == 'rmI':
            ops[1] = ['[r1]', '[r2]', '[r9]', '[r3]'][n]
        if mnemonic in ('ldrd', 'strd'):
            ops = [['r0', 'r1', '[r2]'], ['r4', 'r5', '[r6, #8]'], ['r8', 'r9', '[sp, #1020]'], ['r2', 'r3', '[r4, #-8]']][n]
        if mnemonic in ('mov', 'mvn') and pattern == 'ri':
            ops[1] = ['#1', '#255', '#0x1100', '#0xff00ff00'][n]
        if mnemonic in ('add', 'sub') and pattern == 'ri':
            ops = [['sp', '#8'], ['sp', '#508'], ['r1', '#1'], ['r9', '#4000']][n]
        if mnemonic in ('add', 'sub', 'adds', 'subs') and pattern == 'rri':
            last = ['r1', 'sp', '#16'] if mnemonic == 'add' else ['r1', 'r2', '#4095'] if mnemonic == 'sub' else ['r3', 'r3', '#7']
            ops = [['r0', 'r1', '#1'], ['r0', 'r0', '#200'], ['r8', 'r9', '#0x100'], last][n]
        if mnemonic in ('mul', 'udiv', 'sdiv', 'mla', 'mls', 'umull', 'smull', 'umlal') or (mnemonic in ('lsl', 'lsr', 'asr', 'ror') and pattern == 'rrr'):
            ops = [r if r not in ('sp', 'pc') else 'r1' for r in ops]
            if mnemonic in ('umull', 'smull', 'umlal') and ops[0] == ops[1]:
                ops[1] = 'r9'
        if mnemonic in ('strex', 'strexb', 'strexh'):
            ops[0] = ['r5', 'r6', 'r10', 'r11'][n]
        if mnemonic in ('bx', 'blx'):
            ops = [['r0', 'lr', 'r9', 'r3'][n]]
        text = f'{mnemonic} {", ".join(ops)}'.strip()
        if 'b' in pattern and mnemonic not in ('cbz', 'cbnz'):
            text = f'1: {text}'
        if mnemonic in ('cbz', 'cbnz'):
            text = f'{text.replace("1b", "1f")} ; nop ; 1: nop'
        variants.append(text)
    return variants


SAMPLERS = {}
SAMPLERS['riscv64'] = lambda m, p, extra: rv_samples(m, p, 64)
SAMPLERS['riscv32'] = lambda m, p, extra: rv_samples(m, p, 32)
SAMPLERS['aarch64'] = lambda m, p, extra, width=0: a64_samples(m, p, extra, width)
SAMPLERS['x86_64'] = lambda m, p, extra, width=0: x86_samples(m, p, width)
SAMPLERS['thumbv7em'] = lambda m, p, extra, width=0: t32_samples(m, p, width)


def main():
    if not TOOL.exists():
        raise SystemExit(f'{TOOL} is missing: run tools/build.py asm-tool')
    only = sys.argv[1:] or list(SAMPLERS)
    failures, summary = [], []
    for arch in only:
        rows = table(arch)
        cases = []
        for mnemonic, pattern, access, extra, width, fmt in rows:
            if arch == 'riscv32' and extra & 0x100:
                continue
            for text in (SAMPLERS[arch](mnemonic, pattern, extra, width) if arch in ('aarch64', 'x86_64', 'thumbv7em')
                         else SAMPLERS[arch](mnemonic, pattern, extra)):
                cases.append(((mnemonic, pattern), text))
        bad, mine = compare(arch, cases)
        trips, checked = round_trip(arch, cases, mine)
        failures += bad + trips
        entries = len([r for r in rows if not (arch == 'riscv32' and r[3] & 0x100)])
        summary.append(f'{arch}: {entries} entries, {len(cases)} instances, {checked} round trips')
    if failures:
        print('\n'.join(failures[:200]))
        print(f'{len(failures)} failures')
        sys.exit(1)
    print('PASS assembler matches llvm-mc: ' + '; '.join(summary))


main()
