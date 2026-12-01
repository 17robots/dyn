#!/usr/bin/env python3
"""evented.serve answers requests, then stops cleanly on SIGTERM and SIGINT;
Config.access_log writes one line per request, and Config.slow_handler_microseconds
warns about a slow handler.

Each server gets a port the kernel picked for this run, not a fixed one:
evented.serve listens with SO_REUSEPORT, so two suites on one fixed port
would share connections and see each other's requests. On Linux the test
keeps a bound (not listening) SO_REUSEPORT socket on the port while the
server runs, so no other bind(0) is handed the same port."""
import re
import http.client
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import private_display  # hides the desktop display; see tests/private_display.py

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
# Generous under a loaded machine; a server that never comes up still fails.
STARTUP_SECONDS = 60


def reserve_port(shared):
    """A loopback port nothing else holds. shared keeps the socket bound with
    SO_REUSEPORT so a same-user SO_REUSEPORT listener can join it; otherwise
    the socket is closed and only the kernel's choice is kept."""
    holder = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    if shared:
        holder.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
    holder.bind(('127.0.0.1', 0))
    port = holder.getsockname()[1]
    if not shared:
        holder.close()
        holder = None
    return holder, port


def first_reply(port, server, path='/'):
    """Connects until the server answers; fails at once if it exits."""
    deadline = time.monotonic() + STARTUP_SECONDS
    while True:
        try:
            client = http.client.HTTPConnection('127.0.0.1', port, timeout=30)
            client.request('GET', path)
            return client, client.getresponse()
        except (ConnectionRefusedError, ConnectionResetError):
            client.close()
            if server.poll() is not None:
                raise AssertionError(f'server exited {server.returncode} before answering')
            if time.monotonic() > deadline:
                raise AssertionError(f'no answer on port {port} after {STARTUP_SECONDS}s')
            time.sleep(0.05)


if sys.platform != 'linux':
    print('SKIP evented.serve test requires Linux')
    raise SystemExit(0)
with tempfile.TemporaryDirectory(prefix='dyn-http-serve-') as temporary:
    program = Path(temporary) / 'serve'
    subprocess.run([DYN, 'build', str(ROOT / 'tests/http-serve'), '--quiet', '--no-cache', '--output', str(program)],
                   check=True, timeout=180)
    for sent in (signal.SIGTERM, signal.SIGINT):
        holder, port = reserve_port(True)
        server = subprocess.Popen([str(program), str(port)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            client, reply = first_reply(port, server)
            assert (reply.status, reply.read()) == (200, b'hello\n')
            client.request('GET', '/slow')
            reply = client.getresponse()
            assert (reply.status, reply.read()) == (200, b'hello\n')
            client.close()
            server.send_signal(sent)
            assert server.wait(timeout=60) == 0
            assert server.stdout.read() == 'stopped 2\n'
            logged = server.stderr.read()
            assert re.fullmatch(r'info: request client=127\.0\.0\.1 method=GET path=/ status=200 us=\d+\n'
                                r'warning: slow handler method=GET path=/slow us=\d+\n'
                                r'info: request client=127\.0\.0\.1 method=GET path=/slow status=200 us=\d+\n', logged), logged
        finally:
            if server.poll() is None:
                server.kill()
                server.wait()
            holder.close()

# Without load-balancing SO_REUSEPORT (macOS, Windows) serve shares one
# listener across workers. Both targets build; the Windows one runs under wine.
PORTABLE = '''use "core/parse"
use "core/io"
use "heap/mem"
use "std/net/socket"
use "std/net/http"
use "std/net/http/evented"
use "std/process"

struct Site {}
site: Site

fn hello(response: *http.Response, request: *const http.Request, state: *Site) !io.IoErr {
  try http.text(response, 200, "hello\\n")
}

fn main() i32 {
  config := evented.default_config()
  config.connections_per_worker = 16
  arena := mem.arena_alloc(evented.storage_size(config, 2) + mem.MiB)
  defer mem.arena_release(arena)
  arguments := process.arguments(arena) catch { return 1 }
  if arguments.len != 2 { return 2 }
  port := parse.value<u16>(arguments[1]) catch { return 2 }
  workers: [2]evented.Worker
  evented.serve(arena, workers[..], socket.ipv4(127, 0, 0, 1, port), config, hello, &site) catch { return 1 }
  return 0
}
'''
ran = ''
with tempfile.TemporaryDirectory(prefix='dyn-http-serve-portable-') as temporary:
    work = Path(temporary)
    (work / 'main.dyn').write_text(PORTABLE)
    for target in ('aarch64-macos', 'x86_64-windows'):
        subprocess.run([DYN, 'build', str(work), '--target', target, '--quiet', '--no-cache',
                        '--output', str(work / target)], check=True, timeout=180)
    wine = shutil.which('wine')
    if wine:
        # Wine's Windows sockets do not join a Linux SO_REUSEPORT holder.
        _, port = reserve_port(False)
        server = subprocess.Popen([wine, str(work / 'x86_64-windows'), str(port)], stdout=subprocess.DEVNULL,
                                  stderr=subprocess.DEVNULL, start_new_session=True)
        try:
            _, reply = first_reply(port, server)
            assert (reply.status, reply.read()) == (200, b'hello\n')
            assert server.poll() is None, server.returncode
            ran = ', Windows serve under wine'
        finally:
            os.killpg(server.pid, signal.SIGKILL)
            server.wait()
print('PASS evented.serve: answers, logs, stops on SIGTERM and SIGINT; builds for macOS/Windows' + ran)
