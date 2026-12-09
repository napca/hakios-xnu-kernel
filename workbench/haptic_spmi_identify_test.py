#!/usr/bin/env python3
"""Compile the production identification branch with a read-only arbiter seam."""
from pathlib import Path
import subprocess
import tempfile
import unittest


class Identify(unittest.TestCase):
    def test_read_only_paths(self):
        source = (Path(__file__).resolve().parents[1] / 'drivers/board/haptic.c').read_text()
        body = source.split('void\nhakios_haptic_init(void)\n{', 1)[1].split(
            '\n\tif (!PE_parse_boot_argn("haptic",', 1)[0]
        # The production branch returns before the unrelated AW86927 backend.
        harness = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdarg>
using thread_t = int;
using vm_offset_t = uintptr_t;
struct hakios_spmi { uint32_t channels = 3; };
struct Board { struct { uint16_t peripheral = 0x3c0; } haptic_spmi; } board;
static bool mapped = true, locked, fail_read, present = true;
static unsigned reads, locks;
static Board *hakios_board() { return &board; }
static bool PE_parse_boot_argn(const char *, uint32_t *v, unsigned) { *v=1; return true; }
static bool hakios_spmi_map(hakios_spmi *) { return mapped; }
static uint32_t hakios_spmi_channel_map(hakios_spmi *, uint32_t n) { return present && n==1 ? 0x3c000 : 0; }
#define SPMI_ID_OF(v) (((v)>>8)&0xfff)
static uintptr_t hakios_spmi_observer(hakios_spmi *, uint32_t n) { assert(n==1); return 0x1000; }
static void hakios_spmi_lock() { assert(!locked); locked=true; ++locks; }
static void hakios_spmi_unlock() { assert(locked); locked=false; }
static const char *hakios_spmi_read(uintptr_t a, uint8_t reg, uint8_t *b, uint32_t n) {
 assert(locked && a==0x1000 && reg==4 && n==2); ++reads; b[0]=0x0b; b[1]=1;
 return fail_read ? "failure" : nullptr;
}
static void say(const char *, ...) {}
static void identify() {
'''
        harness += body + '\n}\n'
        harness += r'''
int main() {
 identify(); assert(reads==1 && locks==1 && !locked);
 fail_read=true; identify(); assert(reads==2 && !locked);
 present=false; identify(); assert(reads==2);
 present=true; mapped=false; identify(); assert(reads==2);
 mapped=true; board.haptic_spmi.peripheral=0; identify(); assert(reads==2);
 board.haptic_spmi.peripheral=0x1000; identify(); assert(reads==2);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'test.cpp'
            src.write_text(harness)
            exe = Path(tmp) / 'test'
            subprocess.run(['c++', '-std=c++17', '-fsanitize=address,undefined',
                            str(src), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == '__main__':
    unittest.main()
