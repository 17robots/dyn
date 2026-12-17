#!/usr/bin/env python3
"""Independent DNS wire goldens for arena result ownership; bounded, offline."""
import os
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT/'build'/'dyn-release')).resolve())


def name(text):
    return b''.join(bytes([len(label)]) + label.encode() for label in text.split('.')) + b'\0'


def rr(owner, kind, payload):
    return owner + struct.pack('!HHIH', kind, 1, 60, len(payload)) + payload


def packet(kind, records, flags=0x8180):
    return struct.pack('!6H', 7, flags, 1, len(records), 0, 0) + name('example.test') + struct.pack('!HH', kind, 1) + b''.join(records)


def literal(data):
    return '[' + ','.join(map(str, data)) + ']'


owner = b'\xc0\x0c'
a = rr(owner, 1, bytes([1, 2, 3, 4]))
b = rr(owner, 1, bytes([5, 6, 7, 8]))
v6 = rr(owner, 28, bytes(range(16)))
question_end = 12 + len(name('example.test')) + 4
cases = [
    ('multi_a', 4, packet(1, [a, b]), 2, None),
    ('multi_aaaa', 6, packet(28, [v6, rr(owner, 28, bytes(range(16, 32)))]), 2, None),
    ('cname_order', 4, packet(1, [rr(name('target.test'), 1, bytes([1,2,3,4])), rr(owner, 5, name('target.test'))]), 1, None),
    ('unrelated', 4, packet(1, [rr(name('other.test'), 1, bytes([9]*4)), a]), 1, None),
    ('zero', 4, packet(1, []), 0, None),
    ('zero_aaaa', 6, packet(28, []), 0, None),
    ('bad_question_kind', 4, packet(28, [a]), None, question_end - 4),
    ('bad_identifier', 4, bytes([0,8]) + packet(1, [a])[2:], None, 0),
    ('not_response', 4, packet(1, [a], 0x0180), None, 2),
    ('second_short', 4, packet(1, [a, b])[:-1], None, question_end + len(a)),
    ('second_aaaa', 6, packet(28, [v6, v6])[:-1], None, question_end + len(v6)),
    ('second_owner', 4, packet(1, [a, b'\xc0\xff']), None, question_end + len(a)),
    ('second_length', 4, packet(1, [a, rr(owner, 1, bytes(3))]), None, question_end + len(a)),
    ('second_alias', 4, packet(1, [a, rr(owner, 5, b'\xc0\xff')]), None, question_end + len(a)),
    ('short_header', 4, b'\0'*11, None, 11),
    ('bad_flags', 4, packet(1, [a], 0x8380), None, 2),
    ('nxdomain', 4, packet(1, [], 0x8183), None, 3),
    ('cycle', 4, packet(1, [rr(owner, 5, owner)]), None, None),
    ('conflicting_alias', 4, packet(1, [rr(owner, 5, name('one.test')), rr(owner, 5, name('two.test'))]), None, question_end + len(rr(owner, 5, name('one.test')))),
]
source = '''use dns "std/net/dns"
use io "core/io"
use testing "std/testing"
use "std/net/socket"
fn require(ok: bool) { if !ok { #panic("DNS result contract") } }
// The kinds of failure these fixtures meet; Ok when a call worked.
enum Kind { Ok, NotFound, PermissionDenied, AlreadyExists, InvalidInput, WouldBlock, Interrupted, Unsupported, Capacity, System }
fn kind_of(err: io.IoErr) Kind {
 case err {
  .NotFound => { return Kind.NotFound }
  .PermissionDenied => { return Kind.PermissionDenied }
  .AlreadyExists => { return Kind.AlreadyExists }
  .InvalidInput => { return Kind.InvalidInput }
  .WouldBlock => { return Kind.WouldBlock }
  .Interrupted => { return Kind.Interrupted }
  .Unsupported => { return Kind.Unsupported }
  .Capacity => { return Kind.Capacity }
  .System => { return Kind.System }
  .Library => { return Kind.System }
 }
}
struct Failure { kind: Kind, native: isize }
struct Status { failed: bool, failure: Failure }
fn record(status: *Status, err: io.IoErr) {
 if status.failed { return }
 status.failed = true
 status.failure = Failure{ kind: kind_of(err) }
 case err {
  .System(code) => { status.failure.native = code }
  .Library(code) => { status.failure.native = code }
  _ => {}
 }
}
// Status-shaped wrappers, so each case reads as one call and one check.
fn parse4(status: *Status, data: []const u8, id: u16, name: str) []dns.Ipv4 in region {
  empty: []dns.Ipv4
  result := dns.parse_ipv4(data, id, name) catch err {
    record(status, err)
    return empty
  }
  return result
}
fn parse6(status: *Status, data: []const u8, id: u16, name: str) []dns.Ipv6 in region {
  empty: []dns.Ipv6
  result := dns.parse_ipv6(data, id, name) catch err {
    record(status, err)
    return empty
  }
  return result
}
fn query4(status: *Status, name: str, id: u16) []u8 in region {
  empty: []u8
  result := dns.query_ipv4(name, id) catch err {
    record(status, err)
    return empty
  }
  return result
}
fn query6(status: *Status, name: str, id: u16) []u8 in region {
  empty: []u8
  result := dns.query_ipv6(name, id) catch err {
    record(status, err)
    return empty
  }
  return result
}
fn resolve4(status: *Status, name: str, server: *const socket.Ipv4Address, timeout: i64) []dns.Ipv4 in region {
  empty: []dns.Ipv4
  result := dns.resolve_ipv4(name, server, timeout) catch err {
    record(status, err)
    return empty
  }
  return result
}
fn resolve6(status: *Status, name: str, server: *const socket.Ipv4Address, timeout: i64) []dns.Ipv6 in region {
  empty: []dns.Ipv6
  result := dns.resolve_ipv6(name, server, timeout) catch err {
    record(status, err)
    return empty
  }
  return result
}
'''
for label, family, data, count, offset in cases:
    source += f'''fn case_{label}() {{
  data: [{len(data)}]u8 = {literal(data)}
  backing: [1024]u8
  region backing[..] {{
    prefix := #alloc([]u8, 3)
    prefix[0] = 42
    mark := testing.alloc_begin()
    status: Status
    result := parse{family}(&status, data[..], 7, "example.test")
'''
    if count is not None:
        source += f'    require(!status.failed && result.len == {count})\n'
        if count:
            if family == 4:
                source += '    require(result[0].a == 1 && result[0].d == 4)\n'
                if count == 2:
                    source += '    require(result[1].a == 5 && result[1].d == 8)\n'
            else:
                source += '    for i in 0..16 { require(result[0].bytes[i] == #cast(u8,i) && result[1].bytes[i] == #cast(u8,i+16)) }\n'
            source += '    require(testing.alloc_used(mark) > 0)\n'
        else:
            source += '    require(testing.alloc_used(mark) == 0)\n'
    else:
        source += '    require(status.failed && result.len == 0 && testing.alloc_used(mark) == 0)\n'
        if label == 'nxdomain':
            source += '    require(status.failure.kind == Kind.NotFound)\n'
        else:
            source += '    require(status.failure.kind == Kind.InvalidInput && status.failure.native == 0)\n'
    source += '    require(prefix[0] == 42)\n'
    source += '  }\n}\n'
data = packet(1, [a, b])
source += f'''fn aliases() {{
  backing: [1024]u8
  data: [{len(data)}]u8 = {literal(data)}
  region backing[..] {{
    server := socket.ipv4(127,0,0,1,53)
    mark0 := testing.alloc_begin()
    invalid4: Status
    invalid6: Status
    _ = resolve4(&invalid4, "", &server, 0)
    _ = resolve6(&invalid6, "", &server, 0)
    require(invalid4.failed && invalid6.failed && testing.alloc_used(mark0) == 0)
    // Borrowing a live prefix in the region is safe; output is after it.
    name_copy := #clone("example.test")
    borrowed: Status
    result := parse4(&borrowed, data[..], 7, name_copy)
    require(!borrowed.failed && result.len == 2)
    building: Status
    built4 := query4(&building, "example.test", 7)
    built6 := query6(&building, "example.test", 7)
    require(!building.failed && built4.len == 30 && built6.len == 30)
    require(built4[27] == 1 && built6[27] == 28)
    mark := testing.alloc_begin()
    bad: Status
    invalid := query4(&bad, "bad..name", 7)
    require(invalid.len == 0 && bad.failure.kind == Kind.InvalidInput && testing.alloc_used(mark) == 0)
  }}
}}
fn main() {{
'''
source += ''.join(f'  case_{case[0]}()\n' for case in cases) + '  aliases()\n}\n'
exhaustion = f'''use dns "std/net/dns"
fn main() {{
  data: [{len(data)}]u8 = {literal(data)}
  backing: [1]u8
  region backing[..] {{
    _ = dns.parse_ipv4(data[..], 7, "example.test") catch {{ return }}
  }}
}}
'''
with tempfile.TemporaryDirectory(prefix='dyn-dns-results-') as temporary:
    root = Path(temporary)
    project = root/'source'
    project.mkdir()
    for mode in ('--debug', '--release'):
        for label, program in (('goldens', source), ('exhaustion', exhaustion)):
            (project/'main.dyn').write_text(program)
            output = root/('program.exe' if os.name == 'nt' else 'program')
            subprocess.run([DYN, 'build', str(project), mode, '--no-cache', '--quiet', '--output', str(output)], check=True, timeout=90)
            result = subprocess.run([str(output)], capture_output=True, timeout=15)
            if label == 'goldens':
                assert result.returncode == 0, (mode, result.stdout, result.stderr)
            else:
                assert result.returncode != 0, (mode, 'region exhaustion did not panic')
                assert b'fixed buffer capacity exceeded' in result.stderr.lower(), (mode, result.stderr)
    print('PASS DNS region wire goldens/rollback/aliases/zero/exhaustion (debug/release)')
