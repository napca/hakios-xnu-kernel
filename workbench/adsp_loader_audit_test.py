#!/usr/bin/env python3
"""Exercise the real read-only correspondence audit with synthetic boot fixtures."""
import gzip
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'boot/opencore'))
from Library import OcBootImageLib as B, OcDuetLib as D  # noqa: E402


class LoaderAudit(unittest.TestCase):
    def test_epoch_replay_and_strict_comparison(self):
        # Run the production script, replacing only the compiler and retained
        # image input. All parsing/configuration/equality checks remain real.
        with tempfile.TemporaryDirectory(prefix='loader-audit-', dir='/tmp') as tmp:
            tmp = Path(tmp)
            raw = bytearray(4096)
            raw[56:60] = b'ARMd'
            raw[D.CONFIG_AT:D.CONFIG_AT + 4] = b'ODCF'
            payload = B.payload([('loader.efi', b'fixture-loader'), ('kernel', b'fixture-kernel')])
            configured = D.configure(bytes(raw), (0x9d400000, 1080, 2246, 1080),
                                     len(payload), epoch=0x6b1c0464)
            shim = tmp / 'run.py'
            shim.write_text('''import pathlib, runpy, sys
sys.path.insert(0, sys.argv[1])
from Library import OcDuetLib as D
def build(out):
    out.write_bytes(pathlib.Path(sys.argv[2]).read_bytes())
    return out
D.build = build
runpy.run_path(sys.argv[3], run_name='__main__')
''')
            source = tmp / 'OpenDuet.bin'
            source.write_bytes(raw)
            image = tmp / 'boot.img'
            env = dict(os.environ, ADSP_BOOT_IMAGE=str(image))
            env.pop('ADSP_DUET_SOURCE', None)
            for label, change in (('match', None), ('code', 256), ('epoch', 136),
                                  ('epoch-high', 140), ('padding', 132),
                                  ('flags', 128), ('length', len(raw))):
                candidate = bytearray(configured)
                if change == len(raw):
                    source.write_bytes(raw + b'\0' * 4096)
                elif change is not None:
                    candidate[change] ^= 1
                blob = bytes(candidate) + payload
                image.write_bytes(B.android_image(gzip.compress(blob, mtime=0), 1))
                result = subprocess.run([sys.executable, str(shim), str(ROOT / 'boot/opencore'),
                                         str(source), str(ROOT / 'workbench/adsp_loader_image_test.py')],
                                        env=env, text=True, capture_output=True)
                with self.subTest(label=label):
                    if label in ('match', 'epoch', 'epoch-high'):
                        self.assertEqual(result.returncode, 0, result.stderr)
                        report = json.loads(result.stdout)
                        self.assertTrue(report['source_to_embedded_duet_exact_match'])
                        expected = 0x6b1c0464 ^ ({'epoch': 1, 'epoch-high': 1 << 32}.get(label, 0))
                        self.assertEqual(report['config']['epoch'], expected)
                        self.assertEqual(report['duet_config_format'], '<4sIQQQQIIIIQI4xQ')
                        self.assertEqual(report['duet_packer'], str(ROOT / 'boot/opencore/Library/OcDuetLib.py'))
                    else:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn('retained embedded OpenDuet differs', result.stderr)


if __name__ == '__main__':
    unittest.main()
