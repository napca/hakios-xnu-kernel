#!/usr/bin/env python3
"""Compile actual compatibility wrappers with ownership/failure-injection fakes."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
patch = (root / 'kernel/patches/0004-mach.patch').read_text()
section = patch.split('diff --git a/osfmk/kern/ipc_tt.c ', 1)[1].split('diff --git ', 1)[0]
added = '\n'.join(line[1:] for line in section.splitlines() if line.startswith('+') and not line.startswith('+++'))
code = '\n'.join(re.search(r'kern_return_t\n'+name+r'\([\s\S]*?^}', added, re.M)[0]
                 for name in ('hakios_mach_ports_register_legacy', 'hakios_mach_ports_lookup_legacy'))
assert 'hakios_mach_ports_register_legacy' in code
prefix = r'''
#include <assert.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
typedef void *ipc_port_t;
typedef struct { ipc_port_t port; } mach_port_ool_t;
typedef mach_port_ool_t *mach_port_array_t;
typedef unsigned mach_msg_type_number_t;
typedef int kern_return_t;
typedef void *task_t;
#define TASK_PORT_REGISTER_MAX 3
#define IP_NULL NULL
#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define KERN_INVALID_RIGHT 17
#define KERN_RESOURCE_SHORTAGE 3
#define Z_WAITOK 0
static int injected, allocation_fail, freed, calls;
static ipc_port_t received[3];
static mach_port_array_t mach_port_array_alloc(unsigned n, int flags) {
    (void)flags; assert(n == 3);
    return allocation_fail ? NULL : calloc(n, sizeof(mach_port_ool_t));
}
static void mach_port_array_free(mach_port_array_t p, unsigned n) {
    assert(p != NULL && n <= 3); freed++; free(p);
}
static kern_return_t _kernelrpc_mach_ports_register3(task_t t, ipc_port_t a, ipc_port_t b, ipc_port_t c) {
    calls++; received[0]=a; received[1]=b; received[2]=c;
    return !t ? KERN_INVALID_ARGUMENT : injected;
}
static kern_return_t _kernelrpc_mach_ports_lookup3(task_t t, ipc_port_t *a, ipc_port_t *b, ipc_port_t *c) {
    calls++; if (!t || injected) return !t ? KERN_INVALID_ARGUMENT : injected;
    *a=(void *)1; *b=NULL; *c=(void *)3; return 0;
}
'''
tests = r'''
int main(void) {
    int scenarios=0;
    for (unsigned n=0; n<=3; n++) {
        mach_port_array_t p=n ? calloc(n,sizeof(mach_port_ool_t)):NULL;
        for(unsigned i=0;i<n;i++) p[i].port=(void *)(size_t)(i+1);
        int old=freed;
        assert(hakios_mach_ports_register_legacy((void *)1,p,n)==0);
        assert(freed==old+(n!=0));
        for(unsigned i=0;i<3;i++) assert(received[i]==(i<n?(void *)(size_t)(i+1):NULL));
        scenarios++;
    }
    for (int error=4;error<=17;error+=13) {
        for(unsigned n=0;n<=3;n++) {
            mach_port_array_t p=n?calloc(n,sizeof(mach_port_ool_t)):NULL;
            int old=freed; injected=error;
            assert(hakios_mach_ports_register_legacy((void *)1,p,n)==error);
            assert(freed==old); free(p); scenarios++;
        }
    }
    injected=0;
    int old=calls;
    assert(hakios_mach_ports_register_legacy((void *)1,NULL,1)==4);
    assert(hakios_mach_ports_register_legacy((void *)1,NULL,4)==4);
    assert(hakios_mach_ports_register_legacy((void *)1,NULL,~0u)==4);
    assert(calls==old); scenarios+=3;
    mach_port_array_t p=calloc(1,sizeof(mach_port_ool_t));
    old=freed; assert(hakios_mach_ports_register_legacy(NULL,p,1)==4);
    assert(freed==old); free(p); scenarios++;
    for(int error=0;error<=17;error+=17) {
        injected=error; unsigned n=99; p=(void *)1; old=freed;
        assert(hakios_mach_ports_lookup_legacy((void *)1,&p,&n)==error);
        if(!error) { assert(n==3 && p[0].port==(void *)1 && !p[1].port && p[2].port==(void *)3); mach_port_array_free(p,n); }
        else { assert(!p && !n && freed==old+1); }
        scenarios++;
    }
    injected=0; unsigned n=99; p=(void *)1; old=freed;
    assert(hakios_mach_ports_lookup_legacy(NULL,&p,&n)==4);
    assert(!p && !n && freed==old+1); scenarios++;
    allocation_fail=1; old=calls; n=99; p=(void *)1;
    assert(hakios_mach_ports_lookup_legacy((void *)1,&p,&n)==3);
    assert(!p && !n && calls==old); scenarios++;
    printf("%d wrapper ownership/bounds/error scenarios passed\n",scenarios);
}
'''
with tempfile.TemporaryDirectory(prefix='task-ports-', dir=os.environ.get('TMPDIR', '/tmp')) as tmp:
    source = Path(tmp) / 'test.c'
    binary = Path(tmp) / 'test'
    source.write_text(prefix + code + tests)
    for flags in ([], ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']):
        subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-g', *flags, str(source), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
