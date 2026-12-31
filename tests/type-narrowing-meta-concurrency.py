#!/usr/bin/env python3
"""End-to-end tests for Phases 1-3:
1. Generic type narrowing (<T: Float>, <T: A | B>, <T: struct>, <E: enum>,
   generic structs, exhaustive case T, call-site errors).
2. Compile-time Send & Sync data-race prevention (thread.spawn_owned,
   thread.spawn_shared, sync.with_lock, sync.channel<T: Send>, compile-time
   rejection of unsynchronized shared state and non-Send values).
3. Composable compile-time metadata (#meta(...), #metaof(T_or_val, M),
   transparent type aliases, field overrides, <T: struct & Send & #meta(M)>,
   actionable hints, and lazy TypeInfo.meta inspection)."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

GOOD_SOURCE = '''#file(raw)
use "core/math"
use "core/sync/atomic"
use "std/console"
use "std/sync"
use "std/sync_check"
use "std/thread"

// --- Phase 1: Generic narrowing & exhaustive case T ---
type IntOrFloat = i32 | f32

fn double_it<T: math.Number>(x: T) T {
  return x + x
}

fn lerp_f<T: math.Float>(a, b, t: T) T {
  return a + (b - a) * t
}

fn byte_width<T: u8 | u16 | u32 | u64>() usize {
  #case T {
    u8  => return 1
    u16 => return 2
    u32 => return 4
    u64 => return 8
  }
}

fn kind_tag<T: IntOrFloat>(x: T) i32 {
  #case T {
    i32 => return x + 1
    f32 => return 99
  }
}

struct NumBox<T: math.Float> {
  val: T,
}

enum Color {
  Red,
  Green,
  Blue,
}

fn count_enum<E: enum>() usize {
  return #typeof(E).variants.len
}

fn count_fields<T: struct>() usize {
  return #typeof(T).fields.len
}

// --- Phase 3: Composable #meta + transparent aliases + #metaof ---
struct Packet {
  id: u16,
  reliable: bool,
  tag: str,
  scale: f32,
}

struct Replicated {}

struct Range {
  min: i32,
  max: i32,
}

type Health = i32 #meta(Range{ min: 0, max: 100 }, Replicated)

struct Boss #meta(Packet{ id: 7, reliable: true, tag: "boss", scale: 1.5 }, Replicated) {
  hp: Health,
  armor: Health #meta(Range{ min: 0, max: 50 }),
  level: i32,
}

const BOSS_PACKET_ID: u16 = #metaof(Boss, Packet).id
const BOSS_TAG: str = #metaof(Boss, Packet).tag
const HEALTH_MAX: i32 = #metaof(Health, Range).max

fn send_packet<T: struct & #has_meta(Packet) & #has_meta(Replicated) #meta(sync_check.Send)>(pkt: T) u16 {
  #assert(#metaof(T, Packet).reliable)
  return #metaof(pkt, Packet).id
}

struct ItemTag { weight: i32 }
struct FieldNote { label: str }
struct Payload #meta(ItemTag{ weight: 42 }) { id: u64 }
struct Wrapped<T: #has_meta(ItemTag) #meta(sync_check.Send)> #meta(Packet{ id: 11, reliable: true, tag: "wrap", scale: 2.0 }, Replicated) {
  val: T #meta(FieldNote{ label: "inner" }),
}

fn inspect_wrapped<T: struct & #has_meta(Packet) & #has_meta(Replicated)>(x: T) i32 {
  total: i32 = #cast(i32, #metaof(T, Packet).id)
  #if #has_meta(x.val, ItemTag) {
    total += #metaof(x.val, ItemTag).weight
  }
  #for f in #typeof(T).fields {
    #if #has_meta(f, FieldNote) {
      #assert(#metaof(f, FieldNote).label == "inner")
    }
    type FieldT = #type(f.type_id)
    #if #has_meta(FieldT, ItemTag) {
      total += #metaof(FieldT, ItemTag).weight
    }
  }
  return total
}

fn add_i32<T: math.Int>(a, b: T) T {
  return a + b
}

// --- Phase 2: Race-free Send & Sync concurrency ---
struct Job {
  value: i32,
  tx: *const sync.Channel<i32>,
}

struct SharedState {
  counter: atomic.AtomicU64,
  total: sync.Locked<i64>,
}

fn run_job(job: Job) {
  sync.send(job.tx, job.value * 3) catch {}
}

fn add_ten(v: *i64) i64 {
  v.* += 10
  return v.*
}

fn read_total(v: *i64) i64 {
  return v.*
}

fn bump_shared(state: *const SharedState) {
  _ = atomic.fetch_add_u64(&state.counter, 1, atomic.AcqRel)
  _ = sync.with_lock(&state.total, add_ten)
}

fn main() {
  // Phase 1 checks
  box := NumBox<f32>{ val: lerp_f(#cast(f32, 10.0), #cast(f32, 20.0), #cast(f32, 0.25)) }
  console.println("p1: {} {} {} {} {} {} {}",
    double_it(#cast(i32, 21)),
    box.val,
    byte_width<u32>(),
    kind_tag(#cast(i32, 41)),
    kind_tag(#cast(f32, 1.0)),
    count_enum<Color>(),
    count_fields<Boss>())

  // Phase 3 checks: transparent alias erases to i32 in expressions & generics
  b := Boss{ hp: 80, armor: 25, level: 9 }
  sum_hp: i32 = add_i32(b.hp, b.armor)
  pkt_id := send_packet(b)
  console.println("p3: {} {} {} {} {} {}",
    BOSS_PACKET_ID,
    BOSS_TAG,
    #metaof(b, Packet).scale,
    pkt_id,
    sum_hp,
    HEALTH_MAX)

  // Compile-time metadata inspection via #has_meta / #metaof (the one reflection path)
  hp_max: i32 = -1
  armor_max: i32 = -1
  replicated_fields: i32 = 0
  #for f in #typeof(Boss).fields {
    #if #has_meta(f, Replicated) {
      replicated_fields += 1
    }
    #if #has_meta(f, Range) {
      #if f.name == "hp" {
        hp_max = #metaof(f, Range).max
      } else #if f.name == "armor" {
        armor_max = #metaof(f, Range).max
      }
    }
  }
  console.println("meta: {} {} {} {}",
    if #has_meta(Boss, Packet) && #has_meta(Boss, Replicated) { 2 } else { 0 },
    hp_max, armor_max,
    replicated_fields + (if #has_meta(Boss, Replicated) { 1 } else { 0 }))

  // Phase 2 checks: spawn_owned + spawn_shared + channel<T: Send> + with_lock
  region r {
    ch := sync.channel<i32>(4)
    defer sync.close(ch)
    t1 := thread.spawn(run_job, Job{ value: 14, tx: ch }, thread.SpawnOptions{}) catch { return }
    got := sync.receive(ch) catch { return }
    thread.join(t1) catch { return }

    shared := SharedState{
      counter: atomic.atomic_u64(0),
      total: sync.locked<i64>(0),
    }
    s1 := thread.spawn_shared(bump_shared, &shared, thread.SpawnOptions{}) catch { return }
    s2 := thread.spawn_shared(bump_shared, &shared, thread.SpawnOptions{}) catch { return }
    thread.join(s1) catch { return }
    thread.join(s2) catch { return }
    c_val := atomic.load_u64(&shared.counter, atomic.Acquire)
    t_val := sync.with_lock(&shared.total, read_total)
    w_val := inspect_wrapped(Wrapped<Payload>{ val: Payload{ id: 1 } })
    console.println("p2: {} {} {} {}", got, c_val, t_val, w_val)
  }
}
'''

EXPECTED = (
    'p1: 42 12.5 4 42 99 3 3\n'
    'p3: 7 boss 1.5 7 105 100\n'
    'meta: 2 100 50 3\n'
    'p2: 42 2 20 95\n'
)

NEGATIVE_CASES = [
    # 1. Generic union constraint rejection at call site
    (
        'use "core/math"\nfn f<T: math.Float>(x: T) T { return x }\nfn main() { _ = f("hi") }\n',
        'does not satisfy',
    ),
    # 2. Type-set alias cannot be used as a runtime variable type
    (
        'use "core/math"\nfn main() { x: math.Float = 1.0 }\n',
        'constraint',
    ),
    # 3. Exhaustive case T rejects missing arm
    (
        'fn w<T: u8 | u16>() usize {\n  #case T {\n    u8 => return 1\n  }\n}\nfn main() { _ = w<u8>() }\n',
        'not exhaustive',
    ),
    # 4. Structural kind constraint rejects non-struct
    (
        'fn f<T: struct>(x: T) {}\nfn main() { f(#cast(i32, 42)) }\n',
        'struct',
    ),
    # 5. Send constraint rejects raw mutable pointer
    (
        'use "std/thread"\nstruct Bad { p: *i32 }\nfn work(b: Bad) {}\nfn main() {\n  region r {\n    x: i32 = 1\n    _ = thread.spawn(work, Bad{ p: &x }, thread.SpawnOptions{}) catch { return }\n  }\n}\n',
        'is not Send',
    ),
    # 6. Sync constraint rejects unsynchronized plain field with field-level diagnostic
    (
        'use "std/thread"\nstruct BadShared { count: i32 }\nfn work(s: *const BadShared) {}\nfn main() {\n  region r {\n    s := BadShared{ count: 0 }\n    _ = thread.spawn_shared(work, &s, thread.SpawnOptions{}) catch { return }\n  }\n}\n',
        'is not Sync',
    ),
    # 7. #has_meta constraint rejects struct missing required metadata
    (
        'struct Tag {}\nstruct Plain { x: i32 }\nfn need<T: struct & #has_meta(Tag)>(v: T) {}\nfn main() { need(Plain{ x: 1 }) }\n',
        '#meta',
    ),
    # 7b. old #meta(...) in type constraints gives clear migration error
    (
        'struct Tag {}\nfn need<T: #meta(Tag)>(v: T) {}\nfn main() {}\n',
        'replaced by #has_meta',
    ),
    # 7c. #meta(...) before ':' on a type parameter is rejected in favor of trailing position
    (
        'struct Tag {}\nfn need<T #meta(Tag): struct>(v: T) {}\nfn main() {}\n',
        'put type constraints before `#meta(...)`',
    ),
    # 7d. comma-separated #has_meta(A, B) in type constraints is rejected in favor of `&`
    (
        'struct A {}\nstruct B {}\nfn need<T: #has_meta(A, B)>(v: T) {}\nfn main() {}\n',
        'combine multiple with `&`',
    ),
    # 8. Smart hint when accessing metadata field directly on value (s.id -> #metaof)
    (
        'struct Packet { id: u16 }\nstruct Msg #meta(Packet{ id: 9 }) { v: i32 }\nfn main() {\n  m := Msg{ v: 1 }\n  _ = m.id\n}\n',
        '#metaof(Msg, Packet).id',
    ),
    # 9. Smart hint when #metaof arguments are reversed
    (
        'struct Packet { id: u16 }\nstruct Msg #meta(Packet{ id: 9 }) { v: i32 }\nfn main() {\n  _ = #metaof(Packet, Msg).id\n}\n',
        '#metaof(Msg, Packet)',
    ),
    # 10. Non-constant expression in #meta rejected
    (
        'struct Tag { v: i32 }\ng: i32 = 1\nstruct Bad #meta(Tag{ v: g }) { x: i32 }\nfn main() {}\n',
        'constant',
    ),
    # 11. Bare `case T` without `#` is rejected (must write `#case T`)
    (
        'fn w<T: u8 | u16>() usize {\n  case T {\n    u8 => return 1\n    u16 => return 2\n  }\n}\nfn main() { _ = w<u8>() }\n',
        '#case',
    ),
]

with tempfile.TemporaryDirectory(prefix='dyn-p123-') as temporary:
    work = Path(temporary)
    good = work / 'good'
    good.mkdir()
    (good / 'main.dyn').write_text(GOOD_SOURCE)
    for mode, flags in (('debug', ['--debug']), ('release', ['--release'])):
        exe = work / f'good-{mode}'
        res = subprocess.run(
            [DYN, 'build', str(good), *flags, '--no-cache', '--quiet', '--output', str(exe)],
            capture_output=True, text=True, timeout=180,
        )
        assert res.returncode == 0, f'{mode} build failed:\n{res.stderr}\n{res.stdout}'
        run = subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=60)
        assert run.stdout == EXPECTED, (mode, run.stdout, EXPECTED)

    for idx, (src, expected_msg) in enumerate(NEGATIVE_CASES):
        bad = work / f'bad{idx}'
        bad.mkdir()
        (bad / 'main.dyn').write_text(src)
        checked = subprocess.run([DYN, 'check', str(bad)], capture_output=True, text=True, timeout=60)
        assert checked.returncode != 0, f'case {idx} unexpectedly succeeded:\n{src}'
        assert expected_msg in checked.stderr, f'case {idx} expected {expected_msg!r} in:\n{checked.stderr}'

    # Verify LSP support for #meta/#metaof, <T: struct>, and clean inlay hints
    lsp_src = '''use "std/sync_check"

struct Range {
  min: f32,
  max: f32,
}

type Health = f32 #meta(Range{ min: 0.0, max: 100.0 })

struct Particle #meta(Range{ min: 0.0, max: 10.0 }) {
  x: f32,
  hp: Health #meta(Range{ min: 0.0, max: 1.0 }),
}

fn check_send<T: struct #meta(sync_check.Send)>(x: T) T {
  return x
}

fn main() {
  region {
    xs: [..]f32
    #push(&xs, 1.0)
    r := #metaof(Health, Range)
    _ = xs.len
    _ = r.max
    _ = check_send(Particle{ x: 1.0, hp: 1.0 })
  }
}
'''
    lsp_dir = work / 'lsp'
    lsp_dir.mkdir()
    lsp_file = lsp_dir / 'main.dyn'
    lsp_file.write_text(lsp_src)
    uri = lsp_file.as_uri()
    lines = lsp_src.splitlines()

    def fpos(needle, sub=None):
        for lidx, ln in enumerate(lines):
            if needle in ln:
                return {'line': lidx, 'character': ln.index(sub if sub else needle)}
        raise AssertionError(needle)

    def frame(msg):
        b = json.dumps(msg).encode()
        return b'Content-Length: %d\r\n\r\n' % len(b) + b

    msgs = [
        {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {}},
        {'jsonrpc': '2.0', 'method': 'textDocument/didOpen', 'params': {'textDocument': {'uri': uri, 'languageId': 'dyn', 'version': 1, 'text': lsp_src}}},
        {'jsonrpc': '2.0', 'id': 4, 'method': 'textDocument/hover', 'params': {'textDocument': {'uri': uri}, 'position': fpos('struct Particle', 'Particle')}},
        {'jsonrpc': '2.0', 'id': 5, 'method': 'textDocument/hover', 'params': {'textDocument': {'uri': uri}, 'position': fpos('type Health', 'Health')}},
        {'jsonrpc': '2.0', 'id': 6, 'method': 'textDocument/hover', 'params': {'textDocument': {'uri': uri}, 'position': fpos('r := #metaof', 'r')}},
        {'jsonrpc': '2.0', 'id': 7, 'method': 'textDocument/completion', 'params': {'textDocument': {'uri': uri}, 'position': {'line': fpos('fn check_send')['line'], 'character': lines[fpos('fn check_send')['line']].index('struct')}}},
        {'jsonrpc': '2.0', 'id': 8, 'method': 'textDocument/inlayHint', 'params': {'textDocument': {'uri': uri}, 'range': {'start': {'line': 0, 'character': 0}, 'end': {'line': len(lines), 'character': 0}}}},
        {'jsonrpc': '2.0', 'id': 999, 'method': 'shutdown'},
        {'jsonrpc': '2.0', 'method': 'exit'},
    ]
    out = subprocess.run([DYN, 'lsp'], input=b''.join(frame(m) for m in msgs),
                         capture_output=True, timeout=30, check=True,
                         env=dict(os.environ, DYN_SDK=str(ROOT))).stdout
    resps = {}
    while out:
        hdr, out = out.split(b'\r\n\r\n', 1)
        n = int(hdr.split(b':', 1)[1])
        body = json.loads(out[:n])
        out = out[n:]
        if 'id' in body:
            resps[body['id']] = body.get('result')
    assert '#meta(Range{ min: 0.0, max: 10.0 })' in resps[4]['contents']['value'], resps[4]
    assert '#meta(Range{ min: 0.0, max: 100.0 })' in resps[5]['contents']['value'], resps[5]
    assert 'variable r: Range' in resps[6]['contents']['value'], resps[6]
    c_items = resps[7]['items'] if isinstance(resps[7], dict) else resps[7]
    c_labels = {it['label'] for it in c_items}
    assert {'struct', 'enum', '#has_meta'}.issubset(c_labels), c_labels
    hint_labels = [h['label'] for h in resps[8]]
    assert ': Range' in hint_labels, hint_labels
    assert 'hdr:' not in hint_labels and 'old_ptr:' not in hint_labels, hint_labels

print('PASS type narrowing, Send/Sync race prevention, and #meta/#metaof reflection')
