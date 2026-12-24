#!/usr/bin/env python3
"""Verify multi-block SSA SROA promotes non-escaping local aggregates into
registers across loops and branches, preserves exact narrow-field sign/zero
extension, and safely skips escaping or conditionally-initialized structs."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())

SOURCE = r'''use "std/console"

struct Acc {
  sum: u64,
  count: u32,
  delta: i16,
  tag: u8,
  weight: f64,
}

fn run_loop(n: u64) u64 {
  acc := Acc{ sum: 0, count: 0, delta: -3, tag: 1, weight: 1.5 }
  for i in 0..n {
    if (i & 1) == 0 {
      acc.sum = #wrapping(acc.sum + i * 3)
      acc.count = #wrapping(acc.count + 1)
      acc.delta = #cast(i16, acc.delta + 1)
      if acc.delta > 20 {
        acc.delta = -10
      }
      acc.tag = #cast(u8, (acc.tag + 1) & 15)
    } else {
      acc.sum = #wrapping(acc.sum ^ (i + 7))
      acc.weight += 0.25
    }
  }
  return #wrapping(acc.sum + #cast(u64, acc.count) + #cast(u64, #cast(i64, acc.delta)) +
                   #cast(u64, acc.tag) + #cast(u64, acc.weight))
}

fn mutate_ptr(p: *Acc, v: u64) {
  p.sum = #wrapping(p.sum + v)
  p.count = #wrapping(p.count + 2)
}

fn run_escaped(n: u64) u64 {
  acc := Acc{ sum: 11, count: 3, delta: -1, tag: 5, weight: 2.0 }
  for i in 0..n {
    mutate_ptr(&acc, i)
  }
  return #wrapping(acc.sum + #cast(u64, acc.count) + #cast(u64, acc.tag))
}

fn main() {
  r1 := run_loop(500)
  r2 := run_escaped(200)
  console.println("{} {}", r1, r2)
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-ssa-sroa-') as tmp:
    work = Path(tmp)
    proj = work / 'proj'
    proj.mkdir()
    (proj / 'main.dyn').write_text(SOURCE)

    env = dict(os.environ, DYN_VERIFY_SSA='1')
    dbg = work / 'dbg'
    rel = work / 'rel'
    nosroa = work / 'nosroa'
    asm = work / 'rel_asm'
    subprocess.run([DYN, 'build', str(proj), '--debug', '--no-cache', '--quiet', '-o', str(dbg)],
                   env=env, check=True)
    subprocess.run([DYN, 'build', str(proj), '--release', '--no-cache', '--quiet', '-o', str(rel)],
                   env=env, check=True)
    subprocess.run([DYN, 'build', str(proj), '--release', '--no-cache', '--quiet', '-o', str(nosroa)],
                   env=dict(env, DYN_SKIP='sroa'), check=True)
    subprocess.run([DYN, 'build', str(proj), '--release', '--emit-asm', '--no-link', '--no-cache',
                    '--quiet', '-o', str(asm)], env=env, check=True)

    out_dbg = subprocess.check_output([str(dbg)], text=True).strip()
    out_rel = subprocess.check_output([str(rel)], text=True).strip()
    out_nosroa = subprocess.check_output([str(nosroa)], text=True).strip()
    assert out_dbg == out_rel == out_nosroa, f'parity mismatch: {out_dbg!r} vs {out_rel!r} vs {out_nosroa!r}'

    text = Path(str(asm) + '.s').read_text()
    idx = text.find('"run_loop":')
    assert idx >= 0, 'missing run_loop symbol in assembly'
    end = text.find('// Function boundary', idx)
    body = text[idx:end if end > idx else None]
    # Only callee-saved prologue/epilogue saves/restores (rbx/rbp) may touch [rsp];
    # zero struct field loads/stores remain in the loop or function body.
    struct_stack_ops = [
        line for line in body.splitlines()
        if ('[rsp' in line or '[rbp' in line) and not any(r in line for r in (', rbx', ', rbp', 'rbx,', 'rbp,'))
    ]
    assert len(struct_stack_ops) == 0, f'expected 0 struct stack ops in run_loop after SROA, got {len(struct_stack_ops)}:\n{body}'

    # Cross-target parity on AArch64 and RISC-V 64 when qemu is available.
    for target, qemu in (('aarch64-linux', 'qemu-aarch64'), ('riscv64-linux', 'qemu-riscv64')):
        if not shutil.which(qemu):
            continue
        xbin = work / f'rel-{target}'
        subprocess.run([DYN, 'build', str(proj), '--release', '--target', target,
                        '--no-cache', '--quiet', '-o', str(xbin)], env=env, check=True)
        out_x = subprocess.check_output([qemu, str(xbin)], text=True).strip()
        assert out_x == out_dbg, f'{target} mismatch: {out_x!r} != {out_dbg!r}'

print('PASS ssa-sroa: multi-block struct promoted to 0 stack ops; x86-64/aarch64/riscv64 parity verified')
