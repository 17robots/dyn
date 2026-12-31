#!/usr/bin/env python3
"""Tests for metaprogramming diagnostics, expansion tracebacks, and LSP support."""
import json
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT.parent / 'build/dyn-release')).resolve())


def check_dyn(source: str):
    with tempfile.TemporaryDirectory(prefix='dyn-mpdiag-') as td:
        p = Path(td) / 'main.dyn'
        p.write_text(source, encoding='utf-8')
        return subprocess.run(
            [DYN, 'check', '--no-cache', str(p)],
            capture_output=True, text=True, timeout=30,
        )


def lsp_exchange(root: Path, messages: list[dict]) -> list[dict]:
    payload = b''
    for msg in messages:
        body = json.dumps(msg).encode('utf-8')
        payload += f'Content-Length: {len(body)}\r\n\r\n'.encode('ascii') + body
    proc = subprocess.run(
        [DYN, 'lsp'],
        input=payload,
        capture_output=True,
        cwd=str(root),
        timeout=30,
    )
    assert proc.returncode == 0, proc.stderr.decode('utf-8', 'replace')
    out = proc.stdout
    res = []
    i = 0
    while i < len(out):
        hdr_end = out.find(b'\r\n\r\n', i)
        if hdr_end < 0:
            break
        hdr = out[i:hdr_end].decode('ascii')
        cl = 0
        for line in hdr.split('\r\n'):
            if line.lower().startswith('content-length:'):
                cl = int(line.split(':', 1)[1].strip())
        body_start = hdr_end + 4
        res.append(json.loads(out[body_start:body_start + cl].decode('utf-8')))
        i = body_start + cl
    return res


class MetaprogrammingDiagLspTests(unittest.TestCase):
    def test_comptime_for_field_traceback_and_member_span(self):
        src = '''struct Player {
  hp: i32,
  name: str,
}

fn sum_ints<T: struct>(v: T) i32 {
  total: i32 = 0
  #for f in #typeof(T).fields {
    total += #field(v, f)
  }
  return total
}

fn main() {
  p := Player{ hp: 10, name: "hero" }
  _ = sum_ints(p)
}
'''
        r = check_dyn(src)
        self.assertNotEqual(r.returncode, 0)
        # Error should point to line 9 (`total += #field(v, f)`), NOT line 3 (`name: str`).
        self.assertIn(':9:', r.stderr, r.stderr)
        # Expansion note should name the exact failing field and iteration.
        self.assertIn('while expanding #for: field Player.name (str), iteration 2 of 2', r.stderr, r.stderr)

    def test_comptime_case_arm_traceback(self):
        src = '''enum Event {
  Click(i32),
  Text(str),
}

fn as_int(e: Event) i32 {
  #case e {
    _(p) => return p
  }
}

fn main() {
  _ = as_int(Event.Click(1))
}
'''
        r = check_dyn(src)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('while expanding #case arm Event.Text', r.stderr, r.stderr)

    def test_unknown_meta_type_is_not_silent(self):
        src = '''struct Item { x: i32 }

fn main() {
  #if #has_meta(Item, DoesNotExist) {
    _ = 1
  }
}
'''
        r = check_dyn(src)
        self.assertNotEqual(r.returncode, 0, 'unknown MetaType in #meta must fail, not silently evaluate false')
        self.assertIn("unknown metadata type 'DoesNotExist' in #has_meta", r.stderr, r.stderr)

    def test_case_type_names_missing_and_unmatched(self):
        src_unmatched = '''fn tag<T>(x: T) i32 {
  _ = x
  #case T {
    i32 => return 1
  }
}
fn main() { _ = tag(#cast(f64, 1.0)) }
'''
        r1 = check_dyn(src_unmatched)
        self.assertNotEqual(r1.returncode, 0)
        self.assertIn("does not match type 'f64'", r1.stderr, r1.stderr)

        src_nonex = '''fn tag<T: i32 | f64>(x: T) i32 {
  _ = x
  #case T {
    i32 => return 1
  }
}
fn main() { _ = tag(#cast(i32, 1)) }
'''
        r2 = check_dyn(src_nonex)
        self.assertNotEqual(r2.returncode, 0)
        self.assertIn("missing 'f64'", r2.stderr, r2.stderr)

    def test_send_constraint_names_field_and_lazy_generic_struct_checked(self):
        src_send = '''use "std/sync_check"

struct NotSend {
  p: *i32
}

fn ship<T #meta(sync_check.Send)>(v: T) { _ = v }

fn main() {
  x: i32 = 1
  ship(NotSend{ p: &x })
}
'''
        r = check_dyn(src_send)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("type 'NotSend' is not Send: field 'p' (*i32)", r.stderr, r.stderr)
        self.assertIn('generic constraint declared here', r.stderr, r.stderr)

        src_lazy = '''struct OnlyStruct<T: struct> {
  val: T
}

fn wrap<U>(x: U) OnlyStruct<U> {
  return OnlyStruct<U>{ val: x }
}

fn main() {
  _ = wrap(#cast(i32, 7))
}
'''
        r2 = check_dyn(src_lazy)
        self.assertNotEqual(r2.returncode, 0, 'lazily instantiated OnlyStruct<i32> must fail struct constraint')
        self.assertIn("does not satisfy generic constraint 'struct'", r2.stderr, r2.stderr)

    def test_lsp_comptime_completion_hover_and_note_severity(self):
        with tempfile.TemporaryDirectory(prefix='dyn-mplsp-') as td:
            root = Path(td)
            p = root / 'main.dyn'
            uri = p.as_uri()
            text = '''struct Tag {}
struct Box { x: i32, }

fn f1<T: #has_meta(Tag) | >(v: T) {
  _ = v
}

fn f2<T: struct>(v: T) {
  _ = #typeof(T).
  _ = v
}

fn f3<T: struct>(v: T) {
  #for fld in #typeof(T).fields {
    _ = 
  }
  _ = v
}

fn main() {}
'''
            p.write_text(text, encoding='utf-8')
            msgs = [
                {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize',
                 'params': {'rootUri': root.as_uri(), 'capabilities': {}}},
                {'jsonrpc': '2.0', 'method': 'textDocument/didOpen',
                 'params': {'textDocument': {'uri': uri, 'languageId': 'dyn', 'version': 1, 'text': text}}},
                # Constraint completion after `#has_meta(Tag) | ` (line 3, col 26)
                {'jsonrpc': '2.0', 'id': 2, 'method': 'textDocument/completion',
                 'params': {'textDocument': {'uri': uri}, 'position': {'line': 3, 'character': 26}}},
                # `#typeof(T).` completion (line 8, col 17)
                {'jsonrpc': '2.0', 'id': 3, 'method': 'textDocument/completion',
                 'params': {'textDocument': {'uri': uri}, 'position': {'line': 8, 'character': 17}}},
                # Comptime `#for` binding `fld` inside `#for` body (line 14, col 8)
                {'jsonrpc': '2.0', 'id': 4, 'method': 'textDocument/completion',
                 'params': {'textDocument': {'uri': uri}, 'position': {'line': 14, 'character': 8}}},
                # Hover on `Send` in `<T: Send>` (line 7, col 10)
                {'jsonrpc': '2.0', 'id': 5, 'method': 'textDocument/hover',
                 'params': {'textDocument': {'uri': uri}, 'position': {'line': 7, 'character': 10}}},
                {'jsonrpc': '2.0', 'id': 99, 'method': 'shutdown'},
                {'jsonrpc': '2.0', 'method': 'exit'},
            ]
            res = lsp_exchange(root, msgs)
            by_id = {m['id']: m for m in res if 'id' in m}

            c_labels = {it['label'] for it in by_id[2]['result']}
            self.assertIn('struct', c_labels)
            self.assertIn('enum', c_labels)
            self.assertIn('#has_meta', c_labels)
            self.assertNotIn('Send', c_labels, 'Send moved to pluggable std/sync_check')
            self.assertNotIn('return', c_labels, 'statement keywords should not spam inside <T: ...>')

            ti_labels = {it['label'] for it in by_id[3]['result']}
            self.assertIn('fields', ti_labels)
            self.assertIn('variants', ti_labels)
            self.assertIn('size', ti_labels)

            ct_labels = {it['label'] for it in by_id[4]['result']}
            self.assertIn('fld', ct_labels, f'expected comptime var fld in completions, got {sorted(ct_labels)[:20]}')


if __name__ == '__main__':
    unittest.main()
