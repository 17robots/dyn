#!/usr/bin/env python3
"""{x} in print templates: lowercase hexadecimal of an integer's bits at its
width, through heap/io, heap/fmt and core/strings, debug and release, on the
host and riscv64 bare metal (QEMU, when installed); a non-integer prints
{!spec 'x' on bool: true} from a template made at run time; dyn vet counts {x} as
a hole and names the non-integer."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
SOURCE = '''use "std/console"
use "core/fmt"
use "core/strings"

fn main() {
  console.println("0x{x} {x} {x} {x} {x} {} {{x}}", #cast(u64, 0x1f40), #cast(u8, 255), #cast(i8, -1), #cast(i32, -2),
             #cast(u64, 0), 10)
  two_hex: str = "{x}|{x}"
  console.println(two_hex, true, #cast(usize, 0xffffffff))
  buffer: [64]u8
  b := fmt.buffer(buffer[..])
  fmt.print(&b, "[{x}]", #cast(u16, 0xbeef))
  fmt.write_hex(&b, #cast(i64, -1))
  console.println("{}", b.data[..b.length])
  scratch: [256]u8
  region scratch[..] {
    console.println("{}", strings.format("<{x}>", #cast(u32, 3054)))
  }
}
'''
EXPECTED = '0x1f40 ff ff fffffffe 0 10 {x}\n{!spec \'x\' on bool: true}|ffffffff\n[beef]ffffffffffffffff\n<bee>\n'


def run(*command, check=True, timeout=120):
    result = subprocess.run([str(c) for c in command], env=ENV, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, text=True, timeout=timeout)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}')
    return result


with tempfile.TemporaryDirectory(prefix='dyn-format-hex-') as temporary:
    work = Path(temporary)
    app = work / 'app'
    app.mkdir()
    (app / 'main.dyn').write_text(SOURCE)
    for mode in ([], ['--release']):
        out = work / ('host-release' if mode else 'host')
        run(DYN, 'build', app, '--quiet', '--no-cache', '--output', out, *mode)
        assert run(out).stdout == EXPECTED, run(out).stdout
        image = work / ('rv-release.elf' if mode else 'rv.elf')
        run(DYN, 'build', app, '--target', 'riscv64-none', '--quiet', '--no-cache', '--output', image, *mode)
        if shutil.which('qemu-system-riscv64'):
            result = run('qemu-system-riscv64', '-machine', 'virt', '-bios', 'none', '-nographic',
                         '-kernel', image, check=False, timeout=20)
            assert result.stdout.replace('\r', '') == EXPECTED, result.stdout
    (app / 'main.dyn').write_text('use "std/console"\n\nfn main() {\n  console.println("{x} {}", 1)\n}\n')
    assert run(DYN, 'check', app, check=False).returncode == 0
    vetted = run(DYN, 'vet', app, check=False)
    assert vetted.returncode and 'format template has 2 holes but the call passes 1 value' in vetted.stdout, vetted.stdout
    (app / 'main.dyn').write_text('use "std/console"\n\nfn main() {\n  console.println("{x}", true)\n}\n')
    vetted = run(DYN, 'vet', app, check=False)
    assert vetted.returncode and "format spec '{x}' needs an integer, but the value is bool" in vetted.stdout, vetted.stdout
print('PASS {x} hexadecimal in io, fmt and strings templates on the host and riscv64 bare metal')
