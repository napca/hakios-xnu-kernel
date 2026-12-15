"""Exact opt-in root delta for a Reduce Transparency bridge experiment."""
import hashlib
import re

LIBRARY = '/lib/libhakios-reduce-transparency.dylib'
CONFIG = '/etc/inject.conf'


def sha(data):
    return hashlib.sha256(data).hexdigest()


def injection_config(original):
    lines = original.decode().splitlines()
    prefix = '/hakios/lib/libhakios-statusbar.dylib '
    apps = [line[len(prefix):].split() for line in lines if line.startswith(prefix)]
    assert len(apps) == 1 and 'Preferences' in apps[0]
    assert not any('libhakios-reduce-transparency' in line for line in lines)
    targets = list(dict.fromkeys(['SpringBoard', 'PosterBoard', *apps[0]]))
    return original + ('\n/hakios' + LIBRARY + ' ' + ' '.join(targets) + '\n').encode()


def verify_delta(before, after, original_config, changed_config, library):
    assert before[CONFIG] == sha(original_config)
    assert changed_config == injection_config(original_config)
    expected = dict(before)
    assert LIBRARY not in expected
    expected[LIBRARY] = sha(library)
    expected[CONFIG] = sha(changed_config)
    assert after == expected, 'Unexpected root file delta'
    return {path: {'before': before.get(path), 'after': after[path]}
            for path in (CONFIG, LIBRARY)}


STATE = re.compile(r'^rtbridge: (\S+) valid ([01]) saved ([01]) live ([01]) owned ([01]) foreign ([01]) action ([012])$')
AFTER = re.compile(r'^rtbridge: (\S+) after saved ([01]) live ([01]) override ([01])$')
MATERIAL = re.compile(r'^rtmaterial: (\S+) reduce (-1|[01]) average (-1|[01]) backdrop (-1|[01]) recipe (\S+) filters ([^\r\n]*)$')
MATERIAL2 = re.compile(r'^rtmaterial2: (\S+) epoch ([1-4]) sample ([1-3]) saved ([01]) live ([01]) reduce (-1|[01]) average (-1|[01]) backdrop (-1|[01]) recipe (\S+) filters ([0-8])$')
FILTER2 = re.compile(r'^rtfilter2: (\S+) epoch ([1-4]) sample ([1-3]) index ([0-7]) clipped ([01]) type (\S+)$')


def summarize_bridge(text):
    states, after, other, materials, filters = [], [], [], [], []
    seen = set()
    for raw in text.splitlines():
        # Native diagnostic bridge can add a monotonic timestamp. Do not search
        # arbitrary substrings in interleaved/truncated lines for positive proof.
        line = re.sub(r'^\[\s*\d+\.\d+\]: ', '', raw)
        if not line.startswith(('rtbridge:', 'rtmaterial:', 'rtmaterial2:', 'rtfilter2:')) or line in seen:
            continue
        seen.add(line)
        match = STATE.fullmatch(line)
        if match:
            process, *values = match.groups()
            states.append(dict(process=process, **dict(zip(
                ('valid', 'saved', 'live', 'owned', 'foreign', 'action'), map(int, values)))))
            continue
        match = AFTER.fullmatch(line)
        if match:
            process, saved, live, override = match.groups()
            after.append(dict(process=process, saved=int(saved), live=int(live), override=int(override)))
            continue
        match = MATERIAL2.fullmatch(line)
        if match:
            process, epoch, sample, saved, live, reduced, average, backdrop, recipe, count = match.groups()
            materials.append(dict(process=process, epoch=int(epoch), sample=int(sample), saved=int(saved),
                                  live=int(live), reduced=int(reduced), average=int(average),
                                  backdrop=int(backdrop), recipe=recipe, filter_count=int(count)))
            continue
        match = FILTER2.fullmatch(line)
        if match:
            process, epoch, sample, index, clipped, name = match.groups()
            filters.append(dict(process=process, epoch=int(epoch), sample=int(sample), index=int(index),
                                clipped=bool(int(clipped)), type=name))
            continue
        match = MATERIAL.fullmatch(line)
        if match:
            process, reduced, average, backdrop, recipe, filters = match.groups()
            materials.append(dict(process=process, reduced=int(reduced), average=int(average),
                                  backdrop=int(backdrop), recipe=recipe, filters=filters.split(',') if filters else []))
        else:
            other.append(line)
    return dict(states=states, after=after, materials=materials, filters=filters, other=other,
                saved_live_mismatch_observed=any(r['valid'] and r['saved'] != r['live'] for r in states),
                override_followup_matches_saved=any(r['override'] and r['saved'] == r['live'] for r in after),
                visual_effect_proven=False, performance_improvement_proven=False)
