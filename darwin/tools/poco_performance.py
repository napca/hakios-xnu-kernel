#!/usr/bin/env python3
"""Conservative POCO performance profile and bounded framebuffer-log summary.

No clocks, rendering policy, storage policy or service configuration are changed.
The existing FPS counter measures moving intervals, not physical panel refreshes.
"""
import re
import statistics


def quiet_profile(cmdline):
    args = cmdline.split()
    keys = [a.split('=', 1)[0] for a in args]
    if len(keys) != len(set(keys)):
        raise ValueError('Duplicate boot argument')
    required = ('-v', 'cpus=8', 'adreno_speed=4', 'metal_fps=0', 'thermal=1',
                'ufs_oops_log=1', 'loader_oops_final=1', 'loader_return_after=300',
                'var_apfs=mount', 'ufs_write=1', 'legacy_system_id=1', 'launchd_job_cache=1',
                'systrace=1', 'metal_boot_timing=1', 'ustacks=SpringBoard')
    if not all(a in args for a in required):
        raise ValueError('Require the qualified persistent timed baseline')
    remove = {'ustacks', 'ustacks_at', 'ustacks_ms', 'ustacks_count', 'ustacks_threads', 'ustacks_tname'}
    replacements = {'systrace=1': 'systrace=0', 'metal_boot_timing=1': 'metal_boot_timing=0'}
    return ' '.join(replacements.get(a, a) for a in args if a.split('=', 1)[0] not in remove)


FPS = re.compile(r'^fps: (\d+\.\d+): (\d+) frames, (\d+\.\d+) a second while moving '
                 r'\((\d+) in (\d+) ms\), longest (\d+) ms, (\d+) over 20 ms, (\d+) over 34$')
COPY = re.compile(r'^MiniIOMobileFramebuffer: (\d+) frames in (\d+) ms \(\d+ a second\), '
                  r'(\d+) us each in the driver, after (\d+) us waiting for the GPU and, ')
SCAN = re.compile(r'^MiniIOMobileFramebuffer: flipping: (\d+) frames shown by address, (\d+) of them '
                  r"the window server's surfaces as they are \(scanout\); (\d+) flushes not taken in 25 ms; (\d+) underruns$")
COMPACT = re.compile(r'^fbperf: at_ms (\d+) frames (\d+) span_ms (\d+) driver_us (\d+) gpu_wait_us (\d+)$')
OVERLAP = re.compile(r'^fb_overlap: at_ms (\d+) copies (\d+) flips (\d+)$')
QUEUE = re.compile(r'^fbperf_queue: at_ms (\d+) beat_frames (\d+) beat_us (\d+) held (\d+) lost (\d+) late (\d+)$')
COPY_MODE = re.compile(r'^fb_copy: at_ms (\d+) (balanced|paired) ([01]) frames (\d+) total_us (\d+) over8 (\d+) max_us (\d+)$')
# IOLog prints unpadded unsigned decimals. Bound each field before int() even on corrupt logs.
U32 = r'(0|[1-9][0-9]{0,9})'
U64 = r'(0|[1-9][0-9]{0,19})'
GPU_CP = re.compile(rf'(?:\[ *{U64}\.([0-9]{{6}})\]: )?'
                    rf'gpu_cp: samples {U32} cycles {U64} ticks {U64} short {U32} rejected {U32} requested_khz {U32}')
SPARE = re.compile(rf'fb_spare: at_ms {U64} slot ([012]) frames {U32} total_us {U64} over8 {U32} max_us {U32}')
FLUSH = re.compile(r'^fb_flush: at_ms (\d+) gaps (\d+) total_us (\d+) over20 (\d+) over34 (\d+) max_us (\d+) pauses (\d+)$')


def gpu_cp_windows(records, rejected):
    """Prefer a dated copy to the same bare printf, independent of log section order."""
    bare, dated = {}, {}
    stamped = set()
    for number, line in records:
        match = GPU_CP.fullmatch(line)
        if not match:
            rejected.append(number)
            continue
        values = tuple(map(int, match.groups()[2:]))
        samples, cycles, ticks, short, dropped, requested = values
        at = int(match[1]) * 1_000_000 + int(match[2]) if match[1] else None
        # adreno.c:gpu_sample_cycles accepts 1 ms through 1 s per job and
        # a strictly positive CP delta of at most 40 per 19.2 MHz timer tick.
        if ((at is not None and at >= 2**64) or max(samples, short, dropped, requested) >= 2**32
                or not requested or max(cycles, ticks) >= 2**64
                or not 19_200 * samples <= ticks <= 19_200_000 * samples
                or not samples <= cycles <= 40 * ticks):
            rejected.append(number)
            continue
        row = dict(line=number, at_us=at, samples=samples, cycles=cycles, ticks=ticks, short=short,
                   rejected=dropped, requested_khz=requested, effective_khz=cycles * 19_200 / ticks if ticks else None)
        if at is None:
            bare.setdefault(values, row)
        else:
            # Equal counters at distinct times (especially empty windows) are legitimate.
            stamped.add(values)
            dated.setdefault(at, {}).setdefault(values, row)
    rows = [row for key, row in bare.items() if key not in stamped]
    for group in dated.values():
        if len(group) == 1:
            rows.extend(group.values())
        else:  # conflicting versions of one window: don't fall back to a bare copy
            rejected.extend(row['line'] for row in group.values())
    return sorted(rows, key=lambda row: row['line'])


def gpu_cp_stats(rows):
    totals = {key: sum(r[key] for r in rows) for key in ('samples', 'cycles', 'ticks', 'short', 'rejected')}
    requests = {r['requested_khz'] for r in rows}
    return dict(totals, windows=len(rows), sampled_windows=sum(r['samples'] > 0 for r in rows),
                requested_khz=next(iter(requests)) if len(requests) == 1 else None,
                effective_khz=totals['cycles'] * 19_200 / totals['ticks'] if totals['ticks'] else None)


def valid_copy_time(frames, total, over8, worst):
    # One sample must attain the maximum; every other slow sample costs at least 8001 us.
    minimum = worst + max(0, over8 - 1) * 8001
    maximum = over8 * worst + (frames - over8) * min(8000, worst)
    return frames > 0 and over8 <= frames and bool(over8) == (worst > 8000) and minimum <= total <= maximum


def copy_stats(samples):
    frames = sum(r['frames'] for r in samples)
    return dict(frames=frames, mean_us=sum(r['total_us'] for r in samples) / frames,
                fraction_over8=sum(r['over8'] for r in samples) / frames,
                max_us=max(r['max_us'] for r in samples))


def compare_copies(rows, mode='balanced'):
    """Compare only windows with one valid record per mode. Times include worker wake/join."""
    windows = {}
    for row in rows:
        windows.setdefault(row['at_ms'], []).append(row)
    pairs = [sorted(group, key=lambda r: r[mode]) for group in windows.values()
             if len(group) == 2 and group[0][mode] != group[1][mode]]
    result = dict(paired_windows=len(pairs), excluded_windows=len(windows) - len(pairs))
    if not pairs:
        return result
    for index, label in enumerate(('memcpy' if mode == 'paired' else 'fixed', mode)):
        result[label] = copy_stats([pair[index] for pair in pairs])
    differences = [a['total_us'] / a['frames'] - b['total_us'] / b['frames'] for a, b in pairs]
    result[mode + '_faster_windows'] = sum(d > 0 for d in differences)
    result['median_saved_us'] = statistics.median(differences)
    return result


def spare_by_slot(rows):
    slots = {}
    for row in rows:
        slots.setdefault('slot' + str(row['slot']), []).append(row)
    return {label: copy_stats(samples) for label, samples in slots.items()}


def compare_spares(rows):
    """Compare firmware slot 0 with the two spares, pooling their frames within each window."""
    windows = {}
    for row in rows:
        windows.setdefault(row['at_ms'], []).append(row)
    matched = []
    differences = []
    for group in windows.values():
        if len(group) != 3 or {r['slot'] for r in group} != {0, 1, 2}:
            continue
        base, first, second = sorted(group, key=lambda r: r['slot'])
        spare_mean = (first['total_us'] + second['total_us']) / (first['frames'] + second['frames'])
        differences.append(base['total_us'] / base['frames'] - spare_mean)
        matched.extend(group)
    result = dict(matched_windows=len(differences), excluded_windows=len(windows) - len(differences))
    if matched:
        result.update(spare_by_slot(matched))
        result['spares'] = copy_stats([r for r in matched if r['slot'] != 0])
        result['spares_faster_windows'] = sum(d > 0 for d in differences)
        result['median_saved_us'] = statistics.median(differences)
    return result


def summarize(text, after=110.0):
    fps, copies, scan, rejected = [], [], [], []
    overlap, queue, balanced = [], [], []
    paired, flush, spare = [], [], []
    cp_records = []
    seen = set()
    # A stray vertical tab in the retained serial stream isn't a record boundary.
    for number, line in enumerate(re.split(r'\r?\n', text), 1):
        if line in seen:
            continue  # retained log sections can repeat identical records
        seen.add(line)
        if 'gpu_cp:' in line:
            cp_records.append((number, line))
            continue
        m = FPS.fullmatch(line)
        if m:
            t, frames, rate, moving, ms, longest, over20, over34 = m.groups()
            row = dict(line=number, seconds=float(t), frames=int(frames), rate=float(rate),
                       moving_intervals=int(moving), moving_ms=int(ms), longest_ms=int(longest),
                       over20=int(over20), over34=int(over34))
            if not row['over34'] <= row['over20'] <= row['moving_intervals'] <= row['frames']:
                rejected.append(number)
            elif row['seconds'] >= after:
                fps.append(row)
        elif line.startswith('fps:'):
            rejected.append(number)
        if COPY.match(line):
            # Summaries are often overwritten/interleaved. Never accept their prefix alone.
            tail = r'\d+ of them, \d+ us for the next refresh; \d+ swaps waited for the frame before, \d+ gave up; \d+ swaps came a refresh late themselves'
            if re.fullmatch(COPY.pattern + tail, line):
                n, ms, cost, wait = COPY.match(line).groups()
                copies.append(dict(line=number, frames=int(n), interval_ms=int(ms),
                                   driver_us=int(cost), gpu_wait_us=int(wait)))
            else:
                rejected.append(number)
        if line.startswith('fbperf:'):
            m = COMPACT.fullmatch(line)
            if m and int(m[2]) > 0 and int(m[3]) > 0:
                at, frames, span, driver, wait = map(int, m.groups())
                copies.append(dict(line=number, at_ms=at, frames=frames, interval_ms=span,
                                   driver_us=driver, gpu_wait_us=wait))
            else:
                rejected.append(number)
        if line.startswith('fb_overlap:'):
            m = OVERLAP.fullmatch(line)
            if not m or int(m[2]) > int(m[3]):
                rejected.append(number)
            elif int(m[1]) >= after * 1000:
                overlap.append(dict(line=number, at_ms=int(m[1]), copies=int(m[2]), flips=int(m[3])))
        if line.startswith('fbperf_queue:'):
            m = QUEUE.fullmatch(line)
            if not m:
                rejected.append(number)
            elif int(m[1]) >= after * 1000:
                at, beat, us, held, lost, late = map(int, m.groups())
                queue.append(dict(line=number, at_ms=at, beat_frames=beat, beat_us=us, held=held, lost=lost, late=late))
        if line.startswith('fb_copy:'):
            m = COPY_MODE.fullmatch(line)
            if not m:
                rejected.append(number)
            else:
                at, mode, frames, total, over8, worst = map(int, (m[1], *m.groups()[2:]))
                if not valid_copy_time(frames, total, over8, worst):
                    rejected.append(number)
                elif at >= after * 1000:
                    rows = paired if m[2] == 'paired' else balanced
                    rows.append(dict(line=number, at_ms=at, frames=frames, total_us=total,
                                     over8=over8, max_us=worst, **{m[2]: mode}))
        if line.startswith('fb_spare:'):
            m = SPARE.fullmatch(line)
            if not m:
                rejected.append(number)
                continue
            at, slot, frames, total, over8, worst = map(int, m.groups())
            if (max(at, total) >= 2**64 or max(frames, over8, worst) >= 2**32
                    or not valid_copy_time(frames, total, over8, worst)):
                rejected.append(number)
            elif at >= after * 1000:
                spare.append(dict(line=number, at_ms=at, slot=slot, frames=frames, total_us=total,
                                  over8=over8, max_us=worst))
        if line.startswith('fb_flush:'):
            m = FLUSH.fullmatch(line)
            if not m:
                rejected.append(number)
                continue
            at, gaps, total, slow, late, worst, pauses = map(int, m.groups())
            minimum = late * 34001 + (slow - late) * 20001 + worst - (34001 if late else 20001 if slow else 0)
            maximum = late * worst + (slow - late) * min(34000, worst) + (gaps - slow) * min(20000, worst)
            if (not late <= slow <= gaps or worst >= 90000 or bool(late) != (worst > 34000)
                    or bool(slow) != (worst > 20000) or not minimum <= total <= maximum):
                rejected.append(number)
            elif at >= after * 1000:
                flush.append(dict(line=number, at_ms=at, gaps=gaps, total_us=total, over20=slow,
                                  over34=late, max_us=worst, pauses=pauses))
        m = SCAN.fullmatch(line)
        if m:
            scan.append(dict(line=number, flips=int(m[1]), direct=int(m[2]), late=int(m[3]), underruns=int(m[4])))
    # Short bursts can exceed 60 in this software counter: do not describe them as panel Hz.
    meaningful = [r for r in fps if r['moving_intervals'] >= 10 and r['moving_ms'] >= 250]
    ms = sum(r['moving_ms'] for r in meaningful)
    intervals = sum(r['moving_intervals'] for r in meaningful)
    flips = sum(r['flips'] for r in overlap)
    overlapped = sum(r['copies'] for r in overlap)
    cp = gpu_cp_windows(cp_records, rejected)
    cp_after = [r for r in cp if r['at_us'] is not None and r['at_us'] / 1_000_000 >= after]
    rejected.sort()
    return dict(after_seconds=after, fps_samples=fps, substantial_samples=meaningful,
                moving_intervals=intervals, longest_moving_ms=max((r['longest_ms'] for r in meaningful), default=None),
                fraction_over20=(sum(r['over20'] for r in meaningful) / intervals if intervals else None),
                fraction_over34=(sum(r['over34'] for r in meaningful) / intervals if intervals else None),
                overlap_summaries=overlap, queue_summaries=queue, balanced_copy_summaries=balanced,
                copy_comparison=compare_copies(balanced),
                paired_copy_summaries=paired, paired_comparison=compare_copies(paired, 'paired'),
                spare_summaries=spare, spare_by_slot=spare_by_slot(spare), spare_comparison=compare_spares(spare),
                flush_summaries=flush,
                gpu_cp_summaries=cp, gpu_cp_totals=gpu_cp_stats(cp), gpu_cp_after=gpu_cp_stats(cp_after),
                overlap_fraction=(overlapped / flips if flips else None),
                moving_rate_approx=(intervals * 1000 / ms if ms else None),
                median_sample_rate=(statistics.median(r['rate'] for r in meaningful) if meaningful else None),
                driver_summaries=copies, scanout_summaries=scan, rejected_interleaved_lines=rejected,
                limits=['Not a controlled gesture benchmark or physical panel-rate measurement.',
                        'Flush gaps measure address submissions after copying; gaps >=90 ms count as pauses.',
                        'Overlap counts submitted copies selected with a pending flush; no time saving is implied.',
                        'Frame gaps are between software presentation attempts and exclude pauses and short bursts.',
                        'Driver summaries include presentation/bookkeeping, not only memcpy.',
                        'GPU fence wait includes queued work; it is not isolated GPU execution.',
                        'Effective CP kHz includes clock gating during sampled submissions; neither it nor requested_khz measures the PLL.',
                        'CP totals cover the full log; gpu_cp_after uses only dated window reports at or after the cutoff.',
                        'Rounded interval durations make the combined moving rate approximate.',
                        'Startup, caches and user activity differ between boots; no causal speedup claim.'])
