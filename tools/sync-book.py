#!/usr/bin/env python3
"""Synchronize the Dyn Book, examples and generated compiler documentation.

Default (write) mode:
  1. Applies `dyn fix` and `dyn fmt` to every ```dyn sample in docs/book/chapters/
     and docs/site/home/main.dyn, writing canonical updates back in place.
  2. Applies `dyn fix` and `dyn fmt` to examples/ and docs/site/, and refreshes
     examples/*/session.txt transcripts.
  3. Regenerates docs/guide/std-index.md and src/guide.inc.
  4. Builds (debug + release) and executes every runnable Book sample, writing
     verified outputs to docs/book/outputs.json.
  5. Regenerates docs/book/reference.md directly from the compiler, SDK and
     CHANGELOG.md (version, highlights, lexicon, CLI, targets, boards, std map,
     and verified sample outputs).

--check mode verifies that docs/book/outputs.json and docs/book/reference.md
match the current compiler and chapters without modifying any files.
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import book_surface as bs  # noqa: E402

ROOT = bs.ROOT
CHAPTERS_DIR = ROOT / 'docs/book/chapters'
HOME = ROOT / 'docs/site/home/main.dyn'
OUTPUTS_FILE = ROOT / 'docs/book/outputs.json'
REFERENCE_FILE = ROOT / 'docs/book/reference.md'


def run_cmd(args, env, cwd=ROOT, check=False):
    return subprocess.run(args, cwd=cwd, capture_output=True, text=True, timeout=300, env=env, check=check)


def fix_and_format_source(dyn_bin, env, source, options):
    """Run dyn fix + dyn fmt on a single main.dyn snippet and return updated text."""
    with tempfile.TemporaryDirectory(prefix='dyn-book-sync-') as tmp:
        project = Path(tmp) / 'sample'
        project.mkdir()
        main = project / 'main.dyn'
        main.write_text(source)
        # Skip multi-target fix when a sample targets a specific bare-metal board/target.
        if 'board' not in options:
            fix_args = [dyn_bin, 'fix', '--quiet']
            if 'target' in options:
                fix_args += ['--target', options['target']]
            fix_args.append(str(project))
            # Repeat once so cascading fixes settle.
            for _ in range(2):
                res = run_cmd(fix_args, env)
                if res.returncode != 0:
                    break
        fmt = run_cmd([dyn_bin, 'fmt', str(project)], env)
        if fmt.returncode == 0:
            return main.read_text()
        return source


def sync_book_samples(dyn_bin, env):
    changed = []
    for chapter in sorted(CHAPTERS_DIR.glob('*.txt')):
        samples = bs.extract_book_samples(chapter)
        updates = {}
        for sample in samples:
            updated = fix_and_format_source(dyn_bin, env, sample['source'], sample['options'])
            if updated != sample['source']:
                updates[sample['start_line']] = updated
        if updates and bs.replace_book_samples(chapter, updates):
            changed.append(chapter.relative_to(ROOT).as_posix())
    home_src = HOME.read_text()
    home_updated = fix_and_format_source(dyn_bin, env, home_src, {})
    if home_updated != home_src:
        HOME.write_text(home_updated)
        changed.append(HOME.relative_to(ROOT).as_posix())
    return changed


def sync_examples_and_site(dyn_bin, env):
    targets = sorted(
        d for d in (ROOT / 'examples').iterdir()
        if d.is_dir() and any(d.rglob('*.dyn'))
    )
    targets.append(ROOT / 'docs/site')
    for directory in targets:
        run_cmd([dyn_bin, 'fix', '--quiet', str(directory)], env)
        run_cmd([dyn_bin, 'fmt', str(directory)], env)
    # Refresh recorded example transcripts against the debug build.
    debug_bin = ROOT / 'build/dyn'
    ex_env = dict(env)
    if debug_bin.is_file():
        ex_env['DYN'] = str(debug_bin)
    else:
        ex_env['DYN'] = dyn_bin
    res = run_cmd([sys.executable, str(ROOT / 'tests/examples.py'), '--update'], ex_env)
    if res.returncode != 0:
        raise SystemExit(f'tests/examples.py --update failed:\n{res.stdout}{res.stderr}')


def collect_sample_outputs(dyn_bin, env):
    """Build (debug and release) and run every runnable Book sample."""
    outputs = {}
    chapters = sorted(CHAPTERS_DIR.glob('*.txt'))
    with tempfile.TemporaryDirectory(prefix='dyn-book-out-') as tmp:
        for path in chapters + [HOME]:
            if path == HOME:
                samples = [{'start_line': 1, 'options': {}, 'source': HOME.read_text()}]
                key_prefix = 'home/main.dyn'
            else:
                samples = bs.extract_book_samples(path)
                key_prefix = path.name
            for idx, sample in enumerate(samples, 1):
                options = sample['options']
                source = sample['source']
                if 'test' in options or 'board' in options or 'target' in options or 'nondeterministic' in options:
                    continue
                if any(server in source for server in bs.SERVERS):
                    continue
                sample_key = f'{key_prefix}#{idx}'
                project = Path(tmp) / f'{path.stem}-{idx}'
                project.mkdir()
                (project / 'main.dyn').write_text(source)
                runs = {}
                for mode in ('--debug', '--release'):
                    binary = project / ('out' + mode)
                    built = run_cmd(
                        [dyn_bin, 'build', str(project), mode, '--no-cache', '--quiet', '--output', str(binary)],
                        env,
                    )
                    if built.returncode != 0:
                        raise SystemExit(
                            f'sync-book: {sample_key} failed to build ({mode}):\n{built.stdout}{built.stderr}'
                        )
                    ran = run_cmd([str(binary)], env, cwd=project)
                    if ran.returncode != 0:
                        raise SystemExit(
                            f'sync-book: {sample_key} exited {ran.returncode} ({mode}):\n{ran.stdout}{ran.stderr}'
                        )
                    runs[mode] = ran.stdout
                if runs['--debug'] != runs['--release']:
                    raise SystemExit(
                        f'sync-book: {sample_key} debug/release output mismatch:\n'
                        f'debug:   {runs["--debug"]!r}\nrelease: {runs["--release"]!r}'
                    )
                outputs[sample_key] = runs['--release']
    return outputs


def _summarize_changelog(body, max_bullets=16):
    """Extract concise complete first-sentence summaries from a CHANGELOG release section."""
    bullets = []
    current = None
    for line in body.splitlines():
        if line.startswith('- '):
            if current is not None:
                bullets.append(current)
            current = line[2:].strip()
        elif current is not None and line.startswith('  ') and line.strip():
            current += ' ' + line.strip()
        else:
            if current is not None:
                bullets.append(current)
                current = None
    if current is not None:
        bullets.append(current)

    out = []
    for item in bullets:
        m = re.match(r'^\*\*([^*]+)\*\*:?\s*(.*)$', item)
        if not m:
            continue
        title = m.group(1).rstrip(':')
        rest = m.group(2).strip()
        # Take the complete first sentence (splitting only outside code spans).
        sentence = rest
        in_code = False
        for i, ch in enumerate(rest):
            if ch == '`':
                in_code = not in_code
            elif not in_code and ch == '.' and (i + 1 == len(rest) or rest[i + 1] == ' '):
                sentence = rest[:i + 1]
                break
        out.append(f'- **{title}:** {sentence}' if sentence else f'- **{title}**')
        if len(out) >= max_bullets:
            break
    return out


def render_reference(dyn_bin, env, outputs):
    """Generate docs/book/reference.md from live compiler, SDK and changelog data."""
    surface = bs.extract_surface(ROOT, dyn_bin)
    commands, _ = bs.extract_cli(dyn_bin, ROOT)
    version, body, has_unreleased, unreleased_body = bs.extract_latest_changelog(ROOT)

    scalars = [t for t in surface['primitive_types'] if not re.search(r'x\d+$', t)]
    vectors = [t for t in surface['primitive_types'] if re.search(r'x\d+$', t)]

    by_layer = {'core': [], 'heap': [], 'std': []}
    for mod in surface['std_modules']:
        layer = mod.split('/', 1)[0]
        by_layer[layer].append(mod)

    std_index = ROOT / 'docs/guide/std-index.md'
    decl_count = std_index.read_text().count('\n- ') if std_index.is_file() else 0

    lines = [
        '# Current release and compiler surface',
        '',
        'Generated automatically by `tools/sync-book.py` from this commit\'s compiler,',
        'standard library and `CHANGELOG.md`. Every list and sample output below is',
        'verified by `tests/book.py`.',
        '',
        f'## Release {version}',
        '',
    ]
    highlights = _summarize_changelog(body)
    if highlights:
        lines.extend(highlights)
    else:
        lines.append(f'See [CHANGELOG.md](../../CHANGELOG.md) for the full `{version}` release notes.')
    if has_unreleased and unreleased_body:
        unreleased_bullets = _summarize_changelog(unreleased_body, max_bullets=6)
        if unreleased_bullets:
            lines += ['', '### Unreleased changes on main', '', *unreleased_bullets]

    lines += [
        '',
        '## Language lexicon',
        '',
        f'- **Keywords ({len(surface["keywords"])}):** ' + ', '.join(f'`{k}`' for k in surface['keywords']),
        f'- **Scalar & special types ({len(scalars)}):** ' + ', '.join(f'`{t}`' for t in scalars),
        f'- **SIMD vector types ({len(vectors)}):** ' + ', '.join(f'`{t}`' for t in vectors),
        f'- **Builtins ({len(surface["builtins"])}):** ' + ', '.join(f'`{b}`' for b in surface['builtins']),
        '',
        'See the [language reference](../guide/language.md) for exact rules.',
        '',
        '## CLI commands',
        '',
        '| Command | Purpose |',
        '| --- | --- |',
    ]
    for name, desc in commands.items():
        safe_desc = desc.replace('|', '\\|')
        lines.append(f'| `dyn {name}` | {safe_desc} |')

    lines += [
        '',
        f'**Build and global flags ({len(surface["cli_flags"])}):** ' + ', '.join(f'`{f}`' for f in surface['cli_flags']),
        '',
        '## Targets and boards',
        '',
        f'- **Targets ({len(surface["targets"])}):** ' + ', '.join(f'`{t}`' for t in surface['targets']),
        f'- **Shipped bare-metal boards ({len(surface["boards"])}):** ' + ', '.join(f'`{b}`' for b in surface['boards']),
        '',
        'See [target support scope](../internals/release.md#support-scope) and [bare metal](../guide/bare-metal.md).',
        '',
        '## Standard library layers',
        '',
        f'The SDK ships **{len(surface["std_modules"])} modules** ({decl_count:,} public declarations in the '
        '[std index](../guide/std-index.md)), split into three layers:',
        '',
        '| Layer | Contract | Modules |',
        '| --- | --- | ---: |',
        f'| `core/` | OS-free, allocation-free (works on bare metal and Wasm) | {len(by_layer["core"])} |',
        f'| `heap/` | Arena-backed, OS-free | {len(by_layer["heap"])} |',
        f'| `std/` | OS-backed (files, console, threads, fibers, sockets, TLS, DBs) | {len(by_layer["std"])} |',
        '',
    ]
    for layer in ('core', 'heap', 'std'):
        top_groups = sorted({
            '/'.join(m.split('/')[:2]) for m in by_layer[layer]
        })
        lines.append(f'- **`{layer}/`:** ' + ', '.join(f'`{g}`' for g in top_groups))

    lines += [
        '',
        '## Verified Book sample outputs',
        '',
        'Every runnable host sample in the Book is compiled in debug and release mode and checked against these outputs:',
        '',
        '| Sample | Verified output |',
        '| --- | --- |',
    ]
    for key, out in outputs.items():
        chapter_name = key.split('#', 1)[0]
        if chapter_name == 'home/main.dyn':
            label = '[home/main.dyn](../site/home/main.dyn)'
        else:
            label = f'[{key}](chapters/{chapter_name})'
        rendered = out.strip().replace('\n', ' / ').replace('|', '\\|')
        if not rendered:
            rendered = '*(no output)*'
        else:
            rendered = f'`{rendered}`'
        lines.append(f'| {label} | {rendered} |')

    lines.append('')
    return '\n'.join(lines)


def main():
    parser = argparse.ArgumentParser(description='Sync or verify the Dyn Book against this compiler.')
    parser.add_argument('--check', action='store_true', help='Verify without modifying files')
    parser.add_argument('--no-fix', action='store_true', help='Skip dyn fix / dyn fmt on Book samples')
    parser.add_argument('--no-examples', action='store_true', help='Skip syncing examples/ and session transcripts')
    args = parser.parse_args()

    dyn_bin = bs.find_compiler(ROOT)
    env = bs.dyn_env(ROOT)

    if not args.check:
        if not args.no_fix:
            changed = sync_book_samples(dyn_bin, env)
            if changed:
                print('updated Book samples:', ', '.join(changed))
        if not args.no_examples:
            sync_examples_and_site(dyn_bin, env)
        run_cmd([sys.executable, str(ROOT / 'tools/std-index.py')], env, check=True)
        run_cmd([sys.executable, str(ROOT / 'tools/gen-guide.py')], env, check=True)

    outputs = collect_sample_outputs(dyn_bin, env)
    outputs_text = json.dumps(outputs, indent=2, sort_keys=True) + '\n'
    reference_text = render_reference(dyn_bin, env, outputs)

    if args.check:
        problems = []
        if not OUTPUTS_FILE.is_file() or OUTPUTS_FILE.read_text() != outputs_text:
            problems.append('docs/book/outputs.json is out of date: run python3 tools/sync-book.py')
        if not REFERENCE_FILE.is_file() or REFERENCE_FILE.read_text() != reference_text:
            problems.append('docs/book/reference.md is out of date: run python3 tools/sync-book.py')
        if problems:
            raise SystemExit('\n'.join(problems))
        print(f'PASS sync-book: {len(outputs)} sample outputs and docs/book/reference.md match this compiler')
    else:
        OUTPUTS_FILE.write_text(outputs_text)
        REFERENCE_FILE.write_text(reference_text)
        print(f'wrote docs/book/outputs.json ({len(outputs)} samples) and docs/book/reference.md')


if __name__ == '__main__':
    main()
