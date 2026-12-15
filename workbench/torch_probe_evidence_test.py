#!/usr/bin/env python3
"""Strict parsing of flashlight probe observations; no hardware access."""
import importlib.util
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('evidence', ROOT / 'darwin/tools/torch_probe_evidence.py')
p = importlib.util.module_from_spec(spec)
spec.loader.exec_module(p)

STATE = 'torch_test: kernel state 0 of 1000 (read-only)\n'
HAS = 'torch_test: +[AVFlashlight hasFlashlight] 1\n'
DONE = 'torch_test: read-only probe complete; no light requested\n'


class ProbeEvidence(unittest.TestCase):
    def test_available_and_echoes(self):
        text = STATE + HAS + 'torch_test: available 1, overheated 0\n' + DONE
        prefixed = ''.join('[92.123456]: ' + line + '\n' for line in text.splitlines())
        padded = prefixed.replace('[92.', '[   92.')
        for data in (text, prefixed, padded, text + prefixed + padded):
            result = p.classify(data)
            self.assertEqual(result['result'], 'service_available')
            self.assertFalse(result['physical_led_qualified'])

    def test_absent_does_not_need_client(self):
        r = p.classify(STATE + HAS.replace('] 1', '] 0'))
        self.assertEqual(r['result'], 'capability_absent')
        self.assertFalse(r['completion_seen'])

    def test_unavailable_and_overheated(self):
        for pair, expected in [('0, overheated 0', 'service_unavailable'),
                               ('0, overheated 1', 'reported_overheated'),
                               ('1, overheated 1', 'reported_overheated')]:
            self.assertEqual(p.classify(STATE + HAS + 'torch_test: available ' + pair + '\n' + DONE)['result'], expected)

    def test_conflicting_capability_state_or_availability(self):
        text = STATE + HAS + 'torch_test: available 1, overheated 0\n' + DONE
        for extra in (HAS.replace('] 1', '] 0'), STATE.replace('state 0', 'state 1'),
                      'torch_test: available 0, overheated 0\n'):
            self.assertEqual(p.classify(text + extra)['result'], 'conflicting_or_nonprobe_records')

    def test_incomplete_failures_and_clipping(self):
        text = STATE + HAS + 'torch_test: available 1, overheated 0\n' + DONE
        for data in ('', HAS, text.replace(DONE, ''), text.replace(STATE, ''),
                     text.replace(HAS, HAS.rstrip() + 'other writer\n'),
                     text + 'torch_test: kernel state unavailable (invalid read)\n',
                     text.replace(STATE, STATE.replace('state 0', 'state 1001'))):
            self.assertEqual(p.classify(data)['result'], 'incomplete')

    def test_led_test_cannot_be_readonly_success(self):
        text = STATE + HAS + 'torch_test: available 1, overheated 0\n' + DONE
        for extra in ('torch_test: power on: yes (no error)\n', 'torch_test: level 1.00: set\n'):
            self.assertEqual(p.classify(text + extra)['result'], 'conflicting_or_nonprobe_records')

    def test_remote_creation_is_separate_from_cached_availability(self):
        text = STATE + HAS + 'torch_test: available 0, overheated 0\n' + DONE
        for line, outcome, state in (
            ('remote created; initial available 1, overheated 0; queried available 1', 'created', [1, 0, 1]),
            ('remote created; initial available 0, overheated 0; queried available 0', 'created', [0, 0, 0]),
            ('remote creation failed; no initial service state', 'creation_failed', None),
            ('remote probe skipped (class or ABI unavailable)', 'abi_unavailable', None),
        ):
            r = p.classify(text + 'torch_test: ' + line + '\n')
            self.assertEqual(r['result'], 'service_unavailable')
            self.assertEqual(r['remote_outcome'], outcome)
            self.assertEqual(r['remote_initial_and_queried_state'], state)
        self.assertIsNone(p.classify(text)['remote_outcome'])  # older capture stays valid

    def test_remote_conflicts_and_malformed_records(self):
        text = STATE + HAS + 'torch_test: available 0, overheated 0\n' + DONE
        good = 'torch_test: remote created; initial available 0, overheated 0; queried available 0\n'
        self.assertEqual(p.classify(text + good + good)['remote_outcome'], 'created')
        for extra in (good.replace('queried available 0', 'queried available 1'),
                      'torch_test: remote creation failed; no initial service state\n'):
            self.assertEqual(p.classify(text + good + extra)['result'], 'conflicting_or_nonprobe_records')
        for bad in (good.rstrip() + 'other writer\n', good.replace('initial available 0', 'initial available 2')):
            self.assertEqual(p.classify(text + bad)['result'], 'incomplete')
        self.assertEqual(p.classify(STATE + HAS.replace('] 1', '] 0') + good)['result'],
                         'conflicting_or_nonprobe_records')


if __name__ == '__main__':
    unittest.main()
