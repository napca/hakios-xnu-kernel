#!/usr/bin/env python3
"""Exercise production DPU retirement and swap publication with model registers."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'drivers/iokit/MiniIOMobileFramebuffer.cpp').read_text()


def block(begin, end):
    start = source.index(begin)
    return source[start:source.index(end, start)]


defs = '\n'.join(re.findall(r'^#define (?:CTL_FLUSH|CTL_FLUSH_INTF|CTL_INTF_FLUSH|INTF_INTR_STATUS|INTF_INTR_CLEAR|SSPP_SRC0_ADDR|FLIP_NONE|SWAP_QUEUE)\s+.*$', source, re.M))
functions = block('bool\nIOMobileFramebuffer::pollFlipSettle', '/* the window server\'s surface S itself')
functions += block('void\nIOMobileFramebuffer::flipQuiesce', 'extern "C" void')
functions += block('void\nIOMobileFramebuffer::releaseSwap', '/* A swap\'s surfaces onto the panel')
choose = block('unsigned flipTo = FLIP_NONE;', '/* more than one layer of pixels')
submit = block('if (overlap) {', 'if (fScanTarget != 0)')
admit = block('fOverlapCopies = gFlipOverlap', 'printf("MiniIOMobileFramebuffer: flipping: %u frames')
assert source.index('!MiniIOSurfaceDrawn(') < source.index(choose) < source.index('copyBackBuffer();', source.index(choose)) < source.index(submit)

harness = r'''
#include <cassert>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#define __builtin_arm_dsb(x) __atomic_thread_fence(__ATOMIC_SEQ_CST)
#define IOLog(...) ((void)0)
static void hakios_mmio_watch(const char *,uint32_t) {}
using SInt32 = int32_t;
struct MiniIOSurface { int shownReading = 1; };
static unsigned drops, wakes, waits, clockTicks;
static uint64_t loader;
static void loader_screen_shown(uint64_t x) { loader=x; }
static void MiniIOSurfaceDrop(MiniIOSurface *s) { assert(!s->shownReading); drops++; }
static void OSDecrementAtomic(volatile int *n) { assert(*n>0); --*n; }
static void IOLockLock(bool *lock) { assert(lock && !*lock); *lock=true; }
static void IOLockUnlock(bool *lock) { assert(*lock); *lock=false; }
static void IOLockWakeup(bool *lock,unsigned *,bool one) { assert(*lock && one); wakes++; }
static unsigned usToAbs(unsigned us) { return us; }
static uint64_t mach_absolute_time() { return clockTicks++; }
static uint64_t micros(uint64_t ticks) { return ticks; }
static const unsigned FRAME_PAUSE = 90;
static const unsigned NSEC_PER_USEC = 1000;
struct IOMobileFramebuffer {
 bool fSpareNC=false;
 bool lk=false, sl=false, fl=false, *fLock=&lk,*fSwapLock=&sl,*fFlipLock=&fl;
 bool fFlipQuiescing=false, fGraphics=true, fOverlapCopies=true, fDiff=false, fHasIntfFlush=false, fScanoutOK=false;
 uint32_t ctl[128]={},pipe[128]={},intr[128]={};
 volatile uint32_t *fCtlRegs=ctl,*fPipeRegs=pipe,*fIntfRegs=intr;
 unsigned fCtlPhys=0,fPipePhys=0,fIntfPhys=0,fFlipBit=2,fIntfIndex=1,fPanelWidth=2,fPanelHeight=1,fRowBytes=8,fThreads=3;
 unsigned fFlipCount=3,fFlipChecks=30,fFront=0,fPending=1,fSwapFirst=1,fSwapsWaiting=2;
 unsigned fStatFlips=0,fStatUnderruns=0,fStatFlushLate=0,fStatLost=0,fReportLost=0,fStatOverlap=0;
 uint64_t fLastFlushUs=0, fFlushTotalUs=0;
 unsigned fFlushGaps=0, fFlushOver20=0, fFlushOver34=0, fFlushWorst=0, fFlushPauses=0;
 uint64_t fScanTarget=0, fFlipPhys[3]={0x9d400000,0x9de00000,0x9e800000}, pixels[3]={10,11,12};
 uint8_t *fFlipVirt[3]={(uint8_t*)&pixels[0],(uint8_t*)&pixels[1],(uint8_t*)&pixels[2]};
 uint8_t *fBackBuffer=nullptr,*fRecBase=nullptr,*fBase=fFlipVirt[0];
 MiniIOSurface *fFrontSurface=nullptr,*fPendingSurface=nullptr;
 unsigned retireAt=0;
 IOMobileFramebuffer() { ctl[CTL_FLUSH/4]=4; }
 void delay_for_interval(unsigned t,unsigned units) {
  assert(t==100 && units==1000 && !fl);
  if (++waits==retireAt) { ctl[CTL_FLUSH/4]=0; pollFlipSettle(); }
 }
 void pipeUnscaled() {}
 void drawLayer(MiniIOSurface*,int32_t*,int32_t*) { assert(false); }
 MiniIOSurface *scanoutOf(int,int,uint64_t*) { return nullptr; }
 void flipShowSurface(MiniIOSurface*,uint64_t) { assert(false); }
 bool pollFlipSettle(); bool flipSettle(); unsigned flipSpare(); unsigned flipBack();
 void flipShow(unsigned); void flipQuiesce(); void releaseSwap(bool);
 void setup(const char *name, unsigned gFlipOverlap=1) {
  struct Board { const char *name; } b{name}, *board=&b;
  unsigned count=fFlipCount, frame=10<<20;
  @ADMIT@
 }
 void present(bool retireDuringCopy) {
  IOLockLock(fLock);
  int swap=0,surfaces=0;
  @CHOOSE@
  assert(fBase!=fFlipVirt[fFront] && (fPending==FLIP_NONE || fBase!=fFlipVirt[fPending]));
  *fBase=77;
  if (retireDuringCopy) { ctl[CTL_FLUSH/4]=0; pollFlipSettle(); }
  @SUBMIT@
  releaseSwap(false);
  IOLockUnlock(fLock);
 }
};
@FUNCTIONS@
using FB=IOMobileFramebuffer;
int main() {
 for (unsigned a: {0u,1u,2u,3u,FLIP_NONE}) for(unsigned b: {0u,1u,2u,3u,FLIP_NONE}) {
  FB f; f.fFront=a; f.fPending=b;
  unsigned spare=f.flipSpare(); assert(!f.fl);
  if(a>=3 || b>=3 || a==b) { assert(spare==FLIP_NONE); continue; }
  assert(spare<3 && spare!=a && spare!=b);
  f.present(true);
  assert(f.fFront==b && f.fPending==spare && f.pixels[spare]==77 && f.pixels[a]==10+a && f.pixels[b]==10+b);
  assert(f.fStatOverlap==1 && f.fStatFlips==1 && !f.fStatLost && f.fSwapsWaiting==1 && f.fSwapFirst==0);
  assert(f.ctl[CTL_FLUSH/4]==(4u|(1u<<30)) && loader==f.fFlipPhys[spare]);
 }
 assert(wakes==6 && !waits);
 for (unsigned front: {0u,1u,2u}) {
   FB f; f.fFront=front; f.fPending=FLIP_NONE;
   assert(f.flipBack()==(front+1)%3);
   f.fSpareNC=true;
   for(unsigned i=0;i<60;i++) {
     f.fSwapsWaiting=1; f.present(false);
     assert(f.fPending>0 && f.fPending<3 && f.fPending!=f.fFront && f.pixels[0]==10);
     unsigned target=f.fPending; f.ctl[CTL_FLUSH/4]=0;
     assert(!f.pollFlipSettle() && f.fPending==FLIP_NONE && f.fFront==target);
   }
   assert(!f.fStatLost && !f.fStatOverlap && f.fStatFlips==60 && !waits);
 }
 for(unsigned front: {1u,2u}) {
   FB f; f.fSpareNC=true; f.fFront=front; f.fPending=3-front;
   f.present(true);
   assert(f.fPending==0 && f.fFront==3-front && f.fStatOverlap==1 && !waits);
   assert(f.pixels[0]==77 && f.pixels[1]==11 && f.pixels[2]==12);
   f.ctl[CTL_FLUSH/4]=0; f.present(false);
   assert(f.fPending==1 && f.fFront==0 && !f.fStatLost);
 }
 for (unsigned gap: {12666u,12667u,16666u,16667u}) {
   FB f; f.fSpareNC=true; f.fFront=1; f.fPending=2;
   f.fLastFlushUs=123; clockTicks=123+gap;
   const bool settle=gap>=12667 && gap<16667;
   waits=0; f.retireAt=3; f.present(!settle);
   assert(f.fFront==2 && f.fPending==(settle?1u:0u) && waits==(settle?3u:0u));
   assert(f.pixels[2]==12 && f.pixels[0]==(settle?10:77));
 }
 { FB f; f.fSpareNC=true; f.fFront=2; f.fPending=1; waits=0;
   f.fLastFlushUs=100; clockTicks=14000; f.present(false);
   assert(f.fStatLost==1 && waits==250 && f.pixels[2]==12 && f.pixels[1]==11 && f.pixels[0]==10);
 }
 for (unsigned gap: {16667u,20000u,20001u,34000u,34001u,89999u,90000u}) {
  FB f; f.fLastFlushUs=123; clockTicks=123+gap; f.present(true);
  assert(f.fLastFlushUs==123+gap && f.fFlushPauses==(gap>=90000));
  assert(f.fFlushGaps==(gap<90000) && f.fFlushTotalUs==(gap<90000?gap:0));
  assert(f.fFlushWorst==f.fFlushTotalUs && f.fFlushOver20==(f.fFlushWorst>20000));
  assert(f.fFlushOver34==(f.fFlushWorst>34000));
 }
 for(unsigned i=0;i<15;i++) {
  FB f; MiniIOSurface s;
  switch(i) {
  case 0:f.fFlipChecks=29;break; case 1:f.fFlipCount=2;break; case 2:f.fFlipQuiescing=true;break;
  case 3:f.fFlipLock=nullptr;break; case 4:f.fBackBuffer=f.fBase;break; case 5:f.fDiff=true;break;
  case 6:f.fRecBase=f.fBase;break; case 7:f.fScanTarget=1;break; case 8:f.fFrontSurface=&s;break;
  case 9:f.fPendingSurface=&s;break; case 10:f.setup("other");break; case 11:f.setup("beryllium",0);break;
  case 12:f.fScanoutOK=true;f.setup("beryllium");break; case 13:f.fFlipPhys[2]--;f.setup("beryllium");break;
  case 14:f.ctl[CTL_FLUSH/4]=0;break;
  }
  assert(f.flipSpare()==FLIP_NONE && !f.fl);
 }
 for(bool overlap: {true,false}) {
  FB f; f.fOverlapCopies=overlap; waits=wakes=0; f.present(false);
  assert(f.fStatLost==1 && f.fReportLost==1 && f.fStatFlushLate==1 && waits==250);
  assert(!f.fStatFlips && !f.fStatOverlap && f.fFront==0 && f.fPending==1 && !f.pipe[SSPP_SRC0_ADDR/4]);
  assert(!f.fLastFlushUs);
  assert(wakes==1 && f.fSwapsWaiting==1 && !f.lk && !f.sl && !f.fl);
  f.ctl[CTL_FLUSH/4]=0; f.present(false);
  assert(f.fFront==1 && f.fPending==2 && f.fStatFlips==1 && !f.fStatOverlap && !f.fSwapsWaiting);
 }
 { FB f; waits=0; f.retireAt=33; f.present(false); assert(waits==33 && f.fStatOverlap && f.fFront==1 && f.fPending==2); }
 { FB f; MiniIOSurface a,b; f.fFrontSurface=&a; f.fPendingSurface=&b;
   assert(!f.flipSettle() && !drops && a.shownReading==1 && b.shownReading==1);
   f.ctl[CTL_FLUSH/4]=0; assert(f.pollFlipSettle() && f.flipSettle() && !f.pollFlipSettle());
   assert(drops==1 && f.fFrontSurface==&b && b.shownReading==1); }
 { FB f; f.fFlipChecks=29; f.intr[INTF_INTR_STATUS/4]=1; f.ctl[CTL_FLUSH/4]=0;
   assert(f.flipSettle() && f.fStatUnderruns==1 && !f.fFlipCount && !loader && f.fBase==f.fFlipVirt[0]); }
 { FB f; f.setup("beryllium"); f.intr[INTF_INTR_STATUS/4]=1; f.present(true);
   assert(f.fFlipCount==3 && f.fStatUnderruns==1 && f.fStatOverlap==1); }
 for(unsigned taken: {0u,1u,2u,3u}) {
  FB f; f.fl=true; f.ctl[CTL_FLUSH/4]=0; f.pipe[SSPP_SRC0_ADDR/4]=taken<3 ? f.fFlipPhys[taken] : 4;
  f.flipQuiesce(); assert(f.fFlipQuiescing && f.fl);
  if(taken<3) assert(!f.fFlipCount && !loader && f.pixels[0]==10+taken && f.pipe[SSPP_SRC0_ADDR/4]==f.fFlipPhys[0]);
  else assert(!f.fStatFlips && f.pixels[0]==10);
 }
 { FB f; clockTicks=0; f.flipQuiesce(); assert(clockTicks==25001 && !f.fStatFlips && f.pixels[0]==10); }
 puts("POCO flip: admission, spare, concurrent poll, drop/recovery, surface retention, underrun, quiesce PASS");
}
'''
with tempfile.TemporaryDirectory(dir='/tmp') as tmp:
    code = Path(tmp) / 'test.cpp'
    code.write_text(defs + '\n' + harness.replace('@ADMIT@', admit).replace('@CHOOSE@', choose)
                    .replace('@SUBMIT@', submit).replace('@FUNCTIONS@', functions))
    for flags in (['-O2'], ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
        binary = Path(tmp) / 'test'
        subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', *flags, code, '-o', binary], check=True)
        subprocess.run([binary], check=True)
