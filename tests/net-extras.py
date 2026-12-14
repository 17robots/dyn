#!/usr/bin/env python3
"""Unix streams, IPv6 loopback and IPv4 multicast through the public API."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = r'''use net "std/net"
use "std/net/socket"
use io "core/io"
fn check(ok: bool) {
  if !ok { #panic("network extras") }
}
fn invalid(err: io.IoErr) bool {
  case err {
    .InvalidInput => { return true }
    _ => { return false }
  }
}
fn listen_rejected(address: *const socket.UnixAddress) bool {
  listener := net.listen_unix(address, 1) catch err { return invalid(err) }
  net.listener_close(&listener)
  return false
}
fn ready(descriptor: isize, milliseconds: i32) bool {
  events := socket.wait(descriptor, socket.PollReadable, milliseconds) catch { return false }
  return events != 0
}
fn exchange(listener: *net.Listener, connection: *net.Connection) {
  peer := net.listener_accept(listener) catch { #panic("net.listener_accept") }
  _ = net.connection_write(connection, "ping") catch { #panic("net.connection_write") }
  check(ready(peer.descriptor, 1000))
  buffer: [4]u8
  got := net.connection_read(&peer, buffer[..]) catch { #panic("net.connection_read") }
  check(got == 4 && buffer[0] == 112 && buffer[3] == 103)
  net.connection_close(&peer)
  net.connection_close(connection)
  net.listener_close(listener)
}
fn main() {
  check(socket.unix("").length == 0 && socket.unix("bad\x00path").length == 0)
  oversized: [108]u8
  check(socket.unix(#cast(str, oversized[..])).length == 0)
  empty := socket.unix("")
  check(listen_rejected(&empty))
  empty.length = 111
  bind := false
  socket.bind_unix(-1, &empty) catch err { bind = invalid(err) }
  check(bind)
  connect := false
  socket.connect_unix(-1, &empty) catch err { connect = invalid(err) }
  check(connect)
  path := socket.unix("dyn-net-extras.sock")
  listener := net.listen_unix(&path, 4) catch { #panic("net.listen_unix") }
  connection := net.connect_unix(&path) catch { #panic("net.connect_unix") }
  exchange(&listener, &connection)
  loopback: [16]u8
  loopback[15] = 1
  address := socket.ipv6(loopback, 0, 0)
  listener = net.listen_tcp_ipv6(&address, 4) catch { #panic("net.listen_tcp_ipv6") }
  local := socket.Address{}
  socket.local_address(listener.descriptor, &local) catch { #panic("socket.local_address") }
  check(local.length == 28)
  port := (#cast(u16, local.bytes[2]) << 8) | #cast(u16, local.bytes[3])
  address = socket.ipv6(loopback, port, 0)
  connection = net.connect_tcp_ipv6(&address) catch { #panic("net.connect_tcp_ipv6") }
  exchange(&listener, &connection)
  descriptor := socket.open(socket.AddressFamilyIpv4, socket.SocketDatagram, 0) catch { #panic("socket.open") }
  bound := socket.ipv4(0, 0, 0, 0, 0)
  socket.bind_ipv4(descriptor, &bound) catch { #panic("socket.bind_ipv4") }
  socket.local_address(descriptor, &local) catch { #panic("socket.local_address") }
  port = (#cast(u16, local.bytes[2]) << 8) | #cast(u16, local.bytes[3])
  group: [4]u8 = [239, 255, 42, 17]
  interface: [4]u8 = [127, 0, 0, 1]
  bad: [4]u8 = [127, 0, 0, 1]
  not_group := false
  socket.multicast_join_ipv4(descriptor, bad, interface) catch err { not_group = invalid(err) }
  check(not_group)
  socket.multicast_join_ipv4(descriptor, group, interface) catch { #panic("socket.multicast_join_ipv4") }
  socket.multicast_interface_ipv4(descriptor, interface) catch { #panic("socket.multicast_interface_ipv4") }
  socket.multicast_ttl_ipv4(descriptor, 1) catch { #panic("socket.multicast_ttl_ipv4") }
  socket.multicast_loop_ipv4(descriptor, true) catch { #panic("socket.multicast_loop_ipv4") }
  destination := socket.ipv4(239, 255, 42, 17, port)
  _ = socket.send_to(descriptor, "group", 0, destination.bytes[..]) catch { #panic("socket.send_to") }
  check(ready(descriptor, 2000))
  data: [8]u8
  received := socket.receive(descriptor, data[..], 0) catch { #panic("socket.receive") }
  check(received == 5 && data[0] == 103 && data[4] == 112)
  socket.multicast_leave_ipv4(descriptor, group, interface) catch { #panic("socket.multicast_leave_ipv4") }
  socket.multicast_loop_ipv4(descriptor, false) catch { #panic("socket.multicast_loop_ipv4") }
  socket.close(descriptor)
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-net-extras-') as directory:
    work = Path(directory)
    (work / 'main.dyn').write_text(SOURCE)
    for mode in ('--debug', '--release'):
        output = work / 'program'
        subprocess.run([DYN, 'build', str(work), mode, '--no-cache', '--quiet', '--output', str(output)], check=True, timeout=300)
        subprocess.run([str(output)], cwd=work, check=True, timeout=20)
        (work / 'dyn-net-extras.sock').unlink()
    for target in ('aarch64-linux', 'riscv64-linux', 'x86_64-macos', 'aarch64-macos', 'x86_64-windows', 'aarch64-windows'):
        output = work / target
        subprocess.run([DYN, 'build', str(work), '--target', target, '--quiet', '--output', str(output)], check=True, timeout=300)
        emulator = {'aarch64-linux': 'qemu-aarch64', 'riscv64-linux': 'qemu-riscv64'}.get(target)
        if emulator and shutil.which(emulator):
            subprocess.run([emulator, str(output)], cwd=work, check=True, timeout=30)
            (work / 'dyn-net-extras.sock').unlink()
print('PASS net extras: Unix/IPv6 streams, IPv4 multicast, validation; debug/release and cross-builds')
