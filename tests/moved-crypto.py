#!/usr/bin/env python3
"""The crypto modules and members that moved in 0.1.0-preview.48, end to end
through the shipped rows (src/removed_modules.inc, src/removed_api.inc):
`check` names the replacement, `dyn fix` rewrites what is mechanical, and
the fixed program builds and gives the same digests as hashlib."""
import hashlib
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=str(ROOT))


def run(*arguments):
    return subprocess.run([DYN, *arguments], capture_output=True, text=True, timeout=180, env=ENV)


SOURCE = '''use "core/crypto/core"
use sha "std/crypto/sha512"
use "std/crypto/certificate"
use "heap/encoding/hex"
use "std/console"
use "heap/mem"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  short: [32]u8
  console.println("{}", hex.encode(arena, core.sha256(short[..], "abc")))
  long: [64]u8
  console.println("{}", hex.encode(arena, sha.digest(long[..], "abc")))
  state: sha.State
  sha.update(&state, "ab")
  sha.update(&state, "c")
  console.println("{}", hex.encode(arena, sha.finish(&state, long[..])))
  envelope: [10]u8 = [48, 8, 48, 0, 48, 0, 3, 2, 0, 170]
  parsed := certificate.parse(envelope[..]) catch { #panic("parse") }
  console.println("{}", hex.encode(arena, certificate.fingerprint_sha256(short[..], parsed)))
  core.secure_random(short[..]) catch { #panic("random") }
  _ = core.equal_constant_time(short[..], short[..])
}
'''

FIXED = '''use "core/crypto/core"
use sha "std/crypto/sha512"
use certificate "core/crypto/x509"
use "heap/encoding/hex"
use "std/console"
use "heap/mem"
use "core/crypto/sha256"
use "core/crypto/sha512"
use "std/crypto/random"

fn main() {
  arena := mem.arena_alloc(0)
  defer mem.arena_release(arena)
  short: [32]u8
  console.println("{}", hex.encode(arena, sha256.sum(short[..], "abc")))
  long: [64]u8
  console.println("{}", hex.encode(arena, sha512.sum(long[..], "abc")))
  state: sha512.State
  sha512.update(&state, "ab")
  sha512.update(&state, "c")
  console.println("{}", hex.encode(arena, sha512.finish(&state, long[..])))
  envelope: [10]u8 = [48, 8, 48, 0, 48, 0, 3, 2, 0, 170]
  parsed := certificate.parse(envelope[..]) catch { #panic("parse") }
  console.println("{}", hex.encode(arena, certificate.fingerprint_sha256(short[..], parsed)))
  random.fill(short[..]) catch { #panic("random") }
  _ = core.equal_constant_time(short[..], short[..])
}
'''

with tempfile.TemporaryDirectory(prefix='dyn-moved-crypto-') as temporary:
    project = Path(temporary) / 'old'
    project.mkdir()
    (project / 'main.dyn').write_text(SOURCE)
    checked = run('check', str(project))
    assert checked.returncode != 0, checked.stderr
    for message in (
            "error: module 'std/crypto/sha512' was removed: SHA-512 is core/crypto/sha512: State, init, "
            "update, finish and sum\n",
            "error: module 'std/crypto/certificate' moved to 'core/crypto/x509'; write use certificate "
            "\"core/crypto/x509\" to keep the name 'certificate'; its members keep their names\n",
            "error: 'core.sha256' moved to core/crypto/sha256: write sha256.sum\n",
            "error: 'sha.State' moved to core/crypto/sha512: write sha512.State\n",
            "error: 'core.secure_random' moved to std/crypto/random: write random.fill\n"):
        assert message in checked.stderr, (message, checked.stderr)
    # dyn fix applies every same-argument move; the sha512 use then names
    # nothing, so the next round deletes it.
    fixed = run('fix', str(project))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    text = (project / 'main.dyn').read_text()
    assert text in (FIXED, FIXED.replace('use sha "std/crypto/sha512"\n', '')), text
    fixed = run('fix', str(project))
    assert fixed.returncode == 0, (fixed.stdout, fixed.stderr)
    assert (project / 'main.dyn').read_text() == FIXED.replace('use sha "std/crypto/sha512"\n', '')
    output = Path(temporary) / 'program'
    subprocess.run([DYN, 'build', str(project), '--quiet', '--output', str(output)], check=True, timeout=180, env=ENV)
    lines = subprocess.run([str(output)], capture_output=True, text=True, check=True, timeout=60).stdout.splitlines()
    envelope = bytes([48, 8, 48, 0, 48, 0, 3, 2, 0, 170])
    assert lines == [hashlib.sha256(b'abc').hexdigest(), hashlib.sha512(b'abc').hexdigest(),
                     hashlib.sha512(b'abc').hexdigest(), hashlib.sha256(envelope).hexdigest()], lines

    # Moves whose calls change are hints, and dyn fix leaves them alone.
    hinted = Path(temporary) / 'hinted'
    hinted.mkdir()
    source = ('use sig "std/crypto/signature"\nuse aes "std/crypto/aes"\nuse sha "std/crypto/sha512"\nuse mem "heap/mem"\n\n'
              'fn main() {\n  out: [64]u8\n  key: [32]u8\n'
              '  s := sig.ed25519_sign(out[..], "m", key[..]) catch { return }\n'
              '  _ = sig.ed25519_verify(s, "m", key[..])\n'
              '  arena := mem.arena_alloc(0)\n'
              '  _ = aes.gcm_seal(arena, "p", "", key[..], key[..12]) catch { return }\n'
              '  state := sha.init()\n  _ = state\n}\n')
    (hinted / 'main.dyn').write_text(source)
    fixed = run('fix', str(hinted))
    assert fixed.returncode != 0, (fixed.stdout, fixed.stderr)
    for message in (
            "error: module 'std/crypto/signature' was removed: use core/crypto/ed25519 or core/crypto/p256\n",
            "error: 'sig.ed25519_sign' moved to core/crypto/ed25519 as ed25519.sign: it returns no slice; "
            "on success the signature is destination[..64]\n",
            "error: 'aes.gcm_seal' moved to heap/crypto/aead as aead.seal: pass the cipher after the arena: "
            "aead.seal(arena, aead.Cipher.Aes256Gcm, plaintext, additional, key, nonce)\n",
            "error: 'sha.init' moved to core/crypto/sha512 as sha512.init: declare state: sha512.State (zero is an "
            "empty stream), or reset one with sha512.init(&state)\n"):
        assert message in fixed.stderr, (message, fixed.stderr)
    # Only the same-argument verify was rewritten.
    assert (hinted / 'main.dyn').read_text() == source.replace(
        'use mem "heap/mem"\n', 'use mem "heap/mem"\nuse "core/crypto/ed25519"\n').replace(
        'sig.ed25519_verify', 'ed25519.verify'), (hinted / 'main.dyn').read_text()

    # hkdf lost its unused scratch argument; an old call names the new arity.
    old_kdf = Path(temporary) / 'kdf'
    old_kdf.mkdir()
    (old_kdf / 'main.dyn').write_text('use kdf "core/crypto/kdf"\n\nfn main() {\n  out: [32]u8\n  scratch: [8]u8\n'
                                      '  kdf.hkdf(out[..], "salt", "key", "info", scratch[..]) catch {}\n}\n')
    checked = run('check', str(old_kdf))
    assert ("error: kdf.hkdf takes 4 arguments (destination: []u8, salt: []const u8, input_key_material: []const u8, "
            "info: []const u8), got 5") in checked.stderr, checked.stderr
print('PASS moved crypto modules and members: messages, dyn fix and digests')
