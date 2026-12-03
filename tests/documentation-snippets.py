#!/usr/bin/env python3
"""Every dyn code block in the docs parses, complete programs type-check, and
fragments name only APIs that exist.

A fragment (no fn main) is checked as a program too: top-level declarations
as they are, statements inside fn main, and a `use` added for each SDK
module the fragment names (alias.member) but does not import. A fragment
leaves out its surroundings, so unknown locals and the errors that follow
from them are expected; what fails is a use of the SDK that is gone: a
member it does not have, a removed or moved module or member, or a renamed
field or variant. A fragment for another target is checked for that
target."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
# Historical "before" code and proposals for syntax Dyn does not have.
SKIP = ('docs/migrations/', 'docs/internals/generics-design.md',
        'docs/internals/std-standardization.md',
        'docs/internals/result-shape-std.md',
        'docs/internals/next-design.md')


# A fragment's own words for the SDK that are gone (src/module.c, sema.c).
STALE = re.compile(r"has no pub member|was removed|moved to '|moved to \S+ as|moved to \S+: write"
                   r"|module '[^']*' not found|was renamed '")
FOR_TARGET = re.compile(r' is for ([a-z0-9_-]+)[,;]')


def sdk_modules():
    """alias -> path for every SDK module whose last segment names one module."""
    found = {}
    for layer in ('core', 'heap', 'std'):
        for directory in sorted((ROOT / layer).rglob('*')):
            if directory.is_dir() and any(directory.glob('*.dyn')):
                path = directory.relative_to(ROOT).as_posix()
                found.setdefault(directory.name, []).append(path)
    return {alias: paths[0] for alias, paths in found.items() if len(paths) == 1}


MODULES = sdk_modules()


def fragment_program(block):
    lines = block.split('\n')
    uses = [line for line in lines if line.startswith('use ')]
    body = [line for line in lines if not line.startswith('use ')]
    imported = set()
    for line in uses:
        words = line.split()
        imported.add(words[1] if len(words) > 2 else words[1].strip('"').rsplit('/', 1)[-1])
    named = set(re.findall(r'(?<![\w.])([a-z][a-z0-9_]*)\.[A-Za-z_]', '\n'.join(body)))
    declared = set(re.findall(r'\b([a-z][a-z0-9_]*)\s*(?::=|:)', '\n'.join(body)))
    uses += [f'use "{MODULES[name]}"' for name in sorted(named - imported - declared) if name in MODULES]
    toplevel = any(re.match(r'(pub )?(fn|struct|enum|union|const|distinct|extern|export) ', line) for line in body)
    if toplevel:
        return '\n'.join(uses) + '\n' + '\n'.join(body) + '\nfn main() {}\n'
    return '\n'.join(uses) + '\nfn main() {\n' + '\n'.join(body) + '\n}\n'


def stale_uses(directory, block):
    """The fragment's errors that name SDK APIs that are gone."""
    (Path(directory) / 'main.dyn').write_text(fragment_program(block))
    target = []
    for _ in range(2):
        result = subprocess.run([DYN, 'check', directory, *target], capture_output=True, text=True, timeout=30,
                                env={**os.environ, 'DYN_SDK': str(ROOT)})
        errors = [line.split(': error: ', 1)[1] for line in result.stderr.splitlines() if ': error: ' in line]
        other = [FOR_TARGET.search(error) for error in errors]
        other = [match.group(1) for match in other if match]
        if not other or target:
            break
        target = ['--target', other[0]]
    return [error for error in errors if STALE.search(error)]


def parses(directory, source):
    (Path(directory) / 'main.dyn').write_text(source)
    result = subprocess.run([DYN, 'fmt', '--check', directory], capture_output=True, text=True, timeout=30)
    return 'error' not in result.stderr, result.stderr


checked = 0
complete = 0
fragments = 0
failures = []
with tempfile.TemporaryDirectory(prefix='dyn-doc-snippets-') as directory:
    documents = sorted((ROOT / 'docs').rglob('*.md')) + [ROOT / 'README.md'] + sorted((ROOT / 'examples').rglob('*.md'))
    for document in documents:
        relative = document.relative_to(ROOT).as_posix()
        if relative.startswith(SKIP):
            continue
        for match in re.finditer(r'```dyn\n(.*?)```', document.read_text(), re.S):
            block = match.group(1)
            checked += 1
            complete_program = re.search(r'^fn main\(\)', block, re.M)
            if not complete_program and '"vendor/' not in block:
                fragments += 1
                line = document.read_text()[:match.start()].count('\n') + 2
                failures += [f'{relative}:{line}: {error}' for error in stale_uses(directory, block)]
            if complete_program and '"vendor/' not in block:
                (Path(directory) / 'main.dyn').write_text(block)
                # Browser programs check for their only target.
                target = ['--target', 'wasm32-browser'] if '"std/browser' in block else []
                result = subprocess.run([DYN, 'check', directory, *target], capture_output=True, text=True, timeout=30,
                                        env={**os.environ, 'DYN_SDK': str(ROOT)})
                complete += 1
                if result.returncode:
                    failures.append(f'{relative}: {result.stderr.strip().splitlines()[0]}')
            ok, error = parses(directory, block)
            if ok:
                continue
            lines = block.split('\n')
            uses = [line for line in lines if line.startswith('use ')]
            body = [line for line in lines if not line.startswith('use ')]
            ok, error = parses(directory, '\n'.join(uses) + '\nfn main() {\n' + '\n'.join(body) + '\n}\n')
            if not ok:
                failures.append(f'{relative}: {error.strip().splitlines()[0]}')
assert not failures, '\n'.join(failures)
print(f'PASS {checked} documentation snippets parse, {complete} complete programs type-check, '
      f'{fragments} fragments name only SDK APIs that exist')
