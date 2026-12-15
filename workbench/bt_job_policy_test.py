#!/usr/bin/env python3
"""Bluetooth retry containment: cache identity, deep preservation and refusal."""
import copy
from pathlib import Path
import plistlib
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'userland/userland'))
from bt_job_cache import BT_PATH, patch_cache
from bt_job_policy import contain_retries


class BluetoothPolicy(unittest.TestCase):
    def setUp(self):
        self.job = dict(Label='com.apple.bluetoothd', ProgramArguments=['/usr/sbin/bluetoothd'],
                        MachServices={'com.apple.bluetooth.xpc': True,
                                      'com.apple.BTAudioHALPlugin.xpc': {'ResetAtClose': True}},
                        UserName='mobile', PublishesEvents=['com.apple.bluetooth.connections'])
        self.cache = dict(VersionNumber=7, AppExtensions={'unchanged': b'opaque'},
                          LaunchDaemons={BT_PATH: self.job,
                                         '/other.plist': {'Label': 'other', 'KeepAlive': True}})

    def test_exact_change_and_input_unchanged(self):
        before = copy.deepcopy(self.cache)
        result = plistlib.loads(patch_cache(plistlib.dumps(self.cache), 600))
        expected = copy.deepcopy(self.cache)
        expected['LaunchDaemons'][BT_PATH].update(KeepAlive=False, ThrottleInterval=600)
        self.assertEqual(result, expected)
        self.assertEqual(before, self.cache)

    def test_no_nested_aliases(self):
        result = contain_retries(self.job, 600)
        result['MachServices'].clear()
        self.assertTrue(self.job['MachServices'])

    def test_existing_stricter_interval_retained(self):
        self.job['ThrottleInterval'] = 1800
        self.assertEqual(contain_retries(self.job, 600)['ThrottleInterval'], 1800)

    def test_invalid_intervals(self):
        for value in (True, False, None, '600', 600.0, -1, 0, 29, 3601):
            with self.subTest(value=value), self.assertRaises(ValueError):
                contain_retries(self.job, value)
        for value in (30, 3600):
            self.assertEqual(contain_retries(self.job, value)['ThrottleInterval'], value)

    def test_invalid_job(self):
        for change in ({'Label': 'com.apple.bluetoothuserd'}, {'Program': '/fake'},
                       {'ProgramArguments': []}, {'MachServices': {}},
                       {'ThrottleInterval': True}, {'ThrottleInterval': -1}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                contain_retries(dict(self.job, **change), 600)

    def test_missing_duplicate_or_wrong_path(self):
        for jobs in ({}, {'/other.plist': self.job},
                     {BT_PATH: self.job, '/duplicate.plist': self.job},
                     {BT_PATH: dict(self.job, Label='other')}):
            with self.subTest(jobs=jobs), self.assertRaises(ValueError):
                patch_cache(plistlib.dumps(dict(self.cache, LaunchDaemons=jobs)), 600)

    def test_invalid_cache(self):
        for cache in ([], {}, {'LaunchDaemons': []}):
            with self.subTest(cache=cache), self.assertRaises(ValueError):
                patch_cache(plistlib.dumps(cache), 600)


if __name__ == '__main__':
    unittest.main()
