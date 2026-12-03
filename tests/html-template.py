#!/usr/bin/env python3
"""heap/html's print and template/render against a Python model of the
template rules: {} takes the next value (escaped text, numbers, Trusted as
is), {{ and }} write one brace, a lone brace stays, a missing value writes
{!missing} and each extra value {!extra: value} at the end. Random templates with braces at every
position of the eight-byte scan, long literal runs, and the piece limit
(debug and release)."""
import os
from pathlib import Path
import random
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))
random.seed(0x7b7d)
ENTITIES = {'&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;'}


def escape(text):
    return ''.join(ENTITIES.get(c, c) for c in text)


def render(template, values):
    out = []
    at = 0
    used = 0
    while at < len(template):
        c = template[at]
        following = template[at + 1] if at + 1 < len(template) else ''
        if c == '{' and following == '}':
            out.append(values[used] if used < len(values) else '{!missing}')
            used += 1
            at += 2
        elif c in '{}':
            out.append(c)
            at += 2 if following == c else 1
        else:
            out.append(c)
            at += 1
    for value in values[used:]:
        out.append(' {!extra: ' + value + '}')
    return ''.join(out)


def literal(text):
    return '"' + ''.join('\\x%02x' % b for b in text.encode()) + '"'


pieces = ['{}', '{{', '}}', '{', '}', 'y', 'abc', '<p class="x">', 'é', ' ', 'ordinary literal text ' * 3]
cases = []
for n in range(300):
    template = ''.join(random.choice(pieces) for _ in range(random.randrange(0, 12)))
    if template.count('{}') + template.count('{{') + template.count('}}') + 2 > 30:
        continue
    cases.append(template)
for k in range(20):
    cases.append('x' * k + '{}' + 'y' * (19 - k) + '}}' + 'z' * k)

lines = ['use "core/html"', 'use "std/console"', '', 'fn show(template: []const u8) {', '  storage: [4096]u8',
         '  page := html.writer(storage[..])', '  html.print(&page, template, "a&b", 42, html.trusted("<i>"), true)',
         '  console.println("{}", html.output(&page).bytes)', '  page = html.writer(storage[..])',
         '  read := html.template(template)', '  html.render(&page, &read, "a&b", 42, html.trusted("<i>"), true)',
         '  console.println("{}", html.output(&page).bytes)', '}', '', 'fn main() {']
expected = []
values = [escape('a&b'), '42', '<i>', 'true']
for template in cases:
    lines.append(f'  show({literal(template)})')
    expected += [render(template, values)] * 2
lines.append('}')

with tempfile.TemporaryDirectory(prefix='dyn-html-template-') as directory:
    work = Path(directory)
    (work / 'main.dyn').write_text('\n'.join(lines) + '\n')
    for mode in ('--debug', '--release'):
        program = work / f'program{mode}'
        subprocess.run([DYN, 'build', str(work), mode, '--quiet', '--no-cache', '--output', str(program)], check=True,
                       timeout=300, env=ENV)
        got = subprocess.run([str(program)], capture_output=True, text=True, check=True, timeout=60).stdout.split('\n')
        for n, want in enumerate(expected):
            assert got[n] == want, f'{mode}: template {cases[n // 2]!r} ({"render" if n % 2 else "print"}): got {got[n]!r}, want {want!r}'
    # The piece limit is a panic at template(), named in the message.
    (work / 'main.dyn').write_text('use "core/html"\n\nfn main() {\n  _ = html.template("' + '{}' * 33 + '")\n}\n')
    subprocess.run([DYN, 'build', str(work), '--quiet', '--no-cache', '--output', str(work / 'limit')], check=True,
                   timeout=300, env=ENV)
    result = subprocess.run([str(work / 'limit')], capture_output=True, text=True, timeout=60)
    assert result.returncode != 0 and 'TemplatePieces' in result.stderr, result.stderr
print(f'PASS html templates: print and template/render match the template rules for {len(cases)} templates '
      '(debug/release); the piece limit panics')
