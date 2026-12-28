#!/usr/bin/env python3
"""Deterministic Simulation Testing (core/sim) + dyn test --seed / dyn fuzz --seed."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

# 1. Verify core/sim freestanding unit tests and all 22 targets.
r = subprocess.run([DYN, 'test', 'core/sim'], cwd=ROOT, capture_output=True, text=True, timeout=60)
assert r.returncode == 0, f'dyn test core/sim failed:\n{r.stdout}\n{r.stderr}'

r = subprocess.run([DYN, 'check', '--all-targets', 'core/sim'], cwd=ROOT, capture_output=True, text=True, timeout=120)
assert r.returncode == 0 and '22 of 22 targets ok' in r.stdout, f'core/sim all-targets failed:\n{r.stdout}\n{r.stderr}'

# 2. Verify dyn test --seed <N>, testing.sim_seed(), distributed replication under faults,
#    and bit-for-bit trace reproducibility.
SIM_TEST = r'''use sim "core/sim"
use testing "std/testing"
use console "std/console"
use fmt "core/fmt"

const TagAppend: u32 = 1
const TagAck: u32 = 2
const TagTick: u32 = 3

fn run_cluster(seed: u64) u64 {
  region {
    faults := sim.FaultConfig{
      drop_ppm: 200000,
      duplicate_ppm: 150000,
      corrupt_ppm: 0,
      min_delay_ns: 1000000,
      max_delay_ns: 15000000,
    }
    s := sim.open(seed, 3, faults)
    disks: [3]sim.Disk = [
      sim.disk_open(1024, 256),
      sim.disk_open(1024, 256),
      sim.disk_open(1024, 256),
    ]
    replicated: [3]u32

    // Schedule leader ticks and partition node 2 briefly.
    _ = sim.schedule_timer(&s, 0, 5000000, TagTick)
    sim.isolate(&s, 2)

    round: u32 = 0
    for {
      ev := sim.step_until(&s, 200000000) catch { break }
      case ev.kind {
        .Timer => {
          if ev.tag == TagTick && round < 8 {
            round += 1
            if round == 3 {
              sim.heal_all(&s)
            }
            if round == 5 {
              sim.disk_crash(&disks[1], &s)
            }
            entry: [4]u8 = [#cast(u8, round), 0xAB, 0xCD, #cast(u8, round ^ 0xFF)]
            _ = sim.disk_write(&disks[0], #cast(usize, round - 1) * 4, entry[..])
            sim.disk_fsync(&disks[0])
            _ = sim.broadcast(&s, 0, TagAppend, entry[..])
            _ = sim.schedule_timer(&s, 0, 10000000, TagTick)
          }
        }
        .Packet => {
          if ev.tag == TagAppend && ev.payload.len == 4 {
            idx := #cast(usize, ev.dst)
            r := #cast(u32, ev.payload[0])
            if r > replicated[idx] {
              replicated[idx] = r
              _ = sim.disk_write(&disks[idx], #cast(usize, r - 1) * 4, ev.payload)
              sim.disk_fsync(&disks[idx])
            }
            _ = sim.send(&s, ev.dst, ev.src, TagAck, ev.payload[..1])
          }
        }
      }
    }
    testing.expect(s.now_ns == 200000000, "virtual clock should advance to limit_ns")
    testing.expect(s.dropped_packets > 0, "expected fault injection + partition drops")
    testing.expect(s.delivered_packets > 0, "expected delivered packets")
    return s.trace_hash
  }
}

pub fn test_dst_seed_reproducibility() {
  seed := testing.sim_seed()
  testing.expect_equal(seed, #cast(u64, 1337), "expected --seed 1337")
  h1 := run_cluster(seed)
  h2 := run_cluster(seed)
  testing.expect_equal(h1, h2, "identical seed must produce identical trace hash")
  h3 := run_cluster(seed + 1)
  testing.expect(h1 != h3, "different seeds should produce different traces")
  buf_mem: [64]u8
  b := fmt.buffer(buf_mem[..])
  fmt.print(&b, "TRACE={}", h1)
  console.println(fmt.text(&b))
}

pub fn fuzz_seeded_noop(data: []const u8) {
  if data.len > 1000 { #panic("unexpected length") }
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-dst-') as td:
    work = Path(td)
    (work / 'main_test.dyn').write_text(SIM_TEST)
    r1 = subprocess.run([DYN, 'test', '--nocapture', '--seed', '1337', str(work)], capture_output=True, text=True, timeout=60)
    assert r1.returncode == 0, f'dyn test --seed 1337 failed:\n{r1.stdout}\n{r1.stderr}'
    r2 = subprocess.run([DYN, 'test', '--nocapture', '--seed', '1337', str(work)], capture_output=True, text=True, timeout=60)
    assert r2.returncode == 0, f'dyn test --seed 1337 (2nd run) failed:\n{r2.stdout}\n{r2.stderr}'
    t1 = [l for l in r1.stdout.splitlines() if l.startswith('TRACE=')]
    t2 = [l for l in r2.stdout.splitlines() if l.startswith('TRACE=')]
    assert len(t1) == 1 and t1 == t2, f'trace mismatch across seeded runs: {t1} vs {t2}'

    rf = subprocess.run([DYN, 'fuzz', '--seed', '777', '--iterations', '200', str(work)],
                        capture_output=True, text=True, timeout=60)
    assert rf.returncode == 0 and 'FUZZ fuzz_seeded_noop: OK' in rf.stdout, f'dyn fuzz --seed failed:\n{rf.stdout}\n{rf.stderr}'

print('PASS deterministic-sim: core/sim 22 targets, distributed fault/disk simulation, --seed reproducibility')
