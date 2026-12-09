#!/usr/bin/env python3
"""Exercise production link selector with both stale driver directories present."""
import importlib.util
from pathlib import Path
import tempfile
import subprocess

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('selector', root / 'kernel/lx/select_backend.py')
selector = importlib.util.module_from_spec(spec)
spec.loader.exec_module(selector)
with tempfile.TemporaryDirectory() as temp:
    deps = Path(temp)
    assert selector.select('none', deps)['object'] == ''
    for backend in ('ath10k', 'ath11k'):
        try:
            selector.select(backend, deps)
            raise AssertionError('missing object accepted')
        except ValueError:
            pass
        obj = deps / 'build' / backend / 'out' / (backend + '.o')
        obj.parent.mkdir(parents=True)
        obj.write_bytes(backend.encode())
    ten = selector.select('ath10k', deps)
    eleven = selector.select('ath11k', deps)
    assert ten['object'].endswith('/ath10k.o')
    assert eleven['object'].endswith('/ath11k.o')
    assert ten['sha256'] != eleven['sha256']
    obj = Path(ten['object'])
    import os
    old_time = obj.stat().st_mtime_ns
    obj.write_bytes(b'changed')
    os.utime(obj, ns=(old_time, old_time))
    assert selector.select('ath10k', deps)['sha256'] != ten['sha256']
    assert selector.select('none', deps)['object'] == ''
    for invalid in ('auto', '', '../ath10k'):
        try:
            selector.select(invalid, deps)
            raise AssertionError('invalid backend accepted')
        except ValueError:
            pass
    # Run the actual production invalidation block, not a separate Python model.
    build = (root / 'kernel/build.sh').read_text()
    block = 'if [ -e "$LINKED" ]' + build.split('if [ -e "$LINKED" ]', 1)[1].split('\n# The date', 1)[0]
    linked = deps / 'mach.test'
    stamp = deps / 'selection.json'
    def check(previous, current, invalidates):
        linked.write_text('kernel')
        if previous is None:
            stamp.unlink(missing_ok=True)
        else:
            stamp.write_text(previous)
        subprocess.run(['bash', '-e', '-c', block], check=True,
                       env={**os.environ, 'LINKED': str(linked), 'WIFI_STAMP': str(stamp),
                            'WIFI_SELECTION': current})
        assert linked.exists() != invalidates
    import json
    ten_json = json.dumps(ten, sort_keys=True)
    eleven_json = json.dumps(eleven, sort_keys=True)
    none_json = json.dumps(selector.select('none', deps), sort_keys=True)
    check(None, ten_json, True)
    check(ten_json, ten_json, False)
    check(ten_json, eleven_json, True)
    check(eleven_json, none_json, True)
    check(none_json, ten_json, True)
    check(ten_json, json.dumps(selector.select('ath10k', deps), sort_keys=True), True)
print('Wi-Fi selector: explicit/missing/both/none/content-change/invalid cases pass')
print('Production relink block: missing/same/switch/none/content-change cases pass')
