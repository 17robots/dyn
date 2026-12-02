#!/usr/bin/env python3
"""Generate API reference Markdown pages for every SDK and vendor module
(core/, heap/, std/, vendor/), each with a real highlighted Dyn example and
deduplicated public API documentation from `dyn docs --json`.

Called automatically by docs/site/build.py into a staging directory passed to
the Dyn static site generator (`site ROOT OUTPUT EXTRA`).
"""
import ast
import concurrent.futures
import json
import os
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
REPO = 'https://github.com/17robots/dyn'

LAYERS = [
    ('core', 'Core', 'Zero-allocation, OS-independent modules that build everywhere, including bare metal and WebAssembly.'),
    ('heap', 'Heap', 'Arena-backed data structures, strings, parsers, codecs, images, text layout and UI primitives built on `heap/mem`.'),
    ('std', 'Std', 'Operating-system and runtime modules: console, files, processes, threads, fibers, sockets, TLS, HTTP, databases and browser bindings.'),
    ('vendor', 'Vendor', 'Bindings and native adapters for C and system libraries: SQLite, SDL3, Vulkan, OpenGL, Box2D, GGML, Tree-sitter, FreeType, HarfBuzz and more.'),
]

# Curated, concise idiomatic examples for headline modules and modules without
# standalone tests in the repository.
CURATED_EXAMPLES = {
    'core/bytes': '''use "core/bytes"
use "std/console"

fn main() {
  line := bytes.trim("  hello, dyn!  \\n")
  if bytes.starts_with(line, "hello") {
    comma := bytes.find_byte(line, ',') catch line.len
    console.println("word = {}", line[..comma])
  }
}''',
    'core/fmt': '''use "core/fmt"
use "std/console"

fn main() {
  storage: [64]u8
  buf := fmt.buffer(storage[..])
  fmt.print(&buf, "count={} hex=0x", 42)
  fmt.write_u64_hex(&buf, 255)
  text := fmt.finish(&buf) catch ""
  console.println("{}", text)
}''',
    'core/parse': '''use "core/parse"
use "std/console"

fn main() {
  port := parse.value<u16>("8080") catch 0
  hex := parse.value_base<u32>("ff", 16) catch 0
  console.println("port={} hex={}", port, hex)
}''',
    'core/crypto/sha256': '''use "core/crypto/sha256"
use "heap/encoding/hex"
use "heap/mem"
use "std/console"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  digest: [32]u8
  sum := sha256.sum(digest[..], "hello dyn")
  console.println("{}", hex.encode(arena, sum))
}''',
    'core/crypto/p384': '''use "core/crypto/p384"

fn check_sig(pubkey: []const u8, sha384_digest: []const u8, raw_rs: []const u8) bool {
  // pubkey: 97-byte uncompressed SEC1 point (0x04 || X || Y)
  // sha384_digest: 48-byte SHA-384 digest
  // raw_rs: 96-byte raw r(48) || s(48)
  return p384.verify(pubkey, sha384_digest, raw_rs)
}''',
    'core/crypto/rsa': '''use "core/crypto/rsa"
use "core/crypto/sha512"

fn sha384_digest(message: []const u8, out: []u8) {
  state: sha512.State
  rsa.sha384_init(&state)
  sha512.update(&state, message)
  rsa.sha384_finish(&state, out)
}''',
    'core/encoding/json/scan': '''use "core/encoding/json/scan"
use "std/console"

fn main() {
  src := "  \\"hello\\"  "
  at := scan.skip_space(src, 0)
  if at < src.len && src[at] == '"' {
    plain := scan.text_prefix(src[at + 1..])
    console.println("string = {}", src[at + 1..at + 1 + plain])
  }
}''',
    'heap/mem': '''use "heap/mem"
use "heap/strings"
use "std/console"

fn main() {
  parent := mem.arena_alloc(0)
  defer mem.arena_release(parent)

  // Carve a recyclable sub-arena inside parent; releasing it returns its
  // blocks to parent so later sub-arenas reuse them without OS syscalls.
  for _ in 0..4 {
    scratch := mem.sub_arena(parent, 0)
    msg := strings.format(scratch, "used={}", mem.arena_used(parent))
    console.println("{}", msg)
    mem.arena_release(scratch)
  }
}''',
    'heap/container/array': '''use "heap/container/array"
use "heap/mem"
use "std/console"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  list := array.make<i32>(arena)
  array.push(&list, 10)
  array.push(&list, 20)
  array.push(&list, 30)
  console.println("len={} last={}", list.items.len, list.items[2])
}''',
    'heap/container/map': '''use "heap/container/map"
use "heap/mem"
use "std/console"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  scores := map.make<[]const u8, i32>(arena)
  map.insert(&scores, "ada", 42)
  value := map.get_or(&scores, "ada", 0)
  console.println("ada={}", value)
}''',
    'heap/container/pool': '''use "heap/container/pool"
use "heap/mem"
use "heap/strings"
use "std/console"

struct Tab {
  title: []const u8,
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  tabs := pool.make<Tab>(arena, 8)
  id := pool.alloc(&tabs, Tab{}) catch { return }
  slot := pool.get(&tabs, id) catch { return }
  // Attach a per-slot sub-arena released automatically on pool.release.
  slot_arena := pool.arena(&tabs, id) catch { return }
  slot.title = strings.clone(slot_arena, "Welcome")
  console.println("tab: {}", slot.title)
  pool.release(&tabs, id)
}''',
    'heap/strings': '''use "heap/mem"
use "heap/strings"
use "std/console"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  parts := ["core", "heap", "std"]
  joined := strings.join(arena, parts[..], " / ")
  console.println("{}", joined)
}''',
    'heap/encoding/json': '''use "heap/encoding/json"
use "heap/mem"
use "std/console"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  doc := json.parse(arena, "{\\"lang\\":\\"Dyn\\",\\"fast\\":true}") catch { return }
  lang := json.get<[]const u8>(doc, "lang") catch ""
  console.println("lang={}", lang)
}''',
    'std/console': '''use "std/console"

fn main() {
  console.println("Hello, {}! ({} + {} = {})", "Dyn", 2, 3, 5)
  console.eprintln("diagnostic on stderr")
}''',
    'std/fs': '''use "heap/mem"
use "std/console"
use "std/fs"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  fs.write_all("hello.txt", "hello from Dyn\\n") catch { return }
  defer fs.remove("hello.txt") catch {}
  text := fs.read_all(arena, "hello.txt", 1 << 20) catch { return }
  console.print("{}", text)
}''',
    'std/net/http': '''use "core/io"
use "heap/mem"
use "std/console"
use "std/net/http"

fn health(response: *http.Response, request: *const http.Request, state: *i32) !io.IoErr {
  _ = request
  _ = state
  try http.respond(response, "ok", http.ResponseOptions{ status: 200, content_type: "text/plain" })
}

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  raw := http.write_request(arena, "GET", "/health", "example.com", "")
  console.println("request bytes: {}", raw.len)
}''',
    'vendor/sqlite': '''use "std/console"
use "vendor/sqlite"

fn main() {
  schema := ["create table items(name text, qty integer)"]
  db := sqlite.open_schema(":memory:", schema[..]) catch { return }
  defer sqlite.close(db)

  ins := sqlite.prepare(db, "insert into items values (?, ?)") catch { return }
  defer sqlite.finalize(&ins.statement)
  sqlite.run(&ins.statement, "apple", 3) catch { return }

  sel := sqlite.prepare(db, "select name, qty from items") catch { return }
  defer sqlite.finalize(&sel.statement)
  sqlite.query(&sel.statement) catch { return }
  defer sqlite.done(&sel.statement)
  for sqlite.next(&sel.statement) catch false {
    console.println("{} = {}", sqlite.bytes(&sel.statement, 0), sqlite.integer(&sel.statement, 1))
  }
}''',
    'vendor/openssl/crypto': '''use "vendor/openssl/crypto"

fn seal_aes_gcm(key, nonce, aad, plaintext: []const u8, ciphertext, tag: []u8) usize {
  return crypto.aead_seal(
    crypto.CipherAes256Gcm,
    ciphertext,
    tag,
    plaintext,
    aad,
    key,
    nonce,
  ) catch 0
}''',
    'vendor/openssl/tls': '''use "heap/mem"
use "vendor/openssl/tls"

fn start_quic(arena: *mem.Arena, cert_pem, key_pem: []const u8, udp_fd: i32) rawptr {
  ctx := tls.quic_server_context_create(arena, cert_pem, key_pem) catch { return nil }
  return tls.quic_listen(ctx, udp_fd)
}''',
    'vendor/vulkan': '''use "std/console"
use "vendor/vulkan"

fn main() {
  ver := vulkan.make_version(0, 1, 3, 0)
  console.println("Vulkan {}.{}.{}", vulkan.version_major(ver), vulkan.version_minor(ver), vulkan.version_patch(ver))
}''',
}

USE_RE = re.compile(r'use\s+(?:([A-Za-z_][A-Za-z0-9_]*)\s+)?"((?:core|heap|std|vendor)/[^"]+)"')

# Crisp one-line summaries for modules whose source files start directly with
# imports or declarations rather than a top-of-file module header comment.
MODULE_SUMMARIES = {
    'vendor/archive': 'libarchive bindings for streaming compressed tar, zip, and other archive formats.',
    'vendor/curl': 'libcurl bindings for HTTP/HTTPS transfers and system TLS integration.',
    'vendor/ggml': 'GGML tensor, compute graph, and CPU/GPU machine learning inference bindings.',
    'vendor/openssl/crypto': 'OpenSSL libcrypto AEAD, digest, and symmetric cryptography bindings.',
    'vendor/openssl/tls': 'OpenSSL 3.x TLS and QUIC server/client transport bindings.',
    'vendor/sdl3': 'SDL3 cross-platform windowing, input events, audio, OpenGL/Vulkan, and 2D rendering.',
    'vendor/sdl3/ttf': 'SDL3_ttf TrueType font loading and glyph rendering bindings.',
    'vendor/sqlite': 'SQLite 3 embedded SQL database wrapper with prepared statements, transactions, and caching.',
    'vendor/text/layout': 'HarfBuzz + FreeType + FriBidi text shaping and bidirectional layout pipeline.',
    'vendor/vulkan/compute': 'Headless Vulkan compute pipeline, storage buffer, and dispatch helper.',
    'vendor/window': 'Cross-platform native windowing and GPU surface abstraction (X11, Wayland, Win32, Cocoa).',
    'vendor/window/x11': 'Native Linux X11/GLX windowing and XIM text input backend.',
    'vendor/zstd': 'libzstd streaming and arena-backed Zstandard compression/decompression.',
}

KIND_BADGE = {
    'struct': 'struct',
    'alias': 'type',
    'union': 'union',
    'enum': 'enum',
    'constant': 'const',
    'function': 'fn',
    'variable': 'var',
}


def heading_slug(title):
    out = []
    for ch in title:
        o = ord(ch)
        if ('a' <= ch <= 'z') or ('A' <= ch <= 'Z') or ('0' <= ch <= '9') or ch in ('-', '_') or o >= 0x80:
            out.append(ch.lower() if 'A' <= ch <= 'Z' else ch)
        elif ch == ' ':
            out.append('-')
    return ''.join(out)


def alloc_heading_id(used, title):
    base = heading_slug(title)
    cand = base
    repeat = 0
    while cand in used:
        repeat += 1
        cand = f'{base}-{repeat}'
    used.add(cand)
    return cand


def discover_modules():
    by_layer = {}
    for layer, _, _ in LAYERS:
        mods = sorted({
            str(p.parent.relative_to(ROOT).as_posix())
            for p in (ROOT / layer).rglob('*.dyn')
            if not p.name.endswith('_test.dyn')
            and 'raw-examples' not in p.parts
            and 'raw-helpers' not in p.parts
        })
        by_layer[layer] = mods
    return by_layer


def load_providers():
    path = ROOT / 'vendor/providers.json'
    if not path.is_file():
        return {}
    return json.loads(path.read_text())


def provider_for_module(mod, providers):
    if not mod.startswith('vendor/'):
        return None
    parts = mod.split('/')
    # Try specific combinations first (e.g., sdl3-mixer, microui-sdl3, then base name).
    if len(parts) >= 3:
        combo = f'{parts[1]}-{parts[2]}'
        if combo in providers:
            return providers[combo]
        rev = f'{parts[2]}-{parts[1]}'
        if rev in providers:
            return providers[rev]
    if len(parts) >= 2 and parts[1] in providers:
        return providers[parts[1]]
    return None


def module_header_comment(mod):
    """Read the leading // comment block of the primary .dyn file in mod."""
    mod_dir = ROOT / mod
    base = mod.rsplit('/', 1)[-1]
    candidates = sorted(
        p for p in mod_dir.glob('*.dyn')
        if not p.name.endswith('_test.dyn') and not p.name.startswith('raw_generated')
    )
    # Prefer <basename>.dyn first.
    candidates.sort(key=lambda p: (0 if p.stem == base else 1, p.name))
    for path in candidates:
        lines = path.read_text(errors='ignore').splitlines()
        comment = []
        for line in lines:
            stripped = line.strip()
            if stripped.startswith('#target') or stripped == '':
                if comment:
                    break
                continue
            if stripped.startswith('//'):
                text = stripped[2:].strip()
                if text.startswith('SPDX-') or text.startswith('Copyright'):
                    continue
                comment.append(text)
            else:
                break
        if comment:
            return ' '.join(comment)
    return ''


def first_sentence(text, limit=140):
    text = ' '.join(text.split()).strip()
    if not text:
        return ''
    for end in ('. ', '; '):
        if end in text:
            text = text[:text.index(end) + 1]
            break
    if len(text) > limit:
        text = text[:limit].rsplit(' ', 1)[0].rstrip(',;:') + ' ...'
    return text


def run_dyn_docs(dyn_bin, mods):
    env = {**os.environ, 'DYN_SDK': str(ROOT)}

    def one(mod):
        res = subprocess.run(
            [dyn_bin, 'docs', '--json', mod],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=60,
            env=env,
        )
        if res.returncode != 0:
            raise RuntimeError(f'dyn docs --json {mod} failed:\n{res.stderr}')
        return mod, json.loads(res.stdout)

    results = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
        for mod, data in pool.map(one, mods):
            results[mod] = data
    return results


def dedupe_declarations(doc_json):
    """Deduplicate public declarations across per-target files."""
    seen = set()
    decls = []
    for file_info in doc_json.get('files', []):
        file_path = file_info.get('path', '')
        try:
            rel_file = Path(file_path).resolve().relative_to(ROOT.resolve()).as_posix()
        except Exception:
            rel_file = file_path
        for decl in file_info.get('declarations', []):
            sig = ' '.join(decl['declaration'].split())
            if sig.startswith('pub '):
                sig = sig[4:]
            if sig in seen:
                continue
            seen.add(sig)
            decls.append({
                'kind': decl.get('kind', 'function'),
                'name': decl.get('name', ''),
                'sig': sig,
                'full_sig': decl['declaration'].strip(),
                'comments': decl.get('source_comments', '').strip(),
                'file': rel_file,
                'line': decl.get('line', 1),
            })
    return decls


def trim_snippet(code, mod, max_lines=38):
    """Trim a Dyn file/snippet to a focused, readable example that uses mod."""
    lines = [line.rstrip() for line in code.strip().splitlines()]
    # Drop leading banner comments if they're long license/test headers, keep concise ones.
    if len(lines) <= max_lines:
        return '\n'.join(lines)

    # Extract imports (all `use ` lines) + the first concise function that references the module alias.
    alias = mod.rsplit('/', 1)[-1]
    use_lines = []
    for line in lines:
        s = line.strip()
        m = USE_RE.match(s)
        if m:
            if m.group(2) == mod and m.group(1):
                alias = m.group(1)
            use_lines.append(s)

    # Find top-level functions and pick the shortest one that calls `alias.` (preferring main or test_*).
    funcs = []
    i = 0
    while i < len(lines):
        if re.match(r'^(?:pub\s+)?fn\s+', lines[i]):
            start = i
            depth = 0
            saw_brace = False
            j = i
            while j < len(lines):
                depth += lines[j].count('{') - lines[j].count('}')
                if '{' in lines[j]:
                    saw_brace = True
                j += 1
                if saw_brace and depth <= 0:
                    break
            body = lines[start:j]
            body_text = '\n'.join(body)
            if f'{alias}.' in body_text or mod.endswith(f'/{alias}') and any(
                k in body_text for k in ('test_', f'{alias}.')
            ):
                is_main = body[0].startswith('fn main(')
                is_test = 'fn test_' in body[0]
                uses_alias = f'{alias}.' in body_text
                # Prefer fn main, then fn test_*, then helpers; prefer snippets that call `alias.` and fit cleanly.
                score = (
                    0 if uses_alias else 1,
                    0 if is_main else (1 if is_test else 2),
                    0 if 6 <= len(body) <= max_lines - len(use_lines) - 2 else 1,
                    len(body),
                )
                funcs.append((score, body))
            i = j
        else:
            i += 1

    if funcs:
        funcs.sort(key=lambda x: x[0])
        chosen = funcs[0][1]
        # Keep only uses actually referenced in chosen (plus always keep mod itself).
        chosen_text = '\n'.join(chosen)
        kept_uses = []
        for u in use_lines:
            m = USE_RE.match(u)
            if not m:
                continue
            u_alias = m.group(1) or m.group(2).rsplit('/', 1)[-1]
            if m.group(2) == mod or f'{u_alias}.' in chosen_text:
                kept_uses.append(u)
        if not kept_uses:
            kept_uses = [f'use "{mod}"']
        avail = max_lines - len(kept_uses) - 1
        if len(chosen) > avail:
            chosen = chosen[:max(avail - 2, 10)] + ['  // ...', '}']
        return '\n'.join(kept_uses + [''] + chosen)

    # Fallback: head of file up to max_lines.
    return '\n'.join(lines[:max_lines - 1] + ['// ...'])


def extract_dyn_blocks_from_file(path):
    """Return list of candidate Dyn source strings from a .dyn, .md, .txt, or .py file."""
    try:
        text = path.read_text(errors='ignore')
    except Exception:
        return []
    if path.suffix == '.dyn':
        return [text]
    if path.suffix in ('.md', '.txt'):
        blocks = []
        cur = None
        for line in text.splitlines():
            if cur is None and line.startswith('```dyn'):
                cur = []
            elif cur is not None and line.startswith('```'):
                blocks.append('\n'.join(cur))
                cur = None
            elif cur is not None:
                cur.append(line)
        return blocks
    if path.suffix == '.py':
        blocks = []
        try:
            tree = ast.parse(text)
        except SyntaxError:
            return []
        for node in ast.walk(tree):
            if isinstance(node, ast.Constant) and isinstance(node.value, str):
                body = node.value.strip()
                if 'use ' in body and '"' in body and ('fn ' in body or 'struct ' in body):
                    blocks.append(body)
        return blocks
    return []


def collect_repo_examples(all_mods):
    """Build a map of module -> (snippet, rel_source_path) from real repo code."""
    # Priority-ordered file pools.
    pools = []
    pools.append((1, sorted((ROOT / 'examples').rglob('*.dyn'))))
    pools.append((2, sorted((ROOT / 'docs/book/chapters').glob('*.txt')) + sorted((ROOT / 'docs/guide').glob('*.md'))))
    if (ROOT / 'vendor/raw-examples').exists():
        pools.append((3, sorted((ROOT / 'vendor/raw-examples').rglob('*.dyn'))))
    # Module's own *_test.dyn files
    mod_tests = []
    for layer in ('core', 'heap', 'std', 'vendor'):
        mod_tests += sorted((ROOT / layer).rglob('*_test.dyn'))
    pools.append((4, mod_tests))
    pools.append((5, sorted((ROOT / 'tests').rglob('*.dyn'))))
    pools.append((6, sorted((ROOT / 'tests').glob('*.py'))))

    best = {}  # mod -> (priority, length_score, code, rel_path)
    mod_set = set(all_mods)

    for prio, files in pools:
        for path in files:
            rel = path.relative_to(ROOT).as_posix()
            # Skip generated indexes/docs that only list signatures.
            if rel in ('docs/guide/std-index.md', 'docs/book/reference.md'):
                continue
            for block in extract_dyn_blocks_from_file(path):
                found_mods = set(m.group(2) for m in USE_RE.finditer(block))
                # Also match `*_test.dyn` inside a module's own directory.
                if path.name.endswith('_test.dyn'):
                    own_mod = path.parent.relative_to(ROOT).as_posix()
                    if own_mod in mod_set:
                        found_mods.add(own_mod)
                for mod in found_mods:
                    if mod not in mod_set:
                        continue
                    # Skip test harnesses with fake placeholders like `{body}` or `%s` templates.
                    if '{' in block and any(tok in block for tok in ('{body}', '{extra}', '{target}', '{module}')):
                        continue
                    if 'use "' not in block and path.name.endswith('_test.dyn'):
                        # Package-internal test: add a comment noting package scope.
                        pass
                    trimmed = trim_snippet(block, mod)
                    nlines = len(trimmed.splitlines())
                    # Prefer examples between 6 and 32 lines.
                    length_penalty = 0 if 5 <= nlines <= 34 else abs(nlines - 20) + 20
                    cand = (prio, length_penalty, trimmed, rel)
                    prev = best.get(mod)
                    if prev is None or (cand[0], cand[1]) < (prev[0], prev[1]):
                        best[mod] = cand
    return best


def render_module_page(mod, layer, doc_json, decls, example_code, example_source, provider):
    header = MODULE_SUMMARIES.get(mod) or module_header_comment(mod)
    out = [f'# {mod}', '']
    if header:
        out += [header, '']
    else:
        out += [f'Public API reference for `{mod}`.', '']

    # Compact single-row metadata table instead of a tall bullet list.
    cols = ['Import', 'CLI', 'Source']
    vals = [
        f'`use "{mod}"`',
        f'`dyn docs {mod}`',
        f'[{mod}/]({REPO}/tree/main/{mod})',
    ]
    if provider:
        ver = provider.get('version') or provider.get('tag') or ''
        upstream = provider.get('repository', '').removesuffix('.git')
        if upstream and ver:
            cols.append('Upstream')
            vals.append(f'[{ver}]({upstream})')
        elif ver:
            cols.append('Upstream')
            vals.append(f'`{ver}`')
    targets = doc_json.get('targets', [])
    if targets:
        cols.append('Targets')
        vals.append(f'`{", ".join(targets)}`')
    out += [
        '| ' + ' | '.join(cols) + ' |',
        '| ' + ' | '.join('---' for _ in cols) + ' |',
        '| ' + ' | '.join(vals) + ' |',
        '',
    ]

    # Example section (guaranteed for every single module!)
    out += ['## Example', '']
    out += ['```dyn', example_code.strip(), '```', '']
    if example_source:
        out += [f'Adapted from [{example_source}]({REPO}/blob/main/{example_source}).', '']

    if not decls:
        out += ['## Public API', '']
        out += ['This module has no public top-level declarations on the default host target (check target-gated source files above).', '']
        return '\n'.join(out)

    groups = [
        ('Types', ('struct', 'alias', 'union')),
        ('Enums', ('enum',)),
        ('Constants', ('constant',)),
        ('Functions', ('function',)),
        ('Variables', ('variable',)),
    ]
    grouped = []
    for heading, kinds in groups:
        items = [d for d in decls if d['kind'] in kinds]
        if items:
            grouped.append((heading, items))

    # Pre-compute exact heading IDs in document order so Quick Index anchors
    # match docs/site/site.dyn's heading_id + unique_id byte-for-byte.
    used_ids = set()
    alloc_heading_id(used_ids, 'Example')
    show_index = len(decls) >= 3
    if show_index:
        alloc_heading_id(used_ids, 'Quick index')
    alloc_heading_id(used_ids, 'Public API')

    anchored_groups = []
    for heading, items in grouped:
        alloc_heading_id(used_ids, heading)
        anchored = []
        for d in items:
            title = d['name'] or d['sig'].split('(', 1)[0]
            anchor = alloc_heading_id(used_ids, title)
            anchored.append((title, anchor, d))
        anchored_groups.append((heading, anchored))

    if show_index:
        out += ['## Quick index', '']
        out += ['| Kind | Symbol | Summary |', '| --- | --- | --- |']
        for _, anchored in anchored_groups:
            for title, anchor, d in anchored:
                badge = KIND_BADGE.get(d['kind'], d['kind'])
                cleaned = ''
                if d['comments']:
                    cleaned = ' '.join(
                        line.strip().lstrip('/').strip()
                        for line in d['comments'].splitlines()
                    ).strip()
                summary = first_sentence(cleaned, 95) if cleaned else ''
                summary = summary.replace('|', '\\|')
                out.append(f'| `{badge}` | [`{title}`](#{anchor}) | {summary} |')
        out.append('')

    # Public API grouped cleanly by kind (rustdoc order: signature first, then doc, then source)
    out += ['## Public API', '']
    for heading, anchored in anchored_groups:
        out += [f'### {heading}', '']
        for title, _, d in anchored:
            out += [f'#### `{title}`', '']
            out += ['```dyn', d['full_sig'], '```', '']
            if d['comments']:
                cleaned = '\n'.join(
                    line.strip().lstrip('/').strip()
                    for line in d['comments'].splitlines()
                ).strip()
                if cleaned:
                    out += [cleaned, '']
            if d['file']:
                out += [f'[src: {d["file"]}:{d["line"]}]({REPO}/blob/main/{d["file"]}#L{d["line"]})', '']
    return '\n'.join(out)


def render_layer_page(layer, label, blurb, mods, headers, decl_counts, providers):
    out = [f'# {label} packages', '', blurb, '']
    out += [f'**{len(mods)} modules** in `{layer}/`. Every module page includes a usage example and its full public API.', '']
    if layer == 'vendor':
        out += ['| Module | Upstream | Public items | Summary |', '| --- | --- | ---: | --- |']
        for mod in mods:
            short = mod.removeprefix(f'{layer}/')
            prov = provider_for_module(mod, providers)
            ver = f'`{prov.get("version", "")}`' if prov and prov.get('version') else 'system / SDK'
            summary = first_sentence(headers.get(mod, ''), 100).replace('|', '\\|')
            out.append(f'| [`{mod}`]({layer}/{short}.md) | {ver} | {decl_counts[mod]} | {summary} |')
    else:
        out += ['| Module | Public items | Summary |', '| --- | ---: | --- |']
        for mod in mods:
            short = mod.removeprefix(f'{layer}/')
            summary = first_sentence(headers.get(mod, ''), 120).replace('|', '\\|')
            out.append(f'| [`{mod}`]({layer}/{short}.md) | {decl_counts[mod]} | {summary} |')
    out.append('')
    return '\n'.join(out)


def render_api_index(by_layer, decl_counts):
    total = sum(len(v) for v in by_layer.values())
    total_decls = sum(decl_counts.values())
    out = [
        '# API & Vendor Reference',
        '',
        f'Complete reference for all **{total} modules** ({total_decls} public declarations) across Dyn\'s four package layers: `core/`, `heap/`, `std/`, and `vendor/`. Every module page includes a real Dyn usage example and links straight to the source.',
        '',
        '## Package layers',
        '',
        '| Layer | Modules | What lives here |',
        '| --- | ---: | --- |',
    ]
    for layer, label, blurb in LAYERS:
        out.append(f'| [**{label}** (`{layer}/`)]({layer}.md) | {len(by_layer[layer])} | {blurb} |')
    out += [
        '',
        '## Tip: finding imports fast',
        '',
        '- Use the **sidebar filter** (top left) or press **`/`** to search any module or function across `core/`, `heap/`, `std/`, and `vendor/`.',
        '- From the terminal, `dyn docs <name>` accepts short names (`dyn docs json`, `dyn docs array`, `dyn docs sqlite`).',
        '- If you guess the wrong layer (`use "std/json"`) or omit a `use` line (`console.println(...)`, `*mem.Arena`), `dyn check` points to the right module and `dyn fix` / `dyn lsp` fixes it in one step.',
        '',
    ]
    return '\n'.join(out)


def generate(staging_dir, dyn_bin=None):
    staging = Path(staging_dir).resolve()
    staging.mkdir(parents=True, exist_ok=True)
    if dyn_bin is None:
        local = ROOT / 'build/dyn-release'
        dyn_bin = str(local) if local.is_file() else 'dyn'

    by_layer = discover_modules()
    all_mods = [m for layer, _, _ in LAYERS for m in by_layer[layer]]
    providers = load_providers()
    docs_map = run_dyn_docs(dyn_bin, all_mods)
    repo_examples = collect_repo_examples(all_mods)

    headers = {}
    decl_counts = {}
    missing_examples = []

    for layer, _, _ in LAYERS:
        for mod in by_layer[layer]:
            doc_json = docs_map[mod]
            decls = dedupe_declarations(doc_json)
            headers[mod] = MODULE_SUMMARIES.get(mod) or module_header_comment(mod)
            if not headers[mod]:
                for d in decls:
                    if d['comments']:
                        headers[mod] = ' '.join(
                            line.strip().lstrip('/').strip()
                            for line in d['comments'].splitlines()
                        ).strip()
                        break
            decl_counts[mod] = len(decls)

            if mod in CURATED_EXAMPLES:
                ex_code, ex_src = CURATED_EXAMPLES[mod], None
            elif mod in repo_examples:
                _, _, ex_code, ex_src = repo_examples[mod]
            else:
                missing_examples.append(mod)
                ex_code, ex_src = f'use "{mod}"\n', None

            md = render_module_page(
                mod, layer, doc_json, decls, ex_code, ex_src,
                provider_for_module(mod, providers),
            )
            dest = staging / 'api' / f'{mod}.md'
            dest.parent.mkdir(parents=True, exist_ok=True)
            dest.write_text(md)

    if missing_examples:
        raise RuntimeError(f'Modules missing examples: {missing_examples}')

    # Layer overview pages + API landing page.
    (staging / 'api/index.md').write_text(render_api_index(by_layer, decl_counts))
    for layer, label, blurb in LAYERS:
        (staging / 'api' / f'{layer}.md').write_text(
            render_layer_page(layer, label, blurb, by_layer[layer], headers, decl_counts, providers)
        )

    # Extra nav.txt consumed by docs/site.
    nav = [
        '// Auto-generated API & Vendor navigation from tools/site_api.py.',
        'API Reference',
        '  api/index.md  Overview',
        '  api/core.md  Core packages',
        '  api/heap.md  Heap packages',
        '  api/std.md  Std packages',
    ]
    for layer, label, _ in LAYERS:
        if layer == 'vendor':
            nav.append('Vendor Overview')
            nav.append('  api/vendor.md  Overview')
        nav.append(label)
        for mod in by_layer[layer]:
            short = mod.removeprefix(f'{layer}/')
            nav.append(f'  api/{mod}.md  {short}')
    (staging / 'nav.txt').write_text('\n'.join(nav) + '\n')
    return {
        'total_modules': len(all_mods),
        'by_layer': {k: len(v) for k, v in by_layer.items()},
    }


if __name__ == '__main__':
    out_dir = sys.argv[1] if len(sys.argv) > 1 else str(ROOT / 'build/site-api-staging')
    dyn = sys.argv[2] if len(sys.argv) > 2 else None
    info = generate(out_dir, dyn)
    print(f"generated {info['total_modules']} API pages ({info['by_layer']}) in {out_dir}")
