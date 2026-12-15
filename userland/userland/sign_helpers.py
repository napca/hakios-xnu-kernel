#!/usr/bin/env python3
"""Ad-hoc sign RAM-image Mach-O helpers, preserving their existing entitlements.

The development kernel's existing mini-AMFI policy recognizes CS_ADHOC as
platform; no launchd or kernel check is changed. This is not production trust.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import plistlib
import struct
import subprocess
import tempfile


def signature_flags(data):
    if data[:4] != b'\xcf\xfa\xed\xfe':
        raise ValueError('expected little-endian Mach-O64')
    pos = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        cmd, size = struct.unpack_from('<II', data, pos)
        if size < 8 or pos + size > len(data):
            raise ValueError('invalid load command')
        if cmd == 0x1d:
            off, length = struct.unpack_from('<II', data, pos + 8)
            blob = data[off:off + length]
            magic, total, count = struct.unpack_from('>III', blob)
            if magic != 0xfade0cc0 or total > len(blob):
                raise ValueError('invalid signature superblob')
            for i in range(count):
                slot, rel = struct.unpack_from('>II', blob, 12 + i * 8)
                if slot == 0:
                    magic, length, version, flags = struct.unpack_from('>IIII', blob, rel)
                    if magic != 0xfade0c02 or rel + length > total:
                        raise ValueError('invalid CodeDirectory')
                    return flags
            raise ValueError('signature missing CodeDirectory')
        pos += size
    return None


def sign_tree(root, ldid):
    report = []
    for path in sorted(root.rglob('*')):
        if path.is_symlink() or not path.is_file():
            continue
        with path.open('rb') as f:
            if f.read(4) != b'\xcf\xfa\xed\xfe':
                continue
        before = path.read_bytes()
        flags = signature_flags(before)
        if flags is not None and flags & 2:
            continue
        entitlement_bytes = (subprocess.run([ldid, '-e', str(path)], capture_output=True,
                                            check=True).stdout if flags is not None else b'')
        entitlements = plistlib.loads(entitlement_bytes) if entitlement_bytes.strip() else None
        with tempfile.TemporaryDirectory(prefix='helper-entitlements-',
                                          dir='/tmp' if Path('/tmp').is_dir() else None) as tmp:
            ent = Path(tmp) / 'entitlements.plist'
            ent.write_bytes(entitlement_bytes)
            subprocess.run([ldid, '-Cadhoc', '-S' + str(ent) if entitlements is not None else '-S', str(path)], check=True)
        after = path.read_bytes()
        if not (signature_flags(after) or 0) & 2:
            raise ValueError(f'{path}: signer did not set CS_ADHOC')
        new_ent = subprocess.run([ldid, '-e', str(path)], capture_output=True, check=True).stdout
        if (plistlib.loads(new_ent) if new_ent.strip() else None) != entitlements:
            raise ValueError(f'{path}: entitlements changed')
        report.append({'path':'/' + str(path.relative_to(root)), 'old_flags':flags,
                       'new_flags':signature_flags(after), 'entitlements_preserved':True,
                       'before_sha256':hashlib.sha256(before).hexdigest(),
                       'after_sha256':hashlib.sha256(after).hexdigest()})
    return report


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path)
    parser.add_argument('--ldid', default=os.environ.get('LDID', 'ldid'))
    args = parser.parse_args()
    print(json.dumps(sign_tree(args.root, args.ldid), indent=2))
