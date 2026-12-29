#!/usr/bin/env python3
"""Chained arenas, bounded contiguous file reads, rollback and FIFO short reads."""
import os,subprocess,tempfile,threading
from pathlib import Path
R=Path(__file__).resolve().parents[1];DYN=str(Path(os.environ.get('DYN',R/'build/dyn-release')).resolve())
SOURCE=r'''use "std/fs"
use "core/io"
use "std/testing"
use "core/bytes"
use "std/process"
// The bytes read, or why the read failed.
struct Outcome { data: []u8, failed: bool, error: io.IoErr }
fn read_outcome(path: str, maximum: usize) Outcome in region {
  data := fs.read_all(path, maximum) catch err { return Outcome{ failed: true, error: err } }
  return Outcome{ data: data }
}
fn outcome_is(outcome: Outcome, kind: u8) bool {
  if !outcome.failed { return false }
  case outcome.error {
    .NotFound => { return kind == 1 }
    .PermissionDenied => { return kind == 2 }
    .AlreadyExists => { return kind == 3 }
    .InvalidInput => { return kind == 4 }
    .Capacity => { return kind == 5 }
    _ => { return kind == 6 }
  }
}
fn require(value: bool, message: []const u8) { if !value { #panic(message) } }
fn main() {
 region zero {
  m0 := testing.alloc_begin()
  missing_file := read_outcome("DIR/missing", 100)
  require(missing_file.failed && outcome_is(missing_file, 1) && testing.alloc_used(m0)==0,"missing state")
  none_file := read_outcome("DIR/empty", 0)
  none := none_file.data
  require(!none_file.failed && none.len==0 && testing.alloc_used(m0)==0,"zero max empty")
  extra_file := read_outcome("DIR/small", 0)
  require(extra_file.failed && outcome_is(extra_file, 5) && testing.alloc_used(m0)==0,"zero max overflow")
  result_file := read_outcome("DIR/small", 6)
  result := result_file.data
  require(!result_file.failed && bytes.equal(result,"abcdef"),"lazy read")
  require(testing.alloc_used(m0)==6,"exact mark")
  region argv {
   arguments := process.arguments() catch { #panic("lazy arguments") }
   require(arguments.len>0,"lazy arguments")
  }
  prefix := #alloc_many(u8, 8)
  for i in 0..8 { prefix[i]=77 }
  mark := testing.alloc_begin()
  overflow_file := read_outcome("DIR/large", 65537)
  require(overflow_file.failed && outcome_is(overflow_file, 5) && testing.alloc_used(mark)==0,"limit rollback")
  for byte in prefix { require(byte==77,"prefix") }
  large_file := read_outcome("DIR/large", 131073)
  large := large_file.data
  require(!large_file.failed && large.len==131073,"large extent")
  for i in 0..large.len { require(large[i]==#cast(u8,i%251),"large payload") }
 }
 storage: [0]u8
 region storage[..] {
  empty_file := read_outcome("DIR/empty", 100)
  empty := empty_file.data
  require(!empty_file.failed && empty.len==0,"fixed empty")
 }
 region bounded(limit: 4096) {
  bounded_small_file := read_outcome("DIR/small", 100)
  bounded_small := bounded_small_file.data
  require(!bounded_small_file.failed && bytes.equal(bounded_small,"abcdef"),"bounded preferred capacity")
 }
 region chained(block: 64) {
  first := #alloc_many(u8, 16)
  for *byte in first { byte.*=71 }
  forced := #alloc_many(u8, 17)
  for *byte in forced { byte.*=82 }
  chain_mark := testing.alloc_begin()
  chain_empty_file := read_outcome("DIR/empty", 100)
  chain_empty := chain_empty_file.data
  require(!chain_empty_file.failed && chain_empty.len==0 && testing.alloc_used(chain_mark)==0,"chain empty")
  chain_overflow_file := read_outcome("DIR/large", 65537)
  require(chain_overflow_file.failed && outcome_is(chain_overflow_file, 5) && testing.alloc_used(chain_mark)==0,"chain rollback")
  directory_error_file := read_outcome("DIR", 100)
  require(directory_error_file.failed && testing.alloc_used(chain_mark)==0,"I/O error rollback")
  chain_small_file := read_outcome("DIR/small", 6)
  chain_small := chain_small_file.data
  require(!chain_small_file.failed && bytes.equal(chain_small,"abcdef"),"chain small payload")
  chain_large_file := read_outcome("DIR/large", 131073)
  chain_large := chain_large_file.data
  require(!chain_large_file.failed && chain_large.len==131073,"chain large extent")
  for i in 0..chain_large.len { require(chain_large[i]==#cast(u8,i%251),"chain large payload") }
  // Another block must not move earlier output or overwrite independent data.
  tail := #alloc_many(u8, 4096)
  for *byte in tail { byte.*=99 }
  require(bytes.equal(chain_small,"abcdef"),"chain output lifetime")
  for byte in first { require(byte==71,"first block canary") }
  for byte in forced { require(byte==82,"prior block canary") }
 }
 region fifo(block: 160) {
  fifo_prefix := #alloc_many(u8, 16)
  for *byte in fifo_prefix { byte.*=83 }
  _ = #alloc_many(u8, 17)
  pipe_file := read_outcome("DIR/pipe", 70003)
  pipe := pipe_file.data
  require(!pipe_file.failed && pipe.len==70003,"FIFO short reads")
  for i in 0..pipe.len { require(pipe[i]==#cast(u8,i%239),"FIFO payload") }
  _ = #alloc_many(u8, 4096)
  for i in 0..pipe.len { require(pipe[i]==#cast(u8,i%239),"FIFO output lifetime") }
  for byte in fifo_prefix { require(byte==83,"FIFO prefix canary") }
 }
 // Regular files are sized once: no geometric copies stay pinned in the caller region.
 region sized {
  sized_mark := testing.alloc_begin()
  sized_large_file := read_outcome("DIR/large", 1048576)
  sized_large := sized_large_file.data
  require(!sized_large_file.failed && sized_large.len==131073,"sized extent")
  for i in 0..sized_large.len { require(sized_large[i]==#cast(u8,i%251),"sized payload") }
  require(testing.alloc_used(sized_mark)==131073,"sized single allocation")
 }
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-read-all-') as tmp:
 p=Path(tmp);(p/'main.dyn').write_text(SOURCE.replace('DIR',str(p)));(p/'empty').write_bytes(b'');(p/'small').write_bytes(b'abcdef');(p/'large').write_bytes(bytes(i%251 for i in range(131073)));os.mkfifo(p/'pipe')
 for mode in ('debug','release'):
  binary=p/mode;subprocess.run([DYN,'build',str(p),'--'+mode,'--no-cache','--quiet','--output',str(binary)],env=dict(os.environ,DYN_SDK=str(R)),check=True,timeout=120)
  failures=[];stop=threading.Event()
  def writer():
   try:
    # O_RDWR avoids a writer stranded in open if the app fails an earlier check.
    fd=os.open(p/'pipe',os.O_RDWR|os.O_NONBLOCK)
    data=bytes(i%239 for i in range(70003));at=0
    import time
    deadline=time.monotonic()+15
    try:
     while at<len(data):
      if stop.is_set():return
      if time.monotonic()>deadline:raise TimeoutError('FIFO reader did not drain')
      try:at+=os.write(fd,data[at:at+997])
      except BlockingIOError:time.sleep(.001)
    finally:os.close(fd)
   except BaseException as e:failures.append(e)
  t=threading.Thread(target=writer,daemon=True);t.start()
  completed=subprocess.run([str(binary)],capture_output=True,timeout=20)
  if completed.returncode:stop.set()
  t.join(timeout=16)
  assert completed.returncode==0,(mode,completed.stdout,completed.stderr)
  assert not t.is_alive() and not failures,failures
  print('PASS file read',mode,': pointer args/read, EOF/max rollback, prior chained prefixes, contiguous 131073-byte file and 70003-byte FIFO lifetimes')
