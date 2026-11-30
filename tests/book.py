#!/usr/bin/env python3
"""The Dyn Book (docs/book): every code sample compiles with this compiler,
and examples/08-site builds the site.

A sample is a fenced block whose fence line is ```dyn, optionally followed
by words: target=NAME builds for that target, board=NAME with that board
(which names the target), and test runs dyn test instead of building.
Every sample is a whole module (main.dyn): it is formatted, and built in
debug and release. Host samples without a server also run. Thirteen
chapters, each titled "Chapter NN: ...", so the site's title order is the
reading order."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))
CHAPTERS = sorted((ROOT / 'docs/book/chapters').glob('*.txt'))
# Samples that serve until stopped: built, never run.
SERVERS = ('evented.serve',)


def samples(path):
    found, block, info = [], None, None
    for number, line in enumerate(path.read_text().splitlines(), 1):
        if block is None and line.startswith('```'):
            info, block, start = line[3:].split(), [], number
        elif block is not None and line.startswith('```'):
            if info and info[0] == 'dyn':
                found.append((start, dict(word.split('=', 1) if '=' in word else (word, '') for word in info[1:]),
                              '\n'.join(block) + '\n'))
            block = None
        elif block is not None:
            block.append(line)
    assert block is None, f'{path.name}: unclosed code block'
    return found


def run(arguments, **options):
    return subprocess.run(arguments, capture_output=True, text=True, timeout=300, env=ENV, **options)


assert len(CHAPTERS) == 13, [path.name for path in CHAPTERS]
titles = [path.read_text().splitlines()[0] for path in CHAPTERS]
for index, title in enumerate(titles, 1):
    assert re.fullmatch(rf'Chapter {index:02}: \S.*', title), title
failures = []
count = 0
with tempfile.TemporaryDirectory(prefix='dyn-book-') as temporary:
    for chapter in CHAPTERS:
        for line, options, source in samples(chapter):
            count += 1
            label = f'{chapter.name}:{line}'
            project = Path(temporary) / f'{chapter.stem}-{line}'
            project.mkdir()
            (project / 'main.dyn').write_text(source)
            formatted = run([DYN, 'fmt', '--check', str(project)])
            if formatted.returncode:
                failures.append(f'{label}: dyn fmt --check\n{formatted.stdout}{formatted.stderr}')
                continue
            if 'test' in options:
                tested = run([DYN, 'test', str(project)])
                if tested.returncode:
                    failures.append(f'{label}: dyn test\n{tested.stdout}{tested.stderr}')
                continue
            where = ['--board', options['board']] if 'board' in options else \
                ['--target', options['target']] if 'target' in options else []
            for mode in ('--debug', '--release'):
                output = project / ('out' + mode)
                built = run([DYN, 'build', str(project), mode, '--no-cache', '--quiet', *where, '--output', str(output)])
                if built.returncode:
                    failures.append(f'{label}: dyn build {mode} {" ".join(where)}\n{built.stdout}{built.stderr}')
                    break
                if where or any(server in source for server in SERVERS):
                    continue
                ran = run([str(output)], cwd=project)
                if ran.returncode:
                    failures.append(f'{label}: {mode} run exited {ran.returncode}\n{ran.stdout}{ran.stderr}')
    # The site: examples/08-site over the chapters, one page each plus the index.
    site = Path(temporary) / 'site'
    built = subprocess.run([sys.executable, str(ROOT / 'docs/book/build.py'), str(site)], capture_output=True,
                           text=True, timeout=300, env=dict(ENV, DYN=DYN))
    if built.returncode:
        failures.append(f'site: docs/book/build.py\n{built.stdout}{built.stderr}')
    else:
        pages = sorted(path.name for path in site.glob('*.html'))
        assert pages == sorted([path.stem + '.html' for path in CHAPTERS] + ['index.html']), pages
        index = (site / 'index.html').read_text()
        positions = [index.index(f'{path.stem}.html') for path in CHAPTERS]
        assert positions == sorted(positions), 'index is not in chapter order'
        assert '<pre><code>' in (site / '01-start.html').read_text()
# The Pages workflow: main pushes and manual runs only; it checks the samples
# with this commit's compiler, builds the site where the upload reads it, and
# deploys with the Pages actions.
workflow = (ROOT / '.github/workflows/book.yml').read_text()
assert not (ROOT / 'docs/book/pages.yml').exists(), 'the Pages workflow lives in .github/workflows/book.yml'
trigger = workflow[workflow.index('\non:\n') + 1:workflow.index('\npermissions:')]
assert re.findall(r'^  (\w+):', trigger, re.M) == ['push', 'workflow_dispatch'], trigger
assert re.search(r'^    branches: \[main\]$', trigger, re.M) and 'pull_request' not in trigger, trigger
for step in ('python3 tools/build.py all dyn-release', 'python3 tests/book.py', 'python3 docs/book/build.py build/book',
             'actions/upload-pages-artifact@', 'path: build/book', 'actions/deploy-pages@', 'pages: write',
             'id-token: write', 'name: github-pages'):
    assert step in workflow, f'.github/workflows/book.yml: no {step!r}'
assert not failures, '\n'.join(failures)
print(f'PASS book: {count} samples in {len(CHAPTERS)} chapters build (debug and release), the site builds; '
      'the Pages workflow publishes it')
