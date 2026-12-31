#!/usr/bin/env python3
"""export fn: a Dyn body under an exact, global, always-kept linker symbol.

C calls exported functions from the root and from an imported module in debug
and release; the symbols survive inlining and dead-code removal on hosted,
bare-metal and wasm output; each rejected form reports its error."""
import os
from pathlib import Path
import platform
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

MAIN = '''#file(raw)
use "std/console"
use "handlers"

extern fn call_from_c "c_calls_exports"(value: u64) u64

export fn add_one "test_add_one"(value: u64) u64 {
  return value + 1
}

export fn never_called "test_never_called"(value: u32) u32 {
  return value * 3
}

fn main() {
  console.println("{}", add_one(41))
  console.println("{}", call_from_c(10))
}
'''
HANDLERS = '''#file(raw)
export fn double "test_double"(value: u64) u64 {
  return value * 2
}
'''
HELPER = '''#include <stdint.h>
uint64_t test_add_one(uint64_t);
uint64_t test_double(uint64_t);
uint32_t test_never_called(uint32_t);
uint64_t c_calls_exports(uint64_t value) {
  return test_double(test_add_one(value)) + test_never_called(1);
}
'''


def run(*command, check=True, cwd=None):
    result = subprocess.run([str(c) for c in command], env=ENV, cwd=cwd, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, timeout=180)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}')
    return result


def global_text_symbols(path):
    out = run('nm', path).stdout
    return {line.split()[-1] for line in out.splitlines() if ' T ' in line}


with tempfile.TemporaryDirectory(prefix='dyn-export-') as temporary:
    work = Path(temporary)
    app = work / 'app'
    (app / 'handlers').mkdir(parents=True)
    (app / 'main.dyn').write_text(MAIN)
    (app / 'handlers/handlers.dyn').write_text(HANDLERS)
    (work / 'helper.c').write_text(HELPER)
    run('cc', '-c', work / 'helper.c', '-o', work / 'helper.o')
    for mode in ([], ['--release']):
        out = work / ('app-release' if mode else 'app-debug')
        run(DYN, 'build', app, '--quiet', '--no-cache', '--link', work / 'helper.o', '--output', out, *mode)
        printed = run(out).stdout
        assert printed == '42\n25\n', printed
        symbols = global_text_symbols(out)
        for name in ('test_add_one', 'test_never_called', 'test_double'):
            assert name in symbols, (mode, name, sorted(symbols))
        for target in ('riscv64-none', 'aarch64-linux', 'riscv32-none'):
            obj = work / f'{target}{"-release" if mode else ""}'
            run(DYN, 'build', app, '--target', target, '--quiet', '--no-cache', '--emit-object', '--no-link',
                '--output', obj, *mode)
            symbols = global_text_symbols(str(obj) + '.o')
            for name in ('test_add_one', 'test_never_called', 'test_double'):
                assert name in symbols, (target, mode, name)
    wasm = work / 'app.wasm'
    (app / 'main.dyn').write_text(MAIN.replace('extern fn call_from_c "c_calls_exports"(value: u64) u64\n', '')
                                  .replace('  console.println("{}", call_from_c(10))\n', ''))
    run(DYN, 'build', app, '--target', 'wasm32-wasi', '--quiet', '--no-cache', '--output', wasm)
    data = wasm.read_bytes()
    for name in (b'test_add_one', b'test_never_called', b'test_double'):
        assert name in data, name
    assert run(DYN, 'fmt', '--check', app).returncode == 0
    vet = run(DYN, 'vet', app, check=False)
    assert 'never used' not in vet.stdout, vet.stdout

    errors = work / 'errors'
    errors.mkdir()
    cases = [
        ('export fn a "same"() {\n}\n\nexport fn b "same"() {\n}\n',
         ['export symbol is already exported in this build', 'note: first exported here']),
        ('#file(raw)\nextern fn ext "c_thing"() u32\n\nexport fn c "c_thing"() u32 {\n  return 1\n}\n',
         ['export symbol is also declared by an extern fn in this build', 'note: the extern fn is declared here']),
        ('#file(raw)\nextern data "c_data": u32\n\nexport fn d "c_data"() {\n}\n',
         ['export symbol is also declared as extern data in this build', 'note: the extern data is declared here']),
        ('export fn e "dyn_mine"() {\n}\n', ['export symbols starting with dyn_ are reserved']),
        ('export fn f "_start"() {\n}\n', ['export symbol is reserved for the program entry']),
        ('export fn f "main"() {\n}\n', ['export symbol is reserved for the program entry']),
        ('export fn g "bad-name"() {\n}\n', ['export symbol must be a non-empty linker symbol']),
        ('export fn g "drivers.uart.init"() {\n}\n', ["export symbols cannot contain '.'"]),
        ('export count := 3\n', ['export declares a function']),
        ('export fn h "h"(items: []u8) {\n}\n', ['export fn parameter needs a C boundary type']),
        ('export fn h "h"(value: any) {\n}\n', ['export fn parameter needs a C boundary type']),
        ('export fn i "i"() []const u8 {\n  return "x"\n}\n', ['export fn result needs a C boundary type']),
        ('enum Bad {\n  Broken\n}\n\nexport fn j "j"() u32!Bad {\n  return 1\n}\n',
         ['export fn result needs a C boundary type']),
        ('export fn k<T> "k"(value: T) {\n}\n', ['export fn cannot be generic']),
        ('export fn l(value: u32) {\n}\n', ['export fn needs its linker symbol']),
    ]
    for source, expected in cases:
        (errors / 'main.dyn').write_text(source + '\nfn main() {\n}\n')
        result = run(DYN, 'build', errors, '--quiet', '--no-cache', '--output', errors / 'out', check=False)
        assert result.returncode != 0, source
        for text in expected:
            assert text in result.stdout, (source, result.stdout)
    # `export` is a declaration keyword, like `extern`; a local may still use the word.
    (errors / 'main.dyn').write_text('fn main() {\n  export := 3\n  export += 1\n}\n')
    run(DYN, 'build', errors, '--quiet', '--no-cache', '--output', errors / 'out')

    # Ordinary root `pub fn` and `pub` globals in an executable must stay hidden
    # from `.dynsym` so they cannot interpose libc calls made by shared libraries.
    if platform.system() == 'Linux':
        interpose = work / 'interpose'
        interpose.mkdir()
        (work / 'shlib.c').write_text(
            '#include <fcntl.h>\n'
            '#include <unistd.h>\n'
            'int shlib_open_close(void) {\n'
            '  int fd = open("/dev/null", O_RDONLY);\n'
            '  return fd >= 0 && close(fd) == 0 ? 7 : -1;\n'
            '}\n'
        )
        shlib = work / 'libshlib.so'
        run('cc', '-shared', '-fPIC', work / 'shlib.c', '-o', shlib)
        (interpose / 'main.dyn').write_text(
            '#file(raw)\n'
            'use "std/console"\n'
            'extern fn shlib_open_close() i32\n'
            'pub errno: i64 = 123\n'
            'pub fn close(p: *i64) i64 {\n'
            '  return p.* + errno\n'
            '}\n'
            'fn main() {\n'
            '  if shlib_open_close() != 7 { #panic("shlib close failed") }\n'
            '  x: i64 = 42\n'
            '  console.println("{}", close(&x))\n'
            '}\n'
        )
        for mode in ([], ['--release']):
            out = work / ('interpose-release' if mode else 'interpose-debug')
            run(DYN, 'build', interpose, '--quiet', '--no-cache', '--link', shlib, '--output', out, *mode)
            env_run = dict(ENV, LD_LIBRARY_PATH=str(work))
            res = subprocess.run([str(out)], env=env_run, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
            assert res.returncode == 0 and res.stdout == '165\n', (mode, res.returncode, res.stdout)
print('PASS export fn: C calls, kept global symbols on four targets and wasm, hidden executable pub symbols, and every rejected form')
