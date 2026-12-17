#!/usr/bin/env python3
"""Independent arena-owned flags parsing contract, debug and release."""
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
SOURCE = '''use testing "std/testing"
use flags "heap/flags"
use strings "heap/strings"
use "core/bytes"
fn check(ok: bool, message: []const u8) { if !ok { #panic(message) } }
// A parse's value, or failed and its error.
struct Outcome { value: flags.Parsed, failed: bool, failure: flags.ArgsErr }
fn parse(options: []const flags.Option, arguments: []const str) Outcome in region {
  value := flags.parse(options, arguments) catch err { return Outcome{ failed: true, failure: err } }
  return Outcome{ value: value }
}
fn message(outcome: *const Outcome, text: str) bool {
  return outcome.failed && flags.message(outcome.failure) == text
}
fn unknown_at(outcome: *const Outcome, index: usize) bool {
  if !outcome.failed { return false }
  case outcome.failure {
    .UnknownOption(at) => { return at == index }
    _ => { return false }
  }
}
fn main() {
  zero_result := flags.Parsed{}
  check(zero_result.values.len == 0 && zero_result.positionals.len == 0, "zero result")
  backing: [4096]u8
  region backing[..] {
    prefix := #alloc([]u8, 3)
    prefix[0] = 91
    choices: [2]str = ["fast", "slow"]
    options: [5]flags.Option = [flags.bool_option("verbose", 'v'), flags.integer_option("count", 'n'), flags.float_option("ratio", 'r'), flags.choice_option("mode", 'm', choices[..]), flags.string_option("output", 'o')]
    options[3].default_value = "slow"
    output: [3]u8 = ['o', 'u', 't']
    positional: [3]u8 = ['s', 'r', 'c']
    args: [10]str = ["first", "-vvn-42", "--ratio=1.25e2", "-o", #cast(str, output[..]), #cast(str, positional[..]), "--count", "7", "--", "-v"]
    parsed := parse(options[..], args[..])
    check(!parsed.failed, "success")
    values := parsed.value.values
    check(values.len == 5 && values[0].occurrences == 2 && values[1].occurrences == 2, "occurrences")
    check(values[1].text == "7" && values[2].text == "1.25e2", "typed/last wins")
    check(values[3].occurrences == 0 && values[3].text == "slow", "default")
    check(parsed.value.positionals.len == 3 && parsed.value.positionals[0] == "first" && parsed.value.positionals[2] == "-v", "positional order/terminator")
    start := #cast(usize, &backing[0])
    check(#cast(usize, &values[0]) >= start && #cast(usize, &values[4]) < start + backing.len, "values owned by fixed region")
    check(#cast(usize, &parsed.value.positionals[0]) >= start && #cast(usize, &parsed.value.positionals[2]) < start + backing.len, "positionals owned by fixed region")
    output[0] = 'O'
    positional[0] = 'S'
    check(values[4].text[0] == 'O' && parsed.value.positionals[1][0] == 'S', "borrowed strings")
    mark := testing.alloc_begin()
    bad: [1]str = ["--unknown"]
    failure := parse(options[..], bad[..])
    check(message(&failure, "unknown option") && unknown_at(&failure, 0), "unknown diagnostic")
    check(failure.value.values.len == 0 && failure.value.positionals.len == 0 && testing.alloc_used(mark) == 0 && prefix[0] == 91, "failure rollback")
    region scratch {
      choice_args: [2]str = ["-m", "fast"]
      choice_result := parse(options[..], choice_args[..])
      check(!choice_result.failed && choice_result.value.values[3].occurrences == 1 && choice_result.value.values[3].text == "fast", "explicit choice")
    }
    bad[0] = "-n"
    missing := parse(options[..], bad[..])
    check(message(&missing, "missing value"), "missing")
    bad[0] = "--verbose=yes"
    unexpected := parse(options[..], bad[..])
    check(message(&unexpected, "unexpected value"), "bool value")
    for invalid in ["-nnope", "--ratio=bad", "--mode=other"] {
      bad[0] = invalid
      result := parse(options[..], bad[..])
      check(message(&result, "invalid value"), "invalid typed")
    }
    empty: [0]str
    options[3].default_value = "invalid"
    invalid_default := parse(options[..], empty[..])
    check(message(&invalid_default, "invalid value"), "invalid default")
    options[3].default_value = "fast"
    options[4].required = true
    required := parse(options[..], empty[..])
    check(message(&required, "missing required option"), "required")
    check(testing.alloc_used(mark) == 0, "all failures allocate nothing")
    none: [0]flags.Option
    tiny: [0]u8
    region tiny[..] {
      mark0 := testing.alloc_begin()
      result := parse(none[..], empty[..])
      check(!result.failed && result.value.values.len == 0 && result.value.positionals.len == 0 && testing.alloc_used(mark0) == 0, "empty")
    }
  }
}
'''
PANIC = '''use flags "heap/flags"
fn main() {
  storage: [1]u8
  region storage[..] {
    options: [1]flags.Option = [flags.bool_option("verbose", 'v')]
    arguments: [0]str
    _ = flags.parse(options[..], arguments[..]) catch { #panic("parse failed") }
  }
}
'''
with tempfile.TemporaryDirectory(prefix='dyn-flags-arena-') as temporary:
    project = Path(temporary)
    source = project / 'main.dyn'
    output = project / 'out'
    for release in (False, True):
        for body, panic in ((SOURCE, False), (PANIC, True),
                            (PANIC.replace("options: [1]flags.Option = [flags.bool_option(\"verbose\", 'v')]", 'options: [0]flags.Option').replace('arguments: [0]str', 'arguments: [1]str = ["file"]'), True)):
            source.write_text(body)
            subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet', '--output', str(output),
                            *(['--release'] if release else [])], cwd=ROOT, check=True, timeout=120)
            result = subprocess.run([str(output)], capture_output=True, text=True, timeout=20)
            if panic:
                assert result.returncode == 101 and 'fixed buffer capacity exceeded' in result.stderr, result.stderr
            else:
                assert result.returncode == 0, result.stderr
print('PASS flags region: typed/default/required/order/borrowing/ownership/rollback/exhaustion (debug/release)')
