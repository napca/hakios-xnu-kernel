#!/usr/bin/env python3
"""Match continuous post-copy windows to GPU waits and swap arrivals."""
import argparse
import json
import re
from pathlib import Path

from poco_performance import U32, U64

GAP = re.compile(rf'\[ *{U64}\.([0-9]{{6}})\]: gpu_gap: n {U32} ticks {U64} '
                 rf'over8 {U32} over16 {U32} worst {U32} pauses {U32}')


def submission_gaps(text):
    """Use only dated messages: the bare console replay has no window ID."""
    rows = {}
    for line in text.split('\n'):
        m = GAP.fullmatch(line.removesuffix('\r'))
        if not m:
            continue
        sec, micro, n, ticks, slow, late, worst, pauses = map(int, m.groups())
        at = sec * 1000000 + micro
        if at >= 2**64 or max(n, pauses) >= 2**32 or not late <= slow <= n or worst >= 1728000:
            continue
        if bool(late) != (worst > 307200) or bool(slow) != (worst > 153600):
            continue
        least = late*307201 + (slow-late)*153601 + worst - (307201 if late else 153601 if slow else 0)
        most = late*worst + (slow-late)*min(307200,worst) + (n-slow)*min(153600,worst)
        if not least <= ticks <= most:
            continue
        row = dict(at_us=at, gaps=n, ticks=ticks, over8=slow, over16=late, pauses=pauses,
                   mean_us=ticks/19.2/n if n else None, worst_us=worst/19.2)
        rows[at] = row if rows.get(at, row) == row else None
    return [row for _, row in sorted(rows.items()) if row]


def unique(rows):
    by_time = {}
    for row in rows:
        at = row.get('at_ms')
        if at is not None:
            by_time[at] = row if at not in by_time else None
    return by_time


def continuous(report):
    # Each group is printed with the same timestamp. A missing or conflicting
    # record must not pair a slow flush with the previous window's GPU wait.
    drivers = unique(report['driver_summaries'])
    queue = unique(report['queue_summaries'])
    windows = []
    for at, flush in sorted(unique(report['flush_summaries']).items()):
        driver, swaps = drivers.get(at), queue.get(at)
        if not (driver and swaps and flush) or flush['pauses']:
            continue
        span, frames = driver['interval_ms'], driver['frames']
        gaps, us = flush['gaps'], flush['total_us']
        # Ignore partial startup buckets, idle periods and transitions into
        # direct scanout. First and last flush can straddle a window boundary.
        if (span < 4000 or not frames or not gaps or not us or abs(frames-gaps) > 1
                or abs(us-span*1000) > 90000):
            continue
        windows.append(dict(at_ms=at, frames=frames, gaps=gaps, total_us=us,
                            flush_per_s=gaps*1e6/us, over20=flush['over20'],
                            over34=flush['over34'], worst_us=flush['max_us'],
                            driver_us=driver['driver_us'], gpu_wait_us=driver['gpu_wait_us'],
                            late=swaps['late'], held=swaps['held'], lost=swaps['lost']))
    if not windows:
        return dict(windows=[], totals=None)
    totals = {k: sum(w[k] for w in windows) for k in
              ('frames', 'gaps', 'total_us', 'over20', 'over34', 'late', 'held', 'lost')}
    totals['flush_per_s'] = totals['gaps']*1e6/totals['total_us']
    for k in ('driver_us', 'gpu_wait_us'):
        totals[k] = sum(w[k]*w['frames'] for w in windows)/totals['frames']
    return dict(windows=windows, totals=totals)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('summary', type=Path, help='JSON from poco_performance.py')
    parser.add_argument('--log', type=Path, help='retained kernel log with dated gpu_gap records')
    args = parser.parse_args()
    result = continuous(json.loads(args.summary.read_bytes()))
    if args.log:
        result['submission_gaps'] = submission_gaps(args.log.read_text(errors='replace'))
    print(json.dumps(result, indent=2))
