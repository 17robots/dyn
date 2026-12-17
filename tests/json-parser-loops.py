#!/usr/bin/env python3
"""Mutable JSON scalar loops: grammar, byte classification, offsets and rollback."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve()
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
ENV.pop('DYN_NO_SSA', None)


def quote(data):
    return '"' + ''.join('\\x%02x' % byte for byte in data) + '"'


valid = [b'0', b'-0', b'1', b'-1', b'10', b'1234567890', b'0.0', b'-0.0',
         b'1.25', b'1e0', b'1E+9', b'1e-9', b'-1.2E+3',
         b'18446744073709551615', b'-9223372036854775808',
         b'1e309', b'1e-309', b'9007199254740991.5']
# Exact cursor positions independently specified at the rejected syntax byte.
invalid = [(b'', 0), (b' ', 1), (b'-', 1), (b'+1', 0), (b'.1', 0),
           (b'01', 1), (b'-01', 2), (b'1.', 2), (b'1e', 2), (b'1e+', 3),
           (b'1e-', 3), (b'1.e2', 2), (b'1e.2', 2), (b'--1', 1),
           (b'1..0', 2), (b'1e++2', 3), (b'1 2', 2), (b'0x1', 1),
           (b'\t- \r', 4), (b' [1,] ', 4), (b'{"a":1,}', 7)]
grammar = re.compile(rb'-?(?:0|[1-9][0-9]*)(?:\.[0-9]+)?(?:[eE][+-]?[0-9]+)?')
assert all(grammar.fullmatch(raw) for raw in valid)
assert all(not grammar.fullmatch(raw) for raw, _ in invalid)
checks = []
for index, raw in enumerate(valid):
    checks.append('''    region {
      raw: str = %s
      result := parse(raw)
      require(result.code == 0 && result.root.kind == json.Kind.Number, "numeric kind %d")
      require(result.root.text == raw, "numeric exact token %d")
      state := json.tokenizer(raw)
      token := json.next_token(&state)
      require(token.kind == json.TokenKind.Number && token.offset == 0 && token.text == raw && state.offset == raw.len, "numeric tokenizer %d")
      require(json.next_token(&state).kind == json.TokenKind.End, "numeric end")
    }''' % (quote(raw), index, index, index))
for index, (raw, offset) in enumerate(invalid):
    checks.append('''    region {
      result := parse(%s)
      require(result.code != 0 && result.offset == %d && result.code == 1, "failure offset %d")
      require(json.is_missing(result.root) && result.root == &json.Nil, "failure stub %d")
    }''' % (quote(raw), offset, index, index))
# These malformed numeric tokens fail as a whole; tokenizer resumes one byte
# after their starts, rather than retaining number()'s internal failure cursor.
for raw in [b'-', b'1.', b'1e', b'1e+', b'1e-', b'1.e2', b'1e.2']:
    checks.append('''    if true {
      state := json.tokenizer(%s)
      token := json.next_token(&state)
      require(token.kind == json.TokenKind.Invalid && token.offset == 0 && state.offset == 1 && token.text.len == 1, "invalid tokenizer progress")
    }''' % quote(raw))
source = '''use json "heap/encoding/json"
fn require(ok: bool, message: str) { if !ok { #panic(message) } }
// code: 0 parsed, 1 Invalid, 2 TooLarge; a failed parse leaves the missing root.
struct Parsed { root: *const json.Value, offset: usize, code: u8 }
fn parse(source: str) Parsed in region {
  root := json.parse(source) catch err {
    case err {
      .Invalid(at) => { return Parsed{ root: &json.Nil, offset: at, code: 1 } }
      .TooLarge(at) => { return Parsed{ root: &json.Nil, offset: at, code: 2 } }
      .Unsupported(at) => { return Parsed{ root: &json.Nil, offset: at, code: 2 } }
    }
  }
  return Parsed{ root: root }
}
fn main() {
  region {
    _ = #alloc([]u8, 7)
    for item in 0..256 {
      region {
        byte := #cast(u8, item)
        accepted := byte == 32 || byte == 9 || byte == 10 || byte == 13
        data: [5]u8 = [byte, 'n', 'u', 'l', 'l']
        result := parse(#cast(str, data[..]))
        require((result.code == 0) == accepted, "all-byte whitespace acceptance")
        state := json.tokenizer(#cast(str, data[..]))
        token := json.next_token(&state)
        if accepted {
          require(result.root.kind == json.Kind.Null && token.kind == json.TokenKind.Null && token.offset == 1 && state.offset == 5, "whitespace token advancement")
          ending := json.next_token(&state)
          require(ending.kind == json.TokenKind.End && ending.offset == 5 && state.offset == 5, "whitespace EOF advancement")
        } else {
          require(token.offset == 0 && json.is_missing(result.root), "non-whitespace does not skip")
        }
        suffix: [5]u8 = ['n', 'u', 'l', 'l', byte]
        result = parse(#cast(str, suffix[..]))
        require((result.code == 0) == accepted, "all-byte trailing whitespace")
        numeric: [2]u8 = ['1', byte]
        result = parse(#cast(str, numeric[..]))
        decimal := byte >= '0' && byte <= '9'
        require((result.code == 0) == (accepted || decimal), "all-byte numeric continuation")
        if result.code == 0 {
          expected_width: usize = 1
          if decimal { expected_width = 2 }
          require(result.root.text.len == expected_width, "numeric continuation width")
        }
      }
    }
''' + '\n'.join(checks) + '''
    region {
      whitespace := #alloc([]u8, 262144)
      for i in 0..whitespace.len { whitespace[i] = 32 }
      whitespace[131071] = '0'
      region {
        result := parse(#cast(str, whitespace))
        require(result.code == 0 && result.root.text == "0", "large whitespace bounds")
      }
      whitespace[131071] = 32
      region {
        result := parse(#cast(str, whitespace))
        require(result.code != 0 && result.offset == whitespace.len, "all whitespace EOF bounds")
      }
    }
    region {
      digits := #alloc([]u8, 65536)
      for i in 0..digits.len { digits[i] = '9' }
      region {
        result := parse(#cast(str, digits))
        require(result.code == 0 && result.root.text.len == digits.len && result.root.text == #cast(str, digits), "large number bounds")
      }
      digits[digits.len-1] = '.'
      region {
        result := parse(#cast(str, digits))
        require(result.code != 0 && result.offset == digits.len, "large fraction EOF bounds")
      }
    }
  }
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-json-parser-loops-') as temporary:
    work = Path(temporary)
    project = work / 'main'
    project.mkdir()
    (project / 'main.dyn').write_text(source)
    for mode in ('--debug', '--release'):
        for tree in (False, True):
            env = dict(ENV)
            if tree:
                env['DYN_NO_SSA'] = '1'
            output = work / ('out.exe' if os.name == 'nt' else 'out')
            subprocess.run([str(DYN), 'build', str(project), '--no-cache', '--quiet',
                            '--output', str(output), mode], cwd=ROOT, env=env,
                           check=True, timeout=120)
            subprocess.run([str(output)], env=env, check=True, timeout=30)
            print('PASS JSON parser loops', mode[2:], 'tree' if tree else 'default',
                  '256 byte classifications, numeric grammar, exact offsets, rollback and large bounds')
