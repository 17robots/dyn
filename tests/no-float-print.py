#!/usr/bin/env python3
"""--no-float programs print enums, integers, booleans and text on every
native target, and the float formatting code stays out of them.

heap/fmt reads an enum's variant name through reflection, and reflection
rewrites an any's bytes (reflect.point). That used to keep every `case` arm
on any alive, so `console.println("{}", color)` pulled put_f64 into a --no-float
program, which then failed to build. Now a rewritten any may hold only a
type some TypeInfo names: a boxed type, a #typeof(T) type, or a type inside
one of them. tests/no-float-print builds as an object for each native target
in debug and release; every instruction is scanned for FP/SIMD registers and
no symbol names float formatting. The host build, and the riscv32/thumbv7em
bare-metal images under QEMU when it is installed, print the expected line.

The pruning stays sound: an f64 field read through reflect.point, from a
boxed struct and from #typeof(T), still reaches the f64 arm (debug and
release), and printing a struct with an f64 field under --no-float is still
an error. Wasm has no FP register state, so --no-float is rejected there."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
PROGRAM = ROOT / 'tests/no-float-print'
EXPECTED = 'Blue High 42 -7 probe true\n2a\n81985283260 637115 8444509509297079181\n'
TARGETS = ('x86_64-linux', 'aarch64-linux', 'riscv64-linux', 'x86_64-macos', 'aarch64-macos', 'x86_64-windows',
           'aarch64-windows', 'x86_64-none', 'aarch64-none', 'riscv64-none', 'riscv32-none', 'thumbv7em-none')
FLOAT_SYMBOL = re.compile(r'(f32|f64|float|double)', re.IGNORECASE)


def run(*command, check=True, timeout=180):
    result = subprocess.run([str(c) for c in command], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=timeout)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}')
    return result


def fp_instructions(obj, target):
    found = []
    if target.startswith('thumb'):
        options = ['--triple=thumbv7em-none-eabihf', '--mattr=+vfp4,+fp-armv8d16']
    elif target.startswith('riscv'):
        # Dyn's RISC-V objects carry no attributes section: name the
        # extensions, or objdump prints F/D instructions as <unknown>.
        options = ['--mattr=+m,+a,+f,+d,+c']
    else:
        options = []
    for line in run('llvm-objdump', '-d', '--no-show-raw-insn', *options, obj).stdout.splitlines():
        m = re.match(r'^\s*[0-9a-f]+:\s+(\S+)\s*(.*)$', line)
        if not m:
            continue
        mnemonic, operands = m.group(1), m.group(2).split('<')[0].split('@')[0]
        if mnemonic == '<unknown>':
            # Thumb literal pools disassemble as data; other targets have none.
            bad = not target.startswith('thumb')
        elif target.startswith('x86'):
            bad = mnemonic.startswith('f') or re.search(r'%[xyz]mm|%st\b|%mm', operands)
        elif target.startswith('riscv'):
            bad = (mnemonic.startswith('f') and not mnemonic.startswith('fence')) or \
                re.search(r'\b(f[0-9]+|ft[0-9]+|fs[0-9]+|fa[0-9]+|frm|fflags|fcsr)\b', operands)
        elif target.startswith('thumb'):
            bad = mnemonic.startswith('v') or re.search(r'\b[sdq]([0-9]|[12][0-9]|3[01])\b', operands) or \
                re.search(r'\b(fpscr|fpexc)\b', operands)
        else:
            bad = mnemonic.startswith('f') or mnemonic in ('scvtf', 'ucvtf') or \
                re.search(r'\b[vqdshb]([0-9]|[12][0-9]|3[01])\b', operands)
        if bad:
            found.append(line.strip())
    return found


def float_symbols(path):
    names = []
    for line in run('llvm-nm', path).stdout.splitlines():
        name = line[line.rfind(' ') + 1:] if ' ' in line.strip() else line.strip()
        if FLOAT_SYMBOL.search(name):
            names.append(name)
    return names


def qemu(target, image):
    machine = {'riscv32-none': ['qemu-system-riscv32', '-machine', 'virt', '-bios', 'none'],
               'thumbv7em-none': ['qemu-system-arm', '-machine', 'mps2-an500', '-semihosting-config',
                                  'enable=on,target=native']}[target]
    if not shutil.which(machine[0]):
        print(f'SKIP {target} image run: {machine[0]} unavailable', flush=True)
        return None
    result = subprocess.run([*machine, '-nographic', '-monitor', 'none', '-serial', 'stdio', '-kernel', str(image)],
                            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=60)
    assert result.returncode == 0, (target, result.returncode, result.stdout, result.stderr)
    return result.stdout.decode()


FORGED = '''use "std/console"
use reflect "core/reflect"

struct Point {
  x: f64,
  y: i32,
}

fn describe(value: any) {
  case value {
    f64(item) => {
      console.println("f64 {}", item)
    }
    i32(item) => {
      console.println("i32 {}", item)
    }
    _ => {
      console.println("other")
    }
  }
}

// Fields of a boxed struct: the closure of the boxed types.
fn fields(value: any) {
  info := #typeof(value)
  for member in info.fields {
    field: any
    reflect.point(&field, member.type_id, reflect.address(value) + #cast(usize, member.value))
    describe(field)
  }
}

struct Pair {
  left: f64,
  right: u8,
}

fn main() {
  fields(Point{x: 1.5, y: 7})
  // Fields named only by #typeof(T): Pair is never boxed.
  pair := Pair{left: 2.25, right: 3}
  info := #typeof(Pair)
  field: any
  reflect.point(&field, info.fields[0].type_id, #cast(usize, &pair) + #cast(usize, info.fields[0].value))
  describe(field)
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-no-float-print-') as temporary:
    work = Path(temporary)
    for target in TARGETS:
        for mode in ([], ['--release']):
            obj = work / f'{target}-{len(mode)}'
            run(DYN, 'build', PROGRAM, '--no-float', '--target', target, '--quiet', '--no-cache', '--emit-object',
                '--no-link', '--output', obj, *mode)
            path = str(obj) + '.o'
            bad = fp_instructions(path, target)
            assert not bad, (target, mode, bad[:10])
            names = float_symbols(path)
            assert not names, (target, mode, names)
    # The same program without the flag reaches the float code, so the scans see something.
    plain = work / 'plain'
    run(DYN, 'build', PROGRAM, '--target', 'thumbv7em-none', '--quiet', '--no-cache', '--emit-object', '--no-link',
        '--output', plain)
    assert fp_instructions(str(plain) + '.o', 'thumbv7em-none'), 'thumbv7em code no longer uses VFP registers'
    for mode in ([], ['--release']):
        exe = work / f'host{len(mode)}'
        run(DYN, 'build', PROGRAM, '--no-float', '--quiet', '--no-cache', '--output', exe, *mode)
        assert run(exe).stdout == EXPECTED
        assert not [name for name in float_symbols(exe) if 'heap.fmt' in name], float_symbols(exe)
        for target in ('riscv32-none', 'thumbv7em-none'):
            image = work / f'{target}-{len(mode)}.elf'
            run(DYN, 'build', PROGRAM, '--no-float', '--target', target, '--quiet', '--no-cache', '--output', image,
                *mode)
            output = qemu(target, image)
            assert output is None or output.replace('\r\n', '\n') == EXPECTED, (target, mode, output)
    forged = work / 'forged'
    forged.mkdir()
    (forged / 'main.dyn').write_text(FORGED)
    for mode in ([], ['--release']):
        exe = work / f'forged{len(mode)}'
        run(DYN, 'build', forged, '--quiet', '--no-cache', '--output', exe, *mode)
        assert run(exe).stdout == 'f64 1.5\ni32 7\nf64 2.25\n', (mode, run(exe).stdout)
    fields = work / 'fields'
    fields.mkdir()
    (fields / 'main.dyn').write_text('use "std/console"\n\nstruct Reading {\n  celsius: f64,\n}\n\n'
                                     'fn main() {\n  console.println("{}", Reading{celsius: 0.5})\n}\n')
    result = run(DYN, 'build', fields, '--no-float', '--quiet', '--no-cache', '--output', work / 'r', check=False)
    assert result.returncode != 0 and '--no-float: function \'core.fmt.put_f64\'' in result.stdout, result.stdout
    for target in ('wasm32-wasi', 'wasm32-browser'):
        result = run(DYN, 'build', PROGRAM, '--no-float', '--target', target, '--quiet', '--no-cache', '--output',
                     work / 'w', check=False)
        assert result.returncode == 2 and '--no-float applies to native targets' in result.stdout, result.stdout
print(f'PASS --no-float printing: enums, integers and text on {len(TARGETS)} native targets (debug/release) '
      'with no FP instruction or float symbol; reflected anys keep their arms')
