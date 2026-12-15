#!/usr/bin/env python3
"""Exercise production USB owner, firmware offer and MMIO halt code on host."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
usb = Path(os.environ.get('USB_SOURCE', root / 'drivers/board/usb.c')).read_text()
loader = (root / 'arch/arm64/boot/src/usb.c').read_text()
opencore = Path(os.environ.get('OPENCORE_ROOT', str(root / 'boot/opencore')))
duet = (opencore / 'Platform/OpenDuet/OpenDuet.c').read_text()
halt = usb[usb.index('static bool\nud_halt_owned'):usb.index('void hakios_usb_stop(void);')]
# Architecture-only barrier adapter; every access and ordering stays production.
halt = halt.replace('__asm__ volatile ("dsb sy" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
offer = loader[loader.index('static void\nusb_offer_to_kernel'):loader.index('static int download_to_ramdisk')]
locate_start = re.search(r'static efi_status\s+bs_locate_protocol\(', duet)
locate_end = re.search(r'static efi_status\s+bs_handle_protocol\(', duet)
assert locate_start and locate_end
locate = duet[locate_start.start():locate_end.start()]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "drivers/board/usb_owner.h"
#include "arch/arm64/boot/efi.h"
#define EFI_SUCCESS 0
#define EFI_INVALID_PARAMETER 2
#define EFI_NOT_FOUND 14
static bool guid_is(const efi_guid *a, const efi_guid *b) { return memcmp(a,b,sizeof(*a))==0; }
static const efi_guid gop_guid = {0};
static struct { void *mode; } gop;
@LOCATE@
struct kernel_live { uint64_t magic2, magic3, magic4, magic5; struct hakios_usb_owner usb_owner; };
#define KERNEL_LIVE_MAGIC2 2
#define KERNEL_LIVE_MAGIC3 3
#define KERNEL_LIVE_MAGIC4 4
#define KERNEL_LIVE_MAGIC5 5
static void *USB;
static unsigned cleaned;
static void clean_dcache(uint64_t a, uint64_t b) { assert(b-a==sizeof(struct hakios_usb_owner)); cleaned++; }
static void print(const char *s) { (void)s; }
static unsigned protocol_mode;
static efi_status locate_protocol(const efi_guid *g, void *r, void **p) {
 if (protocol_mode==1) { *p=NULL; return EFI_ERROR_BIT|14; }
 efi_status status=bs_locate_protocol(g,r,p);
 static struct efi_hakios_usb_idle bad;
 if (protocol_mode>=2 && *p) {
  bad=*(struct efi_hakios_usb_idle *)*p;
  if(protocol_mode==2) bad.version++;
  if(protocol_mode==3) bad.size--;
  if(protocol_mode==4) bad.flags=3;
  *p=&bad;
 }
 return status;
}
static efi_boot_services services = { .locate_protocol=locate_protocol };
static efi_boot_services *BS=&services;
@OFFER@
typedef uintptr_t vm_offset_t;
#define DEVTEN 0xc708
#define DCFG 0xc700
#define DCFG_SPEED 7u
#define DCFG_ADDRESS (0x7fu << 3)
#define DCTL 0xc704
#define DSTS 0xc70c
#define DALEPENA 0xc720
#define GEVNTSIZ 0xc408
#define GEVNTADRLO 0xc400
#define GEVNTADRHI 0xc404
#define GEVNTCOUNT 0xc40c
#define DCTL_RUN_STOP (1u<<31)
#define DCTL_CSFTRST (1u<<30)
#define DSTS_DEVCTRLHLT (1u<<22)
#define QS_HS_PHY_CTRL 0x10
#define QS_SS_PHY_CTRL 0x30
#define QUSB2_PWR_CTRL1 0x210
static uint32_t regs[0xd000/4], qs[0x100], phy[0x100], smmu[0x400];
static struct { vm_offset_t qs; bool running; uint64_t dma_bus; } ud;
static unsigned ignore_reg;
static bool ud_owned, ud_wrapper_changed, stuck, usb_changed_smmu_wide, usb_smr_written, usb_inactive_only;
static vm_offset_t usb_changed_smmu, usb_changed_phy;
static uint32_t usb_changed_slot, usb_saved_smr, usb_saved_s2cr, usb_saved_phy_power;
static uint32_t usb_smmu_covering;
static uint32_t ud_saved_hs, ud_saved_ss;
static bool ud_speed_changed, ignore_cfg;
static uint32_t ud_saved_speed;
static unsigned elapsed, releases;
static struct hakios_usb_owner owner;
static uint32_t dwc_rd(uint32_t off) { return regs[off/4]; }
static uintptr_t failed_read;
static uint32_t rd(vm_offset_t base, uint32_t off) { return *(uint32_t *)(base+off) ^ (base+off==failed_read); }
static void say(const char *fmt, ...) { (void)fmt; }
static void dwc_wr(uint32_t off, uint32_t v) {
 if(off==ignore_reg) return;
 if(off==DCFG) { assert(regs[DSTS/4]&DSTS_DEVCTRLHLT); if(ignore_cfg) return; }
 if(off==DCTL && !(v&DCTL_RUN_STOP) && !stuck) regs[DSTS/4]|=DSTS_DEVCTRLHLT;
 if(off==GEVNTADRLO || off==GEVNTSIZ || off==GEVNTADRHI) assert(regs[DSTS/4]&DSTS_DEVCTRLHLT);
 if(off==GEVNTCOUNT) regs[off/4]-=v; else regs[off/4]=v;
}
static void delay(unsigned us) { elapsed+=us; }
static bool loader_usb_release(bool halted) { releases++; return hakios_usb_owner_release(&owner,halted); }
static bool restore_ok=true;
static unsigned restores;
static bool usb_qusb2_restore(void) {
 assert(regs[DSTS/4]&DSTS_DEVCTRLHLT); restores++; return restore_ok;
}
@HALT@
static struct hakios_usb_owner available(void) {
 return (struct hakios_usb_owner){1,sizeof(owner),HAKIOS_USB_NO_CLIENT,HAKIOS_USB_PRIMARY_PA,HAKIOS_USB_AVAILABLE,0};
}
int main(void) {
 owner=available(); assert(hakios_usb_owner_claim(&owner)); assert(!hakios_usb_owner_claim(&owner));
 assert(!hakios_usb_owner_release(&owner,false)); assert(owner.state==HAKIOS_USB_CLAIMED);
 assert(hakios_usb_owner_release(&owner,true)); assert(!hakios_usb_owner_claim(&owner));
 for(unsigned i=0;i<6;i++) { owner=available();
  if(i==0) owner.version++; if(i==1) owner.size--; if(i==2) owner.flags|=2;
  if(i==3) owner.controller_pa++; if(i==4) owner.reserved=1; if(i==5) owner.state=0;
  assert(!hakios_usb_owner_claim(&owner));
 }
 struct kernel_live live={2,3,4,5,{0}};
 usb_offer_to_kernel(&live); assert(live.usb_owner.state==HAKIOS_USB_AVAILABLE && cleaned==1);
 assert(hakios_usb_owner_claim(&live.usb_owner));
 USB=&live; usb_offer_to_kernel(&live); assert(live.usb_owner.state==0); USB=NULL;
 for(protocol_mode=1;protocol_mode<=4;protocol_mode++) {
  usb_offer_to_kernel(&live); assert(live.usb_owner.state==0);
 }
 protocol_mode=0; live.magic5=0; unsigned prior=cleaned;
 usb_offer_to_kernel(&live); assert(cleaned==prior); usb_offer_to_kernel(NULL);
 puts("USB firmware offer/owner: 14 scenarios PASS");
 assert(ud_halt_owned() && releases==0);
 owner=available(); assert(hakios_usb_owner_claim(&owner)); ud_owned=true; ud.running=true;
 ud.qs=(uintptr_t)qs; ud_wrapper_changed=true; ud_saved_hs=0x123; ud_saved_ss=0x456;
 usb_changed_smmu=(uintptr_t)smmu; usb_smr_written=true; usb_changed_slot=2; usb_saved_smr=0x111; usb_saved_s2cr=0x222;
 usb_changed_phy=(uintptr_t)phy; usb_saved_phy_power=0x333;
 regs[DCTL/4]=DCTL_RUN_STOP; regs[GEVNTCOUNT/4]=16;
 ud_speed_changed=true; ud_saved_speed=4; regs[DCFG/4]=0x4808f0;
 stuck=true; assert(!ud_halt_owned()); assert(elapsed==500000 && releases==0 && ud_owned);
 stuck=false; ignore_cfg=true;
 assert(!ud_halt_owned() && ud_speed_changed && ud_owned && releases==0 && restores==0);
 ignore_cfg=false;
 assert(ud_wrapper_changed && usb_changed_smmu && usb_changed_phy);
 assert(restores==0);
 stuck=false;restore_ok=false;
 assert(!ud_halt_owned() && ud_owned && usb_changed_phy && releases==0 && restores==1);
 assert(!ud_speed_changed && regs[DCFG/4]==0x480804);
 restore_ok=true;
 stuck=false; assert(ud_halt_owned()); assert(!ud_owned && !ud.running && releases==1);
  assert(owner.state==HAKIOS_USB_RELEASED && regs[GEVNTADRLO/4]==0 && regs[GEVNTCOUNT/4]==0);
  assert(!usb_smmu_covering);
 assert(qs[QS_HS_PHY_CTRL/4]==0x123 && qs[QS_SS_PHY_CTRL/4]==0x456);
 assert(smmu[(0x800+8)/4]==0x111 && smmu[(0xc00+8)/4]==0x222 && phy[0x210/4]==0x333);
 assert(ud_halt_owned() && releases==1);
 owner=available(); assert(hakios_usb_owner_claim(&owner)); ud_owned=true;
 usb_changed_smmu=(uintptr_t)smmu; usb_changed_smmu_wide=usb_smr_written=true;
 smmu[(0xc00+8)/4]=(1u<<16)|(1u<<10); smmu[(0x800+8)/4]=0x740;
 assert(ud_halt_owned() && releases==2);
 assert(smmu[(0x800+8)/4]==usb_saved_smr && smmu[(0xc00+8)/4]==usb_saved_s2cr);
 uintptr_t faults[]={(uintptr_t)qs+QS_HS_PHY_CTRL,(uintptr_t)qs+QS_SS_PHY_CTRL,(uintptr_t)phy+QUSB2_PWR_CTRL1};
 for(unsigned i=0;i<3;i++) {
  owner=available(); assert(hakios_usb_owner_claim(&owner)); ud_owned=ud_wrapper_changed=true;
  usb_changed_phy=(uintptr_t)phy;failed_read=faults[i];
  assert(!ud_halt_owned() && ud_owned && owner.state==HAKIOS_USB_CLAIMED && releases==2+i);
  assert(usb_changed_phy && ud_wrapper_changed==(i<2));
  failed_read=0; assert(ud_halt_owned() && !ud_owned && releases==3+i);
 }
 unsigned detach[]={DALEPENA,GEVNTSIZ,GEVNTADRLO,GEVNTADRHI,GEVNTCOUNT};
 for(unsigned i=0;i<5;i++) {
  owner=available(); assert(hakios_usb_owner_claim(&owner)); ud_owned=true;
  ud.dma_bus=0x140000000ull; ignore_reg=detach[i]; regs[ignore_reg/4]=4;
  assert(!ud_halt_owned() && ud_owned && ud.dma_bus && releases==5+i);
  ignore_reg=0; assert(ud_halt_owned() && !ud_owned && !ud.dma_bus && releases==6+i);
 }
 for(unsigned i=0;i<3;i++) {
  owner=available(); assert(hakios_usb_owner_claim(&owner)); ud_owned=true;
  regs[DSTS/4]=DSTS_DEVCTRLHLT; regs[DCTL/4]=(i==2?DCTL_CSFTRST:DCTL_RUN_STOP);
  regs[DEVTEN/4]=0x277; ignore_reg=i==0?DCTL:i==1?DEVTEN:0;
  ud.dma_bus=0x140000000ull; regs[GEVNTADRHI/4]=1;
  assert(!ud_halt_owned() && ud_owned && ud.dma_bus && regs[GEVNTADRHI/4]==1 && releases==10+i);
  ignore_reg=0; regs[DCTL/4]=0;
  assert(ud_halt_owned() && !ud_owned && !ud.dma_bus && releases==11+i);
 }
 puts("USB halt: inactive, timeout, retry, inconsistent stop, DMA detach, restore, wrapper/PHY readback, idempotence PASS");
}
'''.replace('@LOCATE@', locate).replace('@OFFER@', offer).replace('@HALT@', halt)
with tempfile.TemporaryDirectory(prefix='usb-lifecycle-', dir='/tmp') as tmp:
    work = Path(tmp)
    (work / 'test.c').write_text(harness)
    for sanitized in (False, True):
        flags = ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer'] if sanitized else ['-O2']
        binary = work / 'test'
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', *flags,
                        '-I' + str(root), str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([binary], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
                                                     UBSAN_OPTIONS='halt_on_error=1'))
        print('USB lifecycle PASS: ' + ('strict ASan/UBSan' if sanitized else 'normal'), flush=True)
