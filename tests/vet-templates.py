#!/usr/bin/env python3
"""dyn vet checks format templates like Go vet's printf check: a call to a
template function with a literal template. A template function hands its
[]const u8 parameter to fmt.template_piece, or passes it and its ...any or
[]const any values on to a template function, in any module (console.println,
strings.format and a program's own wrappers). Other functions with a string
and ...any, such as exec(db, "INSERT ... (?, ?)", a, b) or log("login", id),
are never checked, and html.print, whose holes are only {}, is not a template
function. dyn check and build accept every template: vet reports, run time
prints markers."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))
MAIN = '''use "std/console"
use "core/html"
use "core/io"
use "heap/mem"
use "heap/strings"
use logs "./logs"

struct Db { rows: i32 }

// Not template functions: SQL placeholders, and a label with values.
fn exec(db: *Db, sql: []const u8, values: ...any) {
  db.rows += #cast(i32, values.len + sql.len)
}

fn log(label: []const u8, values: ...any) {
  console.println("{} {}", label, values.len)
}

// A template function of the program's own: it passes its template and
// values to io, which hands the template to fmt.template_piece.
fn report(template: []const u8, values: ...any) {
  io.println_arguments(console.stdout(), template, values) catch {}
}

// A wrapper of a wrapper.
fn shout(template: []const u8, values: ...any) {
  logs.forward(template, values)
}

fn show<T>(value: T) {
  console.println("{} {}", value)
}

fn main() {
  db := Db{}
  exec(&db, "INSERT INTO t VALUES (?, ?)", 1, 2)
  exec(&db, "{json: 1} {", 1)
  log("login", 7)
  log("{nothing}")
  report("{} and {}", 1)
  logs.note("{:<x10}", 2)
  logs.note("ok {}", 3)
  shout("{} {}", 1, 2, 3)
  arena := mem.arena_alloc(0)
  _ = strings.format(arena, "{x}", 2.5)
  console.println("{:.2}", "text")
  console.println("a { b")
  console.println("x =", 4)
  console.println("{:08}", true)
  console.println("[{:<8}] [{:>6.2}] {x} {{}}", "ok", 1.5, 255)
  show<i32>(1)
  show<f64>(2.0)
  storage: [64]u8
  page := html.writer(storage[..])
  html.print(&page, "<p>{:8}</p>")
}
'''
LOGS = '''use "std/console"
use "core/io"

// Another module's template functions.
pub fn note(template: []const u8, values: ...any) {
  io.println_arguments(console.stdout(), template, values) catch {}
}

pub fn forward(template: []const u8, values: []const any) {
  io.println_arguments(console.stdout(), template, values) catch {}
}
'''

def line_of(text):
    return next(n for n, line in enumerate(MAIN.splitlines(), 1) if text in line)


# (line, text) of every warning: once per call, also in a generic's instances.
EXPECTED = [
    (line_of('report("{} and {}", 1)'), 'format template has 2 holes but the call passes 1 value'),
    (line_of('logs.note("{:<x10}"'), "unknown format spec '{:<x10}'"),
    (line_of('shout("{} {}", 1, 2, 3)'), 'format template has 2 holes but the call passes 3 values'),
    (line_of('"{x}", 2.5'), "format spec '{x}' needs an integer, but the value is f64"),
    (line_of('"{:.2}", "text"'), "format spec '{:.2}' needs an f32 or f64, but the value is []const u8"),
    (line_of('"a { b"'), "lone '{' in format template; write {{ for a brace"),
    (line_of('"x =", 4'), 'format template has 0 holes but the call passes 1 value'),
    (line_of('"{:08}", true'), "format spec '{:08}' needs a number, but the value is bool"),
    (line_of('console.println("{} {}", value)'), 'format template has 2 holes but the call passes 1 value'),
]

with tempfile.TemporaryDirectory(prefix='dyn-vet-templates-') as directory:
    app = Path(directory) / 'app'
    (app / 'logs').mkdir(parents=True)
    (app / 'main.dyn').write_text(MAIN)
    (app / 'logs' / 'logs.dyn').write_text(LOGS)
    checked = subprocess.run([DYN, 'check', str(app)], capture_output=True, text=True, timeout=120, env=ENV)
    assert checked.returncode == 0, checked.stderr
    vetted = subprocess.run([DYN, 'vet', '--diagnostics', 'json', str(app)], capture_output=True, text=True,
                            timeout=120, env=ENV)
    assert vetted.returncode == 1, vetted
    found = []
    for line in vetted.stderr.splitlines():
        item = json.loads(line)
        if item['severity'] == 'warning':
            found.append((item['range']['start']['line'], item['message']))
    assert sorted(found) == sorted(EXPECTED), '\n'.join(map(str, found))
    notes = [json.loads(line)['message'] for line in vetted.stderr.splitlines()]
    assert 'specs: {} {x} {X} {c} {:N} {:<N} {:>N} {:0N} {:.P} {:N.P} {:08x} {:3c}; {{ and }} write a brace' in notes, notes
print('PASS dyn vet: template functions inferred across wrappers and modules; exec, log and html.print not checked')
