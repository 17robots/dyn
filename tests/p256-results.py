#!/usr/bin/env python3
"""RFC6979 P-256/SHA256 vector plus independent Python integer oracle."""
import hashlib,hmac,os,random,shutil,subprocess,sys,tempfile,time
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import private_display  # hides the desktop display; see tests/private_display.py
ROOT=Path(__file__).resolve().parents[1]
DYN=str(Path(os.environ.get('DYN',ROOT/'build/dyn-release')).resolve())
P=2**256-2**224+2**192+2**96-1
N=0xffffffff00000000ffffffffffffffffbce6faada7179e84f3b9cac2fc632551
G=(0x6b17d1f2e12c4247f8bce6e563a440f277037d812deb33a0f4a13945d898c296,0x4fe342e2fe1a7f9b8ee7eb4a7c0f9e162bce33576b315ececbb6406837bf51f5)
def point_add(a,b):
 if a is None:return b
 if b is None:return a
 x,y=a;u,v=b
 if x==u:
  if (y+v)%P==0:return None
  slope=(3*x*x-3)*pow(2*y,-1,P)%P
 else:slope=(v-y)*pow(u-x,-1,P)%P
 xx=(slope*slope-x-u)%P
 return xx,(slope*(x-xx)-y)%P
def scalar(k,p=G):
 result=None
 while k:
  if k&1:result=point_add(result,p)
  p=point_add(p,p);k>>=1
 return result
def nonce(key,digest):
 key_bytes=key.to_bytes(32,'big');h=(int.from_bytes(digest,'big')%N).to_bytes(32,'big')
 k=b'\0'*32;v=b'\1'*32
 def mac(k,m):return hmac.new(k,m,hashlib.sha256).digest()
 k=mac(k,v+b'\0'+key_bytes+h);v=mac(k,v)
 k=mac(k,v+b'\1'+key_bytes+h);v=mac(k,v)
 while True:
  v=mac(k,v);candidate=int.from_bytes(v,'big')
  if 0<candidate<N:return candidate
  k=mac(k,v+b'\0');v=mac(k,v)
def vector(key,message):
 digest=hashlib.sha256(message).digest();k=nonce(key,digest)
 r=scalar(k)[0]%N;s=pow(k,-1,N)*(int.from_bytes(digest,'big')+r*key)%N
 public=scalar(key)
 return b'\4'+b''.join(x.to_bytes(32,'big') for x in public),r.to_bytes(32,'big')+s.to_bytes(32,'big')
def literal(value):return '"'+''.join('\\x%02x'%b for b in value)+'"'
s='''use p "core/crypto/p256"
use bytes "core/bytes"
fn public_fails(output: []u8, key: []const u8) bool {
 p.public_key(output, key) catch { return true }
 return false
}
fn sign_fails(output: []u8, message: []const u8, key: []const u8) bool {
 p.sign(output, message, key) catch { return true }
 return false
}
fn check(ok: bool) { if !ok { #panic("P256 contract") } }
fn vector(key: []const u8,message: []const u8,expected_public: []const u8,expected_signature: []const u8) {
 public: [73]u8
 signature: [72]u8
 for i in 0..73 { public[i]=165 }
 for i in 0..72 { signature[i]=165 }
 check(!public_fails(public[..],key) && bytes.equal(public[..65],expected_public))
 check(!sign_fails(signature[..],message,key) && bytes.equal(signature[..64],expected_signature))
 check(p.valid_public_key(public[..65]))
 check(p.verify(signature[..64],message,public[..65]))
 for i in 65..73 { check(public[i]==165) }
 for i in 64..72 { check(signature[i]==165) }
 signature[0]^=1
 check(!p.verify(signature[..64],message,public[..65]))
 signature[0]^=1
 signature[32]^=1
 check(!p.verify(signature[..64],message,public[..65]))
 public[1]^=1
 check(!p.valid_public_key(public[..65]))
 check(!p.verify(expected_signature,message,public[..65]))
}
fn hash_vector(key: []const u8,digest: []const u8,expected_public: []const u8,expected_signature: []const u8) {
 public: [65]u8
 signature: [64]u8
 check(!public_fails(public[..],key) && bytes.equal(public[..],expected_public))
 p.sign_hash(signature[..],digest,key) catch { check(false) }
 check(bytes.equal(signature[..],expected_signature))
 check(p.verify_hash(signature[..],digest,public[..]))
}
fn main() {
'''
main_prefix = s
debug_sources = []
key=int('c9afa9d845ba75166b5c215767b1d6934e50c3db36e89b127b8a622b120f6721',16)
assert vector(key,b'sample')[1].hex()=='efd48b2aacb6a8fd1140dd9cd45e81d69d2c877b56aaf991c34d0ea84eaf3716f7cb1c942d657c41d436c7a1b6e29f65f3e900dbb9aff4064dc4ab2f843acda8'
rng=random.Random(6979)
vectors=[(key,b'sample'),(1,b''),(N-1,b'boundary'),(rng.randrange(1,N),rng.randbytes(257))]
for key,message in vectors:
 public,signature=vector(key,message)
 call=' vector('+','.join(map(literal,(key.to_bytes(32,'big'),message,public,signature)))+')\n'
 s+=call
 debug_sources.append((f'vector-{len(debug_sources)+1}', main_prefix+call+'}\n'))
vectors_end = len(s)
# Force equal and opposite points in the final verification addition.
r=scalar(2)[0]%N
base=b'\4'+b''.join(x.to_bytes(32,'big') for x in G)
raw=r.to_bytes(32,'big')
s+=' check(p.verify_hash('+literal(raw+raw)+','+literal(raw)+','+literal(base)+'))\n'
s+=' check(!p.verify_hash('+literal(raw+(1).to_bytes(32,'big'))+','+literal((N-r).to_bytes(32,'big'))+','+literal(base)+'))\n'
# Noncanonical scalar encodings reject before group work.
s+=' check(!p.verify('+literal(N.to_bytes(32,'big')+b'\1'*32)+',"",'+literal(b'\4'+b'\0'*64)+'))\n'
s+=' check(!p.verify('+literal(b'\1'*32+N.to_bytes(32,'big'))+',"",'+literal(b'\4'+b'\0'*64)+'))\n'
# Wycheproof-style edges. sign_hash against the oracle for digests at and
# above n (z reduces to 0 and to digest - n) and for small and extreme keys.
def hash_vector(key,digest):
 k=nonce(key,digest);z=int.from_bytes(digest,'big')%N
 r=scalar(k)[0]%N;sig=r.to_bytes(32,'big')+(pow(k,-1,N)*(z+r*key)%N).to_bytes(32,'big')
 x,y=scalar(key)
 return b'\4'+x.to_bytes(32,'big')+y.to_bytes(32,'big'),sig
def encoded(point):return b'\4'+point[0].to_bytes(32,'big')+point[1].to_bytes(32,'big')
for key,digest in ((2,N.to_bytes(32,'big')),(3,b'\xff'*32),(N-2,b'\0'*32),(0x10000000000000000,(N+5).to_bytes(32,'big'))):
 public,signature=hash_vector(key,digest)
 s+=' hash_vector('+','.join(map(literal,(key.to_bytes(32,'big'),digest,public,signature)))+')\n'
 # The other s representative verifies too; s = 0 and r = 0 do not.
 r,s_value=signature[:32],int.from_bytes(signature[32:],'big')
 s+=' check(p.verify_hash('+literal(r+(N-s_value).to_bytes(32,'big'))+','+literal(digest)+','+literal(public)+'))\n'
 s+=' check(!p.verify_hash('+literal(r+b'\0'*32)+','+literal(digest)+','+literal(public)+'))\n'
 s+=' check(!p.verify_hash('+literal(b'\0'*32+signature[32:])+','+literal(digest)+','+literal(public)+'))\n'
# Public keys whose coordinates sit at the field's ends, each with a valid
# signature made without its private key: R = u1 G + u2 Q, r = x(R), s = r/u2,
# digest u1 s.
def on_curve(x):
 rhs=(x*x*x-3*x+0x5ac635d8aa3a93e7b3ebbd55769886bc651d06b0cc53b0f63bce3c3e27d2604b)%P
 y=pow(rhs,(P+1)//4,P)
 return y if y*y%P==rhs else None
low=[(x,on_curve(x)) for x in range(64) if on_curve(x) is not None][:3]
high=[(P-k,on_curve(P-k)) for k in range(1,64) if on_curve(P-k) is not None][:3]
edge=low+high
assert len(edge)==6
for x,y in edge:
 for point in ((x,y),(x,P-y)):
  u1,u2=rng.randrange(1,N),rng.randrange(1,N)
  r=point_add(scalar(u1),scalar(u2,point))[0]%N
  s_value=r*pow(u2,-1,N)%N;digest=(u1*s_value%N).to_bytes(32,'big')
  signature=r.to_bytes(32,'big')+s_value.to_bytes(32,'big')
  s+=' check(p.valid_public_key('+literal(encoded(point))+'))\n'
  s+=' check(p.verify_hash('+literal(signature)+','+literal(digest)+','+literal(encoded(point))+'))\n'
  s+=' check(!p.verify_hash('+literal(signature)+','+literal(bytes([digest[0]^1])+digest[1:])+','+literal(encoded(point))+'))\n'
# Off-curve and non-canonical coordinates: y + 1, x = p, x + p, all zero.
x,y=edge[0]
s+=' check(!p.valid_public_key('+literal(b'\4'+x.to_bytes(32,'big')+(y+1).to_bytes(32,'big'))+'))\n'
s+=' check(!p.valid_public_key('+literal(b'\4'+P.to_bytes(32,'big')+y.to_bytes(32,'big'))+'))\n'
s+=' check(!p.valid_public_key('+literal(b'\4'+(x+P).to_bytes(32,'big')+y.to_bytes(32,'big'))+'))\n'
s+=' check(!p.valid_public_key('+literal(b'\4'+b'\0'*64)+'))\n'
# u1 = 0 (digest n): R = u2 Q alone. r = n - 1 and s = n - 1 are in range.
key=rng.randrange(1,N);public,signature=hash_vector(key,N.to_bytes(32,'big'))
s+=' check(p.verify_hash('+literal(signature)+','+literal(b'\0'*32)+','+literal(public)+'))\n'
s+=' check(!p.verify_hash('+literal((N-1).to_bytes(32,'big')*2)+','+literal(b'\0'*32)+','+literal(public)+'))\n'
s+=''' key: [32]u8
 output: [96]u8
 signature: [64]u8
 public: [65]u8
 for i in 0..96 { output[i]=165 }
 check(public_fails(output[..],key[..]))
 check(sign_fails(output[..],"",key[..]))
 for i in 0..96 { check(output[i]==165) }
 check(public_fails(output[..],key[..]) && sign_fails(output[..],"",key[..]))
 key[31]=1
 check(public_fails(output[..64],key[..]))
 check(public_fails(output[..],output[64..96]))
 check(public_fails(output[..],output[64..96]))
 check(sign_fails(output[..],output[80..81],key[..]))
 check(sign_fails(output[..],output[80..81],key[..]))
 check(!p.valid_public_key(public[..]) && !p.valid_public_key(public[..64]))
 check(!p.verify(signature[..],"",public[..]))
 check(!p.verify(signature[..63],"",public[..]))
}\n'''
# Keep debug tracing enabled for every vector. Individual processes give CI
# progress/failure isolation without widening process or aggregate time budgets.
debug_sources.append(('edge-cases', main_prefix+s[vectors_end:]))
def run_debug_case(program):
 case,output=program
 print(f'RUN P256 debug {case}: tracing enabled, 300s limit',flush=True)
 start=time.monotonic()
 subprocess.run([str(output)],check=True,timeout=300)
 print(f'PASS P256 debug {case}: {time.monotonic()-start:.2f}s',flush=True)

# The generator table is what its script derives from the curve.
subprocess.run([sys.executable,str(ROOT/'tools/gen-p256-comb.py'),'--check'],check=True)
with tempfile.TemporaryDirectory(prefix='dyn-p256-') as directory:
 work=Path(directory)
 def build_debug(item):
  case,source=item
  project=work/case
  project.mkdir()
  (project/'main.dyn').write_text(source,encoding='utf-8')
  output=project/('program.exe' if os.name=='nt' else 'program')
  subprocess.run([DYN,'build',str(project),'--debug','--quiet','--no-cache','--output',str(output)],check=True,timeout=300)
  return case,output
 # Every vector builds and runs on its own, as many at once as there are
 # processors, keeping all trace checks.
 with ThreadPoolExecutor(max_workers=os.cpu_count() or 1) as pool:
  debug_programs=list(pool.map(build_debug,debug_sources))
  list(pool.map(run_debug_case,debug_programs))
 (work/'main.dyn').write_text(s,encoding='utf-8')
 for flags in (['--release'],['--release','--opt-level','3']):
  output=work/'program'
  subprocess.run([DYN,'build',str(work),*flags,'--quiet','--no-cache','--output',str(output)],check=True,timeout=300)
  mode='O3' if '--opt-level' in flags else 'O2'
  print(f'RUN P256 {mode}: all vectors, 120s limit',flush=True)
  start=time.monotonic()
  subprocess.run([str(output)],check=True,timeout=120)
  print(f'PASS P256 {mode}: {time.monotonic()-start:.2f}s',flush=True)
 def cross(target):
   output=work/target
   subprocess.run([DYN,'build',str(work),'--target',target,'--release','--quiet','--no-cache','--output',str(output)],check=True,timeout=300)
   emulator={'aarch64-linux':'qemu-aarch64','riscv64-linux':'qemu-riscv64','x86_64-windows':'wine'}.get(target)
   if emulator and shutil.which(emulator):
    if target=='riscv64-linux':
     # QEMU's RISC-V user mode is slow: the first vector and the edge cases
     # cover the target's code paths; the host builds check every vector.
     for case,source in (debug_sources[0],debug_sources[-1]):
      project=work/('riscv-'+case);project.mkdir(exist_ok=True)
      (project/'main.dyn').write_text(source,encoding='utf-8')
      subprocess.run([DYN,'build',str(project),'--target',target,'--release','--quiet','--no-cache','--output',str(project/'program')],check=True,timeout=300)
      subprocess.run([emulator,str(project/'program')],check=True,timeout=240)
    else:subprocess.run([emulator,str(output)],check=True,timeout=240)
   if target=='wasm32-wasi' and shutil.which('node'):
    script="const {WASI}=require('node:wasi'),fs=require('fs');(async()=>{const wasi=new WASI({version:'preview1',returnOnExit:true});const {instance}=await WebAssembly.instantiate(fs.readFileSync(process.argv[1]),{wasi_snapshot_preview1:wasi.wasiImport});process.exitCode=wasi.start(instance);})().catch(e=>{console.error(e);process.exit(1)});"
    subprocess.run(['node','--no-warnings','-e',script,str(output)],check=True,timeout=240)
 # Targets build and run independently, all at once.
 with ThreadPoolExecutor(max_workers=os.cpu_count() or 1) as pool:
  list(pool.map(cross,('aarch64-linux','riscv64-linux','x86_64-macos','aarch64-macos','x86_64-windows','aarch64-windows','wasm32-wasi')))
print('PASS native P256: RFC6979, independent integer oracle, signing/verification, cross-targets')
