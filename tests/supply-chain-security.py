#!/usr/bin/env python3
"""Verify dyn.dcf allow capabilities, dyn vet --caps, binary blob checks, and Trojan Source rejection."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))


def run_dyn(*args, cwd=None):
    return subprocess.run([DYN, *args], cwd=cwd, capture_output=True, text=True, env=ENV, timeout=60)


with tempfile.TemporaryDirectory(prefix='dyn-supply-chain-') as tmp:
    proj = Path(tmp) / 'app'
    (proj / 'deps' / 'pure_math').mkdir(parents=True)
    (proj / 'deps' / 'net_lib').mkdir(parents=True)
    (proj / 'deps' / 'raw_lib').mkdir(parents=True)
    (proj / 'deps' / 'bin_lib').mkdir(parents=True)

    (proj / 'deps' / 'pure_math' / 'math.dyn').write_text('pub fn add(a: i32, b: i32) i32 { return a + b }\n')
    (proj / 'deps' / 'net_lib' / 'net.dyn').write_text('use "std/net/socket"\npub fn port() u16 { _ = socket.ipv4(127, 0, 0, 1, 80)\n return 80 }\n')
    (proj / 'deps' / 'raw_lib' / 'raw.dyn').write_text('#file(raw)\npub fn peek(x: *i32) u32 { return (#cast(*u32, x)).* }\n')
    (proj / 'deps' / 'bin_lib' / 'lib.dyn').write_text('pub fn ok() i32 { return 1 }\n')
    (proj / 'deps' / 'bin_lib' / 'hidden.bin').write_bytes(b'\x7fELF\x02\x01\x01\x00' + b'\x00' * 16)

    (proj / 'main.dyn').write_text(
        'use pm "deps/pure_math"\n'
        'use nl "deps/net_lib"\n'
        'fn main() {\n'
        '  _ = pm.add(1, 2)\n'
        '  _ = nl.port()\n'
        '}\n'
    )

    # 1. dyn.dcf with exact allow lists passes and `dyn vet --caps` prints capabilities
    (proj / 'dyn.dcf').write_text(
        'dependencies {\n'
        '  pure_math { git = ../pure_math, allow = [] }\n'
        '  net_lib { git = ../net_lib, allow = [net, env] }\n'
        '}\n'
    )
    p = run_dyn('check', '--no-cache', str(proj))
    assert p.returncode == 0, p.stdout + p.stderr

    p = run_dyn('vet', '--caps', '--no-cache', str(proj))
    assert p.returncode == 0, p.stdout + p.stderr
    assert 'deps/pure_math' in p.stdout and 'pure' in p.stdout, p.stdout
    assert 'deps/net_lib' in p.stdout and 'net' in p.stdout, p.stdout

    # 2. Tightening net_lib to allow = [] fails at compile time
    (proj / 'dyn.dcf').write_text(
        'dependencies {\n'
        '  pure_math { git = ../pure_math, allow = [] }\n'
        '  net_lib { git = ../net_lib, allow = [] }\n'
        '}\n'
    )
    p = run_dyn('check', '--no-cache', str(proj))
    assert p.returncode != 0, 'expected net_lib to fail allow = []'
    assert 'disallowed capability' in p.stderr and 'net' in p.stderr, p.stderr

    # 3. #file(raw) dependency fails allow = [] and passes allow = [raw]
    (proj / 'main.dyn').write_text(
        'use rl "deps/raw_lib"\n'
        'fn main() {\n  x: i32 = 5\n  _ = rl.peek(&x)\n}\n'
    )
    (proj / 'dyn.dcf').write_text('dependencies { raw_lib { git = ../raw_lib, allow = [] } }\n')
    p = run_dyn('check', '--no-cache', str(proj))
    assert p.returncode != 0 and 'raw' in p.stderr, p.stderr

    (proj / 'dyn.dcf').write_text('dependencies { raw_lib { git = ../raw_lib, allow = [raw] } }\n')
    p = run_dyn('check', '--no-cache', str(proj))
    assert p.returncode == 0, p.stdout + p.stderr

    # 4. Hidden ELF binary blob inside deps/bin_lib triggers ffi disallow under allow = []
    (proj / 'main.dyn').write_text('use bl "deps/bin_lib"\nfn main() { _ = bl.ok() }\n')
    (proj / 'dyn.dcf').write_text('dependencies { bin_lib { git = ../bin_lib, allow = [] } }\n')
    p = run_dyn('check', '--no-cache', str(proj))
    assert p.returncode != 0 and 'prebuilt binary file' in p.stderr, p.stderr

    # 5. Trojan Source (Unicode BiDi override U+202E) rejected
    trojan = Path(tmp) / 'trojan'
    trojan.mkdir()
    (trojan / 'main.dyn').write_text('fn main() {\n  // \u202e evil\n}\n', encoding='utf-8')
    p = run_dyn('check', '--no-cache', str(trojan))
    assert p.returncode != 0 and 'Trojan Source' in (p.stdout + p.stderr), p.stdout + p.stderr

print('PASS supply-chain-security: dyn.dcf allow, vet --caps, binary blob detection, Trojan Source')
