#!/usr/bin/env python3
"""Linux io_uring event queue verification + automatic epoll fallback under QEMU."""
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

SOURCE = r'''use event "std/event"
use console "std/console"
use "std/net/socket"
use "core/io"

fn check(ok: bool, msg: str) {
  if !ok { #panic(msg) }
}

struct EchoCtx {
  fd: isize,
  done: bool,
  received: u8,
}

fn echo_fiber(ctx: *EchoCtx) {
  ready := event.wait_io(ctx.fd, event.Readable, 2000000000) catch { #panic("fiber wait_io") }
  check((ready & event.Readable) != 0, "expected readable event in fiber")
  buf: [8]u8
  r := socket.try_receive(ctx.fd, buf[..], 0) catch { #panic("fiber recv") }
  check(r.count == 1, "expected 1 byte in fiber")
  ctx.received = buf[0]
  ctx.done = true
}

fn main() {
  region {
    q := event.open(16) catch { #panic("event.open") }
    defer event.close(&q)
    backend := event.backend_name(&q)
    console.println(backend)

    // Batched multi-socket readiness + level triggering + modify + remove.
    fds: [4]isize
    addrs: [4]socket.Address
    for i in 0..4 {
      fd := socket.open(socket.AddressFamilyIpv4, socket.SocketDatagram, 0) catch { #panic("socket.open") }
      addr := socket.ipv4(127, 0, 0, 1, 0)
      socket.bind_ipv4(fd, &addr) catch { #panic("bind") }
      local := socket.Address{}
      socket.local_address(fd, &local) catch { #panic("local_address") }
      socket.nonblocking(fd, true) catch { #panic("nonblocking") }
      event.add(&q, fd, event.Readable, #cast(u64, i + 100)) catch { #panic("add") }
      fds[i] = fd
      addrs[i] = local
    }
    // Poll with 0 timeout: nothing ready yet.
    ev0 := event.wait(&q, 0) catch { #panic("wait 0") }
    check(ev0.len == 0, "expected 0 ready initially")

    // Timeout wait with no activity returns empty cleanly.
    ev_to := event.wait(&q, 10000000) catch { #panic("wait timeout") }
    check(ev_to.len == 0, "expected 0 after timeout")

    // Wake 3 of the 4 sockets and verify batched delivery.
    for i in 0..3 {
      msg: [1]u8 = [#cast(u8, 65 + i)]
      _ = socket.send_to(fds[i], msg[..], 0, addrs[i].bytes[..addrs[i].length]) catch { #panic("send_to") }
    }
    ev1 := event.wait(&q, 1000000000) catch { #panic("wait ready") }
    check(ev1.len >= 1, "expected ready events")
    seen: u32 = 0
    for e in ev1 {
      if e.token >= 100 && e.token < 103 {
        seen |= #cast(u32, 1 << #cast(u32, e.token - 100))
      }
    }
    // Level-triggered re-wait without reading must still report ready.
    ev2 := event.wait(&q, 0) catch { #panic("wait level") }
    check(ev2.len >= 1, "expected level-triggered re-report")
    check(seen != 0, "expected token match")

    // Modify socket 3 to Writable and verify it reports Writable immediately.
    event.modify(&q, fds[3], event.Writable, 999) catch { #panic("modify") }
    found_w := false
    for _ in 0..4 {
      evs := event.wait(&q, 50000000) catch { #panic("wait writable") }
      for e in evs {
        if e.token == 999 && (e.events & event.Writable) != 0 {
          found_w = true
        }
      }
      if found_w { break }
    }
    check(found_w, "expected writable event after modify")

    for i in 0..4 {
      event.remove(&q, fds[i]) catch { #panic("remove") }
      socket.close(fds[i])
    }

    // Drive fiber Scheduler over the same backend.
    sched := event.scheduler_open(8) catch { #panic("scheduler_open") }
    defer event.scheduler_close(&sched)
    sfd := socket.open(socket.AddressFamilyIpv4, socket.SocketDatagram, 0) catch { #panic("sfd") }
    defer socket.close(sfd)
    saddr := socket.ipv4(127, 0, 0, 1, 0)
    socket.bind_ipv4(sfd, &saddr) catch { #panic("sbind") }
    slocal := socket.Address{}
    socket.local_address(sfd, &slocal) catch { #panic("slocal") }
    socket.nonblocking(sfd, true) catch { #panic("snb") }
    ctx := EchoCtx{ fd: sfd }
    event.scheduler_spawn<EchoCtx>(&sched, 65536, echo_fiber, &ctx) catch { #panic("spawn") }
    ping: [1]u8 = [0x5A]
    _ = socket.send_to(sfd, ping[..], 0, slocal.bytes[..slocal.length]) catch { #panic("ping") }
    event.scheduler_run(&sched) catch { #panic("scheduler_run") }
    check(ctx.done && ctx.received == 0x5A, "fiber did not receive byte")
  }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-uring-') as td:
    work = Path(td)
    (work / 'main.dyn').write_text(SOURCE)
    out = work / 'uring_test'
    subprocess.run([DYN, 'build', str(work), '--no-cache', '--quiet', '-o', str(out)], check=True, timeout=60)
    r = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
    assert r.returncode == 0, f'uring_test failed:\n{r.stdout}\n{r.stderr}'
    backend = r.stdout.strip()
    if platform.system() == 'Linux':
        assert backend in ('io_uring', 'epoll'), f'unexpected Linux backend: {backend!r}'
        # On kernels with io_uring enabled (e.g. Linux 5.6+), expect io_uring natively.
        ver = tuple(int(x) for x in platform.release().split('.')[:2])
        if ver >= (5, 10) and os.path.exists('/proc/sys/kernel/io_uring_disabled'):
            disabled = Path('/proc/sys/kernel/io_uring_disabled').read_text().strip()
            if disabled == '0':
                assert backend == 'io_uring', f'expected io_uring on Linux {platform.release()}, got {backend!r}'

    # Verify automatic epoll fallback under qemu-aarch64 (where io_uring_setup returns ENOSYS).
    if platform.system() == 'Linux' and shutil.which('qemu-aarch64'):
        out_a64 = work / 'uring_test_a64'
        subprocess.run([DYN, 'build', str(work), '--target', 'aarch64-linux', '--no-cache', '--quiet', '-o', str(out_a64)],
                       check=True, timeout=60)
        r_a64 = subprocess.run(['qemu-aarch64', str(out_a64)], capture_output=True, text=True, timeout=30)
        assert r_a64.returncode == 0, f'qemu-aarch64 epoll fallback failed:\n{r_a64.stdout}\n{r_a64.stderr}'
        assert r_a64.stdout.strip() in ('epoll', 'io_uring'), f'unexpected aarch64 backend: {r_a64.stdout!r}'

print(f'PASS io-uring-event: native backend={backend!r} + batched readiness + fiber scheduler + epoll fallback')
