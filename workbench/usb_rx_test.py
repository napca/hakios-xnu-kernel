#!/usr/bin/env python3
"""Exercise the imported USB receive path, not a second protocol implementation."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'drivers/board/usb.c').read_text()
body = source[source.index('static inline uint16_t\nle16_at'):source.index('/* the next frame out,')]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define UD_TRB_RX 0
#define UD_RX 32
#define UD_RX_MAX 16384
#define UD_FRAME_MAX 1536
#define ETHER_HDR_LEN 14
#define ETHER_MAX_LEN 1518
#define ETHER_CRC_LEN 4
#define NTH16_SIG 0x484d434e
#define NDP16_SIG 0x304d434e
static _Alignas(uint32_t) unsigned char memory[UD_RX + UD_RX_MAX];
static struct { uintptr_t dma; bool ncm, configured; unsigned rx_bad; } ud;
static unsigned frames, armed;
static void ud_rx_frame(uint32_t at, uint32_t len) {
 assert(at>=UD_RX && at+len<=sizeof(memory)); assert(len>=14 && len<=1514); frames++;
}
static void ud_rx_arm(void) { armed++; }
static int say(const char *f, ...) { (void)f; return 0; }
'''
harness += body + r'''
static void put16(unsigned at, unsigned value) { memory[UD_RX+at]=value; memory[UD_RX+at+1]=value>>8; }
static void put32(unsigned at, unsigned value) { put16(at,value); put16(at+2,value>>16); }
static void reset(bool ncm, unsigned actual) {
 memset(memory,0,sizeof(memory)); ud.dma=(uintptr_t)memory; ud.ncm=ncm; ud.configured=true;
 ud.rx_bad=frames=armed=0;
 ((uint32_t *)memory)[2]=(ncm?UD_RX_MAX:UD_FRAME_MAX)-actual;
}
static void block(void) {
 reset(true,128); put32(0,NTH16_SIG); put16(4,12); put16(8,128); put16(10,12);
 put32(12,NDP16_SIG); put16(16,16); put16(20,32); put16(22,60);
}
static void rejected(void) { ud_rx_done(); assert(frames==0 && armed==1 && ud.rx_bad==1); }
int main(void) {
 reset(false,60); ud_rx_done(); assert(frames==1 && armed==1 && !ud.rx_bad);
 reset(false,0); rejected(); reset(false,13); rejected(); reset(false,1515); rejected();
 /* A bogus residual used to underflow, passing a >4-GiB apparent buffer to DHCP. */
 reset(false,60); ((uint32_t *)memory)[2]=UD_FRAME_MAX+1; rejected();
 reset(true,0); rejected();
 reset(true,128); ((uint32_t *)memory)[2]=UD_RX_MAX+1; rejected();
 block(); ud_rx_done(); assert(frames==1 && armed==1 && !ud.rx_bad);
 /* USB padding beyond wBlockLength is not part of the NTB. */
 block(); put16(8,96); ud_rx_done(); assert(frames==1 && !ud.rx_bad);
 block(); put16(4,11); rejected();
 block(); put16(8,129); rejected();
 block(); put16(8,80); rejected();  /* frame crosses declared block */
 block(); put16(10,10); rejected(); /* table overlaps NTH */
 block(); put16(10,13); rejected(); /* table misaligned */
 block(); put16(16,15); rejected();
 block(); put16(16,18); rejected();
 block(); put32(12,0x314d434e); rejected(); /* unsupported CRC format */
 block(); put16(20,127); put16(22,14); rejected();
 block(); put16(20,32); put16(22,13); rejected();
 block(); put16(20,0); put16(22,60); rejected();
 block(); put16(24,32); put16(26,60); rejected(); /* missing terminating pair */
 block(); put16(18,12); rejected(); /* cyclic next-NDP, no partial delivery */
 block(); put16(18,13); rejected();
 /* A second table must be valid before any frames are published. */
 block(); put16(18,96); rejected();
 block(); put16(18,96); put32(96,NDP16_SIG); put16(100,16); put16(104,32); put16(106,60);
 ud_rx_done(); assert(frames==2 && !ud.rx_bad);
  block(); ud.configured=false; ud_rx_done(); assert(frames==1 && !armed);
  /* Deterministic mutations exercise production bounds under the sanitizers. */
  uint32_t random=0x845;
  for(unsigned trial=0;trial<20000;trial++) {
   block();
   for(unsigned mutation=0;mutation<4;mutation++) {
    random=random*1664525u+1013904223u; unsigned at=random%128;
    random=random*1664525u+1013904223u; memory[UD_RX+at]=(uint8_t)(random>>24);
   }
   ud_rx_done(); assert(armed==1 && (!ud.rx_bad || frames==0));
  }
 puts("USB RX: residual bounds, ECM sizes, NTH/NDP lengths, padding, chains, cycles and no partial delivery PASS");
}
'''
with tempfile.TemporaryDirectory(prefix='usb-rx-', dir='/tmp') as tmp:
    src = Path(tmp) / 'test.c'
    src.write_text(harness)
    for flags in ([], ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-sanitize-recover=undefined']):
        exe = Path(tmp) / ('sanitized' if flags else 'normal')
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        *flags, str(src), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
