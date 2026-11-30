#!/usr/bin/env python3
"""vendor/ggml: CPU inference from a GGUF model through ggml.

The test writes a tiny GGUF v3 model (tests/ggml-inference/write_model.py:
a 4-8-3 perceptron, f32 weights, a name and an input count), loads it with
vendor/ggml, runs one input through relu and softmax on ggml's CPU graph,
debug and release, and compares the three probabilities with the same
network computed in Python. It also checks the binding's failures: a
missing file, tensor and key.

ggml is an optional provider (providers.json pins it; `just vendor-libs`
with VENDOR_PACKAGES=ggml builds it into build/vendor-deps/install). Without
it the program is type-checked and the run is skipped, visibly;
--require fails instead."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'
PROGRAM = ROOT / 'tests/ggml-inference'
PREFIX = Path(os.environ.get('DYN_VENDOR_PREFIX', BUILD / 'vendor-deps/install'))
LIBRARY = PREFIX / 'lib'
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
for key in ('DYN_LIBRARY_PATH', 'LD_LIBRARY_PATH'):
    ENV[key] = str(LIBRARY) + (os.pathsep + ENV[key] if ENV.get(key) else '')
sys.path.insert(0, str(PROGRAM))
import write_model  # noqa: E402

failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


def run(*command, check=True):
    result = subprocess.run([str(c) for c in command], env=ENV, capture_output=True, text=True, timeout=120)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}{result.stderr}')
    return result


present = (LIBRARY / 'libggml.so').exists() and (LIBRARY / 'libggml-cpu.so').exists()
if not present:
    run(DYN, 'check', PROGRAM)
    if '--require' in sys.argv:
        sys.exit(f'FAIL ggml: no provider in {LIBRARY} (VENDOR_PACKAGES=ggml just vendor-libs)')
    print(f'PASS ggml: type-checked; SKIP inference, no libggml in {LIBRARY} (VENDOR_PACKAGES=ggml just vendor-libs)')
    sys.exit(0)
with tempfile.TemporaryDirectory(prefix='dyn-ggml-') as directory:
    work = Path(directory)
    model = work / 'tiny.gguf'
    write_model.write(model)
    expected = write_model.expected()
    for mode in ([], ['--release']):
        program = work / f'inference{len(mode)}'
        run(DYN, 'build', PROGRAM, '--output', program, *mode)
        lines = run(program, model).stdout.splitlines()
        expect(lines[0] == 'model dyn-tiny-mlp with 4 tensors, 4 inputs', f'{mode}: {lines[:1]}')
        got = [float(line.split()[1]) for line in lines[1:4]]
        expect(len(got) == 3 and all(abs(a - b) < 1e-5 for a, b in zip(got, expected)) and abs(sum(got) - 1) < 1e-5,
               f'{mode}: probabilities {got}, expected {expected}')
        missing = run(program, work / 'missing.gguf').stdout
        expect(missing == 'load failed: not found\n', f'{mode}: missing file {missing!r}')
        checks = run(program, model, '--errors').stdout
        expect(checks == 'missing tensor: not found\nmissing key: not found\nwrong type: invalid input\n',
               f'{mode}: failures {checks!r}')

if failures:
    sys.exit(1)
print('PASS ggml: tiny GGUF model loaded, CPU inference matches Python (debug/release), failures reported')
