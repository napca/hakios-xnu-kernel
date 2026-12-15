#!/usr/bin/env python3
"""Exercise production SPMI endpoint/tap helpers with failing transport seams."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'drivers/board/haptic.c').read_text()
helpers = source[source.index('#define HAP_REG_EN_CTL1'):source.index('/* Publish the same PCM sink')]
endpoint = source.split('static bool\nspmi_hap_endpoint(void)\n{', 1)[1].split('\n}\n', 1)[0]
harness = r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <vector>
#include <utility>
#include <cstdio>
using vm_offset_t = uintptr_t;
static bool leaving, spmi_hap_broken, node_ok=true;
static int major=7, removed, ready, fail_at=-1, attempts, waited, locks;
static int shutdown_at=-1, transactions;
static int haptic_cdevsw;
static std::vector<std::pair<int,int>> writes;
static uint8_t regs[256];
struct hakios_board { struct { unsigned wave_period_us=4878, vmax_mv=2812; uint8_t effect[8]={0x3e,0x3e,0xbe,0xa0,0,0,0,0}; } haptic_spmi; } board;
static const struct hakios_board *hakios_board() { return &board; }
#define DEVFS_CHAR 1
#define UID_ROOT 0
#define GID_WHEEL 0
static int cdevsw_add(int, int*) {return major;}
static int cdevsw_remove(int n, int*) {assert(n==major); ++removed; return n;}
static int makedev(int n,int) {return n;}
static void* devfs_make_node(int,int,int,int,int,const char*) {return node_ok ? &major : nullptr;}
static void HakiosHapticsReady() {++ready;}
static void say(const char*,...) {}
static void hakios_spmi_lock() {
 assert(!locks); ++locks;
 if (++transactions==shutdown_at) leaving=true;
}
static void hakios_spmi_unlock() {assert(locks); --locks;}
static const char *hakios_spmi_write(uintptr_t,uint8_t reg,uint8_t val) {
 assert(locks);
 if(leaving) assert((reg==0x70 || reg==0x46) && val==0);
 writes.emplace_back(reg,val);
 if(attempts++==fail_at) return "injected";
 if(reg==0xe3) assert(writes.size()>=2 && writes[writes.size()-2]==std::make_pair(0xd0,0xa5));
 regs[reg]=val; return nullptr;
}
static const char *hakios_spmi_read(uintptr_t,uint8_t reg,uint8_t *v,unsigned n) {
 assert(locks && n==1); if(attempts++==fail_at) return "injected"; *v=regs[reg]; return nullptr;
}
static void wait_ms(uint32_t ms) {waited+=ms;}
'''
# The production declarations own the fault latch.
harness = harness.replace('leaving, spmi_hap_broken, node_ok', 'leaving, node_ok')
harness += helpers
harness += 'static bool spmi_hap_endpoint() {' + endpoint + '\n}\n'
harness += r'''
int main() {
 major=-1; assert(!spmi_hap_endpoint() && ready==0 && removed==0);
 major=7; node_ok=false; assert(!spmi_hap_endpoint() && removed==1 && ready==0);
 node_ok=true; assert(spmi_hap_endpoint() && ready==1);
 spmi_hap_write=spmi_hap_read=1;
 regs[0xe3]=0xff; regs[0x4e]=0xcf;
 assert(spmi_hap_config(0));
 assert(regs[0x4e]==0xdf && regs[0x4f]==0x24 && regs[0xe3]==0x7f);
 assert(regs[0x54]==0xcf && regs[0x55]==3 && regs[0x51]==0x30);
 for(int i=0;i<8;++i) assert(regs[0x60+i]==board.haptic_spmi.effect[i]);
 assert(spmi_hap_config(0x82) && regs[0x54]==0xc1 && regs[0x55]==3);
 writes.clear(); attempts=0;
 spmi_hap_tap(50); assert(waited==50 && regs[0x70]==0 && regs[0x46]==0 && !locks);
 int total=attempts;
 assert(writes[writes.size()-2]==std::make_pair(0x70,0) && writes.back()==std::make_pair(0x46,0));
 for(int fail=0;fail<total;++fail) {
  writes.clear(); attempts=0; waited=0; fail_at=fail; spmi_hap_broken=false;
  spmi_hap_tap(50); assert(spmi_hap_broken && waited<=50 && !locks);
  assert(writes[writes.size()-2]==std::make_pair(0x70,0));
  assert(writes.back()==std::make_pair(0x46,0));
  auto n=writes.size(); spmi_hap_tap(50); assert(writes.size()==n);
 }
 fail_at=-1; attempts=0; waited=0; spmi_hap_broken=false;
 spmi_hap_tap(1000); assert(waited==80);
 regs[0x0a]=8; waited=0; spmi_hap_tap(50); assert(spmi_hap_broken && waited==0 && regs[0x70]==0);
 spmi_hap_broken=false; leaving=true; writes.clear(); spmi_hap_tap(50); assert(writes.empty());
 regs[0x0a]=0;
 for(shutdown_at=1;shutdown_at<=4;shutdown_at++) {
  transactions=waited=0; leaving=false; writes.clear();
  spmi_hap_tap(50);
  assert(leaving && !waited && !locks && !regs[0x70] && !regs[0x46]);
 }
}
'''
with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / 'test.cpp'
    src.write_text(harness)
    exe = Path(tmp) / 'test'
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', str(src), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('SPMI runtime helpers: endpoint failure/success, bounded tap, partial-start stop, fault latch, shutdown PASS')
