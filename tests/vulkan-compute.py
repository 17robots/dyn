#!/usr/bin/env python3
"""vendor/vulkan/compute: a compute pipeline from SPIR-V on a Vulkan device.

1. tests/vulkan-compute (c[i] = a[i] * b[i] + i over 4096 floats, three
   storage buffers, 64 invocations per workgroup) builds in debug and
   release; its SPIR-V words pass spirv-val when installed.
2. When a Vulkan loader is installed it runs on each driver found: Mesa's
   lavapipe (software, the CPU) when installed or named by
   DYN_TEST_VULKAN_ICD (an ICD .json), else the system's default device;
   every result is read back and checked. With no driver at all
   (VK_ICD_FILENAMES naming none), open fails with the loader's VkResult
   as Library(code) and the program reports it.
3. With the Vulkan headers installed, every structure's size matches
   vulkan_core.h (the binding pins the same sizes with #assert).

--regenerate rewrites tests/vulkan-compute/shader.dyn from
multiply_add.comp with glslc."""
import ctypes.util
import glob
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
BUILD = Path(os.environ.get('BUILD', ROOT / 'build')).resolve()
DYN = BUILD / 'dyn'
ENV = dict(os.environ, DYN_SDK=os.environ.get('DYN_SDK', str(ROOT)))
PROGRAM = ROOT / 'tests/vulkan-compute'
failures = []


def expect(condition, message):
    if not condition:
        failures.append(message)
        print('FAIL', message)


def run(*command, check=True, env=ENV, timeout=120):
    result = subprocess.run([str(c) for c in command], env=env, capture_output=True, text=True, timeout=timeout)
    if check and result.returncode:
        raise SystemExit(f'failed: {" ".join(map(str, command))}\n{result.stdout}{result.stderr}')
    return result


def regenerate():
    with tempfile.TemporaryDirectory() as directory:
        spirv = Path(directory) / 'shader.spv'
        run('glslc', '--target-env=vulkan1.0', '-O', PROGRAM / 'multiply_add.comp', '-o', spirv)
        data = spirv.read_bytes()
    words = struct.unpack(f'<{len(data) // 4}I', data)
    lines = ['// SPIR-V of multiply_add.comp (glslc --target-env=vulkan1.0 -O), written by',
             '// tests/vulkan-compute.py --regenerate; spirv-val accepts it.', f'shader: [{len(words)}]u32 = [']
    for i in range(0, len(words), 8):
        lines.append('  ' + ', '.join(f'0x{w:08x}' for w in words[i:i + 8]) + ',')
    lines.append(']')
    (PROGRAM / 'shader.dyn').write_text('\n'.join(lines) + '\n')


def words():
    text = (PROGRAM / 'shader.dyn').read_text()
    return [int(w, 16) for w in text[text.index('= [') + 3:text.rindex(']')].replace(',', ' ').split()]


LAYOUT = r'''
#include <stdio.h>
#include <vulkan/vulkan.h>
#define S(t) printf("%zu ", sizeof(t))
int main(void) {
  S(VkApplicationInfo); S(VkInstanceCreateInfo); S(VkQueueFamilyProperties); S(VkPhysicalDeviceMemoryProperties);
  S(VkDeviceQueueCreateInfo); S(VkDeviceCreateInfo); S(VkBufferCreateInfo); S(VkMemoryRequirements);
  S(VkMemoryAllocateInfo); S(VkShaderModuleCreateInfo); S(VkDescriptorSetLayoutBinding);
  S(VkDescriptorSetLayoutCreateInfo); S(VkPipelineLayoutCreateInfo); S(VkPipelineShaderStageCreateInfo);
  S(VkComputePipelineCreateInfo); S(VkDescriptorPoolCreateInfo); S(VkDescriptorSetAllocateInfo);
  S(VkDescriptorBufferInfo); S(VkWriteDescriptorSet); S(VkCommandPoolCreateInfo); S(VkCommandBufferAllocateInfo);
  S(VkCommandBufferBeginInfo); S(VkSubmitInfo); S(VkPhysicalDeviceProperties);
  printf("%zu %zu\n", offsetof(VkPhysicalDeviceProperties, deviceType), offsetof(VkPhysicalDeviceProperties, deviceName));
  return 0;
}
'''
# The binding's sizes (its #asserts), in LAYOUT's order, then deviceType and deviceName.
SIZES = [48, 64, 24, 520, 40, 72, 56, 24, 32, 40, 24, 32, 48, 48, 96, 40, 40, 24, 64, 24, 32, 32, 72, 824, 16, 20]


def lavapipe():
    """An ICD .json for lavapipe, or None."""
    named = os.environ.get('DYN_TEST_VULKAN_ICD')
    if named:
        return named
    for pattern in ('/usr/share/vulkan/icd.d/lvp_icd*.json', '/etc/vulkan/icd.d/lvp_icd*.json'):
        found = sorted(glob.glob(pattern))
        if found:
            return found[0]
    return None


if sys.argv[1:] == ['--regenerate']:
    regenerate()
    sys.exit(0)
with tempfile.TemporaryDirectory(prefix='dyn-vulkan-compute-') as directory:
    work = Path(directory)
    shader = words()
    expect(shader[0] == 0x07230203, 'shader.dyn holds SPIR-V')
    if shutil.which('spirv-val'):
        (work / 'shader.spv').write_bytes(struct.pack(f'<{len(shader)}I', *shader))
        run('spirv-val', '--target-env', 'vulkan1.0', work / 'shader.spv')
    loader = ctypes.util.find_library('vulkan')
    ran = []
    for mode in ([], ['--release']):
        program = work / f'compute{len(mode)}'
        if not loader:
            run(DYN, 'check', PROGRAM)
            break
        run(DYN, 'build', PROGRAM, '--output', program, *mode)
        icd = lavapipe()
        drivers = [('lavapipe', dict(ENV, VK_ICD_FILENAMES=icd))] if icd else []
        drivers.append(('default', ENV))
        for name, environment in drivers:
            out = run(program, env=environment).stdout
            if out.startswith('no vulkan device') and name == 'default':
                continue
            lines = out.splitlines()
            expect(len(lines) == 2 and lines[0].startswith('device ') and
                   lines[1] == 'dispatched 4096 invocations: c[1] 3 c[4095] 12285, 0 wrong', f'{name} {mode}: {out!r}')
            ran.append(lines[0])
        out = run(program, env=dict(ENV, VK_ICD_FILENAMES=str(work / 'none.json'))).stdout
        expect(out == 'no vulkan device: library error\n', f'no driver: {out!r}')
    headers = [p for p in ('/usr/include/vulkan/vulkan.h',) if Path(p).is_file()]
    if headers and shutil.which('cc'):
        (work / 'layout.c').write_text('#include <stddef.h>\n' + LAYOUT)
        run('cc', work / 'layout.c', '-o', work / 'layout')
        sizes = [int(v) for v in run(work / 'layout').stdout.split()]
        expect(sizes == SIZES, f'structure sizes {sizes} differ from the binding\'s {SIZES}')

if failures:
    sys.exit(1)
devices = '; '.join(dict.fromkeys(ran)) if ran else 'no Vulkan loader or device: built and checked only'
print(f'PASS vulkan compute: SPIR-V pipeline, three storage buffers, dispatch and readback ({devices})')
