#!/usr/bin/env python3
"""Execute browser-target modules through the JavaScript WebAssembly interface."""
import os, shlex, shutil, subprocess, tempfile
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn'))
def run(args, **kw):
    kw.setdefault('timeout', 120)
    result = subprocess.run(list(map(str, args)), cwd=ROOT, text=True, capture_output=True, **kw)
    if result.returncode: raise RuntimeError(shlex.join(map(str,args))+"\n"+result.stdout+result.stderr)
    return result
source = r'''
use mem "heap/mem"
use list "core/container/list"
struct Slot { free_next: *Slot, value: u32 }
const nil_slot: Slot = Slot{}
extern fn host_add "host_add"(a: i32, b: i32) i32
struct Pair { x: i32, y: usize }
struct Single { x: f32 }
extern fn pair "c_pair"(p: Pair) Pair
extern fn single "c_single"(p: Single) Single
counter: i32 = host_add(20, 22)
backing: [128 + mem.ArenaBufferOverhead]u8
fn fixed_arena() *mem.Arena {
  created := mem.arena_from_buffer(backing[..])
  return mem.arena_from_buffer(created.data[..mem.ArenaHeader + 128])
}
arena: *mem.Arena = fixed_arena()
pub fn value() i32 { return counter }
pub fn increment() { counter += 1 }
pub fn layout() usize { return #sizeof(usize)*100 + #sizeof(rawptr)*10 + #sizeof([]u8) }
pub fn arithmetic(a: isize, b: isize) isize { return a / b }
pub fn big(a: i64) i64 { return a + 1 }
pub fn alloc(n: usize) rawptr { return &mem.push_array<u32>(arena, (n + 3) / 4)[0] }
pub fn reset() { mem.arena_reset(arena) }
pub fn total(data: *u32, n: usize) u32 {
  values := #slice(data, n)
  result: u32 = 0
  for value in values { result += value }
  return result
}
pub fn abi() bool {
  input := Pair{ x: 7, y: 9 }
  p := pair(input)
  s := single(Single{ x: 2.5 })
  return p.x == 8 && p.y == 11 && s.x == 3.5 && input.x == 7 && input.y == 9
}
pub fn pool_test() bool {
  mem.arena_reset(arena)
  slots := mem.push_array<Slot>(arena, 2)
  first_free: *Slot
  list.free_push(&first_free, &slots[1])
  list.free_push(&first_free, &slots[0])
  first := list.free_pop(&first_free, &nil_slot)
  second := list.free_pop(&first_free, &nil_slot)
  if list.free_pop(&first_free, &nil_slot) != &nil_slot { return false }
  list.free_push(&first_free, first)
  same := list.free_pop(&first_free, &nil_slot)
  return same == first && second == &slots[1] && first_free == nil
}
pub fn heap_available() bool {
  created := mem.arena_alloc(32 + mem.ArenaHeader)
  _ = mem.push_bytes(created, 32)
  mem.arena_release(created)
  created = nil
  mem.arena_release(created)
  return true
}
pub fn oob_index(index: usize) u8 { return backing[index] }
pub fn fail() { #panic("test trap") }
'''
with tempfile.TemporaryDirectory(prefix='dyn-wasm-') as directory:
    work = Path(directory); module = work/'module'; module.mkdir()
    (module/'main.dyn').write_text(source)
    (work/'oracle.c').write_text('struct Pair { int x; unsigned y; }; struct Single { float x; };\nstruct Pair c_pair(struct Pair p) { p.x++; p.y+=2; return p; }\nstruct Single c_single(struct Single p) { p.x+=1; return p; }\n')
    if os.environ.get('WASM_ORACLE'):
        shutil.copyfile(os.environ['WASM_ORACLE'], work/'oracle.o')
    else:
        run([*shlex.split(os.environ.get('CLANG', 'clang')), '--target=wasm32-unknown-unknown', '-ffreestanding', '-c', work/'oracle.c', '-o', work/'oracle.o'])
    for flags in ([], ['--release']):
        output = work/'test.wasm'
        run([DYN, 'build', module, '--target', 'wasm32-browser', '--shared', '--link', work/'oracle.o', '--output', output, *flags])
        js = r'''
const assert = require('node:assert/strict');
const bytes = require('node:fs').readFileSync(process.argv[1]);
(async () => {
  const {instance,module} = await WebAssembly.instantiate(bytes,{env:{host_add:(a,b)=>a+b}});
  assert.deepEqual(WebAssembly.Module.imports(module),[{module:'env',name:'host_add',kind:'function'}]);
  assert.ok(WebAssembly.Module.exports(module).every(x=>!x.name.startsWith('dyn_m')));
  const e=instance.exports;
  e.dyn_initialize(); assert.equal(e.value(),42); e.increment(); e.dyn_initialize(); assert.equal(e.value(),43);
  assert.equal(e.layout(),448); assert.equal(e.arithmetic(-9,2),-4); assert.equal(e.big(99n),100n);
  assert.equal(e.abi(),1); assert.equal(e.heap_available(),1);
  const p=e.alloc(16)>>>0; assert.ok(p); new Uint32Array(e.memory.buffer,p,4).set([7,8,9,10]);
  assert.equal(e.total(p,4),34); assert.throws(()=>e.alloc(256),WebAssembly.RuntimeError); assert.ok(e.alloc(112)); assert.throws(()=>e.alloc(1),WebAssembly.RuntimeError); e.reset(); assert.equal(e.alloc(16)>>>0,p);
  assert.equal(e.pool_test(),1);
  const another = await WebAssembly.instantiate(bytes,{env:{host_add:(a,b)=>a+b}});
  another.instance.exports.dyn_initialize();
  assert.throws(()=>another.instance.exports.oob_index(10000),WebAssembly.RuntimeError);
  assert.throws(()=>e.fail(),WebAssembly.RuntimeError);
})().catch(e=>{console.error(e);process.exit(1)});
'''
        run(['node', '-e', js, output])
        run([DYN, 'build', ROOT/'tests/wasm-canvas', '--target', 'wasm32-browser', '--shared', '--output', output, *flags])
        run(['node', '-e', r'''
const assert=require('node:assert/strict');
(async()=>{let seen=0; const {instance}=await WebAssembly.instantiate(require('node:fs').readFileSync(process.argv[1]),{env:{pixels_changed:n=>seen=n}});const e=instance.exports;e.dyn_initialize();const p=e.allocate(4);new Uint8Array(e.memory.buffer,p,4).set([255,0,0,255]);e.grayscale(p,1);assert.deepEqual([...new Uint8Array(e.memory.buffer,p,4)],[76,76,76,255]);assert.equal(seen,1)})().catch(e=>{console.error(e);process.exit(1)});
''', output])
    for bad in ['pub fn size() usize { return #sizeof([4294967296]u8) }', 'struct Huge { a: [2147483648]u8, b: [2147483648]u8 } pub fn size() usize { return #sizeof(Huge) }', 'pub fn bad() usize { return 4294967296 }', 'pub fn bad() isize { return #syscall(1) }', 'pub fn dyn_initialize() {}', 'pub fn wide_index(index: u64) u8 { b: [4]u8\nreturn b[index] }']:
        (module/'main.dyn').write_text(bad)
        result=subprocess.run([DYN,'build',str(module),'--target','wasm32-browser','--shared','--output',str(work/'bad.wasm')],cwd=ROOT,capture_output=True,text=True,timeout=120)
        assert result.returncode and 'error:' in result.stderr, result.stderr
print('PASS browser Wasm: JS imports/exports, 32-bit layout, C ABI, initialization, arenas, traps, canvas (debug/release)')
