#!/usr/bin/env python3
"""dyn check type-checks a module's *_test.dyn files, as dyn vet, fix and
test do, so a test that no longer compiles fails check too. A mismatch
between two types that print alike, such as thread.Thread and posix.Thread,
names the module that declares each."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn')).resolve())
env = dict(os.environ, DYN_SDK=str(ROOT))


def check(project):
    return subprocess.run([DYN, 'check', str(project)], capture_output=True, text=True, env=env, timeout=300)


with tempfile.TemporaryDirectory(prefix='dyn-check-test-files-') as temporary:
    project = Path(temporary) / 'tests'
    project.mkdir()
    (project / 'main.dyn').write_text('use "std/console"\n\nfn main() {\n  console.println("{}", answer())\n}\n')
    (project / 'answer.dyn').write_text('fn answer() i32 {\n  return 42\n}\n')
    (project / 'answer_test.dyn').write_text(
        'use "std/testing"\n\nfn test_answer() {\n  wrong: bool = answer()\n  testing.expect(wrong, "answer")\n}\n')
    result = check(project)
    output = result.stdout + result.stderr
    assert result.returncode != 0 and 'answer_test.dyn:4:3: error:' in output, result
    (project / 'answer_test.dyn').write_text(
        'use "std/testing"\n\nfn test_answer() {\n  testing.expect(answer() == 42, "answer")\n}\n')
    result = check(project)
    assert result.returncode == 0, result

    project = Path(temporary) / 'threads'
    project.mkdir()
    (project / 'main.dyn').write_text('''use "heap/mem"
use "std/thread"
use "std/thread/posix"

fn work(context: *i32) {
  context.* += 1
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  counter: i32 = 0
  t := posix.spawn(arena, work, &counter, thread.SpawnOptions{}) catch { return }
  thread.join(t) catch {}
}
''')
    result = check(project)
    assert ('expected *Thread from std/thread, found *Thread from std/thread/posix'
            in result.stdout + result.stderr), result
print('PASS dyn check: *_test.dyn files are checked; same-named types name their modules')
