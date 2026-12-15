#!/usr/bin/env python3
"""Exercise real inherited QUSB2 wake + SMMU setup; no device access."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('USB_SOURCE', root / 'drivers/board/usb.c')).read_text()
defines = '\n'.join(s for s in source.splitlines() if s.startswith('#define ') and not s.startswith(('#define rd(', '#define wr(')))
clocks = source[source.index('static const struct {'):source.index('#define CB_MASTER')]
setup = source[source.index('static bool\nusb_phy_ready'):source.index('static vm_offset_t usb_dwc')]
setup = setup.replace('__asm__ volatile ("dsb sy" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
halt = source[source.index('static bool\nud_halt_owned'):source.index('void hakios_usb_stop(void);')]
halt = halt.replace('__asm__ volatile ("dsb sy" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
startup = source[source.index('static bool\nud_take'):source.index('/* Called after CPUs stop on panic')]
startup = source[source.index('static bool\nud_dma_span'):source.index('/* one TRB at')] + startup
startup = startup.replace('__asm__ volatile ("dsb sy" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
startup = startup.replace('__asm__ volatile ("dc civac, %0" : : "r" (line));', 'assert(false);')
startup = startup.replace('__asm__ volatile ("dsb sy");', 'assert(false);')
worker = source[source.index('static void\nud_start_thread'):source.index('/* kern.hakios.usb:')]
init = source[source.index('void\nhakios_usb_init(void)'):source.index('void hakios_usb_init(void);', source.index('void\nhakios_usb_init(void)'))]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
static uint32_t gcc[GCC_SIZE/4], phy[QUSB2_SIZE/4], smmu[SMMU_SIZE/4];
static bool map_gcc, map_phy, map_smmu, stuck, route_fault, smr_fault;
static bool substitute_fault, match_fault, final_fault;
static unsigned phy_reads, smmu_reads, elapsed, ready_after, cases;
static vm_offset_t usb_changed_phy, usb_changed_smmu;
static uint32_t usb_saved_phy_power, usb_saved_smr, usb_saved_s2cr, usb_changed_slot, usb_smmu_covering;
static bool usb_changed_smmu_wide, usb_smr_written, usb_inactive_only;
static unsigned resets;
static uint32_t regs[DWC3_SIZE/4], qs[QSCRATCH_SIZE/4];
static struct { uintptr_t qs, dwc, dma, dma_pa, dma_bus; unsigned evt_pos; bool running,ncm,xfer_active[6]; void *ifp; } ud;
static bool ud_speed_changed;
static uint32_t ud_saved_speed;
static bool ud_owned, ud_wrapper_changed, halt_stuck;
static uint32_t ud_saved_hs, ud_saved_ss;
static unsigned releases;
static bool integration, claim_ok, release_ok, ud_closing, ud_start_active, ud_poll_active;
static unsigned claims, writes, reports, probes, mode, ud_after_s, ud_note_speed_first;
static uintptr_t usb_dwc, usb_qs;
static unsigned char ud_cfg_desc[64], ud_ncm_cfg_desc[64];
static struct hakios_board { const char *name,*soc; } board;
static const struct hakios_board *hakios_board(void) { return &board; }
static bool usb_probe(void) { probes++; return true; }
static bool PE_parse_boot_argn(const char *name, uint32_t *out, size_t n) {
 assert(n==4); if(strcmp(name,"usb")) return false; *out=mode; return true;
}
#define __unused __attribute__((unused))
#define KERN_SUCCESS 0
typedef int thread_t,wait_result_t;
static void (*scheduled)(void*,int);
static int kernel_thread_start(void (*fn)(void*,int),void *arg,thread_t *t) {
 assert(!arg && !scheduled); scheduled=fn; *t=1; return 0;
}
static void thread_deallocate(thread_t t) { assert(t==1); }
static void thread_terminate(int t) { assert(!t); }
static int current_thread(void) { return 0; }
static void ud_sleep_ms(unsigned ms) { assert(ms==40000); }
static bool loader_usb_claim(void) { claims++;return claim_ok; }
/* A diagnostic reaching any Ethernet or DMA operation is a failure. */
#define kmem_alloc_contig(...) (assert(false),1)
#define kmem_free(...) assert(false)
#define kvtophys(x) (assert(false),(x))
#define ml_io_map_unmappable(...) (assert(false),0)
static bool usb_qusb2_pipe(uintptr_t q) { (void)q;assert(false);return false; }
static int ud_epcmd(int a,int b,int c,int d,int e) { (void)a;(void)b;(void)c;(void)d;(void)e;assert(false);return 1; }
static void ud_start_setup(void) { assert(false); }
static void ud_if_create(void) { assert(false); }
static void ud_poll_thread(void *arg,int w) { (void)arg;(void)w;assert(false); }
static uint32_t dwc_rd(unsigned off) { assert(off<DWC3_SIZE); return regs[off/4]; }
static void dwc_wr(unsigned off, uint32_t value) {
 assert(off<DWC3_SIZE);
 if(usb_inactive_only) {
  assert(ud_owned && (off==DEVTEN || off==DCTL) && !value); writes++;
 }
 if(off==DCTL && !(value&DCTL_RUN_STOP) && !halt_stuck) regs[DSTS/4]|=DSTS_DEVCTRLHLT;
 if(off==GEVNTCOUNT) regs[off/4]-=value; else regs[off/4]=value;
}
static bool loader_usb_release(bool halted) { assert(halted); releases++; return release_ok; }
static vm_offset_t ml_io_map(uint64_t pa, size_t size) {
 if(pa==GCC_PA) { assert(size==GCC_SIZE); return map_gcc?(uintptr_t)gcc:0; }
 if(pa==QUSB2_PA) { assert(size==QUSB2_SIZE); return map_phy?(uintptr_t)phy:0; }
 assert(pa==SMMU_PA && size==SMMU_SIZE); return map_smmu?(uintptr_t)smmu:0;
}
static uint32_t rd(vm_offset_t base, unsigned off) {
 if(base==(uintptr_t)phy) {
  assert(off<QUSB2_SIZE); phy_reads++;
  if(off==QUSB2_PWR_CTRL1 && stuck) return phy[off/4]|QUSB2_POWER_DOWN;
  } else if(base==(uintptr_t)qs) {
   assert(off<QSCRATCH_SIZE);
   } else if(base==(uintptr_t)smmu) {
   if(integration) assert(ud_owned && claims==1 && (regs[DSTS/4]&DSTS_DEVCTRLHLT));
   assert(off<SMMU_SIZE); smmu_reads++;
   if(substitute_fault && off==0xc00 && (smmu[off/4] & (1u<<16))) return 2u<<16;
   if(match_fault && off==0x800 && smmu[off/4]) return 0;
   if(final_fault && off==0xc00 && ((smmu[off/4] & (1u<<10)) || (smmu[0x800/4]>>31))) return 2u<<16;
   if(route_fault && usb_changed_smmu && off==0xc00+4*usb_changed_slot) return smmu[off/4]^1u;
   if(smr_fault && usb_changed_smmu && off==0x800+4*usb_changed_slot) return smmu[off/4]^1u;
 }
 else assert(base==(uintptr_t)gcc && off<GCC_SIZE);
 return *(uint32_t *)(base+off);
}
static void delay(unsigned us) {
 elapsed+=us;
 if(ready_after && elapsed>=ready_after) phy[QUSB2_PLL_STATUS/4]|=QUSB2_CORE_READY;
}
static void say(const char *fmt, ...) {
 if(strstr(fmt,"inactive test: slot") && strstr(fmt,"actual/expected")) {
  va_list ap; va_start(ap,fmt);
  assert(va_arg(ap,unsigned)==0 && va_arg(ap,unsigned)==smmu[0]);
  assert(va_arg(ap,unsigned)==0 && va_arg(ap,unsigned)==0);
  assert(va_arg(ap,unsigned)==(substitute_fault?2u<<16:1u<<16));
  assert(va_arg(ap,unsigned)==1u<<16); va_end(ap); reports++;
 }
}
/* Existing inherited-only cases do not grant board supply admission. The
 * startup suite below exercises the real intermediate implementation. */
static bool usb_qusb2_start(vm_offset_t g, vm_offset_t p) { (void)g; (void)p; resets++; return false; }
static bool usb_qusb2_restore(void) { return true; }
'''
tests = r'''
static void reset(bool wide) {
 memset(gcc,0,sizeof(gcc)); memset(phy,0,sizeof(phy)); memset(smmu,0,sizeof(smmu));
 memset(regs,0,sizeof(regs)); memset(qs,0,sizeof(qs));
 ud.qs=(uintptr_t)qs; ud.running=false; ud_owned=ud_wrapper_changed=halt_stuck=false; releases=0;
  map_gcc=map_phy=map_smmu=true; stuck=route_fault=smr_fault=false;
  substitute_fault=match_fault=final_fault=false;
 phy_reads=smmu_reads=elapsed=ready_after=0;
 usb_changed_phy=usb_changed_smmu=0; usb_smmu_covering=0;
 usb_inactive_only=usb_smr_written=false; resets=0;
 claim_ok=release_ok=true;integration=ud_closing=ud_start_active=ud_poll_active=false;
 claims=writes=reports=probes=0; mode=3; scheduled=NULL;
 board=(struct hakios_board){"beryllium","sdm845"};usb_qs=(uintptr_t)qs;usb_dwc=(uintptr_t)regs;
 usb_saved_phy_power=usb_saved_smr=usb_saved_s2cr=usb_changed_slot=0; usb_changed_smmu_wide=false;
 gcc[GCC_USB30_PRIM_GDSCR/4]=1u<<31;
 phy[QUSB2_PLL_STATUS/4]=QUSB2_CORE_READY;
 smmu[0]=(1u<<10)|(wide?8u:0); smmu[0x20/4]=4;
}
static void denied(void) {
 assert(!ud_ensure_smmu_and_phy());
 assert(smmu_reads==0 && usb_changed_smmu==0); cases++;
}
int main(void) {
 for(unsigned w=0;w<2;w++) {
  bool wide=w!=0;
  /* The current loader offers only a controller claim. Neither an empty
   * table nor inherited stream coverage authorizes Ethernet on POCO. */
  for(unsigned i=0;i<6;i++) {
   reset(wide); mode=2;
   if(i==1 || i==2) {
    smmu[0x800/4]=USB_STREAM|(wide?0:1u<<31);
    smmu[0xc00/4]=(wide?1u<<10:0)|(i==1?1u<<16:0);
    usb_smmu_covering=1;
   }
   if(i==3) board.name=NULL;
   if(i==4) board.soc=NULL;
   if(i==5) board.soc="other";
   hakios_usb_init();
   assert(!scheduled && !ud_start_active && !probes && !claims && !writes && !smmu_reads); cases++;
  }
  for(unsigned i=0;i<15;i++) {
   reset(wide); integration=true;regs[DCTL/4]=DCTL_RUN_STOP;
   if(i==0) board.name="other";
   if(i==1) board.soc="other";
   if(i==2) mode=4;
   if(i==3) mode=1;
   hakios_usb_init(); cases++;
   if(i<=3) { assert(!scheduled && !ud_start_active && probes==(i==3));continue; }
   assert(usb_inactive_only && scheduled && ud_start_active);
   if(i==4) ud_closing=true;
   if(i==5) gcc[cbcrs[CB_MASTER].off/4]=CBCR_OFF;
   if(i==6) usb_smmu_covering=1;
   if(i==7) claim_ok=false;
   if(i==8) halt_stuck=true;
   if(i==9) { smmu[0x80c/4]=USB_STREAM|(wide?0:1u<<31); smmu[0xc0c/4]=wide?1u<<10:0; }
   if(i==10) map_smmu=false;
   if(i==11) release_ok=false;
   if(i==12) substitute_fault=true;
   if(i==13) gcc[GCC_MASTER_RCG/4]=RCG_CMD_ROOT_OFF;
   scheduled(NULL,0);
   assert(!ud_start_active && !ud_poll_active && !ud.running && !ud_wrapper_changed && !usb_smr_written);
   assert(!phy_reads && !resets && !usb_changed_phy && !usb_changed_smmu);
   assert(!smmu[0x800/4] && !smmu[0xc00/4]);
   if(i<=7 || i==13) {assert(claims==(i==7) && !writes && !smmu_reads && !releases && !ud_owned);continue;}
   assert(claims==1 && writes==4 && reports==(i==11 || i==12 || i==14));
   assert(ud_owned==(i==8 || i==11) && releases==(i!=8));
   if(i==8) assert(!smmu_reads);
   halt_stuck=false;release_ok=true;assert(ud_halt_owned() && !ud_owned);
  }
  for(unsigned fault=0;fault<2;fault++) {
   reset(wide); usb_inactive_only=ud_owned=true; substitute_fault=fault;
   phy[QUSB2_PWR_CTRL1/4]=0x23;
   assert(!ud_ensure_smmu_and_phy() && !usb_smr_written && usb_changed_smmu);
   assert(!smmu[0x800/4] && smmu[0xc00/4]==(1u<<16) && !usb_dma_ready());
   assert(ud_halt_owned() && releases==1 && !usb_changed_smmu && !smmu[0xc00/4]);
   assert(phy[QUSB2_PWR_CTRL1/4]==0x23 && !phy_reads && !resets && reports==1);cases++;
  }
  reset(wide); usb_inactive_only=ud_owned=true;
  assert(!ud_ensure_smmu_and_phy() && usb_changed_smmu);
  smmu[0x800/4]=0x555;
  assert(!ud_halt_owned() && ud_owned && !releases && usb_changed_smmu);
  assert(smmu[0x800/4]==0x555 && smmu[0xc00/4]==(1u<<16));cases++;
  reset(wide); usb_inactive_only=true; usb_smmu_covering=1;
  assert(!ud_ensure_smmu_and_phy() && !phy_reads && !smmu_reads); cases++;
  reset(wide); usb_inactive_only=ud_owned=true; map_phy=false;
  assert(!ud_ensure_smmu_and_phy() && usb_changed_smmu && !phy_reads && !resets);
  route_fault=true; assert(!ud_halt_owned() && ud_owned && !releases && usb_changed_smmu);
  route_fault=false; assert(ud_halt_owned() && !ud_owned && releases==1);cases++;
  reset(wide); map_gcc=false; denied(); assert(phy_reads==0);
  reset(wide); gcc[GCC_USB30_PRIM_GDSCR/4]=0; denied(); assert(phy_reads==0);
  for(unsigned i=0;i<sizeof(cbcrs)/sizeof(cbcrs[0]);i++) {
   reset(wide); gcc[cbcrs[i].off/4]=CBCR_OFF; denied(); assert(phy_reads==0);
  }
  reset(wide); gcc[GCC_MASTER_RCG/4]=RCG_CMD_ROOT_OFF; denied(); assert(phy_reads==0);
  reset(wide); map_phy=false; denied(); assert(phy_reads==0);
  reset(wide); phy[QUSB2_PLL_STATUS/4]=0x64; denied(); assert(elapsed==1000); /* v1 lock is NOT v2 ready */
  reset(wide); phy[QUSB2_PLL_STATUS/4]=0; denied();
  reset(wide); stuck=true; denied(); assert(usb_changed_phy && elapsed==1100);
  reset(wide); assert(ud_ensure_smmu_and_phy()); assert(usb_dma_ready());
  assert(usb_changed_smmu && usb_changed_smmu_wide==wide && !usb_changed_phy); cases++;
  reset(wide); phy[QUSB2_PWR_CTRL1/4]=0xa5000065; ready_after=150; phy[QUSB2_PLL_STATUS/4]=0x64;
  assert(ud_ensure_smmu_and_phy()); assert(usb_dma_ready());
  assert(elapsed==150 && usb_saved_phy_power==0xa5000065 && phy[QUSB2_PWR_CTRL1/4]==0xa5000064); cases++;
  /* Rechecking must not replace the original power word needed by rollback. */
  assert(usb_phy_ready()); assert(usb_saved_phy_power==0xa5000065); cases++;
  reset(wide); phy[QUSB2_PWR_CTRL1/4]=0x65; phy[QUSB2_PLL_STATUS/4]=0x64;
  denied(); assert(usb_saved_phy_power==0x65 && phy[QUSB2_PWR_CTRL1/4]==0x64);
  reset(wide); map_smmu=false; assert(!ud_ensure_smmu_and_phy()); assert(!usb_dma_ready()); cases++;
  /* Invalid slots with retained words are not ownership grants. */
  for(unsigned dirty=0;dirty<3;dirty++) {
   reset(wide);
   for(unsigned n=0;n<4;n++) {
    smmu[(0x800+4*n)/4]=dirty==1?0:0x222;
    smmu[(0xc00+4*n)/4]=dirty==0?0:0x333;
   }
   uint32_t before[sizeof(smmu)/sizeof(smmu[0])]; memcpy(before,smmu,sizeof(smmu));
   assert(!ud_ensure_smmu_and_phy() && !usb_changed_smmu);
   assert(!memcmp(before,smmu,sizeof(smmu))); cases++;
  }
  reset(wide); smmu[0x800/4]=0x222; smmu[0xc00/4]=0x333;
  assert(ud_ensure_smmu_and_phy() && usb_changed_slot==1 && usb_dma_ready());
  assert(smmu[0x800/4]==0x222 && smmu[0xc00/4]==0x333); cases++;
  for(unsigned count=0;count<2;count++) {
   reset(wide); smmu[0x20/4]=count?129:0;
   assert(!ud_ensure_smmu_and_phy() && !usb_changed_smmu); cases++;
  }
  for(unsigned mode=0;mode<2;mode++) {
   reset(wide); smmu[0]=mode?1u:0;
   assert(!ud_ensure_smmu_and_phy() && !usb_changed_smmu); cases++;
  }
  for(unsigned mask=0;mask<=1;mask++) {
   reset(wide); smmu[0x80c/4]=(wide?0:1u<<31)|(mask<<16)|(USB_STREAM^mask);
   smmu[0xc0c/4]=wide?1u<<10:0;
   uint32_t before[sizeof(smmu)/sizeof(smmu[0])];memcpy(before,smmu,sizeof(smmu));
   assert(!ud_ensure_smmu_and_phy() && !usb_changed_smmu && !memcmp(before,smmu,sizeof(smmu)));cases++;
  }
  reset(wide); substitute_fault=true;
  assert(!ud_ensure_smmu_and_phy() && usb_changed_smmu && !usb_smmu_covering);
  assert(!smmu[0x800/4] && smmu[0xc00/4]==(1u<<16));
  ud_owned=true; assert(ud_halt_owned() && releases==1); cases++;
  if(wide) {
   reset(true); match_fault=true;
   assert(!ud_ensure_smmu_and_phy() && usb_changed_smmu && !usb_smmu_covering);
   assert(smmu[0xc00/4]==(1u<<16)); cases++;
  }
  reset(wide); final_fault=true;
  assert(!ud_ensure_smmu_and_phy() && usb_changed_smmu && !usb_smmu_covering && !usb_dma_ready());
  ud_owned=true;assert(ud_halt_owned() && releases==1);cases++;
  reset(wide); assert(ud_ensure_smmu_and_phy()); ud_owned=true;
  route_fault=wide;smr_fault=!wide;
  assert(!ud_halt_owned() && ud_owned && !releases && usb_changed_smmu);
  assert(wide?smmu[0x800/4]==USB_STREAM:smmu[0xc00/4]==(1u<<16));
  route_fault=smr_fault=false;assert(ud_halt_owned() && releases==1);cases++;
  reset(wide); route_fault=true;
  assert(!ud_ensure_smmu_and_phy() && usb_changed_smmu && !usb_smmu_covering);
   route_fault=false; ud_owned=true;
   assert(ud_halt_owned() && !usb_changed_smmu && !smmu[0x800/4] && !smmu[0xc00/4]); cases++;
   for(unsigned word=0;word<2;word++) {
    reset(wide); route_fault=word==0; smr_fault=word==1;
    assert(!ud_ensure_smmu_and_phy() && usb_changed_smmu && !usb_smmu_covering);
    vm_offset_t saved_base=usb_changed_smmu; unsigned slot=usb_changed_slot;
    uint32_t snapshot[sizeof(smmu)/sizeof(smmu[0])];memcpy(snapshot,smmu,sizeof(smmu));
    assert(!ud_ensure_smmu_and_phy() && usb_changed_smmu==saved_base && usb_changed_slot==slot);
    assert(!memcmp(snapshot,smmu,sizeof(smmu)));cases++;
    ud_owned=true;usb_changed_phy=(uintptr_t)phy;usb_saved_phy_power=0x65;
    assert(!ud_halt_owned() && ud_owned && !releases && usb_changed_smmu==saved_base);
    assert(usb_changed_phy && !phy[QUSB2_PWR_CTRL1/4]);cases++;
    route_fault=smr_fault=false;
    assert(ud_halt_owned() && !ud_owned && releases==1 && !usb_changed_smmu && !usb_changed_phy);
    assert(!smmu[0x800/4] && !smmu[0xc00/4] && !usb_smmu_covering);cases++;
   }
  /* Run real wake/routing and real shutdown together, including failed wake.
   * Never return changed state to firmware until the controller confirms halt. */
  for(unsigned failed=0;failed<2;failed++) for(unsigned blocked=0;blocked<2;blocked++) {
   reset(wide); phy[QUSB2_PWR_CTRL1/4]=0xa5000065;
   phy[QUSB2_PLL_STATUS/4]=failed?0x64:QUSB2_CORE_READY;
   uint32_t prior_smr=smmu[0x800/4]=0x222, prior_s2cr=smmu[0xc00/4]=0x333;
   assert(ud_ensure_smmu_and_phy()==!failed);
   assert(usb_changed_phy && phy[QUSB2_PWR_CTRL1/4]==0xa5000064);
   assert((usb_changed_smmu!=0)==!failed);
   ud_owned=true; ud.running=!failed; halt_stuck=blocked; regs[DCTL/4]=DCTL_RUN_STOP;
   if(blocked) {
    assert(!ud_halt_owned()); assert(ud_owned && !releases && usb_changed_phy);
    assert(phy[QUSB2_PWR_CTRL1/4]==0xa5000064);
    assert((usb_changed_smmu!=0)==!failed); halt_stuck=false;
   }
   assert(ud_halt_owned()); assert(!ud_owned && !ud.running && releases==1);
   assert(!usb_changed_phy && !usb_changed_smmu);
   assert(phy[QUSB2_PWR_CTRL1/4]==0xa5000065);
    assert(smmu[0x800/4]==prior_smr && smmu[0xc00/4]==prior_s2cr);
    assert(!smmu[0x804/4] && !smmu[0xc04/4]);
   assert(ud_halt_owned() && releases==1); cases++;
  }
 }
 printf("USB real PHY wake/routing: %u scenarios PASS\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='usb-phy-', dir='/tmp') as tmp:
    path = Path(tmp)
    c = path / 'test.c'
    c.write_text(defines + '\n' + harness + '\n' + clocks + setup + startup + halt + worker + init + tests)
    for strict in (False, True):
        exe = path / ('strict' if strict else 'normal')
        flags = ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer'] if strict else ['-O2']
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        *flags, str(c), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
                                           UBSAN_OPTIONS='halt_on_error=1'), check=True)
