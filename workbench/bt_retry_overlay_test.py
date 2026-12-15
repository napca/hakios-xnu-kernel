#!/usr/bin/env python3
"""Exercise the production APFS overlay builder with a small independent fixture."""
from pathlib import Path
import hashlib
import importlib.util
import json
import plistlib
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'userland/userland'))
from build_bt_retry_overlay import build, digest
from bt_job_cache import BT_PATH


class Overlay(unittest.TestCase):
    def test_actual_apfs_builder_and_refusals(self):
        with tempfile.TemporaryDirectory(prefix='bt-overlay-', dir='/tmp') as tmp:
            base = Path(tmp)
            xpc = base / 'tree/System/Library/xpc'
            xpc.mkdir(parents=True)
            stock = dict(VersionNumber=7, LaunchDaemons={BT_PATH: dict(
                Label='com.apple.bluetoothd', ProgramArguments=['/usr/sbin/bluetoothd'],
                MachServices={'com.apple.bluetooth.xpc': True})}, AppExtensions={'keep': b'unchanged'})
            (xpc / 'launchd.plist').write_bytes(plistlib.dumps(stock))
            (xpc / 'extensions.plist').write_bytes(b'opaque unrelated bytes')
            image = base / 'system.apfs'
            subprocess.run([sys.executable, str(ROOT / 'tools/apfs/mkapfs.py'), '-o', str(image),
                            'System=' + str(base / 'tree')], check=True, capture_output=True)
            before = digest(image)
            header = hashlib.sha256(image.read_bytes()[:4096]).hexdigest()
            for sha, head in [('0' * 64, header), (before, '0' * 64)]:
                with self.assertRaises(AssertionError):
                    build(image, base / 'refused', sha, head, 600)
                self.assertFalse((base / 'refused').exists())
            result = build(image, base / 'overlay', before, header, 600)
            self.assertEqual(result['daemon_count'], 1)
            self.assertFalse(result['device_written'])
            self.assertEqual((base / 'overlay/xpc/extensions.plist').read_bytes(), b'opaque unrelated bytes')
            patched = plistlib.loads((base / 'overlay/xpc/launchd.plist').read_bytes())
            stock['LaunchDaemons'][BT_PATH].update(KeepAlive=False, ThrottleInterval=600)
            self.assertEqual(patched, stock)
            self.assertEqual(digest(image), before)
            with self.assertRaises(AssertionError):
                build(image, base / 'overlay', before, header, 600)
            self.assertEqual(json.loads((base / 'overlay/qualification.json').read_text()), result)


if __name__ == '__main__':
    unittest.main()
