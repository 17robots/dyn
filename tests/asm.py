#!/usr/bin/env python3
"""#asm: instructions in place with compiler-placed operands.

For every architecture, in debug and release: programs run (QEMU for the
foreign and bare-metal targets) with an lr/sc or ldaxr/stlxr or
ldrex/strex compare-exchange loop using local labels, an atomic add, a
system-register read into a compiler-chosen register and, on x86_64, port
I/O through al/dx and cpuid; the disassembly shows the instructions; a
wrapper `read()` around one instruction becomes that one instruction in a
release caller with no call; a function whose body is only #asm has no
prologue and the return appended (or not, when it ends control flow).
Then every error."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

# Overflow checks are on by default. This test is about the code the optimizer
# and backend emit for arithmetic that may wrap, so its builds pass
# --no-check-overflow and keep testing what they tested before the default
# changed.
ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))


def run(*args, check=True, timeout=120):
    result = subprocess.run([str(a) for a in args], capture_output=True, text=True, env=ENV, timeout=timeout)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, args))}\n{result.stdout}{result.stderr}')
    return result


COMMON = '''
fn show(x: u64) {
  console.println("show {}", x)
}

counter: u64 = 0
'''

PROGRAMS = {
    'riscv64': ('''#file(raw)
use "std/console"
%COMMON%
fn read_hart() u64 {
  value: u64 = 0
  #asm("csrr {}, mhartid", value)
  return value
}

fn fetch_add(cell: *u32, amount: u32) u32 {
  old: u32 = 0
  #asm("amoadd.w.aqrl {}, {}, ({})", old, amount, cell)
  return old
}

fn cas(cell: *u64, expected: u64, desired: u64) u64 {
  old: u64 = 0
  status: u64 = 0
  #asm({
    "1: lr.d.aqrl {}, ({})"
    "bne {}, {}, 2f"
    "sc.d.aqrl {}, {}, ({})"
    "bnez {}, 1b"
    "2:"
  }, old, cell, old, expected, status, desired, cell, status)
  return old
}

// Only #asm: the parameter in its register, calls, the return appended.
fn twice(x: u64) {
  #asm({
    "addi sp, sp, -16"
    "sd ra, 8(sp)"
    "sd {}, 0(sp)"
    "mv a0, {}"
    "call {}"
    "ld a0, 0(sp)"
    "call {}"
    "ld ra, 8(sp)"
    "addi sp, sp, 16"
  }, x, x, show, show)
}

// Reads its parameter from a0 by name: never inlined, so a0 holds x.
// (twice names registers too, so it stays a function as well.)
fn shown(x: u64) {
  #asm({
    "addi sp, sp, -16"
    "sd ra, 8(sp)"
    "call {}"
    "ld ra, 8(sp)"
    "addi sp, sp, 16"
  }, show)
}

export fn probe "asm_probe"() {
  counter = read_hart() + 5
}

small: u32 = 5
wide: u64 = 7

fn main() {
  console.println("{} {}", fetch_add(&small, 3), small)
  console.println("{} {}", cas(&wide, 7, 9), wide)
  console.println("{} {}", cas(&wide, 7, 11), wide)
  twice(4)
  shown(wide - 3)
  probe()
  console.println("{}", counter)
}
''', 'riscv64-none', ['qemu-system-riscv64', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel'],
     '5 8\n7 9\n9 9\nshow 4\nshow 4\nshow 6\n5\n', r'csrr\s+\w+, mhartid'),
    'riscv32': ('''#file(raw)
use "std/console"
%COMMON%
fn read_hart() u32 {
  value: u32 = 0
  #asm("csrr {}, mhartid", value)
  return value
}

fn fetch_add(cell: *u32, amount: u32) u32 {
  old: u32 = 0
  #asm("amoadd.w.aqrl {}, {}, ({})", old, amount, cell)
  return old
}

fn cas(cell: *u32, expected: u32, desired: u32) u32 {
  old: u32 = 0
  status: u32 = 0
  #asm({
    "1: lr.w.aqrl {}, ({})"
    "bne {}, {}, 2f"
    "sc.w.aqrl {}, {}, ({})"
    "bnez {}, 1b"
    "2:"
  }, old, cell, old, expected, status, desired, cell, status)
  return old
}

export fn probe "asm_probe"() {
  counter = #cast(u64, read_hart()) + 5
}

small: u32 = 5
word: u32 = 7

fn main() {
  console.println("{} {}", fetch_add(&small, 3), small)
  console.println("{} {}", cas(&word, 7, 9), word)
  console.println("{} {}", cas(&word, 7, 11), word)
  probe()
  console.println("{}", counter)
}
''', 'riscv32-none', ['qemu-system-riscv32', '-machine', 'virt', '-bios', 'none', '-nographic', '-kernel'],
     '5 8\n7 9\n9 9\n5\n', r'csrr\s+\w+, mhartid'),
    'aarch64': ('''#file(raw)
use "std/console"
%COMMON%
fn read_frequency() u64 {
  value: u64 = 0
  #asm("mrs {}, cntfrq_el0", value)
  return value
}

fn cas(cell: *u64, expected: u64, desired: u64) u64 {
  old: u64 = 0
  status: u32 = 0
  #asm({
    "1: ldaxr {}, [{}]"
    "cmp {}, {}"
    "b.ne 2f"
    "stlxr {}, {}, [{}]"
    "cbnz {}, 1b"
    "2:"
  }, old, cell, old, expected, status, desired, cell, status)
  return old
}

export fn probe "asm_probe"() {
  counter = read_frequency() + 5
}

wide: u64 = 7

fn main() {
  console.println("{} {}", cas(&wide, 7, 9), wide)
  console.println("{} {}", cas(&wide, 7, 11), wide)
  probe()
  console.println("{}", counter > 5)
}
''', 'aarch64-linux', ['qemu-aarch64'], '7 9\n9 9\ntrue\n', r'mrs\s+\w+, CNTFRQ_EL0'),
    'thumbv7em': ('''#file(raw)
use "std/console"
%COMMON%
fn read_primask() u32 {
  value: u32 = 0
  #asm("mrs {}, primask", value)
  return value
}

fn cas(cell: *u32, expected: u32, desired: u32) u32 {
  old: u32 = 0
  status: u32 = 0
  #asm({
    "1: ldrex {}, [{}]"
    "cmp {}, {}"
    "bne 2f"
    "strex {}, {}, [{}]"
    "cmp {}, #0"
    "bne 1b"
    "2: dmb ish"
  }, old, cell, old, expected, status, desired, cell, status)
  return old
}

export fn probe "asm_probe"() {
  counter = #cast(u64, read_primask()) + 5
}

word: u32 = 7

fn main() {
  console.println("{} {}", cas(&word, 7, 9), word)
  console.println("{} {}", cas(&word, 7, 11), word)
  probe()
  console.println("{}", counter)
}
''', 'thumbv7em-none', ['qemu-system-arm', '-machine', 'mps2-an500', '-nographic', '-semihosting', '-kernel'],
     '7 9\n9 9\n5\n', r'mrs\s+\w+, primask'),
    'x86_64': ('''#file(raw)
use "std/console"
%COMMON%
fn read_tsc_low() u32 {
  low: u32 = 0
  #asm({
    "rdtsc"
    "mov {}, eax"
  }, low)
  return low
}

fn fetch_add(cell: *u64, amount: u64) u64 {
  old: u64 = 0
  #asm({
    "mov {}, {}"
    "lock xadd qword ptr [{}], {}"
  }, old, amount, cell, old)
  return old
}

fn cas(cell: *u64, expected: u64, desired: u64) u64 {
  old: u64 = 0
  #asm({
    "mov rax, {}"
    "lock cmpxchg qword ptr [{}], {}"
    "mov {}, rax"
  }, expected, cell, desired, old)
  return old
}

// Port I/O: value and port go to al and dx (not run: user mode).
fn outb(port: u16, value: u8) {
  #asm("out {}, {}", port, value)
}

fn vendor() u32 {
  a: u32 = 0
  b: u32 = 0
  #asm({
    "xor eax, eax"
    "cpuid"
    "mov {}, eax"
    "mov {}, ebx"
  }, a, b)
  return b
}

export fn probe "asm_probe"() {
  counter = #cast(u64, read_tsc_low()) | 1
}

wide: u64 = 7

fn main() {
  console.println("{} {}", fetch_add(&wide, 3), wide)
  console.println("{} {}", cas(&wide, 10, 12), wide)
  console.println("{} {}", cas(&wide, 10, 14), wide)
  console.println("{}", vendor() != 0)
  probe()
  console.println("{}", counter != 0)
  if counter == 0 {
    outb(0x80, 1)
  }
}
''', 'x86_64-linux', [], '7 10\n10 12\n12 12\ntrue\ntrue\n', r'rdtsc'),
}

ERRORS = [
    ('riscv64-none', '#asm("csrr {}, sstatus", x, y)', '2 operands for 1 {}'),
    ('riscv64-none', '#asm("csrr {}, sstatus")', '{} has no operand'),
    ('riscv64-none', '#asm("amoadd.w {}, {}, ({})", x, y, p)', 'amoadd.w needs a 32-bit value; x is u64'),
    ('riscv64-none', '#asm("frobnicate {}", x)', "unknown instruction 'frobnicate' for riscv64"),
    ('riscv64-none', '#asm("mov {}, rax", x)', 'mov is a x86_64 instruction; this build targets riscv64'),
    ('x86_64-linux', '#asm("csrr {}, sstatus", x)', 'csrr is a riscv64 instruction; this build targets x86_64'),
    ('riscv64-none', '#asm("csrr {}, sstatus", 5)', '#asm writes operand 1; give a variable or a field, not 5'),
    ('riscv64-none', '#asm("csrr {}, sstatus", x + 1)', '#asm writes operand 1; give a variable or a field, not x + 1'),
    ('riscv64-none', '#asm("addi sp, sp, -16")', '#asm changes the stack pointer; only a function whose body is only #asm may'),
    ('riscv64-none', '#asm("j 1f")', 'j jumps to 1f, which is not a label in this block'),
    ('x86_64-linux', '#asm("in al, {}", y)', 'in needs a 16-bit value; y is u32'),
    ('wasm32-wasi', '#asm("nop")', '#asm has no assembler for wasm32-wasi'),
    ('riscv64-none', '#asm("csrr {}, sstatus", s)', '#asm operands are integers, bools, pointers or function names'),
]


def disassembly(path, extra=()):
    return run('llvm-objdump', '-d', '--no-show-raw-insn', *extra, path).stdout


def function(text, name):
    found, inside = [], False
    for line in text.splitlines():
        if re.match(r'^[0-9a-f]+ <[^>]+>:', line):
            inside = line.endswith(f'<{name}>:')
            continue
        if inside and re.match(r'^\s*[0-9a-f]+:', line):
            found.append(line)
    return found


def symbols(path):
    """Address -> name for the defined symbols of a linked program."""
    found = {}
    for line in run('llvm-nm', path).stdout.splitlines():
        parts = line.split()
        if len(parts) == 3:
            found[int(parts[0], 16)] = parts[2]
    return found


def calls(listing, names, xlen=64):
    """The calls in a function's listing other than the stack check's call
    to the overflow handler. A RISC-V auipc ra / jalr off(ra) pair is
    resolved here from the two immediates: llvm-objdump 19 does not pair
    them and names the jalr target from ra alone (a wrong symbol), while
    later releases print the real target."""
    found, high = [], None
    for line in listing:
        fields = re.match(r'^\s*([0-9a-f]+):\s*(\S+)\s*(.*)$', line)
        at, op, operands = int(fields[1], 16), fields[2], fields[3]
        target = None
        if op == 'jalr' and high is not None:
            low = re.match(r'(-?(?:0x[0-9a-f]+|\d+))\(ra\)', operands)
            if low and high[0] + 4 == at:
                target = (high[0] + high[1] + int(low[1], 0)) & ((1 << xlen) - 1)
        high = None
        if op == 'auipc' and re.match(r'ra, ', operands):
            upper = int(operands.split(',')[1], 0)
            high = (at, (upper - (1 << 20) if upper >> 19 else upper) << 12)
        if not re.search(r'\b(call|bl|jalr|blx)\b', line):
            continue
        name = names.get(target, '') if target is not None else line
        if 'stack_overflow' not in name:
            found.append(line)
    return found


with tempfile.TemporaryDirectory(prefix='dyn-asm-') as directory:
    work = Path(directory)
    for arch, (source, target, runner, expected, read_pattern) in PROGRAMS.items():
        app = work / arch
        app.mkdir()
        (app / 'main.dyn').write_text(source.replace('%COMMON%', COMMON))
        mattr = ['--mattr=+a'] if arch.startswith('riscv') else ['--triple=thumbv7em'] if arch == 'thumbv7em' else []
        for mode in ([], ['--release']):
            out = work / f'{arch}-out{"-release" if mode else ""}'
            run(DYN, 'build', '--no-check-overflow', app, '--target', target, '--quiet', '--no-cache', '--output', out, *mode)
            if runner is not None and (not runner or shutil.which(runner[0])):
                printed = run(*runner, out, timeout=60).stdout
                assert printed == expected, (arch, mode, printed)
            text = disassembly(out, mattr)
            probe = function(text, 'asm_probe')
            assert any(re.search(read_pattern, line) for line in probe) or any(re.search(read_pattern, line) for line in text.splitlines()), (arch, mode)
            if mode:
                # The wrapper is inlined: the read is in the caller, no call to it.
                assert any(re.search(read_pattern, line) for line in probe), (arch, probe)
                direct = calls(probe, symbols(out), 32 if arch == 'riscv32' else 64)
                assert not direct, (arch, probe)
            if arch == 'riscv64':
                twice = function(text, 'twice')
                if twice:
                    assert re.search(r'\taddi\tsp, sp, -0x10', twice[0]) and re.search(r'\tret', twice[-1]), (mode, twice)
                cas = '\n'.join(function(text, 'cas'))
                assert re.search(r'lr\.d\.aqrl', cas) and re.search(r'sc\.d\.aqrl', cas) and 'bnez' in cas, cas
            if arch == 'x86_64':
                assert re.search(r'outb\s+%al, (%dx|\$0x80)', text), arch
                assert 'cpuid' in text and 'lock' in text, arch
    # Errors
    errors = work / 'errors'
    errors.mkdir()
    for target, statement, message in ERRORS:
        (errors / 'main.dyn').write_text('fn main() {\n  x: u64 = 1\n  y: u32 = 2\n  p: *u32 = nil\n  s := "text"\n'
                                         f'  {statement}\n  _ = x\n  _ = y\n  _ = p\n  _ = s\n}}\n')
        result = run(DYN, 'check', errors, '--target', target, check=False)
        assert result.returncode and message in result.stdout + result.stderr, (statement, result.stdout, result.stderr)
print('PASS #asm: five architectures debug/release, labels, fixed registers, inlined wrappers, asm-only functions, errors')
