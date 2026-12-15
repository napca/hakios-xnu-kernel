#!/usr/bin/env python3
"""Compact identity admission: production packer rejects raw/malformed inputs."""
import importlib.util
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'boot/opencore'))
from Library import OcBootImageLib as B
from Platform.OpenCore import OpenCoreBoot as boot

spec = importlib.util.spec_from_file_location('mkidentity', ROOT / 'arch/arm64/boot/mkidentity.py')
identity = importlib.util.module_from_spec(spec)
spec.loader.exec_module(identity)


def fixture():
    return identity.blob('test-soc', (1080, 2246, 2), [
        ('root', [('model', b'fixture\0')]), ('product', [('name', b'test\0')]),
        ('haptics', []), ('camera', [('flash', struct.pack('<I', 1))])])


class IdentityPayload(unittest.TestCase):
    def test_generated_blob(self):
        B.validate_identity(fixture())

    def test_loader_limits_and_property_padding(self):
        def blob(count=1, length=0):
            return identity.blob('test', (1, 1, 4), [
                (name, [(f'p{i}', b'x' * length) for i in range(count)])
                for name in ('root', 'product', 'haptics', 'camera')])

        B.validate_identity(blob(count=128))
        with self.assertRaises(B.ImageError):
            B.validate_identity(blob(count=129))
        # Start 40 bytes below 32 KiB, then reach the exact ceiling.
        maximum = blob(length=8128)
        self.assertEqual(len(maximum), 32728)
        # Grow just the final value to the exact size ceiling, preserving structure.
        data = bytearray(maximum)
        struct.pack_into('<I', data, len(data) - 8128 - 4, 8168)
        data.extend(b'x' * 40)
        struct.pack_into('<I', data, 8, len(data))
        self.assertEqual(len(data), 32768)
        B.validate_identity(bytes(data))
        data.extend(b'x' * 4)
        struct.pack_into('<I', data, 8, len(data))
        with self.assertRaises(B.ImageError):
            B.validate_identity(bytes(data))
        for length in range(1, 5):
            B.validate_identity(blob(length=length))
        for offset in (12, 72):
            data = bytearray(fixture())
            data[offset] = 0
            with self.assertRaises(B.ImageError):
                B.validate_identity(bytes(data))

    def test_invalid_structures(self):
        good = fixture()
        mutations = [b'', b'IDNT', bytes(234920), good + b'\0', good[:-1]]
        for offset, value in ((0, 0), (4, 2), (8, 72), (44, 0), (48, 0),
                              (52, 0), (52, 5), (56, 0), (60, 129), (104, 0xffffffff)):
            data = bytearray(good)
            struct.pack_into('<I', data, offset, value)
            mutations.append(bytes(data))
        for start, end in ((12, 44), (72, 104)):
            data = bytearray(good)
            data[start:end] = b'x' * (end - start)
            mutations.append(bytes(data))
        for data in mutations:
            with self.subTest(length=len(data), prefix=data[:12]):
                with self.assertRaises(B.ImageError):
                    B.validate_identity(data)

    def test_packer_boundary_no_device_or_efi_writes(self):
        with tempfile.TemporaryDirectory(dir='/tmp') as tmp:
            efi = Path(tmp)
            for name in ('kernel', 'loader', 'root'):
                (efi / name).write_bytes(name.encode())
            config = {'Kernel': {'Path': 'kernel', 'RootImage': 'root', 'Identity': 'identity',
                                 'Resident': '', 'BootLogo': ''},
                      'Booter': {'Loader': {'Path': 'loader'}},
                      'Misc': {'Debug': {'ReturnAfter': 300}, 'Security': {'AllowFlashWrite': False}}}
            with patch.object(boot.C, 'validate', return_value=([], [])), \
                 patch.object(boot.C, 'load', return_value=config), \
                 patch.object(boot.C, 'ramdisk_of', return_value=efi / 'root'), \
                 patch.object(boot.C, 'boot_args', return_value=['-v']), \
                 patch.object(boot.C, 'arguments', side_effect=lambda args, _: args):
                for data in (bytes(234920), b'IDNT', fixture()):
                    (efi / 'identity').write_bytes(data)
                    before = {p.name: p.read_bytes() for p in efi.iterdir()}
                    if data == fixture():
                        packed = dict(B.payload_entries(boot.payload_of(efi)))
                        self.assertEqual(packed['identity'], data)
                        self.assertIn(b'loader_return_after=300', packed['cmdline'])
                    else:
                        with self.assertRaises(boot.Stop):
                            boot.payload_of(efi)
                    self.assertEqual(before, {p.name: p.read_bytes() for p in efi.iterdir()})


if __name__ == '__main__':
    unittest.main()
