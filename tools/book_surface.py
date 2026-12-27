#!/usr/bin/env python3
"""Shared compiler/language/std surface extraction and Book parsing helpers.

Used by tools/sync-book.py, tools/book-drift.py, tools/book-auto-author.py and
tests/book.py so every check and generated artifact reads the exact same source
of truth from the compiler and SDK.
"""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SERVERS = ('evented.serve', 'evented.listen')


def find_compiler(root=ROOT):
    named = os.environ.get('DYN')
    if named:
        return str(Path(named).resolve())
    for candidate in (root / 'build/dyn-release', root / 'build/dyn'):
        if candidate.is_file():
            return str(candidate.resolve())
    found = shutil.which('dyn')
    return found or str((root / 'build/dyn-release').resolve())


def dyn_env(root=ROOT):
    return dict(os.environ, DYN_SDK=str(root))


def extract_lexicon(root=ROOT):
    """Keywords, primitive types and builtins, matching docs/site/highlight.dyn."""
    parser_c = (root / 'src/parser.c').read_text()
    parser_source = (root / 'src/parser_source.c').read_text()
    combined = parser_c + parser_source
    keywords = sorted(
        set(re.findall(r'(?:is|take|expect)\(p, "([a-z_]+)"', combined))
        - {'_', 'distinct', 'import', 'is', 'package'}
    )
    primitive_block = parser_c.split('static bool primitive(Parser *p) {\n', 1)[1].split('};', 1)[0]
    primitive_types = sorted(set(re.findall(r'"(\w+)"', primitive_block)))
    builtins = sorted(set(re.findall(r'^  \{"(#[a-z_]+)"', (root / 'src/builtins.h').read_text(), re.M)))
    return keywords, primitive_types, builtins


def extract_targets(root=ROOT):
    text = (root / 'src/target.c').read_text()
    body = text.split('static const DynTarget targets[] = {', 1)[1].split('};', 1)[0]
    return re.findall(r'\{\s*"([a-z0-9_-]+)"\s*,', body)


def extract_boards(root=ROOT):
    return sorted(
        path.stem for path in (root / 'boards').glob('*.dcf')
        if not path.name.endswith('.schema.dcf')
    )


def extract_std_modules(root=ROOT):
    modules = sorted({
        path.parent.relative_to(root).as_posix()
        for layer in ('core', 'std')
        if (root / layer).is_dir()
        for path in (root / layer).rglob('*.dyn')
    })
    return modules


def extract_cli(dyn_bin, root=ROOT):
    """Parse `dyn help` into (commands_dict, flags_list)."""
    result = subprocess.run(
        [dyn_bin, 'help'],
        cwd=root,
        capture_output=True,
        text=True,
        timeout=30,
        env=dyn_env(root),
    )
    if result.returncode != 0:
        raise RuntimeError(f'{dyn_bin} help failed:\n{result.stderr}')
    commands = {}
    flags = []
    section = None
    for line in result.stdout.splitlines():
        if line in ('Commands:', 'Core Commands:', 'Testing & Quality:', 'Docs & Tooling:'):
            section = 'commands'
            continue
        if line in ('Build options:', 'Global options:', 'Common Build & Global Flags:', 'Testing & Command Flags:', 'Advanced & Target Flags:'):
            section = 'options'
            continue
        if not line.strip():
            section = None
            continue
        if section == 'commands':
            match = re.match(r'^  (\S+)\s+(.*)$', line)
            if match:
                commands[match.group(1)] = match.group(2).strip()
        elif section == 'options':
            for flag in re.findall(r'--[a-z][a-z0-9-]*', line):
                if flag not in flags:
                    flags.append(flag)
    return commands, sorted(flags)


def extract_latest_changelog(root=ROOT):
    """Return (version, body_markdown, has_unreleased) from CHANGELOG.md."""
    text = (root / 'CHANGELOG.md').read_text()
    sections = re.split(r'^## ', text, flags=re.M)[1:]
    unreleased_body = ''
    for section in sections:
        lines = section.splitlines()
        heading = lines[0].strip()
        body = '\n'.join(lines[1:]).strip()
        if heading == 'Upgrading':
            continue
        if heading == 'Unreleased':
            unreleased_body = body
            continue
        return heading, body, bool(unreleased_body), unreleased_body
    return '0.1.0-dev', '', bool(unreleased_body), unreleased_body


def extract_surface(root=ROOT, dyn_bin=None):
    dyn_bin = dyn_bin or find_compiler(root)
    keywords, primitive_types, builtins = extract_lexicon(root)
    commands, flags = extract_cli(dyn_bin, root)
    version, _, _, _ = extract_latest_changelog(root)
    return {
        'release': version,
        'keywords': keywords,
        'primitive_types': primitive_types,
        'builtins': builtins,
        'cli_commands': sorted(commands.keys()),
        'cli_flags': flags,
        'targets': extract_targets(root),
        'boards': extract_boards(root),
        'std_modules': extract_std_modules(root),
    }


def diff_surfaces(old, new):
    """Return structured diff between two surface snapshots."""
    changes = {}
    if old.get('release') != new.get('release'):
        changes['release'] = {'from': old.get('release'), 'to': new.get('release')}
    for key in ('keywords', 'primitive_types', 'builtins', 'cli_commands', 'cli_flags', 'targets', 'boards', 'std_modules'):
        before = set(old.get(key, []))
        after = set(new.get(key, []))
        added = sorted(after - before)
        removed = sorted(before - after)
        if added or removed:
            changes[key] = {'added': added, 'removed': removed}
    return changes


def _strip_c_comments(text):
    return re.sub(r'/\*.*?\*/', '', text, flags=re.S)


def _c_string_literals(expr):
    """Join adjacent C string literals inside one initializer field, or None for NULL."""
    expr = expr.strip()
    if expr == 'NULL':
        return None
    parts = re.findall(r'"((?:\\.|[^"\\])*)"', expr)
    if not parts:
        return None
    return ''.join(parts)


def _parse_c_rows(array_body):
    """Parse `{...},` rows of a flat C struct array initializer."""
    rows = []
    for match in re.finditer(r'\{([^{}]+)\}', array_body):
        raw = match.group(1)
        fields, current, in_str, esc = [], [], False, False
        for ch in raw:
            if in_str:
                current.append(ch)
                if esc:
                    esc = False
                elif ch == '\\':
                    esc = True
                elif ch == '"':
                    in_str = False
            else:
                if ch == '"':
                    in_str = True
                    current.append(ch)
                elif ch == ',':
                    fields.append(''.join(current).strip())
                    current = []
                else:
                    current.append(ch)
        if current:
            fields.append(''.join(current).strip())
        rows.append(fields)
    return rows


def parse_migration_tables(root=ROOT):
    """Read removed/moved modules and APIs directly from src/removed_*.h."""
    removed_modules = {}
    rm_text = _strip_c_comments((root / 'src/removed_modules.h').read_text())
    rm_body = rm_text.split('removed_modules[] = {', 1)[1].split('};', 1)[0]
    for row in _parse_c_rows(rm_body):
        if len(row) < 3:
            continue
        old_path = _c_string_literals(row[0])
        moved = _c_string_literals(row[1])
        hint = _c_string_literals(row[2])
        if old_path:
            removed_modules[old_path] = (moved, hint)

    api_text = _strip_c_comments((root / 'src/removed_api.h').read_text())
    removed_apis = []
    ra_body = api_text.split('removed_apis[] = {', 1)[1].split('};', 1)[0]
    for row in _parse_c_rows(ra_body):
        if len(row) < 4:
            continue
        module = _c_string_literals(row[0])
        member = _c_string_literals(row[1])
        rename = _c_string_literals(row[2])
        hint = _c_string_literals(row[3])
        if module and member:
            removed_apis.append((module, member, rename, hint))

    moved_apis = []
    ma_body = api_text.split('moved_apis[] = {', 1)[1].split('};', 1)[0]
    for row in _parse_c_rows(ma_body):
        if len(row) < 6:
            continue
        module = _c_string_literals(row[0])
        member = _c_string_literals(row[1])
        to_module = _c_string_literals(row[2])
        to_member = _c_string_literals(row[3])
        hint = _c_string_literals(row[5])
        if module and member:
            moved_apis.append((module, member, to_module, to_member, hint))

    return removed_modules, removed_apis, moved_apis


def live_short_members(root=ROOT, dyn_bin=None):
    """Map short module basename -> set of currently live public member names."""
    dyn_bin = dyn_bin or find_compiler(root)
    by_alias = {}
    for module in extract_std_modules(root):
        alias = module.rsplit('/', 1)[-1]
        result = subprocess.run(
            [dyn_bin, 'docs', '--json', module],
            cwd=root,
            capture_output=True,
            text=True,
            timeout=60,
            env=dyn_env(root),
        )
        if result.returncode != 0:
            continue
        data = json.loads(result.stdout)
        names = by_alias.setdefault(alias, set())
        for source in data.get('files', []):
            for decl in source.get('declarations', []):
                name = decl.get('name')
                if name:
                    names.add(name)
    return by_alias


def extract_book_samples(path):
    """Return list of dicts for each ```dyn fenced block in a book chapter."""
    lines = path.read_text().splitlines()
    found, block, fence_line, info, start = [], None, None, None, 0
    for number, line in enumerate(lines, 1):
        if block is None and line.startswith('```'):
            fence_line = line
            info = line[3:].split()
            block = []
            start = number
        elif block is not None and line.startswith('```'):
            if info and info[0] == 'dyn':
                options = dict(word.split('=', 1) if '=' in word else (word, '') for word in info[1:])
                found.append({
                    'start_line': start,
                    'end_line': number,
                    'fence_line': fence_line,
                    'options': options,
                    'source': '\n'.join(block) + '\n',
                })
            block = None
        elif block is not None:
            block.append(line)
    if block is not None:
        raise ValueError(f'{path.name}: unclosed code block starting at line {start}')
    return found


def replace_book_samples(path, updated_sources):
    """Replace ```dyn block contents in path; updated_sources maps start_line -> new source."""
    if not updated_sources:
        return False
    lines = path.read_text().splitlines()
    out = []
    block, info, start = None, None, 0
    for number, line in enumerate(lines, 1):
        if block is None and line.startswith('```'):
            info = line[3:].split()
            block = []
            start = number
            out.append(line)
        elif block is not None and line.startswith('```'):
            if info and info[0] == 'dyn' and start in updated_sources:
                out.extend(updated_sources[start].rstrip('\n').splitlines())
            else:
                out.extend(block)
            out.append(line)
            block = None
        elif block is not None:
            block.append(line)
        else:
            out.append(line)
    new_text = '\n'.join(out) + '\n'
    if new_text != path.read_text():
        path.write_text(new_text)
        return True
    return False
