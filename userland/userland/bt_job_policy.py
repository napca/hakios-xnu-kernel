"""Explicit bring-up retry containment; never remove Bluetooth's Mach services."""


def contain_retries(job, seconds):
    """Return a modified copy of the real bluetoothd job, or refuse bad inputs."""
    import copy

    if type(seconds) is not int or not 30 <= seconds <= 3600:
        raise ValueError('Bluetooth retry interval must be an integer from 30 to 3600')
    if not isinstance(job, dict) or job.get('Label') != 'com.apple.bluetoothd':
        raise ValueError('Bluetooth retry policy requires the exact bluetoothd label')
    program = job.get('Program') or (job.get('ProgramArguments') or [''])[0]
    if program != '/usr/sbin/bluetoothd' or not job.get('MachServices'):
        raise ValueError('Bluetooth retry policy requires the real daemon and its Mach services')
    prior = job.get('ThrottleInterval', 0)
    if type(prior) is not int or prior < 0:
        raise ValueError('Invalid existing Bluetooth retry interval')
    out = copy.deepcopy(job)
    out['KeepAlive'] = False
    out['ThrottleInterval'] = max(prior, seconds)
    return out
