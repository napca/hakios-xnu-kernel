#!/usr/bin/env python3
"""Offline tests of the exact flashlight-mode delta; no hardware access."""
import importlib.util
from pathlib import Path
import unittest
import hashlib


ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('peripherals', ROOT / 'darwin/tools/poco_peripherals.py')
p = importlib.util.module_from_spec(spec)
spec.loader.exec_module(p)

BASELINE = (
    '-v ufs_oops_log=1 loader_oops_final=1 loader_return_after=300 root_apfs=ufs_darwin '
    'ufs_write=1 var_apfs=mount var_store=1 var_store_settings=1 legacy_system_id=1 '
    'torch=2 torch_secs=2 torch_max_s=2 usb=1 audio=0 adsp=0 wifi=0 wifi_lx=0 modem=0 '
    'cpus=8 adreno_speed=4 bt=2 epoch=1796997708'
)


class FlashlightProfile(unittest.TestCase):
    def test_readonly_probe_exact_delta(self):
        jobs = (b'/hakios/bin/var_store watch 60 &\n'
                b'/hakios/bin/var_persist_test verify\nsleep 200\n'
                b'/hakios/bin/var_persist_test verify\n'
                b'/hakios/bin/var_store save\n/bin/ps -A\n')
        sha = lambda data: hashlib.sha256(data).hexdigest()
        changed = p.flashlight_probe_jobs(jobs)
        self.assertEqual(changed.count(b'torch_test --probe\n'), 1)
        self.assertEqual(changed.count(b'var_persist_test verify\n'), 2)
        before = {'/etc/rc.jobs': sha(jobs), '/bin/torch_test': sha(b'old'), '/sbin/init': 'unchanged'}
        after = {**before, '/etc/rc.jobs': sha(changed), '/bin/torch_test': sha(b'helper')}
        self.assertEqual(len(p.verify_flashlight_probe_delta(before, after, jobs, changed, b'helper')), 2)
        for bad in ({**after, '/extra': 'bad'}, {**after, '/sbin/init': 'bad'}, before):
            with self.assertRaises(AssertionError):
                p.verify_flashlight_probe_delta(before, bad, jobs, changed, b'helper')
        for bad in (jobs + b'extra\n', changed, jobs.replace(b'verify', b'seed')):
            with self.assertRaises(ValueError):
                p.flashlight_probe_jobs(bad)

    def test_only_mode_changes(self):
        before = BASELINE.split()
        after = p.flashlight_control_profile(BASELINE).split()
        self.assertEqual(len(before), len(after))
        self.assertEqual([(a, b) for a, b in zip(before, after) if a != b], [('torch=2', 'torch=3')])
        self.assertIn('torch_max_s=2', after)

    def test_reject_unsafe_or_unqualified_inputs(self):
        for arg in BASELINE.split()[:-4]:
            with self.subTest(missing=arg), self.assertRaises(ValueError):
                p.flashlight_control_profile(' '.join(a for a in BASELINE.split() if a != arg))
        for old, new in (
            ('torch=2', 'torch=3'), ('torch_max_s=2', 'torch_max_s=0'),
            ('loader_return_after=300', 'loader_return_after=0'),
            ('var_apfs=mount', 'var_apfs=format'), ('usb=1', 'usb=2'),
            ('audio=0', 'audio=1'), ('adsp=0', 'adsp=1'),
            ('wifi=0', 'wifi=2'), ('modem=0', 'modem=1'),
            ('ufs_oops_log=1', 'ufs_oops_log=0'),
        ):
            with self.subTest(replacement=new), self.assertRaises(ValueError):
                p.flashlight_control_profile(BASELINE.replace(old, new))

    def test_duplicate_arguments_fail_closed(self):
        for extra in ('torch=2', 'torch=0', 'modem=0', 'var_apfs=format', '-v'):
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                p.flashlight_control_profile(BASELINE + ' ' + extra)


if __name__ == '__main__':
    unittest.main()
