#!/usr/bin/env python3
"""Bounds checks the prover removes, and the ones it must keep.

- A counter counting down, `at := used + width; line[at] = ' '; for at >
  used { at -= 1; line[at] = ... }`: every index the loop writes is below
  the one already checked, so only that first check stays
  (ssa_down_count_below).
- `text := whole[start..start + n]` has length n ((start + n) - start
  folds to n), so `for k in 0..n { text[k] }` needs no check.

Kept, and failing at run time as they must: `for at >= used` (at can reach
0 and wrap), a down count whose first index was never checked, and a slice
read past n. Results match the tree emitter. The shape checks are on
x86-64: they count the jumps to each function's index-check failure path."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

# Overflow checks are on by default. This test is about the code the optimizer
# and backend emit for arithmetic that may wrap, so its builds pass
# --no-check-overflow and keep testing what they tested before the default
# changed.
ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"
use "std/process"

fn fill_back(line: []u8, used: usize, width: usize) usize {
  at := used + width
  line[at] = ' '
  for at > used {
    at -= 1
    line[at] = '0' + #cast(u8, at)
  }
  return at
}

fn matches(whole: []const u8, start: usize, pattern: []const u8) bool {
  text := whole[start..start + pattern.len]
  for k in 0..pattern.len {
    if text[k] != pattern[k] {
      return false
    }
  }
  return true
}

fn down_to(line: []u8, used: usize, width: usize) usize {
  at := used + width
  line[at] = ' '
  for at >= used {
    at -= 1
    line[at] = '1'
  }
  return at
}

fn unchecked_start(line: []u8, used: usize, width: usize) usize {
  at := used + width
  for at > used {
    at -= 1
    line[at] = '2'
  }
  return at
}

fn past(whole: []const u8, start: usize, n: usize) u8 {
  text := whole[start..start + n]
  total: u8 = 0
  for k in 0..n + 1 {
    total = #wrapping(total + text[k])
  }
  return total
}

fn main() {
  buffer: [16]u8
  console.println("{} {}", fill_back(buffer[..], 2, 5), buffer[3])
  console.println("{} {} {}", matches("hello world", 6, "world"), matches("hello world", 0, "help"), matches("abc", 3, ""))
  region {
    args := process.arguments() catch {
      return
    }
    if args.len < 2 {
      return
    }
    case args[1][0] {
      'a' => {
        console.println("{}", down_to(buffer[..], 0, 3))
      }
      'b' => {
        console.println("{}", unchecked_start(buffer[..], 10, 9))
      }
      _ => {
        console.println("{}", past("abcdef", 1, 5))
      }
    }
  }
}
'''
if not shutil.which('objdump'):
    print('SKIP bounds patterns: objdump missing')
    raise SystemExit(0)


def index_checks(listing, name):
    """Jumps to the function's index-check failure path (kind 7)."""
    body = re.search(rf'<{name}>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
    assert body, name
    lines = body.group(1).splitlines()
    stubs = set()
    for at, line in enumerate(lines):
        if re.search(r'mov\s+\$0x7[0-9a-f]{6},%esi', line):
            # The failure path starts at the lea before this mov, or at the
            # frame setup before that in a function without a frame.
            start = at - 1
            while start > 0 and re.search(r'push\s+%rbp$|mov\s+%rsp,%rbp$', lines[start - 1]):
                start -= 1
            stubs.add(lines[start].split(':')[0].strip())
    return sum(1 for line in lines for stub in stubs if re.search(rf'\bj\w+\s+{stub}\b', line))


with tempfile.TemporaryDirectory(prefix='dyn-ssa-bounds-patterns-') as temporary:
    source = Path(temporary) / 'main.dyn'
    source.write_text(SOURCE)
    results = {}
    for label, flags in (('release', ['--release']), ('debug', ['--debug'])):
        program = Path(temporary) / label
        subprocess.run([DYN, 'build', '--no-check-overflow', str(source), *flags, '--no-cache', '--quiet', '--output', str(program)],
                       check=True, env=dict(os.environ, DYN_NO_INLINE='1'))
        runs = []
        for argument in ([], ['a'], ['b'], ['c']):
            run = subprocess.run([str(program), *argument], capture_output=True, text=True, timeout=30)
            runs.append((run.returncode, run.stdout, 'index.ok' in run.stderr))
        results[label] = runs
    assert results['release'] == results['debug'], results
    plain, down, unchecked, read_past = results['release']
    assert plain == (0, '2 51\ntrue false true\n', False), plain
    for name, outcome in (('down_to', down), ('unchecked_start', unchecked), ('past', read_past)):
        assert outcome[0] == 101 and outcome[2], (name, outcome)
    listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'release')],
                             capture_output=True, text=True, check=True).stdout
    assert index_checks(listing, 'fill_back') == 1, listing
    assert index_checks(listing, 'matches') == 0, listing
    assert index_checks(listing, 'down_to') == 2
    assert index_checks(listing, 'unchecked_start') == 1
    assert index_checks(listing, 'past') == 1
print('PASS bounds patterns: down counts and exact slice lengths drop their checks; wrapping, unchecked and past-the-end ones stay and fail')
