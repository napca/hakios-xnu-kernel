#!/usr/bin/env python3
"""Run the actual general-register-only ARM64 panel copy on padded rows."""
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1] / 'drivers/iokit/MiniIOMobileFramebuffer.cpp').read_text()
body = src[src.index('static inline void\ncopyPanelRow'):src.index('struct RowJob {')]
test = 'typedef unsigned char uint8_t; typedef unsigned long uint64_t;\n' + body + r'''
static unsigned char in[2246][4352] __attribute__((aligned(64)));
static unsigned char out[2246 * 4320 + 128] __attribute__((aligned(64)));
void _start(void) {
 unsigned bad = 0;
 for (unsigned y=0; y<2246; y++) {
  for (unsigned x=0; x<4352; x++) in[y][x]=(y*17+x*29+1)&255;
  copyPanelRow(out+64+y*4320, in[y]);
  for (unsigned x=0; x<4320; x++) bad |= out[64+y*4320+x] != ((y*17+x*29+1)&255);
  for (unsigned x=0; x<64; x++) bad |= out[64+(y+1)*4320+x] != 0 || out[x] != 0;
 }
 __asm__ volatile("mov w0, %w0\nmov x8, #93\nsvc #0" : : "r"(bad) : "x0", "x8");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'pair'
    subprocess.run(['clang', '--target=aarch64-linux-gnu', '-fuse-ld=lld', '-static', '-nostdlib',
                    '-ffreestanding', '-mgeneral-regs-only', '-O2', '-x', 'c', '-', '-o', exe],
                   input=test, text=True, check=True)
    subprocess.run(['qemu-aarch64', exe], check=True, timeout=30)
    print('ARM64 padded 1080x2246 panel copy and guards PASS')
