#!/usr/bin/env python3
"""Production drawShare with concurrent workers and a padded source."""
from pathlib import Path
import subprocess
import tempfile

src = (Path(__file__).resolve().parents[1] / 'drivers/iokit/MiniIOMobileFramebuffer.cpp').read_text()
job = src[src.index('struct RowJob {'):src.index('void\nIOMobileFramebuffer::drawRows')]
share = src[src.index('#define SCAN_STRIPE'):src.index('/* A helper of the scaling')]
test = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>
#include <atomic>
@JOB@
struct IOMobileFramebuffer {
 unsigned fThreads;
 std::atomic<unsigned> visits[2246]{};
 uint32_t out[2246][1080];
 void drawShare(const RowJob *, unsigned, uint32_t *);
 void drawRows(const RowJob *j,int y0,int y1,uint32_t *) {
  assert(y0 >= j->cy0 && y1 <= j->cy1 && y0 <= y1);
  for (int y=y0;y<y1;y++) {
   assert(visits[y].fetch_add(1)==0);
   memcpy(out[y],j->pixels+y*j->stride,sizeof(out[y]));
  }
 }
};
@SHARE@
static IOMobileFramebuffer fb;
static uint32_t in[2246][1088];
int main() {
 for (int y=0;y<2246;y++) for (int x=0;x<1088;x++) in[y][x]=y*1088+x;
 RowJob j{};
 j.unscaled=true; j.cx1=1080; j.cy1=j.py1=2246;
 j.pixels=(const uint8_t *)in; j.stride=sizeof(in[0]);
 assert(!balanceCopy(j,0,0) && !balanceCopy(j,3,0) && balanceCopy(j,1,0));
 for (unsigned i=0;i<16;i++) assert(balanceCopy(j,2,i)==(i%4==1 || i%4==2));
 j.target=10; assert(!balanceCopy(j,1,0)); j.target=0;
 j.over=true; assert(!balanceCopy(j,1,0)); j.over=false;
 j.unscaled=false; assert(!balanceCopy(j,1,0)); j.unscaled=true;
 j.cy0=1; assert(!balanceCopy(j,1,0)); j.cy0=0;
 for (unsigned n:{2,3,4,8}) for (unsigned mode:{0,1,2,3}) {
  fb.fThreads=n;
  j.target=mode==3; j.nextRow=0; j.balance=balanceCopy(j,mode,1);
  std::vector<std::thread> workers;
  if (mode==2) fb.drawShare(&j,0,nullptr); // delayed helpers
  for (unsigned t=mode==2;t<n;t++) workers.emplace_back([&,t]{fb.drawShare(&j,t,nullptr);});
  for (auto &w:workers) w.join();
  assert((j.nextRow!=0)==j.balance);
  for (int y=0;y<2246;y++) {
   assert(fb.visits[y].exchange(0)==1);
   assert(!memcmp(fb.out[y],in[y],sizeof(fb.out[y])));
   memset(fb.out[y],0,sizeof(fb.out[y]));
  }
 }
}
'''.replace('@JOB@', job).replace('@SHARE@', share)
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'rows'
    for flags in ([], ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
        subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-O2', '-pthread',
                        *flags, '-x', 'c++', '-', '-o', exe], text=True, input=test, check=True)
        subprocess.run([exe], timeout=30, check=True)
        print('POCO rows: 16 concurrent/delayed cases and mode guards PASS', flags)
