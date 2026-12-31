#!/usr/bin/env python3
"""#file(raw)
#volatile_load / #volatile_store and core/embedded/mmio built on them.

Values round-trip at every width in debug and release. In the disassembly of
x86_64, aarch64 and riscv64 objects (debug and release): a status poll keeps
its load inside the loop, two identical stores both remain, and in release an
mmio call in a loop condition is inlined to the access itself (one load, no
call), with the Linux readl/writel fences on RISC-V. Rejected widths and untyped stores report errors."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

VALUES = '''#file(raw)
use "std/console"

cells: [2]u64

fn main() {
  address := #cast(usize, &cells[0])
  #volatile_store(u64, address, 0x8877665544332211)
  console.println("{} {} {} {}", #volatile_load(u8, address), #volatile_load(u16, address),
             #volatile_load(u32, address), #volatile_load(u64, address))
  #volatile_store(u8, address + 8, 0xff)
  console.println("{} {}", #volatile_load(i8, address + 8), #volatile_load(i16, address + 8))
  #volatile_store(i32, address + 8, -2)
  console.println("{}", #volatile_load(i32, address + 8))
}
'''
EXPECTED = '17 8721 1144201745 9833440827789222417\n-1 255\n-2\n'

PROBE = '''#file(raw)
use "core/embedded/mmio"

const Status: usize = 0x10000005
const Data: usize = 0x10000000

export fn poll "probe_poll"() {
  for (#volatile_load(u8, Status) & 0x20) == 0 {
  }
}

export fn twice "probe_twice"(byte: u8) {
  #volatile_store(u8, Data, byte)
  #volatile_store(u8, Data, byte)
}

export fn uart_put "probe_uart_put"(byte: u8) {
  for (mmio.load_u8(Status) & 0x20) == 0 {
  }
  mmio.store_u8(Data, byte)
}

fn main() {
}
'''
LOAD = {'x86_64-linux': r'movzbl\s+\(', 'aarch64-linux': r'ldrb\s', 'riscv64-none': r'lbu\s'}
STORE = {'x86_64-linux': r'movb\s+%\w+, \(', 'aarch64-linux': r'strb\s', 'riscv64-none': r'\bsb\s'}
CALL = {'x86_64-linux': r'\bcall', 'aarch64-linux': r'\bbl\s', 'riscv64-none': r'\bjalr\s+ra\b'}


def run(*command, check=True):
    result = subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=180)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}')
    return result


def functions(obj):
    text = run('llvm-objdump', '-d', '--no-show-raw-insn', obj).stdout
    found, name = {}, None
    for line in text.splitlines():
        header = re.match(r"^[0-9a-f]+ <([^>]+)>:", line)
        if header:
            name = header.group(1)
            found[name] = []
        elif name and re.match(r'^\s*[0-9a-f]+:', line):
            found[name].append(line)
    return found


def address(line):
    return int(line.split(':')[0], 16)


def poll_loops(lines, load):
    """The instructions of each backward branch's range that holds the load."""
    start = address(lines[0])
    loops = []
    for line in lines:
        m = re.match(r'^\s*([0-9a-f]+):\s+(?:j\w*|b[\w.]*)\s.*<[\w.]+(?:\+0x([0-9a-f]+))?>', line)
        if not m:
            continue
        at, target = int(m.group(1), 16), start + int(m.group(2) or '0', 16)
        if target >= at:
            continue
        body = [other for other in lines if target <= address(other) <= at]
        if any(re.search(load, other) for other in body):
            loops.append(body)
    return loops


def poll_load_in_loop(lines, load):
    """A backward branch (or debug-mode auipc+jr pair) whose range holds the load."""
    return bool(poll_loops(lines, load))


with tempfile.TemporaryDirectory(prefix='dyn-volatile-') as temporary:
    work = Path(temporary)
    values = work / 'values'
    values.mkdir()
    (values / 'main.dyn').write_text(VALUES)
    for mode in ([], ['--release']):
        out = work / f'values-bin{"-release" if mode else ""}'
        run(DYN, 'build', values, '--quiet', '--no-cache', '--output', out, *mode)
        printed = run(out).stdout
        assert printed == EXPECTED, (mode, printed)
    for target in ('riscv32-none', 'thumbv7em-none', 'wasm32-wasi'):
        run(DYN, 'build', values, '--target', target, '--quiet', '--no-cache', '--output', work / f'values-{target}')

    probe = work / 'probe'
    probe.mkdir()
    (probe / 'main.dyn').write_text(PROBE)
    for target in ('x86_64-linux', 'aarch64-linux', 'riscv64-none'):
        for mode in ([], ['--release']):
            obj = work / f'probe-{target}{"-release" if mode else ""}'
            run(DYN, 'build', probe, '--target', target, '--quiet', '--no-cache', '--emit-object', '--no-link',
                '--output', obj, *mode)
            found = functions(str(obj) + '.o')
            label = (target, mode)
            assert poll_load_in_loop(found['probe_poll'], LOAD[target]), (label, found['probe_poll'])
            frame = re.compile(r'\((?:s0|sp)\)|\[(?:x29|sp)|%rbp|%rsp')
            stores = [line for line in found['probe_twice'] if re.search(STORE[target], line) and not frame.search(line)]
            assert len(stores) == 2, (label, found['probe_twice'])
            put = found['probe_uart_put']
            if mode:
                # The inliner expands mmio.load_u8 in the loop condition:
                # the loop holds exactly its one device load and no call.
                loops = poll_loops(put, LOAD[target])
                assert len(loops) == 1, (label, put)
                assert len([line for line in loops[0] if re.search(LOAD[target], line)]) == 1, (label, loops[0])
                # A call followed by a trap is a failure path (stack overflow).
                calls = [line for at, line in enumerate(put) if re.search(CALL[target], line) and
                         not re.search(r'dyn_check_failed|dyn_stack_overflow', line) and
                         not (at + 1 < len(put) and re.search(r'ebreak|ud2|\bbrk\b', put[at + 1]))]
                assert not calls, (label, calls)
            if target == 'riscv64-none':
                # Debug builds call mmio's functions, which hold the fences.
                text = '\n'.join(put if mode else sum(found.values(), []))
                assert 'fence\ti, ir' in text and 'fence\tw, o' in text, (label, text)
                relocations = run('llvm-objdump', '-r', str(obj) + '.o').stdout
                assert 'dyn_io_fence' not in relocations, (label, relocations)

    errors = work / 'errors'
    errors.mkdir()
    cases = [
        ('x := #volatile_load(f64, 0x1000)', '#volatile_load needs an integer type of 1, 2, 4 or 8 bytes, not f64'),
        ('x := #volatile_load(bool, 0x1000)', '#volatile_load needs an integer type of 1, 2, 4 or 8 bytes, not bool'),
        ('#volatile_store(f64, 0x1000, 1.5)', '#volatile_store needs an integer type of 1, 2, 4 or 8 bytes, not f64'),
        ('#volatile_store(u8, 0x1000, 300)', 'u8'),
        ('#volatile_store(0x1000, 1)', 'expected'),
    ]
    for statement, message in cases:
        (errors / 'main.dyn').write_text(f'#file(raw)\nfn main() {{\n  {statement}\n}}\n')
        result = run(DYN, 'build', errors, '--quiet', '--no-cache', '--output', errors / 'out', check=False)
        assert result.returncode and message in result.stdout, (statement, result.stdout)
    for value, check in (('6', 'pointer.aligned.ok'), ('0', 'pointer.nonnull.ok')):
        (errors / 'main.dyn').write_text(f'#file(raw)\nfn main() {{\n  base: usize = {value}\n  x := #volatile_load(u32, base)\n'
                                         f'  #assert(#typeof(u32).size == 4)\n  _ = x\n}}\n')
        for mode in ([], ['--release']):
            run(DYN, 'build', errors, '--quiet', '--no-cache', '--output', errors / 'out', *mode)
            result = run(errors / 'out', check=False)
            assert result.returncode == 101 and check in result.stdout, (value, mode, result.stdout)
print('PASS #volatile_load/#volatile_store: values, poll loops, kept stores and in-place mmio on three targets')
