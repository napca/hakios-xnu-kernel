#!/usr/bin/env python3
"""Check the engine/bundle publication contract without touching an image."""
from pathlib import Path
import plistlib
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
engine = root / 'graphics/arcturus'
build = (root / 'darwin/userland/arcturus.sh').read_text()
stage = (root / 'darwin/userland/root26-darwin.sh').read_text()
bridge = (root / 'drivers/iokit/MiniIOMobileFramebuffer.cpp').read_text()
info = plistlib.loads((engine / 'runtime/ArcturusEngine.plist').read_bytes())
assert info['CFBundleExecutable'] == 'ArcturusEngine'
assert 'out/ios/libarcturus-engine.a MESA=1' in build
assert '"$M/runtime/ArcturusEngineCA.m"' in build
assert '"$M/runtime/ca_paths.c"' in build
assert 'pac_strip "$OBJ/ArcturusEngine"' in build
assert '"$LDID" -S "$OBJ/ArcturusEngine"' in build
assert 'ln -sfn ArcturusEngine.bundle "$T/lib/HakiosMetal.bundle"' in stage
assert 'elif [ -f "$OBJ/HakiosMetal" ]' not in stage
assert re.search(r'#define kAcceleratorPluginName\s+"HakiosMetal"', bridge)
assert re.search(r'#define kAcceleratorPluginClassName\s+"ArcturusDevice"', bridge)
assert 'board->gpu.model' in bridge
assert 'setProperty("ArcturusRenderer", "Adreno 642L' not in bridge
assert '@interface ArcturusDevice' in (engine / 'runtime/ArcturusEngineCA.m').read_text()
makefile = (engine / 'Makefile').read_text()
archive_rule = makefile[makefile.index('out/ios/libarcturus-engine.a:'):makefile.index('# (and the front end\'s archive, as the host tests:')]
assert 'validation/fixtures/null_fs_bc.hpp' in archive_rule
for script in ('arcturus.sh', 'root26-darwin.sh'):
    subprocess.run(['bash', '-n', str(root / 'darwin/userland' / script)], check=True)
# Exercise the production host-source binding when dependency trees are copied.
host_build = (engine / 'tools/mk-mesa-host.sh').read_text()
binding = host_build[host_build.index('if [ -L "$SRC/src/compiler/air" ]; then'):
                     host_build.index('if [ ! -x venv/bin/python3 ]; then')]
with tempfile.TemporaryDirectory(prefix='arcturus-air-binding-', dir='/tmp') as tmp:
    path = Path(tmp)
    source = path / 'mesa'
    link = source / 'src/compiler/air'
    link.parent.mkdir(parents=True)
    here = path / 'new-engine/tools'
    (here / 'mesa/air').mkdir(parents=True)
    link.symlink_to(path / 'previous-engine/air')
    command = ['bash', '-eu', '-c', f'SRC={source}\nHERE={here}\n' + binding]
    subprocess.run(command, check=True)
    assert link.resolve() == here / 'mesa/air'
    link.unlink()
    link.mkdir()
    (link / 'local-work').write_text('preserve')
    refused = subprocess.run(command, capture_output=True, text=True)
    assert refused.returncode != 0 and 'refusing to replace' in refused.stderr
    assert (link / 'local-work').read_text() == 'preserve'
print('Arcturus build/staging/publication contract: PASS (not a device test)')
