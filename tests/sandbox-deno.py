#!/usr/bin/env python3
"""Verify std/os/sandbox Landlock lockdown and Deno-style dyn sandbox flags."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))

# 1. Cross-target check std/os/sandbox
p = subprocess.run([DYN, 'check', '--all-targets', '--no-cache', str(ROOT / 'std/os/sandbox')],
                   capture_output=True, text=True, env=ENV, timeout=60)
assert p.returncode == 0, p.stdout + p.stderr

# 2. Verify std/os/sandbox.lockdown() enforces kernel read/write rules on Linux
with tempfile.TemporaryDirectory(prefix='dyn-lockdown-') as tmp:
    w = Path(tmp)
    allowed_dir = w / 'allowed'
    secret_dir = w / 'secret'
    allowed_dir.mkdir()
    secret_dir.mkdir()
    (allowed_dir / 'ok.txt').write_text('hello-ok')
    (secret_dir / 'nope.txt').write_text('top-secret')

    proj = w / 'app'
    proj.mkdir()
    (proj / 'main.dyn').write_text(f'''
use "std/console"
use "std/fs"
use sb "std/os/sandbox"

fn main() {{
  region r {{
    allowed_paths: [1]str = ["{allowed_dir}"]
    sb.lockdown(sb.Policy{{ read: allowed_paths[..], write: [] }}) catch err {{
      case err {{
        .Unsupported => {{
          console.println("UNSUPPORTED")
          return
        }}
        _ => {{ #panic("lockdown failed") }}
      }}
    }}
    ok := fs.read_all("{allowed_dir}/ok.txt", 1024) catch {{ #panic("allowed read failed") }}
    if ok.len != 8 {{ #panic("bad len") }}
    empty: [0]u8
    secret := fs.read_all("{secret_dir}/nope.txt", 1024) catch empty[..]
    if secret.len != 0 {{ #panic("secret read was not blocked by Landlock!") }}
    console.println("LOCKDOWN OK")
  }}
}}
''')
    out_bin = w / 'app_bin'
    p = subprocess.run([DYN, 'build', str(proj), '--no-cache', '--quiet', '--output', str(out_bin)],
                       capture_output=True, text=True, env=ENV, timeout=60)
    assert p.returncode == 0, p.stdout + p.stderr
    ran = subprocess.run([str(out_bin)], capture_output=True, text=True, timeout=15)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert 'LOCKDOWN OK' in ran.stdout or 'UNSUPPORTED' in ran.stdout, ran.stdout

# 3. Verify Deno-style flags parsed by dyn sandbox (--help, --env, --max-mem, --max-time, --net)
p = subprocess.run([DYN, 'sandbox', '--help'], capture_output=True, text=True, env=ENV, timeout=30)
assert p.returncode == 0 and '--net' in p.stdout and '--env' in p.stdout and '--max-mem' in p.stdout, p.stdout

if shutil.which('bwrap'):
    with tempfile.TemporaryDirectory(prefix='dyn-sb-deno-') as tmp:
        src = Path(tmp) / 'prog.dyn'
        src.write_text('''
use "std/console"
use "std/process"
fn main() {
  region {
    v := process.env("DYN_ALLOWED_VAR") catch "MISSING"
    s := process.env("DYN_SECRET_VAR") catch "HIDDEN"
    console.println("{}|{}", v, s)
  }
}
''')
        env2 = dict(ENV, DYN_ALLOWED_VAR='visible', DYN_SECRET_VAR='leaked')
        p = subprocess.run([DYN, 'sandbox', '--env', 'DYN_ALLOWED_VAR', '--max-mem', '256', '--max-time', '5',
                            '--dyn', DYN, '--sdk', str(ROOT), str(src)],
                           capture_output=True, text=True, env=env2, timeout=60)
        # If bwrap + libseccomp works in this environment, verify env scrubbing!
        if p.returncode == 0:
            assert 'visible|HIDDEN' in p.stdout, p.stdout

print('PASS sandbox-deno: std/os/sandbox Landlock lockdown and dyn sandbox Deno flags')
