#!/usr/bin/env python3
"""Type patterns, generic literals and adapting constants, with the errors for
mixed bitwise comparisons, comparison chains, shadowing and `is`."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ERRORS = {
    # A branch on a constant is still type-checked: folding is not `when`.
    'fn count<K>(key: K) usize {\n  if #typeof(K).kind == TypeKind.Slice {\n    return key.len\n  }\n  return 1\n}\nfn main() {\n  _ = count(4)\n}\n':
        'field access requires struct or struct pointer',
    'use "heap/container/map"\nuse "heap/mem"\nstruct P { x: i32 }\nfn main() {\n  m := map.make_in<P, i32>(mem.arena_alloc(0))\n  map.release(&m)\n}\n':
        'map.make: keys must be integers, enums, bools, pointers or text; use map.make_with for other keys',
    'fn only<K>(key: K) K {\n  #assert(#typeof(K).kind == TypeKind.Integer, "only integers")\n  return key\n}\nfn main() {\n  _ = only(true)\n}\n':
        '#assert failed: only integers',
    'fn main() {\n  big: u64 = 1\n  at: usize = big\n  _ = at\n}\n':
        'initializer type mismatch',
    'fn main() {\n  n: u32 = 1\n  at: isize = n\n  _ = at\n}\n':
        'initializer type mismatch',
    'fn main() {\n  f: u32 = 1\n  if f & 1 == 0 { }\n}\n':
        'mixing a bitwise operator with a comparison needs parentheses',
    'fn main() {\n  a := 1\n  b := 2\n  if a < b < 3 { }\n}\n':
        'comparisons do not chain',
    'fn main() {\n  a := true\n  if a == a == a { }\n}\n':
        'comparisons do not chain',
    'fn f(v: any) {\n  case v {\n    is i32 => { }\n    _ => { }\n  }\n}\nfn main() { f(true) }\n':
        'type patterns do not use `is`',
    'const BIG := 300\nfn main() {\n  x: u8 = BIG\n  _ = x\n}\n':
        'integer literal is not representable in expected type',
    'fn main() {\n  a := 1\n  a := 2\n  _ = a\n}\n':
        'locals never shadow',
    'fn main() {\n  for i in 0..3 {\n    i := 4\n    _ = i\n  }\n}\n':
        'loop variable of an enclosing loop',
    'fn f() i32 { return 1 }\nstruct S { x: i32 = f() }\nfn main() {}\n':
        'a field default must be a compile-time value',
    'enum E { A = 1, B }\nfn main() {}\n':
        'the first enum variant must be 0',
    'enum E { A, B = 5, C = 3 }\nfn main() {}\n':
        'enum values must increase',
    'enum E { A, B(i32) = 4 }\nfn main() {}\n':
        'an enum with payloads cannot set variant values',
}
with tempfile.TemporaryDirectory(prefix='dyn-language-forms-') as temporary:
    for name, flags in (('debug', ['--debug']), ('release', ['--release', '--opt-level', '3'])):
        program = Path(temporary) / name
        subprocess.run([DYN, 'build', str(ROOT / 'tests/language-forms'), *flags, '--quiet', '--no-cache',
                        '--output', str(program)], check=True, timeout=120)
        result = subprocess.run([str(program)], capture_output=True, text=True, timeout=30)
        assert result.returncode == 0 and result.stdout == 'ok 1\n', (name, result)
    for index, (source, message) in enumerate(ERRORS.items()):
        project = Path(temporary) / f'error-{index}'
        project.mkdir()
        (project / 'main.dyn').write_text(source)
        result = subprocess.run([DYN, 'check', str(project)], capture_output=True, text=True, timeout=60)
        assert result.returncode != 0 and message in result.stderr, (source, result.stderr)
    # A panic skips defers: the handler runs, then the panic reports and exits.
    crash = Path(temporary) / 'crash'
    crash.mkdir()
    (crash / 'main.dyn').write_text('use "std/console"\nuse "core/panic"\n'
        'fn report(message: []const u8) { console.eprintln("report: {}", message) }\n'
        'fn work() {\n  defer console.eprintln("cleanup")\n  #panic("disk full")\n}\n'
        'fn main() {\n  panic.set_handler(report)\n  work()\n}\n')
    for name, flags in (('debug', ['--debug']), ('release', ['--release'])):
        program = crash / name
        subprocess.run([DYN, 'build', str(crash), *flags, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=120)
        result = subprocess.run([str(program)], capture_output=True, text=True, timeout=30)
        assert result.returncode == 101 and result.stderr.startswith('report: disk full\ndisk full\n'), result
    # Wasm traps on a panic without a hook; the handler module still links there.
    wasm = crash / 'crash.wasm'
    subprocess.run([DYN, 'build', str(crash), '--target', 'wasm32-wasi', '--quiet', '--no-cache', '--output', str(wasm)],
                   check=True, timeout=120)
    assert b'dyn_set_panic_hook' not in wasm.read_bytes()
    # One-statement blocks written on one line keep their line.
    result = subprocess.run([DYN, 'fmt', '--check', str(ROOT / 'tests/language-forms')],
                            capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result
print('PASS language forms')
