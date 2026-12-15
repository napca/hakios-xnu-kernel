#!/usr/bin/env python3
"""Extract init's opt-in cache mount and check every gate before bindfs."""
from pathlib import Path
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root/'init/init.c').read_text()
fn = re.search(r'static void\nmount_launchd_job_cache\(void\)\n\{[\s\S]*?^}',source,re.M)[0]
harness = r'''
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
static const char *arg;
static int missing,regular=1,bind_ok=1,binds,checks,failed;
static long length=100;
static const char *boot_arg(const char *s) {assert(!strcmp(s,"launchd_job_cache"));return arg;}
static const char *in_image(const char *s) {
 assert(!strcmp(s,"/xpc") || !strcmp(s,"/xpc/launchd.plist"));
 return !strcmp(s,"/xpc")?"/hakios/xpc":"/hakios/xpc/launchd.plist";
}
static int test_stat(const char *s,struct stat *st) {
 assert(!strcmp(s,"/hakios/xpc/launchd.plist"));st->st_size=length;
 st->st_mode=regular?S_IFREG:S_IFDIR;return missing?-1:0;
}
#define stat(p,s) test_stat(p,s)
static int bind_dir(const char *from,const char *to) {
 assert(!strcmp(from,"/hakios/xpc") && !strcmp(to,"/System/Library/xpc"));binds++;return bind_ok;
}
static void check(int ok,const char *s) {assert(s);checks++;if(!ok)failed++;}
'''
tests = r'''
int main(void) {
 const char *disabled[]={NULL,"0","2","true","11"};
 for(unsigned i=0;i<5;i++){arg=disabled[i];mount_launchd_job_cache();assert(!binds && !checks);}
 arg="1";missing=1;mount_launchd_job_cache();assert(!binds && failed==1);
 missing=0;regular=0;mount_launchd_job_cache();assert(!binds && failed==2);
 regular=1;length=7;mount_launchd_job_cache();assert(!binds && failed==3);
 length=8;mount_launchd_job_cache();assert(binds==1 && failed==3);
 bind_ok=0;mount_launchd_job_cache();assert(binds==2 && failed==4);
 puts("10 production init cache-mount gates passed");
}
'''
with tempfile.TemporaryDirectory(prefix='job-cache-mount-',dir='/tmp') as tmp:
    p=Path(tmp)/'test.c'
    p.write_text(harness+fn+tests)
    for flags in ([],['-fsanitize=address,undefined','-fno-omit-frame-pointer']):
        subprocess.run(['clang','-std=gnu11','-Wall','-Wextra','-Werror',*flags,str(p),'-o',str(Path(tmp)/'test')],check=True)
        subprocess.run([str(Path(tmp)/'test')],check=True)
