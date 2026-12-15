"""Classify bounded flashlight diagnostics, not physical LED success.

Callers must authenticate the final log against its run before using this result.
Native timestamps are optional; clipped/concatenated lines are never repaired.
"""
import re


def classify(text):
    records = []
    states, capabilities, availability = set(), set(), set()
    remote_states, remote_outcomes = set(), set()
    completed = False
    problems = set()
    power_requests = False
    for number, original in enumerate(text.splitlines(), 1):
        line = re.sub(r'^\[ *\d+\.\d{6}\]: ', '', original)
        if not line.startswith('torch_test: '):
            continue
        records.append({'line': number, 'text': original})
        match = re.fullmatch(r'torch_test: kernel state (\d+) of 1000 \(read-only\)', line)
        if match:
            value = int(match[1])
            if value <= 1000:
                states.add(value)
            else:
                problems.add('invalid_kernel_state')
        match = re.fullmatch(r'torch_test: \+\[AVFlashlight hasFlashlight\] ([01])', line)
        if match:
            capabilities.add(int(match[1]))
        match = re.fullmatch(r'torch_test: available ([01]), overheated ([01])', line)
        if match:
            availability.add(tuple(map(int, match.groups())))
        match = re.fullmatch(r'torch_test: remote created; initial available ([01]), overheated ([01]); queried available ([01])', line)
        if match:
            remote_states.add(tuple(map(int, match.groups())))
            remote_outcomes.add('created')
        elif line == 'torch_test: remote creation failed; no initial service state':
            remote_outcomes.add('creation_failed')
        elif line == 'torch_test: remote probe skipped (class or ABI unavailable)':
            remote_outcomes.add('abi_unavailable')
        elif line.startswith(('torch_test: remote created', 'torch_test: remote creation', 'torch_test: remote probe')):
            problems.add('invalid_remote_record')
        if line == 'torch_test: read-only probe complete; no light requested':
            completed = True
        if line.startswith(('torch_test: power ', 'torch_test: level ')):
            power_requests = True
        if line.startswith(('torch_test: no ', 'torch_test: kernel state unavailable', 'torch_test: probe timeout')):
            problems.add(line)
    conflict = (len(states) > 1 or len(capabilities) > 1 or len(availability) > 1 or
                len(remote_states) > 1 or len(remote_outcomes) > 1)
    if capabilities == {0} and (availability or completed or remote_outcomes):
        conflict = True  # production exits before constructing a client
    capability = next(iter(capabilities)) if len(capabilities) == 1 else None
    pair = next(iter(availability)) if len(availability) == 1 else (None, None)
    kernel = next(iter(states)) if len(states) == 1 else None
    if conflict or power_requests:
        result = 'conflicting_or_nonprobe_records'
    elif capability == 0:
        result = 'capability_absent'
    elif problems or capability is None or pair[0] is None or not completed or kernel is None:
        result = 'incomplete'
    elif pair[1]:
        result = 'reported_overheated'
    elif not pair[0]:
        result = 'service_unavailable'
    else:
        result = 'service_available'
    return dict(result=result, kernel_level=kernel, has_flashlight=capability,
                remote_outcome=next(iter(remote_outcomes)) if len(remote_outcomes) == 1 else None,
                remote_initial_and_queried_state=list(next(iter(remote_states))) if len(remote_states) == 1 else None,
                available=pair[0], overheated=pair[1], completion_seen=completed,
                conflicting_records=conflict, power_or_level_records=power_requests,
                problems=sorted(problems), records=records, physical_led_qualified=False,
                limitations=['Authenticate the final log and run closure separately.',
                             'Repeated records may be log echoes, not repeated probes.',
                              'Client availability after a bounded wait is not a cause diagnosis.',
                              'A remote query returning NO may itself reflect a transport error.',
                             'No light is requested by this probe.'])
