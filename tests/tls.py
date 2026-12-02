#!/usr/bin/env python3
"""thread_local diagnostics and cross-target object/linker verification."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

with tempfile.TemporaryDirectory(prefix='dyn-tls-') as temporary:
    tmp = Path(temporary)

    bad_cases = [
        ('thread_local const X: u64 = 1\nfn main() {}\n', 'thread_local applies only to mutable global variables'),
        ('thread_local extern x: u64\nfn main() {}\n', 'thread_local applies only to mutable global variables'),
        ('fn compute() u64 { return 7 }\nthread_local x: u64 = compute()\nfn main() { _ = x }\n', 'compile-time constant'),
    ]
    for idx, (src, expected_msg) in enumerate(bad_cases):
        mod = tmp / f'bad_{idx}'
        mod.mkdir()
        (mod / 'main.dyn').write_text(src)
        res = subprocess.run([DYN, 'check', str(mod)], env=ENV, capture_output=True, text=True, timeout=60)
        assert res.returncode != 0 and expected_msg in res.stderr, (idx, expected_msg, res.stderr)

    cross = tmp / 'cross'
    cross.mkdir()
    (cross / 'main.dyn').write_text(
        'thread_local counter: u64 = 42\n'
        'align(64) thread_local zeroed: [8]u64\n'
        'fn bump(n: u64) u64 {\n'
        '  counter += n\n'
        '  zeroed[0] = counter\n'
        '  p := &counter\n'
        '  return p.* + zeroed[0]\n'
        '}\n'
        'fn main() {\n'
        '  if bump(5) != 94 {\n'
        '    #panic("tls math failed")\n'
        '  }\n'
        '}\n'
    )
    for target in ('x86_64-linux', 'aarch64-linux', 'riscv64-linux', 'x86_64-macos', 'aarch64-macos', 'x86_64-windows', 'aarch64-windows', 'wasm32-wasi'):
        out = tmp / f'tls_{target}.o'
        res = subprocess.run(
            [DYN, 'build', '--no-link', '--target', target, '--output', str(out), str(cross)],
            env=ENV, capture_output=True, text=True, timeout=60,
        )
        assert res.returncode == 0, (target, res.stderr)

    # Full static/PE link verification on Linux + Windows targets!
    for target in ('x86_64-linux', 'aarch64-linux', 'riscv64-linux', 'x86_64-windows', 'aarch64-windows'):
        out = tmp / f'tls_{target}.bin'
        res = subprocess.run(
            [DYN, 'build', '--target', target, '--output', str(out), str(cross)],
            env=ENV, capture_output=True, text=True, timeout=60,
        )
        assert res.returncode == 0, (f'link {target}', res.stderr)

    # Execute the native x86_64-linux linked binary!
    run = subprocess.run([str(tmp / 'tls_x86_64-linux.bin')], capture_output=True, text=True, timeout=60)
    assert run.returncode == 0, ('run x86_64-linux', run.stderr)

    # Also verify Windows IOCP std/event compiles cleanly for both Windows arches.
    win_ev = tmp / 'win_ev'
    win_ev.mkdir()
    (win_ev / 'main.dyn').write_text(
        'use mem "heap/mem"\n'
        'use event "std/event"\n'
        'fn main() {\n'
        '  arena := mem.arena_alloc(65536)\n'
        '  defer mem.arena_release(arena)\n'
        '  q := event.open(arena, 8) catch { return }\n'
        '  defer event.close(&q)\n'
        '}\n'
    )
    for target in ('x86_64-windows', 'aarch64-windows'):
        out = tmp / f'win_ev_{target}.o'
        res = subprocess.run(
            [DYN, 'build', '--no-link', '--target', target, '--output', str(out), str(win_ev)],
            env=ENV, capture_output=True, text=True, timeout=60,
        )
        assert res.returncode == 0, (f'win event {target}', res.stderr)

print('PASS tls: diagnostics, cross-target emission, linking, and execution')
