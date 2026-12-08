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
  // Text in the slot's arena. A Room is a plain value, so it holds no
  // nocopy container: pools copy values in.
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
  _ = pool.alloc(enemies, Enemy{ hp: 40 }) catch err {
    case err {
      .Full => { return true }
      .Missing => { return false }
    }
  }
  return false
}

fn worn_full(worn: *pool.Pool<u64>) bool {
  _ = pool.alloc(worn, 6) catch err {
    return err == .Full
  }
  return false
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  enemies: pool.Pool<Enemy>
  pool.init(&enemies, arena, 3)
  check(pool.capacity(&enemies) == 3 && pool.count(&enemies) == 0, "empty")
  check(missing(&enemies, pool.Handle{}), "zero handle")
  a := pool.alloc(&enemies, Enemy{ hp: 10, name: "a" }) catch { #panic("alloc a") }
  b := pool.alloc(&enemies, Enemy{ hp: 20, name: "b" }) catch { #panic("alloc b") }
  c := pool.alloc(&enemies, Enemy{ hp: 30, name: "c" }) catch { #panic("alloc c") }
  check(pool.count(&enemies) == 3, "count 3")
  check(is_full(&enemies), "full")
  eb := pool.get(&enemies, b) catch { #panic("get b") }
  eb.hp -= 5
  check((pool.get(&enemies, b) catch { #panic("get b again") }).hp == 15, "write through get")
  // Release, then the handle is stale, before and after the slot is reused.
  pool.release(&enemies, b)
  check(!pool.is_live(&enemies, b) && missing(&enemies, b), "stale after release")
  check(pool.count(&enemies) == 2, "count after release")
  pool.release(&enemies, b)
  check(pool.count(&enemies) == 2, "double release does nothing")
  d := pool.alloc(&enemies, Enemy{ hp: 99, name: "d" }) catch { #panic("alloc d") }
  check(d.index == b.index && d.generation != b.generation, "slot reused")
  check(missing(&enemies, b), "stale after reuse")
  check((pool.get(&enemies, d) catch { #panic("get d") }).hp == 99, "new value")
  // A handle out of range, or with a free (even) generation, never resolves.
  check(missing(&enemies, pool.Handle{ index: 7, generation: 1 }), "out of range")
  check(missing(&enemies, pool.Handle{ index: a.index, generation: a.generation + 1 }), "even generation")
  // Walk the live values; releasing the current one is fine.
  pool.release(&enemies, a)
  cursor: pool.Cursor
  total: i32 = 0
  seen: usize = 0
  for {
    e := pool.next_item(&enemies, &cursor)
    if cursor.ended { break }
    total += e.hp
    seen += 1
    check(pool.is_live(&enemies, cursor.handle), "cursor handle")
    pool.release(&enemies, cursor.handle)
  }
  check(seen == 2 && total == 129 && pool.count(&enemies) == 0, "walk")
  check(missing(&enemies, c) && missing(&enemies, d), "released by walk")
  // A slot whose generation would wrap is retired, never reused.
  worn: pool.Pool<u64>
  pool.init(&worn, arena, 1)
  worn.generations[0] = 4294967292
  h := pool.alloc(&worn, 5) catch { #panic("alloc worn") }
  check(h.generation == 4294967293, "worn generation")
  pool.release(&worn, h)
  check(worn_full(&worn) && pool.count(&worn) == 0, "retired slot")
  check(!pool.is_live(&worn, h), "retired handle")
  // A zero-capacity pool is always full.
  none: pool.Pool<u8>
  pool.init(&none, arena, 0)
  check(!pool.is_live(&none, pool.Handle{ generation: 1 }), "empty pool")

  // Flat pools never allocate per-slot arena metadata.
  check(enemies.arenas.len == 0, "flat pool has no arena table")

  // Per-slot lazy sub-arenas: pool.arena + auto-recycle on release and clear.
  app := mem.arena_alloc(0)
  defer mem.arena_release(app)
  rooms := pool.make<Room>(app, 8)
  check(missing_arena(&rooms, pool.Handle{}), "zero handle arena Missing")
  lobby := pool.alloc(&rooms, Room{}) catch { #panic("alloc lobby") }
  games := pool.alloc(&rooms, Room{}) catch { #panic("alloc games") }

  a_lobby := pool.arena(&rooms, lobby) catch { #panic("arena lobby") }
  check((pool.arena(&rooms, lobby) catch { #panic("arena lobby 2") }) == a_lobby, "same slot arena")
  r_lobby := pool.get(&rooms, lobby) catch { #panic("get lobby") }
  r_lobby.name = strings.clone(a_lobby, "lobby")
  strings.list_push_format(a_lobby, &r_lobby.messages, "hi {}", 1)

  a_games := pool.arena(&rooms, games) catch { #panic("arena games") }
  r_games := pool.get(&rooms, games) catch { #panic("get games") }
  r_games.name = strings.clone(a_games, "games")
  strings.list_push(a_games, &r_games.messages, strings.format(a_games, "chess"))

  used_before := mem.arena_used(app)
  // Releasing lobby returns its sub-arena block to app; reopening reuses it with 0 growth.
  pool.release(&rooms, lobby)
  check(missing_arena(&rooms, lobby), "stale handle arena Missing")
  music := pool.alloc(&rooms, Room{}) catch { #panic("alloc music") }
  a_music := pool.arena(&rooms, music) catch { #panic("arena music") }
  r_music := pool.get(&rooms, music) catch { #panic("get music") }
  r_music.name = strings.clone(a_music, "music")
  check(mem.arena_used(app) == used_before, "pool.release recycled sub-arena block")
  check(bytes.equal(r_games.name, "games") && bytes.equal(r_games.messages.first.value, "chess"), "sibling intact")
  check(bytes.equal(r_music.name, "music"), "reopened room intact")

  // pool.clear releases every live slot's sub-arena and recycles all blocks.
  pool.clear(&rooms)
  check(pool.is_empty(&rooms), "clear emptied rooms")
  check(missing_arena(&rooms, games) && missing_arena(&rooms, music), "cleared handles Missing")
  for _ in 0..5 {
    h1 := pool.alloc(&rooms, Room{}) catch { #panic("loop h1") }
    h2 := pool.alloc(&rooms, Room{}) catch { #panic("loop h2") }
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
    (project / 'main.dyn').write_text('use mem "heap/mem"\nuse pool "heap/container/pool"\n\nfn main() {\n  arena := mem.arena_alloc(0)\n  p: pool.Pool<i32>\n  pool.init(&p, arena, 1)\n  x := pool.get(&p, pool.Handle{})\n  _ = x\n}\n')
    result = subprocess.run([DYN, 'check', str(project), '--no-cache'], capture_output=True, text=True, timeout=30)
    assert result.returncode != 0, result.stderr
print('PASS pool: alloc/get/release, stale and reused handles Missing, Full, walk, retired generations (debug/release)')
