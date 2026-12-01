#!/usr/bin/env python3
"""Script mode: `dyn run file.dyn` and `#!/usr/bin/env dyn` keep the program
in the cache with a stamp of every file the build read, run it again
without loading a source while nothing changed, and rebuild when the
script, an imported module, a module directory, a #load file or the
options change. Arguments and the exit status pass through, and the run
prints only what the program prints."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
DYN = Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve()

SCRIPT = '''#!/usr/bin/env dyn
use "std/console"
use process "std/process"
use greet "./lib"

fn main() i32 {
  program := process.start()
  for argument, i in program.args {
    if i > 0 {
      console.println("arg {}", argument)
    }
  }
  console.println(greet.message())
  if program.args.len > 1 && program.args[1][0] == 'x' {
    return 7
  }
  return 0
}
'''
LIB = '''pub fn message() []const u8 {
  return "one"
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-script-') as temporary:
        work = Path(temporary)
        cache = work / 'cache'
        bin_directory = work / 'bin'
        bin_directory.mkdir()
        (bin_directory / 'dyn').symlink_to(DYN)
        env = dict(os.environ, DYN_CACHE_DIR=str(cache), PATH=f'{bin_directory}:{os.environ["PATH"]}',
                   DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
        script = work / 'tool.dyn'
        script.write_text(SCRIPT)
        (work / 'lib').mkdir()
        (work / 'lib' / 'lib.dyn').write_text(LIB)

        def run(*arguments, cwd=work, check_status=0):
            result = subprocess.run([str(DYN), *arguments], cwd=cwd, env=env, capture_output=True, text=True,
                                    timeout=120)
            assert result.returncode == check_status, (arguments, result.returncode, result.stdout, result.stderr)
            return result

        def programs():
            return sorted(cache.glob('run/*/program'))

        def stamp_time():
            stamps = sorted(cache.glob('run/*/stamp'))
            assert len(stamps) == 1, stamps
            return stamps[0].stat().st_mtime_ns

        # Cold, then warm: the same program, no rebuild, and nothing but the
        # program's output.
        first = run('run', 'tool.dyn')
        assert first.stdout == 'one\n' and first.stderr == '', (first.stdout, first.stderr)
        built = stamp_time()
        again = run('run', 'tool.dyn')
        assert again.stdout == 'one\n' and stamp_time() == built, 'warm run rebuilt'
        # Arguments: options before the script, words after it; `--` too.
        result = run('run', '--release', 'tool.dyn', 'a', '--b')
        assert result.stdout == 'arg a\narg --b\none\n', result.stdout
        result = run('run', 'tool.dyn', '--release', 'c')
        assert result.stdout == 'arg c\none\n', result.stdout
        result = run('run', '--', 'tool.dyn', '--verbose')
        assert result.stdout == 'arg --verbose\none\n', result.stdout
        # The script form, and a #! line, with the exit status passed on.
        result = run('tool.dyn', 'x', check_status=7)
        assert result.stdout == 'arg x\none\n', result.stdout
        script.chmod(0o755)
        result = subprocess.run(['./tool.dyn', 'hi'], cwd=work, env=env, capture_output=True, text=True, timeout=120)
        assert result.returncode == 0 and result.stdout == 'arg hi\none\n', (result.stdout, result.stderr)
        # From another directory, through another spelling of the path.
        (work / 'elsewhere').mkdir()
        result = run('run', '../tool.dyn', cwd=work / 'elsewhere')
        assert result.stdout == 'one\n', result.stdout
        debug_programs = len(programs())

        # An edit to the script rebuilds.
        script.write_text(SCRIPT.replace('greet.message()', '"edited"'))
        assert run('run', 'tool.dyn').stdout == 'edited\n'
        script.write_text(SCRIPT)
        assert run('run', 'tool.dyn').stdout == 'one\n'
        # An edit to an imported module rebuilds.
        (work / 'lib' / 'lib.dyn').write_text(LIB.replace('"one"', '"two"'))
        assert run('run', 'tool.dyn').stdout == 'two\n'
        # A new file in an imported module's directory rebuilds.
        (work / 'lib' / 'extra.dyn').write_text('pub fn other() i32 {\n  return 1\n}\n')
        assert run('run', 'tool.dyn').stdout == 'two\n'
        (work / 'lib' / 'extra.dyn').write_text('pub fn message() []const u8 {\n  return "clash"\n}\n')
        clash = run('run', 'tool.dyn', check_status=1)
        assert 'message' in clash.stderr, clash.stderr
        (work / 'lib' / 'extra.dyn').unlink()
        assert run('run', 'tool.dyn').stdout == 'two\n'
        # Same size, same modification time, other bytes: within two seconds
        # of the stamp the contents are compared.
        lib = work / 'lib' / 'lib.dyn'
        before = lib.stat()
        lib.write_text(LIB.replace('"one"', '"six"'))
        os.utime(lib, ns=(before.st_atime_ns, before.st_mtime_ns))
        assert run('run', 'tool.dyn').stdout == 'six\n'
        # A file the program embeds with #load.
        (work / 'lib' / 'lib.dyn').write_text(
            'pub fn message() []const u8 {\n  return #load("message.txt")\n}\n')
        (work / 'lib' / 'message.txt').write_text('loaded')
        assert run('run', 'tool.dyn').stdout == 'loaded\n'
        time.sleep(0.01)
        (work / 'lib' / 'message.txt').write_text('reloaded')
        assert run('run', 'tool.dyn').stdout == 'reloaded\n'
        # A failed build runs nothing and keeps no program.
        count = len(programs())
        script.write_text(SCRIPT.replace('fn main() i32 {', 'fn main() i32 {\n  broken('))
        failed = run('run', 'tool.dyn', check_status=1)
        assert failed.stdout == '' and len(programs()) == count
        script.write_text(SCRIPT)
        # Options are part of the key: release and debug programs coexist.
        assert debug_programs >= 2, programs()
        # --no-cache never writes the cache.
        shutil.rmtree(cache)
        assert run('run', 'tool.dyn', '--no-cache').stdout == 'reloaded\n'
        assert not list(cache.glob('run/*')), list(cache.glob('run/*'))

        # Start-up, cold and warm, for the report.
        timings = {}
        for name in ('cold', 'warm'):
            if name == 'cold':
                shutil.rmtree(cache, ignore_errors=True)
            started = time.perf_counter()
            run('run', 'tool.dyn')
            timings[name] = (time.perf_counter() - started) * 1000
        print(f"PASS script mode: cold {timings['cold']:.1f} ms, warm {timings['warm']:.1f} ms; edits, module "
              'files, #load files and options rebuild; arguments, exit status and #! pass through')


main()
