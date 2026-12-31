#!/usr/bin/env python3
"""The os group's preview.48 rows end to end: std/net's epoll calls moved to
std/event, std/os/linux's spawn and wait forwards to std/os/unix, and the
removed std/os/wasi/raw. check names the replacement and dyn fix applies the
same-argument moves, leaving a hint for the rest."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))


def run(*arguments):
    return subprocess.run([DYN, *arguments], capture_output=True, text=True, timeout=120, env=ENV)


def project(root, name, text):
    directory = Path(root) / name
    directory.mkdir()
    (directory / 'main.dyn').write_text(text)
    return directory


with tempfile.TemporaryDirectory(prefix='dyn-os-moves-') as temporary:
    # The readiness bits keep their values in std/event and are rewritten;
    # the queue calls take an event.Queue now, so they only get a hint.
    source = ('use "std/net"\nuse "std/console"\n\nfn main() {\n'
              '  queue := net.event_queue() catch { return }\n'
              '  bits := net.EventReadable | net.EventHangup\n'
              '  console.println("{} {}", queue, bits)\n}\n')
    events = project(temporary, 'events', source)
    checked = run('check', str(events))
    assert checked.returncode == 1, checked.stderr
    assert ("'net.event_queue' moved to std/event as event.open: queue := event.open(capacity) "
            "gives an event.Queue; event.close(&queue) ends it") in checked.stderr, checked.stderr
    assert "'net.EventReadable' moved to std/event: write event.Readable" in checked.stderr, checked.stderr
    fixed = run('fix', str(events))
    assert fixed.returncode == 1 and '3 fixes applied' in fixed.stdout, (fixed.stdout, fixed.stderr)
    assert (events / 'main.dyn').read_text() == source.replace('use "std/console"\n', 'use "std/console"\nuse "std/event"\n') \
        .replace('net.EventReadable', 'event.Readable').replace('net.EventHangup', 'event.Hangup')
    removed = project(temporary, 'removed', 'use "std/net"\n\nfn main() {\n  _ = net.EventEdgeTriggered\n}\n')
    assert "'net.EventEdgeTriggered' was removed: std/event is level-triggered" in run('check', str(removed)).stderr

    # std/os/linux's wait and status readers moved to std/os/unix unchanged;
    # close_descriptor returns nothing there, so it is a hint.
    source = ('use os "std/os/linux"\n\nfn main() {\n'
              '  waited := os.wait(-1, true) catch { return }\n'
              '  if os.exited(waited.wait_status) {\n    _ = os.exit_status(waited.wait_status)\n  }\n'
              '  os.close_descriptor(3) catch {}\n}\n')
    linux = project(temporary, 'linux', source)
    fixed = run('fix', '--target', 'x86_64-linux', str(linux))
    assert fixed.returncode == 1 and '4 fixes applied' in fixed.stdout, (fixed.stdout, fixed.stderr)
    assert ("'os.close_descriptor' moved to std/os/unix as unix.close_descriptor: unix.close_descriptor(descriptor) "
            "returns nothing: drop the try or catch") in fixed.stderr, fixed.stderr
    assert (linux / 'main.dyn').read_text() == source.replace('use os "std/os/linux"\n',
                                                              'use os "std/os/linux"\nuse "std/os/unix"\n') \
        .replace('os.wait', 'unix.wait').replace('os.exited', 'unix.exited').replace('os.exit_status', 'unix.exit_status')

    # std/os/wasi/raw is gone: its calls become std/os/wasi's, and the use is
    # deleted once nothing names it.
    source = ('#file(raw)\nuse raw "std/os/wasi/raw"\n\nfn main() {\n  text := "hi\\n"\n  count: usize = 0\n'
              '  _ = raw.write(1, #cast(rawptr, &text[0]), text.len, &count)\n}\n')
    wasi = project(temporary, 'wasi', source)
    checked = run('check', '--target', 'wasm32-wasi', str(wasi))
    assert ("module 'std/os/wasi/raw' was removed: use std/os/wasi: wasi.read_raw and wasi.write_raw take the "
            "same arguments") in checked.stderr, checked.stderr
    assert "'raw.write' moved to std/os/wasi: write wasi.write_raw" in checked.stderr, checked.stderr
    fixed = run('fix', '--target', 'wasm32-wasi', str(wasi))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (wasi / 'main.dyn').read_text() == source.replace('use raw "std/os/wasi/raw"', 'use "std/os/wasi"') \
        .replace('raw.write', 'wasi.write_raw'), (wasi / 'main.dyn').read_text()
    assert run('check', '--target', 'wasm32-wasi', str(wasi)).returncode == 0
print('PASS os moves: std/net epoll calls to std/event, std/os/linux forwards to std/os/unix, std/os/wasi/raw')
