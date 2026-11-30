#!/usr/bin/env python3
"""Browser apps: `dyn build app --target wasm32-browser` without --shared.

1. The build writes APP.wasm, APP.js and index.html (the module's own page
   when it has one, else a generated one); debug and release.
2. The glue holds exactly the browser_ imports the module has: every env
   import of the .wasm has its block and no other block is there; extern
   fns a program never calls are not imported; `node --check` accepts it.
3. tests/wasm-browser-app runs under node with a small fake DOM: console,
   DOM elements and attributes, click events through the listener table
   with their context word, an interval timer, fetch and canvas 2D with
   pixels from Dyn memory.
4. In a headless Firefox when installed (DYN_TEST_FIREFOX names another
   binary), served from loopback: the page's own check clicks twice and
   reads the canvas back with getImageData.
5. A browser app needs main; --shared still builds a module with no glue."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import http.server
import functools
import json

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
APP = ROOT / 'tests/wasm-browser-app'
FIREFOX = os.environ.get('DYN_TEST_FIREFOX') or shutil.which('firefox')
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


def run(*command, check=True, timeout=120):
    result = subprocess.run([str(c) for c in command], env=ENV, capture_output=True, text=True, timeout=timeout)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}{result.stderr}')
    return result


HARNESS = r'''
import { readFileSync } from 'node:fs';
import { pathToFileURL } from 'node:url';
const log = [];
console.log = (line) => log.push(String(line));
class Element {
  constructor(tag) { this.tagName = tag.toUpperCase(); this.children = []; this.attributes = {}; this.textContent = '';
    this.listeners = {}; }
  appendChild(child) { this.children.push(child); child.parent = this; }
  remove() { if (this.parent) this.parent.children = this.parent.children.filter((c) => c !== this); }
  setAttribute(name, value) { this.attributes[name] = value; if (name === 'width' || name === 'height') this[name] = Number(value); }
  addEventListener(name, f) { (this.listeners[name] ??= []).push(f); }
  dispatch(name, event) { for (const f of this.listeners[name] ?? []) f({ type: name, target: this, preventDefault() {}, ...event }); }
  getContext() {
    const calls = []; this.calls = calls;
    return new Proxy({}, { get: (t, k) => (...a) => calls.push([k, ...a]), set: (t, k, v) => { calls.push([k, v]); return true; } });
  }
}
globalThis.ImageData = class { constructor(data, w, h) { this.data = data; this.width = w; this.height = h; } };
globalThis.document = { body: new Element('body'), createElement: (t) => new Element(t), getElementById: () => null };
globalThis.fetch = async (url) => new Response(url === 'data.txt' ? 'payload' : 'missing', { status: url === 'data.txt' ? 200 : 404 });
const { start } = await import(pathToFileURL(process.argv[2]).href);
await start({ wasm: readFileSync(process.argv[3]) });
const [label, button, canvas] = document.body.children;
button.dispatch('click', { clientX: 12 });
button.dispatch('click', { clientX: 30 });
await new Promise((r) => setTimeout(r, 200));
const image = canvas.calls.find((c) => c[0] === 'putImageData');
process.stdout.write(JSON.stringify({ log, label: label.textContent, id: label.attributes.id,
  canvas: canvas.calls.map((c) => c[0]), fill: canvas.calls.find((c) => c[0] === 'fillStyle')[1],
  pixels: [...image[1].data], at: [image[2], image[3]] }));
process.exit(0);
'''


def imports(wasm):
    script = ("const m=new WebAssembly.Module(require('fs').readFileSync(process.argv[1]));"
              "console.log(WebAssembly.Module.imports(m).filter(x=>x.module==='env').map(x=>x.name).join(' '))")
    return set(run('node', '-e', script, wasm).stdout.split())


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *args):
        pass


def firefox(directory):
    """The page's DYN-RESULT line in a headless Firefox, or None."""
    handler = functools.partial(Quiet, directory=str(directory))
    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    profile = Path(tempfile.mkdtemp(prefix='dyn-firefox-'))
    (profile / 'user.js').write_text('user_pref("devtools.console.stdout.content", true);\n'
                                     'user_pref("browser.shell.checkDefaultBrowser", false);\n'
                                     'user_pref("datareporting.policy.dataSubmissionEnabled", false);\n'
                                     'user_pref("toolkit.telemetry.reportingpolicy.firstRun", false);\n')
    output = profile / 'out.txt'
    url = f'http://127.0.0.1:{server.server_address[1]}/index.html'
    environment = dict(ENV, MOZ_HEADLESS='1')
    environment.pop('DISPLAY', None)
    environment.pop('WAYLAND_DISPLAY', None)
    with open(output, 'w') as sink:
        process = subprocess.Popen([FIREFOX, '--headless', '--no-remote', '--profile', str(profile), url],
                                   stdout=sink, stderr=subprocess.STDOUT, env=environment)
    found = None
    try:
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline and found is None:
            for line in output.read_text(errors='replace').splitlines():
                if 'DYN-RESULT ' in line:
                    found = line[line.index('DYN-RESULT ') + 11:].rstrip('"')
            time.sleep(0.2)
    finally:
        process.terminate()
        try:
            process.wait(10)
        except subprocess.TimeoutExpired:
            process.kill()
        server.shutdown()
        shutil.rmtree(profile, ignore_errors=True)
    return found


with tempfile.TemporaryDirectory(prefix='dyn-browser-app-') as directory:
    work = Path(directory)
    (work / 'harness.mjs').write_text(HARNESS)
    for mode in ([], ['--release']):
        label = 'release' if mode else 'debug'
        out = work / label
        out.mkdir()
        run(DYN, 'build', APP, '--target', 'wasm32-browser', '--output', out / 'app.wasm', *mode)
        js, page = out / 'app.js', out / 'index.html'
        expect(js.is_file() and page.is_file(), f'{label}: app.js and index.html written')
        expect(page.read_text() == (APP / 'index.html').read_text(), f'{label}: the module\'s own index.html')
        run('node', '--check', js)
        glue = js.read_text()
        blocks = {line.split('(')[0].strip() for line in glue.splitlines() if line.startswith('  browser_')}
        used = imports(out / 'app.wasm')
        expect(blocks == used, f'{label}: glue blocks {sorted(blocks ^ used)} differ from the imports')
        expect('browser_canvas_arc' not in used and 'browser_dom_by_id' not in used,
               f'{label}: uncalled extern fns are not imported: {sorted(used)}')
        expect(len(glue) < 8192, f'{label}: glue is {len(glue)} bytes')
        result = run('node', work / 'harness.mjs', js, out / 'app.wasm')
        state = json.loads(result.stdout)
        expect(state['log'] == ['hello from dyn', 'clicked 1 x=12 context=7', 'clicked 2 x=30 context=7',
                                'fetch status 200 size 7 body payload', 'ticks 3'], f'{label}: log {state["log"]}')
        expect(state['label'] == 'clicked 2 x=30 context=7' and state['id'] == 'label', f'{label}: label {state}')
        expect(state['canvas'] == ['fillStyle', 'fillRect', 'putImageData'] and state['fill'] == '#ff0000',
               f'{label}: canvas {state["canvas"]}')
        expect(state['pixels'] == [0, 255, 0, 255] * 4 and state['at'] == [2, 0], f'{label}: pixels {state["pixels"]}')
        if FIREFOX:
            (out / 'data.txt').write_text('payload')
            line = firefox(out)
            expect(line == 'clicked 2 x=0 context=7 255,0,0,255,255,0,0,255,0,255,0,255,0,255,0,255',
                   f'{label}: Firefox {line!r}')
    # A generated page when the module has none; main is required; --shared
    # still builds a plain module.
    plain = work / 'plain'
    plain.mkdir()
    (plain / 'main.dyn').write_text('use browser "std/browser"\n\nfn main() {\n  browser.log("plain")\n}\n')
    run(DYN, 'build', plain, '--target', 'wasm32-browser', '--output', work / 'plain-out.wasm')
    page = (work / 'index.html').read_text()
    expect("import { start } from './plain-out.js';" in page and '<title>plain-out</title>' in page, page)
    expect(imports(work / 'plain-out.wasm') == {'browser_console_write'}, 'plain imports')
    (plain / 'main.dyn').write_text('pub fn value() i32 {\n  return 1\n}\n')
    result = run(DYN, 'build', plain, '--target', 'wasm32-browser', '--output', work / 'nomain.wasm', check=False)
    expect(result.returncode != 0 and 'main' in result.stdout + result.stderr, f'no main: {result.stderr}')
    library = work / 'library'
    library.mkdir()
    run(DYN, 'build', plain, '--target', 'wasm32-browser', '--shared', '--output', library / 'lib.wasm')
    expect(not (library / 'lib.js').exists() and not (library / 'index.html').exists(), '--shared writes no glue')

if failures:
    sys.exit(1)
print('PASS browser apps: .wasm + .js + index.html, glue of exactly the used imports, node with a fake DOM '
      '(DOM, events, timers, fetch, canvas)' + (', headless Firefox' if FIREFOX else ' (no Firefox)'))
