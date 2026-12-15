#!/usr/bin/env python3
"""Extract kmoutput: native oops sees console bytes only when opted in."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root.parent / 'xnu-12377-hakios/bsd/dev/arm/km.c').read_text()
function = re.search(r'static int\nkmoutput\(struct tty \* tp\)\n\{[\s\S]*?^}', source, re.M)[0]
harness = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
struct queue {int c_cc, at; unsigned char bytes[400];};
struct tty {struct queue t_outq; int t_dev,t_state,t_line;};
static uint32_t km_native_oops_console;
static unsigned char loader[400], native[400], display[400];
static unsigned nl,nn,nd;
#define min(a,b) ((a)<(int)(b)?(a):(int)(b))
#define TS_BUSY 1
static int hz=100;
static int ndqb(struct queue *q,int unused) {(void)unused;return q->c_cc;}
static int q_to_b(struct queue *q,unsigned char *buf,int n) {
 memcpy(buf,q->bytes+q->at,n);q->at+=n;q->c_cc-=n;return n;
}
static void loader_log_putc(char c) {assert(nl<400);loader[nl++]=c;}
static void log_putc(char c) {assert(nn<400);native[nn++]=c;}
static void console_write(char *buf,int n) {assert(nd+n<=400);memcpy(display+nd,buf,n);nd+=n;}
static void kmputc(int dev,char c) {(void)dev;console_write(&c,1);}
static void kmtimeout(void *p) {(void)p;assert(0);}
static void timeout(void(*fn)(void*),void *p,int ticks) {(void)fn;(void)p;(void)ticks;assert(0);}
static void start(struct tty *p) {(void)p;}
static struct {void(*l_start)(struct tty*);} linesw[]={{start}};
'''
tests = r'''
int main(void) {
 unsigned cases=0;
 for(unsigned enabled=0;enabled<3;enabled++) for(unsigned size=0;size<400;size++) {
  struct tty t={.t_state=TS_BUSY};t.t_outq.c_cc=size;nl=nn=nd=0;km_native_oops_console=enabled;
  for(unsigned i=0;i<size;i++) t.t_outq.bytes[i]=(unsigned char)i;
  assert(kmoutput(&t)==0 && !t.t_outq.c_cc && !(t.t_state&TS_BUSY));
  assert(nl==size && nd==size && nn==(enabled==1?size:0));
  for(unsigned i=0;i<size;i++) {
   unsigned char expected=(unsigned char)i&0x7f;
   assert(loader[i]==expected && display[i]==expected);
   if(enabled==1) assert(native[i]==expected);
  }
  cases++;
 }
 printf("%u production-console opt-in/chunk/empty/single-byte cases passed\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='native-console-', dir='/tmp') as tmp:
    p = Path(tmp)/'test.c'
    p.write_text(harness+function+tests)
    for flags in ([], ['-fsanitize=address,undefined','-fno-omit-frame-pointer']):
        subprocess.run(['clang','-std=c11','-Wall','-Wextra','-Werror',*flags,str(p),'-o',str(Path(tmp)/'test')],check=True)
        subprocess.run([str(Path(tmp)/'test')],check=True)
