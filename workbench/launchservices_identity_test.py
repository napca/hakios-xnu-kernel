#!/usr/bin/env python3
"""Exercise the actual persistent-init identity and cache invalidation functions."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
source = (ROOT / 'init/init.c').read_text()
names = ('path_join', 'is_launchservices_file', 'image_identity_file',
         'launchservices_image_identity', 'launchservices_for_this_image')
functions = '\n'.join(re.search(r'static (?:int|void)\n' + name +
                                r'\([^\n]*\)\n\{[\s\S]*?^}', source, re.M)[0]
                      for name in names)
harness = r'''
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#define IMAGE_ID "real-id"
#define IMAGE_ID_KEPT "kept-id"
#define LS_DAEMONS "daemons"
struct fake_dirent { unsigned short d_reclen; char d_name[128]; };
#define dirent fake_dirent
static int var_is_apfs = 1, enabled = 1, wrong_root, wrong_header;
static int short_reads, read_failure, denied_real;
static char shared_arg[128];
static const char *boot_arg(const char *key) {
    strcpy(shared_arg, !strcmp(key,"root_apfs") ? (wrong_root ? "md0" : "ufs_darwin") : (enabled ? "1" : "0"));
    return shared_arg;
}
static const char *in_image(const char *path) { return path + 1; }
static int t_open(const char *path, int flags, int mode) {
    if (!strcmp(path, IMAGE_ID) && denied_real) { errno=EACCES; return -1; }
    if (!strcmp(path, "/dev/rufs_darwin")) path=wrong_header ? "wrong-block" : "etc/legacy-system.block";
    return open(path,flags,mode);
}
static ssize_t t_read(int fd, void *buf, size_t size) {
    if (read_failure) { errno=EIO; return -1; }
    return read(fd,buf,short_reads && size > 3 ? 3 : size);
}
static ssize_t getdirentries(int fd, char *buf, size_t size, off_t *pos) {
    (void)fd; (void)size;
    if ((*pos)++) return 0;
    struct fake_dirent entry={sizeof(entry),"com.apple.LaunchServices-test.csstore"};
    /* One container then one database. */
    if (fd == 3) strcpy(entry.d_name,"container");
    memcpy(buf,&entry,sizeof(entry)); return sizeof(entry);
}
#define open t_open
#define read t_read
'''
tests = r'''
#undef open
#undef read
static void put(const char *p,const void *data,size_t size) {
    int fd=open(p,O_WRONLY|O_CREAT|O_TRUNC,0600); assert(fd>=0);
    assert(write(fd,data,size)==(ssize_t)size); assert(!close(fd));
}
static const char id[]="legacy-sha256:859f8b77c0d2df96d4fd8038befddbda0586313982922c2e028fada637dfc797";
int main(void) {
    char out[128], block[4096]={0}, long_id[180];
    memcpy(block+32,"NXSB",4);
    assert(!mkdir("etc",0700));
    put("etc/legacy-system.block",block,sizeof(block));
    put("wrong-block",block,sizeof(block));
    put("etc/legacy-system-id",id,strlen(id));
    assert(launchservices_image_identity(out,sizeof(out)) && !strcmp(out,id));
    enabled=0; assert(!launchservices_image_identity(out,sizeof(out))); enabled=1;
    var_is_apfs=0; assert(!launchservices_image_identity(out,sizeof(out))); var_is_apfs=1;
    wrong_root=1; assert(!launchservices_image_identity(out,sizeof(out))); wrong_root=0;
    block[100]=1; put("wrong-block",block,sizeof(block));
    wrong_header=1; assert(!launchservices_image_identity(out,sizeof(out))); wrong_header=0;
    put("etc/legacy-system.block",block,4095); assert(!launchservices_image_identity(out,sizeof(out)));
    put("etc/legacy-system.block",block,sizeof(block));
    assert(launchservices_image_identity(out,sizeof(out)));
    put("etc/legacy-system-id","legacy-sha256:bad",17); assert(!launchservices_image_identity(out,sizeof(out)));
    put("etc/legacy-system-id",id,strlen(id));
    put(IMAGE_ID,"real-system-uuid\r\n",18);
    assert(launchservices_image_identity(out,sizeof(out)) && !strcmp(out,"real-system-uuid"));
    short_reads=1; assert(launchservices_image_identity(out,sizeof(out))); short_reads=0;
    read_failure=1; assert(!launchservices_image_identity(out,sizeof(out))); read_failure=0;
    memset(long_id,'a',sizeof(long_id)); put(IMAGE_ID,long_id,sizeof(long_id));
    assert(!launchservices_image_identity(out,sizeof(out)));
    put(IMAGE_ID,"abc\nother",9); assert(!launchservices_image_identity(out,sizeof(out)));
    put(IMAGE_ID,"abc\0def",7); assert(!launchservices_image_identity(out,sizeof(out)));
    put(IMAGE_ID,"",0); assert(!launchservices_image_identity(out,sizeof(out)));
    assert(!unlink(IMAGE_ID)); denied_real=1;
    assert(!launchservices_image_identity(out,sizeof(out))); denied_real=0;
    assert(!mkdir("daemons",0700)); assert(!mkdir("daemons/container",0700));
    assert(!mkdir("daemons/container/Library",0700)); assert(!mkdir("daemons/container/Library/Caches",0700));
    const char *db="daemons/container/Library/Caches/com.apple.LaunchServices-test.csstore";
    put(db,"db",2); launchservices_for_this_image(); assert(access(db,F_OK));
    assert(image_identity_file(IMAGE_ID_KEPT,out,sizeof(out))==1 && !strcmp(out,id));
    put(db,"db",2); launchservices_for_this_image(); assert(!access(db,F_OK));
    put(IMAGE_ID,"another-system\n",15); launchservices_for_this_image(); assert(access(db,F_OK));
    put(db,"db",2); launchservices_for_this_image(); assert(!access(db,F_OK));
    put(IMAGE_ID_KEPT,long_id,sizeof(long_id)); launchservices_for_this_image(); assert(access(db,F_OK));
    puts("24 identity/refusal/read-integrity/cache-lifecycle checks PASS");
}
'''
# Host APIs only in this harness; no device commands.
harness = harness.replace('#include <unistd.h>', '#include <unistd.h>\n#include <sys/stat.h>')
with tempfile.TemporaryDirectory(prefix='ls-identity-') as temp:
    path = Path(temp)
    (path / 'test.c').write_text(harness + functions + tests)
    flags = ['-std=c11', '-Wall', '-Wextra', '-Werror']
    if os.environ.get('SANITIZE') == '1':
        flags += ['-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
    subprocess.run(['cc', *flags, str(path / 'test.c'), '-o', str(path / 'test')], check=True)
    subprocess.run([str(path / 'test')], cwd=path, check=True)
