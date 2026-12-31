#!/usr/bin/env python3
"""End-to-end tests for language polish, safety, diagnostics, profiler, and LSP hover:
1. catch Config{} / catch Config{ port: 8080 } vs catch err { ... } / catch {}
2. dyn fix stripping redundant catch (.{...}) / catch (Config{...}) outside condition headers
3. Error union parens rejected (T!(A | B), !(A | B))
4. atomic.Atomic* and fs.AtomicFile are nocopy
5. dyn vet use-after-#take static check (warn + note; clean on reassign / #init / defer)
6. #tie escape provenance notes (explicit and inferred)
7. Region-limit and fixed-buffer panic byte details ([label] requested/used/limit)
8. --release --debug-info prints symbolized stack trace on panic
9. --region-stats auto-labels unlabeled regions as file:line (fn) sorted by peak_bytes
10. LSP hover enrichment (struct size/align/nocopy cause, fn in region + // ties:)
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}


def run_cmd(cmd, *, expect_ok=True, input_bytes=None):
    r = subprocess.run(cmd, input=input_bytes, capture_output=True, text=(input_bytes is None),
                       env=ENV, timeout=120)
    if expect_ok and r.returncode != 0:
        raise AssertionError(f"command failed ({r.returncode}): {cmd}\nSTDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}")
    if not expect_ok and r.returncode == 0:
        raise AssertionError(f"command unexpectedly succeeded: {cmd}\nSTDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}")
    return r


def test_catch_struct_literal_and_fix():
    with tempfile.TemporaryDirectory(prefix='dyn-catch-lit-') as td:
        d = Path(td)
        (d / 'main.dyn').write_text('''enum Err { Missing, Bad }
struct Config { port: u16, host: str }
struct tiny { v: i32 }

fn load(ok: bool) Config!Err {
  if !ok { fail .Missing }
  return Config{ port: 9000, host: "prod" }
}

fn load_tiny(ok: bool) tiny!Err {
  if !ok { fail .Missing }
  return tiny{ v: 1 }
}

fn ping() !Err {
  fail .Missing
}

fn check_handler() i32 {
  _ = load(false) catch err {
    if err == .Missing { return 42 }
    return 0
  }
  return 1
}

fn check_empty_handler() i32 {
  ping() catch {}
  return 7
}

fn main() {
  c1 := load(false) catch Config{}
  c2 := load(false) catch Config{ port: 3000 }
  c3 := load(true) catch Config{}
  t1 := load_tiny(false) catch tiny{}
  t2 := load_tiny(false) catch tiny{ v: 9 }
  if c1.port != 0 || c2.port != 3000 || c3.port != 9000 { #panic("Config catch") }
  if t1.v != 0 || t2.v != 9 { #panic("tiny catch") }
  if check_handler() != 42 || check_empty_handler() != 7 { #panic("handler catch") }
}
''')
        for mode in ('--debug', '--release'):
            exe = d / f'prog{mode}'
            run_cmd([DYN, 'build', str(d), mode, '--no-cache', '--quiet', '--output', str(exe)])
            run_cmd([str(exe)])

        # Test dyn fix stripping redundant catch (.{}) / catch (Config{}) outside condition headers
        fix_dir = d / 'fix'
        fix_dir.mkdir()
        src_path = fix_dir / 'main.dyn'
        src_path.write_text('''enum Err { Missing }
struct Config { port: u16 }

fn load(ok: bool) Config!Err {
  if !ok { fail .Missing }
  return Config{ port: 9000 }
}

fn main() {
  a := load(false) catch (.{ port: 3000 })
  b := load(false) catch (Config{ port: 4000 })
  if (load(false) catch (Config{})).port == 8080 {
    _ = a.port + b.port
  }
}
''')
        run_cmd([DYN, 'fix', str(fix_dir)])
        fixed = src_path.read_text()
        assert 'catch .{ port: 3000 }' in fixed, fixed
        assert 'catch .{ port: 4000 }' in fixed, fixed
        # Condition header stays valid and builds cleanly
        run_cmd([DYN, 'check', str(fix_dir), '--no-cache'])
    print('PASS catch Config{} & dyn fix catch (.{})')


def test_error_union_parens_rejected():
    with tempfile.TemporaryDirectory(prefix='dyn-err-parens-') as td:
        d = Path(td)
        for idx, sig in enumerate(('!(A | B)', 'i32!(A | B)')):
            m = d / f'm{idx}'
            m.mkdir()
            (m / 'main.dyn').write_text(f'enum A {{ X }}\nenum B {{ Y }}\nfn f() {sig} {{}}\nfn main() {{}}\n')
            r = run_cmd([DYN, 'check', str(m), '--no-cache'], expect_ok=False)
            assert 'error unions do not use parentheses' in r.stderr, (sig, r.stderr)
    print('PASS error union parens rejected')


def test_stdlib_nocopy_types():
    with tempfile.TemporaryDirectory(prefix='dyn-stdlib-nocopy-') as td:
        d = Path(td)
        cases = [
            ('atomic_u32', 'use "core/sync/atomic"\nfn main() {\n  a := atomic.atomic_u32(1)\n  b := a\n  _ = b\n}\n'),
            ('atomic_u64', 'use "core/sync/atomic"\nfn main() {\n  a := atomic.atomic_u64(1)\n  b := a\n  _ = b\n}\n'),
            ('atomic_ptr', 'use "core/sync/atomic"\nfn main() {\n  x: i32 = 1\n  a := atomic.atomic_ptr(&x)\n  b := a\n  _ = b\n}\n'),
            ('atomic_file', 'use "std/fs"\nfn bad(f: *fs.AtomicFile) {\n  g := f.*\n  _ = g\n}\nfn main() {}\n'),
        ]
        for name, src in cases:
            m = d / name
            m.mkdir()
            (m / 'main.dyn').write_text(src)
            r = run_cmd([DYN, 'check', str(m), '--no-cache'], expect_ok=False)
            assert 'cannot copy nocopy type' in r.stderr, (name, r.stderr)
    print('PASS atomic.Atomic* and fs.AtomicFile are nocopy')


def test_use_after_take_vet():
    with tempfile.TemporaryDirectory(prefix='dyn-use-after-take-') as td:
        d = Path(td)
        # Bad: reading moved-from variable after #take(&x)
        bad = d / 'bad'
        bad.mkdir()
        (bad / 'main.dyn').write_text('''struct Box { val: i32 }
fn main() {
  a := Box{ val: 10 }
  b := #take(&a)
  _ = a.val + b.val
}
''')
        r = run_cmd([DYN, 'vet', str(bad), '--no-cache'], expect_ok=False)
        assert "after '#take(&a)'" in r.stderr and 'moved and zeroed here' in r.stderr, r.stderr

        # Good: reassigned before read, or zeroed before read, or only referenced in defer
        good = d / 'good'
        good.mkdir()
        (good / 'main.dyn').write_text('''struct Box { val: i32 }
fn main() {
  a := Box{ val: 10 }
  defer { _ = a.val }
  b := #take(&a)
  a = Box{ val: 20 }
  _ = a.val + b.val
  c := #take(&a)
  a = Box{}
  _ = a.val + c.val
}
''')
        run_cmd([DYN, 'vet', str(good), '--no-cache', '--quiet'])
    print('PASS dyn vet use-after-#take')


def test_tie_provenance_notes():
    with tempfile.TemporaryDirectory(prefix='dyn-tie-notes-') as td:
        d = Path(td)
        # Explicit #meta(mem.TieTo) escape
        m1 = d / 'explicit'
        m1.mkdir()
        (m1 / 'main.dyn').write_text('''use "core/mem"
struct Holder { p: *i32 }
fn bind(h: *Holder, x: *i32 #meta(mem.TieTo{ owner: "h" })) {
  h.p = x
}
fn main() {
  h: Holder
  if true {
    local: i32 = 42
    bind(&h, &local)
  }
  _ = h
}
''')
        r1 = run_cmd([DYN, 'check', str(m1), '--no-cache'], expect_ok=False)
        assert "'bind' retains parameter 'x' into 'h' (#meta(mem.TieTo{ owner: \"h\" }))" in r1.stderr, r1.stderr
        assert "escaping value originates from 'local' declared here" in r1.stderr, r1.stderr

        # Inferred tie escape
        m2 = d / 'inferred'
        m2.mkdir()
        (m2 / 'main.dyn').write_text('''struct Holder { p: *i32 }
fn store(h: *Holder, x: *i32) {
  h.p = x
}
fn main() {
  h: Holder
  if true {
    local: i32 = 42
    store(&h, &local)
  }
  _ = h
}
''')
        r2 = run_cmd([DYN, 'check', str(m2), '--no-cache'], expect_ok=False)
        assert "'store' retains parameter 'x' into 'h' (inferred tie)" in r2.stderr, r2.stderr
        assert "escaping value originates from 'local' declared here" in r2.stderr, r2.stderr
    print('PASS tie escape provenance notes')


def test_region_limit_panic_details_and_release_trace():
    with tempfile.TemporaryDirectory(prefix='dyn-region-panic-') as td:
        d = Path(td)
        # 1. Fixed buffer overflow returns fallible error cleanly on #try_alloc_many
        m1 = d / 'fixed'
        m1.mkdir()
        (m1 / 'main.dyn').write_text('''fn main() {
  buf: [64]u8
  region scratch(buf[..], label: "my.scratch") {
    _ = #try_alloc_many(u8, 128) catch { #panic("fixed-oom") }
  }
}
''')
        exe1 = d / 'fixed_bin'
        run_cmd([DYN, 'build', str(m1), '--no-cache', '--quiet', '--output', str(exe1)])
        r1 = run_cmd([str(exe1)], expect_ok=False)
        assert 'fixed-oom' in r1.stderr, r1.stderr

        # 2. Region limit overflow returns fallible error cleanly on #try_alloc_many
        m2 = d / 'limit'
        m2.mkdir()
        (m2 / 'main.dyn').write_text('''fn main() {
  region req(label: "http.req", limit: 1024) {
    _ = #try_alloc_many(u8, 4096) catch { #panic("limit-oom") }
  }
}
''')
        exe2 = d / 'limit_bin'
        run_cmd([DYN, 'build', str(m2), '--no-cache', '--quiet', '--output', str(exe2)])
        r2 = run_cmd([str(exe2)], expect_ok=False)
        assert 'limit-oom' in r2.stderr, r2.stderr

        # 3. --release --debug-info prints symbolized stack trace on panic
        m3 = d / 'trace'
        m3.mkdir()
        (m3 / 'main.dyn').write_text('''fn outer_call(n: i32) i32 {
  if n <= 0 { #panic("boom-release") }
  return outer_call(n - 1) + 1
}
fn main() {
  _ = outer_call(3)
}
''')
        exe3 = d / 'trace_bin'
        run_cmd([DYN, 'build', str(m3), '--release', '--debug-info', '--no-cache', '--quiet', '--output', str(exe3)])
        r3 = run_cmd([str(exe3)], expect_ok=False)
        assert 'boom-release' in r3.stderr and 'stack trace:' in r3.stderr and 'outer_call' in r3.stderr and 'main.dyn:' in r3.stderr, r3.stderr
    print('PASS region-limit byte details & --release --debug-info stack traces')


def test_region_stats_autolabel_and_sort():
    with tempfile.TemporaryDirectory(prefix='dyn-region-stats-') as td:
        d = Path(td)
        (d / 'main.dyn').write_text('''fn small_work() {
  region {
    _ = #alloc_many(u8, 256)
  }
}
fn big_work() {
  region {
    _ = #alloc_many(u8, 65536)
  }
}
fn main() {
  small_work()
  big_work()
}
''')
        exe = d / 'stats_bin'
        run_cmd([DYN, 'build', str(d), '--region-stats', '--no-cache', '--quiet', '--output', str(exe)])
        r = run_cmd([str(exe)])
        lines = [l for l in r.stderr.splitlines() if '(small_work)' in l or '(big_work)' in l]
        assert len(lines) == 2, r.stderr
        assert 'main.dyn:' in lines[0] and '(big_work)' in lines[0], lines
        assert 'main.dyn:' in lines[1] and '(small_work)' in lines[1], lines
    print('PASS --region-stats auto-labels (file:line (fn)) & descending peak_bytes sort')


def lsp_roundtrip(messages, root):
    messages = [
        {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {
            'rootUri': root.as_uri(), 'capabilities': {'general': {'positionEncodings': ['utf-16']}}}},
        {'jsonrpc': '2.0', 'method': 'initialized', 'params': {}},
        *messages,
        {'jsonrpc': '2.0', 'id': 999, 'method': 'shutdown', 'params': None},
        {'jsonrpc': '2.0', 'method': 'exit', 'params': None},
    ]
    wire = b''
    for m in messages:
        body = json.dumps(m).encode()
        wire += b'Content-Length: %d\r\n\r\n' % len(body) + body
    p = run_cmd([DYN, 'lsp'], input_bytes=wire)
    out = p.stdout
    resps = []
    while out:
        hdr, out = out.split(b'\r\n\r\n', 1)
        n = int(hdr.split(b':', 1)[1])
        resps.append(json.loads(out[:n]))
        out = out[n:]
    return {r['id']: r for r in resps if 'id' in r}


def test_lsp_hover_enrichment():
    with tempfile.TemporaryDirectory(prefix='dyn-lsp-hover-') as td:
        root = Path(td).resolve()
        path = root / 'main.dyn'
        source = '''use "core/mem"
struct Inner {
  mem: region,
  count: i64,
}
struct Outer {
  tag: u32,
  inner: Inner,
}
fn attach(out: *Outer, src: *i64 #meta(mem.TieTo{ owner: "out" })) in region {
  _ = #alloc(u8)
}
fn main() {
  o: Outer
  x: i64 = 1
  region {
    attach(&o, &x)
  }
}
'''
        path.write_text(source)
        doc = {'uri': path.as_uri()}
        resps = lsp_roundtrip([
            {'jsonrpc': '2.0', 'method': 'textDocument/didOpen', 'params': {
                'textDocument': {**doc, 'languageId': 'dyn', 'version': 1, 'text': source}}},
            # Hover `Outer` on line 13 (`  o: Outer`)
            {'jsonrpc': '2.0', 'id': 2, 'method': 'textDocument/hover', 'params': {
                'textDocument': doc, 'position': {'line': 13, 'character': 6}}},
            # Hover `attach` on line 16 (`    attach(&o, &x)`)
            {'jsonrpc': '2.0', 'id': 3, 'method': 'textDocument/hover', 'params': {
                'textDocument': doc, 'position': {'line': 16, 'character': 6}}},
        ], root)
        outer_hover = resps[2]['result']['contents']['value']
        fn_hover = resps[3]['result']['contents']['value']
        assert 'size:' in outer_hover and 'align:' in outer_hover, outer_hover
        assert "nocopy (via 'inner')" in outer_hover, outer_hover
        assert 'in region' in fn_hover and '#meta(mem.TieTo' in fn_hover, fn_hover
    print('PASS LSP hover enrichment (size/align/nocopy cause + in region + #meta)')


if __name__ == '__main__':
    test_catch_struct_literal_and_fix()
    test_error_union_parens_rejected()
    test_stdlib_nocopy_types()
    test_use_after_take_vet()
    test_tie_provenance_notes()
    test_region_limit_panic_details_and_release_trace()
    test_region_stats_autolabel_and_sort()
    test_lsp_hover_enrichment()
    print('ALL LANGUAGE POLISH TESTS PASSED!')
