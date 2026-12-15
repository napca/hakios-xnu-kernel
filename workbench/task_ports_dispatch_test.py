#!/usr/bin/env python3
"""Exercise the actual ABI dispatch block; modern path/default stays intact."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
text = (root.parent / 'xnu-12377-hakios/osfmk/kern/ipc_kobject.c').read_text()
block = text.split('\tint original_kobjidx __unused = ', 1)[1].split('\n\t/* Get the reply_size. */', 1)[0]
block = '\tint original_kobjidx __unused = ' + block
prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>
#define __unused __attribute__((unused))
#define KOBJ_IDX_NOT_SET -1
#define MACH_MSGH_BITS_COMPLEX 0x80000000u
typedef struct { uint32_t msgh_bits, size; uint64_t remote,local; uint32_t voucher,id; } Header;
typedef struct {Header header; struct {uint32_t msgh_descriptor_count;} body;} mach_msg_base_t;
typedef struct {int num,kobjidx;} Entry;
static Entry entries[]={{3403,9},{3404,10},{3466,11},{3467,12},{3405,13}};
static Entry *find_mig_hash_entry(int id) {
    for(unsigned i=0;i<sizeof(entries)/sizeof(*entries);i++) if(entries[i].num==id) return &entries[i];
    return NULL;
}
static Entry *dispatch(int request_msgh_id, bool hakios_task_ports_legacy, Header *req_hdr, int *filter) {
    Entry *ptr=find_mig_hash_entry(request_msgh_id);
'''
suffix = r'''
    *filter=original_kobjidx;
    return ptr;
}
int main(void) {
    int scenarios=0;
    for(int enabled=0;enabled<=1;enabled++) for(int complex=0;complex<=1;complex++) for(unsigned count=0;count<5;count++) {
        mach_msg_base_t msg={.header={.msgh_bits=complex?MACH_MSGH_BITS_COMPLEX:0},.body={count}};
        int filter;
        Entry *p=dispatch(3403,enabled,&msg.header,&filter);
        assert(p && p->num==(enabled && complex && count==1 ? 3466:3403)); assert(filter==9);
        p=dispatch(3404,enabled,&msg.header,&filter);
        assert(p && p->num==(enabled?3467:3404)); assert(filter==10);
        p=dispatch(3405,enabled,&msg.header,&filter); assert(p && p->num==3405 && filter==13);
        assert(!dispatch(3466,enabled,&msg.header,&filter));
        assert(!dispatch(3467,enabled,&msg.header,&filter));
        assert(!dispatch(99999,enabled,&msg.header,&filter)); assert(filter==-1);
        scenarios+=6;
    }
    printf("%d ABI dispatch/default/private-ID/filter-index scenarios passed\n",scenarios);
}
'''
with tempfile.TemporaryDirectory(prefix='task-ports-dispatch-', dir='/tmp') as tmp:
    source = Path(tmp)/'test.c'
    source.write_text(prefix+block+suffix)
    for flags in ([], ['-fsanitize=address,undefined','-fno-omit-frame-pointer']):
        subprocess.run(['clang','-std=c11','-Wall','-Wextra','-Werror','-g',*flags,str(source),'-o',str(Path(tmp)/'test')],check=True)
        subprocess.run([str(Path(tmp)/'test')],check=True)
