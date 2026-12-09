#!/usr/bin/env python3
"""Loop-invariant loads and index checks of hash-table probe loops.

In a loop where nothing writes memory, loads whose address comes from
outside the loop read the same bytes every iteration: `t.slots` and
`t.mask` through a pointer parameter are read once, before the loop
(ssa_hoist_loads, and ssa_reuse_loads carrying the preheader's loads into
a loop header). The index check of `t.slots[i]` stays when the index is
masked by a field the compiler cannot relate to the length (`& t.mask`),
and goes when it provably cannot fail: `& (t.slots.len - 1)` becomes one
`len != 0` check before the loop, and `% t.slots.len` is below the length
once the remainder ran.

Kept, and failing as they must: a mask wider than the table, and an index
check that fails before the loop reads through a bad pointer (the read is
not moved in front of the check). Loops that write the field, through a
call, a store or another pointer, read it again every iteration. Results
match the tree emitter. The shape checks are on x86-64."""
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
use "heap/mem"

struct Slot {
  key: u64,
  used: bool,
}

struct Table {
  slots: []Slot,
  mask: u64,
}

struct Box {
  value: u64,
}

fn put(t: *Table, key: u64) {
  i := key & t.mask
  for {
    slot := &t.slots[#cast(usize, i)]
    if !slot.used {
      slot.used = true
      slot.key = key
      return
    }
    i = (i + 1) & t.mask
  }
}

fn find_mask(t: *Table, key: u64) bool {
  i := key & t.mask
  for {
    slot := &t.slots[#cast(usize, i)]
    if !slot.used { return false }
    if slot.key == key { return true }
    i = (i + 1) & t.mask
  }
}

fn find_len(t: *Table, key: u64) bool {
  i := key & (t.slots.len - 1)
  for {
    slot := &t.slots[#cast(usize, i)]
    if !slot.used { return false }
    if slot.key == key { return true }
    i = (i + 1) & (t.slots.len - 1)
  }
}

fn find_rem(t: *Table, key: u64) bool {
  i := key % t.slots.len
  for {
    slot := &t.slots[#cast(usize, i)]
    if !slot.used { return false }
    if slot.key == key { return true }
    i = (i + 1) % t.slots.len
  }
}

fn rem_get(xs: []u64, h: usize) u64 {
  return xs[h % xs.len]
}

fn shrink(t: *Table) {
  t.mask = t.mask >> 1
}

fn halve_by_call(t: *Table) u64 {
  steps: u64 = 0
  for t.mask != 0 {
    shrink(t)
    steps += 1
  }
  return steps
}

fn halve_by_store(t: *Table) u64 {
  steps: u64 = 0
  for t.mask != 0 {
    t.mask = t.mask >> 1
    steps += 1
  }
  return steps
}

fn halve_through_alias(t: *Table, q: *u64) u64 {
  steps: u64 = 0
  for t.mask != 0 {
    q.* = q.* >> 1
    steps += 1
  }
  return steps
}

fn walk(xs: []u64, p: *Box, start: usize) u64 {
  total: u64 = 0
  i := start
  for {
    total = #wrapping(total + xs[i])
    total = #wrapping(total + p.value)
    i += 1
  }
}

fn main() {
  arena := mem.arena_alloc(mem.MiB)
  defer mem.arena_release(arena)
  t := Table{slots: mem.push_array<Slot>(arena, 16), mask: 15}
  for key in 0..12 {
    put(&t, #cast(u64, key) * 16 + 3)
  }
  hits: u64 = 0
  for key in 0..40 {
    probe := #cast(u64, key) * 8 + 3
    if find_mask(&t, probe) { hits += 1 }
    if find_len(&t, probe) { hits += 1 }
    if find_rem(&t, probe) { hits += 1 }
  }
  values: [5]u64 = [10, 20, 30, 40, 50]
  console.println("{} {} {}", hits, rem_get(values[..], 13), rem_get(values[..], 4))
  console.println("{}", halve_by_call(&t))
  t.mask = 255
  console.println("{}", halve_by_store(&t))
  t.mask = 7
  console.println("{}", halve_through_alias(&t, &t.mask))
  args := process.arguments(arena) catch {
    return
  }
  if args.len < 2 { return }
  case args[1][0] {
    'a' => {
      // A mask that does not fit the table: the probe's index check fails.
      t.mask = 31
      console.println("{}", find_mask(&t, 23))
    }
    _ => {
      // The index check fails before the loop reads through a bad pointer.
      bad := #cast(*Box, #cast(usize, 4096))
      console.println("{}", walk(values[..], bad, 5))
    }
  }
}
'''
EXPECTED = '36 40 50\n4\n8\n3\n'


def loop_shape(listing, name):
    """Memory reads and index-check (kind 7) jumps inside the function's loop:
    from the target of its last backward jump to that jump."""
    body = re.search(rf'<{name}>:\n(.*?)(?:\n\n|\Z)', listing, re.S)
    assert body, name
    lines = [line for line in body.group(1).splitlines() if re.match(r'\s*[0-9a-f]+:', line)]
    address = [int(line.split(':')[0], 16) for line in lines]
    stubs = set()
    for at, line in enumerate(lines):
        if re.search(r'mov\s+\$0x7[0-9a-f]{6},%esi', line):
            start = at - 1
            while start > 0 and re.search(r'push\s+%rbp$|mov\s+%rsp,%rbp$', lines[start - 1]):
                start -= 1
            stubs.add(address[start])
    loop = None
    for at, line in enumerate(lines):
        jump = re.search(r'\tj\w+\s+([0-9a-f]+) <', line)
        if jump and int(jump.group(1), 16) <= address[at]:
            loop = (int(jump.group(1), 16), address[at])
    assert loop, (name, body.group(1))
    inside = [line for line, at in zip(lines, address) if loop[0] <= at <= loop[1]]
    reads = sum(1 for line in inside if '(' in line and not re.search(r'\tlea\s', line))
    checks = sum(1 for line in inside for stub in stubs if re.search(rf'\tj\w+\s+{stub:x} <', line))
    return reads, checks


with tempfile.TemporaryDirectory(prefix='dyn-ssa-loop-invariant-loads-') as temporary:
    source = Path(temporary) / 'main.dyn'
    source.write_text(SOURCE)
    results = {}
    for label, extra in (('ssa', {}), ('tree', {'DYN_NO_SSA': '1'})):
        program = Path(temporary) / label
        subprocess.run([DYN, 'build', '--no-check-overflow', str(source), '--release', '--no-cache', '--quiet', '--output', str(program)],
                       check=True, env=dict(os.environ, DYN_NO_INLINE='1', **extra), timeout=180)
        runs = []
        for argument in ([], ['a'], ['b']):
            run = subprocess.run([str(program), *argument], capture_output=True, text=True, timeout=30)
            runs.append((run.returncode, run.stdout, run.stderr.strip()))
        results[label] = runs
    assert results['ssa'] == results['tree'], results
    plain, wide, bad = results['ssa']
    assert plain == (0, EXPECTED, ''), plain
    assert wide == (101, EXPECTED, 'index out of bounds (index.ok) in find_mask'), wide
    assert bad == (101, EXPECTED, 'index out of bounds (index.ok) in walk'), bad
    if not shutil.which('objdump'):
        print('SKIP loop-invariant load shapes: objdump missing')
        raise SystemExit(0)
    listing = subprocess.run(['objdump', '-d', '--no-show-raw-insn', str(Path(temporary) / 'ssa')],
                             capture_output=True, text=True, check=True).stdout
    # Two reads per probe (used, key); the mask's index check stays in the loop.
    assert loop_shape(listing, 'find_mask') == (2, 1), loop_shape(listing, 'find_mask')
    assert loop_shape(listing, 'find_len') == (2, 0), loop_shape(listing, 'find_len')
    assert loop_shape(listing, 'find_rem') == (2, 0), loop_shape(listing, 'find_rem')
print('PASS loop-invariant loads leave probe loops; masked and remainder index checks go only when provable')
