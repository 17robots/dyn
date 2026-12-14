#!/usr/bin/env python3
"""Inlining that costs no code, and partial inlining of fast paths.

A callee no larger than its call (a one-line accessor) charges no growth,
so a lexer's dozens of byte reads expand without taking budget from the
rest. A function that
tests for its slow path first, `if G { S } T` with S large and calling,
or `return G && R` with R calling, expands only G and its fast side; the
slow side calls the function itself, which tests G again.

Checked:
- results and effect order (a trace of the slow paths taken) match across
  O2, O3, uninlined (DYN_NO_INLINE=1), the tree emitter (DYN_NO_SSA=1) and
  debug builds;
- shape on x86-64: `byte_at` is gone (every call expanded),
  `same` is not called, `put` stays a function its callers call for the
  slow path, and `drain` is called from main only where main calls it."""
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
DEBUG = str(Path(os.environ.get('DYN_DEBUG', ROOT / 'build/dyn')).resolve())
SOURCE = '''use "std/console"

struct Sink {
  data: [64]u8,
  count: usize,
  drained: u64,
  total: u64,
}

struct Text {
  bytes: []const u8,
  at: usize,
}

trace: u64 = 0

fn drain(sink: *Sink) {
  for i in 0..sink.count {
    sink.total = sink.total * 31 + #cast(u64, sink.data[i])
  }
  sink.count = 0
  sink.drained += 1
  trace = trace * 10 + 1
}

// The slow path (drain) is large and calls; the rest is small.
fn put(sink: *Sink, text: []const u8) {
  if text.len > 64 - sink.count {
    drain(sink)
    if text.len > 64 {
      for byte in text {
        sink.total = sink.total * 31 + #cast(u64, byte)
      }
      return
    }
  }
  for i in 0..text.len {
    sink.data[sink.count + i] = text[i]
  }
  sink.count += text.len
}

fn slow_equal(a: []const u8, b: []const u8) bool {
  trace = trace * 10 + 2
  for i in 0..a.len {
    if a[i] != b[i] { return false }
  }
  return true
}

fn same(a: []const u8, b: []const u8) bool {
  return a.len == b.len && slow_equal(a, b)
}

fn byte_at(t: *const Text, at: usize) u8 {
  return t.bytes[at]
}

fn once(t: *const Text) u64 {
  sum: u64 = 0
  for i in 0..t.bytes.len {
    if byte_at(t, i) == 'a' { sum += 1 }
    if byte_at(t, i) == 'b' { sum += 2 }
    if byte_at(t, i) == 'c' { sum += 4 }
  }
  return sum
}

fn classify(t: *const Text) u64 {
  n: u64 = 0
  for i in 0..t.bytes.len {
    c := byte_at(t, i)
    if c == 'x' { n += 1 }
    if i > 0 && byte_at(t, i - 1) == c { n += 10 }
    if i + 1 < t.bytes.len && byte_at(t, i + 1) == c { n += 100 }
    if i + 2 < t.bytes.len && byte_at(t, i + 2) == c { n += 1000 }
    if i > 1 && byte_at(t, i - 2) == c { n += 10000 }
  }
  return n
}

fn main() {
  sink := Sink{}
  for i in 0..100 {
    put(&sink, "abc")
    if i % 7 == 0 { put(&sink, "0123456789") }
    if i % 33 == 0 {
      put(&sink, "a long text of more than sixty four bytes, so it goes straight through")
    }
  }
  drain(&sink)
  console.println("{} {} {}", sink.total, sink.drained, trace % 1000000)
  trace = 0
  words: [5][]const u8 = ["if", "for", "fn", "return", "case"]
  hits: u64 = 0
  for w in words {
    if same(w, "for") { hits += 1 }
    if same(w, "fo") { hits += 10 }
    if same(w, "case") { hits += 100 }
  }
  console.println("{} {}", hits, trace)
  t := Text{ bytes: "abcaxxbbcxa" }
  counted := once(&t)
  classes := classify(&t)
  console.println("{} {}", counted, classes)
}
'''
EXPECTED = '''12520766054623250363 11 111111
101 2222
17 223
'''
if not shutil.which('objdump'):
    print('SKIP partial inlining: objdump missing')
    raise SystemExit(0)

with tempfile.TemporaryDirectory(prefix='dyn-inlining-partial-') as temporary:
    source = Path(temporary) / 'main.dyn'
    source.write_text(SOURCE)
    outputs = {}
    for label, compiler, extra, flags in (('o2', DYN, {}, ['--release']),
                                          ('o3', DYN, {}, ['--release', '--opt-level', '3']),
                                          ('called', DYN, {'DYN_NO_INLINE': '1'}, ['--release']),
                                          ('tree', DYN, {'DYN_NO_SSA': '1'}, ['--release']),
                                          ('debug', DEBUG, {}, [])):
        program = Path(temporary) / label
        built = subprocess.run([compiler, 'build', '--no-check-overflow', str(source), *flags, '--no-cache', '--quiet', '--output', str(program)],
                               capture_output=True, text=True, env=dict(os.environ, **extra))
        assert built.returncode == 0, (label, built.stdout, built.stderr)
        run = subprocess.run([str(program)], capture_output=True, text=True, timeout=30)
        assert run.returncode == 0, (label, run.returncode, run.stderr)
        outputs[label] = run.stdout
    assert len(set(outputs.values())) == 1, outputs
    assert outputs['o2'] == EXPECTED, outputs['o2']
    listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'o2')],
                             capture_output=True, text=True, check=True).stdout
    functions = set(re.findall(r'^[0-9a-f]+ <([^>]+)>:', listing, re.M))
    assert 'byte_at' not in functions, sorted(functions)
    main = re.search(r'<main>:\n(.*?)(?:\n\n|\Z)', listing, re.S).group(1)
    called = re.findall(r'call\s+\S+ <([^>]+)>', main)
    assert 'same' not in called, called
    assert 'put' in functions and 'put' in called, called
    assert called.count('drain') == 1, called
print('PASS partial inlining: free accessors and single calls expand, fast paths inline, outputs match')
