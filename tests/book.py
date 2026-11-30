#!/usr/bin/env python3
"""The Dyn Book (docs/book): every code sample compiles with this compiler,
and docs/site builds the documentation site, the Book and the guides.

A sample is a fenced block whose fence line is ```dyn, optionally followed
by words: target=NAME builds for that target, board=NAME with that board
(which names the target), and test runs dyn test instead of building.
Every sample is a whole module (main.dyn): it is formatted, and built in
debug and release. Host samples without a server also run. Thirteen
chapters, each titled "Chapter NN: ...", so the site's title order is the
reading order.

The site: every page docs/site/nav.txt lists is built, every chapter and
guide is listed, every page is balanced HTML with unique ids, every internal
link and #anchor resolves (links to other repository files must name files
that exist), the search index names real pages and anchors, and code is
highlighted with the compiler's keyword and builtin lists."""
import html.parser
import json
import os
from pathlib import Path
import re
from urllib.parse import unquote, urlsplit
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))
CHAPTERS = sorted((ROOT / 'docs/book/chapters').glob('*.txt'))
GUIDES = sorted((ROOT / 'docs/guide').glob('*.md'))
REPOSITORY = 'https://github.com/17robots/dyn/'
# The home page's program, shown on the site: checked like a Book sample.
HOME = ROOT / 'docs/site/home/main.dyn'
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


VOID = {'meta', 'link', 'br', 'img', 'input', 'hr', 'wbr', 'source', 'circle', 'rect', 'path'}


class Page(html.parser.HTMLParser):
    """The ids and links of one page, and whether its tags balance."""

    def __init__(self):
        super().__init__()
        self.ids, self.links, self.open, self.errors = set(), [], [], []

    def handle_starttag(self, tag, attributes):
        attributes = dict(attributes)
        if 'id' in attributes:
            if attributes['id'] in self.ids:
                self.errors.append(f'duplicate id {attributes["id"]!r}')
            self.ids.add(attributes['id'])
        self.links += [attributes[name] for name in ('href', 'src') if name in attributes]
        if tag not in VOID:
            self.open.append((tag, self.getpos()))

    def handle_endtag(self, tag):
        if tag in VOID:
            return
        if not self.open or self.open[-1][0] != tag:
            self.errors.append(f'</{tag}> at line {self.getpos()[0]} closes {self.open[-1] if self.open else "nothing"}')
        else:
            self.open.pop()


def lexicon():
    """The highlighter's word counts, read from the compiler the way docs/site/highlight.dyn reads them."""
    parser = (ROOT / 'src/parser.c').read_text() + (ROOT / 'src/parser_source.inc').read_text()
    keywords = set(re.findall(r'(?:is|take|expect)\(p, "([a-z_]+)"', parser)) - {'_', 'import', 'package'}
    primitive = (ROOT / 'src/parser.c').read_text().split('static bool primitive(Parser *p) {\n', 1)[1].split('\n', 1)[0]
    types = [word for word in re.findall(r'"(\w+)"', primitive) if word != 'str']
    builtins = re.findall(r'^  \{"(#[a-z_]+)"', (ROOT / 'src/builtins.inc').read_text(), re.M)
    return f'{len(keywords)} keywords, {len(types)} types, {len(builtins)} builtins'


def check_site(site, report):
    """Problems with the built site, one line each."""
    problems = []
    if lexicon() not in report:
        problems.append(f'site: the highlighter should find {lexicon()} in the compiler sources: {report}')
    listed = [line.strip().split('  ')[0] for line in (ROOT / 'docs/site/nav.txt').read_text().splitlines()
              if line.startswith(' ') and line.strip()]
    for path in CHAPTERS + GUIDES:
        if str(path.relative_to(ROOT)) not in listed:
            problems.append(f'docs/site/nav.txt does not list {path.relative_to(ROOT)}')
    for name in ('index.html', 'search.json', 'site.css', 'site.js', 'favicon.svg', 'book/01-start.html',
                 'book/index.html', 'guide/index.html', 'guide/language.html', 'guide/std-index.html'):
        if not (site / name).is_file():
            problems.append(f'site: no {name}')
    pages = {}
    for path in sorted(site.rglob('*.html')):
        page = Page()
        page.feed(path.read_text())
        page.close()
        if page.open:
            page.errors.append(f'unclosed {page.open[-1]}')
        pages[path] = page
    if len(pages) != len(listed) + 1:
        problems.append(f'site: {len(pages)} pages for {len(listed)} listed and the home page')
    for path, page in pages.items():
        name = path.relative_to(site)
        problems += [f'{name}: {error}' for error in page.errors]
        for link in page.links:
            parts = urlsplit(link)
            if parts.scheme in ('http', 'https', 'mailto'):
                for kind in ('blob', 'tree'):
                    if link.startswith(f'{REPOSITORY}{kind}/main/'):
                        file = unquote(parts.path.split('/main/', 1)[1])
                        if not (ROOT / file).exists():
                            problems.append(f'{name}: {link}: the repository has no {file}')
                continue
            if parts.scheme or parts.netloc:
                problems.append(f'{name}: {link}: unexpected link')
                continue
            target = (path.parent / unquote(parts.path)).resolve() if parts.path else path
            if not target.is_file():
                problems.append(f'{name}: {link}: no such page')
            elif parts.fragment and unquote(parts.fragment) not in pages.get(target, Page()).ids:
                problems.append(f'{name}: {link}: no #{parts.fragment} there')
    index = json.loads((site / 'search.json').read_text())
    titles = set()
    for page, anchor, title, excerpt in index['entries']:
        label, url = index['pages'][page]
        titles.add(title)
        target = (site / url).resolve()
        if target not in pages or (anchor and anchor not in pages[target].ids):
            problems.append(f'search.json: {url}#{anchor} ({title}) does not exist')
    for wanted in ('Dyn language reference', 'Chapter 05: Arenas and lifetimes', 'core/bytes.find',
                   'heap/container/map.Map'):
        if wanted not in titles:
            problems.append(f'search.json: no entry {wanted!r}')
    # Highlighting reads the compiler's lists: a keyword, a primitive type and
    # a builtin from src/builtins.inc are each colored.
    everything = ''.join(path.read_text() for path in pages)
    for span in ('<span class="k">defer</span>', '<span class="t">usize</span>', '<span class="b">#cast</span>',
                 '<span class="l">nil</span>', '<span class="c">//'):
        if span not in everything:
            problems.append(f'site: no page has {span}')
    if '<span class="k">fn</span> <span class="f">main</span>' not in (site / 'index.html').read_text():
        problems.append('index.html: the program is not highlighted')
    return problems


assert len(CHAPTERS) == 13, [path.name for path in CHAPTERS]
titles = [path.read_text().splitlines()[0] for path in CHAPTERS]
for index, title in enumerate(titles, 1):
    assert re.fullmatch(rf'Chapter {index:02}: \S.*', title), title
failures = []
count = 0
with tempfile.TemporaryDirectory(prefix='dyn-book-') as temporary:
    for chapter in CHAPTERS + [HOME]:
        found = samples(chapter) if chapter != HOME else [(1, {}, HOME.read_text())]
        for line, options, source in found:
            count += 1
            label = f'{chapter.name}:{line}'
            project = Path(temporary) / f'{chapter.parent.name}-{chapter.stem}-{line}'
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
    # The site: docs/site over the repository.
    site = Path(temporary) / 'site'
    built = subprocess.run([sys.executable, str(ROOT / 'docs/site/build.py'), str(site)], capture_output=True,
                           text=True, timeout=300, env=dict(ENV, DYN=DYN))
    if built.returncode:
        failures.append(f'site: docs/site/build.py\n{built.stdout}{built.stderr}')
    else:
        failures += check_site(site, built.stdout)
# The Pages workflow: main pushes and manual runs only; it checks the samples
# with this commit's compiler, builds the site where the upload reads it, and
# deploys with the Pages actions. It runs when the pages, the generator or
# the compiler tables the highlighter reads change.
workflow = (ROOT / '.github/workflows/book.yml').read_text()
assert not (ROOT / 'docs/book/pages.yml').exists(), 'the Pages workflow lives in .github/workflows/book.yml'
trigger = workflow[workflow.index('\non:\n') + 1:workflow.index('\npermissions:')]
assert re.findall(r'^  (\w+):', trigger, re.M) == ['push', 'workflow_dispatch'], trigger
assert re.search(r'^    branches: \[main\]$', trigger, re.M) and 'pull_request' not in trigger, trigger
assert not (ROOT / 'docs/book/build.py').exists(), 'docs/site/build.py builds the site'
for path in ('docs/book/**', 'docs/guide/**', 'docs/site/**', 'docs/README.md', 'src/builtins.inc', 'src/parser.c',
             'src/parser_source.inc'):
    assert f"      - '{path}'" in trigger, f'.github/workflows/book.yml: no trigger on {path}'
for step in ('python3 tools/build.py all dyn-release', 'python3 tests/book.py', 'python3 docs/site/build.py build/site',
             'actions/upload-pages-artifact@', 'path: build/site', 'actions/deploy-pages@', 'pages: write',
             'id-token: write', 'name: github-pages'):
    assert step in workflow, f'.github/workflows/book.yml: no {step!r}'
assert not failures, '\n'.join(failures)
print(f'PASS book: {count} samples in {len(CHAPTERS)} chapters and the home page build (debug and release); '
      f'the site builds {len(CHAPTERS) + len(GUIDES)} chapters and guides with every link resolving; '
      'the Pages workflow publishes it')
