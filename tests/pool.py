#!/usr/bin/env python3
"""heap/container/pool: generation-checked handles find stale use (debug and release)."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

PROGRAM = '''use bytes "core/bytes"
use mem "heap/mem"
use pool "heap/container/pool"
use strings "heap/strings"

struct Enemy {
  hp: i32,
  name: []const u8,
}

struct Room {
  name: str,
  // Text in the slot's arena. strings.List is nocopy, so a Room is too:
  // add moves it in, and get_ref reaches it.
  messages: strings.List,
}

fn check(ok: bool, what: []const u8) {
  if !ok { #panic(what) }
}

fn missing_arena(rooms: *pool.Pool<Room>, handle: pool.Handle) bool {
  _ = pool.arena(rooms, handle) catch err {
    return err == .Missing
  }
  return false
}

fn missing(enemies: *pool.Pool<Enemy>, handle: pool.Handle) bool {
  _ = pool.get(enemies, handle) catch err {
    case err {
      .Missing => { return true }
      .Full => { return false }
    }
  }
  return false
}

fn is_full(enemies: *pool.Pool<Enemy>) bool {
  _ = pool.add(enemies, Enemy{ hp: 40 }) catch err {
    case err {
      .Full => { return true }
      .Missing => { return false }
    }
  }
  return false
}

fn worn_full(worn: *pool.Pool<u64>) bool {
  _ = pool.add(worn, 6) catch err {
    return err == .Full
  }
  return false
}

fn main() {
  enemies := pool.make<Enemy>(3)
  defer pool.release(&enemies)
  check(pool.capacity(&enemies) == 3 && pool.len(&enemies) == 0, "empty")
  check(missing(&enemies, pool.Handle{}), "zero handle")
  a := pool.add(&enemies, Enemy{ hp: 10, name: "a" }) catch { #panic("add a") }
  b := pool.add(&enemies, Enemy{ hp: 20, name: "b" }) catch { #panic("add b") }
  c := pool.add(&enemies, Enemy{ hp: 30, name: "c" }) catch { #panic("add c") }
  check(pool.len(&enemies) == 3, "len 3")
  check(is_full(&enemies), "full")
  eb := pool.get_ref(&enemies, b) catch { #panic("get_ref b") }
  eb.hp -= 5
  check((pool.get(&enemies, b) catch { #panic("get b") }).hp == 15, "write through get_ref")
  copy := pool.get(&enemies, b) catch { #panic("get b copy") }
  copy.hp = 1
  check((pool.get(&enemies, b) catch { #panic("get b again") }).hp == 15, "get is a copy")
  // Remove, then the handle is stale, before and after the slot is reused.
  pool.remove(&enemies, b)
  check(!pool.is_live(&enemies, b) && missing(&enemies, b), "stale after remove")
  check(eb.hp == 0, "removed value is zeroed")
  check(pool.len(&enemies) == 2, "len after remove")
  pool.remove(&enemies, b)
  check(pool.len(&enemies) == 2, "double remove does nothing")
  d := pool.add(&enemies, Enemy{ hp: 99, name: "d" }) catch { #panic("add d") }
  check(d.index == b.index && d.generation != b.generation, "slot reused")
  check(missing(&enemies, b), "stale after reuse")
  check((pool.get(&enemies, d) catch { #panic("get d") }).hp == 99, "new value")
  // A handle out of range, or with a free (even) generation, never resolves.
  check(missing(&enemies, pool.Handle{ index: 7, generation: 1 }), "out of range")
  check(missing(&enemies, pool.Handle{ index: a.index, generation: a.generation + 1 }), "even generation")
  // Walk the live values; removing the current one is fine.
  pool.remove(&enemies, a)
  total: i32 = 0
  seen: usize = 0
  it := pool.walk(&enemies)
  for pool.next(&it) {
    total += it.value.hp
    seen += 1
    check(pool.is_live(&enemies, it.handle), "walk handle")
    pool.remove(&enemies, it.handle)
  }
  check(seen == 2 && total == 129 && pool.len(&enemies) == 0, "walk")
  check(missing(&enemies, c) && missing(&enemies, d), "removed by walk")

  // Removed slots go to the back of the free list: the oldest free slot is
  // reused first, so a stale address stays zero for as long as possible.
  queue := pool.make<u64>(3)
  defer pool.release(&queue)
  q0 := pool.add(&queue, 1) catch { #panic("q0") }
  q1 := pool.add(&queue, 2) catch { #panic("q1") }
  pool.remove(&queue, q0)
  q2 := pool.add(&queue, 3) catch { #panic("q2") }
  check(q2.index == 2, "fresh slot before the removed one")
  q3 := pool.add(&queue, 4) catch { #panic("q3") }
  check(q3.index == q0.index, "removed slot reused last")
  _ = q1

  // A slot whose generation would wrap is retired, never reused.
  worn := pool.make<u64>(1)
  defer pool.release(&worn)
  worn.generations[0] = 4294967292
  h := pool.add(&worn, 5) catch { #panic("add worn") }
  check(h.generation == 4294967293, "worn generation")
  pool.remove(&worn, h)
  check(worn_full(&worn) && pool.len(&worn) == 0, "retired slot")
  check(!pool.is_live(&worn, h), "retired handle")
  // A zero-capacity pool is always full.
  none := pool.make<u8>(0)
  defer pool.release(&none)
  check(!pool.is_live(&none, pool.Handle{ generation: 1 }), "empty pool")

  // Flat pools never allocate per-slot arena metadata.
  check(enemies.arenas.len == 0, "flat pool has no arena table")

  // Per-slot lazy sub-arenas: pool.arena + auto-recycle on remove and clear.
  app := mem.arena_alloc(0)
  defer mem.arena_release(app)
  rooms := pool.make_in<Room>(app, 8)
  defer pool.release(&rooms)
  check(missing_arena(&rooms, pool.Handle{}), "zero handle arena Missing")
  lobby := pool.add(&rooms, Room{}) catch { #panic("add lobby") }
  games := pool.add(&rooms, Room{}) catch { #panic("add games") }

  a_lobby := pool.arena(&rooms, lobby) catch { #panic("arena lobby") }
  check((pool.arena(&rooms, lobby) catch { #panic("arena lobby 2") }) == a_lobby, "same slot arena")
  r_lobby := pool.get_ref(&rooms, lobby) catch { #panic("get lobby") }
  r_lobby.name = strings.clone(a_lobby, "lobby")
  strings.list_push_format(a_lobby, &r_lobby.messages, "hi {}", 1)

  a_games := pool.arena(&rooms, games) catch { #panic("arena games") }
  r_games := pool.get_ref(&rooms, games) catch { #panic("get games") }
  r_games.name = strings.clone(a_games, "games")
  strings.list_push(a_games, &r_games.messages, strings.format(a_games, "chess"))

  used_before := mem.arena_used(app)
  // Removing lobby returns its sub-arena block to app; reopening reuses it with 0 growth.
  pool.remove(&rooms, lobby)
  check(missing_arena(&rooms, lobby), "stale handle arena Missing")
  music := pool.add(&rooms, Room{}) catch { #panic("add music") }
  a_music := pool.arena(&rooms, music) catch { #panic("arena music") }
  r_music := pool.get_ref(&rooms, music) catch { #panic("get music") }
  r_music.name = strings.clone(a_music, "music")
  check(mem.arena_used(app) == used_before, "pool.remove recycled sub-arena block")
  check(bytes.equal(r_games.name, "games") && bytes.equal(r_games.messages.first.value, "chess"), "sibling intact")
  check(bytes.equal(r_music.name, "music"), "reopened room intact")

  // pool.clear removes every live slot's sub-arena and recycles all blocks.
  pool.clear(&rooms)
  check(pool.is_empty(&rooms), "clear emptied rooms")
  check(missing_arena(&rooms, games) && missing_arena(&rooms, music), "cleared handles Missing")
  for _ in 0..5 {
    h1 := pool.add(&rooms, Room{}) catch { #panic("loop h1") }
    h2 := pool.add(&rooms, Room{}) catch { #panic("loop h2") }
    _ = strings.clone(pool.arena(&rooms, h1) catch { #panic("loop a1") }, "one")
    _ = strings.clone(pool.arena(&rooms, h2) catch { #panic("loop a2") }, "two")
    pool.clear(&rooms)
  }
  check(mem.arena_used(app) == used_before, "pool.clear recycled all blocks with zero growth")
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-pool-') as temporary:
    project = Path(temporary)
    (project / 'main.dyn').write_text(PROGRAM)
    output = project / 'program'
    for release in (False, True):
        subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet', '--output', str(output),
                        *(['--release'] if release else [])], check=True, timeout=90)
        subprocess.run([str(output)], check=True, timeout=10)
    # A get through a stale handle that is not handled is a compile error.
    (project / 'main.dyn').write_text('use mem "heap/mem"\nuse pool "heap/container/pool"\n\nfn main() {\n  arena := mem.arena_alloc(0)\n  p := pool.make_in<i32>(arena, 1)\n  x := pool.get(&p, pool.Handle{})\n  _ = x\n}\n')
    result = subprocess.run([DYN, 'check', str(project), '--no-cache'], capture_output=True, text=True, timeout=30)
    assert result.returncode != 0, result.stderr
print('PASS pool: add/get/get_ref/remove/release, stale and reused handles Missing, Full, walk, retired generations (debug/release)')
