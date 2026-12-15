#!/usr/bin/env python3
"""Exercise the actual restore helper on a host-only temporary filesystem."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'userland/userland/src/aks_restore.c').read_text()
source = '\n'.join(line for line in source.splitlines() if not line.startswith('#include'))
source = source.replace('#define DIR "/private/var/keybags"', '#define DIR test_dir')
source = source.replace('#define BAG DIR "/systembag.kb"', '#define BAG test_bag')
source = source.replace('#define TEMP BAG ".writing"', '#define TEMP test_temp')
source = source.replace('main(void)', 'restore_main(void)')
# The host retains ordinary file syscalls except for short writes/error injection.
header = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>
static char test_dir[PATH_MAX],test_bag[PATH_MAX],test_temp[PATH_MAX];
struct statfs {char f_fstypename[20],f_mntonname[40];};
static int wrong_fs,wrong_mount,no_service,create_error,save_error,fail_sync,fail_write;
static int creates,unloads,closes,service_releases,cf_refs,short_writes;
static int statfs(const char *p,struct statfs *s) {
 assert(!strcmp(p,"/private/var"));strcpy(s->f_fstypename,wrong_fs?"apfs":"ramfs");
 strcpy(s->f_mntonname,wrong_mount?"/":"/private/var");return 0;
}
typedef unsigned io_service_t;
typedef unsigned io_connect_t;
typedef int kern_return_t;
#define kIOMainPortDefault 0
#define KERN_SUCCESS 0
static int mach_task_self(void) {return 1;}
static const char *IOServiceMatching(const char *s) {assert(!strcmp(s,"AppleKeyStore"));return s;}
static unsigned IOServiceGetMatchingService(int p,const char *s) {(void)p;(void)s;return no_service?0:1;}
static int IOServiceOpen(unsigned s,int task,int type,unsigned *c) {
 assert(s==1 && task==1 && !type);*c=2;return 0;
}
static int IOServiceClose(unsigned c) {assert(c==2);closes++;return 0;}
static int IOObjectRelease(unsigned s) {assert(s==1);service_releases++;return 0;}
static int IOConnectCallMethod(unsigned c,unsigned sel,const uint64_t *in,unsigned ni,
 const void *bytes,size_t size,uint64_t *out,unsigned *no,void *data,size_t *len) {
 assert(c==2 && !bytes && !size);
 if(sel==2) {
  creates++;assert(ni==6 && in[0]==0 && in[1]==UINT64_MAX && !in[2] && !in[3] && !in[4] && !in[5]);
  assert(no && *no==1);if(create_error)return 1;*out=3;return 0;
 }
 assert(ni==1 && *in==3);
 if(sel==3){if(save_error)return 1;assert(*len>=584);memset(data,0x71,584);*len=584;return 0;}
 assert(sel==4);unloads++;return 0;
}
typedef long CFIndex;
typedef struct CFObject {size_t n;uint8_t bytes[1024];} *CFDataRef;
typedef CFDataRef CFDictionaryRef;
static int kCFTypeDictionaryKeyCallBacks,kCFTypeDictionaryValueCallBacks;
#define kCFPropertyListBinaryFormat_v1_0 1
#define CFSTR(s) (s)
static CFDataRef CFDataCreate(void *a,const uint8_t *p,CFIndex n) {
 assert(!a && n<1024);CFDataRef d=calloc(1,sizeof(*d));assert(d);cf_refs++;d->n=n;memcpy(d->bytes,p,n);return d;
}
static CFDictionaryRef CFDictionaryCreate(void *a,const void **keys,const void **values,int n,int *kc,int *vc) {
 assert(!a && n==1 && kc && vc && !strcmp(*keys,"KeyBagKeys"));
 CFDataRef bag=(CFDataRef)*values;return CFDataCreate(NULL,bag->bytes,bag->n);
}
static CFDataRef CFPropertyListCreateData(void *a,CFDictionaryRef d,int format,int opts,void *err) {
 assert(!a && format==1 && !opts && !err);return CFDataCreate(NULL,d->bytes,d->n);
}
static void CFRelease(CFDataRef d) {free(d);cf_refs--;}
static const uint8_t *CFDataGetBytePtr(CFDataRef d) {return d->bytes;}
static CFIndex CFDataGetLength(CFDataRef d) {return d->n;}
static ssize_t test_write(int fd,const void *p,size_t n) {
 if(fail_write){errno=EIO;return -1;}
 if(short_writes && n>7)n=7;
 return write(fd,p,n);
}
static int test_fsync(int fd) {if(fail_sync){errno=EIO;return -1;}return fsync(fd);}
static int test_lstat(const char *p,struct stat *s) {int r=lstat(p,s);if(!r)s->st_uid=0;return r;}
#define lstat test_lstat
#define write test_write
#define fsync test_fsync
'''
tests = r'''
#undef write
#undef fsync
#undef lstat
static unsigned cases;
#define CHECK(x) do {assert(x);cases++;} while(0)
static int exists(const char *p) {struct stat s;return lstat(p,&s)==0;}
static void reset(void) {
 unlink(test_bag);unlink(test_temp);rmdir(test_dir);
 wrong_fs=wrong_mount=no_service=create_error=save_error=fail_sync=fail_write=short_writes=0;
 creates=unloads=closes=service_releases=0;assert(!cf_refs);
}
int main(int argc,char **argv) {
 assert(argc==2);snprintf(test_dir,sizeof(test_dir),"%s/keybags",argv[1]);
 snprintf(test_bag,sizeof(test_bag),"%s/keybags/systembag.kb",argv[1]);
 snprintf(test_temp,sizeof(test_temp),"%s/keybags/systembag.kb.writing",argv[1]);
 wrong_fs=1;CHECK(restore_main()==1 && !exists(test_dir) && creates==0);reset();
 wrong_mount=1;CHECK(restore_main()==1 && !exists(test_dir) && creates==0);reset();
 no_service=1;CHECK(restore_main()==1 && !exists(test_bag) && creates==0);reset();
 create_error=1;CHECK(restore_main()==1 && !exists(test_bag) && closes==1 && service_releases==1);reset();
 save_error=1;CHECK(restore_main()==1 && unloads==1 && !exists(test_bag));reset();
 fail_sync=1;CHECK(restore_main()==1 && !exists(test_bag) && !exists(test_temp) && !cf_refs);reset();
 fail_write=1;CHECK(restore_main()==1 && !exists(test_bag) && !exists(test_temp) && !cf_refs);reset();
 short_writes=1;CHECK(restore_main()==0 && exists(test_bag) && !exists(test_temp) && !cf_refs);
 struct stat st;CHECK(stat(test_bag,&st)==0 && st.st_size==584 && (st.st_mode&0777)==0600);
 CHECK(stat(test_dir,&st)==0 && (st.st_mode&0777)==0700);
 int old_creates=creates;CHECK(restore_main()==0 && creates==old_creates);reset();
 CHECK(mkdir(test_dir,0700)==0);int fd=open(test_temp,O_WRONLY|O_CREAT|O_EXCL,0600);
 CHECK(fd>=0 && write(fd,"historical",10)==10 && close(fd)==0);
 CHECK(restore_main()==1 && exists(test_temp) && !exists(test_bag) && creates==0);reset();
 CHECK(mkdir(test_dir,0700)==0);fd=open(test_bag,O_WRONLY|O_CREAT|O_EXCL,0600);
 CHECK(fd>=0 && write(fd,"invalid",7)==7 && close(fd)==0);
 CHECK(restore_main()==0 && creates==0 && stat(test_bag,&st)==0 && st.st_size==7);reset();
 CHECK(symlink("/",test_dir)==0);CHECK(restore_main()==1 && creates==0);unlink(test_dir);
 CHECK(mkdir(test_dir,0700)==0);CHECK(chmod(test_dir,0755)==0);
 CHECK(restore_main()==1 && creates==0);reset();
 printf("%u production RAM-only restore-helper cases passed\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='aks-restore-', dir='/tmp') as tmp:
    p = Path(tmp) / 'test.c'
    p.write_text(header + source + tests)
    for flags in ([], ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']):
        subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', *flags,
                        str(p), '-o', str(Path(tmp)/'test')], check=True)
        subprocess.run([str(Path(tmp)/'test'), tmp], check=True)
