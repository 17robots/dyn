#!/usr/bin/env python3
"""End-to-end tests for smart non-interpreted comptime (#if, #for, #case,
#field, #variant, #meta query, #target expr, guardrails, formatter, LSP,
and removed legacy syntax / redundant SIMD builtin diagnostics)."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))

GOOD_PROGRAM = r'''
use "std/console"

struct Skip {}
struct Range { min, max: i32 }
struct Scale { factor: i32 }

type Health = i32 #meta(Range{ min: 0, max: 100 })

struct Mesh { id: u32 }

struct Player #meta(Scale{ factor: 2 }) {
  id: u32,
  hp: Health #meta(Range{ min: 0, max: 50 }),
  mana: Health,
  score: i32,
  cached_mesh: *Mesh #meta(Skip),
}

enum Color { Red, Green, Blue }

enum Stuff {
  What,
  Thing(i32),
  Here(f32),
}

enum DrawCmd {
  Noop,
  Rect(i32),
  Circle(f32),
}

const WEIGHTS: [4]i32 = [10, 20, 30, 40]

fn format_field_val<T>(v: T) i32 {
  #case T {
    u32 => return #cast(i32, v)
    i32 => return v
    _ => {
      #assert(false, "unsupported field type in serializer")
      return 0
    }
  }
}

// Generic serializer using #for over #typeof(T).fields, #if, short-circuit &&,
// #meta / #metaof on fields (including transparent alias inheritance), and #field.
fn sum_serialized<T: struct>(val: T) i32 {
  total: i32 = 0
  #for f, idx in #typeof(T).fields {
    #if !#has_meta(f, Skip) {
      // Untaken for `cached_mesh: *Mesh`, so format_field_val(*Mesh) is never checked!
      v := format_field_val(#field(val, f))
      #if #has_meta(f, Range) && #metaof(f, Range).max <= 50 {
        // hp has overridden max=50; clamp bonus
        total += v * 10
      } else #if #has_meta(f, Range) {
        // mana inherits Health's Range{0, 100}
        total += v * 2
      } else {
        total += v
      }
      _ = idx
    }
  }
  return total
}

// Generic field copy using lvalue #field(dst, f) = #field(src, f).
fn copy_fields<T: struct>(dst: *T, src: T) {
  #for f in #typeof(T).fields {
    #field(dst, f) = #field(src, f)
  }
}

// Generic enum parser using #for v in #typeof(E).variants and #variant(E, v).
fn parse_enum<E: enum>(name: str) E! {
  #for v in #typeof(E).variants {
    if #cast(str, v.name) == name {
      return #variant(E, v)
    }
  }
  fail
}

// Generic enum inspector using #case with _(p, v) and #if v.type_id != 0.
fn inspect_enum<E: enum>(ev: E) i32 {
  #case ev {
    _(p, v) => {
      tag := #cast(i32, v.value)
      #if v.type_id != 0 {
        case #typeof(p).kind {
          TypeKind.Integer => return tag * 100 + #cast(i32, p)
          TypeKind.Float => return tag * 100 + #cast(i32, p)
          _ => return tag * 100
        }
      } else {
        return tag * 100 + 99
      }
    }
  }
}

fn plain_enum_name<E: enum>(ev: E) str {
  #case ev {
    _(_, v) => return #cast(str, v.name)
  }
}

fn scale_stuff(s: *Stuff) {
  #case s.* {
    .What => {}
    _(*p) => {
      p.* = p.* * 2
    }
  }
}

fn multi_variant_sum(s: Stuff) i32 {
  #case s {
    .What => return 0
    .Thing(p), .Here(p) => return #cast(i32, p) + 1
  }
}

fn test_ranges_and_arrays() i32 {
  acc: i32 = 0
  #for i in 0..4 {
    acc += #cast(i32, i)
  }
  #for j in 1..=3 {
    acc += #cast(i32, j) * 10
  }
  #for k: i32 in -2..2 {
    acc += k
  }
  #for w, idx in WEIGHTS {
    acc += w + #cast(i32, idx)
  }
  #for v in #typeof(Color).variants {
    acc += #cast(i32, #cast(u32, #variant(Color, v)))
  }
  return acc
}

fn test_target_if() i32 {
  #if #target(pointer_bits: 64) {
    return 64
  } else #if #target(pointer_bits: 32) {
    return 32
  } else {
    return 0
  }
}

fn main() {
  m := Mesh{ id: 9 }
  p := Player{ id: 3, hp: 5, mana: 7, score: 11, cached_mesh: &m }
  // 3 (id) + 5*10 (hp) + 7*2 (mana) + 11 (score) = 78
  console.println("ser: {}", sum_serialized(p))
  p2: Player
  copy_fields(&p2, p)
  console.println("copy: {} {} {}", p2.id, p2.hp, p2.score)

  c := parse_enum<Color>("Green") catch Color.Red
  console.println("enum: {} {}", #cast(u32, c), plain_enum_name(c))

  s0: Stuff = .What
  s1: Stuff = .Thing(12)
  s2: Stuff = .Here(7.5)
  console.println("inspect: {} {} {}", inspect_enum(s0), inspect_enum(s1), inspect_enum(s2))
  console.println("multi: {} {} {}", multi_variant_sum(s0), multi_variant_sum(s1), multi_variant_sum(s2))

  scale_stuff(&s1)
  scale_stuff(&s2)
  console.println("scaled: {} {}", inspect_enum(s1), inspect_enum(s2))

  d0: DrawCmd = .Noop
  d1: DrawCmd = .Rect(4)
  d2: DrawCmd = .Circle(3.0)
  console.println("draw: {} {} {}", inspect_enum(d0), inspect_enum(d1), inspect_enum(d2))

  console.println("ranges: {}", test_ranges_and_arrays())
  console.println("target: {}", test_target_if())

  #if #has_meta(Player, Scale) {
    console.println("scale: {}", #metaof(Player, Scale).factor)
  }
}
'''

EXPECTED = (
    'ser: 78\n'
    'copy: 3 5 11\n'
    'enum: 1 Green\n'
    'inspect: 99 112 207\n'
    'multi: 0 13 8\n'
    'scaled: 124 215\n'
    'draw: 99 104 203\n'
    'ranges: 173\n'
    'target: 64\n'
    'scale: 2\n'
)

def run_cmd(args, expect_ok=True):
    r = subprocess.run(args, capture_output=True, text=True, timeout=60, env=ENV)
    if expect_ok and r.returncode != 0:
        raise AssertionError(f'command failed: {args}\nstdout:\n{r.stdout}\nstderr:\n{r.stderr}')
    return r

with tempfile.TemporaryDirectory(prefix='dyn-smart-comptime-') as tmp:
    tmp = Path(tmp)

    # 1. Build and run GOOD_PROGRAM in debug and release + --emit-c check
    good_dir = tmp / 'good'
    good_dir.mkdir()
    (good_dir / 'main.dyn').write_text(GOOD_PROGRAM)
    for mode, flags in (('debug', []), ('release', ['--release'])):
        exe = tmp / f'good-{mode}'
        run_cmd([DYN, 'build', str(good_dir), *flags, '--no-cache', '--quiet', '--output', str(exe)])
        out = run_cmd([str(exe)]).stdout
        assert out == EXPECTED, (mode, out, EXPECTED)

    c_out = tmp / 'good.c'
    run_cmd([DYN, 'build', str(good_dir), '--emit-c', '--no-cache', '--quiet', '--output', str(c_out)])
    assert c_out.exists() and c_out.stat().st_size > 0

    # 2. Formatter check: dyn fmt succeeds cleanly on GOOD_PROGRAM
    fmt_dir = tmp / 'fmt'
    fmt_dir.mkdir()
    (fmt_dir / 'main.dyn').write_text(GOOD_PROGRAM)
    run_cmd([DYN, 'fmt', str(fmt_dir)])
    run_cmd([DYN, 'check', str(fmt_dir)])

    # 3. Negative tests
    negatives = [
        (
            'unit_variant_payload_unguarded',
            'enum Stuff { What, Thing(i32) }\nfn main() {\n  ev: Stuff = .What\n  #case ev {\n    _(p) => { _ = p }\n  }\n}\n',
            'has no payload',
        ),
        (
            'wildcard_binding_without_hash_case',
            'enum Stuff { A(i32), B(f32) }\nfn main() {\n  ev: Stuff = .A(1)\n  case ev {\n    _(p) => { _ = p }\n  }\n}\n',
            '#case',
        ),
        (
            'if_as_expression',
            'fn main() {\n  x := #if true { 1 } else { 2 }\n  _ = x\n}\n',
            'statement, not an expression',
        ),
        (
            'expansion_cap_nested_for',
            'fn main() {\n  s: i32 = 0\n  #for i in 0..200 {\n    #for j in 0..200 {\n      s += 1\n    }\n  }\n  _ = s\n}\n',
            'exceeded 16384 statements',
        ),
        (
            'expansion_cap_empty_for',
            'fn main() {\n  #for _ in 0..100000 {}\n}\n',
            'exceeded 16384 statements',
        ),
        (
            'removed_simd_dot',
            'fn f(a, b: f32x4) f32 { return #simd_dot(a, b) }\nfn main() {}\n',
            '#simd_dot was removed',
        ),
        (
            'removed_simd_gt',
            'fn f(a, b: f32x4) u32x4 { return #simd_gt(a, b) }\nfn main() {}\n',
            '#simd_gt was removed',
        ),
        (
            'removed_simd_ge',
            'fn f(a, b: f32x4) u32x4 { return #simd_ge(a, b) }\nfn main() {}\n',
            '#simd_ge was removed',
        ),
        (
            'removed_simd_shuffle_bytes',
            'fn f(a, b: u8x16) u8x16 { return #simd_shuffle_bytes(a, b) }\nfn main() {}\n',
            '#simd_shuffle_bytes was removed',
        ),
        (
            'replaced_simd_min',
            'fn f(a, b: f32x4) f32x4 { return #simd_min(a, b) }\nfn main() {}\n',
            '#simd_min was replaced by #simd(.min, a, b)',
        ),
        (
            'bad_simd_op',
            'fn f(a, b: f32x4) f32x4 { return #simd(.bogus, a, b) }\nfn main() {}\n',
            "unknown #simd op '.bogus'",
        ),
        (
            'missing_simd_op_tag',
            'fn f(a, b: f32x4) f32x4 { return #simd(a, b) }\nfn main() {}\n',
            '#simd expects an op tag first',
        ),
        (
            'removed_dot_paren_field',
            'struct P { x: i32 }\nfn f(p: P) i32 {\n  #for fld in #typeof(P).fields {\n    return p.(fld)\n  }\n  return 0\n}\nfn main() {}\n',
            "'.(f)' / '.(v)' syntax was removed; use #field(x, f) or #variant(E, v)",
        ),
        (
            'removed_dot_paren_variant',
            'enum C { Red }\nfn f() C {\n  #for v in #typeof(C).variants {\n    return C.(v)\n  }\n  return .Red\n}\nfn main() {}\n',
            "'.(f)' / '.(v)' syntax was removed; use #field(x, f) or #variant(E, v)",
        ),
        (
            'removed_prefix_dot_paren_variant',
            'enum C { Red }\nfn f() C {\n  #for v in #typeof(C).variants {\n    return .(v)\n  }\n  return .Red\n}\nfn main() {}\n',
            "'.(v)' syntax was removed; use #variant(v) or #variant(Enum, v)",
        ),
        (
            'nonconst_typeof_in_for',
            'struct P { x: i32 }\nfn f(p: P) i32 {\n  info := #typeof(P)\n  #for fld in info.fields {\n    return #field(p, fld)\n  }\n  return 0\n}\nfn main() {}\n',
            "declare 'const info := #typeof(...)' to iterate at compile time",
        ),
        (
            'nonconst_typeof_in_case',
            'struct P { x: i32 }\nfn f() i32 {\n  info := #typeof(P)\n  #case info.kind {\n    .Struct => return 1\n    _ => return 0\n  }\n}\nfn main() {}\n',
            "declare 'const info := #typeof(...)' so '#case' evaluates at compile time",
        ),
        (
            'nonconst_typeof_in_if',
            'struct P { x: i32 }\nfn f() i32 {\n  info := #typeof(P)\n  #if info.kind == .Struct {\n    return 1\n  }\n  return 0\n}\nfn main() {}\n',
            "declare 'const info := #typeof(...)' to evaluate at compile time",
        ),
    ]
    for name, src, needle in negatives:
        d = tmp / name
        d.mkdir()
        (d / 'main.dyn').write_text(src)
        r = run_cmd([DYN, 'check', str(d)], expect_ok=False)
        combined = r.stdout + r.stderr
        assert r.returncode != 0, (name, combined)
        assert needle in combined, (name, needle, combined)

    # 4. dyn vet guardrails: >256 expanded statements warning & fixed-constant #if rot warning
    vet_dir = tmp / 'vet'
    vet_dir.mkdir()
    (vet_dir / 'main.dyn').write_text(
        'fn big() i32 {\n'
        '  s: i32 = 0\n'
        '  #for i in 0..20 {\n'
        '    #for j in 0..20 {\n'
        '      s += #cast(i32, i + j)\n'
        '    }\n'
        '  }\n'
        '  return s\n'
        '}\n'
        'fn fixed() i32 {\n'
        '  #if true {\n'
        '    return 1\n'
        '  } else {\n'
        '    return 2\n'
        '  }\n'
        '}\n'
        'fn main() {\n'
        '  _ = big()\n'
        '  _ = fixed()\n'
        '}\n'
    )
    vr = run_cmd([DYN, 'vet', str(vet_dir)], expect_ok=False)
    vout = vr.stdout + vr.stderr
    assert 'threshold 256' in vout, vout
    assert '#if condition does not depend' in vout, vout

    # 4b. dyn vet recommendations & quick-fixes for case vs #case and const #typeof
    vet_case_dir = tmp / 'vet_case'
    vet_case_dir.mkdir()
    (vet_case_dir / 'main.dyn').write_text(
        'enum Status { Ok, Err }\n'
        'struct Item { x: i32 }\n'
        'fn runtime_hash_case(s: Status) i32 {\n'
        '  #case s {\n'
        '    .Ok => return 1\n'
        '    .Err => return 2\n'
        '  }\n'
        '}\n'
        'fn fixed_const_hash_case() i32 {\n'
        '  #case Status.Ok {\n'
        '    .Ok => return 1\n'
        '    .Err => return 2\n'
        '  }\n'
        '}\n'
        'fn runtime_case_on_reflect<T>() i32 {\n'
        '  const info := #typeof(T)\n'
        '  case info.kind {\n'
        '    .Struct => return 1\n'
        '    _ => return 0\n'
        '  }\n'
        '}\n'
        'fn nonconst_typeof() usize {\n'
        '  info := #typeof(Item)\n'
        '  return info.size\n'
        '}\n'
        'fn runtime_any_is_fine(v: any) i32 {\n'
        '  info := #typeof(v)\n'
        '  case info.kind {\n'
        '    .Struct => return 1\n'
        '    _ => return 0\n'
        '  }\n'
        '}\n'
        'fn main() {\n'
        '  _ = runtime_hash_case(.Ok)\n'
        '  _ = fixed_const_hash_case()\n'
        '  _ = runtime_case_on_reflect<Item>()\n'
        '  _ = runtime_case_on_reflect<i32>()\n'
        '  _ = nonconst_typeof()\n'
        '  x: i32 = 1\n'
        '  _ = runtime_any_is_fine(x)\n'
        '}\n'
    )
    vr2 = run_cmd([DYN, 'vet', str(vet_case_dir)], expect_ok=False)
    vout2 = vr2.stdout + vr2.stderr
    assert '#case on a runtime enum has no compile-time expanded arms' in vout2, vout2
    assert "fix: replace '#case' with 'case'" in vout2, vout2
    assert '#case subject does not depend on generics' in vout2, vout2
    assert "suggestion: replace '#case' with 'case'" in vout2, vout2
    assert 'case subject is a compile-time reflection value' in vout2, vout2
    assert "fix: replace 'case' with '#case'" in vout2, vout2
    assert 'local initialized from #typeof(...) is never mutated' in vout2, vout2
    assert "fix: insert 'const ' at 23:3" in vout2, vout2
    assert vout2.count('case subject is a compile-time reflection value') == 1, vout2
    # runtime_any_is_fine must not trigger either reflection vet check
    assert ':27:' not in vout2 and ':28:' not in vout2, vout2

    # `dyn fix --vet` auto-applies certain comptime/reflection vet fixes across passes
    # (including chaining `info := #typeof(T)` -> `const info` -> `#case info.kind`),
    # while leaving suggestion-only `#case Status.Ok` untouched for human review.
    fix_vet_dir = tmp / 'fix_vet_comptime'
    fix_vet_dir.mkdir()
    (fix_vet_dir / 'main.dyn').write_text(
        'enum Status { Ok, Err }\n'
        'struct Item { x: i32 }\n'
        'const ITEM_INFO := #typeof(Item)\n'
        'fn runtime_hash_case(s: Status) i32 {\n'
        '  #case s {\n'
        '    .Ok => return 1\n'
        '    .Err => return 2\n'
        '  }\n'
        '}\n'
        'fn chained_reflect<T>() i32 {\n'
        '  info := #typeof(T)\n'
        '  case info.kind {\n'
        '    .Struct => return 1\n'
        '    _ => return 0\n'
        '  }\n'
        '}\n'
        'fn global_reflect() i32 {\n'
        '  case ITEM_INFO.kind {\n'
        '    .Struct => return 1\n'
        '    _ => return 0\n'
        '  }\n'
        '}\n'
        'fn fixed_const_hash_case() i32 {\n'
        '  #case Status.Ok {\n'
        '    .Ok => return 1\n'
        '    .Err => return 2\n'
        '  }\n'
        '}\n'
        'fn main() {\n'
        '  _ = runtime_hash_case(.Ok)\n'
        '  _ = chained_reflect<Item>()\n'
        '  _ = chained_reflect<i32>()\n'
        '  _ = global_reflect()\n'
        '  _ = fixed_const_hash_case()\n'
        '}\n'
    )
    fv = run_cmd([DYN, 'fix', '--vet', str(fix_vet_dir)], expect_ok=False)
    fv_out = fv.stdout + fv.stderr
    assert '4 fixes applied' in fv.stdout, fv_out
    fixed_src = (fix_vet_dir / 'main.dyn').read_text()
    assert '  case s {' in fixed_src, fixed_src
    assert '  const info := #typeof(T)' in fixed_src, fixed_src
    assert '  #case info.kind {' in fixed_src, fixed_src
    assert '  #case ITEM_INFO.kind {' in fixed_src, fixed_src
    # Suggestion-only `#case Status.Ok` stays untouched and is reported by the final vet pass.
    assert '  #case Status.Ok {' in fixed_src, fixed_src
    assert fv.stderr.count('warning:') == 1 and '#case subject does not depend on generics' in fv.stderr, fv.stderr
    # Second run applies 0 fixes (no ping-pong on ITEM_INFO or info).
    fv2 = run_cmd([DYN, 'fix', '--vet', str(fix_vet_dir)], expect_ok=False)
    assert '0 fixes applied' in fv2.stdout, fv2.stdout

    # Clean version applying all recommendations passes dyn vet with zero findings
    clean_dir = tmp / 'vet_clean'
    clean_dir.mkdir()
    (clean_dir / 'main.dyn').write_text(
        'enum Status { Ok, Err }\n'
        'struct Item { x: i32 }\n'
        'fn runtime_hash_case(s: Status) i32 {\n'
        '  case s {\n'
        '    .Ok => return 1\n'
        '    .Err => return 2\n'
        '  }\n'
        '}\n'
        'fn runtime_case_on_reflect<T>() i32 {\n'
        '  const info := #typeof(T)\n'
        '  #case info.kind {\n'
        '    .Struct => return 1\n'
        '    _ => return 0\n'
        '  }\n'
        '}\n'
        'fn const_typeof() usize {\n'
        '  const info := #typeof(Item)\n'
        '  return info.size\n'
        '}\n'
        'fn main() {\n'
        '  _ = runtime_hash_case(.Ok)\n'
        '  _ = runtime_case_on_reflect<Item>()\n'
        '  _ = const_typeof()\n'
        '}\n'
    )
    run_cmd([DYN, 'vet', str(clean_dir)])

    # 5. LSP completion & hover for #if / #for / #case
    def frame(msg):
        b = json.dumps(msg).encode()
        return b'Content-Length: %d\r\n\r\n' % len(b) + b

    lsp_path = good_dir / 'main.dyn'
    lsp_uri = lsp_path.as_uri()
    lsp_text = 'fn main() {\n  #if true {}\n  \n}\n'
    lsp_path2 = tmp / 'lsp.dyn'
    lsp_path2.write_text(lsp_text)
    uri2 = lsp_path2.as_uri()
    wire = b''.join(frame(m) for m in (
        {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {}},
        {'jsonrpc': '2.0', 'method': 'textDocument/didOpen', 'params': {'textDocument': {
            'uri': uri2, 'languageId': 'dyn', 'version': 1, 'text': lsp_text}}},
        {'jsonrpc': '2.0', 'id': 2, 'method': 'textDocument/completion', 'params': {
            'textDocument': {'uri': uri2}, 'position': {'line': 2, 'character': 2}}},
        {'jsonrpc': '2.0', 'id': 3, 'method': 'textDocument/hover', 'params': {
            'textDocument': {'uri': uri2}, 'position': {'line': 1, 'character': 3}}},
        {'jsonrpc': '2.0', 'id': 99, 'method': 'shutdown'},
        {'jsonrpc': '2.0', 'method': 'exit'},
    ))
    out = subprocess.run([DYN, 'lsp'], input=wire, capture_output=True, timeout=30, check=True, env=ENV).stdout
    resps = {}
    while out:
        hdr, out = out.split(b'\r\n\r\n', 1)
        n = int(hdr.split(b':', 1)[1])
        body = json.loads(out[:n])
        out = out[n:]
        if 'id' in body:
            resps[body['id']] = body
    items = resps[2]['result']
    items = items['items'] if isinstance(items, dict) else items
    labels = {it['label'] for it in items}
    for want in ('#if', '#for', '#case', '#simd'):
        assert want in labels, (want, sorted(labels))
    for removed in ('#simd_dot', '#simd_gt', '#simd_ge', '#simd_shuffle_bytes', '#simd_min', '#simd_max', '#simd_shuffle', '#simd_lookup', '#simd_movemask', '#simd_eq', '#simd_lt'):
        assert removed not in labels, (removed, sorted(labels))
    hover = json.dumps(resps[3]['result'])
    assert '#if condition' in hover, hover

print('PASS smart comptime (#if, #for, #case, #field, #variant, #meta, #target, guardrails, fmt, LSP, removed diagnostics)')
