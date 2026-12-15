#!/usr/bin/env python3
import sys
import json
import subprocess
import tempfile
from pathlib import Path
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'darwin/tools'))
from poco_performance import summarize
from poco_pacing import continuous, submission_gaps


def group(at, frames, wait):
    return [f'fbperf: at_ms {at} frames {frames} span_ms 5000 driver_us 2000 gpu_wait_us {wait}',
            f'fbperf_queue: at_ms {at} beat_frames 0 beat_us 0 held 1 lost 0 late 3',
            f'fb_flush: at_ms {at} gaps {frames} total_us 5000000 over20 {frames} over34 0 max_us 34000 pauses 0']


class Pacing(unittest.TestCase):
    def test_cli(self):
        with tempfile.TemporaryDirectory() as tmp:
            report = Path(tmp)/'report.json'
            report.write_text(json.dumps(summarize('\n'.join(group(10000, 150, 20000)), after=0)))
            log = Path(tmp)/'log'
            log.write_text('[   10.000000]: gpu_gap: n 1 ticks 19200 over8 0 over16 0 worst 19200 pauses 0\n')
            cmd = [sys.executable, '-B', Path(sys.path[0])/'poco_pacing.py', report]
            self.assertEqual(json.loads(subprocess.check_output(cmd))['totals']['flush_per_s'], 30)
            out = json.loads(subprocess.check_output(cmd+['--log', log]))
            self.assertEqual(out['submission_gaps'][0]['mean_us'], 1000)

    def test_submission_gaps(self):
        msg = 'gpu_gap: n 2 ticks 460800 over8 1 over16 1 worst 384000 pauses 4'
        a = '[   10.000000]: ' + msg
        b = a.replace('10.', '11.')
        records = submission_gaps('\n'.join([a, msg, a, b, b.replace('460800','460801'),
            a.replace('10.', '12.').replace('460800','600000'), a+'mixed']))
        self.assertEqual(len(records), 1)
        self.assertEqual(records[0]['mean_us'], 12000)
        self.assertEqual(records[0]['worst_us'], 20000)

    def test_weighting(self):
        a, b = group(10000, 150, 20000), group(15000, 200, 6000)
        out = continuous(summarize('\n'.join(b+a+a), after=0))
        self.assertEqual([w['at_ms'] for w in out['windows']], [10000,15000])
        self.assertEqual(out['totals']['flush_per_s'], 35)
        self.assertEqual(out['totals']['gpu_wait_us'], 12000)

    def test_incomplete_or_interrupted(self):
        a = group(10000, 150, 20000)
        for rows in (a[:2], a[1:], a+[a[0].replace('20000','17000')],
                     a[:2]+[a[2].replace('pauses 0','pauses 1')],
                     [a[0].replace('5000','5100')]+a[1:],
                     [a[0].replace('150','200')]+a[1:],
                     [a[0].replace('10000','10001')]+a[1:]):
            self.assertIsNone(continuous(summarize('\n'.join(rows), after=0))['totals'])


if __name__ == '__main__':
    unittest.main()
