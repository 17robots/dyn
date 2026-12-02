#!/usr/bin/env python3
"""Detect Book and guide drift against the compiler, standard library and
migration tables, and emit an actionable release-update brief.

Modes:
  --check   Exit 1 if docs/book/surface.json is out of date, a structural
            book invariant is broken, or Book/guide prose references a removed
            or moved module/API from src/removed_*.inc.
  --update  Record the current compiler/language/std surface in
            docs/book/surface.json (run after updating the Book for a change).
  --report  Print a human-readable drift summary (default).
  --prompt  Emit a Markdown brief suitable for an agent or author updating the
            Book for the current changes.
  --json    Emit machine-readable JSON drift report.
"""
import argparse
import json
from pathlib import Path
import re
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import book_surface as bs  # noqa: E402

ROOT = bs.ROOT
SURFACE_FILE = ROOT / 'docs/book/surface.json'
CHAPTERS_DIR = ROOT / 'docs/book/chapters'
BOOK_README = ROOT / 'docs/book/README.md'
NAV_FILE = ROOT / 'docs/site/nav.txt'

# Guides that intentionally quote historical/removed paths or are generated.
SKIP_PROSE_FILES = {
    'docs/guide/std-index.md',
    'docs/guide/stability.md',
}

# Lines describing a historical change or migration are allowed to mention old names.
HISTORICAL_LINE_RE = re.compile(
    r'\b(removed|moved|renamed|migration|migrated|before the freeze|no longer|'
    r'was removed|replaced by|replace |replaces |preview\s+\d+|legacy|deprecated|'
    r'previously|used to be|old |former|split into)\b',
    re.I,
)


def scan_stale_prose(root=ROOT, dyn_bin=None):
    """Find Book and guide prose references to removed/moved modules or APIs."""
    removed_modules, removed_apis, moved_apis = bs.parse_migration_tables(root)
    live_members = bs.live_short_members(root, dyn_bin)
    live_modules = set(bs.extract_std_modules(root))

    # Only flag module paths that no longer exist in the SDK.
    dead_modules = {
        path: info for path, info in removed_modules.items()
        if path not in live_modules
    }
    mod_patterns = [
        (path, re.compile(r'(?<![A-Za-z0-9_/-])' + re.escape(path) + r'(?![A-Za-z0-9_/-])'), info)
        for path, info in sorted(dead_modules.items())
    ]

    # Only flag alias.member pairs where `member` is not currently live on `alias`.
    dead_apis = {}
    for module, member, rename, hint in removed_apis:
        alias = module.rsplit('/', 1)[-1]
        if len(alias) < 2 or member in live_members.get(alias, set()):
            continue
        key = f'{alias}.{member}'
        replacement = f'{alias}.{rename}' if rename else (hint or 'removed')
        dead_apis.setdefault(key, replacement)
    for module, member, to_module, to_member, hint in moved_apis:
        alias = module.rsplit('/', 1)[-1]
        if len(alias) < 2 or member in live_members.get(alias, set()):
            continue
        key = f'{alias}.{member}'
        to_alias = to_module.rsplit('/', 1)[-1] if to_module else ''
        replacement = f'{to_alias}.{to_member} ({to_module})' if to_module and to_member else (hint or 'moved')
        dead_apis.setdefault(key, replacement)

    api_patterns = [
        (key, re.compile(r'(?<![A-Za-z0-9_.])' + re.escape(key) + r'(?![A-Za-z0-9_])'), repl)
        for key, repl in sorted(dead_apis.items())
    ]

    files = sorted(CHAPTERS_DIR.glob('*.txt')) + [BOOK_README] + sorted((root / 'docs/guide').glob('*.md'))
    findings = []
    for path in files:
        rel = path.relative_to(root).as_posix()
        if rel in SKIP_PROSE_FILES:
            continue
        in_fence = False
        for lineno, line in enumerate(path.read_text().splitlines(), 1):
            stripped = line.lstrip()
            if stripped.startswith('```'):
                in_fence = not in_fence
                continue
            if in_fence:
                continue
            if HISTORICAL_LINE_RE.search(line):
                continue
            for old_mod, pat, (moved, hint) in mod_patterns:
                if pat.search(line):
                    repl = moved or hint or 'removed'
                    findings.append({
                        'file': rel,
                        'line': lineno,
                        'kind': 'module',
                        'match': old_mod,
                        'replacement': repl,
                    })
            for old_api, pat, repl in api_patterns:
                if pat.search(line):
                    findings.append({
                        'file': rel,
                        'line': lineno,
                        'kind': 'api',
                        'match': old_api,
                        'replacement': repl,
                    })
    return findings


def check_structure(root=ROOT):
    """Verify structural invariants across chapters, README, nav.txt and Chapter 01."""
    problems = []
    chapters = sorted(CHAPTERS_DIR.glob('*.txt'))
    readme = BOOK_README.read_text()
    nav = NAV_FILE.read_text()

    for ch in chapters:
        rel_from_book = f'chapters/{ch.name}'
        rel_from_root = ch.relative_to(root).as_posix()
        if rel_from_book not in readme:
            problems.append(f'docs/book/README.md does not list {rel_from_book}')
        if rel_from_root not in nav:
            problems.append(f'docs/site/nav.txt does not list {rel_from_root}')
        # Check for unmatched inline backticks outside fenced code blocks.
        in_fence = False
        for lineno, line in enumerate(ch.read_text().splitlines(), 1):
            if line.startswith('```'):
                in_fence = not in_fence
                continue
            if not in_fence and line.count('`') % 2 != 0:
                problems.append(f'{rel_from_root}:{lineno}: unmatched backtick in chapter prose')

    if 'docs/book/reference.md' not in nav:
        problems.append('docs/site/nav.txt does not list docs/book/reference.md')

    if chapters:
        highest = len(chapters)
        start_text = (CHAPTERS_DIR / '01-start.txt').read_text().lower()
        if f'chapter {highest}' not in start_text:
            problems.append(
                f'docs/book/chapters/01-start.txt does not mention chapter {highest} in its outline'
            )

    return problems


def analyze(root=ROOT, dyn_bin=None):
    dyn_bin = dyn_bin or bs.find_compiler(root)
    current = bs.extract_surface(root, dyn_bin)
    if SURFACE_FILE.is_file():
        recorded = json.loads(SURFACE_FILE.read_text())
        surface_diff = bs.diff_surfaces(recorded, current)
    else:
        recorded = None
        surface_diff = {'missing_baseline': True}
    stale_prose = scan_stale_prose(root, dyn_bin)
    structure = check_structure(root)
    return {
        'current_surface': current,
        'recorded_release': recorded.get('release') if recorded else None,
        'surface_diff': surface_diff,
        'stale_prose': stale_prose,
        'structure': structure,
        'has_drift': bool(surface_diff or stale_prose or structure),
    }


def format_report(report):
    lines = []
    if not report['has_drift']:
        lines.append(
            f"PASS book-drift: surface ({report['current_surface']['release']}), "
            'structure and prose match this compiler'
        )
        return '\n'.join(lines)

    lines.append('Book drift detected:')
    sdiff = report['surface_diff']
    if sdiff.get('missing_baseline'):
        lines.append('  - docs/book/surface.json is missing (run python3 tools/book-drift.py --update)')
    else:
        if 'release' in sdiff:
            lines.append(f"  - release changed: {sdiff['release']['from']} -> {sdiff['release']['to']}")
        for key, delta in sdiff.items():
            if key == 'release':
                continue
            if delta.get('added'):
                lines.append(f"  - {key} added ({len(delta['added'])}): {', '.join(delta['added'])}")
            if delta.get('removed'):
                lines.append(f"  - {key} removed ({len(delta['removed'])}): {', '.join(delta['removed'])}")
    for item in report['structure']:
        lines.append(f'  - structure: {item}')
    for hit in report['stale_prose']:
        lines.append(
            f"  - stale {hit['kind']} in {hit['file']}:{hit['line']}: "
            f"'{hit['match']}' -> {hit['replacement']}"
        )
    lines.append('')
    lines.append('After updating the Book chapters/guides, run:')
    lines.append('  python3 tools/sync-book.py')
    lines.append('  python3 tools/book-drift.py --update')
    lines.append('  python3 tests/book.py')
    return '\n'.join(lines)


def format_prompt(report, root=ROOT):
    version, changelog_body, has_unreleased, unreleased_body = bs.extract_latest_changelog(root)
    chapters = sorted(CHAPTERS_DIR.glob('*.txt'))
    lines = [
        f'# Dyn Book Update Brief ({version})',
        '',
        'Update the Dyn Book (`docs/book/chapters/*.txt`, `docs/book/README.md`) and any',
        'affected guides (`docs/guide/*.md`) so examples and prose accurately reflect the',
        'current compiler, language and standard library.',
        '',
        '## Detected drift',
        '',
    ]
    if not report['has_drift']:
        lines.append('No surface, structural or stale-prose drift detected.')
    else:
        lines.append('```text')
        lines.append(format_report(report))
        lines.append('```')

    lines += [
        '',
        f'## Latest CHANGELOG ({version})',
        '',
        changelog_body or '*(empty)*',
    ]
    if has_unreleased and unreleased_body:
        lines += ['', '## Unreleased CHANGELOG entries', '', unreleased_body]

    lines += [
        '',
        '## Book chapters',
        '',
    ]
    for ch in chapters:
        title = ch.read_text().splitlines()[0]
        lines.append(f'- `docs/book/chapters/{ch.name}` — {title}')

    lines += [
        '',
        '## Rules for updates',
        '',
        '1. Every ```` ```dyn ```` block in `docs/book/chapters/*.txt` must be a complete, runnable `main.dyn` (or carry `target=`, `board=`, or `test`).',
        '2. Book chapters use `.txt` format: line 1 is `Chapter NN: Title`, `# ` headings, `- ` lists, inline `` `code` `` spans, and fenced code blocks.',
        '3. Keep prose factual and concise; never invent APIs — verify with `dyn docs MODULE`.',
        '4. After editing, run:',
        '   ```sh',
        '   python3 tools/sync-book.py',
        '   python3 tools/book-drift.py --update',
        '   python3 tests/book.py',
        '   ```',
        '',
    ]
    return '\n'.join(lines)


def main():
    parser = argparse.ArgumentParser(description='Check Book drift against the compiler and std.')
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--check', action='store_true', help='Fail with exit code 1 on any drift')
    group.add_argument('--update', action='store_true', help='Write current surface to docs/book/surface.json')
    group.add_argument('--report', action='store_true', help='Print human-readable drift report')
    group.add_argument('--prompt', action='store_true', help='Print a Markdown update brief for an agent/author')
    group.add_argument('--json', action='store_true', help='Print JSON report')
    args = parser.parse_args()

    dyn_bin = bs.find_compiler(ROOT)
    if args.update:
        surface = bs.extract_surface(ROOT, dyn_bin)
        SURFACE_FILE.write_text(json.dumps(surface, indent=2) + '\n')
        print(
            f"wrote docs/book/surface.json ({surface['release']}: "
            f"{len(surface['keywords'])} keywords, {len(surface['primitive_types'])} types, "
            f"{len(surface['builtins'])} builtins, {len(surface['targets'])} targets, "
            f"{len(surface['std_modules'])} std modules)"
        )
        return

    report = analyze(ROOT, dyn_bin)
    if args.json:
        print(json.dumps(report, indent=2))
    elif args.prompt:
        print(format_prompt(report, ROOT))
    elif args.check:
        print(format_report(report))
        if report['has_drift']:
            raise SystemExit(1)
    else:
        print(format_report(report))


if __name__ == '__main__':
    main()
