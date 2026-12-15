#!/usr/bin/env python3
"""Exercise the production signer on native unsigned and entitled helpers."""
import argparse
import importlib.util
from pathlib import Path
import plistlib
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('tree', type=Path)
parser.add_argument('ldid')
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('sign', root/'userland/userland/sign_helpers.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
with tempfile.TemporaryDirectory(prefix='helper-sign-test-', dir='/tmp') as tmp:
    tree = Path(tmp)
    for name in ('sbin/init', 'bin/aks_restore'):
        shutil.copyfile(args.tree/name, tree/Path(name).name)
    (tree/'plain.txt').write_text('not a Mach-O')
    (tree/'symlink').symlink_to('init')
    assert module.signature_flags((tree/'init').read_bytes()) is None
    assert module.signature_flags((tree/'aks_restore').read_bytes()) == 0
    before = subprocess.check_output([args.ldid, '-e', str(tree/'aks_restore')])
    report = module.sign_tree(tree, args.ldid)
    assert len(report) == 2
    assert all(r['new_flags'] & 2 and r['entitlements_preserved'] for r in report)
    assert (tree/'plain.txt').read_text() == 'not a Mach-O'
    assert (tree/'symlink').is_symlink()
    after = subprocess.check_output([args.ldid, '-e', str(tree/'aks_restore')])
    assert plistlib.loads(before) == plistlib.loads(after)
    assert plistlib.loads(after)['com.apple.keystore.device'] is True
    assert module.sign_tree(tree, args.ldid) == []
print('10 native helper signing/entitlement/idempotence cases passed')
