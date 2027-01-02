#!/usr/bin/env python3
"""Stage 1 self-host oracle: selfhost/modules matches the C frontend's loaded
file sets, platform selection (#file(target(...))), and declarations across
real programs and targets, and enforces import-cycle and duplicate-decl rules."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
EXE = '.exe' if os.name == 'nt' else ''
DYN = str(Path(os.environ.get('DYN', ROOT / ('build/dyn-release' + EXE))).resolve())


def parse_dump(text: str):
    modules = []
    cur = None
    for line in text.splitlines():
        if line.startswith('module '):
            cur = {'dir': line[7:], 'files': [], 'skipped': [], 'decls': []}
            modules.append(cur)
        elif line.startswith('  file ') and cur is not None:
            cur['files'].append(str(Path(cur['dir']) / line[7:]))
        elif line.startswith('  skipped ') and cur is not None:
            cur['skipped'].append(str(Path(cur['dir']) / line[10:]))
        elif line.startswith('  decl ') and cur is not None:
            parts = line[7:].split(' ')
            cur['decls'].append((parts[0], parts[1], parts[2], parts[3]))
    return modules


def main():
    env = {**os.environ, 'DYN_SDK': str(ROOT)}
    with tempfile.TemporaryDirectory(prefix='dyn-selfhost-modules-') as td:
        work = Path(td)
        dumper = work / ('modules_dump' + EXE)
        subprocess.run(
            [DYN, 'build', str(ROOT / 'selfhost/modules_dump'), '--release', '--no-cache',
             '--quiet', '--output', str(dumper)],
            env=env, check=True, timeout=180,
        )

        # 1. Compare loaded source files and declarations against the C frontend (`dyn query`).
        cases = [
            ('examples/01-life', 'x86_64-linux'),
            ('examples/02-wordcount', 'x86_64-linux'),
            ('examples/05-calc', 'x86_64-linux'),
            ('examples/05-calc', 'wasm32-wasi'),
            ('examples/09-primes', 'x86_64-linux'),
            ('examples/09-primes', 'aarch64-macos'),
            ('examples/09-primes', 'x86_64-windows'),
            ('selfhost/syntax_dump', 'x86_64-linux'),
            ('selfhost/modules_dump', 'x86_64-linux'),
            ('selfhost/modules_dump', 'aarch64-macos'),
            ('selfhost/modules_dump', 'x86_64-windows'),
        ]
        for rel, target in cases:
            entry = (ROOT / rel).resolve()
            q = subprocess.run(
                [DYN, 'query', str(entry), '--target', target, '--no-cache'],
                env=env, check=True, capture_output=True, text=True, timeout=120,
            )
            qdata = json.loads(q.stdout)
            c_files = sorted(str(Path(p).resolve()) for p in qdata['sources'])

            d = subprocess.run(
                [str(dumper), str(entry), target, str(ROOT.resolve())],
                env=env, check=True, capture_output=True, text=True, timeout=60,
            )
            mods = parse_dump(d.stdout)
            sh_all = sorted(str(Path(f).resolve()) for m in mods for f in (m['files'] + m['skipped']))
            sh_enabled = {str(Path(f).resolve()) for m in mods for f in m['files']}
            sh_skipped = {str(Path(f).resolve()) for m in mods for f in m['skipped']}
            assert sh_all == c_files, (
                f'file mismatch for {rel} ({target}):\n'
                f'  only in C:        {sorted(set(c_files) - set(sh_all))}\n'
                f'  only in selfhost: {sorted(set(sh_all) - set(c_files))}'
            )

            # Verify every file carrying symbols in C query is enabled in selfhost (and none skipped).
            prelude_types = {'TypeKind', 'TypeMember', 'TypeInfo', 'DynBuiltinSplit'}
            entry_mod = next(m for m in mods if Path(m['dir']).resolve() == entry)
            sh_entry_decls = {name for _, _, name, _ in entry_mod['decls']}
            for sym in qdata['symbols']:
                sym_path = Path(sym['path'])
                if not sym_path.is_absolute():
                    sym_path = (ROOT / sym_path).resolve()
                is_prelude = not sym['name'] or sym['name'].startswith('dyn_') or sym['name'] in prelude_types
                if not is_prelude:
                    sp = str(sym_path)
                    assert sp in sh_enabled and sp not in sh_skipped, (
                        f'target gate mismatch for {sp} in {rel} ({target})'
                    )
                if sym_path.parent == entry and not is_prelude:
                    if sym['kind'] in ('function', 'struct', 'enum', 'union', 'type', 'const', 'variable'):
                        assert sym['name'] in sh_entry_decls, (
                            f'missing decl {sym["name"]} ({sym["kind"]}) in {rel} ({target})'
                        )

        # 2. Platform file selection across targets (linux / darwin / windows / wasm32-wasi).
        plat = work / 'plat'
        plat.mkdir()
        (plat / 'dyn.dcf').write_text('name = "plat"\nversion = "0.1.0"\n')
        (plat / 'common.dyn').write_text('pub fn shared() i32 { return 1 }\n')
        (plat / 'unix.dyn').write_text('#file(target(family: unix))\npub fn os_kind() i32 { return 10 }\n')
        (plat / 'win.dyn').write_text('#file(target(kernel: windows))\npub fn os_kind() i32 { return 20 }\n')
        (plat / 'wasi.dyn').write_text('#file(target(pointer_bits: 32, kernel: wasi))\npub fn os_kind() i32 { return 30 }\n')
        for tgt, want in [
            ('x86_64-linux', ['common.dyn', 'unix.dyn']),
            ('aarch64-macos', ['common.dyn', 'unix.dyn']),
            ('x86_64-windows', ['common.dyn', 'win.dyn']),
            ('wasm32-wasi', ['common.dyn', 'wasi.dyn']),
        ]:
            r = subprocess.run([str(dumper), str(plat), tgt, str(ROOT.resolve())],
                               env=env, check=True, capture_output=True, text=True, timeout=30)
            mods = parse_dump(r.stdout)
            got = [Path(f).name for f in mods[0]['files']]
            assert got == want, f'{tgt}: got {got}, want {want}'

        # 3. Import cycle rejection.
        cyc = work / 'cyc'
        (cyc / 'a').mkdir(parents=True)
        (cyc / 'b').mkdir(parents=True)
        (cyc / 'dyn.dcf').write_text('name = "cyc"\nversion = "0.1.0"\n')
        (cyc / 'a/a.dyn').write_text('use "../b"\npub fn fa() {}\n')
        (cyc / 'b/b.dyn').write_text('use "../a"\npub fn fb() {}\n')
        rcyc = subprocess.run([str(dumper), str(cyc / 'a'), 'x86_64-linux', str(ROOT.resolve())],
                              env=env, capture_output=True, text=True, timeout=30)
        assert rcyc.returncode != 0 and 'import cycle' in rcyc.stderr, (rcyc.returncode, rcyc.stderr)

        # 4. One namespace per module (duplicate declaration across files rejected).
        dup = work / 'dup'
        dup.mkdir()
        (dup / 'dyn.dcf').write_text('name = "dup"\nversion = "0.1.0"\n')
        (dup / 'a.dyn').write_text('pub fn clash() {}\n')
        (dup / 'b.dyn').write_text('fn clash() {}\n')
        rdup = subprocess.run([str(dumper), str(dup), 'x86_64-linux', str(ROOT.resolve())],
                              env=env, capture_output=True, text=True, timeout=30)
        assert rdup.returncode != 0 and 'duplicate declaration' in rdup.stderr, (rdup.returncode, rdup.stderr)

    print(f'PASS self-hosted module loader matches C frontend on {len(cases)} target/program pairs + target/cycle/duplicate checks')


if __name__ == '__main__':
    main()
