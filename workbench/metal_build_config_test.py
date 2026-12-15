#!/usr/bin/env python3
"""Run production Make rules with fake tools; never alter real build outputs."""
from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
plugin = root / 'graphics/arcturus'
with tempfile.TemporaryDirectory(prefix='metal-build-config-', dir='/tmp') as tmp:
    tree = Path(tmp)
    for name in ('Makefile', 'tools/compiler.mk', 'tools/kernels.mk'):
        target = tree / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(plugin / name, target)
    core = re.search(r'^CORE\s*=\s*(.+)$', (plugin / 'Makefile').read_text(), re.M)[1].split()
    for name in [*core, 'src/fake_gpu.cpp', 'src/iokit_transport.cpp', 'include/arcturus-engine/test.hpp',
                 'validation/fixtures/null_fs_bc.hpp']:
        target = tree / name
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text('// private build dependency test\n')
    (tree / 'mesa.a').write_bytes(b'mesa version one')
    tool = tree / 'fake-tool'
    tool.write_text('''#!/usr/bin/env python3
from pathlib import Path
import json, os, sys
args = sys.argv[1:]
with open(os.environ['METAL_BUILD_TEST_LOG'], 'a') as log:
    log.write(json.dumps(args) + '\\n')
if '-c' in args:
    Path(Path(args[args.index('-c') + 1]).stem + '.o').write_bytes(b'object')
else:
    Path(args[0]).write_bytes(b'archive')
''')
    tool.chmod(0o755)
    env = dict(os.environ, METAL_BUILD_TEST_LOG=str(tree / 'commands.jsonl'))
    base = ['make', '--no-print-directory', '-s', 'out/ios/libarcturus-engine.a',
            f'IOS_CXX={tool}', f'IOS_AR={tool}', 'IOS_MESA_DEFS=-DTEST',
            f'ARCTURUS_ENGINE_IOS_MESA_LIBS={tree / "mesa.a"}', 'MESA=1']

    def build(arch='arm64e', extra=''):
        before = len((tree / 'commands.jsonl').read_text().splitlines()) if (tree / 'commands.jsonl').exists() else 0
        subprocess.run([*base, f'IOS_ARCH={arch}', *([f'IOS_CXXFLAGS={extra}'] if extra else [])],
                       cwd=tree, env=env, check=True)
        return len((tree / 'commands.jsonl').read_text().splitlines()) - before

    steps = len(core) + 3  # all core files, fake GPU, transport, archiver
    assert build() == steps
    stamp = tree / 'out/ios/obj/build-config'
    original = stamp.read_bytes()
    assert build() == 0
    assert stamp.read_bytes() == original
    assert build(arch='arm64') == steps
    assert build(arch='arm64') == 0
    assert build(arch='arm64', extra='-O0 -DOTHER') == steps
    assert build(arch='arm64', extra='-O0 -DOTHER') == 0
    # Change a linked compiler archive; the embedded content-derived key changes.
    (tree / 'mesa.a').write_bytes(b'mesa version two')
    assert build() == steps
    assert stamp.read_bytes() != original
    assert build() == 0
    # Even an archive rebuild with identical bytes must invalidate the core.
    archive = tree / 'out/ios/libarcturus-engine.a'
    old = archive.stat().st_mtime_ns - 10_000_000_000
    os.utime(archive, ns=(old, old))
    assert build() == steps
    assert build() == 0
    # The production null fragment shader is compiled into c_api.cpp.
    embedded = tree / 'validation/fixtures/null_fs_bc.hpp'
    embedded.write_text('// updated embedded null fragment shader\n')
    assert build() == steps
    assert build() == 0
print('Metal iOS build: initial/no-op, architecture, flags, Mesa key, archive and embedded shader dependency PASS')
