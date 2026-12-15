#!/usr/bin/env python3
"""Check production GMEM write-mode classification, with strict enum UBSan."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'graphics/arcturus/src/compiler.cpp').read_text()
body = source[source.index('bool derefMayWriteDeviceMemory('):source.index('bool writesMemoryOf(')]
# A minimal NIR type model, not a shader compiler. The compiler-enabled Metal
# suite separately exercises the full production traversal and AIR compilation.
harness = r'''
#include <cassert>
#include <cstdio>
enum nir_variable_mode {
    nir_var_mem_ssbo = 1 << 9,
    nir_var_mem_global = 1 << 20,
    nir_var_all = (1 << 21) - 1,
};
struct nir_deref_instr { nir_variable_mode modes; };
'''
# Check the modeled bits against the pinned NIR definition when available;
# the full compiler-enabled suite uses the real Mesa structures and constants.
mesa = Path(os.environ.get('MESA_SRC', str(root.parent / 'xnu-12377-hakios-deps/build/mesa-host/mesa-25.0.7')))
nir = mesa / 'src/compiler/nir/nir.h'
if nir.exists():
    import re
    text = nir.read_text()
    for name, bit in [('nir_var_mem_ssbo', 9), ('nir_var_mem_global', 20)]:
        assert re.search(rf'{name}\s*=\s*\(1 << {bit}\)', text), name
    assert re.search(r'nir_num_variable_modes\s*=\s*21', text)

harness += body + r'''
int main(int argc, char**) {
    if (argc > 1) {
        nir_deref_instr zero{static_cast<nir_variable_mode>(0)};
        (void)derefMayWriteDeviceMemory(&zero);
        return 1;
    }
    for (unsigned mask = 1; mask <= unsigned(nir_var_all); ++mask) {
        nir_deref_instr deref{static_cast<nir_variable_mode>(mask)};
        const bool expected = ((mask >> 9) & 1) || ((mask >> 20) & 1);
        assert(derefMayWriteDeviceMemory(&deref) == expected);
    }
    std::puts("2097151 nonzero mode masks: device/global and mixed-mode intersection PASS");
}
'''
with tempfile.TemporaryDirectory(prefix='metal-nir-modes-', dir='/tmp') as tmp:
    path = Path(tmp)
    src = path / 'test.cpp'
    src.write_text(harness)
    for name, flags in [('normal', []), ('sanitized', ['-fsanitize=address,undefined',
                                                     '-fno-sanitize-recover=all'])]:
        exe = path / name
        subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-O1', '-g',
                        '-Wall', '-Wextra', '-Werror', *flags, str(src), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
        # Zero is representable as an enum but invalid as a deref's mode set.
        failed = subprocess.run([str(exe), 'zero'], capture_output=True, text=True)
        assert failed.returncode < 0 and 'Assertion' in failed.stderr, failed.stderr
print('Metal production NIR mode helper: normal/strict ASan+UBSan and zero-mode assertion PASS')
