#!/usr/bin/env python3
"""Build a normal-boot launchd cache from the selected bring-up daemon plists.

Keep stock cache metadata; replace only LaunchDaemons, as mkimage26 does.
Never alter the original cache. Output is an unsigned development cache used
only with launchd_unsecure_cache=1; it contains real jobs, not success stubs.
"""
import argparse
from pathlib import Path
import plistlib


def build_cache(original, jobs):
    cache = plistlib.loads(original.read_bytes())
    if not isinstance(cache, dict) or not isinstance(cache.get('LaunchDaemons'), dict):
        raise ValueError('stock cache must be a dictionary with LaunchDaemons')
    daemons = {}
    labels = {}
    for path in sorted(jobs.glob('*.plist')):
        job = plistlib.loads(path.read_bytes())
        if not isinstance(job, dict) or not isinstance(job.get('Label'), str) or not job['Label']:
            raise ValueError(f'{path}: missing job label')
        if job['Label'] in labels:
            previous = labels[job['Label']]
            # Stock sysdiagnose has complementary IsDarwinOS variants.
            # Keep both paths and let launchd enforce their original predicates.
            pairs = ((previous, job), (job, previous))
            if not any(isinstance(a.get('_LimitLoadToVariant'), str) and
                       a['_LimitLoadToVariant'] == b.get('_LimitLoadFromVariant')
                       for a, b in pairs):
                raise ValueError(f'{path}: unqualified duplicate label {job["Label"]}')
        labels[job['Label']] = job
        daemons['/System/Library/LaunchDaemons/' + path.name] = job
    if not daemons:
        raise ValueError('refusing an empty job cache')
    cache['LaunchDaemons'] = daemons
    return plistlib.dumps(cache, fmt=plistlib.FMT_BINARY)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('original', type=Path)
    parser.add_argument('jobs', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    data = build_cache(args.original, args.jobs)
    with args.output.open('xb') as out:
        out.write(data)
    print(f'{args.output}: {len(data)} bytes, {len(plistlib.loads(data)["LaunchDaemons"])} jobs')
