#!/usr/bin/env python3
"""Verify DWARF line rows and per-iteration DW_TAG_lexical_block scopes for #for-unrolled code."""
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT.parent / 'build/dyn-release')).resolve())


class DwarfComptimeForTests(unittest.TestCase):
    def test_unrolled_line_rows_and_lexical_blocks(self):
        readelf = shutil.which('readelf')
        if not readelf:
            self.skipTest('readelf not available')
        src = '''struct Vec3 {
  x: i32,
  y: i32,
  z: i32,
}

fn sum_single_stmt(seed: i32) i32 {
  total := seed
  #for k in 0..3 {
    total += #cast(i32, k + 1)
  }
  return total
}

fn sum_fields_local(v: Vec3) i32 {
  total: i32 = 0
  #for f in #typeof(Vec3).fields {
    part := #field(v, f)
    total += part
  }
  return total
}

fn main() {
  a := sum_single_stmt(10)
  b := sum_fields_local(Vec3{ x: 1, y: 2, z: 3 })
  if a != 16 || b != 6 { #panic("bad") }
}
'''
        with tempfile.TemporaryDirectory(prefix='dyn-dwarf-ctfor-') as td:
            p = Path(td) / 'main.dyn'
            exe = Path(td) / 'prog'
            p.write_text(src, encoding='utf-8')
            build = subprocess.run(
                [DYN, 'build', '--no-cache', str(p), '-o', str(exe)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
            self.assertEqual(run.returncode, 0, run.stderr)

            lines_out = subprocess.run(
                [readelf, '--debug-dump=decodedline', str(exe)],
                capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(lines_out.returncode, 0, lines_out.stderr)
            # Line 10 is `total += k + 1` (single-statement #for body over 0..3).
            line10_rows = re.findall(r'main\.dyn\s+10\s+0x[0-9a-fA-F]+', lines_out.stdout)
            self.assertGreaterEqual(
                len(line10_rows), 3,
                f'expected >= 3 line rows for single-statement #for body on line 10, got {len(line10_rows)}:\n{lines_out.stdout}',
            )

            info_out = subprocess.run(
                [readelf, '--debug-dump=info', str(exe)],
                capture_output=True, text=True, timeout=30,
            )
            self.assertEqual(info_out.returncode, 0, info_out.stderr)
            # Extract the sum_fields_local subprogram DIE section.
            m = re.search(r'DW_TAG_subprogram[\s\S]*?DW_AT_name\s*:.*sum_fields_local[\s\S]*?(?=<1><|\Z)', info_out.stdout)
            self.assertIsNotNone(m, 'sum_fields_local subprogram not found in DWARF info')
            sub = m.group(0)
            blocks = re.findall(r'DW_TAG_lexical_block[\s\S]*?DW_AT_low_pc\s*:\s*(0x[0-9a-fA-F]+)[\s\S]*?DW_AT_high_pc\s*:\s*(0x[0-9a-fA-F]+|[0-9]+)', sub)
            self.assertGreaterEqual(
                len(blocks), 3,
                f'expected >= 3 distinct DW_TAG_lexical_block DIEs in sum_fields_local, got {len(blocks)}:\n{sub}',
            )
            # Verify each lexical block has a distinct low_pc.
            low_pcs = [b[0] for b in blocks]
            self.assertGreaterEqual(len(set(low_pcs)), 3, f'expected disjoint low_pc values, got {low_pcs}')


if __name__ == '__main__':
    unittest.main()
