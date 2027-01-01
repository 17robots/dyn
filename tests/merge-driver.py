#!/usr/bin/env python3
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent.parent
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = str(Path(os.environ.get('DYN', BUILD / 'dyn-release')).resolve())

def run_merge(tmp: Path, base_src: str, ours_src: str, theirs_src: str, extra=()):
    b = tmp / 'base.dyn'
    o = tmp / 'ours.dyn'
    t = tmp / 'theirs.dyn'
    out = tmp / 'out.dyn'
    b.write_text(base_src)
    o.write_text(ours_src)
    t.write_text(theirs_src)
    res = subprocess.run([DYN, 'merge-driver', str(b), str(o), str(t), '-o', str(out), *extra],
                         cwd=ROOT, capture_output=True, text=True, timeout=30)
    return res, out.read_text() if out.exists() else ''

with tempfile.TemporaryDirectory(prefix='dyn-merge-driver-') as td:
    tmp = Path(td)

    # 1. Disjoint `use` imports + disjoint appended functions merge cleanly without conflict.
    base_src = (
        'use "core/math"\n\n'
        'fn shared(x: i64) i64 {\n'
        '  return x + 1\n'
        '}\n'
    )
    ours_src = (
        'use "core/math"\n'
        'use "std/console"\n\n'
        'fn shared(x: i64) i64 {\n'
        '  return x + 1\n'
        '}\n\n'
        '// Added by agent A\n'
        'fn from_a(x: i64) i64 {\n'
        '  return shared(x) * 2\n'
        '}\n'
    )
    theirs_src = (
        'use "core/math"\n'
        'use "core/str"\n\n'
        'fn shared(x: i64) i64 {\n'
        '  return x + 1\n'
        '}\n\n'
        '// Added by agent B\n'
        'fn from_b(x: i64) i64 {\n'
        '  return shared(x) + 10\n'
        '}\n'
    )
    res, merged = run_merge(tmp, base_src, ours_src, theirs_src)
    assert res.returncode == 0, f'expected clean merge, got {res.returncode}: {res.stderr}\n{merged}'
    assert 'use "core/math"' in merged
    assert 'use "core/str"' in merged
    assert 'use "std/console"' in merged
    assert 'fn from_a(' in merged and '// Added by agent A' in merged
    assert 'fn from_b(' in merged and '// Added by agent B' in merged
    assert '<<<<<<<' not in merged
    # Verify merged output is canonically formatted.
    fmt_chk = subprocess.run([DYN, 'fmt', '--check', str(tmp / 'out.dyn')],
                             cwd=ROOT, capture_output=True, text=True, timeout=30)
    assert fmt_chk.returncode == 0, f'merged output not formatted:\n{merged}\n{fmt_chk.stderr}'

    # 2. Disjoint edits to two existing functions + deletion of an untouched function.
    base2 = (
        'fn alpha() i64 {\n  return 1\n}\n\n'
        'fn beta() i64 {\n  return 2\n}\n\n'
        'fn obsolete() i64 {\n  return 0\n}\n'
    )
    ours2 = (
        'fn alpha() i64 {\n  return 100\n}\n\n'
        'fn beta() i64 {\n  return 2\n}\n\n'
        'fn obsolete() i64 {\n  return 0\n}\n'
    )
    theirs2 = (
        'fn alpha() i64 {\n  return 1\n}\n\n'
        'fn beta() i64 {\n  return 200\n}\n'
    )
    res2, merged2 = run_merge(tmp, base2, ours2, theirs2)
    assert res2.returncode == 0, f'expected clean merge, got {res2.returncode}\n{merged2}'
    assert 'return 100' in merged2
    assert 'return 200' in merged2
    assert 'obsolete' not in merged2

    # 3. Identical edits by both sides merge cleanly.
    res3, merged3 = run_merge(tmp, base2, ours2, ours2)
    assert res3.returncode == 0, res3.stderr
    assert 'return 100' in merged3

    # 4. Conflict on one function while disjoint edits in the same file still merge cleanly.
    ours4 = (
        'fn alpha() i64 {\n  return 11\n}\n\n'
        'fn beta() i64 {\n  return 2\n}\n\n'
        'fn only_ours() i64 {\n  return 7\n}\n'
    )
    theirs4 = (
        'fn alpha() i64 {\n  return 22\n}\n\n'
        'fn beta() i64 {\n  return 99\n}\n\n'
        'fn only_theirs() i64 {\n  return 8\n}\n'
    )
    res4, merged4 = run_merge(tmp, base2, ours4, theirs4,
                              extra=('--label-ours', 'agent-a', '--label-theirs', 'agent-b'))
    assert res4.returncode == 1, f'expected conflict exit 1, got {res4.returncode}\n{merged4}'
    assert '<<<<<<< agent-a\n' in merged4
    assert 'return 11' in merged4
    assert 'return 22' in merged4
    assert '>>>>>>> agent-b\n' in merged4
    # Non-conflicting declarations still merged cleanly outside conflict markers.
    assert 'return 99' in merged4
    assert 'fn only_ours()' in merged4
    assert 'fn only_theirs()' in merged4

    # 5. In-place overwrite of <ours> when -o is omitted (Git %O %A %B convention).
    b5, o5, t5 = tmp / 'ip_b.dyn', tmp / 'ip_o.dyn', tmp / 'ip_t.dyn'
    b5.write_text('fn a() i64 {\n  return 1\n}\n')
    o5.write_text('fn a() i64 {\n  return 1\n}\n\nfn b() i64 {\n  return 2\n}\n')
    t5.write_text('fn a() i64 {\n  return 1\n}\n\nfn c() i64 {\n  return 3\n}\n')
    res5 = subprocess.run([DYN, 'merge-driver', str(b5), str(o5), str(t5)],
                          cwd=ROOT, capture_output=True, text=True, timeout=30)
    assert res5.returncode == 0, res5.stderr
    ip_merged = o5.read_text()
    assert 'fn b()' in ip_merged and 'fn c()' in ip_merged

    # 6. End-to-end `git merge` using .gitattributes + merge.dyn.driver.
    if shutil.which('git'):
        repo = tmp / 'git_repo'
        repo.mkdir()
        git_env = dict(os.environ, GIT_AUTHOR_NAME='Test', GIT_AUTHOR_EMAIL='t@example.com',
                       GIT_COMMITTER_NAME='Test', GIT_COMMITTER_EMAIL='t@example.com')
        def git(*args, check=True):
            return subprocess.run(['git', *args], cwd=repo, env=git_env,
                                  capture_output=True, text=True, check=check, timeout=30)
        git('init', '-b', 'main')
        git('config', 'merge.dyn.name', 'Dyn AST merge driver')
        git('config', 'merge.dyn.driver', f'"{DYN}" merge-driver %O %A %B')
        (repo / '.gitattributes').write_text('*.dyn merge=dyn\n')
        (repo / 'main.dyn').write_text(
            'use "core/math"\n\n'
            'fn main() {\n'
            '  _ = 1\n'
            '}\n'
        )
        git('add', '.')
        git('commit', '-m', 'base')
        git('checkout', '-b', 'agent-a')
        (repo / 'main.dyn').write_text(
            'use "core/math"\n'
            'use "std/console"\n\n'
            'fn main() {\n'
            '  _ = from_a()\n'
            '}\n\n'
            'fn from_a() i64 {\n'
            '  return 1\n'
            '}\n'
        )
        git('commit', '-am', 'agent a')
        git('checkout', 'main')
        git('checkout', '-b', 'agent-b')
        (repo / 'main.dyn').write_text(
            'use "core/math"\n'
            'use "core/strings"\n\n'
            'fn main() {\n'
            '  _ = 1\n'
            '}\n\n'
            'fn from_b() i64 {\n'
            '  return 2\n'
            '}\n'
        )
        git('commit', '-am', 'agent b')
        # Normal git text merge would conflict on both the imports AND the end of file!
        m = git('merge', '--no-edit', 'agent-a')
        assert m.returncode == 0, m.stderr
        final_main = (repo / 'main.dyn').read_text()
        assert 'use "core/strings"' in final_main and 'use "std/console"' in final_main
        assert 'fn from_a()' in final_main and 'fn from_b()' in final_main
        assert '_ = from_a()' in final_main
        subprocess.run([DYN, 'check', str(repo)], cwd=ROOT, check=True, timeout=60)

print('merge-driver OK')
