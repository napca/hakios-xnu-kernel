#!/usr/bin/env python3
"""Build a RAM-only xpc overlay from the exact installed read-only system image.

Only bluetoothd's KeepAlive/ThrottleInterval change. Requires caller-supplied
full image and APFS-header hashes; does not access a device, mutate the system
image, remove services or create a substitute Bluetooth implementation.
"""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import sys

from bt_job_cache import BT_PATH, patch_cache

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/apfs'))
import apfs


def digest(path):
    with path.open('rb') as src:
        return hashlib.file_digest(src, 'sha256').hexdigest()


def build(image, output, image_sha, header_sha, seconds):
    assert not output.exists(), 'Never replace prior evidence'
    assert digest(image) == image_sha, 'System image hash mismatch'
    with image.open('rb') as src:
        assert hashlib.sha256(src.read(4096)).hexdigest() == header_sha
    container = apfs.Container(str(image))
    try:
        volume = apfs.pick_volume(container, None)
        found = volume.lookup('/System/Library/xpc')
        assert found
        files = {}
        for name, fid, kind in volume.dir_entries(found[0]):
            assert name not in ('.', '..') and '/' not in name and kind == 8
            node = volume.inode(fid)
            assert node.is_reg and node.size < 16 * 1024 * 1024
            files[name] = node.contents()
        original = files['launchd.plist']
        modified = patch_cache(original, seconds)
        stock = plistlib.loads(original)
        result = plistlib.loads(modified)
        job = result['LaunchDaemons'][BT_PATH]
        expected = plistlib.loads(original)
        expected['LaunchDaemons'][BT_PATH].update(KeepAlive=False, ThrottleInterval=job['ThrottleInterval'])
        assert result == expected and len(result['LaunchDaemons']) == len(stock['LaunchDaemons'])
        assert container.blocks.cksum_bad == 0
    finally:
        container.close()
    output.mkdir()
    (output / 'xpc').mkdir()
    hashes = {}
    for name, data in files.items():
        after = modified if name == 'launchd.plist' else data
        (output / 'xpc' / name).write_bytes(after)
        hashes[name] = dict(before_sha256=hashlib.sha256(data).hexdigest(),
                            sha256=hashlib.sha256(after).hexdigest(), bytes=len(after))
    report = dict(system_image=str(image.resolve()), system_image_sha256=image_sha,
                  system_header_sha256=header_sha, seconds=seconds, files=hashes,
                  daemon_count=len(stock['LaunchDaemons']), changed_job=BT_PATH,
                  changed_keys=['KeepAlive', 'ThrottleInterval'], mach_services_preserved=True,
                  other_cache_metadata_preserved=True, device_written=False,
                  required_existing_boot_args=['launchd_unsecure_cache=1'],
                  required_overlay_boot_arg='launchd_job_cache=1',
                  limitation='Retry containment experiment; no Bluetooth or usable-UI success claimed.')
    (output / 'qualification.json').write_text(json.dumps(report, indent=2) + '\n')
    return report


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('image', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--image-sha256', required=True)
    parser.add_argument('--header-sha256', required=True)
    parser.add_argument('--seconds', type=int, required=True)
    args = parser.parse_args()
    print(json.dumps(build(args.image, args.output, args.image_sha256, args.header_sha256, args.seconds), indent=2))
