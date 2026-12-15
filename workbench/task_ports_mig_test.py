#!/usr/bin/env python3
"""Run the build's actual MIG request validators against both RPC layouts."""
from pathlib import Path
import subprocess
import tempfile
import re

root = Path(__file__).resolve().parents[1]
source = root.parent / 'xnu-12377-hakios/BUILD/obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/mach/task_server.c'
text = source.read_text()
prefix = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef int kern_return_t;
typedef uint32_t mach_msg_size_t;
typedef int mach_msg_max_trailer_t;
#define mig_internal static
#define __MigTypeCheck 1
#define MACH_MSGH_BITS_COMPLEX 0x80000000u
#define MACH_MSG_PORT_DESCRIPTOR 0
#define MACH_MSG_OOL_PORTS_DESCRIPTOR 2
#define MIG_BAD_ARGUMENTS -304
#define MIG_TYPE_ERROR -300
#define MACH_MSG_SUCCESS 0
typedef struct { uint32_t msgh_bits, msgh_size; uint64_t remote, local; uint32_t voucher, id; } Header;
typedef struct { uint32_t msgh_descriptor_count; } Body;
typedef struct { uint64_t name; uint32_t pad; uint16_t pad2; uint8_t disposition, type; } Port;
typedef struct { uint64_t address; uint8_t deallocate, copy, disposition, type; uint32_t count; } Array;
#pragma pack(push,4)
typedef struct { Header Head; Body msgh_body; Port port1,port2,port3; } Modern;
typedef struct { Header Head; Body msgh_body; Array init_port_set; } LegacyK;
typedef struct { uint64_t ndr; uint32_t init_port_setCnt; } LegacyU;
typedef struct { LegacyK k; LegacyU u; } Legacy;
#pragma pack(pop)
typedef Modern __Request___kernelrpc_mach_ports_register3_t;
typedef Modern __RequestKData___kernelrpc_mach_ports_register3_t;
typedef int __RequestUData___kernelrpc_mach_ports_register3_t;
typedef Legacy __Request__hakios_mach_ports_register_legacy_t;
typedef LegacyK __RequestKData__hakios_mach_ports_register_legacy_t;
typedef LegacyU __RequestUData__hakios_mach_ports_register_legacy_t;
'''
functions = []
for name in ('__MIG_check__Request___kernelrpc_mach_ports_register3_t', '__MIG_check__Request__hakios_mach_ports_register_legacy_t'):
    match = re.search(r'mig_internal kern_return_t ' + re.escape(name) + r'\([\s\S]*?^}', text, re.M)
    assert match, name
    functions.append(match[0])
tests = r'''
int main(void) {
    Modern m={.Head={.msgh_bits=MACH_MSGH_BITS_COMPLEX,.msgh_size=sizeof(m)},.msgh_body={3},
        .port1={.disposition=17},.port2={.disposition=17},.port3={.disposition=17}};
    LegacyK k={.Head={.msgh_bits=MACH_MSGH_BITS_COMPLEX,.msgh_size=sizeof(Legacy)},.msgh_body={1},
        .init_port_set={.type=2,.disposition=17,.count=1}};
    LegacyU u={.init_port_setCnt=1};
    #define MOD(x) __MIG_check__Request___kernelrpc_mach_ports_register3_t((Modern *)(x),NULL,NULL)
    #define OLD() __MIG_check__Request__hakios_mach_ports_register_legacy_t(&k,&u,NULL)
    assert(MOD(&m)==0); assert(OLD()==0);
    /* Actual old request fails modern validator before any descriptor reads. */
    assert(MOD(&k)==MIG_BAD_ARGUMENTS);
    int scenarios=3;
    for(unsigned i=0;i<80;i++) { uint32_t save=k.Head.msgh_size; k.Head.msgh_size=i;
        if(i!=sizeof(Legacy)) assert(OLD()==MIG_BAD_ARGUMENTS);
        k.Head.msgh_size=save; scenarios++;
    }
    k.Head.msgh_bits=0; assert(OLD()==MIG_BAD_ARGUMENTS); k.Head.msgh_bits=MACH_MSGH_BITS_COMPLEX;
    k.msgh_body.msgh_descriptor_count=3; assert(OLD()==MIG_BAD_ARGUMENTS); k.msgh_body.msgh_descriptor_count=1;
    k.init_port_set.type=0; assert(OLD()==MIG_TYPE_ERROR); k.init_port_set.type=2;
    k.init_port_set.disposition=16; assert(OLD()==MIG_TYPE_ERROR); k.init_port_set.disposition=17;
    u.init_port_setCnt=2; assert(OLD()==MIG_TYPE_ERROR);
    u.init_port_setCnt=1; assert(OLD()==0); scenarios+=6;
    puts("MIG validators: old request deterministically returns -304 on modern ABI; legacy size/count/type/disposition validation passes");
    printf("%d generated-validator scenarios passed\n",scenarios);
}
'''
with tempfile.TemporaryDirectory(prefix='task-ports-mig-', dir='/tmp') as tmp:
    p = Path(tmp) / 'test.c'
    p.write_text(prefix+'\n'.join(functions)+tests)
    for flags in ([], ['-fsanitize=address,undefined', '-fno-omit-frame-pointer']):
        subprocess.run(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror', '-g', *flags, str(p), '-o', str(Path(tmp)/'test')], check=True)
        subprocess.run([str(Path(tmp)/'test')], check=True)
