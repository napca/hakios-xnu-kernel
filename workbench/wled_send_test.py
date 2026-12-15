#!/usr/bin/env python3
"""Compile the production WLED sender against a recording/fault-injecting bus."""
from pathlib import Path
import os
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'drivers/board/backlight.c').read_text()
sender = source[source.index('#define WLED_SINK_PERIPH'):source.index('static bool\nwled_start(')]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
static bool broken, expect_lock;
static unsigned count, locks, unlocks, fail_at;
static uint8_t regs[14], values[14];
static void hakios_spmi_lock(void) { assert(expect_lock && locks == unlocks); locks++; }
static void hakios_spmi_unlock(void) { assert(expect_lock && locks == unlocks + 1); unlocks++; }
static char message[160];
#define say(...) ((void)snprintf(message, sizeof(message), __VA_ARGS__))
static const char *hakios_spmi_write(uintptr_t base, uint8_t reg, uint8_t value) {
    assert(base == 1 && count < 14 && locks == unlocks + expect_lock);
    regs[count] = reg; values[count++] = value;
    return count == fail_at ? "injected" : NULL;
}
'''
tests = r'''
static void reset(void) {
    count = locks = unlocks = fail_at = 0; broken = false; wled_write_base = 1; wled_mixed = true;
    expect_lock = true; message[0] = 0;
}
static void check_stop(bool quiescing, unsigned failure) {
    reset(); fail_at = failure; expect_lock = !quiescing;
    wled_stop(quiescing);
    assert(locks == expect_lock && unlocks == expect_lock && !wled_write_base);
    assert(strstr(message, failure ? "restore failed (injected)" : "restored strings"));
    /* Brightness stops at the first error; CABC still attempts every string. */
    unsigned sent = failure && failure <= 10 ? failure : 10;
    assert(count == sent + 4);
    for (unsigned i = 0; i < sent && i < 8; i++) {
        unsigned raw = 2047 - 257 * (i / 2);
        assert(regs[i] == 0x57 + 0x10 * (i / 2) + i % 2);
        assert(values[i] == (i % 2 ? raw >> 8 : raw & 255));
    }
    if (sent >= 9) assert(regs[8] == 0x47 && values[8] == 0);
    if (sent == 10) assert(regs[9] == 0x47 && values[9] == 15);
    for (unsigned s = 0; s < 4; s++) {
        assert(regs[sent+s] == 0x56 + 0x10*s && values[sent+s] == 0x80 + s);
    }
    expect_lock = true;
    assert(!wled_send(1) && count == sent + 4 && locks == unlocks);
}
int main(void) {
    unsigned levels[] = {0, 12, 2047, 4095, 4096, UINT32_MAX};
    for (unsigned i = 0; i < sizeof(levels)/sizeof(levels[0]); i++) {
        reset(); assert(wled_send(levels[i]));
        unsigned raw = levels[i] > 4095 ? 4095 : levels[i];
        assert(count == 10 && locks == 1 && unlocks == 1 && !broken && !wled_mixed);
        for (unsigned s = 0; s < 4; s++) {
            assert(regs[2*s] == 0x57 + 0x10*s && values[2*s] == (raw & 255));
            assert(regs[2*s+1] == 0x58 + 0x10*s && values[2*s+1] == (raw >> 8));
        }
        assert(regs[8] == 0x47 && values[8] == 0);
        assert(regs[9] == 0x47 && values[9] == 15);
    }
    for (unsigned failure = 1; failure <= 10; failure++) {
        reset(); fail_at = failure;
        assert(!wled_send(1234) && broken && count == failure && wled_mixed);
        assert(locks == 1 && unlocks == 1);
    }
    reset(); wled_write_base = 0;
    assert(!wled_send(1234) && !count && locks == 1 && unlocks == 1);
    for (unsigned s = 0; s < 4; s++) {
        wled_restore[s] = 2047 - 257 * s;
        wled_cabc[s] = 0x80 + s;
    }
    for (unsigned failure = 0; failure <= 14; failure++) {
        check_stop(false, failure);
        check_stop(true, failure);
    }
    puts("WLED: levels, sync, locked rollback and lock-free quiesce (success + 14 failures each) PASS");
}
'''
with tempfile.TemporaryDirectory(prefix='wled-send-') as tmp:
    path = Path(tmp)
    (path / 'test.c').write_text(harness + sender + tests)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    *os.environ.get('CFLAGS', '').split(), str(path / 'test.c'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)
