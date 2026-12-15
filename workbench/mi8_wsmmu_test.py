#!/usr/bin/env python3
"""Execute production WCN3990 table/mapping/startup/stop paths; no phone access."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('RPROC_SOURCE', ROOT / 'drivers/board/mi8_rproc.c')).read_text()


def function(name):
    match = re.search(r'\n(?:static )?(?:void|bool)(?: __attribute__\(\(noinline\)\))?\n' + name + r'\([^;]*?\)\n\{', source)
    assert match, name
    at, depth = match.end(), 1
    while depth:
        depth += (source[at] == '{') - (source[at] == '}')
        at += 1
    return source[match.start():at]


defines = source[source.index('#define WSMMU_PHYS'):source.index('static uint32_t wsmmu_level')]
tables = source[source.index('static uint64_t *\nwsmmu_table'):source.index('/* Refuse inherited routes')]
# Only architecture-specific cache/barrier instructions are host-shimmed. Table
# walks, publication, validation, TLB polling, event and stop logic remain real.
def host(code):
    code = code.replace('__asm__ volatile ("dc civac, %0" : : "r" (line));', '(void)line; ++flushes;')
    return code.replace('__asm__ volatile ("dsb sy");', '++barriers;')


harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
#define NSEC_PER_USEC 1
#define KMA_KOBJECT 0
#define KMA_ZERO 0
#define KMA_DATA 0
#define VM_KERN_MEMORY_IOKIT 0
#define KERN_SUCCESS 0
#define __unused __attribute__((unused))
static unsigned cases, locks, writes, reads, delays, flushes, barriers, frees, allocs, syncs;
static unsigned busy_reads, ignored, power_calls, before_calls;
static unsigned maps, reserved_slot, reserved_bank, allowed_bank, wsmmu_level;
static bool map_fail, audio_smmu_serial;
static bool admitted, target_ok, alloc_fail, bad_pa, duplicate_pa, high_pa, busy_forever, power_fail;
static bool audio_session_stream, wsmmu_translating, wsmmu_failed;
static unsigned audio_radio_state, wsmmu_context, wsmmu_slot, wsmmu_cbs_count;
static unsigned wsmmu_table_count, wsmmu_lock;
static uint64_t wifi_lock_wait_max_us;
static vm_offset_t wsmmu, wsmmu_cb, wsmmu_tables, wsmmu_cbs_map;
static int kernel_map;
static uint32_t regs[0xb0000/4], saved_regs[0xb0000/4];
_Alignas(4096) static uint64_t pool[64][512], saved[64][512];
static bool hakios_wcn3990_startup_ready(void *b) { (void)b; return admitted; }
static void *hakios_board(void) { return NULL; }
static bool audio_wifi_target(unsigned slot,unsigned bank) {
 return target_ok && (slot==~0u || slot!=reserved_slot) &&
  (bank==~0u || (bank!=reserved_bank && (allowed_bank==~0u || bank==allowed_bank)));
}
static bool mi8_audio_smmu_reserved(unsigned slot,unsigned bank) {
 return (slot!=~0u && slot==reserved_slot) || (bank!=~0u && bank==reserved_bank);
}
static vm_offset_t ml_io_map(uint64_t pa,unsigned size) {
 assert(pa==0x15040000 && size>0 && size<=128*4096);maps++;return map_fail?0:0x20000;
}
static void lck_mtx_lock(void *p) { (void)p; assert(!locks);locks=1; }
static void lck_mtx_unlock(void *p) { (void)p; assert(locks);locks=0; }
static uint64_t now_us(void) { return 1; }
static void delay_for_interval(unsigned n,unsigned unit) { assert(n==10 && unit==1);delays++; }
static void say(const char *fmt,...) { (void)fmt; }
static uint64_t kvtophys(vm_offset_t va) {
 assert(va>=(uintptr_t)pool && va<(uintptr_t)pool+sizeof(pool));
 if(bad_pa)return 1;
 if(high_pa)return 1ull<<36;
 return 0x10000000ull+(duplicate_pa?0:va-(uintptr_t)pool);
}
static int kmem_alloc(int map,vm_offset_t *out,unsigned long size,int flags,int tag) {
 (void)map;(void)flags;(void)tag;assert(size==sizeof(pool));allocs++;
 if(alloc_fail)return 1;
 memset(pool,0,sizeof(pool));*out=(uintptr_t)pool;return 0;
}
static void kmem_free(int map,vm_offset_t va,unsigned long size) {
 (void)map;assert(va==(uintptr_t)pool && size==sizeof(pool));frees++;
}
'''
harness += defines
harness += r'''
static uint32_t rd(vm_offset_t addr) {
 assert(addr<sizeof(regs));reads++;
 if(addr==wsmmu_cb+WSMMU_CB_TLBSTATUS) {
  if(busy_forever)return 1;
  if(busy_reads){busy_reads--;return 1;}
 }
 return regs[addr/4];
}
static void wr(vm_offset_t addr,uint32_t value) {
 assert(addr<sizeof(regs));writes++;
 if(addr==wsmmu_cb+WSMMU_CB_TLBSYNC)syncs++;
 if(addr!=ignored)regs[addr/4]=value;
}
'''
harness += host(tables) + host(function('wsmmu_select_translation')) + host(function('rproc_stop_wsmmu'))
harness += r'''
enum mi8_wlfw_event { MI8_WLFW_SERVER_ARRIVE,MI8_WLFW_MSA_READY,MI8_WLFW_FW_READY,
 MI8_WLFW_FW_DOWN,MI8_WLFW_SERVER_EXIT,MI8_WLFW_ERROR };
static bool wl_powered,wl_failed,wl_fw_ready;
static unsigned wl_level,wl_rf_vote,rf_fault,rf_calls;
static bool wl_early_power,rproc_stopping;
static uint64_t msa_phys,msa_size;
static void wsmmu_before_power(void) { before_calls++; }
static uint64_t mi8_wlan_msa_phys(void) { return msa_phys; }
static uint64_t mi8_wlan_msa_size(void) { return msa_size; }
static bool wlan_power(bool on) { assert(on);power_calls++;return !power_fail; }
static int rail_position(const char *s,unsigned n,uint32_t *addr,bool flag) {
 assert(!strcmp(s,"rfclka2") && !n && !flag);
 *addr=rf_fault==2?0:rf_fault==3?0xfffffffc:rf_fault==4?3:0x100;
 return rf_fault==1?-1:0;
}
static bool rpmh_write(const char *s,uint32_t addr,unsigned n) {
 assert(!strcmp(s,"rfclka2") && addr==0x104 && n==1 && wl_rf_vote==addr);
 rf_calls++;return rf_fault!=5;
}
'''
harness += host(function('wl_event'))
harness += host(function('wl_pre_power'))
harness += r'''
static void reset(void) {
 memset(regs,0,sizeof(regs));memset(pool,0,sizeof(pool));
 locks=writes=reads=delays=flushes=barriers=frees=allocs=syncs=0;
 busy_reads=ignored=power_calls=before_calls=0;
 maps=0;reserved_slot=reserved_bank=allowed_bank=~0u;map_fail=audio_smmu_serial=false;
 wsmmu_level=3;wsmmu_cbs_map=0;
 admitted=target_ok=wsmmu_translating=true;
 alloc_fail=bad_pa=duplicate_pa=high_pa=busy_forever=audio_session_stream=wsmmu_failed=power_fail=false;
 wsmmu=0x10000;wsmmu_cb=0x20000;wsmmu_tables=(uintptr_t)pool;
 wsmmu_context=44;wsmmu_slot=9;wsmmu_cbs_count=64;wsmmu_table_count=1;
 regs[(wsmmu+WSMMU_SMR(wsmmu_slot))/4]=0x80010040;
 regs[(wsmmu+WSMMU_S2CR(wsmmu_slot))/4]=44;
 regs[(wsmmu_cb+WSMMU_CB_SCTLR)/4]=WSMMU_SCTLR_ON;
 wl_powered=wl_failed=wl_fw_ready=false;wl_level=2;audio_radio_state=0;
 wl_early_power=rproc_stopping=false;wl_rf_vote=rf_fault=rf_calls=0;
 msa_phys=0x8c100000;msa_size=0x100000;
}
static void denied(uint64_t pa,uint64_t size) {
 memcpy(saved,pool,sizeof(pool));unsigned count=wsmmu_table_count;
 assert(!mi8_wsmmu_map(pa,size));assert(!locks && !writes && !flushes);
 assert(count==wsmmu_table_count && !memcmp(saved,pool,sizeof(pool)));cases++;
}
static void unmap_denied(uint64_t pa,uint64_t size) {
 memcpy(saved,pool,sizeof(pool));unsigned count=wsmmu_table_count;
 unsigned old_writes=writes,old_flushes=flushes,old_syncs=syncs;
 assert(!mi8_wsmmu_unmap(pa,size) && !locks);
 assert(count==wsmmu_table_count && !memcmp(saved,pool,sizeof(pool)));
 assert(writes==old_writes && flushes==old_flushes && syncs==old_syncs);cases++;
}
static void select_reset(void) {
 reset();memset(regs,0,sizeof(regs));wsmmu_tables=wsmmu_cb=0;
 wsmmu_translating=false;wsmmu_context=wsmmu_slot=~0u;wsmmu_cbs_count=0;wsmmu_table_count=0;
 regs[(wsmmu+0x20)/4]=4;regs[(wsmmu+0x24)/4]=4;
}
static void select_denied(void) {
 memcpy(saved_regs,regs,sizeof(regs));wsmmu_select_translation();
 assert(!writes && !allocs && !frees && !memcmp(saved_regs,regs,sizeof(regs)));cases++;
}
int main(void) {
 for(unsigned level=0;level<5;level++)if(level!=3){select_reset();wsmmu_level=level;select_denied();}
 select_reset();admitted=false;select_denied();assert(!reads && !maps);
 select_reset();wsmmu=0;select_denied();assert(!reads && !maps);
 for(unsigned retained=0;retained<3;retained++) {
  select_reset();
  if(retained==0)wsmmu_tables=(uintptr_t)pool;
  if(retained==1)wsmmu_cb=0x20000;
  if(retained==2)wsmmu_slot=0;
  select_denied();assert(!reads && !maps);
 }
 for(unsigned fault=0;fault<7;fault++) {
  select_reset();
  if(fault==0)wsmmu_failed=true;
  if(fault==1)regs[(wsmmu+0x20)/4]=0;
  if(fault==2)regs[(wsmmu+0x24)/4]=0;
  if(fault==3)regs[(wsmmu+0x24)/4]=129;
  if(fault==4)map_fail=true;
  if(fault==5)target_ok=false;
  if(fault==6){wsmmu_cbs_map=0x20000;wsmmu_cbs_count=3;}
  select_denied();
 }
 const uint32_t aliases[]={0x80000040,0x80000041,0x80010040,0x80030042,0xffff1234};
 for(unsigned i=0;i<sizeof(aliases)/sizeof(aliases[0]);i++) {
  select_reset();regs[(wsmmu+WSMMU_SMR(2))/4]=aliases[i];
  regs[(wsmmu+WSMMU_S2CR(2))/4]=1;select_denied();
 }
 select_reset();audio_smmu_serial=true;reserved_slot=2;
 regs[(wsmmu+WSMMU_SMR(2))/4]=0x80010040;select_denied();
 select_reset();for(unsigned i=0;i<4;i++)regs[(wsmmu+WSMMU_S2CR(i))/4]=0x20000;select_denied();
 select_reset();for(unsigned i=0;i<4;i++)regs[(0x20000+4096*i+WSMMU_CB_SCTLR)/4]=1;select_denied();
 select_reset();wsmmu_select_translation();assert(wsmmu_translating && !wsmmu_failed && wsmmu_context==3 && wsmmu_slot==0);cases++;
 unsigned offsets[]={WSMMU_CB_SCTLR,WSMMU_CB_TTBR0,WSMMU_CB_TTBR0+4,WSMMU_CB_TTBR1,
  WSMMU_CB_TTBR1+4,WSMMU_CB_TCR,WSMMU_CB_TCR2,WSMMU_CB_MAIR0,WSMMU_CB_MAIR1,WSMMU_CB_TLBSTATUS};
 for(unsigned i=0;i<sizeof(offsets)/sizeof(offsets[0]);i++) {
  select_reset();allowed_bank=3;regs[(0x23000+offsets[i])/4]=1;select_denied();
  select_reset();regs[(0x23000+offsets[i])/4]=1;wsmmu_select_translation();
  assert(wsmmu_context==2 && wsmmu_translating && regs[(0x23000+offsets[i])/4]==1);cases++;
 }
 for(unsigned i=0;i<2;i++) {
  select_reset();allowed_bank=3;regs[(wsmmu+(i?WSMMU_CBA2R(3):WSMMU_CBAR(3)))/4]=1;select_denied();
  select_reset();regs[(wsmmu+(i?WSMMU_CBA2R(3):WSMMU_CBAR(3)))/4]=1;wsmmu_select_translation();
  assert(wsmmu_context==2 && wsmmu_translating);cases++;
 }
 select_reset();regs[(wsmmu+WSMMU_SMR(1))/4]=0x80000080;regs[(wsmmu+WSMMU_S2CR(1))/4]=3;
 wsmmu_select_translation();assert(wsmmu_context==2 && wsmmu_translating && regs[(wsmmu+WSMMU_SMR(1))/4]==0x80000080);cases++;
 select_reset();regs[(wsmmu+WSMMU_S2CR(1))/4]=3;wsmmu_select_translation();assert(wsmmu_context==2 && wsmmu_translating);cases++;
 select_reset();audio_smmu_serial=true;reserved_slot=0;reserved_bank=3;wsmmu_select_translation();
 assert(wsmmu_slot==1 && wsmmu_context==2 && wsmmu_translating);cases++;
 for(unsigned fault=0;fault<4;fault++) {
  select_reset();if(fault==0)alloc_fail=true;if(fault==1)busy_forever=true;
  if(fault==2)ignored=wsmmu+WSMMU_S2CR(0);
  if(fault==3)ignored=wsmmu+WSMMU_SMR(0);
  wsmmu_select_translation();assert(!wsmmu_translating || wsmmu_failed);
  if(fault>=2){assert(wsmmu_tables && wsmmu_slot==0);ignored=0;rproc_stop_wsmmu();assert(frees==1);}
  cases++;
 }
 for(unsigned field=0;field<2;field++) {
  reset();regs[(wsmmu+(field?WSMMU_S2CR(wsmmu_slot):WSMMU_SMR(wsmmu_slot)))/4]=0xdead;
  memcpy(saved_regs,regs,sizeof(regs));rproc_stop_wsmmu();
  assert(wsmmu_failed && wsmmu_tables && !writes && !frees && !memcmp(saved_regs,regs,sizeof(regs)));
  regs[(wsmmu+WSMMU_SMR(wsmmu_slot))/4]=0x80010040;
  regs[(wsmmu+WSMMU_S2CR(wsmmu_slot))/4]=wsmmu_context;
  rproc_stop_wsmmu();assert(frees==1 && !wsmmu_tables);cases++;
 }
 for(unsigned mode=0;mode<17;mode++) {
  reset();
  switch(mode) {
   case 0:admitted=false;break;case 1:wsmmu_translating=false;break;
   case 2:wsmmu_failed=true;break;case 3:wsmmu_cb=0;break;
   case 4:wsmmu_context=64;break;case 5:target_ok=false;break;
   case 6:wsmmu_tables=0;break;case 7:wsmmu_table_count=0;break;
   case 8:wsmmu_table_count=65;break;case 9:bad_pa=true;break;
   case 10:duplicate_pa=true;break;case 11:high_pa=true;break;
   case 12:wsmmu=0;break;case 13:wsmmu_slot=~0u;break;
   case 14:regs[(wsmmu+WSMMU_SMR(wsmmu_slot))/4]=0;break;
   case 15:regs[(wsmmu+WSMMU_S2CR(wsmmu_slot))/4]=43;break;
   case 16:regs[(wsmmu_cb+WSMMU_CB_SCTLR)/4]=0;break;
  }
  denied(0x80000000,4096);
 }
 const uint64_t bad[][2]={{0,0},{1,4096},{4096,1},{UINT64_MAX,4096},
  {1ull<<36,4096},{(1ull<<36)-4096,8192},{0,UINT64_MAX},{0,64ull*512*4096+4096}};
 for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);i++){reset();denied(bad[i][0],bad[i][1]);}
 const uint64_t spans[][2]={{0x80000000,4096},{0x801ff000,8192},
  {0xbffff000,8192},{(1ull<<36)-4096,4096},{0,4096},{0x8c100000,0x100000}};
 for(unsigned i=0;i<sizeof(spans)/sizeof(spans[0]);i++) {
  reset();assert(mi8_wsmmu_map(spans[i][0],spans[i][1]));assert(!locks && syncs==1);
  memcpy(saved,pool,sizeof(pool));unsigned count=wsmmu_table_count;
  assert(mi8_wsmmu_map(spans[i][0],spans[i][1]));
  assert(count==wsmmu_table_count && !memcmp(saved,pool,sizeof(pool)));cases++;
 }
 reset();wsmmu_table_count=63;denied(0x80000000,4096);
 reset();wsmmu_table_count=62;denied(0x801ff000,8192);
 reset();wsmmu_table_count=62;assert(mi8_wsmmu_map(0x80000000,4096));
 assert(wsmmu_table_count==64);cases++;
 reset();wsmmu_table_count=63;pool[0][2]=kvtophys((uintptr_t)pool[1])|3;
 assert(mi8_wsmmu_map(0x80000000,4096) && wsmmu_table_count==64);cases++;
 reset();pool[0][2]=1;denied(0x80000000,4096);
 reset();pool[0][2]=kvtophys((uintptr_t)pool)|3;denied(0x80000000,4096);
 reset();wsmmu_table_count=3;pool[0][2]=kvtophys((uintptr_t)pool[1])|3;
 pool[1][0]=kvtophys((uintptr_t)pool[1])|3;denied(0x80000000,4096);
 reset();assert(mi8_wsmmu_map(0x80000000,4096));pool[2][0]=0x90000000|WSMMU_PTE;
 writes=flushes=0;denied(0x80000000,4096);
 reset();assert(mi8_wsmmu_map(0x80001000,4096));pool[2][1]=0x90001000|WSMMU_PTE;
 writes=flushes=0;denied(0x80000000,8192);
 reset();busy_reads=999;assert(mi8_wsmmu_map(0x80000000,4096));assert(delays==999);cases++;
 reset();busy_forever=true;assert(!mi8_wsmmu_map(0x80000000,4096));
 assert(wsmmu_failed && delays==1000 && !frees);writes=flushes=0;denied(0x81000000,4096);cases++;
 for(unsigned failure=0;failure<11;failure++) {
  reset();wsmmu_tables=0;wsmmu_table_count=0;wsmmu_translating=false;
  regs[(wsmmu_cb+WSMMU_CB_SCTLR)/4]=0;
  alloc_fail=failure==1;busy_forever=failure==2;bad_pa=failure==3;
  if(failure==4)ignored=wsmmu_cb+WSMMU_CB_SCTLR;
  if(failure==5)ignored=wsmmu+WSMMU_CBA2R(wsmmu_context);
  if(failure==6)ignored=wsmmu+WSMMU_CBAR(wsmmu_context);
  if(failure==7)ignored=wsmmu_cb+WSMMU_CB_TCR;
  if(failure==8)ignored=wsmmu_cb+WSMMU_CB_TCR2;
  if(failure==9)ignored=wsmmu_cb+WSMMU_CB_TTBR0;
  if(failure==10)ignored=wsmmu_cb+WSMMU_CB_MAIR0;
  assert(wsmmu_translate()==(failure==0));assert(wsmmu_translating==(failure==0));
  assert(!frees);if(failure>1)assert(wsmmu_failed);cases++;
 }
 for(unsigned failure=0;failure<4;failure++) {
  reset();regs[(wsmmu_cb+WSMMU_CB_SCTLR)/4]=WSMMU_SCTLR_ON;
  regs[(wsmmu+WSMMU_SMR(wsmmu_slot))/4]=0x80010040;
  regs[(wsmmu+WSMMU_S2CR(wsmmu_slot))/4]=44;
  busy_forever=failure==1;
  if(failure==2)ignored=wsmmu_cb+WSMMU_CB_SCTLR;
  if(failure==3)ignored=wsmmu+WSMMU_SMR(wsmmu_slot);
  assert(rproc_stop_wsmmu()==!failure);assert(!locks && !wsmmu_translating);
  if(failure==3)assert(regs[(wsmmu+WSMMU_S2CR(wsmmu_slot))/4]==44);
  assert(frees==(failure==0));
  if(failure){assert(wsmmu_tables && wsmmu_failed && wsmmu_context==44 && wsmmu_slot==9);
   busy_forever=false;ignored=0;rproc_stop_wsmmu();assert(frees==1);}
  assert(!wsmmu_tables);rproc_stop_wsmmu();assert(frees==1);cases++;
 }
 for(unsigned failure=0;failure<4;failure++) {
  reset();audio_session_stream=true;
  wsmmu_translating=failure!=1;busy_forever=failure==2;if(failure==3)msa_size=1;
  wl_event(NULL,MI8_WLFW_MSA_READY);assert(power_calls==(failure==0));
  assert(wl_powered==(failure==0) && wl_failed==(failure!=0));
  wl_event(NULL,MI8_WLFW_FW_READY);assert(wl_fw_ready==(failure==0));
  assert(audio_radio_state==(failure==0?1u:2u));
  wl_event(NULL,MI8_WLFW_MSA_READY);assert(power_calls==(failure==0));cases++;
 }
 reset();power_fail=true;audio_session_stream=true;wl_event(NULL,MI8_WLFW_MSA_READY);
 assert(wl_failed && wl_powered && power_calls==1 && audio_radio_state==2);
 wl_event(NULL,MI8_WLFW_FW_READY);assert(!wl_fw_ready);cases++;
 for(unsigned i=0;i<6;i++) {
  reset();wl_level=5;rf_fault=i;audio_session_stream=true;
  wl_event(NULL,MI8_WLFW_MSA_READY);wl_event(NULL,MI8_WLFW_FW_READY);
  assert(wl_powered && wl_fw_ready==!i && wl_failed==!!i && audio_radio_state==(i?2u:1u));
  assert(rf_calls==(i==0||i==5) && wl_rf_vote==(rf_calls?0x104u:0u));cases++;
 }
 reset();rproc_stopping=true;wl_event(NULL,MI8_WLFW_MSA_READY);
 assert(!power_calls && !before_calls);wl_powered=true;wl_event(NULL,MI8_WLFW_FW_READY);
 assert(!wl_fw_ready);cases++;
 for(unsigned ev=MI8_WLFW_FW_DOWN;ev<=MI8_WLFW_ERROR;ev++) {
  reset();audio_session_stream=true;wl_event(NULL,MI8_WLFW_MSA_READY);wl_event(NULL,MI8_WLFW_FW_READY);
  assert(wl_fw_ready);wl_event(NULL,ev);wl_event(NULL,MI8_WLFW_FW_READY);
  assert(wl_failed && !wl_fw_ready && wl_powered && audio_radio_state==2);cases++;
 }
 for(unsigned i=0;i<3;i++) {
  reset();power_fail=i==1;rproc_stopping=i==2;wl_pre_power();wl_pre_power();
  wl_event(NULL,MI8_WLFW_FW_READY);assert(!wl_fw_ready && !wl_powered);
  assert(wl_early_power==(i!=2) && power_calls==(i!=2));
  if(i!=2) {
   wl_event(NULL,MI8_WLFW_MSA_READY);wl_event(NULL,MI8_WLFW_FW_READY);
   assert(wl_fw_ready==!i && wl_failed==!!i && power_calls==1);
  }
  cases++;
 }
  for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);i++){reset();unmap_denied(bad[i][0],bad[i][1]);}
  reset();unmap_denied(0x80000000,4096);
  reset();assert(mi8_wsmmu_map(0x80000000,4096));unmap_denied(0x80000000,8192);
  reset();assert(mi8_wsmmu_map(0x80000000,4096));unmap_denied(0x7ffff000,8192);
  for(unsigned failure=0;failure<9;failure++) {
   reset();assert(mi8_wsmmu_map(0x80000000,8192));
   switch(failure) {
    case 0:admitted=false;break;case 1:wsmmu_failed=true;break;
    case 2:wsmmu_translating=false;break;case 3:target_ok=false;break;
    case 4:regs[(wsmmu+WSMMU_SMR(wsmmu_slot))/4]=0;break;
    case 5:regs[(wsmmu+WSMMU_S2CR(wsmmu_slot))/4]=43;break;
    case 6:regs[(wsmmu_cb+WSMMU_CB_SCTLR)/4]=0;break;
    case 7:pool[2][1]=0x90001000|WSMMU_PTE;break;
    case 8:pool[2][1]=0;break;
   }
   unmap_denied(0x80000000,8192);
  }
  for(unsigned i=0;i<sizeof(spans)/sizeof(spans[0]);i++) {
   reset();assert(mi8_wsmmu_map(spans[i][0],spans[i][1]));unsigned count=wsmmu_table_count;
   assert(mi8_wsmmu_unmap(spans[i][0],spans[i][1]));
   assert(!locks && !frees && syncs==2 && count==wsmmu_table_count);
   unmap_denied(spans[i][0],spans[i][1]);
   assert(mi8_wsmmu_map(spans[i][0],spans[i][1]));assert(count==wsmmu_table_count);cases++;
  }
  reset();assert(mi8_wsmmu_map(0x80000000,12288));
  assert(mi8_wsmmu_unmap(0x80001000,4096));
  assert(pool[2][0]==(0x80000000|WSMMU_PTE) && !pool[2][1] && pool[2][2]==(0x80002000|WSMMU_PTE));cases++;
  reset();assert(mi8_wsmmu_map(0x80000000,4096));busy_forever=true;
  assert(!mi8_wsmmu_unmap(0x80000000,4096) && wsmmu_failed && !frees && wsmmu_tables);
  writes=flushes=0;denied(0x80000000,4096);busy_forever=false;
  rproc_stop_wsmmu();assert(frees==1 && !wsmmu_tables);cases++;
  printf("WCN3990 production SMMU: %u scenarios PASS\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='mi8-wsmmu-', dir='/tmp') as tmp:
    tmp = Path(tmp)
    c = tmp / 'test.c'
    c.write_text(harness)
    for flags in ([], ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']):
        binary = tmp / 'test'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror',
                        *flags, str(c), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
