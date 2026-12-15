#!/usr/bin/env python3
"""Production SCM assignment buffer bounds/serialization; no firmware calls."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('RPROC_SOURCE', root / 'drivers/board/mi8_rproc.c')).read_text()
body = source[source.index('static vm_offset_t assign_page;'):source.index('static void\nmss_w2d')]
body = body.replace('__asm__ volatile ("dc civac, %0" : : "r" (line) : "memory");', '(void)line; flushes++;')
code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#define PAGE_SIZE 16384u
#define KMA_KOBJECT 1
#define KMA_ZERO 2
#define KMA_DATA 4
#define VM_KERN_MEMORY_IOKIT 1
#define KERN_SUCCESS 0
#define VMID_HLOS 3
#define VMID_MSS_MSA 15
#define PERM_RWX 7
#define PERM_RW 6
#define SCM_MP_ASSIGN 0xc16
#define SCM_MP_ASSIGN_ARGS 0x1117
#define LCK_GRP_DECLARE(n,s) int n __attribute__((unused))
#define LCK_MTX_DECLARE(n,g) pthread_mutex_t n=PTHREAD_MUTEX_INITIALIZER
typedef uintptr_t vm_offset_t;
static int kernel_map;
static unsigned allocs,calls,flushes,barriers,cases;
static bool alloc_fail,bad_phys,threaded;
static int result;
static uint64_t answer_value;
static _Thread_local unsigned locked;
static _Alignas(PAGE_SIZE) uint8_t page[PAGE_SIZE];
static pthread_mutex_t gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static unsigned attempts;
static void lck_mtx_lock(pthread_mutex_t *p) {
 if(threaded) {
  assert(!pthread_mutex_lock(&gate));attempts++;assert(!pthread_cond_broadcast(&changed));assert(!pthread_mutex_unlock(&gate));
 }
 assert(!pthread_mutex_lock(p));assert(!locked);locked=1;
}
static void lck_mtx_unlock(pthread_mutex_t *p) { assert(locked);locked=0;assert(!pthread_mutex_unlock(p)); }
static int kmem_alloc(int map,vm_offset_t *out,unsigned n,int flags,int tag) {
 assert(locked && !map && n==PAGE_SIZE && flags==7 && tag==1);allocs++;
 if(alloc_fail)return 1;
 *out=(uintptr_t)page;return KERN_SUCCESS;
}
static uint64_t kvtophys(vm_offset_t p) { assert(locked && p==(uintptr_t)page);return bad_phys?0:0x10000000; }
static void settle(void) { assert(locked);barriers++; }
static void say(const char *fmt,...) { (void)fmt; }
static int scm(const char *why,int cmd,int args,uint64_t region,unsigned rn,uint64_t src,uint64_t extra,uint64_t *answer) {
 assert(locked && why && cmd==SCM_MP_ASSIGN && args==SCM_MP_ASSIGN_ARGS);
 assert(region==0x10000040 && rn==16 && src==0x10000000 && extra==0x10000200);
 const uint64_t *r=(void *)(page+0x40),*e=(void *)(page+0x200);
 assert(r[0] && r[1] && e[0] && e[0]<=0x40 && e[1]==0x10000080 && e[2] && e[2]<=0x180 && !e[3]);
 uint8_t saved[PAGE_SIZE];memcpy(saved,page,sizeof(saved));calls++;
 if(threaded && calls==1) {
  assert(!pthread_mutex_lock(&gate));
  while(attempts<2)assert(!pthread_cond_wait(&changed,&gate));
  assert(!pthread_mutex_unlock(&gate));
 }
 assert(!memcmp(saved,page,sizeof(saved)));
 *answer=answer_value;return result;
}
@BODY@
static void reset(void) {
 assert(!locked);assign_page=0;allocs=calls=flushes=barriers=0;
 alloc_fail=bad_phys=threaded=false;result=0;answer_value=0;attempts=0;memset(page,0xa5,sizeof(page));
}
static void invalid(uint32_t p,uint32_t n,uint64_t *owners,uint64_t next) {
 assert(!assign_owners("invalid",p,n,owners,next));
 assert(!locked && !allocs && !calls && !flushes && !barriers && !assign_page);
 for(unsigned i=0;i<PAGE_SIZE;i++)assert(page[i]==0xa5);
 cases++;
}
static void *worker(void *arg) {
 uint64_t owners=1ull<<VMID_HLOS;
 assert(assign_mem("thread",0x80000000+(uintptr_t)arg*4096,4096,&owners,false,true));
 assert(owners==(1ull<<VMID_MSS_MSA) && !locked);return NULL;
}
int main(void) {
 uint64_t owners=1ull<<VMID_HLOS;
 reset();invalid(0,4096,&owners,1);invalid(0x80000001,4096,&owners,1);
 invalid(0x80000000,0,&owners,1);invalid(0x80000000,4095,&owners,1);
 invalid(0xfffff000,8192,&owners,1);invalid(0x80000000,4096,NULL,1);
 invalid(0x80000000,4096,&owners,0);
 owners=0;invalid(0x80000000,4096,&owners,1);
 owners=0x1ffff;invalid(0x80000000,4096,&owners,1);
 owners=1;invalid(0x80000000,4096,&owners,0x1ffff);
 owners=0x1ffff;invalid(0x80000000,4096,&owners,owners);
 reset();owners=1ull<<VMID_HLOS;assert(assign_owners("same",0x80000000,4096,&owners,owners));
 assert(!allocs && !calls && !flushes && !locked);cases++;
 reset();alloc_fail=true;assert(!assign_mem("alloc",0x80000000,4096,&owners,false,true) && allocs==1 && !calls && !locked);cases++;
 alloc_fail=false;assert(assign_mem("retry",0x80000000,4096,&owners,false,true) && allocs==2 && calls==1);cases++;
 for(unsigned bad=0;bad<3;bad++) {
  reset();owners=1ull<<VMID_HLOS;bad_phys=bad==0;result=bad==1?-1:0;answer_value=bad==2?1:0;
  assert(!assign_mem("failure",0x80000000,4096,&owners,false,true) && owners==(1ull<<VMID_HLOS) && !locked);
  assert(calls==(bad!=0));cases++;
 }
 reset();owners=0xffff;assert(assign_owners("capacity",0xfffff000,4096,&owners,0xffff0000));
 assert(owners==0xffff0000 && calls==1 && allocs==1 && flushes==PAGE_SIZE/64 && barriers==1);
 const uint32_t *src=(void *)page;for(unsigned i=0;i<16;i++)assert(src[i]==i);
 const uint64_t *r=(void *)(page+0x40);assert(r[0]==0xfffff000 && r[1]==4096);
 struct dest {uint32_t vmid,perm;uint64_t ctx;uint32_t ctx_size,unused;};
 const struct dest *d=(void *)(page+0x80);
 for(unsigned i=0;i<16;i++)assert(d[i].vmid==i+16 && d[i].perm==PERM_RW && !d[i].ctx && !d[i].ctx_size && !d[i].unused);
 cases++;
 reset();owners=1ull<<VMID_MSS_MSA;
 assert(assign_mem("host",0x80000000,4096,&owners,true,true));
 d=(void *)(page+0x80);assert(d[0].vmid==VMID_HLOS && d[0].perm==PERM_RWX && d[1].vmid==VMID_MSS_MSA && d[1].perm==PERM_RW);cases++;
 reset();threaded=true;pthread_t a,b;
 assert(!pthread_create(&a,NULL,worker,(void *)0));assert(!pthread_create(&b,NULL,worker,(void *)1));
 assert(!pthread_join(a,NULL));assert(!pthread_join(b,NULL));
 assert(attempts==2 && calls==2 && allocs==1 && barriers==2 && flushes==2*PAGE_SIZE/64);cases++;
 printf("SDM845 SCM assignment bounds/serialization: %u scenarios PASS\n",cases);
}
'''.replace('@BODY@', body)
with tempfile.TemporaryDirectory(prefix='mi8-assign-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(code)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', '-pthread', *flags,
                        str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, timeout=30, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
