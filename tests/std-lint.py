#!/usr/bin/env python3
"""Independent source fixtures for the syntactic std API lint."""
import contextlib
import importlib.util
import io
from pathlib import Path
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location('std_lint', ROOT / 'tools/std-lint.py')
LINT = importlib.util.module_from_spec(SPEC)
with contextlib.redirect_stdout(io.StringIO()) as IMPORT_OUTPUT:
    SPEC.loader.exec_module(LINT)


class StdLint(unittest.TestCase):
    def check_source(self, source, relative='fixture.dyn'):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(source)
            return LINT.check(path)

    def test_import_has_no_scan(self):
        self.assertEqual(IMPORT_OUTPUT.getvalue(), '')

    def test_multiline_and_original_lines(self):
        problems = self.check_source('''// heading
pub
fn copy_into(
    callback: fn(fn(u8) bool, usize) bool,
    out: *u8,
) usize {
}

pub fn find_item(
    value: usize,
)
    isize
{
}
''')
        self.assertEqual([line for line, _ in problems], [2, 2, 9])
        self.assertIn('copy_into: caller-buffer', problems[0][1])
        self.assertIn('out parameter', problems[1][1])
        self.assertIn('returns isize', problems[2][1])

    def test_nested_parameters_are_not_outer_parameters(self):
        self.assertEqual(self.check_source('''pub fn visit(
 callback: fn(out: *u8, nested: fn(storage: *u8) bool) bool
) bool {}
pub fn visit_size() usize {}
'''), [])

    def test_comments_and_quoted_fake_declarations(self):
        problems = self.check_source('''/* pub fn fake_into(out: *u8) isize {}
 /* nested */ still comment */
const text = "pub fn quoted_into(out: *u8) isize {}"
const escaped = "\\\" pub fn escaped_into() {}"
// pub fn line_into() {}
pub /* explanation */ fn real_into(
 callback: fn(u8 /* ) */, fn(u8) bool) bool,
 output: /* pointer */ *u8
) {}
''')
        self.assertEqual([line for line, _ in problems], [6, 6])
        self.assertTrue(all('real_into:' in message for _, message in problems))

    def test_size_and_count_companions(self):
        problems = self.check_source('''pub fn encode(
 storage: []u8, callback: fn(u8) bool
) usize {}
pub fn encode_size() usize {}
pub fn encode_count() usize {}
pub fn unrelated_size() usize {}
pub fn plain(value: usize) usize {}
pub fn plain_count() usize {}
''')
        self.assertEqual([line for line, _ in problems], [4, 5])

    def test_narrow_heuristics_and_actual_miss(self):
        problems = self.check_source('''pub fn allowed(target: *u8, out: usize) isize {}
pub fn find_ok() usize {}
pub fn actual_into() {}
pub fn find_missing() isize {}
pub fn output_value(output: *u8) {}
''')
        self.assertEqual([line for line, _ in problems], [3, 4, 5])

    def test_only_fixed_c_string_adapter_name_is_exempt(self):
        source = 'pub fn string_into(destination: []u8, source: []const u8) StringResult {}\n'
        self.assertEqual(self.check_source(source, 'heap/c/c.dyn'), [])
        for relative in ('heap/c/raw.dyn', 'std/c/c.dyn', 'heap/other/c.dyn', 'myheap/c/c.dyn',
                         'heap/c/nested/c.dyn', 'heap/c/c.dyn.extra'):
            with self.subTest(relative=relative):
                self.assertEqual(len(self.check_source(source, relative)), 1)
        for name in ('strings_into', 'string_other_into', 'wrapper_into'):
            with self.subTest(name=name):
                self.assertEqual(len(self.check_source(source.replace('string_into', name),
                                                       'heap/c/c.dyn')), 1)
        # Exempting the fixed adapter name must not exempt its other diagnostics.
        problems = self.check_source('pub fn string_into(out: *u8) {}\n', 'heap/c/c.dyn')
        self.assertEqual(len(problems), 1)
        self.assertIn('out parameter', problems[0][1])

    def test_only_raw_abi_bindings_in_os_and_c_are_exempt(self):
        source = '''pub extern fn find_raw_into "native_symbol"(
 out: *u8, callback: fn(u8) bool
) isize
pub fn wrapper_into(out: *u8) {}
'''
        for relative in ('std/os/raw.dyn', 'heap/c/raw.dyn'):
            with self.subTest(relative=relative):
                self.assertEqual([line for line, _ in self.check_source(source, relative)], [4, 4])
        self.assertEqual([line for line, _ in self.check_source(source, 'std/other/raw.dyn')],
                         [1, 1, 1, 4, 4])

    def test_short_name_is_the_safe_one(self):
        problems = self.check_source('''pub fn get(m: *Map, key: u64) u64 {}
pub fn get_ref(m: *Map, key: u64) *u64 {}
pub fn make_with(seed: u64) Map {}
pub fn make_borrowing_with(seed: u64) Map {}
pub fn lone_ref(m: *Map) *u64 {}
pub fn copy_unchecked(m: *Map) {}
pub fn read_unsafe(m: *Map) {}
pub fn deref(m: *Map) *u64 {}
''')
        self.assertEqual([line for line, _ in problems], [6, 7])
        self.assertIn('plain form copy', problems[0][1])
        self.assertIn('name the risk', problems[1][1])

    def test_growing_containers_name_addresses_ref(self):
        source = '''pub fn upsert(m: *Map, key: u64) *u64 {}
pub fn get(m: *Map, key: u64) u64 {}
pub fn get_ref(m: *Map, key: u64) *u64 {}
'''
        self.assertEqual([line for line, _ in self.check_source(source, 'heap/container/map/map.dyn')], [1])
        self.assertEqual(self.check_source(source, 'heap/container/pool/pool.dyn'), [])

    def test_container_reads_return_copies(self):
        source = '''pub fn get(p: *Pool, h: Handle) *u64 {}
pub fn get_ref(p: *Pool, h: Handle) *u64 {}
pub fn peek(r: *Ring) *u64 {}
pub fn arena(p: *Pool, h: Handle) *Arena {}
'''
        problems = self.check_source(source, 'heap/container/pool/pool.dyn')
        self.assertEqual([line for line, _ in problems], [1, 3])
        self.assertIn('get_ref', problems[0][1])
        self.assertEqual(self.check_source(source, 'core/container/list/list.dyn'), [])


if __name__ == '__main__':
    unittest.main()
