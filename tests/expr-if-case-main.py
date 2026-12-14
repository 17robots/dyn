#!/usr/bin/env python3
"""Expression `if`, expression `case`, and fallible `fn main() !E` / `i32!E` / `!`."""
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
  return if n < 0 {
    "neg"
  } else if n == 0 {
    "zero"
  } else {
    "pos"
  }
}

fn rarity_color(r: Rarity) Color {
  return case r {
    .Common => .{ r: 200, g: 200, b: 200 }
    .Rare => .{ r: 50, g: 120, b: 255 }
    .Epic => .{ r: 180, g: 50, b: 220 }
  }
}

fn calc_damage(h: Hit, bonus: i32) i32 {
  return case h {
    .Miss => 0
    .Normal(base) => base + bonus
    .Crit(base) => {
      defer bump(10)
      total := (base + bonus) * 2
      break total
    }
  }
}

fn early_exit_in_case(action: str) i32 {
  code := case action {
    "inc" => 1
    "dec" => -1
    _ => {
      return 99
    }
  }
  return code * 10
}

fn nested_exprs(flag: bool, n: i32) i32 {
  return if flag {
    case n {
      0 => 100
      1 => if n == 1 { 200 } else { 300 }
      _ => {
        x := n * 2
        break x + 1
      }
    }
  } else {
    if n > 0 { 7 } else { -7 }
  }
}

fn widen_branches(flag: bool, small: i32, big: i64) i64 {
  return if flag { small } else { big }
}

fn generic_width<T>() usize {
  return case T {
    u8 => 1
    u16 => 2
    _ => #sizeof(T)
  }
}

fn ok_step(v: i32) i32!io.IoErr {
  if v < 0 { fail .InvalidInput }
  return v + 1
}

fn main() !io.IoErr {
  // Basic expression if & else-if
  if !bytes.equal(classify(-3), "neg") { #panic("neg") }
  if !bytes.equal(classify(0), "zero") { #panic("zero") }
  if !bytes.equal(classify(5), "pos") { #panic("pos") }

  // Target-typed enum and struct literal in if expression
  r: Rarity = if true { .Epic } else { .Common }
  c := rarity_color(r)
  if c.r != 180 || c.g != 50 || c.b != 220 { #panic("rarity color") }

  // Multi-statement arm with defer + break value
  defer_log = 0
  dmg := calc_damage(.Crit(15), 5)
  if dmg != 40 || defer_log != 10 { #panic("crit damage or defer") }
  if calc_damage(.Miss, 5) != 0 { #panic("miss") }
  if calc_damage(.Normal(12), 3) != 15 { #panic("normal") }

  // Diverging arm in case expression
  if early_exit_in_case("inc") != 10 { #panic("inc") }
  if early_exit_in_case("dec") != -10 { #panic("dec") }
  if early_exit_in_case("other") != 99 { #panic("other") }

  // Nested if/case expressions
  if nested_exprs(true, 0) != 100 { #panic("nested 0") }
  if nested_exprs(true, 1) != 200 { #panic("nested 1") }
  if nested_exprs(true, 4) != 9 { #panic("nested 4") }
  if nested_exprs(false, 2) != 7 { #panic("nested false+") }
  if nested_exprs(false, -1) != -7 { #panic("nested false-") }

  // Widening across branches + inferred u64 from first branch
  if widen_branches(true, 5, 10000000000) != 5 { #panic("widen true") }
  if widen_branches(false, 5, 10000000000) != 10000000000 { #panic("widen false") }
  u: u64 = 42
  picked := if u > 0 { u } else { 0 }
  if picked != 42 { #panic("picked u64") }

  // Generic compile-time case expression
  if generic_width<u8>() != 1 || generic_width<u16>() != 2 || generic_width<u64>() != 8 {
    #panic("generic case expr")
  }

  // try inside fallible main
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


def run(cmd, cwd):
  return subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)


def main():
  with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)

    # 1. Full positive suite in debug and release
    proj = root / 'app'
    proj.mkdir()
    (proj / 'main.dyn').write_text(MAIN_PROGRAM)
    for mode in ([], ['--release']):
      exe = root / ('out_rel' if mode else 'out_dbg')
      r = run([DYN, 'build', str(proj), '--no-cache', '--output', str(exe), *mode], ROOT)
      assert r.returncode == 0, f'build {mode} failed:\n{r.stderr}\n{r.stdout}'
      r = run([str(exe)], ROOT)
      assert r.returncode == 0, f'run {mode} failed:\n{r.stderr}\n{r.stdout}'

    # 2. Fallible main failing: exits 1 and runs errdefer + defer
    fproj = root / 'fail_app'
    fproj.mkdir()
    (fproj / 'main.dyn').write_text(FAIL_MAIN)
    fexe = root / 'fail_out'
    r = run([DYN, 'build', str(fproj), '--no-cache', '--output', str(fexe)], ROOT)
    assert r.returncode == 0, f'build fail_app failed:\n{r.stderr}'
    r = run([str(fexe)], ROOT)
    assert r.returncode == 1, f'expected exit 1, got {r.returncode}'
    assert 'errdefer-ran' in r.stdout and 'defer-ran' in r.stdout, f'defers missed:\n{r.stdout}'

    # 3. i32!E main returning custom exit code
    cproj = root / 'code_app'
    cproj.mkdir()
    (cproj / 'main.dyn').write_text(CODE_MAIN)
    cexe = root / 'code_out'
    r = run([DYN, 'build', str(cproj), '--no-cache', '--output', str(cexe)], ROOT)
    assert r.returncode == 0, f'build code_app failed:\n{r.stderr}'
    r = run([str(cexe)], ROOT)
    assert r.returncode == 7, f'expected exit 7, got {r.returncode}'

    # 4. Negative cases
    neg_cases = [
        ('missing_else', 'fn main() {\n  x := if true { 1 }\n  _ = x\n}\n', "requires an 'else'"),
        ('fallthrough', 'fn main() {\n  x := if true {\n    a := 1\n    _ = a\n  } else { 2 }\n  _ = x\n}\n', 'must produce a value'),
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

  print('PASS expression if/case and fallible main (debug/release/errors)')


if __name__ == '__main__':
  main()
