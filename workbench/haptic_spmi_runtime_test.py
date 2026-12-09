#!/usr/bin/env python3
"""Exercise production SPMI endpoint/tap helpers with failing transport seams."""
from pathlib import Path
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / 'drivers/board/haptic.c').read_text()
tap = source.split('static void\nspmi_hap_tap(uint32_t ms)\n{', 1)[1].split('\n}\n', 1)[0]
endpoint = source.split('static bool\nspmi_hap_endpoint(void)\n{', 1)[1].split('\n}\n', 1)[0]
harness = r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <vector>
#include <utility>
static bool leaving, spmi_hap_broken, node_ok=true;
static int major=7, removed, ready, fail_at=-1, attempts, waited;
static int haptic_cdevsw;
static std::vector<std::pair<int,int>> writes;
#define HAP_REG_EN_CTL1 0x46
#define HAP_REG_PLAY 0x62
#define DEVFS_CHAR 1
#define UID_ROOT 0
#define GID_WHEEL 0
static int cdevsw_add(int, int*) {return major;}
static int cdevsw_remove(int n, int*) {assert(n==major); ++removed; return n;}
static int makedev(int n,int) {return n;}
static void* devfs_make_node(int,int,int,int,int,const char*) {return node_ok ? &major : nullptr;}
static void HakiosHapticsReady() {++ready;}
static void say(const char*,...) {}
static bool spmi_hap_put(uint8_t reg,uint8_t val) {
 writes.emplace_back(reg,val);
 if(attempts++==fail_at) {spmi_hap_broken=true; return false;} return true;
}
static void wait_ms(uint32_t ms) {waited+=ms;}
'''
harness += 'static void spmi_hap_tap(uint32_t ms) {' + tap + '\n}\n'
harness += 'static bool spmi_hap_endpoint() {' + endpoint + '\n}\n'
harness += r'''
int main() {
 major=-1; assert(!spmi_hap_endpoint() && ready==0 && removed==0);
 major=7; node_ok=false; assert(!spmi_hap_endpoint() && removed==1 && ready==0);
 node_ok=true; assert(spmi_hap_endpoint() && ready==1);
 spmi_hap_tap(50); assert(waited==50 && writes.size()==4);
 assert(writes[0]==std::make_pair(0x46,0x80) && writes[1]==std::make_pair(0x62,0x80));
 assert(writes[2]==std::make_pair(0x62,0) && writes[3]==std::make_pair(0x46,0));
 for(int fail=0;fail<2;++fail) {
  writes.clear(); attempts=0; waited=0; fail_at=fail; spmi_hap_broken=false;
  spmi_hap_tap(50); assert(spmi_hap_broken && waited==0);
  assert(writes[writes.size()-2]==std::make_pair(0x62,0));
  assert(writes.back()==std::make_pair(0x46,0));
  auto n=writes.size(); spmi_hap_tap(50); assert(writes.size()==n);
 }
 spmi_hap_broken=false; leaving=true; writes.clear(); spmi_hap_tap(50); assert(writes.empty());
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
