#!/usr/bin/env python3
"""Partial inlining credits literal arguments in its growth estimate.

When a partially-expanded fast path such as a buffered writer's `put(sink, ",")`
receives a literal argument, constant folding collapses the length check and the
copy into a couple of byte stores. Crediting literal parameters lets callers
with many literal separator writes expand them under the normal O2 budget
without changing behavior across debug, O2, O3 and uninlined builds."""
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
SOURCE = '''#file(raw)
use "std/console"
use "core/slice"

struct Sink {
  data: [64]u8,
  count: usize,
  total: u64,
}

fn flush(sink: *Sink) {
  for i in 0..sink.count {
    sink.total = sink.total * 31 + #cast(u64, sink.data[i])
  }
  sink.count = 0
}

fn put(sink: *Sink, text: []const u8) {
  if text.len > 64 - sink.count {
    flush(sink)
    if text.len > 64 {
      for byte in text {
        sink.total = sink.total * 31 + #cast(u64, byte)
      }
      return
    }
  }
  _ = slice.copy(sink.data[sink.count..], text)
  sink.count += text.len
}

export fn emit_record "emit_record"(sink: *Sink, tag: u64) {
  put(sink, "{")
  put(sink, "\\"a\\":")
  if (tag & 1) == 0 {
    put(sink, "1")
  } else {
    put(sink, "2")
  }
  put(sink, ",")
  put(sink, "\\"b\\":")
  if (tag & 2) == 0 {
    put(sink, "true")
  } else {
    put(sink, "false")
  }
  put(sink, ",")
  put(sink, "\\"c\\":")
  if (tag & 4) == 0 {
    put(sink, "null")
  } else {
    put(sink, "[]")
  }
  put(sink, "}")
  put(sink, "\\n")
}

fn main() {
  sink := Sink{}
  for i in 0..20 {
    emit_record(&sink, #cast(u64, i))
  }
  flush(&sink)
  console.println("{}", sink.total)
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-inline-lit-partial-') as temporary:
    path = Path(temporary) / 'main.dyn'
    path.write_text(SOURCE)
    outputs = {}
    for label, compiler, flags, extra_env in (
        ('debug', DEBUG, [], {}),
        ('o2', DYN, ['--release'], {}),
        ('o3', DYN, ['--release', '--opt-level', '3'], {}),
        ('noinline', DYN, ['--release'], {'DYN_NO_INLINE': '1'}),
    ):
        program = Path(temporary) / label
        env = dict(os.environ, **extra_env)
        subprocess.run([compiler, 'build', '--no-check-overflow', str(path), *flags, '--no-cache', '--quiet', '--output', str(program)],
                       check=True, env=env)
        outputs[label] = subprocess.run([str(program)], capture_output=True, text=True, check=True).stdout
    assert len(set(outputs.values())) == 1, outputs
    if shutil.which('objdump'):
        listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'o2')],
                                 capture_output=True, text=True, check=True).stdout
        found = re.search(r'<emit_record>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
        assert found, 'emit_record'
        body = found.group(1)
        # Without literal credit, 0 literal put() sites expand here at O2; with
        # literal credit, the unconditional separator writes partially expand.
        expanded = len(re.findall(r'call\s+[0-9a-f]+\s+<core\.slice\.copy\.u8>', body))
        assert expanded >= 6, f'expected expanded literal put fast paths, got {expanded}\n{body}'
print('PASS partial inlining literal credit: outputs match and literal separator writes expand at O2')
