#!/usr/bin/env python3
"""Exercise the production host-bitcode rules without Mesa or retained outputs."""
from pathlib import Path
from concurrent.futures import ThreadPoolExecutor
import os
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
plugin = root / 'graphics/arcturus'
with tempfile.TemporaryDirectory(prefix='metal-host-bitcode-', dir='/tmp') as tmp:
    tree = Path(tmp)
    for name in ('Makefile', 'tools/compiler.mk', 'tools/kernels.mk', 'tools/llvm-as.py'):
        target = tree / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(plugin / name, target)
    (tree / 'tools/kernels').mkdir()
    (tree / 'tools/kernels/test.ll').write_text('; private test IR\n')
    (tree / 'validation/fixtures').mkdir(parents=True)
    fixture = tree / 'validation/fixtures/test_air.hpp'
    fixture.write_text('// retained expectation\n')
    tool = tree / 'fake-llvm-as'
    tool.write_text('''#!/usr/bin/env python3
from pathlib import Path
import os, sys
if '--version' in sys.argv:
    print('LLVM version ' + os.environ['TEST_LLVM_VERSION'])
else:
    with open('assemblies', 'a') as log: log.write('assembled\\n')
    Path(sys.argv[sys.argv.index('-o')+1]).write_bytes(b'private bitcode')
    if os.environ.get('TEST_LLVM_FAIL'): sys.exit(1)
''')
    tool.chmod(0o755)
    (tree / 'Makefile').write_text('''include tools/kernels.mk
.PHONY: test
test: out/host/kernels/test.bc validation/fixtures/test_air.hpp
''')
    env = dict(os.environ, TEST_LLVM_VERSION='21.1.0')

    def make(tool_path=tool, version='21.1.0', success=True):
        env['TEST_LLVM_VERSION'] = version
        done = subprocess.run(['make', '--no-print-directory', 'test', f'LLVM_AS={tool_path}'],
                              cwd=tree, env=env, capture_output=True, text=True)
        assert (done.returncode == 0) == success, done.stdout + done.stderr
        return done

    make()
    stamp = tree / 'out/host/kernels/build-config'
    original = stamp.read_bytes()
    make()
    assert (tree / 'assemblies').read_text().splitlines() == ['assembled']
    assert stamp.read_bytes() == original
    make(version='21.1.1')
    assert len((tree / 'assemblies').read_text().splitlines()) == 2
    before = (tree / 'out/host/kernels/test.bc').read_bytes()
    failed = make(version='23.1.5', success=False)
    assert 'LLVM 21' in failed.stderr
    assert (tree / 'out/host/kernels/test.bc').read_bytes() == before
    make(tool_path=tree / 'missing-tool', success=False)
    # A failing assembler may have written bytes: never replace a valid output.
    env['TEST_LLVM_FAIL'] = '1'
    failed = make(version='21.1.2', success=False)
    assert (tree / 'out/host/kernels/test.bc').read_bytes() == before
    assert not list((tree / 'out/host/kernels').glob('test.bc.*'))
    del env['TEST_LLVM_FAIL']
    # Independent host builds share bitcode paths. Stamp/output temporary names
    # must be private even when several make invocations start together.
    env['TEST_LLVM_VERSION'] = '21.1.3'
    def concurrent_make(_):
        return subprocess.run(['make', '--no-print-directory', 'test', f'LLVM_AS={tool}'],
                              cwd=tree, env=env, capture_output=True, text=True)
    with ThreadPoolExecutor(max_workers=8) as workers:
        for done in workers.map(concurrent_make, range(8)):
            assert done.returncode == 0, done.stdout + done.stderr
    assert '21.1.3' in stamp.read_text()
    assert (tree / 'out/host/kernels/test.bc').read_bytes() == before
    assert not list((tree / 'out/host/kernels').glob('build-config.*'))
    assert fixture.read_text() == '// retained expectation\n'
    # An available Mesa tree must not turn test dependencies into fixture writes.
    mesa = tree / 'mesa'
    mesa.mkdir()
    (mesa / 'build.ninja').write_text('')
    done = subprocess.run(['make', '-n', 'test', f'LLVM_AS={tool}', f'MESA_BUILD={mesa}'],
                          cwd=tree, env=env, capture_output=True, text=True, check=True)
    assert 'ir3_compiler' not in done.stdout and 'ir3-kernel --chip-id' not in done.stdout
    # The real top-level Makefile must retain embedded bitcode headers as well.
    shutil.copy2(plugin / 'Makefile', tree / 'Makefile')
    embedded = tree / 'validation/fixtures/test_bc.hpp'
    embedded.write_text('// retained embedded bitcode\n')
    os.utime(embedded, (1, 1))
    done = subprocess.run(['make', '-n', 'validation/fixtures/test_bc.hpp', f'MESA_BUILD={mesa}'],
                          cwd=tree, env=env, capture_output=True, text=True, check=True)
    assert 'bc-header.py' not in done.stdout
    assert embedded.read_text() == '// retained embedded bitcode\n'
    # Auto selection prefers the named LLVM 21 over a newer default llvm-as.
    shutil.copy2(tool, tree / 'llvm-as-21')
    env['PATH'] = str(tree) + os.pathsep + env['PATH']
    env['TEST_LLVM_VERSION'] = '21.1.0'
    done = subprocess.run(['python3', 'tools/llvm-as.py', '--identity'], cwd=tree,
                          env=env, capture_output=True, text=True, check=True)
    assert str(tree / 'llvm-as-21') in done.stdout
print('Metal host bitcode: LLVM 21 selection/override, version rejection, no-op/rebuild, concurrent/failed writer atomicity and retained fixtures PASS')
