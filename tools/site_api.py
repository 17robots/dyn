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
  list := array.make_in<i32>(arena)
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
  scores := map.make_in<[]const u8, i32>(arena)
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
    'heap/mem/heap': '''use "heap/mem"
use heap_alloc "heap/mem/heap"
use "std/console"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  h := heap_alloc.heap(arena)
  defer heap_alloc.destroy(&h)
  nums := heap_alloc.alloc_array<i32>(&h, 4)
  nums[0] = 42
  console.println("first={} mapped={}", nums[0], heap_alloc.mapped_bytes(&h))
  heap_alloc.release_array(&h, nums)
}''',
    'std/db/postgres': '''use "heap/mem"
use "std/console"
use "std/db/postgres"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  packet := postgres.encode_startup(arena, "postgres", "app")
  console.println("startup message: {} bytes", packet.len)
}''',
    'std/db/redis': '''use "heap/mem"
use "std/console"
use "std/db/redis"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  args := ["SET", "greeting", "hello"]
  frame := redis.encode_command(arena, args[..])
  console.println("RESP frame: {} bytes", frame.len)
}''',
    'std/event': '''use "heap/mem"
use "std/console"
use "std/event"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  q := event.open(arena, 16) catch { return }
  defer event.close(&q)
  waker := event.waker_open() catch { return }
  defer event.waker_close(&waker)
  event.wake(&waker)
  console.println("event queue ready (waker active={})", waker.active)
}''',
    'std/net/tls13': '''use "std/console"
use "std/net/tls13"

fn main() {
  secret: [32]u8
  key: [16]u8
  tls13.hkdf_expand_label(key[..], secret[..], "key", "") catch { return }
  console.println("derived {}-byte TLS 1.3 traffic key", key.len)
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
    'core/archive/tar': 'Zero-allocation POSIX ustar/PAX tar archive reader and writer.',
    'core/bufio': 'Caller-buffered streaming reader and writer over core/io interfaces.',
    'core/crypto/chacha20poly1305': 'RFC 8439 ChaCha20-Poly1305 authenticated encryption (AEAD).',
    'core/crypto/der': 'ASN.1 DER binary tag-length-value parser and encoder for keys and certificates.',
    'core/crypto/kdf': 'HKDF-SHA256/SHA512 and PBKDF2 key derivation functions.',
    'core/crypto/poly1305': 'RFC 8439 Poly1305 one-time message authentication code.',
    'core/crypto/x25519': 'RFC 7748 X25519 elliptic-curve Diffie-Hellman key exchange.',
    'core/crypto/x509': 'Zero-allocation X.509 certificate parser, chain inspection, and hostname matching.',
    'core/embedded/fdt': 'Flattened Device Tree (FDT/DTB) parser for bare-metal hardware discovery.',
    'core/embedded/timer': 'Bare-metal architectural timer and delay helpers for AArch64 and RISC-V.',
    'core/embedded/uart': 'Memory-mapped UART serial console drivers (PL011 and 16550) for bare metal.',
    'core/log': 'Structured, allocation-free logging levels and formatted sink helpers.',
    'core/semver': 'Semantic Versioning 2.0.0 parser, comparator, and range matcher.',
    'core/sort': 'In-place, zero-allocation generic sorting and binary search.',
    'core/unicode/utf16': 'UTF-16 to/from UTF-8 encoding and surrogate-pair decoding.',
    'heap/audio/wav': 'RIFF WAVE PCM audio decoder and encoder.',
    'heap/compress/deflate': 'RFC 1951 Deflate and zlib decompression and compression.',
    'heap/compress/gzip': 'RFC 1952 Gzip compression and decompression.',
    'heap/crypto/aead': 'Arena-backed AEAD sealing and opening helpers over core crypto primitives.',
    'heap/crypto/pem': 'PEM ASCII-armored block parser and encoder for certificates and keys.',
    'heap/encoding/base32': 'RFC 4648 Base32 encoding and decoding.',
    'heap/encoding/base64': 'RFC 4648 standard and URL-safe Base64 encoding and decoding.',
    'heap/encoding/cbor': 'RFC 8949 Concise Binary Object Representation (CBOR) encoder and decoder.',
    'heap/encoding/hex': 'Hexadecimal byte-slice encoding and decoding.',
    'heap/encoding/ini': 'INI configuration file parser with sections and key-value lookup.',
    'heap/encoding/json': 'Arena-backed JSON parser, DOM accessors, and streaming JSON writer.',
    'heap/encoding/mdesk': 'Metadesk structured data format parser and tree walker.',
    'heap/encoding/msgpack': 'MessagePack binary serialization encoder and decoder.',
    'heap/encoding/protobuf': 'Protocol Buffers wire-format encoder and decoder.',
    'heap/encoding/toml': 'TOML configuration parser with typed table and array accessors.',
    'heap/flags': 'Typed command-line flag and option parser.',
    'heap/image/bmp': 'Windows BMP image decoder and encoder.',
    'heap/image/gif': 'GIF87a/GIF89a animated image decoder and frame compositor.',
    'heap/image/jpeg': 'Baseline JPEG image decoder.',
    'heap/image/png': 'PNG image decoder and encoder with full filter and alpha support.',
    'heap/image/pnm': 'Netpbm (PBM/PGM/PPM) image decoder and encoder.',
    'heap/image/qoi': 'Quite OK Image (QOI) lossless image decoder and encoder.',
    'heap/image/tga': 'Truevision TGA image decoder and encoder.',
    'heap/net/url': 'RFC 3986 URL parser, query builder, and percent-encoding utilities.',
    'heap/path': 'OS-independent lexical path joining, cleaning, splitting, and extensions.',
    'heap/strings': 'Arena-backed string formatting, cloning, splitting, joining, and Builder.',
    'heap/text/layout': 'Word wrapping, line breaking, and multiline text layout.',
    'heap/text/regex': 'Linear-time NFA regular expression compiler and matcher.',
    'heap/text/template': 'Text and HTML template engine with variables, loops, and conditionals.',
    'heap/ui': 'Retained-layout UI widget tree, flexbox-like sizing, and hit testing.',
    'heap/ui/font': 'Bitmap and vector font atlas management and UI label measurement.',
    'heap/ui/software': 'Pure-Dyn CPU software rasterizer for heap/ui draw lists.',
    'std/console': 'Formatted output to stdout/stderr (print, println, eprintln) and stdin reading.',
    'std/net/dns': 'DNS resolver and A/AAAA/SRV/TXT wire-format query client.',
    'std/net/tls': 'TLS client and server connections using system or pure-Dyn TLS 1.3.',
    'std/net/websocket': 'RFC 6455 WebSocket handshake, framing, and message reader/writer.',
    'std/os/android/activity': 'Android NativeActivity lifecycle, input, and surface glue.',
    'std/os/linux': 'Direct Linux system call wrappers, epoll, ioctl, and kernel ABI types.',
    'std/os/macos': 'macOS Darwin/BSD syscall wrappers, kqueue, and mach time bindings.',
    'std/os/unix': 'Shared POSIX/Unix file descriptors, pipes, fork/exec, and termios helpers.',
    'std/os/windows': 'Win32 kernel32, ws2_32, handle, console, and process API bindings.',
    'std/process': 'Program startup context, CLI arguments, environment variables, and subprocesses.',
    'std/process/pty': 'Pseudo-terminal (PTY) allocation, resize, and child session spawning.',
    'std/process/signal': 'OS signal handling (SIGINT, SIGTERM, SIGPIPE) and graceful shutdown hooks.',
    'std/profile': 'Low-overhead CPU sampling and scoped timing instrumentation.',
    'std/thread': 'OS threads, mutexes, condition variables, and thread-local helpers.',
    'std/time': 'Monotonic clocks, wall-clock timestamps, durations, and sleeping.',
    'vendor/archive': 'libarchive bindings for streaming compressed tar, zip, and other archive formats.',
    'vendor/box2d': 'Box2D 3.1.1 2D rigid-body physics world, shapes, joints, and raycasts.',
    'vendor/cgltf': 'cgltf 1.15 glTF 2.0 3D scene, mesh, material, and animation loader.',
    'vendor/curl': 'libcurl bindings for HTTP/HTTPS transfers and system TLS integration.',
    'vendor/enet': 'ENet 1.3.18 reliable/unreliable UDP game networking and channel host.',
    'vendor/freetype': 'FreeType 2 TrueType/OpenType font loading and glyph rasterization.',
    'vendor/fribidi': 'GNU FriBidi Unicode bidirectional (BiDi) text reordering.',
    'vendor/ggml': 'GGML tensor, compute graph, and CPU/GPU machine learning inference bindings.',
    'vendor/harfbuzz': 'HarfBuzz OpenType complex script text shaping and glyph positioning.',
    'vendor/lua': 'Lua 5.4 embedded scripting runtime bindings and protected call helpers.',
    'vendor/lz4': 'LZ4 1.10.0 ultra-fast block compression and decompression.',
    'vendor/microui': 'microui 2.02 arena-backed immediate-mode GUI toolkit.',
    'vendor/miniaudio': 'miniaudio 0.11.23 cross-platform audio playback, capture, and decoding.',
    'vendor/opengl': 'OpenGL 3.3 Core Profile loader, shaders, buffers, textures, and draw calls.',
    'vendor/openssl/crypto': 'OpenSSL libcrypto AEAD, digest, and symmetric cryptography bindings.',
    'vendor/openssl/tls': 'OpenSSL 3.x TLS and QUIC server/client transport bindings.',
    'vendor/pcre2': 'PCRE2 8-bit Perl-compatible regular expression compilation and matching.',
    'vendor/sdl3': 'SDL3 cross-platform windowing, input events, audio, OpenGL/Vulkan, and 2D rendering.',
    'vendor/sdl3/image': 'SDL3_image bindings for decoding PNG, JPEG, WebP, and other image files to SDL surfaces.',
    'vendor/sdl3/microui': 'SDL3 2D renderer adapter for vendor/microui draw commands.',
    'vendor/sdl3/mixer': 'SDL3_mixer 3.2.4 multi-track audio mixing and music playback.',
    'vendor/sdl3/ttf': 'SDL3_ttf TrueType font loading and glyph rendering bindings.',
    'vendor/sqlite': 'SQLite 3 embedded SQL database wrapper with prepared statements, transactions, and caching.',
    'vendor/stb/image_resize': 'stb_image_resize2 high-quality pixel buffer resizing.',
    'vendor/stb/rect_pack': 'stb_rect_pack 2D skyline rectangle packing for font and texture atlases.',
    'vendor/text/layout': 'HarfBuzz + FreeType + FriBidi text shaping and bidirectional layout pipeline.',
    'vendor/tree_sitter': 'Tree-sitter incremental syntax parser and syntax-tree cursor bindings.',
    'vendor/ui/vulkan': 'Headless Vulkan compute renderer backend for heap/ui draw lists.',
    'vendor/vulkan': 'Vulkan 1.3 loader seam, instance/device lifecycle, and handle types.',
    'vendor/vulkan/compute': 'Headless Vulkan compute pipeline, storage buffer, and dispatch helper.',
    'vendor/window': 'Cross-platform native windowing and GPU surface abstraction (X11, Wayland, Win32, Cocoa).',
    'vendor/window/events': 'Normalized keyboard, mouse, touch, IME, and window lifecycle events.',
    'vendor/window/pacing': 'Frame signals and presentation timing shared by the window backends.',
    'vendor/window/native': 'OS native windowing bridge and surface handle management.',
    'vendor/window/wayland': 'Native Linux Wayland/EGL windowing and input backend.',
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


def trim_snippet(code, mod, max_lines=28):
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
    targets = doc_json.get('targets')
    if targets:
        if isinstance(targets, str):
            target_list = [t.strip() for t in targets.split(',') if t.strip()]
        else:
            target_list = [str(t).strip() for t in targets if str(t).strip()]
        if target_list:
            cols.append('Targets')
            vals.append(', '.join(f'`{t}`' for t in target_list))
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
        '  api/vendor.md  Vendor packages',
    ]
    for layer, label, _ in LAYERS:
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
