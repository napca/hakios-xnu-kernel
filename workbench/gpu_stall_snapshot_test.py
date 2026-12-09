#!/usr/bin/env python3
"""Compile actual stall-owner/snapshot method with bounded descriptor stubs."""
import os
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'drivers/iokit/BoardGPU.cpp').read_text()
method = 'bool\nHakiosGPUUserClient::says(' + source.split('bool\nHakiosGPUUserClient::says(', 1)[1].split('\nstatic void\ngpuSayWhose', 1)[0]
harness = r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <cstdarg>
#include <cstdio>
#include <cstring>
using IOByteCount = size_t;
static unsigned reads, allocations, packets, malformed, summaries, registers;
static bool shortRead;
struct IOBufferMemoryDescriptor {
 uint32_t data[16384] = {};
 size_t readBytes(size_t at, void *out, size_t n) {
  assert(at <= sizeof(data) && n <= sizeof(data)-at); ++reads;
  if(shortRead) return 0;
  memcpy(out, reinterpret_cast<char*>(data)+at,n); return n;
 }
};
#define OSDynamicCast(type, obj) (obj)
#define IONew(type, n) (++allocations, new type[n])
#define IODelete(p, type, n) delete[] p
static void IOLog(const char *fmt, ...) {
 if(strstr(fmt,"IB packet word")) ++packets;
 if(strstr(fmt,"IB register word")) ++registers;
 if(strstr(fmt,"IB malformed")) ++malformed;
 if(strstr(fmt,"IB snapshot type7")) ++summaries;
}
enum { GPU_BUFFERS=1, GPU_BUFFER_HOST=1 };
struct gpu_buffer {
 IOBufferMemoryDescriptor *memory; uint64_t address=0x20000000,size=65536;
 void *surface=nullptr; bool client=false; uint32_t flags=0;
 uint32_t diagnosticOffset=0,diagnosticWords=1,diagnosticFence=1;
};
struct HakiosGPUUserClient {
 gpu_buffer *fBuffers; const char *fName="test"; int fPid=1;
 unsigned fSubmits=1,fLastFence=1; bool says(uint64_t,const char*);
};
METHOD
int main() {
 IOBufferMemoryDescriptor memory; gpu_buffer b; b.memory=&memory;
 HakiosGPUUserClient c{&b};
  auto reset=[&] { reads=allocations=packets=malformed=summaries=registers=0; shortRead=false; b=gpu_buffer{}; b.memory=&memory; memset(memory.data,0,sizeof(memory.data)); };
 reset(); memory.data[0]=0x70000000;
 assert(c.says(b.address,"first")); assert(reads==1 && packets==1 && summaries==1);
 reset(); b.diagnosticWords=16384; for(auto &w:memory.data) w=0x70000000;
  c.says(b.address,"first"); assert(reads==1 && packets==512 && summaries==1);
  reset(); b.diagnosticWords=16384; for(auto &w:memory.data) w=0x40000000;
  c.says(b.address,"first"); assert(reads==1 && registers==512 && packets==0);
 for(unsigned mode=0;mode<8;++mode) {
  reset();
  switch(mode) {
   case 0:b.surface=&b;break; case 1:b.client=true;break;
   case 2:b.flags=GPU_BUFFER_HOST;break; case 3:b.diagnosticWords=0;break;
   case 4:b.diagnosticWords=16385;break; case 5:b.diagnosticOffset=65537;break;
   case 6:b.diagnosticOffset=65536;break; case 7:b.diagnosticOffset=4;break;
  }
  c.says(b.address,"first"); assert(reads==0 && allocations==0);
 }
 reset(); memory.data[0]=0x70000001; c.says(b.address,"first"); assert(malformed==1 && packets==0);
 reset(); memory.data[0]=0; c.says(b.address,"first"); assert(malformed==1);
 reset(); shortRead=true; c.says(b.address,"first"); assert(reads==1 && packets==0 && summaries==0);
 reset(); assert(!c.says(b.address+b.size,"first")); assert(reads==0);
 puts("stall snapshot: actual production method bounds/caps/short reads pass");
}
'''.replace('METHOD', method)
with tempfile.TemporaryDirectory(prefix='gpu-stall-') as d:
    cpp = Path(d) / 'test.cpp'
    cpp.write_text(harness)
    exe = Path(d) / 'test'
    import shlex
    flags = shlex.split(os.environ.get('GPU_TEST_FLAGS', ''))
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', *flags, str(cpp), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
