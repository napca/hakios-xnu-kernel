#!/usr/bin/env python3
"""Explicit LX link selection; inspect inputs only, never touch hardware."""
import hashlib
import json
from pathlib import Path
import sys


def select(backend, deps):
    if backend not in ('none', 'ath10k', 'ath11k'):
        raise ValueError('WIFI_BACKEND must be none, ath10k or ath11k')
    if backend == 'none':
        return {'backend': backend, 'object': '', 'sha256': None}
    obj = Path(deps).resolve() / 'build' / backend / 'out' / (backend + '.o')
    if not obj.is_file():
        raise ValueError(f'requested {backend} object missing: {obj}; build it explicitly first')
    return {'backend': backend, 'object': str(obj), 'sha256': hashlib.sha256(obj.read_bytes()).hexdigest()}


if __name__ == '__main__':
    try:
        print(json.dumps(select(sys.argv[1], sys.argv[2]), sort_keys=True))
    except (ValueError, OSError) as error:
        sys.exit(str(error))
