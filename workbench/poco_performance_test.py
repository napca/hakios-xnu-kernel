#!/usr/bin/env python3
import importlib.util
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

root = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('performance', root / 'darwin/tools/poco_performance.py')
p = importlib.util.module_from_spec(spec)
spec.loader.exec_module(p)


def cp(samples=1, cycles=596000, ticks=19200, short=0, rejected=0, requested=596000):
    return (f'gpu_cp: samples {samples} cycles {cycles} ticks {ticks} short {short} '
            f'rejected {rejected} requested_khz {requested}')


class Performance(unittest.TestCase):
    def test_profile_only_removes_diagnostics(self):
        args = ('-v cpus=8 adreno_speed=4 metal_fps=0 thermal=1 ufs_oops_log=1 loader_oops_final=1 '
                'loader_return_after=300 var_apfs=mount ufs_write=1 legacy_system_id=1 launchd_job_cache=1 '
                'systrace=1 metal_boot_timing=1 ustacks=SpringBoard ustacks_at=120 ustacks_ms=60000 '
                'ustacks_count=3 ustacks_threads=8 ustacks_tname=* gpu_keep=1 bt=2')
        result = p.quiet_profile(args).split()
        self.assertIn('systrace=0', result)
        self.assertIn('metal_boot_timing=0', result)
        self.assertFalse(any(a.startswith('ustacks') for a in result))
        kept = [a for a in args.split() if not a.startswith(('ustacks', 'systrace=', 'metal_boot_timing='))]
        self.assertEqual(kept, [a for a in result if not a.startswith(('systrace=', 'metal_boot_timing='))])
        for bad in (args + ' cpus=4', args.replace('ufs_oops_log=1', 'ufs_oops_log=0'),
                    args.replace('var_apfs=mount', 'var_apfs=format'), args.replace('adreno_speed=4', 'adreno_speed=5')):
            with self.assertRaises(ValueError):
                p.quiet_profile(bad)

    def test_summary_dedup_reject_and_short_burst(self):
        good = 'fps: 121.340: 19 frames, 44.9 a second while moving (18 in 400 ms), longest 28 ms, 15 over 20 ms, 0 over 34'
        short = 'fps: 145.911: 3 frames, 70.8 a second while moving (2 in 28 ms), longest 14 ms, 0 over 20 ms, 0 over 34'
        report = p.summarize('\n'.join([good, good, short, good + 'interleaved']))
        self.assertEqual(len(report['fps_samples']), 2)
        self.assertEqual(len(report['substantial_samples']), 1)
        self.assertEqual(report['moving_rate_approx'], 45)
        self.assertEqual(report['fraction_over20'], 15/18)
        self.assertEqual(report['fraction_over34'], 0)
        self.assertEqual(report['longest_moving_ms'], 28)
        self.assertEqual(report['rejected_interleaved_lines'], [4])
        self.assertIsNone(p.summarize('')['moving_rate_approx'])

    def test_driver_summary_requires_complete_record(self):
        row = ('MiniIOMobileFramebuffer: 52 frames in 5045 ms (10 a second), 6623 us each in the driver, '
               'after 91770 us waiting for the GPU and, 0 of them, 0 us for the next refresh; '
               '42 swaps waited for the frame before, 0 gave up; 0 swaps came a refresh late themselves')
        scan = ("MiniIOMobileFramebuffer: flipping: 52 frames shown by address, 0 of them the window server's "
                'surfaces as they are (scanout); 0 flushes not taken in 25 ms; 0 underruns')
        report = p.summarize('\n'.join([row, row, row[:150] + 'other log', scan, scan]))
        self.assertEqual(len(report['driver_summaries']), 1)
        self.assertEqual(report['driver_summaries'][0]['driver_us'], 6623)
        self.assertEqual(report['rejected_interleaved_lines'], [3])
        self.assertEqual(len(report['scanout_summaries']), 1)
        self.assertEqual(report['scanout_summaries'][0]['direct'], 0)

    def test_compact_records_dedup_reject(self):
        row = 'fbperf: at_ms 120000 frames 180 span_ms 5000 driver_us 6500 gpu_wait_us 11000'
        queue = 'fbperf_queue: at_ms 120000 beat_frames 0 beat_us 0 held 2 lost 0 late 0'
        report = p.summarize('\n'.join([row, row, queue, row + 'mixed', row.replace('frames 180', 'frames 0')]))
        self.assertEqual(len(report['driver_summaries']), 1)
        self.assertEqual(report['driver_summaries'][0]['at_ms'], 120000)
        self.assertEqual(report['driver_summaries'][0]['driver_us'], 6500)
        self.assertEqual(report['rejected_interleaved_lines'], [4, 5])
        self.assertEqual(report['queue_summaries'][0]['held'], 2)

    def test_overlap_counts_are_weighted_and_missing_is_unknown(self):
        row = 'fb_overlap: at_ms 125000 copies 20 flips 100'
        report = p.summarize('\n'.join([row, row, 'fb_overlap: at_ms 130000 copies 5 flips 5',
                                        row.replace('125000', '90000'), row + 'broken',
                                        row.replace('copies 20', 'copies 101')]))
        self.assertEqual(report['overlap_fraction'], 25/105)
        self.assertEqual(report['rejected_interleaved_lines'], [5, 6])
        self.assertIsNone(p.summarize('fb_overlap: at_ms 120000 copies 0 flips 0')['overlap_fraction'])
        self.assertIsNone(p.summarize('')['fraction_over34'])

    def test_balanced_copy_records_are_bounded_and_timestamped(self):
        text = '\n'.join([
            'fb_copy: at_ms 120000 balanced 0 frames 12 total_us 96000 over8 4 max_us 11000',
            'fb_copy: at_ms 120000 balanced 1 frames 12 total_us 72000 over8 1 max_us 9000',
            'fb_copy: at_ms 120000 balanced 1 frames 0 total_us 1 over8 0 max_us 1',
            'fb_copy: at_ms 120000 balanced 1 frames 12 total_us 72000 over8 13 max_us 9000',
            'fb_copy: at_ms 120000 balanced 2 frames 12 total_us 72000 over8 0 max_us 9000',
        ])
        report = p.summarize(text)
        self.assertEqual(report['balanced_copy_summaries'], [
            dict(line=1, at_ms=120000, balanced=0, frames=12, total_us=96000, over8=4, max_us=11000),
            dict(line=2, at_ms=120000, balanced=1, frames=12, total_us=72000, over8=1, max_us=9000),
        ])
        self.assertEqual(report['rejected_interleaved_lines'], [3, 4, 5])

    def test_copy_comparison_pairs_windows_and_weights_frames(self):
        def row(at, mode, count, total, worst):
            return f'fb_copy: at_ms {at} balanced {mode} frames {count} total_us {total} over8 0 max_us {worst}'
        rows = [row(100000, 0, 1, 100, 100), row(115000, 0, 2, 12000, 8000),
                row(115000, 1, 2, 6000, 3100), row(120000, 1, 1, 5000, 5000),
                row(120000, 0, 1, 4000, 4000), row(125000, 1, 8, 40000, 6000),
                row(130000, 0, 1, 3, 2), row(130000, 1, 1, 2, 3), row(130000, 1, 1, 9000, 9000)]
        report = p.summarize('\n'.join(rows + [rows[2]]))
        self.assertEqual(report['rejected_interleaved_lines'], [7, 8, 9])
        comparison = report['copy_comparison']
        self.assertEqual((comparison['paired_windows'], comparison['excluded_windows']), (2, 1))
        self.assertEqual(comparison['fixed']['mean_us'], 16000/3)
        self.assertEqual(comparison['balanced']['mean_us'], 11000/3)
        self.assertEqual(comparison['balanced_faster_windows'], 1)
        self.assertEqual(comparison['median_saved_us'], 1000)
        self.assertNotIn('fixed', p.summarize(rows[5])['copy_comparison'])

    def test_paired_and_flush(self):
        rows = ['fb_copy: at_ms 115000 paired 0 frames 2 total_us 15000 over8 1 max_us 9000',
                'fb_copy: at_ms 115000 paired 1 frames 2 total_us 11000 over8 0 max_us 6000',
                'fb_flush: at_ms 115000 gaps 2 total_us 57000 over20 1 over34 1 max_us 40000 pauses 3']
        report = p.summarize('\n'.join(rows + [rows[2].replace('57000', '61000'), rows[2]]))
        self.assertEqual(report['paired_comparison']['median_saved_us'], 2000)
        self.assertEqual(report['copy_comparison']['paired_windows'], 0)
        self.assertEqual(len(report['flush_summaries']), 1)
        self.assertEqual(report['rejected_interleaved_lines'], [4])

    def test_spare_threshold_cutoff_and_dedup(self):
        row = 'fb_spare: at_ms 110000 slot 2 frames 3 total_us 25001 over8 2 max_us 9000'
        rows = [row.replace('110000', '109999'), row, row, 'fb_spare_nc: Normal NC range',
                'fb_spare: at_ms 115000 slot 2 frames 1 total_us 8000 over8 0 max_us 8000']
        report = p.summarize('\n'.join(rows))
        self.assertEqual(report['rejected_interleaved_lines'], [])
        self.assertEqual(report['spare_summaries'], [
            dict(line=2, at_ms=110000, slot=2, frames=3, total_us=25001, over8=2, max_us=9000),
            dict(line=5, at_ms=115000, slot=2, frames=1, total_us=8000, over8=0, max_us=8000)])
        self.assertEqual(report['spare_by_slot'], {'slot2': dict(frames=4, mean_us=33001/4,
                                                                  fraction_over8=0.5, max_us=9000)})
        self.assertEqual(report['spare_comparison'], dict(matched_windows=0, excluded_windows=2))
        self.assertEqual(p.summarize('')['spare_by_slot'], {})

    def test_spare_rejects_malformed_overflow_and_impossible_stats(self):
        row = 'fb_spare: at_ms 120000 slot 1 frames 3 total_us 17001 over8 2 max_us 9000'
        bad = [row + ' mixed', row[:-5], row.replace(' slot', '  slot'),
               row.replace('120000', '9' * 5000), row.replace('120000', str(2**64)),
               row.replace('17001', str(2**64)), row.replace('17001', '017001'),
               row.replace('17001', '１７００１'), row.replace('9000', '-9000'),
               row.replace('frames 3', f'frames {2**32}'), row.replace('frames 3', 'frames 0'),
               row.replace('over8 2', 'over8 4'), row.replace('over8 2', 'over8 0'),
               row.replace('17001', '17000'), row.replace('17001', '26001'),
               'fb_spare: at_ms 120000 slot 0 frames 1 total_us 8000 over8 1 max_us 8000',
               f'fb_spare: at_ms 120000 slot 0 frames 1 total_us {2**32} over8 1 max_us {2**32}']
        bad.extend(row.replace('slot 1', 'slot ' + slot) for slot in ('3', '01', '-1', '+1'))
        report = p.summarize('\n'.join(bad + [row]))
        self.assertEqual(report['rejected_interleaved_lines'], list(range(1, len(bad) + 1)))
        self.assertEqual([r['line'] for r in report['spare_summaries']], [len(bad) + 1])

    def test_spare_comparison_only_matches_complete_unambiguous_windows(self):
        def row(at, slot, n, cost):
            return f'fb_spare: at_ms {at} slot {slot} frames {n} total_us {n*cost} over8 {n if cost > 8000 else 0} max_us {cost}'
        rows = [row(115000, 2, 3, 4000), row(120000, 1, 1, 6000), row(115000, 0, 2, 9000),
                row(115000, 1, 1, 8000), row(120000, 0, 1, 4000), row(120000, 2, 1, 6000),
                row(125000, 0, 1, 1000),  # incomplete
                row(130000, 0, 1, 1000), row(130000, 1, 1, 2000), row(130000, 2, 1, 3000),
                row(130000, 1, 1, 4000),  # conflicting slot 1
                row(135000, 1, 1, 5000), row(135000, 1, 1, 6000), row(135000, 2, 1, 7000)]
        report = p.summarize('\n'.join(rows + [rows[0]]))
        self.assertEqual(report['spare_by_slot']['slot0']['frames'], 5)
        comp = report['spare_comparison']
        self.assertEqual((comp['matched_windows'], comp['excluded_windows']), (2, 3))
        self.assertEqual(comp['slot0'], dict(frames=3, mean_us=22000/3, fraction_over8=2/3, max_us=9000))
        self.assertEqual(comp['slot1']['mean_us'], 7000)
        self.assertEqual(comp['slot2']['mean_us'], 4500)
        self.assertEqual(comp['spares']['mean_us'], 32000/6)
        self.assertEqual(comp['spares_faster_windows'], 1)
        self.assertEqual(comp['median_saved_us'], 1000)  # median of +4000 and -2000 us

    def test_gpu_cp_retained_copies_cutoff_and_interleaving(self):
        early = cp(8, 45215538, 3291095, 1)
        mixed = cp(44, 321733102, 23417938, 13)
        bare = cp(22, 19942506, 1451553, 35)
        later = cp(94, 90552701, 6591035, 161)
        lines = ['other\vtext', early, 'bytes are cop' + mixed, bare, later,
                 '[  109.999999]: ' + early, 'bytes are cop[   64.555038]: ' + mixed,
                 bare, '[  110.000000]: ' + later, '[  110.000000]: ' + later]
        report = p.summarize('\r\n'.join(lines))
        self.assertEqual(report['rejected_interleaved_lines'], [3, 7])
        self.assertEqual([(r['line'], r['at_us']) for r in report['gpu_cp_summaries']],
                         [(4, None), (6, 109999999), (9, 110000000)])
        self.assertEqual(report['gpu_cp_totals']['samples'], 124)
        self.assertEqual(report['gpu_cp_after']['samples'], 94)
        reverse = p.summarize('\n'.join(reversed(lines)), after=109.999999)
        self.assertEqual(reverse['gpu_cp_totals'], report['gpu_cp_totals'])
        self.assertEqual(reverse['gpu_cp_after']['samples'], 102)

    def test_gpu_cp_weights_by_ticks_not_windows_or_jobs(self):
        # Two 1 ms jobs at 100 MHz, one 8 ms job at 600 MHz.
        rows = [cp(2, 200000, 38400, 3, 4), cp(1, 4800000, 153600, 5, 6), cp(0, 0, 0, 7, 8)]
        report = p.summarize('\n'.join(rows))
        self.assertEqual([r['effective_khz'] for r in report['gpu_cp_summaries']], [100000, 600000, None])
        self.assertEqual(report['gpu_cp_totals'], dict(windows=3, sampled_windows=2, samples=3,
                         cycles=5000000, ticks=192000, short=15, rejected=18, requested_khz=596000,
                         effective_khz=500000))
        self.assertIsNone(report['gpu_cp_after']['effective_khz'])
        self.assertEqual(report['rejected_interleaved_lines'], [])
        self.assertTrue(any('clock gating' in s and 'PLL' in s for s in report['limits']))
        mixed = p.summarize('\n'.join([cp(), cp(requested=400000)]))['gpu_cp_totals']
        self.assertIsNone(mixed['requested_khz'])

    def test_gpu_cp_empty_windows_and_conflicts(self):
        empty = cp(0, 0, 0)
        rows = [empty, '[  110.000000]: ' + empty, '[  111.000000]: ' + empty,
                '[  112.000000]: ' + cp(0, 0, 0, 4, 5), cp(), '[  113.000000]: ' + cp(),
                '[113.000000]: ' + cp(cycles=595000)]
        report = p.summarize('\n'.join(rows))
        self.assertEqual(report['rejected_interleaved_lines'], [6, 7])
        stats = report['gpu_cp_totals']
        self.assertEqual(stats, report['gpu_cp_after'])
        self.assertEqual((stats['windows'], stats['sampled_windows'], stats['samples']), (3, 0, 0))
        self.assertEqual((stats['short'], stats['rejected']), (4, 5))
        self.assertIsNone(stats['effective_khz'])
        missing = p.summarize('gpu_cp=1')['gpu_cp_totals']
        self.assertEqual(missing['windows'], 0)
        self.assertIsNone(missing['effective_khz'])
        self.assertIsNone(missing['requested_khz'])

    def test_gpu_cp_inclusive_sample_bounds(self):
        max32 = 2**32 - 1
        rows = [cp(cycles=1), cp(cycles=768000), cp(2, 2, 38400), cp(1, 768000000, 19200000),
                cp(max32, max32 * 768000000, max32 * 19200000, max32, max32, max32)]
        report = p.summarize('\n'.join(rows))
        self.assertEqual(report['rejected_interleaved_lines'], [])
        self.assertEqual([r['effective_khz'] for r in report['gpu_cp_summaries']], [1, 768000, 1, 768000, 768000])

    def test_gpu_cp_rejects_impossible_and_corrupt_records(self):
        bad = [cp(0, 1, 0), cp(0, 0, 1), cp(1, 0, 0), cp(cycles=0), cp(2, 1, 38400),
               cp(ticks=19199), cp(ticks=19200001), cp(2, 2, 38399), cp(2, 2, 38400001),
               cp(cycles=768001), cp(2, 1536001, 38400), cp(requested=0), cp(cycles=2**64),
               cp(ticks=2**64), cp(2**32, 2**32, 19200 * 2**32), cp(short=2**32),
               cp(rejected=2**32), cp(requested=2**32), cp(short='9' * 5000), cp(short='01'),
               cp(rejected='０'), cp(samples='+1'), cp(cycles=-1), cp().replace(' ticks', '  ticks'),
               cp() + ' mixed', cp() + '\vother', cp().split(' requested')[0], cp() + cp(),
               '[110.123]: ' + cp(), '[110.000000] ' + cp(), '[18446744073709.551616]: ' + cp()]
        report = p.summarize('\n'.join(bad))
        self.assertEqual(report['rejected_interleaved_lines'], list(range(1, len(bad) + 1)))
        self.assertEqual(report['gpu_cp_summaries'], [])

    def test_production_timing_records_fit_serial_buffer(self):
        source = (root / 'drivers/iokit/MiniIOMobileFramebuffer.cpp').read_text()
        calls = re.findall(r'IOLog\("(?:fbperf(?:_queue)?|fb_overlap|fb_copy|fb_spare|fb_flush):.*?\);', source, re.S)
        self.assertEqual(len(calls), 6)
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdarg>
#include <climits>
static void IOLog(const char *fmt, ...) {
 char out[512]; va_list ap; va_start(ap, fmt);
 int n=vsnprintf(out, sizeof(out), fmt, ap); va_end(ap);
 assert(n > 0 && n <= 255 && out[n-1] == '\n');
 fputs(out, stdout);
}
int main() {
 const uint64_t atMs=UINT64_MAX, nanos=UINT64_MAX, drawing=UINT64_MAX,
   waiting=UINT64_MAX, beat=UINT64_MAX;
 const uint64_t NSEC_PER_MSEC=1000000, NSEC_PER_USEC=1000;
 const unsigned fStatHeld=UINT_MAX, fStatLost=UINT_MAX, fStatSwapsLate=UINT_MAX;
 const unsigned fStatOverlap=UINT_MAX, fStatFlips=UINT_MAX;
 const unsigned i=1, gRowBalance=1, fFlushGaps=UINT_MAX, fFlushOver20=UINT_MAX,
   fFlushOver34=UINT_MAX, fFlushWorst=UINT_MAX, fFlushPauses=UINT_MAX;
 const uint64_t fFlushTotalUs=UINT64_MAX;
 const struct { unsigned count; uint64_t total; unsigned over8, worst; } stat =
   {UINT_MAX, (uint64_t)UINT_MAX * UINT_MAX, UINT_MAX, UINT_MAX};
 const unsigned counts[]={1, UINT_MAX};
 for (unsigned fStatFrames: counts) for (unsigned fStatOnBeat: counts) {
'''
        with tempfile.TemporaryDirectory(prefix='fbperf-', dir='/tmp') as tmp:
            code = Path(tmp) / 'test.cpp'
            code.write_text(harness + '\n'.join(calls) + '\n}}\n')
            binary = Path(tmp) / 'test'
            for flags in ([], ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']):
                subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', *flags, str(code), '-o', str(binary)], check=True)
                output = subprocess.check_output([str(binary)], text=True)
                report = p.summarize(output)
                self.assertEqual(len(report['driver_summaries']), 2)
                self.assertEqual(len(report['balanced_copy_summaries']), 1)
                self.assertEqual(len(report['spare_summaries']), 1)
                self.assertEqual(report['spare_summaries'][0]['at_ms'], 2**64 - 1)
                self.assertEqual(report['spare_summaries'][0]['total_us'], (2**32 - 1)**2)


if __name__ == '__main__':
    unittest.main()
