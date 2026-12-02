#!/usr/bin/env python3
"""End-to-end verification for Slice 5b (Platform Reach):
1. std/os/macos/objc bridge (aarch64-macos & x86_64-macos Mach-O emission)
2. Windows CodeView v4 (.debug$S) + PE IMAGE_DEBUG_DIRECTORY (RSDS) + MSF 7.00 .pdb
3. tools/dyn-bind.py C11 preprocessor + parser + real C/Dyn layout probe
4. std/browser dynamic listener table (>256), panic -> console.error, WebSocket/WebGL2/WebAudio
5. std/os/wasi Preview 2 interface execution under Node node:wasi
"""

from __future__ import annotations

import os
import pathlib
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parent.parent
DYN = pathlib.Path(os.environ.get("DYN", str(ROOT / "build" / "dyn-release"))).resolve()
if not DYN.exists():
    DYN = ROOT / "build" / "dyn"
BIND = ROOT / "tools" / "dyn-bind.py"


def run(cmd: list[str], **kwargs) -> subprocess.CompletedProcess:
    res = subprocess.run(cmd, capture_output=True, text=True, **kwargs)
    if res.returncode != 0:
        raise AssertionError(
            f"command failed ({res.returncode}): {' '.join(cmd)}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return res


def test_macos_objc() -> None:
    print("  [1/5] std/os/macos/objc...")
    with tempfile.TemporaryDirectory(prefix="dyn-objc-") as td:
        d = pathlib.Path(td)
        (d / "main.dyn").write_text(
            """use objc "std/os/macos/objc"

fn main() {
  pool := objc.autorelease_push()
  defer objc.autorelease_pop(pool)
  cls := objc.get_class("NSObject")
  if cls != nil {
    obj := objc.send_id(objc.send_id(cls, objc.sel("alloc")), objc.sel("init"))
    _ = objc.send_bool(obj, objc.sel("isProxy"))
    s := objc.nsstring("hello darwin")
    objc.release(s)
    objc.release(obj)
  }
}
"""
        )
        for target in ("aarch64-macos", "x86_64-macos"):
            obj = d / f"objc_{target}.o"
            run([str(DYN), "build", str(d), "--target", target, "--no-link", "--emit-object", "--no-cache", "--output", str(obj)])
            raw = obj.read_bytes()
            for sym in (b"_objc_getClass", b"_sel_registerName", b"_objc_msgSend", b"_objc_autoreleasePoolPush"):
                assert sym in raw, f"missing {sym!r} in {target} Mach-O"
            run([str(DYN), "check", "--target", target, str(d)])


def test_windows_codeview_pdb() -> None:
    print("  [2/5] Windows CodeView v4 + RSDS + MSF 7.00 PDB...")
    with tempfile.TemporaryDirectory(prefix="dyn-pdb-") as td:
        d = pathlib.Path(td)
        (d / "main.dyn").write_text(
            """pub fn add_pair(a: i64, b: i64) i64 {
  return a + b
}

fn main() {
  x := add_pair(20, 22)
  if x != 42 { #panic("bad sum") }
}
"""
        )
        for target in ("x86_64-windows", "aarch64-windows"):
            exe = d / f"app_{target}.exe"
            pdb = d / f"app_{target}.pdb"
            # Link full PE + sidecar PDB while keeping the emitted .o object
            run([str(DYN), "build", str(d), "--target", target, "--debug-info", "--emit-object", "--no-cache", "--output", str(exe)])
            obj = pathlib.Path(str(exe) + ".o")
            assert obj.is_file(), f"missing emitted COFF object {obj}"
            # Parse COFF header and verify .debug$S with CV_SIGNATURE_C13 (4)
            ob = obj.read_bytes()
            num_sec = struct.unpack_from("<H", ob, 2)[0]
            debug_s_found = False
            for i in range(num_sec):
                sh = 20 + i * 40
                name = ob[sh : sh + 8].rstrip(b"\0")
                if name == b".debug$S":
                    size, raw_off = struct.unpack_from("<II", ob, sh + 16)
                    sec_bytes = ob[raw_off : raw_off + size]
                    assert struct.unpack_from("<I", sec_bytes, 0)[0] == 4, "missing CV_SIGNATURE_C13"
                    assert b"add_pair" in sec_bytes, "missing function symbol in .debug$S"
                    debug_s_found = True
            assert debug_s_found, f"missing .debug$S in {target} COFF object"

            assert exe.is_file(), f"missing {exe}"
            assert pdb.is_file(), f"missing sidecar PDB {pdb}"

            pe = exe.read_bytes()
            pe_off = struct.unpack_from("<I", pe, 0x3C)[0]
            assert pe[pe_off : pe_off + 4] == b"PE\0\0"
            opt = pe_off + 24
            # DataDirectory[6] = IMAGE_DIRECTORY_ENTRY_DEBUG at opt + 112 + 48
            dbg_rva, dbg_size = struct.unpack_from("<II", pe, opt + 112 + 48)
            assert dbg_rva != 0 and dbg_size == 28, f"bad PE debug directory: rva={dbg_rva}, size={dbg_size}"

            # Locate RSDS record in PE
            rsds_pos = pe.find(b"RSDS")
            assert rsds_pos != -1, "RSDS CodeView record missing in PE"
            pe_guid = pe[rsds_pos + 4 : rsds_pos + 20]
            pe_age = struct.unpack_from("<I", pe, rsds_pos + 20)[0]
            assert pe_age == 1
            pdb_name_in_pe = pe[rsds_pos + 24 :].split(b"\0", 1)[0].decode("utf-8")
            assert pdb_name_in_pe.endswith(f"app_{target}.pdb"), f"unexpected RSDS path {pdb_name_in_pe}"

            # Validate MSF 7.00 PDB structure & matching GUID + S_PUB32 symbols
            pb = pdb.read_bytes()
            assert pb.startswith(b"Microsoft C/C++ MSF 7.00\r\n\x1aDS\0\0\0"), "invalid MSF 7.00 magic"
            block_size, fpm, num_blocks, dir_bytes, _, map_block = struct.unpack_from("<6I", pb, 32)
            assert block_size == 4096 and num_blocks * block_size == len(pb)
            dir_block = struct.unpack_from("<I", pb, map_block * block_size)[0]
            dir_data = pb[dir_block * block_size : dir_block * block_size + dir_bytes]
            num_streams = struct.unpack_from("<I", dir_data, 0)[0]
            assert num_streams >= 9, num_streams
            stream_sizes = struct.unpack_from(f"<{num_streams}I", dir_data, 4)
            # Locate Stream 1 (PDB Info) and Stream 5 (Symbol Records)
            cursor = 4 + 4 * num_streams
            stream_blocks = []
            for sz in stream_sizes:
                nb = (sz + block_size - 1) // block_size if sz else 0
                blks = list(struct.unpack_from(f"<{nb}I", dir_data, cursor))
                cursor += 4 * nb
                stream_blocks.append(blks)
            s1 = pb[stream_blocks[1][0] * block_size : stream_blocks[1][0] * block_size + stream_sizes[1]]
            ver, _, age = struct.unpack_from("<3I", s1, 0)
            pdb_guid = s1[12:28]
            assert ver == 20000404 and age == 1 and pdb_guid == pe_guid, "PDB GUID/version mismatch with PE RSDS"
            s5 = b"".join(pb[b * block_size : (b + 1) * block_size] for b in stream_blocks[5])[: stream_sizes[5]]
            assert b"add_pair" in s5, "missing S_PUB32 symbol for add_pair in PDB stream 5"


def test_dyn_bind_c11() -> None:
    print("  [3/5] tools/dyn-bind.py C11 preprocessor + parser + layout verification...")
    with tempfile.TemporaryDirectory(prefix="dyn-bind-") as td:
        d = pathlib.Path(td)
        inc = d / "inc"
        inc.mkdir()
        (inc / "common.h").write_text(
            """#pragma once
#define API_VERSION (1 << 4)
#define MAKE_TAG(a, b) a ## _ ## b
"""
        )
        hdr = d / "sample.h"
        hdr.write_text(
            """#include <stdint.h>
#include "common.h"

#define ENABLE_EXTRA 1
#if defined(ENABLE_EXTRA) && (API_VERSION == 16)
#define MAGIC_CODE (0x100 + 42)
#else
#define MAGIC_CODE 0
#endif

enum Mode {
  MODE_OFF = 0,
  MODE_FAST = 1 << 2,
  MODE_MAX = MODE_FAST + 1,
};

typedef struct __attribute__((packed)) {
  uint32_t kind : 4;
  uint32_t flags : 4;
  uint32_t payload : 24;
  uint16_t port;
} PacketHdr;

typedef union {
  int32_t as_i32;
  float as_f32;
  uint64_t as_u64;
} ScalarBox;

struct __attribute__((aligned(32))) AlignedBlock {
  uint64_t a;
  uint64_t b;
};

typedef int (*CallbackFn)(int code, const char *msg);

int MAKE_TAG(sample, init)(PacketHdr *hdr, ScalarBox *box, CallbackFn cb);
"""
        )
        out_dyn = d / "bindings.dyn"
        rep_json = d / "report.json"
        run(
            [
                sys.executable,
                str(BIND),
                str(hdr),
                "-I",
                str(inc),
                "-o",
                str(out_dyn),
                "--report",
                str(rep_json),
                "--verify-layout",
                "x86_64-linux",
                "--dyn",
                str(DYN),
                "--run-layout",
            ]
        )
        gen = out_dyn.read_text()
        assert "pub const MAGIC_CODE: u64 = 298" in gen, gen
        assert "pub const MODE_FAST: Mode = 4" in gen, gen
        assert "pub packed struct PacketHdr {" in gen, gen
        assert "kind: u32 : 4," in gen, gen
        assert "pub union ScalarBox {" in gen, gen
        assert "pub align(32) struct AlignedBlock {" in gen, gen
        assert "pub type CallbackFn = fn(i32, *const c.char) i32" in gen, gen
        assert 'pub extern fn sample_init "sample_init"(hdr: *PacketHdr, box: *ScalarBox, cb: CallbackFn) i32' in gen, gen


def test_browser_upgrades() -> None:
    print("  [4/5] std/browser dynamic listeners (>256), WebSocket/WebGL2/WebAudio, panic -> console.error...")
    node = shutil.which("node")
    assert node, "node required for browser wasm verification"
    with tempfile.TemporaryDirectory(prefix="dyn-browser-") as td:
        d = pathlib.Path(td)
        (d / "main.dyn").write_text(
            """use browser "std/browser"
use dom "std/browser/dom"
use ws "std/browser/websocket"
use gl "std/browser/webgl"
use audio "std/browser/audio"

counter: u32 = 0

fn on_ev(ev: browser.Event, ctx: usize) {
  _ = ev
  counter += #cast(u32, ctx)
}

export fn run_many_listeners "run_many_listeners"() u32 {
  last := browser.Listener{}
  for i in 0..310 {
    l := browser.listen(on_ev, 1) catch { #panic("listener table failed to grow") }
    last = l
  }
  return last.slot
}

export fn get_counter "get_counter"() u32 {
  return counter
}

export fn trigger_panic "trigger_panic"() {
  #panic("boom from browser")
}

export fn touch_apis "touch_apis"() {
  // Ensure WebSocket, WebGL2, WebAudio imports link cleanly into APP.js glue.
  l := browser.listen(on_ev, 0) catch { return }
  s := ws.connect("wss://example.test", l) catch { return }
  _ = ws.state(s)
  ws.close(s, 1000, "done")
  el := dom.create("canvas")
  gctx := gl.context(el) catch { return }
  gl.clear_color(gctx, 0.0, 0.0, 0.0, 1.0)
  gl.clear(gctx, gl.COLOR_BUFFER_BIT)
  actx := audio.context() catch { return }
  osc := audio.oscillator(actx, audio.WAVE_SINE, 440.0) catch { return }
  audio.connect_destination(actx, osc)
  audio.start(osc, 0.0)
}

fn main() {
  browser.log("browser_ready")
}
"""
        )
        wasm = d / "app.wasm"
        run([str(DYN), "build", str(d), "--target", "wasm32-browser", "--no-cache", "--output", str(wasm)])
        js_glue = (d / "app.js").read_text()
        for sym in ("browser_ws_connect", "browser_gl_context", "browser_audio_oscillator", "browser_console_write"):
            assert sym in js_glue, f"missing {sym} in generated app.js glue"

        # Execute in Node: verify >256 listeners grow + dispatch AND panic prints to console.error before trap!
        runner = d / "check.mjs"
        runner.write_text(
            f"""import fs from 'node:fs';
const errors = [];
const logs = [];
let memory;
const dec = new TextDecoder();
const env = {{
  browser_console_write(level, ptr, len) {{
    const s = dec.decode(new Uint8Array(memory.buffer, ptr >>> 0, len >>> 0));
    if (level === 2) errors.push(s); else logs.push(s);
  }},
  browser_ws_connect() {{ return 0; }},
  browser_ws_state() {{ return 3; }},
  browser_ws_close() {{}},
  browser_dom_create() {{ return 1; }},
  browser_gl_context() {{ return 0; }},
  browser_gl_clear_color() {{}},
  browser_gl_clear() {{}},
  browser_audio_context() {{ return 0; }},
  browser_audio_oscillator() {{ return 0; }},
  browser_audio_connect_destination() {{}},
  browser_audio_start() {{}},
}};
const bytes = fs.readFileSync({str(wasm)!r});
const {{ instance }} = await WebAssembly.instantiate(bytes, {{ env }});
memory = instance.exports.memory;
instance.exports.dyn_initialize();
instance.exports.main();
if (!logs.includes('browser_ready')) throw new Error('missing browser_ready');
const lastSlot = instance.exports.run_many_listeners();
if (lastSlot < 309) throw new Error('expected >= 309 slots, got ' + lastSlot);
instance.exports.browser_dispatch(lastSlot, 0);
if (instance.exports.get_counter() !== 1) throw new Error('dispatch failed on dynamic slot');
let trapped = false;
try {{
  instance.exports.trigger_panic();
}} catch (e) {{
  trapped = true;
}}
if (!trapped) throw new Error('expected panic trap');
if (!errors.includes('boom from browser')) throw new Error('expected console.error panic message, got ' + JSON.stringify(errors));
console.log('BROWSER_OK');
"""
        )
        res = run([node, str(runner)])
        assert "BROWSER_OK" in res.stdout, res.stdout


def test_wasi_preview2() -> None:
    print("  [5/5] std/os/wasi Preview 2 under Node node:wasi...")
    node = shutil.which("node")
    assert node, "node required for WASI execution"
    with tempfile.TemporaryDirectory(prefix="dyn-wasi2-") as td:
        d = pathlib.Path(td)
        (d / "main.dyn").write_text(
            """use wasi "std/os/wasi"

fn main() {
  t0 := wasi.monotonic_now()
  dt := wasi.wall_now()
  if dt.seconds == 0 { #panic("wall_now zero") }
  r := wasi.get_random_u64() catch { #panic("random failed") }
  _ = r
  p := wasi.subscribe_instant(t0)
  plist: [1]wasi.Pollable = [p]
  ready: [1]u32
  n := wasi.poll_list(plist[..], ready[..])
  if n != 1 || ready[0] != 0 { #panic("poll_list failed") }
  out := wasi.stdout_stream()
  wasi.stream_blocking_write_and_flush(&out, "WASI_P2_OK\\n") catch { #panic("stream write") }
}
"""
        )
        wasm = d / "wasi2.wasm"
        run([str(DYN), "build", str(d), "--target", "wasm32-wasi", "--no-cache", "--output", str(wasm)])
        runner = d / "run_wasi.mjs"
        runner.write_text(
            f"""import fs from 'node:fs';
import {{ WASI }} from 'node:wasi';
const wasi = new WASI({{ version: 'preview1', args: ['wasi2'] }});
const mod = await WebAssembly.compile(fs.readFileSync({str(wasm)!r}));
const inst = await WebAssembly.instantiate(mod, wasi.getImportObject());
wasi.start(inst);
"""
        )
        res = run([node, str(runner)])
        assert "WASI_P2_OK" in res.stdout, res.stdout


def main() -> int:
    test_macos_objc()
    test_windows_codeview_pdb()
    test_dyn_bind_c11()
    test_browser_upgrades()
    test_wasi_preview2()
    print("PASS slice5b-platform")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
