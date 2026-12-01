#!/usr/bin/env python3
"""A module whose files are all for other targets: the build error names the
module, the targets it serves and the build's target, once; dyn docs and the
language server's hover show the targets."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))


def run(*args, check=True, **kwargs):
    result = subprocess.run([str(a) for a in args], capture_output=True, text=True, env=ENV, timeout=120, **kwargs)
    if check and result.returncode:
        raise SystemExit(f'{args} failed:\n{result.stdout}{result.stderr}')
    return result


def lsp(root, path, text, line, character):
    messages = [
        {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize', 'params': {'rootUri': root.as_uri(), 'capabilities': {}}},
        {'jsonrpc': '2.0', 'method': 'initialized', 'params': {}},
        {'jsonrpc': '2.0', 'method': 'textDocument/didOpen', 'params': {'textDocument': {
            'uri': path.as_uri(), 'languageId': 'dyn', 'version': 1, 'text': text}}},
        {'jsonrpc': '2.0', 'id': 2, 'method': 'textDocument/hover', 'params': {
            'textDocument': {'uri': path.as_uri()}, 'position': {'line': line, 'character': character}}},
        {'jsonrpc': '2.0', 'id': 999, 'method': 'shutdown', 'params': None},
        {'jsonrpc': '2.0', 'method': 'exit', 'params': None}]
    wire = b''
    for message in messages:
        body = json.dumps(message).encode()
        wire += b'Content-Length: %d\r\n\r\n' % len(body) + body
    output = subprocess.run([DYN, 'lsp'], input=wire, capture_output=True, env=ENV, timeout=60).stdout
    while output:
        header, output = output.split(b'\r\n\r\n', 1)
        size = int(header.split(b':', 1)[1])
        response = json.loads(output[:size])
        output = output[size:]
        if response.get('id') == 2:
            return json.dumps(response['result'])
    raise SystemExit('no hover response')


with tempfile.TemporaryDirectory(prefix='dyn-target-modules-') as directory:
    work = Path(directory)
    main = work / 'main.dyn'
    source = 'use "core/arch/x86_64"\n\nfn main() {\n  x86_64.hlt()\n  x86_64.cli()\n}\n'
    main.write_text(source)
    built = run(DYN, 'build', work, '--target', 'riscv64-none', '--quiet', '--no-cache', '--output', work / 'out', check=False)
    expected = 'core/arch/x86_64 is for x86_64-none; this build targets riscv64-none'
    assert built.returncode and built.stdout.count(expected) + built.stderr.count(expected) == 1, built
    stack = work / 'stack'
    stack.mkdir()
    (stack / 'main.dyn').write_text('use "core/embedded/stack"\n\nfn main() {\n  _ = stack.bottom()\n}\n')
    built = run(DYN, 'build', stack, '--target', 'x86_64-linux', '--quiet', '--no-cache', '--output', work / 'out', check=False)
    assert built.returncode and 'core/embedded/stack is for x86_64-none, aarch64-none, riscv64-none, riscv32-none' in built.stdout + built.stderr, built
    assert 'this build targets x86_64-linux' in built.stdout + built.stderr, built
    docs = run(DYN, 'docs', 'core/arch/x86_64').stdout
    assert docs.startswith('# x86_64\n\nTargets: x86_64-none\n'), docs[:200]
    assert 'Targets:' not in run(DYN, 'docs', 'core/bytes').stdout
    described = json.loads(run(DYN, 'docs', '--json', 'core/arch/x86_64').stdout)
    assert described['targets'] == 'x86_64-none', described.get('targets')
    assert 'targets' not in json.loads(run(DYN, 'docs', '--json', 'core/bytes').stdout)
    hover = lsp(work, main, source, 3, 10)
    assert 'targets: x86_64-none' in hover, hover
    # Members only a module's files for other targets declare: heap/io's
    # print functions (streams: yes) in the browser, std/process's spawn
    # (processes: yes) on iOS. One error per module names the member, the
    # targets and the build's target, not "no pub member".
    for name, text, target, expected in (
            ('browser', 'use "std/console"\n\nexport fn go "go"() {\n  console.println("x")\n  console.eprintln("y")\n}\n',
             'wasm32-browser', "std/console is for wasm32-wasi, x86_64-linux, "),
            ('ios', 'use process "std/process"\n\nfn main() {\n  program := process.start()\n'
             '  argv: [1][]const u8 = ["true"]\n'
             '  c := process.spawn(program.arena, "true", argv[..], process.Options{}) catch { return }\n'
             '  process.close(c)\n}\n', 'aarch64-ios', "'process.spawn' is for x86_64-linux, ")):
        (work / name).mkdir()
        (work / name / 'main.dyn').write_text(text)
        built = run(DYN, 'build', work / name, '--target', target, '--quiet', '--no-cache', '--output', work / 'out',
                    check=False)
        output = built.stdout + built.stderr
        assert built.returncode and output.count(' error: ') == 1 and expected in output, output
        assert f'this build targets {target}' in output and 'no pub member' not in output, output
print('PASS target-only modules: one error naming the targets, dyn docs and hover list them; members of other '
      'targets\' files')
