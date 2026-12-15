#!/usr/bin/env python3
"""Preamble retry phase/word regression on an in-tree private-memory fixture."""
from pathlib import Path
import os
import re
import subprocess

root = Path(__file__).resolve().parents[1] / 'graphics/arcturus'
env = dict(os.environ, ARCTURUS_ENGINE_PHASES='1', ARCTURUS_ENGINE_LISTING='0')
env.pop('ARCTURUS_ENGINE_CACHE', None)
env.pop('ARCTURUS_ENGINE_CACHE_SEED', None)
result = subprocess.run([str(root / 'out/host-mesa/sweep'), '-a', 'out/host/kernels/tri_pvt_fs.bc'],
                        cwd=root, env=env, capture_output=True, text=True, check=True)
text = result.stdout + result.stderr
assert len(re.findall(r'^phase: air_to_nir\s', text, re.M)) == 1, text
assert text.count('preamble retry translation copy') == 1, text
for phase in ('ir3_finalize_nir', 'ir3_nir_post_finalize', 'ir3_compile_shader_nir', 'fillKernel, fillStage'):
    assert len(re.findall(r'^phase: ' + re.escape(phase) + r'\s', text, re.M)) == 2, text
assert '96 instruction words (fnv b0c5804201070fce), 512 bytes of private memory' in text, text
print(text, end='')
print('Preamble retry: one translation, two complete backend attempts, unchanged machine words PASS')
