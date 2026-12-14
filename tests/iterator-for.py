#!/usr/bin/env python3
"""for x in it walks any struct with an item field and a next... function in
its module: std iterators, a variable advanced in place (its fields readable
after the loop), a pointer, a temporary, a constant, a generic iterator,
continue and labeled break, on every backend."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "core/bytes"
use "core/parse"
use "heap/container/map"
use "heap/container/set"
use "std/console"

struct Countdown { item: i32, left: i32 }
fn next_tick(it: *Countdown) bool {
  if it.left == 0 { return false }
  it.item = it.left
  it.left -= 1
  return true
}
fn countdown(from: i32) Countdown { return Countdown{ left: from } }
const Three: Countdown = Countdown{ left: 3 }

struct Pairs<T> { values: []const T, at: usize, item: T }
fn next_pair<T>(it: *Pairs<T>) bool {
  if it.at + 1 >= it.values.len { return false }
  it.item = it.values[it.at] + it.values[it.at + 1]
  it.at += 2
  return true
}

fn main() {
  for line in bytes.lines("3   4\\n4 3\\n\\n2   5\\n") {
    sum: i64 = 0
    for number in parse.integers(#cast(str, line)) { sum += number }
    fields := 0
    for field in bytes.fields(line) {
      _ = field
      fields += 1
    }
    console.println("[{}] {} {}", line, sum, fields)
  }
  walk := parse.integers("1 2 99999999999999999999 3")
  for number in walk {
    if number == 2 { continue }
    console.println("got {}", number)
  }
  console.println("failed {}", walk.failed)
  outer: for a in bytes.lines("x\\ny\\nz") {
    for b in bytes.lines("1\\n2") {
      if bytes.equal(a, "y") { continue outer }
      if bytes.equal(a, "z") { break outer }
      console.println("{}{}", a, b)
    }
  }
  ticks := countdown(2)
  through := &ticks
  for t in through { console.println("tick {}", t) }
  console.println("left {}", ticks.left)
  for t in countdown(2) { console.println("temp {}", t) }
  for t in Three { console.println("const {}", t) }
  console.println("still {}", Three.left)
  values: [_]i32 = [1, 2, 10, 20, 5]
  pairs := Pairs<i32>{ values: values[..] }
  for p in pairs { console.println("pair {}", p) }
  ages := map.make<u64, i32>()
  map.insert(&ages, 7, 70)
  total: i32 = 0
  for entry in map.walk(&ages) { total += entry.value + #cast(i32, entry.key) }
  seen := set.make<u64>()
  _ = set.insert(&seen, 4)
  _ = set.insert(&seen, 5)
  keys: u64 = 0
  for key in set.walk(&seen) { keys += key }
  console.println("map {} set {}", total, keys)
}
'''
EXPECTED = '''[3   4] 7 2
[4 3] 7 2
[] 0 0
[2   5] 7 2
got 1
failed true
x1
x2
tick 2
tick 1
left 0
temp 2
temp 1
const 3
const 2
const 1
still 3
pair 3
pair 30
map 77 set 9
'''
WASI = r'''
const {WASI}=require('node:wasi'),fs=require('fs');
(async()=>{const wasi=new WASI({version:'preview1',args:['test'],returnOnExit:true});const {instance}=await WebAssembly.instantiate(fs.readFileSync(process.argv[1]),{wasi_snapshot_preview1:wasi.wasiImport});process.exitCode=wasi.start(instance);})().catch(e=>{console.error(e);process.exit(1)});
'''
with tempfile.TemporaryDirectory(prefix='dyn-iterator-for-') as temporary:
    work = Path(temporary)
    (work / 'app').mkdir()
    (work / 'app' / 'main.dyn').write_text(SOURCE)
    for name, flags, env, emulator in (
            ('debug', [], {}, []), ('release', ['--release'], {}, []),
            ('tree', ['--release'], {'DYN_NO_SSA': '1'}, []),
            ('arm', ['--target', 'aarch64-linux', '--release'], {}, ['qemu-aarch64']),
            ('wasi.wasm', ['--target', 'wasm32-wasi'], {}, ['node', '--no-warnings', '-e', WASI])):
        program = work / name
        subprocess.run([DYN, 'build', str(work / 'app'), *flags, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=180, env={**os.environ, **env})
        if emulator and not shutil.which(emulator[0]):
            continue
        result = subprocess.run([*emulator, str(program)], capture_output=True, text=True, timeout=60)
        assert result.returncode == 0 and result.stdout == EXPECTED, (name, result)
print('PASS iterator for-in: std and user iterators, in place, through pointers, on every backend')
