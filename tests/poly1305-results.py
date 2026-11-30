#!/usr/bin/env python3
"""RFC 8439 Poly1305 and independent integer oracle."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import private_display  # hides the desktop display; see tests/private_display.py
ROOT=Path(__file__).resolve().parents[1]
DYN=str(Path(os.environ.get('DYN',ROOT/'build/dyn-release')).resolve())
import random
SOURCE=r'''use poly "core/crypto/poly1305"
fn check(ok: bool) { if !ok { #panic("Poly1305 contract") } }
fn finish_fails(state: *poly.State) bool {
 _ = poly.finish(state) catch { return true }
 return false
}
fn init_fails(key: []const u8) bool {
 state: poly.State
 poly.init(&state, key) catch { return true }
 return false
}
fn authenticate_fails(message: []const u8, key: []const u8) bool {
 _ = poly.authenticate(message, key) catch { return true }
 return false
}
fn vector(key: []const u8, message: []const u8, expected: []const u8) {
 tag := poly.authenticate(message, key) catch { #panic("unexpected failure") }
 check(poly.equal(tag[..],expected))
 for i in 0..16 {
  changed := tag
  changed[i] ^= 1
  check(!poly.equal(changed[..],expected))
 }
 check(!poly.equal(tag[..15],expected) && !poly.equal(tag[..],expected[..15]))
 byte_state: poly.State
 poly.init(&byte_state, key) catch { #panic("unexpected failure") }
 for i in 0..message.len {
  poly.update(&byte_state,"")
  poly.update(&byte_state,message[i..i+1])
 }
 bytewise := poly.finish(&byte_state) catch { #panic("unexpected failure") }
 check(poly.equal(bytewise[..],expected))
 for split in 0..message.len+1 {
  state: poly.State
  poly.init(&state, key) catch { #panic("unexpected failure") }
  poly.update(&state,message[..split])
  poly.update(&state,message[split..])
  streamed := poly.finish(&state) catch { #panic("unexpected failure") }
  check(poly.equal(streamed[..],expected))
  check(finish_fails(&state))
 }
}
fn main() {
 check(init_fails("bad") && authenticate_fails("", ""))
'''

def oracle(key,message):
    r=int.from_bytes(key[:16],'little') & 0x0ffffffc0ffffffc0ffffffc0fffffff
    h=0
    for i in range(0,len(message),16):
        h=(h+int.from_bytes(message[i:i+16]+b'\x01','little'))*r%((1<<130)-5)
    return ((h+int.from_bytes(key[16:],'little'))% (1<<128)).to_bytes(16,'little')
def literal(value): return '"'+''.join('\\x%02x'%b for b in value)+'"'
rng=random.Random(8439)
vectors=[(bytes.fromhex('85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b'),b'Cryptographic Forum Research Group')]
assert oracle(*vectors[0]).hex()=='a8061dc1305136c6c22b8baf0c0127a9'
for length in list(range(67))+[127,128,129,255,256,257,511,512,513]:
    vectors.append((rng.randbytes(32),rng.randbytes(length)))
    vectors.append((b'\xff'*32,b'\xff'*length))
# r=1 makes two block sums hit the reduction boundary exactly.
for a,b in ((3,3),(2,3),(2,2)):
    vectors.append((b'\x01'+b'\x00'*15+b'\xff'*16,((1<<128)-a).to_bytes(16,'little')+((1<<128)-b).to_bytes(16,'little')))
for length in (0,1,16,17,128):vectors.append((b'\x00'*16+bytes(range(16)),b'\xff'*length))
for key,message in vectors:
    SOURCE+=' vector('+literal(key)+','+literal(message)+','+literal(oracle(key,message))+')\n'
SOURCE+='}\n'
with tempfile.TemporaryDirectory(prefix='dyn-poly1305-') as directory:
    work=Path(directory);(work/'main.dyn').write_text(SOURCE)
    for flags in (['--debug'],['--release'],['--release','--opt-level','3']):
        output=work/'program'
        subprocess.run([DYN,'build',str(work),*flags,'--quiet','--no-cache','--output',str(output)],check=True,timeout=300)
        subprocess.run([str(output)],check=True,timeout=30)
    for target in ('aarch64-linux','riscv64-linux','x86_64-macos','aarch64-macos','x86_64-windows','aarch64-windows','wasm32-wasi'):
        output=work/target
        subprocess.run([DYN,'build',str(work),'--target',target,'--release','--quiet','--output',str(output)],check=True,timeout=300)
        emulator={'aarch64-linux':'qemu-aarch64','riscv64-linux':'qemu-riscv64','x86_64-windows':'wine'}.get(target)
        if emulator and shutil.which(emulator): subprocess.run([emulator,str(output)],check=True,timeout=60)
        if target=='wasm32-wasi' and shutil.which('node'):
            script="const {WASI}=require('node:wasi'),fs=require('fs');(async()=>{const wasi=new WASI({version:'preview1',returnOnExit:true});const {instance}=await WebAssembly.instantiate(fs.readFileSync(process.argv[1]),{wasi_snapshot_preview1:wasi.wasiImport});process.exitCode=wasi.start(instance);})().catch(e=>{console.error(e);process.exit(1)});"
            subprocess.run(['node','--no-warnings','-e',script,str(output)],check=True,timeout=60)
print('PASS Poly1305: RFC8439, integer oracle, streaming splits and cross-targets')
