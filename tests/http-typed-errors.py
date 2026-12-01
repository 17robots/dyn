#!/usr/bin/env python3
"""Typed HTTP state and HTML markup are checked at compile time: a handler for
another state type, a route for another router, and plain bytes passed as
markup are compile errors; the correct program checks cleanly."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())
PRELUDE = '''use "core/html"
use "core/io"
use "std/net/http"

struct App { count: i32 }
struct Other { name: i32 }

fn for_app(response: *http.Response, request: *const http.Request, app: *App) !io.IoErr {
}

fn for_other(response: *http.Response, request: *const http.Request, other: *Other) !io.IoErr {
}

'''
CASES = {
    'good': ('''fn main() {
  app := App{}
  routes: [1]http.Route<App> = [http.get("/", for_app)]
  router := http.router(routes[..], &app)
  if router.failed { #panic("bad route") }
  page_storage: [64]u8
  page := html.writer(page_storage[..])
  html.markup(&page, html.trusted("<p>"))
  html.text(&page, "<script>")
}
''', None),
    'typed handler': ('''fn main() {
  app := App{}
  routes: [1]http.Route<App> = [http.get("/", for_app)]
  _ = http.router(routes[..], &app)
  other: [1]http.Route<Other> = [http.get("/", for_app)]
  _ = other
}
''', 'error'),
    'route handler': ('''fn main() {
  app := App{}
  routes: [1]http.Route<App> = [http.get("/", for_other)]
  _ = http.router(routes[..], &app)
}
''', 'error'),
    'raw markup': ('''fn main() {
  page_storage: [64]u8
  page := html.writer(page_storage[..])
  html.markup(&page, "<p>")
}
''', 'error'),
}
with tempfile.TemporaryDirectory(prefix='dyn-http-typed-') as temporary:
    for name, (body, expected) in CASES.items():
        work = Path(temporary) / name.replace(' ', '-')
        work.mkdir()
        (work / 'main.dyn').write_text(PRELUDE + body)
        result = subprocess.run([DYN, 'check', str(work)], capture_output=True, text=True, timeout=60)
        if expected is None:
            assert result.returncode == 0, (name, result.stderr)
        else:
            errors = [line for line in result.stderr.splitlines() if ': error:' in line]
            assert result.returncode != 0 and errors, (name, result.stderr)
            assert expected in errors[0] and 'main.dyn' in errors[0], (name, result.stderr)
print('PASS typed HTTP state and HTML markup: mismatches are compile errors')
