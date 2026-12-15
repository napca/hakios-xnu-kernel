#!/usr/bin/env python3
"""Host-only tiny-image round trip for the installed system packaging tool."""
from pathlib import Path
import importlib.util
import json
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools/apfs'))
import mkapfs

spec = importlib.util.spec_from_file_location('package', ROOT / 'darwin/tools/package-system-helpers.py')
package = importlib.util.module_from_spec(spec); spec.loader.exec_module(package)
def main():
  with tempfile.TemporaryDirectory(prefix='system-package-', dir='/tmp') as tmp:
    d = Path(tmp); system = d / 'tree'; helpers = d / 'helpers'; programs = d / 'programs'
    for path in (system / 'sbin', system / 'hakios', system / 'private/preboot', helpers / 'fw', helpers / 'sbin', helpers / 'etc', helpers / 'lib', programs):
        path.mkdir(parents=True, exist_ok=True)
    (system / 'sbin/launchd').write_bytes(b'old stage0')
    (system / 'sbin/launchd.darwin').write_bytes(b'Apple launchd retained')
    (system / 'data').write_bytes(b'unchanged\n' * 4096)
    (helpers / 'fw/a630_gmu.bin').write_bytes(b'early firmware')
    (helpers / 'sbin/init').write_bytes(b'old init')
    (helpers / 'lib/ArcturusEngine').write_bytes(b'qualified plugin')
    (helpers / 'lib/HakiosMetal').symlink_to('ArcturusEngine')
    for n in ('init', 'stage0system', 'stage0installed'): (programs / n).write_bytes(n.encode())
    # A non-root owner must survive APFS -> packaging -> APFS, not become the host uid.
    root = mkapfs.read_tree(str(system)); root.children['data'].uid = 501; root.children['data'].gid = 501
    package.build(d / 'system.apfs', 'System', root, True)
    package.build(d / 'helpers.apfs', 'Helpers', mkapfs.read_tree(str(helpers)), True)
    argv = [sys.executable, str(ROOT / 'darwin/tools/package-system-helpers.py'), '--system', str(d / 'system.apfs'),
            '--system-tree', str(system), '--helpers', str(d / 'helpers.apfs'), '--programs', str(programs), '--output', str(d / 'output')]
    subprocess.run(argv, check=True)
    report = json.loads((d / 'output/result.json').read_text())
    assert report['all_source_and_output_bytes_verified'] and not report['phone_written'] and not report['full_data_persistence']
    rows = package.image_inventory(d / 'output/system-installed.apfs')
    assert rows['/data']['uid'] == 501 and rows['/data']['gid'] == 501
    assert rows['/hakios/lib/HakiosMetal']['target'] == 'ArcturusEngine'
    early = package.image_inventory(d / 'output/bootstrap.apfs')
    assert '/fw/a630_gmu.bin' in early and '/hakios/lib/ArcturusEngine' not in early
    assert subprocess.run(argv, capture_output=True).returncode != 0, 'Never overwrite an output directory'
    (system / 'data').write_bytes(b'mutated host input')
    argv[-1] = str(d / 'bad-output')
    assert subprocess.run(argv, capture_output=True).returncode != 0, 'Reject mismatching source bytes'
    print('Installed-system packaging round trip, ownership, links, firmware and refusal checks PASS')

if __name__ == '__main__':
    main()
