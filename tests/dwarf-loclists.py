#!/usr/bin/env python3
"""Verify DWARF 4 .debug_loc register location lists and DW_TAG_subprogram return types
across x86_64-linux, aarch64-linux, riscv64-linux, aarch64-macos (+ dsymutil), and
x86_64-windows, plus live GDB inspection of --release --debug-info binaries (-O2 and -O3)."""
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
DWARFDUMP = shutil.which(os.environ.get('LLVM_DWARFDUMP', 'llvm-dwarfdump'))
READELF = shutil.which('readelf')
DSYMUTIL = shutil.which(os.environ.get('DSYMUTIL', 'dsymutil'))
GDB = shutil.which('gdb')

SOURCE = '''struct Big { a: i64, b: i64, c: i64, d: i64 }

sink_fn: fn(i64) i64 = sink
add_fn: fn(i64, i64) i64 = add_i64
mix_fn: fn(f64, f64) f64 = mix_f64
str_fn: fn(str) i64 = str_inspect
big_fn: fn(Big) i64 = sum_big
loop_fn: fn(i64) i64 = loop_sum
unused_fn: fn(i64, i64) i64 = with_unused
nop_fn: fn(i64) = nothing
toggle: i64 = 0

fn sink(x: i64) i64 {
  return x * 3 + 1
}
fn sink_alt(x: i64) i64 { return x }

fn add_i64(a: i64, b: i64) i64 {
  sum := a + b
  k := sink_fn(a)
  sum = sum + k
  return sum
}
fn add_alt(a: i64, b: i64) i64 { return a - b }

fn mix_f64(x: f64, y: f64) f64 {
  z := x * 2.0 + y
  _ = sink_fn(1)
  return z + y
}
fn mix_alt(x: f64, y: f64) f64 { return x - y }

fn str_inspect(s: str) i64 {
  n := #cast(i64, s.len)
  c := #cast(i64, s[0])
  k := sink_fn(n)
  return n + c + k
}
fn str_alt(s: str) i64 { return #cast(i64, s.len) }

fn sum_big(b: Big) i64 {
  k := sink_fn(b.a)
  return k + b.b + b.c + b.d
}
fn big_alt(b: Big) i64 { return b.a }

fn loop_sum(n: i64) i64 {
  acc: i64 = 0
  i: i64 = 1
  for i <= n {
    acc = acc + i
    i = i + 1
  }
  return acc
}
fn loop_alt(n: i64) i64 { return n }

fn with_unused(keep: i64, drop: i64) i64 {
  _ = drop
  return keep + 5
}
fn unused_alt(a: i64, b: i64) i64 { return a + b }

fn nothing(x: i64) {
  _ = sink_fn(x)
}
fn nop_alt(x: i64) { _ = x }

fn main() {
  if toggle != 0 {
    sink_fn = sink_alt
    add_fn = add_alt
    mix_fn = mix_alt
    str_fn = str_alt
    big_fn = big_alt
    loop_fn = loop_alt
    unused_fn = unused_alt
    nop_fn = nop_alt
  }
  r1 := add_fn(10, 20)
  r2 := mix_fn(1.5, 2.25)
  r3 := str_fn("hello")
  r4 := big_fn(Big{a: 1, b: 2, c: 3, d: 4})
  r5 := loop_fn(5)
  r6 := unused_fn(7, 99)
  nop_fn(r1)
  if r1 != 61 || r2 != 7.5 || r3 != 125 || r4 != 13 || r5 != 15 || r6 != 12 {
    #panic("bad")
  }
}
'''


def run(*args):
    p = subprocess.run([str(x) for x in args], cwd=ROOT, text=True,
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
    assert p.returncode == 0, (args, p.returncode, p.stdout, p.stderr)
    return p


def subprogram_block(dump, name):
    marker = f'DW_AT_name\t("{name}")'
    idx = dump.find(marker)
    assert idx != -1, f'missing DW_TAG_subprogram for {name}'
    start = dump.rfind('DW_TAG_subprogram', 0, idx)
    assert start != -1, f'DW_AT_name("{name}") not under DW_TAG_subprogram'
    nxt = dump.find('DW_TAG_subprogram', idx)
    return dump[start:nxt if nxt != -1 else len(dump)]


def verify_dwarf_dump(path, target):
    assert DWARFDUMP, 'llvm-dwarfdump is required'
    ver = run(DWARFDUMP, '--verify', path)
    assert 'No errors.' in ver.stdout, (target, ver.stdout, ver.stderr)

    dump = run(DWARFDUMP, '--debug-info', '--debug-loc', path).stdout

    # 1. Subprogram return types (DW_AT_type present for non-void, absent for void).
    for fn_name, ret_type in (('add_i64', 'i64'), ('mix_f64', 'f64'),
                              ('str_inspect', 'i64'), ('sum_big', 'i64'),
                              ('loop_sum', 'i64'), ('with_unused', 'i64')):
        blk = subprogram_block(dump, fn_name)
        header = blk[:blk.find('DW_TAG_formal_parameter')]
        assert f'DW_AT_type\t(' in header and f'"{ret_type}"' in header, (target, fn_name, header)

    void_blk = subprogram_block(dump, 'nothing')
    void_hdr = void_blk[:void_blk.find('DW_TAG_formal_parameter')]
    assert 'DW_AT_type' not in void_hdr, (target, 'void function should omit DW_AT_type', void_hdr)

    # 2. Register-allocated integer parameter & mutated local in add_i64.
    add_blk = subprogram_block(dump, 'add_i64')
    assert 'DW_OP_reg' in add_blk, (target, 'add_i64 missing register location', add_blk)
    assert 'DW_AT_name\t("sum")' in add_blk, (target, 'add_i64 missing sum local', add_blk)

    # 3. FP register parameter + spilled/call-saved local in mix_f64.
    mix_blk = subprogram_block(dump, 'mix_f64')
    if target.startswith('x86_64'):
        assert 'XMM' in mix_blk, (target, 'mix_f64 missing XMM register', mix_blk)
    elif target.startswith('aarch64'):
        assert 'DW_OP_regx' in mix_blk or re.search(r'DW_OP_reg\d+\s+[DV]\d+', mix_blk) or re.search(r'\b[DV]\d+\b', mix_blk), (target, mix_blk)
    elif target.startswith('riscv64'):
        assert 'DW_OP_regx' in mix_blk or re.search(r'\bF\d+\b', mix_blk), (target, mix_blk)
    if target != 'x86_64-windows':
        assert 'DW_OP_fbreg' in mix_blk, (target, 'mix_f64 missing spilled/call-saved fbreg location', mix_blk)
    else:
        # Win64 ABI has callee-saved XMM6-XMM15, so y/z stay in XMM regs across the call.
        assert 'DW_OP_reg23 XMM6' in mix_blk or 'DW_OP_fbreg' in mix_blk, (target, mix_blk)

    # 4. Pair value (str) using DW_OP_piece 0x8.
    str_blk = subprogram_block(dump, 'str_inspect')
    assert 'DW_OP_piece 0x8' in str_blk, (target, 'str_inspect missing DW_OP_piece 0x8', str_blk)

    # 5. Pointer-aliased / in-place stack aggregate parameter Big.
    big_blk = subprogram_block(dump, 'sum_big')
    assert 'DW_AT_name\t("b")' in big_blk and ('DW_OP_breg' in big_blk or 'DW_OP_fbreg' in big_blk), (target, big_blk)

    # 6. Loop-carried phi local in loop_sum.
    loop_blk = subprogram_block(dump, 'loop_sum')
    assert 'DW_AT_name\t("acc")' in loop_blk and 'DW_OP_reg' in loop_blk, (target, loop_blk)

    # 7. Unused parameter still appears in formal_parameter DIEs for ptype.
    unused_blk = subprogram_block(dump, 'with_unused')
    assert 'DW_AT_name\t("keep")' in unused_blk and 'DW_AT_name\t("drop")' in unused_blk, (target, unused_blk)

    # 8. On ELF targets, also verify readelf parses .debug_info and .debug_loc cleanly.
    if READELF and target.endswith('-linux'):
        re_out = run(READELF, '--debug-dump=info,loc', path)
        assert 'DW_OP_piece' in re_out.stdout, (target, 'readelf missing DW_OP_piece')
        assert 'DW_AT_type' in re_out.stdout, (target, 'readelf missing DW_AT_type')


def verify_gdb(exe, opt_label):
    if not (sys.platform.startswith('linux') and platform.machine() == 'x86_64' and GDB):
        return
    g = run(
        GDB, '-batch', '-nx',
        '-ex', 'set debuginfod enabled off',
        '-ex', 'ptype add_i64',
        '-ex', 'ptype mix_f64',
        '-ex', 'ptype sum_big',
        '-ex', 'ptype nothing',
        '-ex', 'ptype with_unused',
        '-ex', 'break add_i64',
        '-ex', 'break mix_f64',
        '-ex', 'break str_inspect',
        '-ex', 'break sum_big',
        '-ex', 'break loop_sum',
        '-ex', 'run',
        # In add_i64: check register args, mutated sum, k after call, and finish return value.
        '-ex', 'info args',
        '-ex', 'next',
        '-ex', 'info locals',
        '-ex', 'next',
        '-ex', 'info locals',
        '-ex', 'finish',
        # In mix_f64: check XMM args, local z, step into sink & inspect caller's y/z via save/spill slot!
        '-ex', 'continue',
        '-ex', 'info args',
        '-ex', 'next',
        '-ex', 'info locals',
        '-ex', 'step',
        '-ex', 'up',
        '-ex', 'print y',
        '-ex', 'print z',
        '-ex', 'down',
        '-ex', 'finish',
        '-ex', 'finish',
        # In str_inspect: check str pair (DW_OP_piece 8) and finish return value.
        '-ex', 'continue',
        '-ex', 'info args',
        '-ex', 'print *s.data@s.len',
        '-ex', 'finish',
        # In sum_big: check aggregate parameter Big and finish return value.
        '-ex', 'continue',
        '-ex', 'info args',
        '-ex', 'print b',
        '-ex', 'finish',
        # In loop_sum: check loop arg n and finish return value.
        '-ex', 'continue',
        '-ex', 'info args',
        '-ex', 'finish',
        exe,
    )
    out = g.stdout
    expected = [
        'type = i64 (i64, i64)',
        'type = f64 (f64, f64)',
        'type = i64 (struct Big)',
        'type = void (i64)',
        'a = 10',
        'b = 20',
        'sum = 30',
        'k = 31',
        'Value returned is $1 = 61',
        'x = 1.5',
        'y = 2.25',
        'z = 5.25',
        '$2 = 2.25',
        '$3 = 5.25',
        'Value returned is $5 = 7.5',
        'len = 5}',
        '$6 = "hello"',
        'Value returned is $7 = 125',
        'b = {a = 1, b = 2, c = 3, d = 4}',
        'Value returned is $9 = 13',
        'n = 5',
        'Value returned is $10 = 15',
    ]
    for needle in expected:
        assert needle in out, (opt_label, needle, out, g.stderr)


with tempfile.TemporaryDirectory(prefix='dyn-dwarf-loclists-') as directory:
    work = Path(directory)
    app = work / 'app'
    app.mkdir()
    (app / 'main.dyn').write_text(SOURCE)

    # 1. Cross-target object / executable DWARF verification (--release --debug-info).
    for target in ('x86_64-linux', 'aarch64-linux', 'riscv64-linux', 'x86_64-windows'):
        out_base = work / target
        if target == 'x86_64-linux':
            run(DYN, 'build', app, '--release', '--debug-info', '--no-cache',
                '--target', target, '-o', out_base)
            verify_dwarf_dump(out_base, target)
            verify_gdb(out_base, 'x86_64-linux -O2')
        else:
            run(DYN, 'build', app, '--release', '--debug-info', '--no-cache',
                '--no-link', '--emit-object', '--target', target, '-o', out_base)
            verify_dwarf_dump(out_base.with_suffix('.o'), target)

    # 2. x86_64-linux -O3 --release --debug-info verification + live GDB.
    exe_o3 = work / 'x86_64-linux-o3'
    run(DYN, 'build', app, '--release', '--opt-level', '3', '--debug-info', '--no-cache',
        '--target', 'x86_64-linux', '-o', exe_o3)
    verify_dwarf_dump(exe_o3, 'x86_64-linux-o3')
    verify_gdb(exe_o3, 'x86_64-linux -O3')

    # 3. aarch64-macos object + executable + dsymutil + llvm-dwarfdump --verify on .dSYM.
    mac_exe = work / 'aarch64-macos'
    run(DYN, 'build', app, '--release', '--debug-info', '--no-cache',
        '--target', 'aarch64-macos', '-o', mac_exe)
    mac_obj = work / 'aarch64-macos.dynnative.o'
    assert mac_obj.is_file(), mac_obj
    verify_dwarf_dump(mac_obj, 'aarch64-macos')
    if DSYMUTIL and DWARFDUMP:
        dsym_dir = work / 'aarch64-macos.dSYM'
        dsym = run(DSYMUTIL, mac_exe, '-o', dsym_dir)
        assert not dsym.stderr.strip(), f'dsymutil warnings:\n{dsym.stderr}'
        dwarf_bin = dsym_dir / 'Contents/Resources/DWARF' / mac_exe.name
        assert dwarf_bin.is_file(), dwarf_bin
        ver = run(DWARFDUMP, '--verify', dwarf_bin)
        assert 'No errors.' in ver.stdout, (ver.stdout, ver.stderr)

print('PASS DWARF 4 .debug_loc register location lists & function return types '
      '(x86_64/aarch64/riscv64/macos+dsymutil/windows, -O2/-O3, live GDB)')
