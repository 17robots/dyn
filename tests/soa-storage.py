#!/usr/bin/env python3
"""End-to-end tests for #soa(T) Struct-of-Arrays storage and core/container/soa:
- #soa(T) column slice access, 16-byte SIMD alignment, SIMD integration loop
- #reserve, #push, #pop, #swap_delete, #clear, gather ps[i], scatter ps[i] = v
- const propagation (*const #soa(T) -> []const ColT) and generic *#soa(T)
- core/container/soa generational-handle Table<T> with O(1) despawn & reuse
- compile-time rejections (&ps[i], ps.x = ..., ps.len = ..., #soa(i32))
- debug, release, --cpu native, --emit-c, and aarch64-linux (when qemu present)."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

SOURCE = '''use "core/container/soa"
use "core/simd"
use "std/console"

struct Particle {
  x: f32,
  y: f32,
  vx: f32,
  vy: f32,
  tag: u32,
}

fn sum_x(ps: *const #soa(Particle)) f32 {
  xs: []const f32 = ps.x
  total: f32 = 0.0
  for v in xs { total += v }
  return total
}

fn count_soa<T: struct>(ps: *const #soa(T)) usize {
  return ps.len
}

fn step_simd(ps: *#soa(Particle), dt: f32) {
  n := ps.len
  xs := ps.x
  ys := ps.y
  vxs := ps.vx
  vys := ps.vy
  vdt: f32x4 = [ dt, dt, dt, dt ]
  vx_vec := simd.view_f32x4(xs)
  vy_vec := simd.view_f32x4(ys)
  vvx_vec := simd.view_const_f32x4(vxs)
  vvy_vec := simd.view_const_f32x4(vys)
  for k in 0..vx_vec.len {
    vx_vec[k] = #fma(vvx_vec[k], vdt, vx_vec[k])
    vy_vec[k] = #fma(vvy_vec[k], vdt, vy_vec[k])
  }
  for i in vx_vec.len * 4..n {
    xs[i] += vxs[i] * dt
    ys[i] += vys[i] * dt
  }
}

fn test_raw_soa() {
  region r {
    ps: #soa(Particle)
    // Empty column slice is safe (len 0)
    empty_x := ps.x
    console.println("empty: len={} cap={} slice={}", ps.len, ps.cap, empty_x.len)

    #reserve(&ps, 16)
    for k in 0..6 {
      fk := #cast(f32, k + 1)
      #push(&ps, Particle{ x: fk, y: fk * 10.0, vx: 2.0, vy: -1.0, tag: #cast(u32, k + 100) })
    }
    // Verify 16-byte SIMD alignment of column bases
    ax := #cast(usize, &ps.x[0]) % 16
    ay := #cast(usize, &ps.y[0]) % 16
    at := #cast(usize, &ps.tag[0]) % 16
    console.println("align: {} {} {} len={} gen_len={}", ax, ay, at, ps.len, count_soa(&ps))

    step_simd(&ps, 0.5)
    // Gather & scatter
    p0 := ps[0]
    p5 := ps[5]
    console.println("step: p0=({},{},{}) p5=({},{},{}) sum_x={}", p0.x, p0.y, p0.tag, p5.x, p5.y, p5.tag, sum_x(&ps))

    // Value and indexed for-in iteration over #soa(T) and *#soa(T)
    iter_sum: f32 = 0.0
    iter_idx_sum: usize = 0
    for p in ps { iter_sum += p.x }
    for p, idx in &ps {
      if idx == 4 { break }
      iter_idx_sum += idx
      _ = p.tag
    }
    console.println("iter: sum={} idx_sum={}", iter_sum, iter_idx_sum)

    ps[1] = Particle{ x: 99.0, y: 88.0, vx: 0.0, vy: 0.0, tag: 777 }
    p1 := ps[1]
    console.println("scatter: {} {} {}", p1.x, p1.y, p1.tag)

    // O(1) #swap_delete replaces index 1 with last (index 5)
    #swap_delete(&ps, 1)
    p1_after := ps[1]
    console.println("swap_del: len={} p1=({},{},{})", ps.len, p1_after.x, p1_after.y, p1_after.tag)

    // #pop returns last element
    popped := #pop(&ps) catch { #panic("pop failed") }
    console.println("pop: len={} tag={}", ps.len, popped.tag)

    #clear(&ps)
    console.println("clear: len={} cap={}", ps.len, ps.cap)
  }
}

fn test_soa_table() {
  region r {
    table: soa.Table<Particle>
    soa.reserve(&table, 8)
    h0 := soa.spawn(&table, Particle{ x: 1.0, y: 2.0, vx: 1.0, vy: 0.0, tag: 10 })
    h1 := soa.spawn(&table, Particle{ x: 3.0, y: 4.0, vx: 1.0, vy: 0.0, tag: 20 })
    h2 := soa.spawn(&table, Particle{ x: 5.0, y: 6.0, vx: 1.0, vy: 0.0, tag: 30 })
    h3 := soa.spawn(&table, Particle{ x: 7.0, y: 8.0, vx: 1.0, vy: 0.0, tag: 40 })

    // Direct column SIMD update through table.data
    step_simd(&table.data, 1.0)
    // Despawn h1 (index 1 -> swapped with h3!)
    soa.despawn(&table, h1)
    live1 := soa.is_live(&table, h1)
    g3 := soa.get(&table, h3) catch { #panic("get h3") }
    idx3 := soa.index_of(&table, h3) catch { #panic("idx h3") }
    // Reuse freed slot with new generation
    h4 := soa.spawn(&table, Particle{ x: 11.0, y: 12.0, vx: 0.0, vy: 0.0, tag: 50 })
    live1_after := soa.is_live(&table, h1)
    g4 := soa.get(&table, h4) catch { #panic("get h4") }
    console.println("table: len={} live1={} live1_after={} h3=({},{},idx={}) h4=({},{},gen={})",
      soa.len(&table), live1, live1_after, g3.x, g3.tag, idx3, g4.x, g4.tag, h4.generation)
    _ = h0
    _ = h2
  }
}

fn main() {
  test_raw_soa()
  test_soa_table()
}
'''

EXPECTED = (
    'empty: len=0 cap=0 slice=0\n'
    'align: 0 0 0 len=6 gen_len=6\n'
    'step: p0=(2,9.5,100) p5=(7,59.5,105) sum_x=27\n'
    'iter: sum=27 idx_sum=6\n'
    'scatter: 99 88 777\n'
    'swap_del: len=5 p1=(7,59.5,105)\n'
    'pop: len=4 tag=104\n'
    'clear: len=0 cap=16\n'
    'table: len=4 live1=false live1_after=false h3=(8,40,idx=1) h4=(11,50,gen=3)\n'
)

BAD_CASES = [
    ('addr_of_elem', '''struct P { x: f32 }
fn main() {
  region r {
    ps: #soa(P)
    #push(&ps, P{ x: 1.0 })
    _ = &ps[0]
  }
}
''', 'cannot take address of \'#soa(T)\' element'),
    ('assign_col', '''struct P { x: f32 }
fn main() {
  region r {
    ps: #soa(P)
    a: [1]f32 = [1.0]
    ps.x = a[..]
  }
}
''', ''),
    ('assign_len', '''struct P { x: f32 }
fn main() {
  region r {
    ps: #soa(P)
    ps.len = 1
  }
}
''', ''),
    ('non_struct', '''fn main() {
  region r {
    ps: #soa(i32)
    #push(&ps, 1)
  }
}
''', '#soa(T)'),
    ('for_ptr', '''struct P { x: f32 }
fn main() {
  region r {
    ps: #soa(P)
    for *p in ps { _ = p }
  }
}
''', 'cannot take element pointer'),
]

with tempfile.TemporaryDirectory(prefix='dyn-soa-') as temporary:
    work = Path(temporary)
    good = work / 'good'
    good.mkdir()
    (good / 'main.dyn').write_text(SOURCE)

    for mode, flags in (('debug', ['--debug']), ('release', ['--release']), ('native', ['--release', '--cpu', 'native'])):
        exe = work / f'soa-{mode}'
        res = subprocess.run(
            [DYN, 'build', str(good), *flags, '--no-cache', '--quiet', '--output', str(exe)],
            capture_output=True, text=True, timeout=180,
        )
        assert res.returncode == 0, f'{mode} build failed:\n{res.stderr}\n{res.stdout}'
        run = subprocess.run([str(exe)], capture_output=True, text=True, check=True, timeout=60)
        assert run.stdout == EXPECTED, (mode, run.stdout, EXPECTED)

    # Verify aarch64-linux under qemu-aarch64 when available
    if shutil.which('qemu-aarch64'):
        a64_exe = work / 'soa-a64'
        res = subprocess.run(
            [DYN, 'build', str(good), '--target', 'aarch64-linux', '--release', '--no-cache', '--quiet', '--output', str(a64_exe)],
            capture_output=True, text=True, timeout=180,
        )
        assert res.returncode == 0, f'aarch64 build failed:\n{res.stderr}\n{res.stdout}'
        run = subprocess.run(['qemu-aarch64', str(a64_exe)], capture_output=True, text=True, check=True, timeout=60)
        assert run.stdout == EXPECTED, ('aarch64', run.stdout, EXPECTED)

    # Verify --emit-c works with #soa(T)
    cc = shutil.which('cc') or shutil.which('clang') or shutil.which('gcc')
    if cc:
        c_file = work / 'soa.c'
        res = subprocess.run(
            [DYN, 'build', str(good), '--emit-c', '--no-cache', '--quiet', '--output', str(c_file)],
            capture_output=True, text=True, timeout=180,
        )
        assert res.returncode == 0, f'--emit-c failed:\n{res.stderr}\n{res.stdout}'
        assert c_file.exists() and c_file.stat().st_size > 0

    # Verify negative compile-time rejections
    for name, src, expected_msg in BAD_CASES:
        d = work / f'bad-{name}'
        d.mkdir()
        (d / 'main.dyn').write_text(src)
        res = subprocess.run([DYN, 'check', str(d), '--no-cache'], capture_output=True, text=True, timeout=60)
        assert res.returncode != 0, f'expected {name} to fail check'
        if expected_msg:
            assert expected_msg in res.stderr, f'{name}: expected {expected_msg!r} in:\n{res.stderr}'

    # Verify LSP support for #soa(T), #meta/#metaof, <T: Send>, and clean inlay hints
    lsp_src = '''struct Range {
  min: f32,
  max: f32,
}

type Health = f32 #meta(Range{ min: 0.0, max: 100.0 })

struct Particle #meta(Range{ min: 0.0, max: 10.0 }) {
  x: f32,
  hp: Health #meta(Range{ min: 0.0, max: 1.0 }),
}

fn check_send<T: Send>(x: T) T {
  return x
}

fn main() {
  region {
    ps: #soa(Particle)
    #push(&ps, Particle{ x: 1.0, hp: 50.0 })
    xs := ps.x
    r := #metaof(Health, Range)
    _ = xs.len
    _ = r.max
    _ = check_send(42)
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
        for idx, ln in enumerate(lines):
            if needle in ln:
                return {'line': idx, 'character': ln.index(sub if sub else needle)}
        raise AssertionError(needle)

    def frame(msg):
        b = json.dumps(msg).encode()
        return b'Content-Length: %d\r\n\r\n' % len(b) + b

    msgs = [
        {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {}},
        {'jsonrpc': '2.0', 'method': 'textDocument/didOpen', 'params': {'textDocument': {'uri': uri, 'languageId': 'dyn', 'version': 1, 'text': lsp_src}}},
        {'jsonrpc': '2.0', 'id': 2, 'method': 'textDocument/completion', 'params': {'textDocument': {'uri': uri}, 'position': {'line': fpos('xs := ps.x')['line'], 'character': lines[fpos('xs := ps.x')['line']].index('ps.') + 3}}},
        {'jsonrpc': '2.0', 'id': 3, 'method': 'textDocument/typeDefinition', 'params': {'textDocument': {'uri': uri}, 'position': fpos('xs := ps.x', 'ps')}},
        {'jsonrpc': '2.0', 'id': 4, 'method': 'textDocument/hover', 'params': {'textDocument': {'uri': uri}, 'position': fpos('struct Particle', 'Particle')}},
        {'jsonrpc': '2.0', 'id': 5, 'method': 'textDocument/hover', 'params': {'textDocument': {'uri': uri}, 'position': fpos('type Health', 'Health')}},
        {'jsonrpc': '2.0', 'id': 6, 'method': 'textDocument/hover', 'params': {'textDocument': {'uri': uri}, 'position': fpos('r := #metaof', 'r')}},
        {'jsonrpc': '2.0', 'id': 7, 'method': 'textDocument/completion', 'params': {'textDocument': {'uri': uri}, 'position': {'line': fpos('fn check_send')['line'], 'character': lines[fpos('fn check_send')['line']].index('Send')}}},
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
    items = resps[2]['items'] if isinstance(resps[2], dict) else resps[2]
    comp_map = {it['label']: it.get('detail') for it in items}
    assert comp_map == {'len': 'usize', 'cap': 'usize', 'x': '[]f32', 'hp': '[]f32'}, comp_map
    assert resps[3] and resps[3]['range']['start']['line'] == fpos('struct Particle')['line'], resps[3]
    assert '#meta(Range{ min: 0.0, max: 10.0 })' in resps[4]['contents']['value'], resps[4]
    assert '#meta(Range{ min: 0.0, max: 100.0 })' in resps[5]['contents']['value'], resps[5]
    assert 'variable r: Range' in resps[6]['contents']['value'], resps[6]
    c_items = resps[7]['items'] if isinstance(resps[7], dict) else resps[7]
    c_labels = {it['label'] for it in c_items}
    assert {'Send', 'Sync', 'struct', 'enum', '#meta'}.issubset(c_labels), c_labels
    hint_labels = [h['label'] for h in resps[8]]
    assert ': []f32' in hint_labels and ': Range' in hint_labels, hint_labels
    assert 'hdr:' not in hint_labels and 'old_ptr:' not in hint_labels, hint_labels

print('PASS #soa(T) Struct-of-Arrays storage and core/container/soa')
