#!/usr/bin/env python3
"""The Dyn Book (docs/book): every code sample compiles with this compiler,
matches its verified output in docs/book/outputs.json, matches the generated
docs/book/reference.md and docs/book/surface.json drift checks, and docs/site
builds the documentation site, the Book and the guides.

A sample is a fenced block whose fence line is ```dyn, optionally followed
by words: target=NAME builds for that target, board=NAME with that board
(which names the target), and test runs dyn test instead of building.
Every sample is a whole module (main.dyn): it is formatted, and built in
debug and release. Host samples without a server also run and must match
docs/book/outputs.json in both debug and release.

The site: every page docs/site/nav.txt lists is built, every chapter and
guide is listed, every page is balanced HTML with unique ids and no raw
backticks in chapter prose, every internal link and #anchor resolves (links
to other repository files must name files that exist), the search index
names real pages and anchors, and code is highlighted with the compiler's
keyword and builtin lists."""
import html.parser
import importlib.util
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
ENV = dict(os.environ, DYN_SDK=str(ROOT), DYN=DYN)
CHAPTERS = sorted((ROOT / 'docs/book/chapters').glob('*.txt'))
GUIDES = sorted((ROOT / 'docs/guide').glob('*.md'))
REPOSITORY = 'https://github.com/17robots/dyn/'
# The home page's program, shown on the site: checked like a Book sample.
HOME = ROOT / 'docs/site/home/main.dyn'
OUTPUTS_FILE = ROOT / 'docs/book/outputs.json'
REFERENCE_FILE = ROOT / 'docs/book/reference.md'
# Samples that serve until stopped: built, never run.
SERVERS = ('evented.serve', 'evented.listen')


def load_tool(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / 'tools' / f'{name}.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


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

    def __init__(self, check_backticks=False):
        super().__init__()
        self.ids, self.links, self.open, self.errors = set(), [], [], []
        self.check_backticks = check_backticks
        self.code_depth = 0

    def handle_starttag(self, tag, attributes):
        attributes = dict(attributes)
        if 'id' in attributes:
            if attributes['id'] in self.ids:
                self.errors.append(f'duplicate id {attributes["id"]!r}')
            self.ids.add(attributes['id'])
        self.links += [attributes[name] for name in ('href', 'src') if name in attributes]
        if tag in ('code', 'pre', 'script', 'style'):
            self.code_depth += 1
        if tag not in VOID:
            self.open.append((tag, self.getpos()))

    def handle_endtag(self, tag):
        if tag in ('code', 'pre', 'script', 'style') and self.code_depth > 0:
            self.code_depth -= 1
        if tag in VOID:
            return
        if not self.open or self.open[-1][0] != tag:
            self.errors.append(f'</{tag}> at line {self.getpos()[0]} closes {self.open[-1] if self.open else "nothing"}')
        else:
            self.open.pop()

    def handle_data(self, data):
        if self.check_backticks and self.code_depth == 0 and '`' in data:
            self.errors.append(f'raw backtick in prose at line {self.getpos()[0]}: {data.strip()!r}')


def lexicon():
    """The highlighter's word counts, read from the compiler the way docs/site/highlight.dyn reads them."""
    parser = (ROOT / 'src/parser.c').read_text() + (ROOT / 'src/parser_source.inc').read_text()
    keywords = set(re.findall(r'(?:is|take|expect)\(p, "([a-z_]+)"', parser)) - {'_', 'import', 'is', 'package'}
    primitive = (ROOT / 'src/parser.c').read_text().split('static bool primitive(Parser *p) {\n', 1)[1].split('};', 1)[0]
    types = re.findall(r'"(\w+)"', primitive)
    builtins = re.findall(r'^  \{"(#[a-z_]+)"', (ROOT / 'src/builtins.inc').read_text(), re.M)
    return f'{len(keywords)} keywords, {len(types)} types, {len(builtins)} builtins'


def check_site(site, report):
    """Problems with the built site, one line each."""
    problems = []
    if lexicon() not in report:
        problems.append(f'site: the highlighter should find {lexicon()} in the compiler sources: {report}')
    listed = [line.strip().split('  ')[0] for line in (ROOT / 'docs/site/nav.txt').read_text().splitlines()
              if line.startswith(' ') and line.strip()]
    for path in CHAPTERS + GUIDES + [REFERENCE_FILE]:
        if str(path.relative_to(ROOT)) not in listed:
            problems.append(f'docs/site/nav.txt does not list {path.relative_to(ROOT)}')
    for name in ('index.html', 'search.json', 'site.css', 'site.js', 'favicon.svg', 'book/01-start.html',
                 'book/index.html', 'book/reference.html', 'guide/index.html', 'guide/language.html',
                 'guide/std-index.html', 'api/index.html', 'api/core.html', 'api/heap.html',
                 'api/std.html', 'api/vendor.html', 'api/vendor/sqlite.html', 'api/heap/encoding/json.html'):
        if not (site / name).is_file():
            problems.append(f'site: no {name}')
    site_api = load_tool('site_api')
    by_layer = site_api.discover_modules()
    expected_modules = [mod for mods in by_layer.values() for mod in mods]
    expected_api_pages = 1 + len(site_api.LAYERS) + len(expected_modules)
    pages = {}
    for path in sorted(site.rglob('*.html')):
        is_book_chapter = path.parent.name == 'book' and re.match(r'^\d\d-', path.name) is not None
        page = Page(check_backticks=is_book_chapter)
        page.feed(path.read_text())
        page.close()
        if page.open:
            page.errors.append(f'unclosed {page.open[-1]}')
        pages[path] = page
    if len(pages) != len(listed) + expected_api_pages + 1:
        problems.append(
            f'site: {len(pages)} pages for {len(listed)} listed, {expected_api_pages} API pages and the home page'
        )
    for mod in expected_modules:
        mod_html = site / 'api' / f'{mod}.html'
        if not mod_html.is_file():
            problems.append(f'site: missing API page for {mod}')
        elif '<div class="code" data-lang="dyn">' not in mod_html.read_text():
            problems.append(f'site: api/{mod}.html is missing a highlighted Dyn example')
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
    for wanted in ('Dyn language reference', 'Chapter 05: Arenas, sub-arenas and pools', 'Current release and compiler surface',
                   'core/bytes.find', 'heap/container/map.Map', 'API & Vendor Reference', 'vendor/sqlite',
                   'vendor/sqlite.open_schema'):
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


assert len(CHAPTERS) >= 14, [path.name for path in CHAPTERS]
titles = [path.read_text().splitlines()[0] for path in CHAPTERS]
for index, title in enumerate(titles, 1):
    assert re.fullmatch(rf'Chapter {index:02}: \S.*', title), title
failures = []
count = 0
observed_outputs = {}
with tempfile.TemporaryDirectory(prefix='dyn-book-') as temporary:
    for chapter in CHAPTERS + [HOME]:
        found = samples(chapter) if chapter != HOME else [(1, {}, HOME.read_text())]
        key_prefix = 'home/main.dyn' if chapter == HOME else chapter.name
        for sample_index, (line, options, source) in enumerate(found, 1):
            count += 1
            label = f'{chapter.name}:{line}'
            sample_key = f'{key_prefix}#{sample_index}'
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
            mode_outputs = {}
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
                else:
                    mode_outputs[mode] = ran.stdout
            if len(mode_outputs) == 2 and 'nondeterministic' not in options:
                if mode_outputs['--debug'] != mode_outputs['--release']:
                    failures.append(
                        f'{label}: debug/release output mismatch: {mode_outputs["--debug"]!r} != {mode_outputs["--release"]!r}'
                    )
                else:
                    observed_outputs[sample_key] = mode_outputs['--release']

    # Verified sample outputs and auto-generated docs/book/reference.md.
    expected_outputs_text = json.dumps(observed_outputs, indent=2, sort_keys=True) + '\n'
    if not OUTPUTS_FILE.is_file() or OUTPUTS_FILE.read_text() != expected_outputs_text:
        failures.append('docs/book/outputs.json is out of date: run python3 tools/sync-book.py')
    sync_mod = load_tool('sync-book')
    expected_reference = sync_mod.render_reference(DYN, ENV, observed_outputs)
    if not REFERENCE_FILE.is_file() or REFERENCE_FILE.read_text() != expected_reference:
        failures.append('docs/book/reference.md is out of date: run python3 tools/sync-book.py')

    # Compiler/std surface and stale-prose drift checks.
    drift = run([sys.executable, str(ROOT / 'tools/book-drift.py'), '--check'])
    if drift.returncode:
        failures.append(f'book-drift:\n{drift.stdout}{drift.stderr}')

    # The site: docs/site over the repository, plus type-checking curated API examples.
    site_api = load_tool('site_api')
    for mod_name, ex_code in site_api.CURATED_EXAMPLES.items():
        ex_dir = Path(temporary) / ('api-ex-' + mod_name.replace('/', '_'))
        ex_dir.mkdir()
        (ex_dir / 'main.dyn').write_text(ex_code.strip() + '\n')
        checked = run([DYN, 'check', str(ex_dir)])
        if checked.returncode:
            failures.append(f'tools/site_api.py CURATED_EXAMPLES[{mod_name!r}]:\n{checked.stdout}{checked.stderr}')

    site = Path(temporary) / 'site'
    built = subprocess.run([sys.executable, str(ROOT / 'docs/site/build.py'), str(site)], capture_output=True,
                           text=True, timeout=300, env=ENV)
    if built.returncode:
        failures.append(f'site: docs/site/build.py\n{built.stdout}{built.stderr}')
    else:
        failures += check_site(site, built.stdout)

# The Pages and release workflows: main pushes, published releases, workflow_call
# from release.yml, and manual runs. It checks the samples and drift with this
# commit's compiler, builds the site and deploys it.
workflow = (ROOT / '.github/workflows/book.yml').read_text()
assert not (ROOT / 'docs/book/pages.yml').exists(), 'the Pages workflow lives in .github/workflows/book.yml'
trigger = workflow[workflow.index('\non:\n') + 1:workflow.index('\npermissions:')]
assert set(re.findall(r'^  (\w+):', trigger, re.M)) == {'push', 'release', 'workflow_dispatch'}, trigger
assert re.search(r'^    branches: \[main\]$', trigger, re.M) and 'pull_request' not in trigger, trigger
assert not (ROOT / 'docs/book/build.py').exists(), 'docs/site/build.py builds the site'
for path in ('docs/book/**', 'docs/guide/**', 'docs/site/**', 'docs/README.md', 'src/builtins.inc', 'src/parser.c',
             'src/parser_source.inc', 'src/target.c', 'core/**', 'heap/**', 'std/**', 'vendor/**',
             'tools/site_api.py'):
    assert f"      - '{path}'" in trigger, f'.github/workflows/book.yml: no trigger on {path}'
for step in ('python3 tools/build.py all dyn-release', 'python3 tests/book.py', 'python3 docs/site/build.py build/site',
             'actions/upload-pages-artifact@', 'path: build/site', 'actions/deploy-pages@', 'pages: write',
             'id-token: write', 'name: github-pages'):
    assert step in workflow, f'.github/workflows/book.yml: no {step!r}'
release_wf = (ROOT / '.github/workflows/release.yml').read_text()
assert 'python3 tests/book.py' in release_wf and ', book]' in release_wf, '.github/workflows/release.yml must gate on book'
assert (ROOT / '.github/workflows/book-update.yml').is_file(), 'missing .github/workflows/book-update.yml'
assert not failures, '\n'.join(failures)
print(f'PASS book: {count} samples in {len(CHAPTERS)} chapters and the home page build (debug and release) '
      f'matching outputs.json; reference.md and surface.json are fresh; '
      f'the site builds {len(CHAPTERS) + len(GUIDES) + 1} chapters, reference and guides with every link resolving; '
      'the release and Pages workflows keep it synced and published')
