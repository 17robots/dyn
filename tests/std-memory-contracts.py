#!/usr/bin/env python3
"""Arena consumers and reuse using real std implementations."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = r'''use "heap/mem"
use "heap/strings"
use "core/bytes"
use "heap/encoding/ini"
use list "core/container/list"
struct Slot { free_next: *Slot, value: u64 }
const nil_slot: Slot = Slot{}
fn expect(ok: bool) { if !ok { #panic("std memory contract") } }
// Where a malformed INI text fails.
fn ini_offset(arena: *mem.Arena, source: []const u8) usize {
  _ = ini.parse(arena, source) catch err {
    case err {
      .Invalid(at) => { return at }
      _ => { #panic("ini kind") }
    }
  }
  #panic("ini accepted malformed text")
}
fn main() {
  storage: [8 * mem.KiB + mem.ArenaBufferOverhead]u8
  arena := mem.arena_from_buffer(storage[..])
  expect(bytes.equal(strings.clone(arena, "retained"), "retained"))
  parts: [2][]const u8 = ["one", "two"]
  expect(bytes.equal(strings.join(arena, parts[..], "/"), "one/two"))
  parsed := ini.parse(arena, "[window]\nwidth=80\nheight=25\n") catch { #panic("ini.parse") }
  expect(parsed.len == 3)
  expect(bytes.equal(parsed[2].section, "window") && bytes.equal(parsed[2].value, "25"))
  before := mem.arena_used(arena)
  expect(ini_offset(arena, "x=1\ninvalid\n") == 4)
  expect(mem.arena_used(arena) == before)
  tiny_storage: [mem.ArenaBufferOverhead]u8
  tiny := mem.arena_from_buffer(tiny_storage[..])
  tiny = mem.arena_from_buffer(tiny.data[..mem.ArenaHeader])
  _ = ini.parse(tiny, "# empty") catch { #panic("ini.parse empty") }
  expect(strings.clone(tiny, "").len == 0)
  expect(mem.arena_used(tiny) == 0)

  slots := mem.push_array<Slot>(arena, 2)
  first_free: *Slot
  list.free_push(&first_free, &slots[1])
  list.free_push(&first_free, &slots[0])
  one := list.free_pop(&first_free, &nil_slot)
  two := list.free_pop(&first_free, &nil_slot)
  expect(one == &slots[0] && two == &slots[1] && list.free_pop(&first_free, &nil_slot) == &nil_slot)
  list.free_push(&first_free, one)
  expect(list.free_pop(&first_free, &nil_slot) == one && first_free == nil)

  source := mem.pages(mem.KiB)
  source.block_size = 256
  growing := mem.arena_from_source(source)
  initial := mem.push_array<u8>(growing, 32)
  expect(initial[0] == 0 && initial[31] == 0)
  for i in 0..initial.len { initial[i] = 165 }
  mem.arena_reset(growing)
  reused := mem.push_bytes(growing, 32)
  expect(reused[0] == 165 && reused[31] == 165)
  mem.arena_reset(growing)
  cleared := mem.push_array<u8>(growing, 32)
  expect(cleared[0] == 0 && cleared[31] == 0)
  expect(growing.current == growing)
  mem.arena_release(growing)

  // Sub-arena block recycling inside a parent arena (mem.sub_arena / mem.within).
  parent := mem.arena_alloc(0)
  defer mem.arena_release(parent)

  // 1. Repeated open/release reuses blocks with zero parent growth and zeroes typed pushes.
  first_sub := mem.sub_arena(parent, 0)
  dirty := mem.push_bytes(first_sub, 128)
  for i in 0..dirty.len { dirty[i] = 0x5A }
  mem.arena_release(first_sub)
  used_after_one := mem.arena_used(parent)
  for _ in 0..20 {
    sub := mem.sub_arena(parent, 0)
    z := mem.push_array<u64>(sub, 16)
    expect(z[0] == 0 && z[15] == 0)
    z[0] = 0xCAFE
    z[15] = 0xBEEF
    mem.arena_release(sub)
  }
  expect(mem.arena_used(parent) == used_after_one)

  // 2. Multi-block sub-arena returns all its blocks; sibling sub-arenas stay isolated.
  big := mem.sub_arena(parent, 0)
  _ = mem.push_bytes(big, 48 * mem.KiB)
  _ = mem.push_bytes(big, 48 * mem.KiB)
  mem.arena_release(big)
  used_after_big := mem.arena_used(parent)
  sib_a := mem.sub_arena(parent, 0)
  sib_b := mem.sub_arena(parent, 0)
  expect(mem.arena_used(parent) == used_after_big)
  msg_a := strings.clone(sib_a, "room-a")
  msg_b := strings.clone(sib_b, "room-b")
  mem.arena_release(sib_a)
  sib_c := mem.sub_arena(parent, 0)
  msg_c := strings.clone(sib_c, "room-c")
  expect(bytes.equal(msg_b, "room-b") && bytes.equal(msg_c, "room-c"))
  expect(mem.arena_used(parent) == used_after_big)
  mem.arena_release(sib_b)
  mem.arena_release(sib_c)

  // 3. Rewinding parent prunes recycled blocks past mark without touching earlier ones.
  rw_parent := mem.arena_alloc(0)
  defer mem.arena_release(rw_parent)
  pre := mem.sub_arena(rw_parent, 0)
  pre_addr := #cast(usize, pre)
  mem.arena_release(pre)
  rw_mark := mem.arena_mark(rw_parent)
  post := mem.sub_arena(rw_parent, 4 * mem.KiB)
  mem.arena_release(post)
  mem.arena_rewind(rw_parent, rw_mark)
  sentinel := mem.push_array<u8>(rw_parent, 64)
  for i in 0..sentinel.len { sentinel[i] = 77 }
  reused_pre := mem.sub_arena(rw_parent, 0)
  expect(#cast(usize, reused_pre) == pre_addr)
  _ = mem.push_array<u8>(reused_pre, 128)
  expect(sentinel[0] == 77 && sentinel[63] == 77)
  mem.arena_release(reused_pre)

  // 4. Nested sub-arenas (parent -> child -> grandchild) and parent reset.
  mid := mem.sub_arena(rw_parent, 0)
  leaf := mem.sub_arena(mid, 4 * mem.KiB)
  leaf_s := strings.clone(leaf, "nested")
  expect(bytes.equal(leaf_s, "nested"))
  mem.arena_release(leaf)
  mem.arena_release(mid)
  mem.arena_reset(rw_parent)
  expect(mem.arena_used(rw_parent) == 0)

  // 5. Sub-arena recycling inside a fixed buffer that only fits ONE sub-arena.
  fixed_buf: [4 * mem.KiB + mem.ArenaBufferOverhead + 64]u8
  fixed_parent := mem.arena_from_buffer(fixed_buf[..])
  for _ in 0..10 {
    chunk := mem.sub_arena(fixed_parent, 4 * mem.KiB)
    w := mem.push_array<u32>(chunk, 64)
    expect(w[0] == 0 && w[63] == 0)
    w[0] = 123
    mem.arena_release(chunk)
  }

  // 6. Varying oversized pushes (> 64 KiB) round to power-of-two size classes
  //    and reuse the same recycled block without growing parent.
  large_parent := mem.arena_alloc(0)
  defer mem.arena_release(large_parent)
  large_first := mem.sub_arena(large_parent, 0)
  _ = mem.push_bytes(large_first, 70 * mem.KiB)
  mem.arena_release(large_first)
  used_after_large := mem.arena_used(large_parent)
  for step in 0..20 {
    varying := mem.sub_arena(large_parent, 0)
    buf := mem.push_bytes(varying, 70 * mem.KiB + #cast(usize, step) * 2048 + 13)
    buf[0] = 1
    buf[buf.len - 1] = 2
    mem.arena_release(varying)
  }
  expect(mem.arena_used(large_parent) == used_after_large)
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-std-memory-') as temporary:
    base = Path(temporary)
    for name, source in [('consumers', SOURCE)]:
        project = base / name
        project.mkdir()
        (project / 'main.dyn').write_text(source)
        for release in (False, True):
            output = project / ('release' if release else 'debug')
            subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet', '--output', str(output),
                            *(['--release'] if release else [])], cwd=ROOT, check=True, timeout=120)
            subprocess.run([str(output)], check=True, timeout=10)
print('PASS std arena consumers, pool reuse, bounded arena zeroing and reuse (debug/release)')
