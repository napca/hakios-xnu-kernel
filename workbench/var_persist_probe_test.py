#!/usr/bin/env python3
"""Exercise the two-boot probe on host files with Darwin syscall adapters."""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
header = r'''
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int sysctlbyname(const char *key,void *buf,size_t *n,void *v,size_t m) {
    (void)v; (void)m;
    if (strcmp(key,"kern.apfs_rw") || getenv("NO_APFS")) return -1;
    const char text[]="/private/var: mounted";
    if (*n < sizeof(text)) return -1;
    memcpy(buf,text,sizeof(text)); *n=sizeof(text); return 0;
}
static int darwin_setxattr(const char *p,const char *n,const void *b,size_t s,unsigned pos,int opts) {
    (void)pos; (void)opts; return lsetxattr(p,n,b,s,0);
}
static ssize_t darwin_getxattr(const char *p,const char *n,void *b,size_t s,unsigned pos,int opts) {
    (void)pos; (void)opts; return lgetxattr(p,n,b,s);
}
static long mini_syscall(long n,long a,long b,long c,long d,long e,long f) {
    (void)n; (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0;
}
#define XATTR_NOFOLLOW 1
#define setxattr darwin_setxattr
#define getxattr darwin_getxattr
'''
with tempfile.TemporaryDirectory(prefix='var-persist-probe-', dir='/tmp') as tmp:
    work = Path(tmp)
    source = (ROOT / 'init/var_persist_test.c').read_text().replace('#include "mini.h"', header)
    source = source.replace('/private/var/db/hakios-persistence', str(work / 'probe'))
    (work / 'test.c').write_text(source)
    flags = ['-D_DEFAULT_SOURCE', '-std=c11', '-Wall', '-Wextra', '-Werror']
    if os.environ.get('SANITIZE') == '1':
        flags += ['-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    subprocess.run(['cc', *flags, str(work / 'test.c'), '-o', str(work / 'test')], check=True)

    def run(mode, success, env=None):
        result = subprocess.run([str(work / 'test'), mode], capture_output=True, text=True, env=env)
        assert result.returncode == (0 if success else 1), result.stdout + result.stderr
        assert ('VAR_PERSIST PASS:' if success else 'VAR_PERSIST FAIL:') in result.stdout

    run('verify', False)
    assert not (work / 'probe').exists()
    run('seed', False, dict(os.environ, NO_APFS='1'))
    assert not (work / 'probe').exists()
    run('seed', True)
    run('verify', True)
    run('seed', False)
    file = work / 'probe/poco-f1-v1.bin'
    data = file.read_bytes()
    file.write_bytes(b'bad')
    run('verify', False)
    file.write_bytes(data)
    os.setxattr(file, 'user.hakios.persistence', b'bad')
    run('verify', False)
    run('invalid', False)
print('8 persistence probe scenarios PASS (host syscall adapters, not device APFS)')
