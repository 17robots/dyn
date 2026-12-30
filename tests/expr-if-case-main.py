#!/usr/bin/env python3
"""Statement `if`/`case`, `.{...}` / `.Variant` shorthands, and fallible `fn main() !E` / `i32!E` / `!`."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

MAIN_PROGRAM = '''use "core/bytes"
use "core/io"

enum Rarity { Common, Rare, Epic }
enum Hit { Miss, Normal(i32), Crit(i32) }
struct Color { r: u8, g: u8, b: u8 }

defer_log: i32 = 0

fn bump(delta: i32) {
  defer_log += delta
}

fn classify(n: i32) []const u8 {
  if n < 0 { return "neg" }
  if n == 0 { return "zero" }
  return "pos"
}

fn rarity_color(r: Rarity) Color {
  case r {
    .Common => return .{ r: 200, g: 200, b: 200 }
    .Rare => return .{ r: 50, g: 120, b: 255 }
    .Epic => return .{ r: 180, g: 50, b: 220 }
  }
}

fn calc_damage(h: Hit, bonus: i32) i32 {
  case h {
    .Miss => return 0
    .Normal(base) => return base + bonus
    .Crit(base) => {
      defer bump(10)
      return (base + bonus) * 2
    }
  }
}

fn generic_width<T>() usize {
  #case T {
    u8 => return 1
    u16 => return 2
    _ => return #typeof(T).size
  }
}

fn ok_step(v: i32) i32!io.IoErr {
  if v < 0 { fail .InvalidInput }
  return v + 1
}

fn main() !io.IoErr {
  if !bytes.equal(classify(-3), "neg") { #panic("neg") }
  if !bytes.equal(classify(0), "zero") { #panic("zero") }
  if !bytes.equal(classify(5), "pos") { #panic("pos") }

  r: Rarity = .Epic
  c := rarity_color(r)
  if c.r != 180 || c.g != 50 || c.b != 220 { #panic("rarity color") }

  defer_log = 0
  dmg := calc_damage(.Crit(15), 5)
  if dmg != 40 || defer_log != 10 { #panic("crit damage or defer") }
  if calc_damage(.Miss, 5) != 0 { #panic("miss") }
  if calc_damage(.Normal(12), 3) != 15 { #panic("normal") }

  if generic_width<u8>() != 1 || generic_width<u16>() != 2 || generic_width<u64>() != 8 {
    #panic("generic case")
  }

  res := try ok_step(41)
  if res != 42 { #panic("fallible main try") }
}
'''

FAIL_MAIN = '''use "core/io"
use "std/console"

fn boom() !io.IoErr {
  fail .NotFound
}

fn main() !io.IoErr {
  defer console.println("defer-ran")
  errdefer console.println("errdefer-ran")
  try boom()
}
'''

CODE_MAIN = '''use "core/io"

fn main() i32!io.IoErr {
  return 7
}
'''

FIX_PROGRAM = '''struct Color { r: u8, g: u8, b: u8 }
enum Rarity { Common, Epic }

fn make(r: Rarity) Color {
  if r == Rarity.Epic { return Color{ r: 1, g: 2, b: 3 } }
  return Color{ r: 0, g: 0, b: 0 }
}

fn main() {
  c: Color = make(Rarity.Common)
  _ = c
}
'''


def run(cmd, cwd):
  return subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def main():
  with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)

    proj = root / 'app'
    proj.mkdir()
    (proj / 'main.dyn').write_text(MAIN_PROGRAM)
    for mode in ([], ['--release']):
      exe = root / ('out_rel' if mode else 'out_dbg')
      r = run([DYN, 'build', str(proj), '--no-cache', '--output', str(exe), *mode], ROOT)
      assert r.returncode == 0, f'build {mode} failed:\n{r.stderr}\n{r.stdout}'
      r = run([str(exe)], ROOT)
      assert r.returncode == 0, f'run {mode} failed:\n{r.stderr}\n{r.stdout}'

    fproj = root / 'fail_app'
    fproj.mkdir()
    (fproj / 'main.dyn').write_text(FAIL_MAIN)
    fexe = root / 'fail_out'
    r = run([DYN, 'build', str(fproj), '--no-cache', '--output', str(fexe)], ROOT)
    assert r.returncode == 0, f'build fail_app failed:\n{r.stderr}'
    r = run([str(fexe)], ROOT)
    assert r.returncode == 1, f'expected exit 1, got {r.returncode}'
    assert 'errdefer-ran' in r.stdout and 'defer-ran' in r.stdout, f'defers missed:\n{r.stdout}'

    cproj = root / 'code_app'
    cproj.mkdir()
    (cproj / 'main.dyn').write_text(CODE_MAIN)
    cexe = root / 'code_out'
    r = run([DYN, 'build', str(cproj), '--no-cache', '--output', str(cexe)], ROOT)
    assert r.returncode == 0, f'build code_app failed:\n{r.stderr}'
    r = run([str(cexe)], ROOT)
    assert r.returncode == 7, f'expected exit 7, got {r.returncode}'

    # dyn fix normalizes both Enum.Variant -> .Variant and Struct{...} -> .{...}
    fixproj = root / 'fix_app'
    fixproj.mkdir()
    (fixproj / 'main.dyn').write_text(FIX_PROGRAM)
    r = run([DYN, 'fix', str(fixproj)], ROOT)
    assert r.returncode == 0, f'dyn fix failed:\n{r.stderr}\n{r.stdout}'
    fixed = (fixproj / 'main.dyn').read_text()
    assert 'return .{ r: 1, g: 2, b: 3 }' in fixed and 'make(.Common)' in fixed, fixed

    neg_cases = [
        ('if_expr_no_else', 'fn main() {\n  x := if true { 1 }\n  _ = x\n}\n', 'expression `if` requires an `else` branch'),
        ('yield_outside', 'fn main() {\n  yield 1\n}\n', '`yield` can only be used inside'),
        ('bad_main_ret', 'use "core/io"\nfn main() []const u8!io.IoErr {\n  return "no"\n}\n', 'fallible main must return'),
    ]
    for name, code, needle in neg_cases:
      d = root / name
      d.mkdir()
      (d / 'main.dyn').write_text(code)
      r = run([DYN, 'check', str(d)], ROOT)
      assert r.returncode != 0 and needle in (r.stderr + r.stdout), (
          f'{name}: expected "{needle}", got rc={r.returncode}:\n{r.stderr}\n{r.stdout}'
      )

  print('PASS statement if/case, shorthands, and fallible main (debug/release/errors)')


if __name__ == '__main__':
  main()
