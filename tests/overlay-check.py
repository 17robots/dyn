#!/usr/bin/env python3
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())

with tempfile.TemporaryDirectory(prefix='dyn-overlay-check-') as td:
    tmp = Path(td)
    proj = tmp / 'proj'
    sub = proj / 'sub'
    sub.mkdir(parents=True)

    orig_main = (
        'use calc "./sub"\n\n'
        'fn main() {\n'
        '  _ = calc.val()\n'
        '}\n'
    )
    orig_sub = (
        'pub fn val() i64 {\n'
        '  return 10\n'
        '}\n'
    )
    orig_test = (
        'fn test_val() {\n'
        '  if calc.val() != 10 { #panic("expected 10") }\n'
        '}\n'
    )
    (proj / 'main.dyn').write_text(orig_main)
    (sub / 'calc.dyn').write_text(orig_sub)
    (proj / 'main_test.dyn').write_text(orig_test)

    # Baseline passes.
    subprocess.run([DYN, 'check', str(proj)], cwd=ROOT, check=True, timeout=60)
    subprocess.run([DYN, 'test', str(proj)], cwd=ROOT, check=True, timeout=60)

    # 1. `--overlay` catches type error in candidate root file without touching disk.
    bad_main = tmp / 'bad_main.dyn'
    bad_main.write_text('use calc "./sub"\nfn main() {\n  x: str = calc.val()\n  _ = x\n}\n')
    r_bad = subprocess.run([DYN, 'check', '--overlay', f'main.dyn={bad_main}', str(proj)],
                           cwd=ROOT, capture_output=True, text=True, timeout=60)
    assert r_bad.returncode == 1, r_bad.stderr
    assert (proj / 'main.dyn').read_text() == orig_main

    # 2. `--overlay` on imported submodule (`sub/calc.dyn`) affects `dyn test` without touching disk.
    cand_sub = tmp / 'cand_sub.dyn'
    cand_sub.write_text('pub fn val() i64 {\n  return 99\n}\n')
    r_fail = subprocess.run([DYN, 'test', '--overlay', f'sub/calc.dyn={cand_sub}', str(proj)],
                            cwd=ROOT, capture_output=True, text=True, timeout=60)
    assert r_fail.returncode == 1, r_fail.stdout + r_fail.stderr
    assert 'FAIL test_val' in r_fail.stdout, r_fail.stdout

    # 3. Multiple `--overlay` flags (submodule + updated test + brand-new virtual test file).
    cand_test = tmp / 'cand_test.dyn'
    cand_test.write_text('fn test_val() {\n  if calc.val() != 99 { #panic("expected 99") }\n}\n')
    new_test = tmp / 'extra_test.dyn'
    new_test.write_text('fn test_virtual_added() {\n  if calc.val() + 1 != 100 { #panic("bad") }\n}\n')
    r_pass = subprocess.run([
        DYN, 'test',
        '--overlay', f'sub/calc.dyn={cand_sub}',
        '--overlay', f'main_test.dyn={cand_test}',
        '--overlay', f'extra_test.dyn={new_test}',
        str(proj)
    ], cwd=ROOT, capture_output=True, text=True, timeout=60)
    assert r_pass.returncode == 0, r_pass.stdout + r_pass.stderr
    assert 'PASS test_val' in r_pass.stdout and 'PASS test_virtual_added' in r_pass.stdout, r_pass.stdout

    # 4. `--overlay-dir` overlays a whole directory tree cleanly.
    ov_dir = tmp / 'patch_dir'
    (ov_dir / 'sub').mkdir(parents=True)
    (ov_dir / 'sub' / 'calc.dyn').write_text('pub fn val() i64 {\n  return 77\n}\n')
    (ov_dir / 'main_test.dyn').write_text('fn test_val() {\n  if calc.val() != 77 { #panic("expected 77") }\n}\n')
    r_ovdir = subprocess.run([DYN, 'test', '--overlay-dir', str(ov_dir), str(proj)],
                             cwd=ROOT, capture_output=True, text=True, timeout=60)
    assert r_ovdir.returncode == 0, r_ovdir.stdout + r_ovdir.stderr
    assert 'PASS test_val' in r_ovdir.stdout

    # 5. `dyn query --overlay ... --body` sees overlaid body.
    r_q = subprocess.run([DYN, 'query', '--no-cache', '--overlay', f'sub/calc.dyn={cand_sub}',
                          '--symbol', 'val', '--body', str(proj)],
                         cwd=ROOT, capture_output=True, text=True, check=True, timeout=60)
    q = json.loads(r_q.stdout)
    vals = [s for s in q['symbols'] if s['name'] == 'val']
    assert len(vals) == 1 and 'return 99' in vals[0]['source'], vals

    # Verify original project files on disk were never mutated.
    assert (proj / 'main.dyn').read_text() == orig_main
    assert (sub / 'calc.dyn').read_text() == orig_sub
    assert (proj / 'main_test.dyn').read_text() == orig_test
    assert not (proj / 'extra_test.dyn').exists()

print('overlay-check OK')
