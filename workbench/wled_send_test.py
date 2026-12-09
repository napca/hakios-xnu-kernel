#!/usr/bin/env python3
"""Compile the production WLED sender against a recording/fault-injecting bus."""
from pathlib import Path
import os
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'drivers/board/backlight.c').read_text()
constants = source[source.index('#define WLED_SINK_PERIPH'):source.index('static struct hakios_spmi wled_arb;')]
sender = source[source.index('static bool\nwled_send('):source.index('static bool\nwled_start(')]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
static uintptr_t wled_write_base;
static bool broken;
static unsigned count, locks, unlocks, fail_at;
static uint8_t regs[10], values[10];
static void hakios_spmi_lock(void) { locks++; }
static void hakios_spmi_unlock(void) { unlocks++; }
#define say(...) ((void)0)
static const char *hakios_spmi_write(uintptr_t base, uint8_t reg, uint8_t value) {
    assert(base == 1 && count < 10 && locks == unlocks + 1);
    regs[count] = reg; values[count++] = value;
    return count == fail_at ? "injected" : NULL;
}
'''
tests = r'''
static void reset(void) {
    count = locks = unlocks = fail_at = 0; broken = false; wled_write_base = 1;
}
int main(void) {
    unsigned levels[] = {0, 12, 2047, 4095, 4096, UINT32_MAX};
    for (unsigned i = 0; i < sizeof(levels)/sizeof(levels[0]); i++) {
        reset(); assert(wled_send(levels[i]));
        unsigned raw = levels[i] > 4095 ? 4095 : levels[i];
        assert(count == 10 && locks == 1 && unlocks == 1 && !broken);
        for (unsigned s = 0; s < 4; s++) {
            assert(regs[2*s] == 0x57 + 0x10*s && values[2*s] == (raw & 255));
            assert(regs[2*s+1] == 0x58 + 0x10*s && values[2*s+1] == (raw >> 8));
        }
        assert(regs[8] == 0x47 && values[8] == 0);
        assert(regs[9] == 0x47 && values[9] == 15);
    }
    for (unsigned failure = 1; failure <= 10; failure++) {
        reset(); fail_at = failure;
        assert(!wled_send(1234) && broken && count == failure);
        assert(locks == 1 && unlocks == 1);
    }
    reset(); wled_write_base = 0;
    assert(!wled_send(1234) && !count && !locks && !unlocks);
    puts("WLED production sender: levels, rising sync edge and all bus failures PASS");
}
'''
with tempfile.TemporaryDirectory(prefix='wled-send-') as tmp:
    path = Path(tmp)
    (path / 'test.c').write_text(harness + constants + sender + tests)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    *os.environ.get('CFLAGS', '').split(), str(path / 'test.c'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)
