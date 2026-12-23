#!/usr/bin/env python3
"""Repeated expensive loop constants use registers; pressure rematerializes them."""
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT/'build/dyn-release')).resolve())
LIMIT = 1844674407370955161
INPUTS = ('', '0', '9', '1844674407370955160', '1844674407370955161',
          '1844674407370955165', '18446744073709551615',
          '18446744073709551616', '999999999999999999999999999')
SOURCE = '''use "std/console"
pub fn guarded(s:[]const u8) u64 {
  value:u64=0
  for digit in s {
    d:=#cast(u64,digit-48)
    if value>1844674407370955161 { return 18446744073709551615 }
    if value==1844674407370955161 && d>5 { return 18446744073709551615 }
    value=(value*10+d)
  }
  return value
}
callback:fn([]const u8) u64=guarded
fn main() {
CHECKS
  console.print("CONSTANT PASS\\n")
}
'''

# This constructs intervals directly so the fallback test deterministically
# exercises eviction, rather than depending on a source program's allocation.
HARNESS = r'''
#include "backend/ssa_internal.h"
int main(void) {
 static BackendContext ctx; Ssa s={0}; SsaAlloc alloc={0};
 uint32_t order[]={0}; SsaBlock block={0}; SsaValue values[40]; SsaValLink links[40]; SsaLive live[40];
 memset(values,0,sizeof(values));
 s.ctx=&ctx; s.values=values; s.val_links=links; s.value_count=40; s.blocks=&block; s.block_count=1;
 ssa_block_init_values(&block); block.control=-1;
 alloc.s=&s; alloc.order=order; alloc.n=1; alloc.live=live;
 for(unsigned i=0;i<40;i++) {
  values[i].cls=SC_INT; live[i].hint=-1;
  values[i].a=values[i].b=values[i].c=-1;
  live[i].start=2*i; live[i].end=1000-i;
  values[i].op=i?SO_ADD:SO_CONST;
  ssa_block_append(&s,0,i);
 }
 values[0].retain_constant=true; ssa_set_aux(&s,&values[0],INT64_C(1844674407370955161));
 if(!ssa_allocate(&alloc)) return 1;
 if(ssa_reg(&s,0)>=0 || ssa_slot(&s,0)>=0 || values[0].retain_constant || ssa_located(&s, &values[0])) return 2;
 /* No free register and no useful eviction: reject the constant outright. */
 for(unsigned i=0;i<40;i++) {
  live[i].start=2*i; live[i].end=1000+i;
  values[i].op=i==39?SO_CONST:SO_ADD; values[i].retain_constant=i==39;
 }
 alloc.spill_slots=0;
 if(!ssa_allocate(&alloc)) return 3;
 if(ssa_reg(&s,39)>=0 || ssa_slot(&s,39)>=0 || values[39].retain_constant || ssa_located(&s, &values[39])) return 4;
 /* A repeatedly used long-lived parameter must survive cold temporaries. */
 for(unsigned i=0;i<40;i++) {
  live[i].start=2*i; live[i].end=1000-i;
  values[i].op=i?SO_ADD:SO_PARAM; values[i].retain_constant=false;
  values[i].a=i?0:-1; values[i].b=values[i].c=-1;
 }
 alloc.spill_slots=0;
 if(!ssa_allocate(&alloc)) return 5;
 if(ssa_reg(&s,0)<0 || ssa_slot(&s,0)>=0) return 6;
 /* Among retained wide constants under pressure, a heavily used constant
    survives eviction ahead of a lightly used one. */
 memset(values,0,sizeof(values));
 ssa_block_init_values(&block);
 for(unsigned i=0;i<13;i++) {
  values[i].cls=SC_INT; live[i].hint=-1;
  values[i].a=values[i].b=values[i].c=-1;
  live[i].start=2*i; live[i].end=200;
  if(i==0||i==1) {
   values[i].op=SO_CONST; values[i].retain_constant=true;
   ssa_set_aux(&s,&values[i],INT64_C(0x101010101010101)*(i+1));
  } else {
   values[i].op=SO_ADD; values[i].a=i==2?0:1; values[i].b=1;
  }
  ssa_block_append(&s,0,i);
 }
 live[1].end=210; /* longer span, but many more uses */
 s.value_count=13;
 alloc.spill_slots=0;
 if(!ssa_allocate(&alloc)) return 7;
 if(ssa_reg(&s,1)<0 || ssa_reg(&s,0)>=0) return 8;
 return 0;
}
'''


def main():
    if platform.machine().lower() not in ('x86_64', 'amd64') or not shutil.which('objdump'):
        print('SKIP loop constants: requires x86-64 and objdump')
        return
    with tempfile.TemporaryDirectory(prefix='dyn-loop-constants-') as directory:
        work = Path(directory)
        checks = []
        for text in INPUTS:
            expected = min(int(text or '0'), (1 << 64)-1)
            checks.append(f'if callback("{text}")!={expected} {{ #panic("constant boundary") }}')
        (work/'main.dyn').write_text(SOURCE.replace('CHECKS', '\n'.join(checks)))
        for mode, flags in (('ssa', ['--release', '--opt-level', '3']), ('debug', ['--debug'])):
            env = dict(os.environ, DYN_SDK=str(ROOT))
            binary = work/mode
            build = subprocess.run([DYN, 'build', str(work), *flags,
                                    '--no-cache', '--quiet', '--opt-remarks', '--output', str(binary)],
                                   env=env, text=True, capture_output=True, timeout=120)
            assert build.returncode == 0, build.stderr
            result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=10)
            assert result.returncode == 0 and result.stdout == 'CONSTANT PASS\n', result
            if mode == 'ssa':
                assert re.search(r'remark: guarded: SSA code generation,', build.stderr), build.stderr
                asm = subprocess.check_output(['objdump', '-d', '-Mintel', str(binary)], text=True, timeout=20)
                body = re.search(r'<(?:[^>]*_)?guarded>:\n(.*?)(?=\n\n|\Z)', asm, re.S)
                assert body, 'guarded symbol missing'
                loads = re.findall(r'movabs\s+\w+,0x1999999999999999\b', body[1])
                assert len(loads) == 1, body[1]
            print(f'PASS loop constants {mode}: {len(INPUTS)} overflow boundaries', flush=True)

        cc = shlex.split(os.environ.get('CC', 'cc'))
        if not cc or not shutil.which(cc[0]) or platform.system() != 'Linux':
            print('SKIP deterministic constant eviction: requires Linux and CC')
            return
        (work/'allocator.c').write_text(HARNESS)
        subprocess.run([*cc, '-std=c11', '-D_POSIX_C_SOURCE=200809L', '-O1',
                        '-ffunction-sections', '-fdata-sections', '-I'+str(ROOT/'src'),
                        str(work/'allocator.c'),
                        str(ROOT/'src/backend/ssa_regalloc.c'),
                        str(ROOT/'src/backend/ssa_opt.c'),
                        str(ROOT/'src/backend/ssa_build.c'),
                        str(ROOT/'src/backend/ssa_loop.c'),
                        str(ROOT/'src/backend/ssa_driver.c'),
                        '-Wl,--gc-sections', '-pthread', '-lm',
                        '-o', str(work/'allocator')], check=True, timeout=120)
        subprocess.run([str(work/'allocator')], check=True, timeout=10)
        print('PASS deterministic constant eviction and rejected-allocation rematerialization', flush=True)


if __name__ == '__main__':
    main()
