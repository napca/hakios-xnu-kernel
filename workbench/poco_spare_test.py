#!/usr/bin/env python3
"""Host checks for the POCO splash NC reservation and per-destination copy timers."""
from pathlib import Path
import os
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'drivers/iokit/MiniIOMobileFramebuffer.cpp').read_text()


def block(start, end):
    pos = source.index(start)
    return source[pos:source.index(end, pos)]


def function(name):
    return block('static bool\n' + name + '(', '\n}\n') + '\n}\n'


# Keep the production selection and accounting on either side of the worker join.
select = block('const bool eligible = fOverlapCopies', 'IOLockLock(fHelperLock);')
account = block('if (measure || destination != FLIP_NONE) {', '\n}\n')
test = r'''
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

struct hakios_board {
    const char *name, *soc;
    struct { uint32_t scanout_pipe, ctl0, flip_region; } display;
};
static uint32_t gSpareNC = 1, gFlipOverlap = 1, gRowBalance, gPairCopy;
static uint64_t hakios_normal_nc_lo, hakios_normal_nc_hi;
@ADMIT@

static void admission() {
    hakios_board poco = {"beryllium", "sdm845", {0x0ae05000, 0x0ae02000, 0x02400000}};
    const hakios_board *board = &poco;
    uint64_t base = 0x9d400000;
    size_t frame = 10u << 20;
    unsigned count = 3, width = 1080, height = 2246, stride = 4320;
    auto admit = [&] { return pocoSpareNC(board, base, frame, count, width, height, stride); };
    unsigned refusals = 0;
    auto reject = [&] {
        const auto lo = hakios_normal_nc_lo, hi = hakios_normal_nc_hi;
        assert(!admit());
        assert(hakios_normal_nc_lo == lo && hakios_normal_nc_hi == hi);
        ++refusals;
    };
    // Change one input at a time, restoring it before the next guard.
    auto invalid = [&](auto &field, auto value) {
        auto saved = field;
        field = value;
        reject();
        field = saved;
    };
    invalid(gSpareNC, 0); invalid(gSpareNC, 2);
    invalid(gFlipOverlap, 0); invalid(gFlipOverlap, 2);
    invalid(gRowBalance, 1); invalid(gRowBalance, 2);
    invalid(gPairCopy, 1); invalid(gPairCopy, 2);
    invalid(board, nullptr);
    invalid(poco.name, nullptr); invalid(poco.name, "beryllium-x");
    invalid(poco.soc, nullptr); invalid(poco.soc, "sdm855");
    invalid(poco.display.scanout_pipe, 0x0ae06000);
    invalid(poco.display.ctl0, 0x0ae03000);
    invalid(poco.display.flip_region, 0x02500000);
    invalid(base, base + 4096); invalid(base, base + (1ULL << 32));
    invalid(frame, frame - 1); invalid(frame, frame + 1);
    invalid(count, 2); invalid(count, 4);
    invalid(width, 1079); invalid(height, 2247); invalid(stride, 4352);
    invalid(hakios_normal_nc_lo, 0x1000);
    invalid(hakios_normal_nc_hi, 0x2000);
    hakios_normal_nc_lo = 0x1000; hakios_normal_nc_hi = 0x2000;
    reject();
    hakios_normal_nc_lo = hakios_normal_nc_hi = 0;
    assert(admit());
    assert(hakios_normal_nc_lo == 0x9de00000 && hakios_normal_nc_hi == 0x9f200000);
    assert(hakios_normal_nc_lo == base + frame && hakios_normal_nc_hi - hakios_normal_nc_lo == 2 * frame);
    reject(); // even a second claim of exactly the same range must fail
    printf("pocoSpareNC: [0x9de00000, 0x9f200000), two 10 MiB spares; %u unchanged refusals PASS\n", refusals);
}

@DEFS@
@JOB@
@BALANCE@
struct Timers {
    @STATS@
    bool fOverlapCopies = true, fFlipQuiescing = false, fGraphics = true;
    unsigned fFlipCount = 3, fCopySequence = 0, fRowBytes = 4320, fPanelWidth = 1080, fPanelHeight = 2246;
    uint8_t buffers[4];
    uint8_t *fFlipVirt[3] = {buffers, buffers+1, buffers+2};
    uint8_t *fBase = buffers, *fRecBase = nullptr, *fBackBuffer = nullptr;
    uint64_t ticks = 100;
    unsigned reads = 0;
    uint64_t mach_absolute_time() { ++reads; return ticks; }
    static uint64_t micros(uint64_t t) { return t; }
    void copy(RowJob job, unsigned duration) {
        @SELECT@
        ticks += duration;
        @ACCOUNT@
    }
};

static void timing() {
    Timers t{};
    t.fSpareNC = true;
    RowJob job{};
    job.unscaled = true;
    job.px1 = job.cx1 = job.sw = 1080;
    job.py1 = job.cy1 = job.sh = 2246;
    job.stride = 4320;
    unsigned skipped = 0;
    auto skip = [&](auto &field, auto value) {
        auto saved = field;
        field = value;
        t.copy(job, 9000);
        field = saved;
        assert(t.reads == 0);
        ++skipped;
    };
    skip(t.fBase, t.buffers+3);
    skip(t.fSpareNC, false); skip(t.fOverlapCopies, false);
    skip(t.fFlipQuiescing, true); skip(t.fGraphics, false); skip(t.fFlipCount, 2);
    skip(t.fBackBuffer, t.fBase); skip(t.fRecBase, t.fBase);
    skip(job.px0, 1); skip(job.sw, 1079); skip(job.sx, 1); skip(job.stride, 4319);
    skip(job.over, true); skip(job.unscaled, false); skip(job.target, 1); skip(job.cy1, 2245);

    // Slot zero is the firmware baseline. Only slots one and two are NC.
    for (unsigned i = 0; i < 3; ++i) {
        t.fBase = t.fFlipVirt[i];
        t.copy(job, 8000 + i);
    }
    job.stride = 4352;
    t.copy(job, 7000);
    assert(t.reads == 8);
    for (unsigned i = 0; i < 3; ++i) {
        const auto &s = t.fSpareTime[i];
        assert(s.count == (i == 2 ? 2u : 1u));
        assert(s.total == 8000 + i + (i == 2 ? 7000 : 0));
        assert(s.worst == 8000 + i && s.over8 == (i != 0));
    }
    assert(!t.fCopyTime[0].count && !t.fCopyTime[1].count);
    printf("copy timing: slots 0/1/2, padded stride, 8 ms threshold and %u exclusions PASS\n", skipped);
}

int main() {
    admission();
    timing();
}
'''

for tag, code in {
    'ADMIT': function('pocoSpareNC'),
    'DEFS': block('#define FLIP_BUFFERS', '\n') + '\n' + block('#define FLIP_NONE', '\n'),
    'JOB': block('struct RowJob {', 'void\nIOMobileFramebuffer::drawRows'),
    'BALANCE': function('balanceCopy'),
    'STATS': block('struct CopyTime {', 'bool fSpareNC;') + 'bool fSpareNC;',
    'SELECT': select,
    'ACCOUNT': account,
}.items():
    test = test.replace(f'@{tag}@', code)

with tempfile.TemporaryDirectory(prefix='poco-spare-') as tmp:
    exe = Path(tmp) / 'spare'
    for mode, flags in [('normal', ['-O2']),
                        ('ASan/UBSan', ['-O1', '-fsanitize=address,undefined',
                                        '-fno-omit-frame-pointer', '-fno-sanitize-recover=all'])]:
        print('POCO spare:', mode, *flags, flush=True)
        subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                        *flags, '-x', 'c++', '-', '-o', exe], text=True, input=test, check=True)
        subprocess.run([exe], timeout=30, check=True)
