#!/usr/bin/env python3
"""Regression test for Bug 1: ssa_landing / ssa_edge_moves_nothing must evaluate
phi edge locations using the edge's own block cache state rather than mutable
emission-time val_reg/val_slot state left over from loop-cached blocks or splits.

Reproduces the `strings.trim(json.get<str>(props, key) catch "")` spilled-len
phi pattern where the spilled len phi is loop-cached into `%rcx` inside the
inlined trim loop, across --debug and --release (-O1, -O2, -O3), plus
cross-target emission for aarch64-macos and riscv64-linux."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build' / ('dyn-release.exe' if os.name == 'nt' else 'dyn-release'))).resolve())

PROGRAM = r'''
use "core/bytes"
use "core/encoding/json"
use "core/strings"

struct Creds {
  access_key: str,
  secret_key: str,
  session_token: str,
  region: str,
}

fn trim_ascii(s: str) str {
  return strings.trim(s)
}

fn validate_endpoint(ep: str) str {
  if ep.len < 7 { return "short endpoint" }
  return ""
}

fn trim_trailing_slash(ep: str) str {
  end := ep.len
  for end > 0 && ep[end - 1] == '/' {
    end -= 1
  }
  return ep[0..end]
}

fn is_loopback_endpoint(ep: str) bool {
  return strings.starts_with(ep, "http://127.0.0.1") || strings.starts_with(ep, "http://localhost")
}

fn is_valid_region(reg: str) bool {
  if reg.len == 0 { return false }
  for i in 0..reg.len {
    c := reg[i]
    ok := (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'
    if !ok { return false }
  }
  return true
}

fn fallback_str(val: str, def: str) str {
  if val.len > 0 { return val }
  return def
}

fn resolve_creds_and_ep(props: *const json.Value, ep_out: *str, creds_out: *Creds) str in region {
  raw_ep := trim_ascii(json.get<str>(props, "endpoint") catch "")
  if raw_ep.len > 0 {
    ep_err := validate_endpoint(raw_ep)
    if ep_err.len > 0 { return ep_err }
    raw_ep = trim_trailing_slash(raw_ep)
  }
  ep_out.* = raw_ep

  ak := json.get<str>(props, "access_key") catch ""
  if ak.len == 0 { ak = fallback_str("", "") }
  sk := json.get<str>(props, "secret_key") catch ""
  if sk.len == 0 { sk = fallback_str("", "") }
  st := json.get<str>(props, "session_token") catch ""
  if st.len == 0 { st = fallback_str("", "") }
  reg := trim_ascii(json.get<str>(props, "region") catch "")
  if reg.len == 0 { reg = trim_ascii(fallback_str("", "us-east-1")) }
  if !is_valid_region(reg) {
    return strings.format("invalid region '{}'", reg)
  }
  if ak.len == 0 || sk.len == 0 {
    if is_loopback_endpoint(raw_ep) {
      if ak.len == 0 { ak = "test" }
      if sk.len == 0 { sk = "test" }
    } else {
      return "missing creds"
    }
  }
  creds_out.* = .{ access_key: ak, secret_key: sk, session_token: st, region: reg }
  return ""
}

fn dirty_stack(seed: u64) u64 {
  buf: [64]u64
  acc: u64 = seed
  for i in 0..64 {
    acc = (acc >> 7) ^ ((acc & 0xffffffff) << 11) ^ (#cast(u64, i) | 0xdeadbeef00000000)
    buf[i] = acc
  }
  return buf[seed & 63] ^ buf[(seed + 17) & 63]
}

fn check_case(src: str, want_ep: str, want_ak: str, want_sk: str, want_st: str, want_reg: str) {
  region {
    _ = dirty_stack(0x123456789abcdef0)
    doc := json.parse(src) catch { #panic("json parse") }
    ep: str = ""
    creds := Creds{ access_key: "", secret_key: "", session_token: "", region: "" }
    err := resolve_creds_and_ep(doc, &ep, &creds)
    if err.len != 0 { #panic("unexpected resolve error") }
    if ep.len != want_ep.len || !bytes.equal(#cast([]const u8, ep), #cast([]const u8, want_ep)) {
      #panic("endpoint mismatch")
    }
    if creds.access_key.len != want_ak.len || !bytes.equal(#cast([]const u8, creds.access_key), #cast([]const u8, want_ak)) {
      #panic("access_key mismatch")
    }
    if creds.secret_key.len != want_sk.len || !bytes.equal(#cast([]const u8, creds.secret_key), #cast([]const u8, want_sk)) {
      #panic("secret_key mismatch")
    }
    if creds.session_token.len != want_st.len || !bytes.equal(#cast([]const u8, creds.session_token), #cast([]const u8, want_st)) {
      #panic("session_token mismatch")
    }
    if creds.region.len != want_reg.len || !bytes.equal(#cast([]const u8, creds.region), #cast([]const u8, want_reg)) {
      #panic("region mismatch")
    }
  }
}

fn main() {
  check_case(
    "{\"endpoint\":\"  http://127.0.0.1:4566/  \",\"access_key\":\"AKIA1\",\"secret_key\":\"SECRET1\",\"session_token\":\"TOK1\",\"region\":\"  eu-west-1\\t\"}",
    "http://127.0.0.1:4566",
    "AKIA1",
    "SECRET1",
    "TOK1",
    "eu-west-1",
  )
  check_case(
    "{\"endpoint\":\"https://s3.amazonaws.com\",\"access_key\":\"AK2\",\"secret_key\":\"SK2\",\"region\":\"us-west-2\"}",
    "https://s3.amazonaws.com",
    "AK2",
    "SK2",
    "",
    "us-west-2",
  )
  check_case(
    "{\"access_key\":\"AK3\",\"secret_key\":\"SK3\"}",
    "",
    "AK3",
    "SK3",
    "",
    "us-east-1",
  )
  check_case(
    "{\"endpoint\":\"  http://127.0.0.1:9000  \",\"region\":\"  \\n \"}",
    "http://127.0.0.1:9000",
    "test",
    "test",
    "",
    "us-east-1",
  )
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-o2-edge-copy-') as tmp:
    work = Path(tmp)
    proj = work / 'proj'
    proj.mkdir()
    (proj / 'main.dyn').write_text(PROGRAM)

    modes = [
        ('debug', ['--debug']),
        ('O1', ['--release', '--opt-level', '1']),
        ('O2', ['--release', '--opt-level', '2']),
        ('O3', ['--release', '--opt-level', '3']),
    ]
    for label, flags in modes:
        out = work / f'bin-{label}'
        cmd = [DYN, 'build', str(proj), *flags, '--no-cache', '--quiet', '--output', str(out)]
        if label == 'O2':
            cmd = [DYN, 'build', str(proj), *flags, '--no-cache', '--opt-remarks', '--output', str(out)]
        build = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
        assert build.returncode == 0, f'{label} build failed:\n{build.stdout}\n{build.stderr}'
        if label == 'O2':
            remarks = build.stdout + build.stderr
            m = re.search(r'resolve_creds_and_ep: SSA code generation, (\d+) spill slots, (\d+) loop-cached values', remarks)
            assert m is not None, remarks
            assert int(m.group(1)) >= 1 and int(m.group(2)) >= 1, f'expected spills and loop-cached values: {m.group(0)}'
        run = subprocess.run([str(out)], capture_output=True, text=True, timeout=30)
        assert run.returncode == 0, f'{label} run failed (rc={run.returncode}):\n{run.stdout}\n{run.stderr}'

    for target in ('aarch64-macos', 'riscv64-linux'):
        out = work / f'cross-{target}.o'
        res = subprocess.run(
            [DYN, 'build', str(proj), '--target', target, '--release', '--emit-object', '--no-cache', '--quiet', '--output', str(out)],
            capture_output=True,
            text=True,
            timeout=180,
        )
        assert res.returncode == 0, f'{target} cross build failed:\n{res.stdout}\n{res.stderr}'

print('PASS o2-edge-copy-landing (debug, -O1, -O2, -O3 + aarch64-macos/riscv64-linux)')
