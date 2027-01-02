#!/usr/bin/env python3
"""Check narrow syntactic std API conventions, not semantic compliance.

Flag _into names, size/count companions of caller-storage APIs, pointer
parameters named out/output, find names returning isize, and std or vendor
imports that resolve from the project root instead of the SDK or relative to
the importing module. Comments, contract
tags, ownership, and the behavior of function bodies are not checked.
"""
from pathlib import Path
import json
import re
import sys

ROOT = Path(__file__).resolve().parents[1]


def tokens(source):
    """Yield (text, original line); discard strings and nested comments."""
    i, line = 0, 1
    while i < len(source):
        start = i
        if source.startswith('//', i):
            end = source.find('\n', i)
            i = len(source) if end < 0 else end
        elif source.startswith('/*', i):
            depth = 1
            i += 2
            while i < len(source) and depth:
                if source.startswith('/*', i):
                    depth += 1
                    i += 2
                elif source.startswith('*/', i):
                    depth -= 1
                    i += 2
                else:
                    i += 1
            line += source[start:i].count('\n')
        elif source[i] in '\"\'':
            quote = source[i]
            i += 1
            while i < len(source):
                if source[i] == '\\':
                    i += 2
                elif source[i] == quote:
                    i += 1
                    break
                else:
                    i += 1
            line += source[start:i].count('\n')
        elif source[i].isspace():
            if source[i] == '\n':
                yield '\n', line
                line += 1
            i += 1
        else:
            match = re.match(r'[A-Za-z_][A-Za-z_0-9]*', source[i:])
            i += len(match[0]) if match else 1
            yield source[start:i], line


def declarations(source):
    """Collect public names, top-level parameter tokens and return tokens."""
    stream = list(tokens(source))
    # Newlines matter only when delimiting a return type.
    def skip(i):
        while i < len(stream) and stream[i][0] == '\n':
            i += 1
        return i

    for start, (word, number) in enumerate(stream):
        if word != 'pub':
            continue
        i = skip(start + 1)
        raw = i < len(stream) and stream[i][0] == 'extern'
        if raw:
            i = skip(i + 1)
        if i >= len(stream) or stream[i][0] != 'fn':
            continue
        i = skip(i + 1)
        if i >= len(stream):
            continue
        name = stream[i][0]
        i = skip(i + 1)
        if i < len(stream) and stream[i][0] == '<':
            angle = 1
            i += 1
            while i < len(stream) and angle:
                if stream[i][0] == '<':
                    angle += 1
                elif stream[i][0] == '>':
                    angle -= 1
                i += 1
            i = skip(i)
        if i >= len(stream) or stream[i][0] != '(':
            continue
        i += 1
        depth, parameters, parameter = 1, [], []
        while i < len(stream) and depth:
            token = stream[i][0]
            i += 1
            if token == '(':
                depth += 1
            elif token == ')':
                depth -= 1
                if not depth:
                    break
            if token == ',' and depth == 1:
                parameters.append(parameter)
                parameter = []
            elif token != '\n':
                parameter.append(token)
        if depth:
            continue
        parameters.append(parameter)
        result = []
        i = skip(i)
        depth = 0
        while i < len(stream):
            token = stream[i][0]
            if depth == 0 and token in ('{', ';', '\n', 'pub', 'extern'):
                break
            if token in ('(', '['):
                depth += 1
            elif token in (')', ']'):
                depth -= 1
            if token != '\n':
                result.append(token)
            i += 1
        yield name, number, parameters, result, raw


IMPORT_PATH = re.compile(r'"([^"]*)"')


def imports(source):
    """Yield (path, line) for every module named by a use statement."""
    for number, line in enumerate(source.split('\n'), 1):
        if re.match(r'\s*use\s+(?:[A-Za-z_]\w*\s+)?"', line):
            for match in IMPORT_PATH.finditer(line.split('//', 1)[0]):
                yield match[1], number


# The naming rule: the short name is the safe form, and a riskier variant
# carries a marker. _ref returns an address into storage the container owns,
# _borrowing keeps pointers it does not own, _unchecked skips a check. A
# _borrowing or _unchecked name needs its plain form beside it in the
# module; a _ref may stand alone when no copying form makes sense, as
# map.upsert_ref.
MARKERS = ('_ref', '_borrowing', '_unchecked')
# Containers whose storage moves as they grow: an address into them goes
# stale at the next change, so every function returning one is a _ref.
GROWING = (('heap', 'container', 'array'), ('heap', 'container', 'map'), ('core', 'container', 'pqueue'),
           ('heap', 'container', 'set'))
# Every container that holds values: a read by the short name returns a
# copy, and the address form is the _ref.
HOLDING = GROWING + (('core', 'container', 'pool'), ('core', 'container', 'ring'))
READS = ('get', 'first', 'last', 'peek', 'pop', 'at')


def marked_base(name):
    for marker in MARKERS:
        at = name.find(marker)
        end = at + len(marker)
        if at > 0 and (end == len(name) or name[end] == '_'):
            return marker, name[:at] + name[end:]
    return None, None


# Explicit narrow exemption for the 6-layer SDK DAG (core -> core, std -> core|std,
# vendor -> core|std|vendor, vendor/**/raw* -> core):
# - core/fmt/fmt_checker.dyn is a compile-time checker hook (not runtime code).
# std/ has ZERO exemptions and never imports vendor/.
LAYER_ALLOWLIST = {
    ('core/fmt/fmt_checker.dyn', 'std/checker'),
}


def check_layer_dag(path, imported):
    rel = path.resolve().relative_to(ROOT).as_posix()
    if (rel, imported) in LAYER_ALLOWLIST:
        return None
    if rel.startswith('core/'):
        if imported == 'std' or imported.startswith('std/'):
            return f'layer violation: core/ must remain OS-free and cannot import "{imported}"'
        if imported == 'vendor' or imported.startswith('vendor/'):
            return f'layer violation: core/ cannot import native vendor module "{imported}"'
    elif rel.startswith('std/'):
        if imported == 'vendor' or imported.startswith('vendor/'):
            return f'layer violation: std/ must remain pure Dyn and cannot import "{imported}" (invert via a std/ seam)'
    elif rel.startswith('vendor/'):
        is_raw = path.name.startswith('raw') or 'raw' in path.relative_to(ROOT / 'vendor').parts[:-1]
        if is_raw and (imported == 'std' or imported.startswith('std/') or imported == 'vendor' or imported.startswith('vendor/')):
            return f'layer violation: vendor raw bindings may only import core/ (found "{imported}")'
    return None


def check(path):
    path = Path(path)
    problems = []
    # Copied libraries keep working only when their imports never depend on
    # the importing project's root.
    for imported, number in imports(path.read_text()):
        if not imported.startswith(('core/', 'std/', 'vendor/', './', '../')):
            problems.append((number, f'use "{imported}": resolves from the project root; use a ./ or ../ path'))
        layer_err = check_layer_dag(path, imported)
        if layer_err:
            problems.append((number, layer_err))
    if path.resolve().is_relative_to(ROOT / 'vendor'):
        return problems
    declarations_found = list(declarations(path.read_text()))
    names = {name: parameters for name, _, parameters, _, _ in declarations_found}
    module_names = set(names)
    for sibling in path.parent.glob('*.dyn'):
        if sibling != path:
            module_names.update(name for name, _, _, _, _ in declarations(sibling.read_text()))
    growing = any(path.parts[i:i + 3] == part for part in GROWING for i in range(len(path.parts) - 2))
    holding = any(path.parts[i:i + 3] == part for part in HOLDING for i in range(len(path.parts) - 2))
    # Raw extern declarations must preserve the platform/C ABI, including out
    # pointers and signed results. This does not exempt ordinary wrappers in
    # these directories, or extern declarations elsewhere in std.
    raw_directory = any(path.parts[i:i + 2] in (('std', 'os'), ('core', 'c'))
                        for i in range(len(path.parts) - 1))
    for name, number, parameters, result, raw in declarations_found:
        if raw and raw_directory:
            continue
        # The fixed C-string adapter preserves raw ABI scratch capacity and
        # recoverable validation errors (see guide/buffer-contracts.md). This
        # exempts its name only, not other wrappers or parameter heuristics.
        c_string_adapter = path.parts[-3:] == ('core', 'c', 'c.dyn') and name == 'string_into'
        if name.endswith('_into') and not c_string_adapter:
            problems.append((number, f'{name}: caller-buffer form; take the arena first, or name a caller-storage form _to'))
        for suffix in ('_size', '_count'):
            base = name[:-len(suffix)]
            if name.endswith(suffix) and base in names:
                if any(p[:2] in (['destination', ':'], ['storage', ':']) for p in names[base]):
                    problems.append((number, f'{name}: size companion of {base}; size the output inside it'))
        if any(p[:3] in (['output', ':', '*'], ['out', ':', '*']) for p in parameters):
            problems.append((number, f'{name}: out parameter; return the value, as T!E when it can fail'))
        marker, base = marked_base(name)
        if marker and marker != '_ref' and base not in module_names:
            problems.append((number, f'{name}: the {marker[1:]} form needs its plain form {base} in the module; the short name is the safe one'))
        if 'unsafe' in name.split('_'):
            problems.append((number, f'{name}: name the risk instead: _ref, _borrowing or _unchecked'))
        if growing and result[:1] == ['*'] and marker != '_ref':
            problems.append((number, f'{name}: returns an address into storage that moves as it grows; name it with _ref'))
        elif holding and name in READS and result[:1] == ['*']:
            problems.append((number, f'{name}: the short read returns a copy; name the address form {name}_ref'))
        if name.startswith('find') and result == ['isize']:
            problems.append((number, f'{name}: returns isize; return usize and the length on a miss'))
    return problems


def check_vendor_manifest():
    manifest_path = ROOT / 'vendor' / 'manifest.json'
    if not manifest_path.exists():
        return ['vendor/manifest.json: missing vendor catalog manifest']
    data = json.loads(manifest_path.read_text())
    families = data.get('families', {})
    on_disk = sorted({
        p.relative_to(ROOT / 'vendor').parts[0]
        for p in (ROOT / 'vendor').rglob('*.dyn')
        if len(p.relative_to(ROOT / 'vendor').parts) >= 2
    })
    errors = []
    for fam in on_disk:
        if fam not in families:
            errors.append(f'vendor/manifest.json: missing family "{fam}"')
    for fam in sorted(families):
        if fam not in on_disk:
            errors.append(f'vendor/manifest.json: stale family "{fam}" has no .dyn modules')
    return errors


def main():
    failures = 0
    for path in sorted(path for library in ('core', 'std', 'vendor') for path in (ROOT / library).rglob('*.dyn')):
        for number, message in check(path):
            print(f'{path.relative_to(ROOT)}:{number}: {message}')
            failures += 1
    for message in check_vendor_manifest():
        print(message)
        failures += 1
    if failures:
        return 1
    print('PASS std lint: no matches for the checked syntactic API heuristics')
    return 0


if __name__ == '__main__':
    sys.exit(main())
