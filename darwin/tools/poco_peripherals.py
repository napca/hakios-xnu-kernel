#!/usr/bin/env python3
"""Host-only, narrowly scoped peripheral profiles for the qualified POCO image.

No device access. A profile is not admission to send an image: packed-image,
identity, preservation and fresh native/final oops checks remain mandatory.
"""
import hashlib


def flashlight_probe_jobs(original):
    """Keep both persistence checks and insert exactly one read-only client."""
    expected = (b'/hakios/bin/var_store watch 60 &\n'
                b'/hakios/bin/var_persist_test verify\nsleep 200\n'
                b'/hakios/bin/var_persist_test verify\n'
                b'/hakios/bin/var_store save\n/bin/ps -A\n')
    if original != expected:
        raise ValueError('Require exact closed flashlight baseline job list')
    return original.replace(b'sleep 200\n', b'sleep 90\n/hakios/bin/torch_test --probe\nsleep 110\n')


def verify_flashlight_probe_delta(before, after, original_jobs, changed_jobs, helper):
    """No extra helper, preference, firmware, library or persistence mutation."""
    sha = lambda data: hashlib.sha256(data).hexdigest()
    assert before['/etc/rc.jobs'] == sha(original_jobs)
    assert changed_jobs == flashlight_probe_jobs(original_jobs)
    assert '/bin/torch_test' in before and helper
    expected = dict(before)
    expected['/etc/rc.jobs'] = sha(changed_jobs)
    expected['/bin/torch_test'] = sha(helper)
    assert after == expected, 'Unexpected flashlight probe root delta'
    return {p: {'before': before[p], 'after': after[p]}
            for p in ('/etc/rc.jobs', '/bin/torch_test')}


def flashlight_control_profile(cmdline):
    """Expose the existing torch device, retaining the two-second test ceiling.

    torch=2 only lights the LED during startup; torch=3 serves /dev/hakios-torch
    without lighting it on boot. Do not enable another peripheral, extend the
    on-time limit, or change any persistence/rendering/logging argument here.
    The caller must separately verify the packaged cameracaptured bridge.
    """
    args = cmdline.split()
    keys = [arg.split('=', 1)[0] for arg in args]
    if len(keys) != len(set(keys)):
        raise ValueError('Duplicate boot argument')
    required = (
        '-v', 'ufs_oops_log=1', 'loader_oops_final=1', 'loader_return_after=300',
        'root_apfs=ufs_darwin', 'ufs_write=1', 'var_apfs=mount', 'var_store=1',
        'var_store_settings=1', 'legacy_system_id=1', 'torch=2', 'torch_secs=2',
        'torch_max_s=2', 'usb=1', 'audio=0', 'adsp=0', 'wifi=0', 'wifi_lx=0', 'modem=0',
    )
    if not all(arg in args for arg in required):
        raise ValueError('Require the qualified timed persistent torch-test baseline')
    return ' '.join('torch=3' if arg == 'torch=2' else arg for arg in args)
