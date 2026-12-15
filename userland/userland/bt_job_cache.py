#!/usr/bin/env python3
"""Host-only, opt-in Bluetooth retry policy for an existing launchd cache.

Unlike mkjobcache, retain the complete installed job set and all cache metadata.
The caller must qualify the cache against the installed image before mounting
the resulting RAM-only xpc overlay. This contains retries, not missing hardware.
"""
import argparse
import copy
from pathlib import Path
import plistlib

from bt_job_policy import contain_retries

BT_PATH = '/System/Library/LaunchDaemons/com.apple.bluetoothd.plist'


def patch_cache(data, seconds):
    original = plistlib.loads(data)
    if not isinstance(original, dict) or not isinstance(original.get('LaunchDaemons'), dict):
        raise ValueError('Expected an existing launchd cache with LaunchDaemons')
    jobs = original['LaunchDaemons']
    matches = [path for path, job in jobs.items()
               if isinstance(job, dict) and job.get('Label') == 'com.apple.bluetoothd']
    if matches != [BT_PATH]:
        raise ValueError('Expected exactly one bluetoothd at its canonical installed path')
    result = copy.deepcopy(original)
    result['LaunchDaemons'][BT_PATH] = contain_retries(jobs[BT_PATH], seconds)
    return plistlib.dumps(result, fmt=plistlib.FMT_BINARY, sort_keys=False)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('original', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--seconds', required=True, type=int)
    args = parser.parse_args()
    data = patch_cache(args.original.read_bytes(), args.seconds)
    # Never overwrite either an original cache or an earlier experiment.
    with args.output.open('xb') as out:
        out.write(data)


if __name__ == '__main__':
    main()
