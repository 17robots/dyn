#!/usr/bin/env python3
"""The direct checks on a function's own storage: returning `&local`, a slice of
a local array, a local that only ever holds such an address, and storing one
in a global are errors. Nothing follows values through branches, calls or
other locals."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
DYN=str(Path(os.environ.get('DYN','build/dyn')).resolve())

MESSAGE='the address of function-local storage'

class LocalAddress(unittest.TestCase):
    def test_direct_cases(self):
        cases=[
            ('fn bad() *i32 { x:i32=1\nreturn &x }',False),
            ('fn bad() []u8 { x:[8]u8\nreturn x[..] }',False),
            ('fn bad() *i32 { x:i32=1\np:=&x\nreturn p }',False),
            ('fn bad() []u8 { x:[8]u8\np:=x[..]\nreturn p }',False),
            ('saved: *i32\nfn bad() { x:i32=1\nsaved=&x }',False),
            ('struct H { p: *i32 }\nheld: H\nfn bad() { x:i32=1\nheld.p=&x }',False),
            ('fn good(input:*i32) *i32 { x:i32=1\np:=&x\np=input\nreturn p }',True),
            ('fn good(input:*i32) *i32 { x:i32=1\np:=&x\nq:=&p\nq.*=input\nreturn p }',True),
            ('fn good(input: []u8) []u8 { p:=input\nreturn p }',True),
            ('struct B { bad: []u8, good: []u8 } fn good(input: []u8) []u8 { x:[8]u8\nb:=B{bad:x[..],good:input}\nreturn b.good }',True),
            ('fn good(c: bool, inp: *i32) *i32 { x: i32 = 1\n p := &x\n if c { p = inp } else { p = inp }\n return p }',True),
        ]
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'main.dyn'
            for source,valid in cases:
                path.write_text(source+'\nfn main() {}\n')
                result=subprocess.run([DYN,'check',directory,'--no-cache'],capture_output=True,text=True)
                with self.subTest(source=source):
                    self.assertEqual(result.returncode,0 if valid else 1,result.stderr)
                    if not valid: self.assertIn(MESSAGE, result.stderr)

if __name__=='__main__':
    unittest.main()
