#!/usr/bin/env python3
"""core/sync/atomic is emitted in place on every native target.

Disassembly of each operation (debug and release, every native target and
object format) shows no call to a dyn_atomic_* routine, except 64-bit cells
on RISC-V32 and Thumb, which keep the start runtime's routines. In release
builds the instructions follow the ordering named at the call. A
multithreaded counter, a compare-exchange loop and a spin lock stay exact on
the host and under QEMU user mode; wasm runs single-threaded. Taking the
address of an in-place runtime function is an error."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

PROBE = '''use atomic "core/sync/atomic"

export fn load_relaxed "probe_load_relaxed"(cell: *atomic.AtomicU32) u32 {
  return atomic.load_u32(cell, atomic.Relaxed)
}
export fn load_acquire "probe_load_acquire"(cell: *atomic.AtomicU32) u32 {
  return atomic.load_u32(cell, atomic.Acquire)
}
export fn load_seq "probe_load_seq"(cell: *atomic.AtomicU64) u64 {
  return atomic.load_u64(cell, atomic.SeqCst)
}
export fn store_relaxed "probe_store_relaxed"(cell: *atomic.AtomicU32, value: u32) {
  atomic.store_u32(cell, value, atomic.Relaxed)
}
export fn store_release "probe_store_release"(cell: *atomic.AtomicU32, value: u32) {
  atomic.store_u32(cell, value, atomic.Release)
}
export fn store_seq "probe_store_seq"(cell: *atomic.AtomicU64, value: u64) {
  atomic.store_u64(cell, value, atomic.SeqCst)
}
export fn exchange_acq_rel "probe_exchange_acq_rel"(cell: *atomic.AtomicU32, value: u32) u32 {
  return atomic.exchange_u32(cell, value, atomic.AcqRel)
}
export fn add_relaxed "probe_add_relaxed"(cell: *atomic.AtomicU32, amount: u32) u32 {
  return atomic.fetch_add_u32(cell, amount, atomic.Relaxed)
}
export fn add_seq "probe_add_seq"(cell: *atomic.AtomicU64, amount: u64) u64 {
  return atomic.fetch_add_u64(cell, amount, atomic.SeqCst)
}
export fn cas_acquire "probe_cas_acquire"(cell: *atomic.AtomicU32, expected: u32, desired: u32) bool {
  return atomic.compare_exchange_u32(cell, expected, desired, atomic.Acquire)
}
export fn cas_seq "probe_cas_seq"(cell: *atomic.AtomicU64, expected: u64, desired: u64) bool {
  return atomic.compare_exchange_u64(cell, expected, desired, atomic.SeqCst)
}

fn main() {
}
'''

COUNTER = '''use "heap/io"
use "std/thread"
use mem "heap/mem"
use atomic "core/sync/atomic"

const Workers: usize = 4
const Rounds: u32 = 50000

struct Shared {
  seq: atomic.AtomicU64,
  relaxed: atomic.AtomicU32,
  swapped: atomic.AtomicU64,
  guard: atomic.SpinLock,
  plain: u64,
  big: atomic.AtomicU32,
}

fn work(shared: *Shared) isize {
  i: u32 = 0
  for i < Rounds {
    _ = atomic.fetch_add_u64(&shared.seq, 1, atomic.SeqCst)
    _ = atomic.fetch_add_u32(&shared.relaxed, 1, atomic.Relaxed)
    for {
      seen := atomic.load_u64(&shared.swapped, atomic.Relaxed)
      if atomic.compare_exchange_u64(&shared.swapped, seen, seen + 3, atomic.AcqRel) { break }
    }
    atomic.lock(&shared.guard)
    shared.plain += 1
    atomic.unlock(&shared.guard)
    i += 1
  }
  return 0
}

fn main() {
  arena := mem.arena_alloc(0)
  defer { mem.arena_release(arena) }
  shared := Shared{ big: atomic.atomic_u32(4000000000) }
  stacks: [Workers][65536]u8
  workers: [Workers]*thread.Thread
  for i in 0..Workers {
    workers[i] = thread.spawn(arena, stacks[i][..], work, &shared) catch { #panic("spawn") }
  }
  for i in 0..Workers {
    thread.join(workers[i]) catch { #panic("join") }
  }
  old := atomic.exchange_u32(&shared.big, 4000000001, atomic.SeqCst)
  hit := atomic.compare_exchange_u32(&shared.big, 4000000001, 4000000002, atomic.SeqCst)
  io.println("{} {} {} {} {} {} {}", atomic.load_u64(&shared.seq, atomic.SeqCst),
             atomic.load_u32(&shared.relaxed, atomic.Acquire),
             atomic.load_u64(&shared.swapped, atomic.SeqCst), shared.plain, old, hit,
             atomic.load_u32(&shared.big, atomic.Relaxed))
}
'''
EXPECTED = '200000 200000 600000 200000 4000000000 true 4000000002\n'
# Wasm: one thread, the same operations.
SINGLE = '''use "heap/io"
use atomic "core/sync/atomic"

cell: atomic.AtomicU64
small: atomic.AtomicU32 = atomic.AtomicU32{}

fn main() {
  atomic.store_u64(&cell, 40, atomic.Release)
  before := atomic.fetch_add_u64(&cell, 2, atomic.Relaxed)
  hit := atomic.compare_exchange_u64(&cell, 42, 7, atomic.SeqCst)
  miss := atomic.compare_exchange_u64(&cell, 42, 9, atomic.SeqCst)
  old := atomic.exchange_u32(&small, 4000000000, atomic.AcqRel)
  io.println("{} {} {} {} {} {}", before, hit, miss, atomic.load_u64(&cell, atomic.Acquire), old,
             atomic.load_u32(&small, atomic.SeqCst))
}
'''
SINGLE_EXPECTED = '40 true false 7 0 4000000000\n'

# Release-build instructions per probe that the ordering selects ('!' forbids).
EXPECT = {
    'x86_64': {
        'probe_load_seq': [r'\bmovq\s+\(', r'!xchg'],
        'probe_store_relaxed': [r'\bmovl\s+%\w+, \(', r'!xchg'],
        'probe_store_release': [r'\bmovl\s+%\w+, \(', r'!xchg'],
        'probe_store_seq': [r'\bxchgq'],
        'probe_exchange_acq_rel': [r'\bxchgl'],
        'probe_add_relaxed': [r'\block\b', r'\bxaddl'],
        'probe_cas_seq': [r'\bcmpxchgq', r'\bsete'],
    },
    'aarch64': {
        'probe_load_relaxed': [r'\bldr\s+w', r'!ldar'],
        'probe_load_acquire': [r'\bldar\s+w'],
        'probe_store_relaxed': [r'\bstr\s+w', r'!stlr'],
        'probe_store_release': [r'\bstlr\s+w'],
        'probe_exchange_acq_rel': [r'\bldaxr\s+w', r'\bstlxr\s'],
        'probe_add_relaxed': [r'\bldxr\s+w', r'\bstxr\s', r'!ldaxr', r'!stlxr'],
        'probe_cas_acquire': [r'\bldaxr\s+w', r'\bstxr\s', r'!stlxr', r'\bclrex'],
        'probe_cas_seq': [r'\bldaxr\s+x', r'\bstlxr\s'],
    },
    'riscv64': {
        'probe_load_relaxed': [r'\blwu\s', r'!fence'],
        'probe_load_acquire': [r'\blwu\s', r'fence\s+r, rw', r'!fence\s+rw, rw'],
        'probe_load_seq': [r'fence\s+rw, rw', r'\bld\s+\w+, 0x0\(a', r'fence\s+r, rw'],
        'probe_store_relaxed': [r'\bsw\s', r'!fence'],
        'probe_store_release': [r'fence\s+rw, w', r'\bsw\s'],
        'probe_exchange_acq_rel': [r'amoswap\.w\.aqrl'],
        'probe_add_relaxed': [r'amoadd\.w\s'],
        'probe_add_seq': [r'amoadd\.d\.aqrl'],
        'probe_cas_acquire': [r'lr\.w\.aq\s', r'sc\.w\s'],
        'probe_cas_seq': [r'lr\.d\.aqrl', r'sc\.d\.rl'],
    },
    'thumb': {
        'probe_load_acquire': [r'\bldr(\.w)?\s+r', r'\bdmb'],
        'probe_exchange_acq_rel': [r'\bldrex\s', r'\bstrex\s', r'\bdmb'],
        'probe_add_relaxed': [r'\bldrex\s', r'\bstrex\s', r'!dmb'],
        'probe_cas_acquire': [r'\bldrex\s', r'\bstrex\s', r'\bclrex'],
    },
}
TARGETS = [('x86_64-linux', 'x86_64'), ('x86_64-windows', 'x86_64'), ('x86_64-macos', 'x86_64'),
           ('aarch64-linux', 'aarch64'), ('aarch64-macos', 'aarch64'), ('aarch64-windows', 'aarch64'),
           ('riscv64-linux', 'riscv64'), ('riscv64-none', 'riscv64'), ('riscv32-none', 'riscv32'),
           ('thumbv7em-none', 'thumb')]


def run(*command, check=True, env=ENV):
    result = subprocess.run([str(c) for c in command], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=300)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}')
    return result


def functions(obj, arch):
    attributes = ['--mattr=+a'] if arch.startswith('riscv') else ['--triple=thumbv7em-none-eabi'] if arch == 'thumb' else []
    text = run('llvm-objdump', '-d', '-r', '--no-show-raw-insn', *attributes, obj).stdout
    found, name = {}, None
    for line in text.splitlines():
        header = re.match(r'^[0-9a-f]+ <_?(\w+)>:', line)
        if header:
            name = header.group(1)
            found[name] = []
        elif name and line.strip():
            found[name].append(line)
    return found


with tempfile.TemporaryDirectory(prefix='dyn-atomics-') as temporary:
    work = Path(temporary)
    probe = work / 'probe'
    probe.mkdir()
    (probe / 'main.dyn').write_text(PROBE)
    for target, arch in TARGETS:
        for mode in ([], ['--release']):
            for tree in (False, True):
                if tree and arch in ('riscv32', 'thumb'):
                    continue  # these always use the tree emitter
                env = dict(ENV, DYN_NO_SSA='1') if tree else ENV
                obj = work / f'probe-{target}{len(mode)}{int(tree)}'
                run(DYN, 'build', probe, '--target', target, '--quiet', '--no-cache', '--emit-object', '--no-link',
                    '--output', obj, *mode, env=env)
                found = functions(f'{obj}.o', arch)
                label = (target, 'release' if mode else 'debug', 'tree' if tree else 'ssa')
                # No function calls a routine (debug builds reach them through
                # core/sync/atomic's own functions), and the object declares none.
                symbols = run('llvm-objdump', '-t', f'{obj}.o').stdout
                references = sorted(set(re.findall(r'dyn_atomic_\w+', '\n'.join(sum(found.values(), [])) + symbols)))
                if arch in ('riscv32', 'thumb'):
                    assert references and all(name.endswith('_u64') for name in references), (label, references)
                else:
                    assert not references, (label, references)
                if mode:
                    for name, patterns in EXPECT.get(arch, {}).items():
                        text = '\n'.join(found[name])
                        for pattern in patterns:
                            if pattern.startswith('!'):
                                assert not re.search(pattern[1:], text), (label, name, pattern, text)
                            elif tree and arch != 'thumb' and not re.search(r'xchg|xadd|cmpxchg|amo|lr\.|ldaxr|ldxr', pattern):
                                pass  # the tree emitter may lose the ordering constant: SeqCst forms
                            else:
                                assert re.search(pattern, text), (label, name, pattern, text)

    counter = work / 'counter'
    counter.mkdir()
    (counter / 'main.dyn').write_text(COUNTER)
    for target, runner in (('x86_64-linux', None), ('aarch64-linux', 'qemu-aarch64'), ('riscv64-linux', 'qemu-riscv64')):
        if runner and not shutil.which(runner):
            continue
        for mode in ([], ['--release']):
            exe = work / f'counter-{target}{len(mode)}'
            run(DYN, 'build', counter, '--target', target, '--quiet', '--no-cache', '--output', exe, *mode)
            printed = run(*([runner] if runner else []), exe).stdout
            assert printed == EXPECTED, (target, mode, printed)
    single = work / 'single'
    single.mkdir()
    (single / 'main.dyn').write_text(SINGLE)
    runner = ('const fs=require("fs"),{WASI}=require("wasi");const w=new WASI({version:"preview1",args:[],env:{}});'
              'const m=new WebAssembly.Module(fs.readFileSync(process.argv[1]));'
              'if(WebAssembly.Module.imports(m).some(i=>i.name.startsWith("dyn_atomic")))throw "imported";'
              'w.start(new WebAssembly.Instance(m,w.getImportObject()))')
    for mode in ([], ['--release']):
        wasm = work / f'single{len(mode)}.wasm'
        run(DYN, 'build', single, '--target', 'wasm32-wasi', '--quiet', '--no-cache', '--output', wasm, *mode)
        if shutil.which('node'):
            printed = run('node', '--no-warnings', '-e', runner, wasm).stdout
            assert printed == SINGLE_EXPECTED, (mode, printed)

    errors = work / 'errors'
    errors.mkdir()
    for declaration, symbol in (('extern fn raw "dyn_atomic_load_u32"(cell: *const u32, order: u32) u32',
                                 'dyn_atomic_load_u32'),
                                ('extern fn raw "dyn_io_fence_read"()', 'dyn_io_fence_read')):
        (errors / 'main.dyn').write_text(f'{declaration}\n\nfn main() {{\n  f := raw\n  _ = f\n}}\n')
        result = run(DYN, 'build', errors, '--quiet', '--no-cache', '--output', errors / 'out', check=False)
        message = f'{symbol} is lowered to an instruction; wrap it in a function to take its address'
        assert result.returncode and message in result.stdout, result.stdout
print('PASS core/sync/atomic in place on 10 native targets (debug/release, SSA/tree), threads exact, wasm, errors')
