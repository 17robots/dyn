#!/usr/bin/env python3
"""The web API's data-first shape: a route table built with http.get and
friends, http.router recording the first bad route, evented.serve_router
refusing a bad table before it listens, and the optional lookups
query_or/form_or, which return the fallback only when the value is absent."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use "core/bytes"
use "core/io"
use "std/console"
use "heap/mem"
use "std/net/socket"
use "std/net/http"
use "std/net/http/evented"

struct App { hits: u64 }

fn index(response: *http.Response, request: *const http.Request, app: *App) !io.IoErr {
  try http.text(response, 200, "ok")
}

good: [3]http.Route<App> = [http.get("/", index), http.post("/posts/:id", index), http.route("OPTIONS", "/", index)]
bad: [2]http.Route<App> = [http.get("/", index), http.get("posts", index)]

fn check(ok: bool, message: []const u8) {
  if !ok { #panic(message) }
}

fn code(err: io.IoErr) u8 {
  case err {
    .InvalidInput => { return 1 }
    .Capacity => { return 2 }
    .NotFound => { return 3 }
    _ => { return 9 }
  }
}

fn query_err(request: *const http.Request, name: []const u8) u8 {
  storage: [4]u8
  _ = http.query_or(request, name, storage[..], "fallback") catch err { return code(err) }
  return 0
}

fn main() {
  app := App{}
  table := http.router(good[..], &app)
  check(!table.failed && table.routes.len == 3 && good[2].method.len == 7, "good table")
  broken := http.router(bad[..], &app)
  check(broken.failed && broken.failed_route == 1, "bad table")
  arena := mem.arena_alloc(64 * mem.MiB)
  defer mem.arena_release(arena)
  workers: [1]evented.Worker
  evented.serve_router(arena, workers[..], socket.ipv4(127, 0, 0, 1, 0), evented.default_config(), &broken) catch err {
    case err {
      .InvalidInput => {}
      _ => { #panic("serve_router failure") }
    }
  }

  request := http.Request{ query: "a=1&empty=&bad=%zz&long=abcdef", body: "name=dyn+lang" }
  storage: [16]u8
  check(bytes.equal(http.query_or(&request, "a", storage[..], "x") catch "", "1"), "present")
  check(bytes.equal(http.query_or(&request, "missing", storage[..], "x") catch "", "x"), "absent")
  check(bytes.equal(http.query_or(&request, "empty", storage[..], "x") catch "!", ""), "empty value")
  check(query_err(&request, "bad") == 1, "malformed still fails")
  check(query_err(&request, "long") == 2, "too long still fails")
  check(bytes.equal(http.form_or(&request, "name", storage[..], "") catch "", "dyn lang"), "form")
  check(bytes.equal(http.form_or(&request, "none", storage[..], "-") catch "", "-"), "form absent")
  _ = http.query(&request, "missing", storage[..]) catch err {
    check(code(err) == 3, "query NotFound")
    console.println("ok")
    return
  }
  #panic("query found a missing value")
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-route-table-') as temporary:
    work = Path(temporary) / 'routes'
    work.mkdir()
    (work / 'main.dyn').write_text(SOURCE)
    for mode in ('--debug', '--release'):
        ran = subprocess.run([DYN, 'run', '--quiet', mode, str(work)], capture_output=True, text=True, timeout=180)
        assert ran.returncode == 0 and ran.stdout == 'ok\n', (mode, ran.stdout, ran.stderr)
print('PASS http route table: router validation, serve_router refusal, query_or/form_or (debug/release)')
