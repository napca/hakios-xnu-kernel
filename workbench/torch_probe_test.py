#!/usr/bin/env python3
"""Run the production torch helper's read-only branch with poisoned LED calls."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'darwin/userland/torch_test.c').read_text()
source = '\n'.join(line for line in source.splitlines() if not line.startswith('#include'))
# Typed Objective-C dispatch is shimmed; production argument/branch and read-only
# device handling remain unchanged. Any power, level or unknown message aborts.
for cast, stub in (
    ('((id (*)(id, SEL, BOOL *, BOOL *, float *, float *))objc_msgSend)', 'send_remote_init'),
    ('((BOOL (*)(id, SEL, float, id *))objc_msgSend)', 'send_level'),
    ('((float (*)(id, SEL))objc_msgSend)', 'send_float'),
    ('((BOOL (*)(Class, SEL))objc_msgSend)', 'send_bool'),
    ('((BOOL (*)(id, SEL))objc_msgSend)', 'send_bool'),
    ('((id (*)(Class, SEL))objc_msgSend)', 'send_id'),
    ('((id (*)(id, SEL))objc_msgSend)', 'send_id'),
    ('((BOOL (*)(id, SEL, id *))objc_msgSend)', 'send_power'),
    ('((void (*)(id, SEL))objc_msgSend)', 'send_off'),
):
    source = source.replace(cast, stub)
assert 'objc_msgSend' not in source
prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdarg.h>
typedef void *id;
typedef void *Class;
typedef const char *SEL;
typedef unsigned char BOOL;
typedef void *Method;
typedef void *CFStringRef;
typedef long CFIndex;
#define RTLD_NOW 2
#define kCFStringEncodingUTF8 0
static unsigned mode, opens, closes, reads, sleeps, constructions, remote_inits, queries;
typedef unsigned io_connect_t;
typedef unsigned io_service_t;
static const char *IOServiceMatching(const char *name) { assert(!strcmp(name,"HakiosGPU"));return name; }
static unsigned IOServiceGetMatchingService(unsigned port,const char *name) { assert(!port && name);return 1; }
static unsigned mach_task_self(void) { return 1; }
static int IOServiceOpen(unsigned service,unsigned task,unsigned type,unsigned *out) {
 assert(service==1 && task==1 && !type);*out=1;return 0;
}
static void IOObjectRelease(unsigned service) { assert(service==1); }
static void IOConnectCallMethod(unsigned connection,unsigned selector,void *a,unsigned b,
 const char *line,size_t size,void *c,void *d,void *e,void *f) {
 assert(connection==1 && selector==99 && !a && !b && !c && !d && !e && !f);
 assert(size==strlen(line)+1 && size<=256);
}
#define kCFRunLoopDefaultMode 1
static void CFRunLoopRunInMode(unsigned mode,double seconds,bool once) {
 assert(mode==1 && seconds==2.0 && !once);sleeps++;
}
static SEL sel_registerName(const char *s) { return s; }
static Class objc_getClass(const char *s) {
 if(!strcmp(s,"AVFlashlight"))return mode==5?NULL:(void *)1;
 assert(!strcmp(s,"FigFlashlightRemote"));return mode==9?NULL:(void *)2;
}
static Method class_getInstanceMethod(Class c,SEL s) {
 assert(c==(void *)2);
 if(!strcmp(s,"isAvailable"))return mode==14?NULL:(void *)2;
 assert(!strcmp(s,"initWithInitialAvailableOut:overheatedOut:levelOut:beamWidthOut:"));return mode==10?NULL:(void *)1;
}
static unsigned method_getNumberOfArguments(Method m) {
 return (mode==11 || (mode==18 && m==(void *)2))?1:m==(void *)1?6:2;
}
static void method_getReturnType(Method m,char *p,size_t n) {
 snprintf(p,n,"%s",(mode==12 || (mode==19 && m==(void *)2))?"i":m==(void *)1?"@":"B");
}
static void method_getArgumentType(Method m,unsigned i,char *p,size_t n) {
 const char *types[]={"@",":","^B","^B","^f","^f"};assert((m==(void *)1 && i<6) || (m==(void *)2 && i<2));
 snprintf(p,n,"%s",(mode==13 || (mode==20 && m==(void *)2))?"^i":types[i]);
}
static id send_remote_init(id obj,SEL sel,BOOL *a,BOOL *h,float *l,float *b) {
 assert(obj==(void *)2 && !strcmp(sel,"initWithInitialAvailableOut:overheatedOut:levelOut:beamWidthOut:"));
 remote_inits++;if(mode==15)return NULL;
 *a=mode!=16;*h=mode==17;*l=0;*b=0;return obj;
}
static BOOL send_bool(id obj,SEL sel) {
 assert(obj);
 if(!strcmp(sel,"hasFlashlight"))return mode!=1;
 if(!strcmp(sel,"isAvailable")){if(obj==(void *)2){queries++;return mode!=16;}return mode!=2;}
 if(!strcmp(sel,"isOverheated"))return mode==3;
 abort();
}
static id send_id(id obj,SEL sel) {
 assert(obj);
 if(!strcmp(sel,"alloc")){constructions++;return obj;}
 if(!strcmp(sel,"init"))return mode==6?NULL:obj;
 abort();
}
static BOOL send_level(id a,SEL b,float c,id *d) { (void)a;(void)b;(void)c;(void)d;abort(); }
static float send_float(id a,SEL b) { (void)a;(void)b;abort(); }
static BOOL send_power(id a,SEL b,id *c) { (void)a;(void)b;(void)c;abort(); }
static void send_off(id a,SEL b) { (void)a;(void)b;abort(); }
static int CFStringGetCString(CFStringRef s,char *p,CFIndex n,int enc) {
 (void)s;(void)p;(void)n;(void)enc;abort();
}
static int fake_open(const char *path,int flags) {
 assert(!strcmp(path,"/dev/hakios-torch") && flags==O_RDONLY);opens++;return mode==4?-1:7;
}
static ssize_t fake_read(int fd,void *out,size_t n) {
 assert(fd==7 && n==4);reads++;*(uint32_t *)out=mode==8?1001:0;return mode==7?0:4;
}
static int fake_close(int fd) { assert(fd==7);closes++;return 0; }
static void *fake_dlopen(const char *p,int flags) { assert(p && flags==RTLD_NOW);return (void *)1; }
static const char *fake_dlerror(void) { return "test"; }
static unsigned fake_sleep(unsigned n) { assert(n==1);sleeps++;return 0; }
#define open fake_open
#define read fake_read
#define close fake_close
#define dlopen fake_dlopen
#define dlerror fake_dlerror
#define sleep fake_sleep
#define main production_main
'''
suffix = r'''
#undef main
int main(void) {
 char *args[]={"torch_test","--probe",NULL};
  for(mode=0;mode<21;mode++) {
   opens=closes=reads=sleeps=constructions=remote_inits=queries=0;
   int result=production_main(2,args);
   assert(result==((mode==0 || mode==2 || mode==3 || mode>=9)?0:1));
  assert(opens==1 && closes==(mode==4?0u:1u) && reads==(mode==4?0u:1u));
   if(mode==1 || mode==5)assert(!constructions && !sleeps);
   if((mode>=9 && mode<=14) || mode>=18)assert(!remote_inits && !queries);
   if(mode==15)assert(remote_inits==1 && !queries);
   if(mode==0 || mode==2 || mode==3 || mode==4 || mode==7 || mode==8 || mode==16 || mode==17)
    assert(remote_inits==1 && queries==1);
 }
 char *bad[]={"torch_test","--porbe",NULL};
 opens=0;assert(production_main(2,bad)==1 && !opens);
 assert(production_main(3,args)==1 && !opens);
  puts("torch read-only probe: 23 production scenarios PASS");
}
'''
with tempfile.TemporaryDirectory(prefix='torch-probe-', dir='/tmp') as tmp:
    c, binary = Path(tmp) / 'test.c', Path(tmp) / 'test'
    c.write_text(prefix + source + suffix)
    for flags in ([], ['-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
        subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        *flags, str(c), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
