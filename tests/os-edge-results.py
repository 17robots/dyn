#!/usr/bin/env python3
"""Linux terminal/native errors and openat2 capability result contracts."""
import os
from pathlib import Path
import platform
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use terminal "std/terminal"
use fs "std/fs"
use bytes "core/bytes"
use io "core/io"
fn require(ok: bool) { if !ok { #panic("OS edge result contract") } }
// 1 NotFound, 2 InvalidInput, 3 another failure.
fn read_failure(root: fs.Root, path: str) u8 in region {
 _ = fs.read_in(root, path, 32) catch err {
  case err {
   .NotFound => { return 1 }
   .InvalidInput => { return 2 }
   _ => { return 3 }
  }
 }
 #panic("root read succeeded")
}
fn invalid(err: io.IoErr) bool {
 case err {
  .InvalidInput => { return true }
  _ => { return false }
 }
}
fn invalid_state(descriptor: isize) bool {
 _ = terminal.read_state(descriptor) catch err { return invalid(err) }
 return false
}
fn invalid_size(descriptor: isize) bool {
 _ = terminal.size(descriptor) catch err { return invalid(err) }
 return false
}
fn invalid_raw(descriptor: isize) bool {
 _ = terminal.raw(descriptor) catch err { return invalid(err) }
 return false
}
fn invalid_restore(descriptor: isize, saved: *const terminal.State) bool {
 terminal.restore(descriptor, saved) catch err { return invalid(err) }
 return false
}
fn main() {
 // A bad descriptor (EBADF) and a missing saved state are InvalidInput.
 require(invalid_state(-1) && invalid_size(-1) && invalid_raw(-1))
 saved := terminal.State{}
 require(invalid_restore(-1, &saved) && invalid_restore(-1, nil))
 require(!terminal.is_attached(-1))
 original := terminal.read_state(PTY_DESCRIPTOR) catch { #panic("read state") }
 changed := terminal.raw(PTY_DESCRIPTOR) catch { #panic("raw") }
 terminal.restore(PTY_DESCRIPTOR, &changed) catch { #panic("restore") }
 after := terminal.read_state(PTY_DESCRIPTOR) catch { #panic("read state") }
 require(bytes.equal(original.bytes[..], after.bytes[..]))
 region {
  root := fs.Root{ path: "ROOT_PATH" }
  data := fs.read_in(root, "ok", 32) catch { #panic("root read") }
  require(data.len == 3 && bytes.equal(data, "yes"))
  require(read_failure(root, "missing") == 1)
  require(read_failure(root, "../secret") == 2)
  require(read_failure(root, "link") == 2)
  empty := fs.Root{}
  require(read_failure(empty, "ok") == 2)
 }
}
'''

def main():
    if platform.system() != 'Linux':
        print('SKIP OS edge results: Linux required')
        return
    import pty
    with tempfile.TemporaryDirectory(prefix='dyn-os-edge-') as tmp:
        root = Path(tmp)
        (root / 'files').mkdir()
        (root / 'files/ok').write_bytes(b'yes')
        (root / 'secret').write_bytes(b'no')
        (root / 'files/link').symlink_to(root / 'secret')
        master, slave = pty.openpty()
        try:
            (root / 'main.dyn').write_text(SOURCE.replace('PTY_DESCRIPTOR', str(slave)).replace('ROOT_PATH', str(root / 'files')))
            env = dict(os.environ, DYN_SDK=str(ROOT))
            for mode in ('debug', 'release'):
                output = root / ('test-' + mode)
                command = [DYN, 'build', str(root), '--no-cache', '--quiet', '--output', str(output)]
                if mode == 'release':
                    command.append('--release')
                subprocess.run(command, env=env, check=True, timeout=120)
                subprocess.run([str(output)], env=env, pass_fds=(slave,), check=True, timeout=10)
                print('PASS OS edge results ' + mode)
        finally:
            os.close(master)
            os.close(slave)

if __name__ == '__main__':
    main()
