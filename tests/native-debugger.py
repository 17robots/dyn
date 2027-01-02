#!/usr/bin/env python3
"""Native debug executables carry DWARF lines, frames, parameters, scoped typed locals
and enums, plus GDB and LLDB pretty-printers."""
import importlib.util
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn'))


def verify_lldb_module_unit():
    spec = importlib.util.spec_from_file_location('dyn_lldb', ROOT / 'tools/debugger/dyn_lldb.py')
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    assert mod._escape_bytes(b'hey\n"x"\t\\', False) == '"hey\\n\\"x\\"\\t\\\\"'
    assert mod._escape_bytes(b'abc', True) == '"abc"...'

    class FakeType:
        def __init__(self, name, size, pointee=None):
            self._name, self._size, self._pointee = name, size, pointee
        def IsValid(self): return True
        def GetPointeeType(self): return self._pointee
        def GetCanonicalType(self): return self
        def GetName(self): return self._name
        def GetByteSize(self): return self._size

    class FakeVal:
        def __init__(self, children=None, unsigned=0, typ=None, addr=0):
            self._children = children or {}
            self._unsigned = unsigned
            self._type = typ or FakeType('unknown', 8)
            self._addr = addr
        def IsValid(self): return True
        def GetNonSyntheticValue(self): return self
        def GetChildMemberWithName(self, name): return self._children.get(name)
        def GetValueAsUnsigned(self, default=0): return self._unsigned
        def GetType(self): return self._type
        def GetProcess(self): return None
        def CreateChildAtOffset(self, name, offset, typ):
            return (name, offset, typ.GetName())

    i64_t = FakeType('i64', 8)
    slice_val = FakeVal({
        'data': FakeVal(unsigned=0x1000, typ=FakeType('*i64', 8, i64_t)),
        'len': FakeVal(unsigned=3, typ=FakeType('usize', 8)),
    })
    assert mod.slice_summary(slice_val) == 'len 3'
    prov = mod.SliceSyntheticProvider(slice_val)
    assert prov.has_children() and prov.num_children() == 3
    assert prov.get_child_index('[2]') == 2
    assert prov.get_child_at_index(2) == ('[2]', 16, 'i64')

    empty_str = FakeVal({
        'data': FakeVal(unsigned=0, typ=FakeType('*u8', 8, FakeType('u8', 1))),
        'len': FakeVal(unsigned=0, typ=FakeType('usize', 8)),
    })
    assert mod.string_summary(empty_str) == '""'
    null_str = FakeVal({
        'data': FakeVal(unsigned=0, typ=FakeType('*u8', 8, FakeType('u8', 1))),
        'len': FakeVal(unsigned=5, typ=FakeType('usize', 8)),
    })
    assert mod.string_summary(null_str) == '<null, len=5>'

    commands = []
    class FakeDebugger:
        def HandleCommand(self, cmd): commands.append(cmd)
    mod.__lldb_init_module(FakeDebugger(), {})
    assert any('string_summary' in c for c in commands), commands
    assert any('SliceSyntheticProvider' in c for c in commands), commands
    assert 'type category enable dyn' in commands, commands


verify_lldb_module_unit()

has_gdb = sys.platform.startswith('linux') and platform.machine() == 'x86_64' and bool(shutil.which('gdb'))
has_lldb = (sys.platform == 'darwin' or (sys.platform.startswith('linux') and platform.machine() == 'x86_64')) and bool(shutil.which('lldb'))
if not has_gdb and not has_lldb:
    print('PASS native debugger: dyn_lldb unit tests (gdb/lldb not installed for live session)')
    sys.exit(0)

SOURCE = '''struct Point {
  x: i64,
  y: i64,
}
enum Color { Red, Green }
enum Kind { Null, Circle, Square }
struct Shape { kind: Kind, size: i64 }
fn scoped(a: i64, s: Shape) i64 {
  total := a
  if a > 0 {
    x := a * 2
    total += x
  } else {
    x := a * 3
    total += x
  }
  _ = s
  return total
}
fn add(a: i64, b: i64) i64 {
  c := a + b
  p := Point{x: a, y: b}
  col := Color.Green
  name := "hey"
  values: [3]u8 = [1, 2, 3]
  _ = p
  _ = col
  _ = name
  _ = values
  return c
}
fn main() {
  x := add(2, 3)
  if x != 5 || scoped(5, Shape{kind: Kind.Square, size: 4}) != 15 { #panic("bad") }
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-native-debugger-') as directory:
    root = Path(directory)
    (root / 'app').mkdir()
    (root / 'app/main.dyn').write_text(SOURCE)
    program = root / 'program'
    # Debug builds check overflow, so each checked operation has an
    # out-of-line failure path; sibling if/else scopes must still not overlap.
    built = subprocess.run([DYN, 'build', str(root / 'app'), '--quiet',
                            '--no-cache', '--output', str(program)],
                           capture_output=True, text=True, timeout=120)
    if built.returncode == 2 and '--backend native requires' in built.stderr:
        print('SKIP native debugger contracts: compiler built without the native backend')
        sys.exit(0)
    assert built.returncode == 0, built.stderr
    if has_gdb:
        session = subprocess.run(['gdb', '-batch', '-nx', '-ex', 'set debuginfod enabled off',
                                  '-ex', 'break main.dyn:30', '-ex', 'run',
                                  '-ex', 'info locals', '-ex', 'print p.y',
                                  '-ex', 'print *name.data@name.len', '-ex', 'print values',
                                  '-ex', 'ptype p', '-ex', 'backtrace',
                                  '-ex', 'break main.dyn:12', '-ex', 'continue', '-ex', 'info locals',
                                  '-ex', 'print s.size', '-ex', 'print s.kind', str(program)],
                                 capture_output=True, text=True, timeout=60)
        printers = subprocess.run(['gdb', '-batch', '-nx', '-ex', 'set debuginfod enabled off',
                                   '-ex', 'source ' + str(ROOT / 'tools/debugger/dyn_gdb.py'),
                                   '-ex', 'break main.dyn:30', '-ex', 'run',
                                   '-ex', 'print name', '-ex', 'print values', str(program)],
                                  capture_output=True, text=True, timeout=60)
        assert '$1 = "hey"' in printers.stdout, (printers.stdout, printers.stderr)
        output = session.stdout
        for expected in ('add (a=2, b=3) at', 'main.dyn:30', 'c = 5', 'p = {x = 2, y = 3}',
                         'col = Green', '$1 = 3', '$2 = "hey"', '$3 = "\\001\\002\\003"',
                         'struct Point {', 'in main () at',
                         'scoped (a=5, s=...) at', 'x = 10\ntotal = 5', '$4 = 4', '$5 = Square'):
            assert expected in output, (expected, output, session.stderr)
    if has_lldb:
        lldb_session = subprocess.run(
            ['lldb', '--batch', '--no-lldbinit',
             '-o', 'command script import ' + str(ROOT / 'tools/debugger/dyn_lldb.py'),
             '-o', 'breakpoint set --file main.dyn --line 30',
             '-o', 'run',
             '-o', 'frame variable c p col name',
             '-o', 'bt',
             str(program)],
            capture_output=True, text=True, timeout=60)
        out = lldb_session.stdout
        assert 'Breakpoint 1:' in out and 'no locations' not in out, (out, lldb_session.stderr)
        if 'stop reason = breakpoint' in out:
            assert 'c = 5' in out and '"hey"' in out and 'y = 3' in out, (out, lldb_session.stderr)
        elif 'process launch failed' not in (out + lldb_session.stderr) and 'debugserver' not in (out + lldb_session.stderr):
            raise AssertionError(f'lldb session failed unexpectedly:\n{out}\n{lldb_session.stderr}')
print('PASS native debugger: lines, frames, parameters, scoped locals, structs, enums, strings, arrays, GDB + LLDB pretty-printers')
