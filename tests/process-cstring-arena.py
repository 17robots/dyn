#!/usr/bin/env python3
"""Execute the shared POSIX spawn setup (std/os/unix) with bounded host mocks;
cross-check the Darwin ABIs."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
unix = (ROOT / 'std/os/unix/unix.dyn').read_text()
spawn = (ROOT / 'std/os/unix/spawn.dyn').read_text()
# Compile the production conversion/setup bodies, replacing only OS entry points.
adapter = ('use mem "heap/mem"\nuse c "heap/c"\nuse bytes "core/bytes"\n'
           'use io "core/io"\nuse "std/console"\n'
           + unix[unix.index('struct CString'):unix.index('// Waits for process to end')]
           + spawn[spawn.index('pub struct StartOptions'):spawn.index('// Waits for a child that is ending anyway')])
MOCKS = '''
fn native_err(code: isize) io.IoErr { return io.linux_err(code) }
fn native_duplicate_above(descriptor: isize, lowest: isize) isize { return descriptor + 10 }
fn native_close(descriptor: isize) isize { return 0 }
fn native_report_pipe(channel: *[2]isize) isize {
  channel.*[0] = 13
  channel.*[1] = 14
  return 0
}
fn native_fork() isize { return 42 }
fn native_reset_signals(dispositions: bool) isize { #panic("unexpected child") }
fn native_setsid() isize { return 0 }
fn native_setpgid() isize { return 0 }
fn native_control_terminal(descriptor: isize) isize { return 0 }
fn native_duplicate_to(descriptor: isize, target: isize) isize { return 0 }
fn native_chdir(path: *const u8) isize { return 0 }
fn native_execve(path: *const u8, arguments: *CString, environment: *CString) isize { return 0 }
fn native_write(descriptor: isize, source: *const u8, count: usize) isize { return 0 }
fn native_exit(code: isize) { #panic("unexpected child") }
fn native_read(descriptor: isize, destination: *u8, count: usize) isize { return 0 }
fn native_kill(child: isize, signal: isize) isize { return 0 }
fn reap(child: isize) {}
fn spawn_native(arena: *mem.Arena, path: []const u8, arguments: [][]const u8, environment: [][]const u8, directory: []const u8) isize!io.IoErr {
  return try spawn(arena, path, arguments, environment, StartOptions{ input: -1, output: -1, error: -1, directory: directory })
}
// Whether spawn_native fails and leaves the arena at before.
fn rejects(arena: *mem.Arena, path: []const u8, arguments: [][]const u8, before: usize) bool {
  empty: [][]const u8
  _ = spawn_native(arena, path, arguments, empty, "") catch { return mem.arena_mark(arena) == before }
  return false
}
fn c_string_fails(arena: *mem.Arena, text: []const u8) bool {
  _ = c_string(arena, text) catch { return true }
  return false
}
fn main() {
  storage: [4096]u8
  arena := mem.arena_from_buffer(storage[..])
  mark := mem.arena_mark(arena)
  empty := c_string(arena, "") catch { #panic("empty CString allocation") }
  if empty.* != 0 || mem.arena_mark(arena) != mark + 1 {
    #panic("empty CString allocation")
  }
  text := c_string(arena, "café-😀") catch { #panic("CString allocation") }
  parsed := c.bytes_from_string(text, 16) catch { #panic("CString bytes") }
  if !bytes.equal(parsed, "café-😀") { #panic("CString bytes") }
  before_invalid := mem.arena_mark(arena)
  invalid: [3]u8 = ['a', 0, 'b']
  if !c_string_fails(arena, invalid[..]) || mem.arena_mark(arena) != before_invalid {
    #panic("interior NUL rollback")
  }
  arguments: [3][]const u8 = ["program", "", "café-😀"]
  vector := c_vector(arena, arguments[..]) catch { #panic("vector allocation") }
  if #slice(vector, 4)[3].value != nil { #panic("vector sentinel") }
  for at in 0..3 {
    item := c.bytes_from_string(#slice(vector, 4)[at].value, 32) catch { #panic("vector bytes") }
    if !bytes.equal(item, arguments[at]) { #panic("vector bytes") }
  }
  before_spawn := mem.arena_mark(arena)
  environment: [1][]const u8 = ["KEY=value"]
  result := spawn_native(arena, "/program", arguments[..], environment[..], "/tmp") catch { #panic("spawn setup") }
  if result != 42 || mem.arena_mark(arena) != before_spawn {
    #panic("spawn setup and rewind")
  }
  if !rejects(arena, invalid[..], arguments[..], before_spawn) { #panic("failed setup rewind") }
  live := c.bytes_from_string(text, 16) catch { #panic("live allocation") }
  if !bytes.equal(live, "café-😀") { #panic("live allocation") }
  console.println("checked")
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-process-cstring-') as temporary:
    root = Path(temporary)
    host = root / 'host'
    host.mkdir()
    (host / 'main.dyn').write_text(adapter + MOCKS)
    for mode in ('--debug', '--release'):
        output = root / mode[2:]
        subprocess.run([DYN, 'build', str(host), mode, '--no-cache', '--quiet', '--jobs', '1', '--output', str(output)], cwd=ROOT, check=True, timeout=90)
        ran = subprocess.run([str(output)], check=True, timeout=10, capture_output=True, text=True)
        assert ran.stdout == 'checked\n', ran.stdout
    native = root / 'native'
    native.mkdir()
    (native / 'main.dyn').write_text('''use "std/process"
use "heap/mem"
fn main() {
  storage: [4096]u8
  arena := mem.arena_from_buffer(storage[..])
  arguments: [1][]const u8 = ["/usr/bin/true"]
  _ = process.spawn(arena, arguments[0], arguments[..], process.Options{}) catch { return }
}
''')
    for target in ('x86_64-macos', 'aarch64-macos'):
        subprocess.run([DYN, 'build', str(native), '--target', target, '--no-link', '--no-cache', '--quiet', '--jobs', '1', '--output', str(root / target)], cwd=ROOT, check=True, timeout=90)
print('PASS POSIX spawn CString bytes, vectors, validation, rewind; host debug/release and Darwin x64/arm64')
