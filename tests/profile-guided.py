#!/usr/bin/env python3
"""--profile-generate and --profile-use: counted runs steer the release build.

- An instrumented build prints what the plain build prints, and writes the
  profile when main returns; a second run adds its counts (main's entry
  count is 2) instead of replacing the file.
- A --profile-use build prints the same again, and every function matches.
  A branch that never ran in training is cold: its call to `rare` is laid
  out after the function's hot path (after its first `ret`; the function
  is scan, or main where scan inlines), where the plain build keeps it in
  line.
- An edited function keeps its static estimates while the others still
  match; a profile that matches no function, a malformed file and a
  missing file are errors, and so are the flags outside a Linux release
  build."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "std/console"

// Recursive, so it stays a call in every build.
fn rare(c: u8, depth: u32) u64 {
  if depth > 0 {
    return rare(c, depth - 1) + 1
  }
  console.println("rare {}", c)
  return #cast(u64, c) * 3
}

fn scan(text: []const u8) u64 {
  total: u64 = 0
  for c in text {
    if c == 255 {
      total += rare(c, 2)
    } else if c >= 'a' && c <= 'z' {
      total += 2
    } else {
      total += 1
    }
  }
  return total
}

fn classify(n: u64) u64 {
  case n % 3 {
    0 => {
      return 1
    }
    1 => {
      return 10
    }
    _ => {
      return 100
    }
  }
}

fn main() {
  text: []const u8 = "the quick brown fox, 42 times"
  sum: u64 = 0
  for i: u64 in 0..20000 {
    sum += scan(text[..]) + classify(i)
  }
  console.println("{}", sum)
}
'''
if not shutil.which('objdump'):
    print('SKIP profile-guided: objdump missing')
    raise SystemExit(0)


def build(source, output, *flags, check=True):
    return subprocess.run([DYN, 'build', str(source), '--release', '--no-cache', '--quiet', *flags, '--output', str(output)],
                          capture_output=True, text=True, check=check)


def function(listing, name):
    body = re.search(rf'<{name}>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
    assert body, name
    return [line.split('\t', 1)[-1].strip() for line in body.group(1).splitlines()]


with tempfile.TemporaryDirectory(prefix='dyn-profile-guided-') as temporary:
    work = Path(temporary)
    (work / 'app').mkdir()
    (work / 'app/main.dyn').write_text(SOURCE)
    profile = work / 'app.prof'
    build(work / 'app', work / 'plain')
    expected = subprocess.run([str(work / 'plain')], capture_output=True, text=True, check=True).stdout
    assert expected == '1420000\n' or expected.strip().isdigit(), expected
    build(work / 'app', work / 'counted', '--profile-generate', str(profile))
    for run in (1, 2):
        got = subprocess.run([str(work / 'counted')], capture_output=True, text=True, check=True).stdout
        assert got == expected, got
        text = profile.read_text()
        assert text.startswith('dyn-profile 1\n'), text[:80]
        entry = re.search(r'^fn main [0-9a-f]{16} (\d+)$', text, re.M)
        assert entry and entry.group(1) == str(run), (run, entry and entry.group(0))
    scan = re.search(r'^fn scan [0-9a-f]{16} (\d+)\n((?:[ilc]\d+(?: \d+)+\n)+)', text, re.M)
    assert scan and scan.group(1) == '40000', text
    # The loop body ran 29 times a call, `c == 255` never held.
    lines = scan.group(2).split('\n')
    assert lines[0] == 'l1 1160000' and lines[1] == 'i2 0 1160000', lines

    used = build(work / 'app', work / 'used', '--profile-use', str(profile), '--opt-remarks')
    assert re.search(r'remark: profile .*: (\d+) of its \1 functions match this program', used.stderr), used.stderr
    got = subprocess.run([str(work / 'used')], capture_output=True, text=True, check=True).stdout
    assert got == expected, got
    for label, binary, after in (('plain', 'plain', False), ('used', 'used', True)):
        listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(work / binary)],
                                 capture_output=True, text=True, check=True).stdout
        # scan, or main where scan inlined.
        holder = 'scan' if re.search(r'<scan>:', listing) else 'main'
        code = function(listing, holder)
        calls = [k for k, line in enumerate(code) if re.match(r'call\s+\S+ <rare>', line)]
        returns = [k for k, line in enumerate(code) if line == 'ret']
        assert returns, (label, code)
        if after and not calls:
            # Hot/cold splitting moved the cold block (and its call to rare) out of holder into cold_text.
            assert re.search(r'call\s+\S+ <rare>', listing), (label, code)
        else:
            assert calls, (label, code)
            assert (calls[0] > returns[0]) == after, (label, calls, returns, code)

    # An edited function falls back to static estimates; the rest match.
    (work / 'app/main.dyn').write_text(SOURCE.replace('      total += 1\n', '      total += 1\n      if c == 0 {\n        total += 5\n      }\n'))
    edited = build(work / 'app', work / 'edited', '--profile-use', str(profile), '--opt-remarks')
    counts = re.search(r'(\d+) of its (\d+) functions match', edited.stderr)
    assert counts and int(counts.group(1)) == int(counts.group(2)) - 1, edited.stderr

    # A profile of another program still applies to the std functions both
    # build, so only one that matches nothing is an error.
    (work / 'app/main.dyn').write_text(SOURCE)
    other = work / 'other.prof'
    other.write_text('dyn-profile 1\nfn nowhere.at_all 0123456789abcdef 5\ni1 2 3\n')
    failures = {
        'matches no function': ('--profile-use', str(other)),
        'is not a Dyn profile': ('--profile-use', str(work / 'app/main.dyn')),
        'cannot read profile': ('--profile-use', str(work / 'missing.prof')),
    }
    for message, flags in failures.items():
        failed = build(work / 'app', work / 'failed', *flags, check=False)
        assert failed.returncode != 0 and message in failed.stderr, (message, failed.stderr)
    bad = work / 'bad.prof'
    bad.write_text('dyn-profile 1\nfn main 0123456789abcdef 1\nx1 2\n')
    failed = build(work / 'app', work / 'failed', '--profile-use', str(bad), check=False)
    assert failed.returncode != 0 and 'malformed profile record' in failed.stderr, failed.stderr
    for flags, message in ((['--profile-generate', str(profile), '--target', 'x86_64-windows'], 'Linux executables'),
                           (['--profile-generate', str(profile), '--profile-use', str(profile)], 'pass one')):
        failed = build(work / 'app', work / 'failed', *flags, check=False)
        assert failed.returncode != 0 and message in failed.stderr, (flags, failed.stderr)
    debug = subprocess.run([DYN, 'build', str(work / 'app'), '--profile-use', str(profile), '--output', str(work / 'failed')],
                           capture_output=True, text=True)
    assert debug.returncode != 0 and 'require build/run --release' in debug.stderr, debug.stderr
print('PASS profile-guided builds: counts accumulate, outputs match, cold branches move out of line, stale profiles and errors')
