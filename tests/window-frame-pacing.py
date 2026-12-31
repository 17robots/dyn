#!/usr/bin/env python3
"""Frame pacing: vendor/window/pacing helpers, request_frame/frame_timing on every
facade, the Wayland bridge's frame callbacks and presentation feedback, and a
live run on a private headless gamescope (never the desktop display)."""
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import private_display  # hides the desktop display; see tests/private_display.py

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
NATIVE = ROOT / 'vendor/window/native'

UNIT = r'''#file(raw)
use pacing "vendor/window/pacing"
use x11 "vendor/window/x11"
use io "core/io"
use "std/console"
fn check(ok: bool, message: []const u8) {
  if !ok { #panic(message) }
}
fn unsupported(window: *x11.Window) bool {
  x11.request_frame(window) catch err {
    case err {
      .InvalidInput => { return false }
      .Unsupported => { return true }
      _ => { #panic("x11 request_frame failure kind") }
    }
  }
  #panic("x11 request_frame armed")
}
fn main() {
  idle := pacing.Timing{}
  check(pacing.due(&idle), "no request is due at once")
  waiting := pacing.Timing{ frame: 3, requested: 3, signaled: 2 }
  check(!pacing.due(&waiting), "an outstanding request is not due")
  waiting.signaled = 3
  check(pacing.due(&waiting), "the latest signal makes the frame due")
  waiting.frame = 4
  check(pacing.due(&waiting), "a swap without a request stays due")
  period: i64 = 16666667
  shown: i64 = 5000000000
  grid := pacing.Timing{ shown_ns: shown, refresh_ns: period }
  check(pacing.refresh_near(&grid, shown) == shown, "the shown refresh")
  check(pacing.refresh_near(&grid, shown + 3 * period + 8000000) == shown + 3 * period, "below half a refresh rounds down")
  check(pacing.refresh_near(&grid, shown + 3 * period + 8400000) == shown + 4 * period, "half a refresh rounds up")
  check(pacing.refresh_near(&grid, shown - 2 * period - 1000000) == shown - 2 * period, "earlier refreshes")
  check(pacing.refresh_near(&grid, shown - 2 * period - 9000000) == shown - 3 * period, "earlier refreshes round")
  unknown := pacing.Timing{ shown_ns: shown }
  check(pacing.refresh_near(&unknown, shown + period) == 0, "unknown refresh period")
  check(pacing.refresh_near(&idle, shown) == 0, "nothing shown yet")
  closed := x11.Window{}
  check(!unsupported(&closed), "a closed X11 window is invalid input")
  open := x11.Window{ display: #cast(rawptr, 1), context: #cast(rawptr, 2) }
  check(unsupported(&open), "X11 has no frame signal")
  timing := x11.frame_timing(&open)
  check(timing.support == 0 && timing.frame == 0, "X11 reports no timing")
  console.print("PASS frame helpers\n")
}
'''

PROBE = r'''
#include "wayland.c"
#include <assert.h>
#include <stdio.h>
int main(void) {
  Host h = {0};
  dyn_window_timing t;
  assert(dyn_window_request_frame(NULL) == 0);
  assert(dyn_window_request_frame(&h) == 0 && !h.frame_armed);
  h.surface = (void *)1;
  assert(dyn_window_request_frame(&h) == 1 && h.frame_armed);
  h.timing.frame = 7; h.timing.requested = 7; h.timing.signaled = 6;
  dyn_window_frame_timing(&h, &t);
  assert(t.support == DYN_FRAME_SIGNAL && t.frame == 7 && t.requested == 7 && t.signaled == 6);
  h.presentation = (void *)1;
  dyn_window_frame_timing(&h, &t);
  assert(t.support == (DYN_FRAME_SIGNAL | DYN_FRAME_PRESENTATION));
  assert(sizeof(dyn_window_timing) == 80);
  puts("PASS Wayland frame request state");
}
'''

LIVE = r'''#file(raw)
use window "vendor/window/wayland"
use pacing "vendor/window/pacing"
use time "std/time"
use "std/console"
fn check(ok: bool, message: []const u8) {
  if !ok { #panic(message) }
}
fn swap(host: *window.Window) {
  window.swap(host) catch { #panic("swap") }
}
// Polls until the requested frame is signaled; returns the wait in ns.
fn await_signal(host: *window.Window) i64 {
  started := time.monotonic_ns()
  for {
    window.poll(host) catch { #panic("poll") }
    timing := window.frame_timing(host)
    if pacing.due(&timing) { return time.monotonic_ns() - started }
    check(time.monotonic_ns() - started < 2000000000, "frame signal never arrived")
    window.wait(host, 1000)
  }
  return 0
}
fn main() {
  closed := window.Window{}
  armed := true
  window.request_frame(&closed) catch {
    armed = false
  }
  check(!armed, "closed windows cannot request frames")
  check(window.frame_timing(&closed).support == 0, "closed windows report nothing")
  if !window_available() {
    console.print("PASS closed native window frame pacing\n")
    return
  }
  host := window.Window{}
  window.open(&host, "frame pacing", 160, 120) catch { #panic("open") }
  defer window.close(&host)
  window.make_current(&host) catch { #panic("current") }
  window.set_swap_interval(&host, 0) catch {}
  name := "glClearColor\x00"
  clear_color := #cast(fn(f32, f32, f32, f32), window.gl_proc(&name[0]))
  name2 := "glClear\x00"
  clear := #cast(fn(u32), window.gl_proc(&name2[0]))
  check(clear_color != nil && clear != nil, "GL entry points")
  start := window.frame_timing(&host)
  check((start.support & pacing.Signal) != 0, "Wayland has frame signals")
  check(pacing.due(&start) && start.frame == 0, "nothing requested before the first swap")
  swap(&host)
  plain := window.frame_timing(&host)
  check(plain.frame == 1 && plain.requested == 0 && pacing.due(&plain), "a swap without a request is not paced")
  count := 90
  gaps: [90]i64
  previous_signal: i64 = 0
  previous_sequence: u64 = 0
  skipped := 0
  presented := 0
  slow_wakes := 0
  for i in 0..count {
    window.request_frame(&host) catch { #panic("request_frame") }
    level := #cast(f32, i % 10) / 10.0
    clear_color(level, 0.2, 0.4, 1.0)
    clear(16384)
    swapped := time.monotonic_ns()
    swap(&host)
    pending := window.frame_timing(&host)
    check(pending.requested == pending.frame && pending.requested == #cast(u64, i + 2), "the swap carries the request")
    _ = await_signal(&host)
    timing := window.frame_timing(&host)
    check(timing.signaled == timing.requested && timing.signal_ns >= swapped, "signal follows its swap")
    // poll runs right after wait returns, so the signal is seen promptly.
    if time.monotonic_ns() - timing.signal_ns > 4000000 {
      slow_wakes += 1
    }
    if previous_signal != 0 {
      gaps[i] = timing.signal_ns - previous_signal
    }
    previous_signal = timing.signal_ns
    if timing.presented != 0 {
      // gamescope reports the refresh a frame was latched for just before it.
      check(timing.presented <= timing.frame && timing.shown_ns <= time.monotonic_ns() + 100000000, "shown frames are not far ahead")
      if timing.sequence != previous_sequence && previous_sequence != 0 {
        presented += 1
        if timing.sequence > previous_sequence + 1 {
          skipped += 1
        }
      }
      previous_sequence = timing.sequence
    }
  }
  sorted := gaps
  for i in 0..count {
    for j in i + 1..count {
      if sorted[j] < sorted[i] {
        swap_value := sorted[i]
        sorted[i] = sorted[j]
        sorted[j] = swap_value
      }
    }
  }
  median := sorted[count / 2 + 1]
  final := window.frame_timing(&host)
  check(median > 2000000 && median < 60000000, "signals follow the refresh")
  check(slow_wakes <= count / 10, "wait returns when the signal arrives")
  if (final.support & pacing.Presentation) != 0 {
    check(final.presented > 1 && final.shown_ns > 0, "presentation feedback arrives")
    if final.refresh_ns > 0 {
      check(final.refresh_ns > 2000000 && final.refresh_ns < 100000000, "refresh period")
      check(median * 10 > final.refresh_ns * 8 && median * 10 < final.refresh_ns * 12, "one signal per refresh")
      near := pacing.refresh_near(&final, final.shown_ns + 2 * final.refresh_ns + 1000)
      check(near == final.shown_ns + 2 * final.refresh_ns, "refresh grid")
    }
    console.println("PASS live presentation feedback: {} refreshes, {} skipped, refresh {} us", presented, skipped, final.refresh_ns / 1000)
  }
  // The latest signal leaves nothing outstanding; an unrequested swap stays due.
  swap(&host)
  after := window.frame_timing(&host)
  check(pacing.due(&after), "unrequested swap after signals")
  console.println("PASS live Wayland frame signals: median interval {} us", median / 1000)
}
'''


def run(command, **kwargs):
    return subprocess.run(command, check=True, **kwargs)


def build(directory, source, output, flags, env=None):
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'main.dyn').write_text(source)
    run([DYN, 'build', str(directory), *flags, '--quiet', '--output', str(output)], env=env, timeout=180)


with tempfile.TemporaryDirectory(prefix='dyn-frame-pacing-') as temporary:
    work = Path(temporary)
    for flags in (['--debug'], ['--release'], ['--release', '--opt-level', '3']):
        build(work / 'unit', UNIT, work / 'unit-test', flags)
        run([str(work / 'unit-test')], timeout=30)
    for target in ('x86_64-windows', 'aarch64-macos', 'aarch64-linux'):
        build(work / 'cross', 'use window "vendor/window"\nfn main() {\n  host := window.Window{}\n  window.request_frame(&host) catch {}\n  _ = window.frame_timing(&host)\n}\n',
              work / ('cross-' + target), ['--release', '--target', target, '--emit-object', '--no-link'])
    if shutil.which('zig'):
        for target in ('x86_64-windows-gnu', 'aarch64-windows-gnu'):
            run(['zig', 'cc', '-target', target, '-std=c11', '-Wall', '-Wextra', '-Werror', '-c', str(NATIVE / 'win32.c'), '-o', str(work / (target + '.o'))], timeout=120)
    else:
        print('SKIP Windows frame pacing cross-build: zig unavailable')
    wayland = (sys.platform.startswith('linux') and shutil.which('pkg-config') and shutil.which('wayland-scanner') and
               subprocess.run(['pkg-config', '--exists', 'wayland-client', 'wayland-egl', 'wayland-cursor', 'xkbcommon', 'egl', 'wayland-protocols']).returncode == 0)
    if not wayland:
        print('SKIP Wayland frame pacing: Wayland/EGL development packages unavailable')
        print('PASS frame pacing helpers and X11 unsupported path')
        raise SystemExit(0)
    library = work / 'lib' / 'libdyn_window.so'
    run([sys.executable, str(NATIVE / 'build.py'), '--output', str(library)], stdout=subprocess.DEVNULL)
    generated = library.parent
    (work / 'probe.c').write_text(PROBE)
    flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags', '--libs', 'wayland-client', 'wayland-egl', 'wayland-cursor', 'xkbcommon', 'egl'], text=True))
    cc = shlex.split(os.environ.get('CC', 'cc'))
    run([*cc, '-std=c11', '-D_GNU_SOURCE', '-Wall', '-Wextra', '-Werror', '-I' + str(NATIVE), '-I' + str(generated), str(work / 'probe.c'),
         *(str(generated / name) for name in ('xdg-shell-protocol.c', 'text-input-unstable-v3-protocol.c', 'presentation-time-protocol.c')),
         *flags, '-o', str(work / 'probe')], timeout=120)
    run([str(work / 'probe')], timeout=30)
    env = dict(os.environ, DYN_LIBRARY_PATH=str(generated), LD_LIBRARY_PATH=str(generated))
    closed = LIVE.replace('fn main() {', 'fn window_available() bool {\n  return false\n}\nfn main() {', 1)
    build(work / 'closed', closed, work / 'closed-test', ['--release'], env)
    run([str(work / 'closed-test')], env=env, timeout=30)
    live = LIVE.replace('fn main() {', 'fn window_available() bool {\n  return true\n}\nfn main() {', 1)
    for flags in (['--debug'], ['--release']):
        build(work / 'live', live, work / 'live-test', flags, env)
        if os.environ.get('DYN_TEST_DISPLAY') == 'private' and os.environ.get('WAYLAND_DISPLAY'):
            run([str(work / 'live-test')], env=env, timeout=60)
        elif shutil.which('gamescope'):
            # A private headless compositor: the child refuses any other display.
            result = work / 'live-result'
            guard = 'unset DISPLAY; case "$WAYLAND_DISPLAY" in gamescope-*) "$0" > "$1" 2>&1; echo "exit $?" >> "$1";; *) echo "not private" > "$1";; esac'
            private = {name: value for name, value in env.items() if name not in private_display.VARIABLES}
            subprocess.run(['gamescope', '--backend', 'headless', '-W', '320', '-H', '240', '-r', '60', '--expose-wayland', '--',
                            'sh', '-c', guard, str(work / 'live-test'), str(result)], env=private, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=90)
            output = result.read_text() if result.exists() else 'no result'
            if not output.rstrip().endswith('exit 0'):
                raise SystemExit('live frame pacing failed:\n' + output)
            print(output.replace('exit 0', '').strip())
        else:
            print('SKIP live Wayland frame pacing: no private display (install gamescope or set DYN_TEST_DISPLAY=private)')
            break
print('PASS frame pacing: helpers, X11 unsupported, Wayland request state, native ABI, live signals and presentation (debug/O2/O3; Windows/macOS objects)')
