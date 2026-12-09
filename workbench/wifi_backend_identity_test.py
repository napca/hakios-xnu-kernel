#!/usr/bin/env python3
"""Compile production board/object match policy and wrapper entrypoints."""
from pathlib import Path
import subprocess
import tempfile
import os
import shlex
root = Path(__file__).resolve().parents[1]
source = (root / 'drivers/board/lx.c').read_text()
policy = 'static bool\nlx_backend_matches_board(void)' + source.split('static bool\nlx_backend_matches_board(void)', 1)[1].split('\nint\nhakios_lx_start', 1)[0]
start = 'int\nhakios_lx_start(void)' + source.split('int\nhakios_lx_start(void)', 1)[1].split('\nvoid\nhakios_lx_stop', 1)[0]
prepare = 'int\nhakios_lx_prepare(void)' + source.split('int\nhakios_lx_prepare(void)', 1)[1]
harness = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cerrno>
enum { LX_BACKEND_NONE=0, LX_BACKEND_ATH10K=10, LX_BACKEND_ATH11K=11,
 HAKIOS_SNOC_WCN3990=1, HAKIOS_HAS_WIFI_WCN6750=1<<11 };
struct hakios_board { uint32_t features=0; struct { unsigned present=0,model=0; } wifi_snoc;
 struct { unsigned radio_model=0; } wifi; } board;
static const hakios_board *current;
static unsigned linked, calls;
static const hakios_board *hakios_board() { return current; }
static unsigned lx_backend_id() { return linked; }
static void say(const char *, ...) {}
static int lx_prepare() { ++calls; return 123; }
static int lx_start() { ++calls; return 456; }
POLICY
START
PREPARE
int main() {
 for(unsigned kind=0;kind<6;++kind) for(unsigned id: {0u,10u,11u,99u}) {
  board={}; current=kind ? &board : nullptr; linked=id; calls=0;
  if(kind==2) board.wifi_snoc={1,1};
  if(kind==3) board.features=HAKIOS_HAS_WIFI_WCN6750;
  if(kind==4) board.wifi.radio_model=1;
  if(kind==5) board.wifi_snoc={1,99};
  bool valid=(kind==2 && id==10) || ((kind==3 || kind==4) && id==11);
  assert(hakios_lx_prepare()==(valid ? 123 : ENXIO));
  assert(hakios_lx_start()==(valid ? 456 : ENXIO));
  assert(calls==(valid ? 2u : 0u));
 }
}
'''.replace('POLICY', policy).replace('START', start).replace('PREPARE', prepare)
harness = '#include <initializer_list>\n' + harness
with tempfile.TemporaryDirectory() as d:
    cpp = Path(d) / 'test.cpp'; cpp.write_text(harness)
    exe = Path(d) / 'test'
    subprocess.run(['c++', '-std=c++17', '-Wall', '-Wextra', '-Werror', *shlex.split(os.environ.get('GPU_TEST_FLAGS', '')), str(cpp), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('Wi-Fi identity: actual policy/wrappers pass24 board/object combinations')
