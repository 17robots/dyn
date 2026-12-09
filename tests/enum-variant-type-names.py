#!/usr/bin/env python3
"""Kind.Duration in a case arm names the variant even when a type Duration exists."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = str(ROOT / 'tests/enum-variant-type-names')
REJECTED = {
    'other enum': ('enum Kind { A, Duration }\nenum Other { A, Duration }\nstruct Duration { n: i64 }\n'
                   'fn f(k: Kind) i32 {\n  case k {\n    Other.Duration => { return 1 }\n'
                   '    Kind.A => { return 2 }\n  }\n}\nfn main() {\n  _ = f(Kind.A)\n}\n',
                   'case enum pattern type mismatch'),
    'type on enum': ('enum Kind { A, Duration }\nstruct Duration { n: i64 }\n'
                     'fn f(k: Kind) i32 {\n  case k {\n    Duration => { return 1 }\n'
                     '    Kind.A => { return 2 }\n  }\n}\nfn main() {\n  _ = f(Kind.A)\n}\n',
                     'case enum pattern type mismatch'),
    'unknown variant': ('enum Kind { A, B }\nstruct Duration { n: i64 }\n'
                        'fn f(k: Kind) i32 {\n  case k {\n    Kind.Duration => { return 1 }\n'
                        '    _ => { return 2 }\n  }\n}\nfn main() {\n  _ = f(Kind.A)\n}\n',
                        'unknown enum variant'),
}
with tempfile.TemporaryDirectory(prefix='dyn-enum-variant-type-names-') as temporary:
    for mode in ('--debug', '--release'):
        program = Path(temporary) / f'program{mode}'
        subprocess.run([DYN, 'build', SOURCE, mode, '--quiet', '--no-cache', '--output', str(program)],
                       check=True, timeout=120)
        subprocess.run([str(program)], check=True, timeout=30)
    for name, (text, expected) in REJECTED.items():
        directory = Path(temporary) / name.replace(' ', '-')
        directory.mkdir()
        (directory / 'main.dyn').write_text(text)
        result = subprocess.run([DYN, 'check', str(directory)], capture_output=True, text=True, timeout=30)
        assert result.returncode != 0 and expected in result.stdout + result.stderr, (name, result.stderr)
print('PASS enum variants named like types, modules and functions in case arms')
