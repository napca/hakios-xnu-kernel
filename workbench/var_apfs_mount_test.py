#!/usr/bin/env python3
"""Production mount admission: mount-only never formats or falls back to RAM."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'init/init.c').read_text()
function = re.search(r'static int\nmount_var_apfs\(void\)\n\{[\s\S]*?^}', source, re.M)[0]
harness = r'''
#include <assert.h>
#include <errno.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#define VAR_APFS_DEV "/dev/ufs_darwin_var"
static const char *selection;
static int var_is_apfs, formats, forced, mounts, halted, format_ok, mount_ok;
static jmp_buf stopped;
static const char *boot_arg(const char *key) {
    assert(!strcmp(key, "var_apfs")); return selection;
}
static int var_apfs_format(int force) { formats++; forced=force; return format_ok; }
static int mount(const char *fs,const char *path,int flags,void *data) {
    assert(!strcmp(fs,"apfs") && !strcmp(path,"/private/var") && flags==0);
    assert(!strcmp(data,VAR_APFS_DEV ",rw")); mounts++;
    if (!mount_ok) { errno=EIO; return -1; } return 0;
}
static int reboot(int flag) { assert(flag==8); halted++; return 0; }
static void fake_exit(int status) { assert(status==1); longjmp(stopped,1); }
#define _exit fake_exit
'''
tests = r'''
static void reset(const char *s) {
    selection=s; var_is_apfs=formats=forced=mounts=halted=0; format_ok=mount_ok=1;
}
int main(void) {
    const char *disabled[]={NULL,"0","2","true","mountx","formatx"};
    for(unsigned i=0;i<sizeof(disabled)/sizeof(disabled[0]);i++) {
        reset(disabled[i]); assert(!mount_var_apfs());
        assert(!formats && !mounts && !halted && !var_is_apfs);
    }
    reset("mount"); format_ok=0;
    assert(mount_var_apfs() && var_is_apfs && !formats && mounts==1 && !halted);
    reset("mount"); mount_ok=0;
    if(!setjmp(stopped)) { mount_var_apfs(); assert(0); }
    assert(!formats && mounts==1 && halted==1 && !var_is_apfs);
    reset("1"); assert(mount_var_apfs() && formats==1 && !forced && var_is_apfs);
    reset("format"); assert(mount_var_apfs() && formats==1 && forced && var_is_apfs);
    reset("1"); format_ok=0;
    assert(!mount_var_apfs() && formats==1 && !mounts && !halted && !var_is_apfs);
    reset("1"); mount_ok=0;
    assert(!mount_var_apfs() && formats==1 && mounts==1 && !halted && !var_is_apfs);
    puts("12 var_apfs mount admission scenarios PASS");
}
'''
with tempfile.TemporaryDirectory(prefix='var-apfs-mount-') as tmp:
    path = Path(tmp)
    (path / 'test.c').write_text(harness + function + tests)
    flags = ['-std=c11', '-Wall', '-Wextra', '-Werror']
    if os.environ.get('SANITIZE') == '1':
        flags += ['-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
    subprocess.run(['cc', *flags, str(path / 'test.c'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], check=True)
