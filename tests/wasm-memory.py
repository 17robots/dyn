#!/usr/bin/env python3
"""Growth, reuse/coalescing, fixed buffers and out-of-memory traps in real Wasm."""
import os, subprocess, tempfile
from pathlib import Path
ROOT=Path(__file__).resolve().parents[1]
DYN=os.environ.get('DYN',str(ROOT/'build/dyn'))
source=r'''
struct Holder {
  mem: region,
}
holders: [8]Holder
pub fn allocate(slot: usize, size: usize) usize {
  in holders[slot].mem {
    buf := #alloc_many(u8, size)
    return #cast(usize, &buf[0])
  }
}
pub fn release(slot: usize) bool {
  #clear(&holders[slot].mem)
  return true
}
pub fn fixed() bool {
  bytes: [64]u8
  region bytes[..] {
    buf := #alloc_many(u8, 32)
    buf[0] = 55
    buf[31] = 77
    return buf[0] == 55 && buf[31] == 77
  }
}
pub fn fixed_overflow() {
  bytes: [16]u8
  region bytes[..] {
    _ = #alloc_many(u8, 32)
  }
}
pub fn growing() bool {
  h: Holder
  in h.mem {
    first := #alloc_many(u64, 4096)
    first[0] = 42
    second := #alloc_many(u64, 4096)
    second[0] = 17
    if first[0] != 42 || second[0] != 17 { return false }
  }
  #clear(&h.mem)
  in h.mem {
    reused := #alloc_many(u64, 4096)
    if reused[0] != 0 { return false }
  }
  return true
}
pub fn containers() bool {
  region {
    xs: [..]u64
    for i in 0..256 { #push(&xs, #cast(u64, i * 3)) }
    m: map[str]u64
    #set(&m, "a", xs[10])
    #set(&m, "b", xs[20])
    pa := #get(&m, "a") catch nil
    pb := #get(&m, "b") catch nil
    return xs.len == 256 && pa != nil && pa.* == 30 && pb != nil && pb.* == 60
  }
}
pub fn multiply(a: u64, b: u64) u64 { return a * b }
'''
js=r'''
const assert=require('node:assert/strict'),fs=require('fs');
(async()=>{
 const bytes=fs.readFileSync(process.argv[1]);const {instance}=await WebAssembly.instantiate(bytes);const e=instance.exports;e.dyn_initialize();
 const original=e.memory.buffer;const p=e.allocate(0,90000)>>>0;assert.ok(p);assert.equal(original.byteLength,0);
 new Uint8Array(e.memory.buffer)[p]=42;
 const q=e.allocate(1,90000)>>>0;assert.ok(q);assert.equal(new Uint8Array(e.memory.buffer)[p],42);
 assert.equal(e.release(0),1);assert.equal(e.release(1),1);
 const peak=e.memory.buffer.byteLength;
 const reused=e.allocate(0,90000)>>>0;assert.ok(reused);assert.equal(e.memory.buffer.byteLength,peak);
 assert.equal(e.release(0),1);
 assert.equal(e.growing(),1);assert.equal(e.fixed(),1);assert.equal(e.containers(),1);
 assert.throws(()=>e.fixed_overflow(),WebAssembly.RuntimeError);
 const held=e.allocate(5,16)>>>0;new Uint8Array(e.memory.buffer)[held]=79;
 const before=e.memory.buffer.byteLength;assert.throws(()=>e.allocate(6,4*1024*1024),WebAssembly.RuntimeError);assert.equal(e.memory.buffer.byteLength,before);assert.equal(new Uint8Array(e.memory.buffer)[held],79);
 assert.throws(()=>e.allocate(6,0xffffffff),WebAssembly.RuntimeError);
 for(const [a,b] of [[0n,0xffffffffffffffffn],[0xffffffffn,0xffffffffn],[0x100000000n,0xffffffffn],[9223372036854775807n,2n]]) assert.equal(BigInt.asUintN(64,e.multiply(a,b)),a*b);
})().catch(e=>{console.error(e);process.exit(1)});
'''
with tempfile.TemporaryDirectory(prefix='dyn-wasm-memory-') as directory:
 work=Path(directory);(work/'main.dyn').write_text(source)
 for flags in ([],['--release']):
  subprocess.run([DYN,'build',str(work),'--target','wasm32-browser','--shared','--link','--max-memory=3145728','--output',str(work/'test.wasm'),*flags],cwd=ROOT,check=True,capture_output=True,text=True,timeout=120)
  result=subprocess.run(['node','-e',js,str(work/'test.wasm')],capture_output=True,text=True,timeout=30)
  assert result.returncode==0,result.stdout+result.stderr
print('PASS Wasm region growth, stable pointers, reuse, containers, fixed buffers, OOM, checked u64 multiplication (debug/release)')
