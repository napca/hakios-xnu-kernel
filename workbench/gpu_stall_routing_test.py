#!/usr/bin/env python3
"""Compile actual IB register reader and owner routing, including drained IBs."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
driver = (root / 'drivers/board/adreno.c').read_text()
board = (root / 'drivers/iokit/BoardGPU.cpp').read_text()
reader = 'void\nhakios_gpu_ib(' + driver.split('void\nhakios_gpu_ib(', 1)[1].split('\n/* A submission', 1)[0]
routing = 'static void\ngpuSayWhose(' + board.split('static void\ngpuSayWhose(', 1)[1].split('\nbool\nHakiosGPUUserClient::initWithTask', 1)[0]
test = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
enum { CP_IB1_BASE=0, CP_IB1_REM_SIZE=8, CP_IB2_BASE=12, CP_IB2_REM_SIZE=20, GPU_CLIENTS=1 };
static struct { unsigned base=0; } gpu;
static uint32_t regs[6];
static uint32_t rd(unsigned at) { assert(at/4<6); return regs[at/4]; }
static unsigned calls, unknown;
static bool inactive;
struct Client {
 bool says(uint64_t address, const char *label) {
  ++calls; assert(address==0x12323280000ULL);
  assert((strstr(label,"inactive")!=nullptr)==inactive);
  if(inactive) assert(strstr(label,"not execution cursor"));
  return true;
 }
};
static Client *gGPUClients[1];
static void IOLog(const char *, ...) { ++unknown; }
READER
ROUTING
int main() {
 Client c; gGPUClients[0]=&c;
 regs[0]=0x23280000; regs[1]=0x123; regs[2]=0;
 uint64_t ib[2]; uint32_t remaining[2];
 hakios_gpu_ib(ib,remaining);
 assert(ib[0]==0x12323280000ULL && remaining[0]==0 && ib[1]==0);
 inactive=true; gpuSayWhose(); assert(calls==1 && unknown==0);
 regs[2]=17; inactive=false; gpuSayWhose(); assert(calls==2);
 gGPUClients[0]=nullptr; gpuSayWhose(); assert(calls==2 && unknown==1);
 regs[0]=regs[1]=regs[2]=0; gpuSayWhose(); assert(unknown==1);
 puts("stall routing: active, drained, unknown and zero IB bases pass");
}
'''.replace('READER', reader).replace('ROUTING', routing)
with tempfile.TemporaryDirectory(prefix='gpu-routing-') as d:
    cpp = Path(d) / 'test.cpp'
    cpp.write_text(test)
    exe = Path(d) / 'test'
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', *shlex.split(os.environ.get('GPU_TEST_FLAGS', '')), str(cpp), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
