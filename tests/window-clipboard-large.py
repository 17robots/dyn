#!/usr/bin/env python3
"""Real X11 large clipboard snapshots and ICCCM INCR transfers."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import private_display  # hides the desktop display; see tests/private_display.py
ROOT=Path(__file__).resolve().parents[1]
DYN=str(Path(os.environ.get('DYN',ROOT/'build/dyn-release')).resolve())
ORACLE=r'''#target(kernel: linux)
use errors "heap/io"
pub fn clipboard_inject_wake(reader: *Window) { ordered_push(reader, ordered.Event{kind:ordered.Kind.Wake}) }
pub fn clipboard_inject(reader: *Window, kind: usize, format: i32, data: *const u8, count: i32, notify: bool) {
 _ = change_property(reader.display,reader.handle,reader.desktop.property_atom,kind,format,0,data,count)
 if notify {
  reply := SelectionNotify{kind:31,display:reader.display,requestor:reader.handle,selection:reader.desktop.clipboard_atom,target:reader.desktop.utf8_atom,property:reader.desktop.property_atom}
  _ = send_event(reader.display,reader.handle,0,0,&reply)
 }
 _ = sync(reader.display,0)
 poll(reader) catch { #panic("clipboard injection poll") }
}
'''
SOURCE=r'''use io "heap/io"
use window "probe"
use events "vendor/window/events"
use mem "heap/mem"
use bytes "core/bytes"
use errors "heap/io"
// The kinds of failure these fixtures meet; Ok when a call worked.
enum Kind { Ok, NotFound, PermissionDenied, AlreadyExists, InvalidInput, WouldBlock, Interrupted, Unsupported, Capacity, System }
fn kind_of(err: io.IoErr) Kind {
 case err {
  .NotFound => { return Kind.NotFound }
  .PermissionDenied => { return Kind.PermissionDenied }
  .AlreadyExists => { return Kind.AlreadyExists }
  .InvalidInput => { return Kind.InvalidInput }
  .WouldBlock => { return Kind.WouldBlock }
  .Interrupted => { return Kind.Interrupted }
  .Unsupported => { return Kind.Unsupported }
  .Capacity => { return Kind.Capacity }
  .System => { return Kind.System }
  .Library => { return Kind.System }
 }
}
struct Failure { kind: Kind, native: isize }
fn failure_of(err: io.IoErr) Failure {
  case err {
    .System(code) => { return Failure{ kind: Kind.System, native: code } }
    _ => { return Failure{ kind: kind_of(err) } }
  }
}
fn window_paste_status(p0: *const window.Window) Failure {
  window.paste_status(p0) catch err { return failure_of(err) }
  return Failure{}
}

fn window_try_set_clipboard(p0: *window.Window, p1: []const u8) Failure {
  window.try_set_clipboard(p0, p1) catch err { return failure_of(err) }
  return Failure{}
}

fn window_open(p0: *window.Window, p1: []const u8, p2, p3: i32) Failure {
  window.open(p0, p1, p2, p3) catch err { return failure_of(err) }
  return Failure{}
}

fn window_poll(p0: *window.Window) Failure {
  window.poll(p0) catch err { return failure_of(err) }
  return Failure{}
}

checks: usize
extern fn report "printf"(format: *const u8, ...) i32
extern fn flush "fflush"(stream: rawptr) i32
fn check(ok: bool, case_id: usize) { checks += 1
 if !ok { format := "failed clipboard check %llu (case %llu)\n\x00"
   _ = report(&format[0],#cast(u64,checks),#cast(u64,case_id))
   _ = flush(nil)
   #panic("large X11 clipboard") } }
fn complete(owner, reader: *window.Window) {
  for i in 0..5000 {
    check(window_poll(owner).kind == Kind.Ok && window_poll(reader).kind == Kind.Ok,16)
    if !window.paste_pending(reader) { check(window_paste_status(reader).kind == Kind.Ok,17)
      return }
    window.wait(reader, 1)
  }
  #panic("X11 clipboard transfer timed out")
}
fn main() {
 owner := window.Window{}
 reader := window.Window{}
 check(window_open(&owner,"clipboard owner",80,80).kind == Kind.Ok,26)
 defer { window.close(&owner) }
 check(window_open(&reader,"clipboard reader",80,80).kind == Kind.Ok,28)
 defer { window.close(&reader) }
 arena := mem.arena_alloc(0)
 defer { mem.arena_release(arena) }
 large := mem.push_bytes(arena, 1200000)
 for i in 0..large.len { large[i] = #cast(u8, 32 + i % 90) }
 check(window_try_set_clipboard(&owner,large).kind == Kind.Ok,34)
 window.request_paste(&owner)
 check(!window.paste_pending(&owner) && window_paste_status(&owner).kind == Kind.Ok && bytes.equal(window.clipboard(&owner),large),36)
 window.listen_events(&reader,true)
 // Discard window-creation events before testing reply queue atomicity.
 _ = window_poll(&reader)
 event := events.Event{}
 for window.next_event(&reader,&event) {}
 window.request_paste(&reader)
 check(window.paste_pending(&reader),43)
 check(window_poll(&owner).kind == Kind.Ok,44)
 // A new offer and SelectionClear cannot alter the outgoing INCR snapshot.
 check(window_try_set_clipboard(&owner,"new offer").kind == Kind.Ok,46)
 check(window_try_set_clipboard(&reader,"take ownership").kind == Kind.Ok,47)
 complete(&owner,&reader)
 check(bytes.equal(window.clipboard(&reader),large),49)
 clipboard_count: usize = 0
 overflow_count: usize = 0
 for window.next_event(&reader,&event) {
   if event.kind == events.Kind.Clipboard { clipboard_count += 1 }
   if event.kind == events.Kind.Overflow { overflow_count += 1 }
 }
 check(clipboard_count == 0 && overflow_count == 1,56)
 // Snapshot-only request retains unrelated input and never queues payload
 // chunks or overflow merely because the successful snapshot is large.
 check(window_try_set_clipboard(&owner,large).kind == Kind.Ok,1007)
 window.clipboard_inject_wake(&reader)
 window.request_paste_snapshot(&reader)
 // A concurrent request cannot change the pending snapshot's delivery mode.
 window.request_paste(&reader)
 // Busy request reports misuse; drain that notification before completion.
 for window.next_event(&reader,&event) {}
 window.clipboard_inject_wake(&reader)
 complete(&owner,&reader)
 check(bytes.equal(window.clipboard(&reader),large),1008)
 found_wake := false
 for window.next_event(&reader,&event) {
   check(event.kind!=events.Kind.Clipboard && event.kind!=events.Kind.Overflow,1009)
   if event.kind==events.Kind.Wake { found_wake=true }
 }
 check(found_wake,1010)
 check(window_try_set_clipboard(&owner,"new offer").kind == Kind.Ok,57)
 // Rejection leaves current offer unchanged.
 oversized := mem.push_bytes(arena,16777217)
 check(window_try_set_clipboard(&owner,oversized).kind==Kind.Capacity,60)
 window.request_paste(&reader)
 complete(&owner,&reader)
 check(bytes.equal(window.clipboard(&reader),"new offer"),63)
 for window.next_event(&reader,&event) {}
 check(window_try_set_clipboard(&owner,"").kind == Kind.Ok,65)
 window.request_paste(&reader)
 complete(&owner,&reader)
 check(window.clipboard(&reader).len==0,68)
 found := false
 for window.next_event(&reader,&event) {
   if event.kind==events.Kind.Clipboard { check(event.text_length==0 && event.width==0 && event.button==1,71)
     found=true }
 }
 check(found,74)
 check(window_try_set_clipboard(&owner,"h\xc3\xa9\xf0\x9f\x98\x80").kind == Kind.Ok,75)
 window.request_paste(&reader)
 complete(&owner,&reader)
 check(bytes.equal(window.clipboard(&reader),"h\xc3\xa9\xf0\x9f\x98\x80"),78)
 // Malformed external UTF8/NUL and oversized INCR announcements fail without
 // publishing partial bytes or replacing the previous completed snapshot.
 invalid: [2]u8 = [0xc0,0x80]
 for mode in 0..3 {
   window.request_paste(&reader)
   if mode==0 { window.clipboard_inject(&reader,reader.desktop.utf8_atom,8,&invalid[0],2,true) }
   else if mode==1 { invalid[0]=0
     window.clipboard_inject(&reader,reader.desktop.utf8_atom,8,&invalid[0],1,true) }
   else {
     hint: usize = 16777217
     window.clipboard_inject(&reader,reader.desktop.incr_atom,32,#cast(*const u8,&hint),1,true)
     check(window.paste_pending(&reader),1001)
     window.clipboard_inject(&reader,reader.desktop.utf8_atom,8,nil,0,false)
   }
   check(!window.paste_pending(&reader) && window_paste_status(&reader).kind != Kind.Ok,1002)
   check(bytes.equal(window.clipboard(&reader),"h\xc3\xa9\xf0\x9f\x98\x80"),1003)
   check(window_poll(&owner).kind == Kind.Ok && window_poll(&reader).kind == Kind.Ok,1004)
   for window.next_event(&reader,&event) {}
 }
 check(window_try_set_clipboard(&owner,"bad\0text").kind==Kind.InvalidInput,1005)
 check(window_try_set_clipboard(&owner,"\xc0\x80").kind==Kind.InvalidInput,1006)
 // Destroy a requestor after INCR starts. Sender cleanup must not raise a
 // fatal asynchronous BadWindow error or retain its copied snapshot.
 check(window_try_set_clipboard(&owner,large).kind == Kind.Ok,84)
 window.request_paste(&reader)
 check(window_poll(&owner).kind == Kind.Ok,86)
 window.close(&reader)
 for i in 0..10 { check(window_poll(&owner).kind == Kind.Ok,88) }
 for i in 0..4 { check(owner.desktop.outgoing[i].requestor==0,89) }
 check(window_open(&reader,"clipboard reader 2",80,80).kind == Kind.Ok,90)
 window.request_paste(&reader)
 check(window_poll(&owner).kind == Kind.Ok,92)
 check(window_poll(&reader).kind == Kind.Ok,93)
 // Destroy the owner during an incremental reply. Preserve the last completed
 // snapshot and complete the request with an explicit failure.
 window.close(&owner)
 for i in 0..1000 {
   check(window_poll(&reader).kind == Kind.Ok,101)
   if !window.paste_pending(&reader) { break }
   window.wait(&reader,1)
 }
 check(!window.paste_pending(&reader) && window_paste_status(&reader).kind==Kind.System,105)
}
'''
# CLIPBOARD belongs to the whole X server: on a desktop, other copies of this
# test, other window tests, a clipboard manager or Xwayland's Wayland bridge
# can take it mid-transfer. A private Xvfb isolates the run; without one, the
# shared display is locked against our own parallel runs and an interrupted
# run is retried.
server = None
if shutil.which('Xvfb'):
    read, write = os.pipe()
    server = subprocess.Popen(['Xvfb', '-displayfd', str(write), '-nolisten', 'tcp', '-screen', '0', '640x480x24'],
                              pass_fds=(write,), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.close(write)
    with os.fdopen(read) as stream:
        number = stream.readline().strip()
    if number:
        os.environ['DISPLAY'] = ':' + number
    else:
        server.kill(); server = None
if not os.environ.get('DISPLAY'):
    print('SKIP large X11 clipboard: DISPLAY unavailable')
    raise SystemExit(0)
lock = None
if server is None:
    import fcntl
    lock = open(Path(tempfile.gettempdir()) / f'dyn-x11-clipboard-{os.getuid()}.lock', 'w')
    fcntl.flock(lock, fcntl.LOCK_EX)
attempts = 1 if server else 3

def run_runner(output):
    for attempt in range(attempts):
        result = subprocess.run([str(output)], capture_output=True, text=True, timeout=60)
        if result.returncode == 0:
            return
        if attempt + 1 < attempts and 'failed clipboard check' in result.stdout + result.stderr:
            print(f'note: shared display clipboard was interrupted; retrying ({attempt + 2}/{attempts})', flush=True)
            continue
        raise SystemExit(f'clipboard runner failed:\n{result.stdout}{result.stderr}')
with tempfile.TemporaryDirectory(prefix='dyn-clipboard-large-') as directory:
    work=Path(directory);(work/'main.dyn').write_text(SOURCE)
    shutil.copytree(ROOT/'vendor/window/x11',work/'probe')
    (work/'probe/oracle.dyn').write_text(ORACLE)
    for flags in (['--debug'],['--release'],['--release','--opt-level','3']):
        output=work/'runner'
        subprocess.run([DYN,'build',str(work),*flags,'--quiet','--output',str(output)],check=True,timeout=180)
        run_runner(output)
    for target in ('aarch64-linux','riscv64-linux'):
        subprocess.run([DYN,'build',str(work),'--release','--target',target,'--emit-object','--no-link','--quiet','--output',str(work/(target+'.o'))],check=True,timeout=180)
if server:
    server.terminate(); server.wait()
print('PASS X11 clipboard: 1.2 MB self/cross-window INCR snapshots, in-flight ownership, atomic ordered overflow, snapshot-only delivery, capacity/UTF8 rejection, empty replies and peer destruction (debug/O2/O3)')
