#!/usr/bin/env python3
"""Exercise installed-helper admission and bootstrap using production C."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'init/init.c').read_text()
fn = re.search(r'static int\ninstalled_system_helpers\(void\)\n\{[\s\S]*?^}', source, re.M)[0]
harness = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <setjmp.h>
#include <sys/stat.h>
static const char *selection, *device, *base, *marker;
static int regular, missing, halted;
static jmp_buf jump;
static const char *boot_arg(const char *key) {
 static char shared[128];
 const char *value=!strcmp(key,"system_helpers") ? selection : device;
 if(!value)return NULL;
 snprintf(shared,sizeof(shared),"%s",value);return shared;
}
static int first_line(const char *p,char *s,size_t n) {
 assert(!strcmp(p,"/hakios/etc/system-helpers"));
 if(!marker)return 0;
 snprintf(s,n,"%s",marker);return 1;
}
static int fake_stat(const char *p,struct stat *st) {
 assert(!strcmp(p,"/sbin/launchd.darwin"));st->st_mode=regular?S_IFREG:S_IFLNK;return missing?-1:0;
}
#define lstat fake_stat
static int reboot(int flag) {assert(flag==8);halted++;return 0;}
static void _exit(int status) {assert(status==1);longjmp(jump,1);}
'''
tests = r'''
int main(void) {
 const char *disabled[]={NULL,"0","2","true","11"};
 for(unsigned i=0;i<5;i++){selection=disabled[i];assert(!installed_system_helpers());}
 selection="1";device="ufs_darwin";base="/hakios";marker="hakios-system-helpers-v1";regular=1;
 assert(installed_system_helpers()==1 && !halted);
 for(int i=0;i<7;i++) {
  device="ufs_darwin";base="/hakios";marker="hakios-system-helpers-v1";regular=1;missing=0;
  if(i==0)device=NULL;
  if(i==1)device="ufs_other";
  if(i==2)base="";
  if(i==3)marker=NULL;
  if(i==4)marker="wrong";
  if(i==5)regular=0;
  if(i==6)missing=1;
  if(!setjmp(jump)){installed_system_helpers();assert(0);}
 }
 assert(halted==7);puts("13 installed-helper admission scenarios PASS");
}
'''
bootstrap = (ROOT / 'init/stage0system.c').read_text().replace('#include "mini.h"', '')
bootstrap = bootstrap.replace('main(int argc, char **argv, char **envp)', 'boot_main(int argc, char **argv, char **envp)')
boot_harness = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#define MNT_RDONLY 1
#define O_RDWR 2
static int fail, mounts, switches, executions, halted;
static int open(const char *p,int flags,int mode) {(void)mode;assert(!strcmp(p,"/dev/console") && flags==2);return 3;}
static int dup2(int a,int b){assert(a==3 && b>=0 && b<=2);return b;}
static int close(int a){assert(a==3);return 0;}
static int mount(const char *fs,const char *p,int flags,void *dev) {
 assert(!strcmp(fs,"apfs") && !strcmp(p,"/flash") && flags==1 && !strcmp(dev,"/dev/ufs_darwin"));
 mounts++;return fail==1?-1:0;
}
static int fake_stat(const char *p,struct stat *s) {
 assert(!strcmp(p,"/flash/hakios/sbin/init"));s->st_mode=fail==3?S_IFLNK:S_IFREG;return fail==2?-1:0;
}
#define lstat fake_stat
static int sysctlbyname(const char *p,void *a,void *b,const void *v,size_t n) {
 assert(!strcmp(p,"kern.hakios_switch_root") && !a && !b && n==22 && !memcmp(v,"/flash private/preboot",22));
 switches++;return fail==4?-1:0;
}
static int chdir(const char *p){assert(!strcmp(p,"/"));return fail==5?-1:0;}
static int execve(const char *p,char *const argv[],char *const env[]) {
 assert(!strcmp(p,"/hakios/sbin/init") && !strcmp(argv[0],p) && !argv[1] && env==NULL);
 executions++;return -1;
}
static int reboot(int flag){assert(flag==8);halted++;return 0;}
'''
boot_tests = r'''
int main(void) {
 for(fail=0;fail<6;fail++) {
  mounts=switches=executions=halted=0;
  assert(boot_main(0,NULL,NULL)==1 && mounts==1 && halted==1);
  assert(switches==(fail==0 || fail>=4));
  assert(executions==(fail==0));
 }
 puts("6 read-only bootstrap/failed-exec scenarios PASS");
}
'''
assert re.search(r'int installed = installed_system_helpers\(\);\s*const char \*dev = boot_arg\("root_apfs"\);\s*if \(!installed && dev != NULL\)', source)
with tempfile.TemporaryDirectory(prefix='system-helpers-', dir='/tmp') as tmp:
    for name, code in [('admission', harness + fn + tests), ('bootstrap', boot_harness + bootstrap + boot_tests)]:
        p = Path(tmp) / (name + '.c'); p.write_text(code)
        for flags in ([], ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']):
            subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', *flags, str(p), '-o', str(Path(tmp) / name)], check=True)
            subprocess.run([str(Path(tmp) / name)], check=True)
