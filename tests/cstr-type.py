#!/usr/bin/env python3
"""Built-in `cstr` type: literal adaptation, trailing NUL in .rodata, empty cstr,
nil/equality, casts, globals/consts, C FFI boundary, and compile-time NUL checks."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

PROGRAM = '''#file(raw)
use "core/bytes"
use "core/c"

const ConstGreeting: cstr = "const hello"
global_name: cstr = "global dyn"
global_nil: cstr

struct Entry {
  label: cstr,
  empty: cstr,
}

fn cstr_len(s: cstr) usize {
  if s == nil { return 0 }
  raw := #cast(*const u8, s)
  view := #slice(raw, 64)
  n: usize = 0
  for view[n] != 0 {
    n += 1
  }
  return n
}

fn accept_cstr(s: cstr) usize {
  return cstr_len(s)
}

fn return_cstr(flag: bool) cstr {
  if flag { return "yes" }
  return "no"
}

fn main() {
  #assert(#typeof(cstr).size == #typeof(rawptr).size, "cstr pointer size")

  // Typed local and literal adaptation
  s: cstr = "hello"
  if s == nil { #panic("non-nil") }
  if cstr_len(s) != 5 { #panic("len hello") }
  raw := #cast(*const u8, s)
  if #slice(raw, 6)[5] != 0 { #panic("trailing nul") }

  // Empty cstr literal must also be NUL-terminated at offset 0
  empty: cstr = ""
  if empty == nil { #panic("empty not nil") }
  if cstr_len(empty) != 0 { #panic("empty len") }
  if #slice(#cast(*const u8, empty), 1)[0] != 0 { #panic("empty nul") }

  // Call argument & return value adaptation
  if accept_cstr("world!") != 6 { #panic("call arg") }
  if cstr_len(return_cstr(true)) != 3 { #panic("return true") }
  if cstr_len(return_cstr(false)) != 2 { #panic("return false") }

  // Globals, consts, nil
  if cstr_len(ConstGreeting) != 11 { #panic("const") }
  if cstr_len(global_name) != 10 { #panic("global") }
  if global_nil != nil { #panic("global nil") }
  if s != s || s == empty { #panic("equality") }

  // Struct literal with cstr field + explicit empty cstr
  e: Entry = .{ label: "item", empty: "" }
  if cstr_len(e.label) != 4 || cstr_len(e.empty) != 0 { #panic("struct field") }

  // Explicit cast roundtrip with core/c
  buf: [32]u8
  converted := c.string_into(buf[..], "runtime") catch { #panic("string_into") }
  cs := #cast(cstr, converted)
  if cstr_len(cs) != 7 { #panic("cast from *const u8") }
  back := c.bytes_from_string(#cast(*const u8, cs), 32) catch { #panic("bytes_from_string") }
  if !bytes.equal(back, "runtime") { #panic("roundtrip bytes") }
}
'''


def run(cmd, cwd):
  return subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def main():
  with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    proj = root / 'app'
    proj.mkdir()
    (proj / 'main.dyn').write_text(PROGRAM)

    for mode in ([], ['--release']):
      exe = root / ('out_rel' if mode else 'out_dbg')
      r = run([DYN, 'build', str(proj), '--no-cache', '--output', str(exe), *mode], ROOT)
      assert r.returncode == 0, f'build {mode} failed:\n{r.stderr}\n{r.stdout}'
      r = run([str(exe)], ROOT)
      assert r.returncode == 0, f'run {mode} failed:\n{r.stderr}\n{r.stdout}'

    # Negative: embedded NUL byte rejected at compile time
    neg1 = root / 'neg_nul'
    neg1.mkdir()
    (neg1 / 'main.dyn').write_text('fn main() {\n  s: cstr = "a\\x00b"\n  _ = s\n}\n')
    r = run([DYN, 'check', str(neg1)], ROOT)
    assert r.returncode != 0 and 'NUL' in (r.stderr + r.stdout), f'expected NUL error:\n{r.stderr}\n{r.stdout}'

    # Negative: runtime []const u8 does not implicitly become cstr
    neg2 = root / 'neg_str'
    neg2.mkdir()
    (neg2 / 'main.dyn').write_text('fn take(s: cstr) { _ = s }\nfn main() {\n  x := "hi"\n  take(x)\n}\n')
    r = run([DYN, 'check', str(neg2)], ROOT)
    assert r.returncode != 0, 'expected error passing []const u8 to cstr'

  print('PASS cstr type (debug/release/errors)')


if __name__ == '__main__':
  main()
