#!/usr/bin/env python3
"""Integer overflow panics in every build, debug and release alike: + - * <<
and negation panic on overflow in every module, std included. --check-overflow
is still accepted and changes nothing; --no-check-overflow opts out, and then
they wrap. #wrapping(...) never checks, and std's hashes (the map below) wrap
inside #wrapping."""
import os
from pathlib import Path
import platform
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())
if platform.system() != 'Linux' or platform.machine() != 'x86_64':
    print('SKIP check overflow: Linux x86-64 execution')
    raise SystemExit(0)
SOURCE = '''use "heap/container/map"
use "std/console"
use "core/math"
use "heap/mem"
use "std/process"

fn bump(x: i32) i32 {
  return x + 1
}

fn main() {
  program := process.start()
  arena := mem.arena_alloc(0)
  m := map.make_in<u64, u64>(arena)
  defer map.release(&m)
  map.insert(&m, 18446744073709551615, 7)
  console.println("std {}", map.get(&m, 18446744073709551615) catch 0)
  high: u32 = 0x80000000
  console.println("wrapping {} {}", #wrapping(high * 2), #wrapping(high * 2 + 1))
  mode := program.args.len
  if mode == 2 {
    small: u8 = 200
    small += 100
    console.println("{}", small)
  }
  if mode == 3 {
    shift: u32 = 0x80000000
    console.println("{}", shift << 1)
  }
  if mode == 4 {
    low: i32 = -2147483648
    console.println("{}", -low)
  }
  console.println("bump {}", bump(2147483647))
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-check-overflow-') as directory:
    work = Path(directory)
    (work / 'main.dyn').write_text(SOURCE)
    for checked, flags in ((True, []), (True, ['--check-overflow']), (False, ['--no-check-overflow']),
                           (True, ['--release']), (True, ['--release', '--check-overflow']),
                           (False, ['--release', '--no-check-overflow'])):
        output = work / ('checked' if checked else 'plain')
        built = subprocess.run([DYN, 'build', *flags, '--no-cache', str(work), '--output', str(output)],
                               capture_output=True, text=True, timeout=120)
        assert built.returncode == 0, built.stderr
        for arguments, line in (([], 8), (['a'], 23), (['a', 'b'], 28), (['a', 'b', 'c'], 32)):
            result = subprocess.run([str(output), *arguments], capture_output=True, text=True, timeout=30)
            assert result.stdout.startswith('std 7\nwrapping 0 1\n'), result
            if checked:
                assert result.returncode == 101, result
                assert f'integer overflow (overflow.ok)' in result.stderr, result.stderr
                # Release builds name the function but carry no line table.
                assert '--release' in flags or f'main.dyn:{line}\n' in result.stderr, (line, result.stderr)
            else:
                assert result.returncode == 0 and result.stdout.endswith('bump -2147483648\n'), result
print('PASS overflow checks: panic by default in every module; --no-check-overflow wraps; #wrapping wraps (debug/release)')
