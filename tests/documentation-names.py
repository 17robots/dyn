#!/usr/bin/env python3
"""Every SDK name the documentation mentions exists.

documentation-snippets.py checks dyn code blocks; prose names APIs in inline
code too (`bytes.find`, `console.stdin()`, `core/bufio`), and a stale one there
misleads a reader just as much. This scans inline code and dyn blocks in the
README, docs/README.md, the guides, the Book and the examples course, and
checks:

- a module path (`heap/mem`, `"std/fs"`, `heap/container/{array,map}`) names
  an SDK module or a directory of modules;
- in a table row that starts with module paths, a short name after one
  (`heap/compress/deflate`, `gzip`) names a sibling module;
- `alias.member` and `path.member`, where alias is an SDK module's last path
  segment (or a `use` alias in the same block), name a pub declaration of
  that module (`member*` matches a prefix).

Names declared in the same span (`for member in ...`, `member := ...`) are
locals, not modules. EXPECTED lists the few mentions that are not SDK API on
purpose: removed names in migration tables, JavaScript, and bare-metal board
(.dcf) keys."""
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}
LAYERS = ('core', 'heap', 'std', 'vendor')
# A file name, not a member: `profile.prof`, `session.txt`.
EXTENSIONS = {'c', 'h', 'o', 's', 'S', 'py', 'js', 'cjs', 'mjs', 'json', 'txt', 'md', 'dcf', 'dyn', 'ld', 'wasm',
              'zip', 'tar', 'gz', 'prof', 'html', 'css', 'lock', 'toml', 'xml', 'csv', 'png', 'exe', 'so', 'a'}
EXPECTED = {
    # Board configuration keys, not Dyn members.
    # A placed global's symbol name.
    'docs/guide/bare-metal.md': {'image.region', 'image.address', 'image.data_region', 'stack.region',
                                 'stack.size', 'stack.check', 'heap.size', 'heap.boot', 'heap.region',
                                 'core/embedded/stack.limit'},
    # Go's Printf in the "not X, write Y" table.
    'docs/guide/brief.md': {'fmt.Printf'},
    # Placeholders and removed names in the table of how removals are diagnosed.
    'docs/guide/stability.md': {'std/old', 'std/new', 'std/a', 'std/b', 'math.wrapping_add', 'heap/text/mdesk',
                                'heap/encoding/json/read'},
    # A removed API that `dyn fix` rewrites, and the old module path it moves.
    'docs/guide/tools.md': {'math.wrapping_add', 'mem.push_bytes_uninit', 'std/unicode/text'},
    # The wrong-layer guess the compiler corrects.
    'docs/guide/std.md': {'std/json'},
    # JavaScript's console, and the glue file beside std/browser.
    'docs/guide/webassembly.md': {'console.log', 'console.error', 'std/browser/glue'},
}


def module_directories():
    found = []
    for layer in LAYERS:
        for directory in sorted((ROOT / layer).rglob('*')):
            if directory.is_dir() and any(directory.glob('*.dyn')) and 'tests' not in directory.parts:
                found.append(directory.relative_to(ROOT).as_posix())
    return found


def public_names(path):
    result = subprocess.run([DYN, 'docs', '--json', path], capture_output=True, text=True, env=ENV, cwd=ROOT,
                            timeout=60)
    assert result.returncode == 0, f'dyn docs {path}: {result.stderr}'
    report = json.loads(result.stdout)
    return path, {d['name'] for f in report['files'] for d in f['declarations']}


with ThreadPoolExecutor(os.cpu_count() or 4) as pool:
    MODULES = dict(pool.map(public_names, module_directories()))
GROUPS = {'/'.join(path.split('/')[:depth]) for path in MODULES for depth in range(1, path.count('/') + 1)}
# Raw vendor bindings are generated per machine by `just vendor-bindings`.
RAW = {'vendor/' + entry['module'] for entry in json.loads((ROOT / 'vendor/raw-bindings.json').read_text()).values()}
ALIASES = {}
for path in MODULES:
    ALIASES.setdefault(path.rsplit('/', 1)[-1], []).append(path)


def documents():
    files = [ROOT / 'README.md', ROOT / 'docs/README.md', ROOT / 'docs/book/README.md', ROOT / 'examples/README.md']
    files += sorted((ROOT / 'docs/guide').glob('*.md')) + sorted((ROOT / 'docs/book/chapters').glob('*.txt'))
    files += sorted((ROOT / 'examples').glob('*/README.md')) + [ROOT / 'examples/tour/main.dyn']
    return list(dict.fromkeys(files))


def spans(text, dyn_source):
    """(offset, code) for each dyn block and inline code span; a .dyn file is one span."""
    if dyn_source:
        return [(0, text)]
    found = [(m.start(1), m.group(1)) for m in re.finditer(r'^```dyn[^\n]*\n(.*?)^```', text, re.M | re.S)]
    prose = re.sub(r'^```.*?^```', lambda m: ' ' * len(m.group(0)), text, flags=re.M | re.S)
    found += [(m.start(1), m.group(1)) for m in re.finditer(r'(?<!`)``?(?!`)([^`\n]+?)``?(?!`)', prose)]
    return found


def expand(path):
    """heap/container/{array,map} -> each path."""
    match = re.search(r'\{([a-z0-9_,]+)\}', path)
    if not match:
        return [path]
    return [path[:match.start()] + part + path[match.end():] for part in match.group(1).split(',')]


def locals_in(code):
    names = set(re.findall(r'\b([a-z_][a-z0-9_]*)\s*(?::=|:\s*[\[*A-Za-z(])', code))
    names |= set(re.findall(r'\bfor\s+\*?([a-z_][a-z0-9_]*)', code))
    names |= set(re.findall(r'\bcatch\s+([a-z_][a-z0-9_]*)', code))
    for parameters in re.findall(r'\bfn\s+\w+(?:<[^>]*>)?\(([^)]*)\)', code):
        names |= set(re.findall(r'([a-z_][a-z0-9_]*)\s*[:,]', parameters))
    return names


checked = 0
paths = 0
failures = []
for document in documents():
    relative = document.relative_to(ROOT).as_posix()
    text = document.read_text()
    expected = EXPECTED.get(relative, set())
    for offset, code in spans(text, document.suffix == '.dyn'):
        line = lambda at: text[:offset + at].count('\n') + 1
        imported = {}
        for match in re.finditer(r'^use\s+(?:([a-z_][a-z0-9_]*)\s+)?"([^"]+)"', code, re.M):
            imported[match.group(1) or match.group(2).rsplit('/', 1)[-1]] = match.group(2)
        local = locals_in(code) - set(imported)
        # Module paths, alone or with a member.
        for match in re.finditer(r'(?<![\w./-])((?:core|heap|std|vendor)/[a-z0-9_/{},]*[a-z0-9_}])'
                                 r'(?:\.([A-Za-z_]\w*)(\*?))?(?![\w/-])', code):
            path, member, prefix = match.groups()
            if path in expected or (member and f'{path}.{member}' in expected):
                continue
            for each in expand(path):
                paths += 1
                if each not in MODULES and each not in GROUPS and each not in RAW:
                    failures.append(f'{relative}:{line(match.start())}: no SDK module {each}')
                elif member and member not in EXTENSIONS and each in MODULES:
                    names = MODULES[each]
                    if not (member in names or (prefix and any(n.startswith(member) for n in names))):
                        failures.append(f'{relative}:{line(match.start())}: {each} has no {member}')
        # alias.member
        for match in re.finditer(r'(?<![\w./"$#-])([a-z][a-z0-9_]*)\.([A-Za-z_]\w*)(\*?)', code):
            alias, member, prefix = match.groups()
            if member in EXTENSIONS or f'{alias}.{member}' in expected:
                continue
            if alias in LAYERS[:3] and re.match(r'[a-z]', member):
                continue  # a symbol name such as core.math.min
            if alias in imported:
                candidates = [imported[alias]]
            elif alias in local or alias not in ALIASES or (document.parent / alias).is_dir():
                continue  # a local, not a module; or the example's own module
            else:
                candidates = ALIASES[alias]
            candidates = [path for path in candidates if path in MODULES]
            if not candidates:
                continue
            checked += 1
            if not any(member in MODULES[path] or (prefix and any(n.startswith(member) for n in MODULES[path]))
                       for path in candidates):
                failures.append(f'{relative}:{line(match.start())}: {alias}.{member} is not in '
                                f'{" or ".join(candidates)}')
    # Table rows: `heap/compress/deflate`, `gzip` names heap/compress/gzip.
    for number, row in enumerate(text.splitlines(), 1):
        cell = row.split('|')[1] if row.startswith('| `') else ''
        names = re.findall(r'`([^`]+)`', cell)
        full = r'(?:core|heap|std|vendor)/[a-z0-9_/]+'
        if not names or not re.fullmatch(full, names[0]):
            continue
        parent = names[0].rsplit('/', 1)[0]
        for name in names[1:]:
            if re.fullmatch(full, name):
                parent = name.rsplit('/', 1)[0]
            elif re.fullmatch(r'[a-z0-9_/]+', name):
                paths += 1
                sibling = f'{parent}/{name}'
                if sibling not in MODULES and sibling not in GROUPS:
                    failures.append(f'{relative}:{number}: `{name}` after `{parent}/...` is no SDK module {sibling}')
assert not failures, '\n'.join(failures)
print(f'PASS {checked} module.member references and {paths} module paths in the documentation exist')
