#!/usr/bin/env python3
"""Compile actual patched ipc_validate_local_port with modeled port predicates."""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('xnu', type=Path)
args = parser.parse_args()
source = (args.xnu/'osfmk/ipc/ipc_policy.c').read_text()
fn = re.search(r'__static_testable mach_msg_return_t\nipc_validate_local_port\([\s\S]*?^}', source, re.M)[0]
assert 'reply_port_bootstrap_enforced &&' in fn
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define __static_testable
typedef int mach_msg_return_t;
typedef unsigned mach_msg_option64_t;
typedef unsigned ipc_space_policy_t;
typedef int ipc_sec_policy_t;
typedef struct port { bool active,semantics; int type; } *mach_port_t;
enum { ORDINARY, REPLY, WEAK, KOBJECT, BOOTSTRAP, SERVICE };
enum { IPC_SEC_POLICY_NONE, IPC_SEC_POLICY_REQUIRE_REPLY_PORT_SEMANTICS_KOBJECT,
 IPC_SEC_POLICY_REQUIRE_REPLY_PORT_SEMANTICS_BOOTSTRAP_PORT,
 IPC_SEC_POLICY_REQUIRE_REPLY_PORT_SEMANTICS_SERVICE_PORT };
#define MACH_MSG_SUCCESS 0
#define MACH_SEND_INVALID_REPLY 7
#define IPC_SPACE_POLICY_DEFAULT 1
#define IPC_POLICY_ENHANCED_V1 2
#define IPC_POLICY_ENHANCED_V2 4
#define IPC_PORT_NULL 0
#define IP_VALID(p) ((p)!=0)
#define ip_active(p) ((p)->active)
#define ip_has_reply_port_semantics(p) ((p)->semantics)
#define ip_is_kobject(p) ((p)->type==KOBJECT)
#define ip_is_bootstrap_port(p) ((p)->type==BOOTSTRAP)
#define ip_is_reply_port(p) ((p)->type==REPLY)
#define ip_is_weak_reply_port(p) ((p)->type==WEAK)
#define ipc_convert_msg_options_to_space(o) (o)
#define ipc_should_apply_policy(p,b) (((p)&(b))!=0)
#define current_space() 42
#define ip_get_receiver_name(p) 0x1d03
static bool reply_port_bootstrap_enforced=true;
static unsigned violations;
static int last_policy;
static uint64_t payload;
static void ipc_triage_policy_violation_and_expect_deny(int policy,int space,
 unsigned target,uint64_t subcode,void *port,int aux) {
 assert(space==42 && target==0x1d03 && !port && !aux);
 violations++;last_policy=policy;payload=subcode;
}
'''
tests = r'''
int main(void) {
 unsigned cases=0;
 for(unsigned enabled=0;enabled<2;enabled++)
 for(int type=KOBJECT;type<=SERVICE;type++)
 for(int rt=ORDINARY;rt<=WEAK;rt++)
 for(unsigned opts=0;opts<8;opts++)
 for(unsigned live=0;live<4;live++)
 for(unsigned sem=0;sem<2;sem++) {
  struct port dest={(live&1)!=0,sem,type},reply={(live&2)!=0,false,rt};
  reply_port_bootstrap_enforced=enabled;violations=0;last_policy=0;payload=99;
  bool deny=live==3 && sem && (opts&1) &&
   ((type==KOBJECT && (opts&2) && rt!=REPLY) ||
    (type==BOOTSTRAP && enabled && (opts&4) && rt==ORDINARY) ||
    (type==SERVICE && rt==ORDINARY));
  int result=ipc_validate_local_port(&reply,&dest,opts);
  assert(result==(deny?MACH_SEND_INVALID_REPLY:MACH_MSG_SUCCESS));
  assert(violations==(unsigned)deny);
  if(deny){assert(last_policy==type-KOBJECT+1);assert(payload==(type==BOOTSTRAP?1:0));}
  cases++;
 }
 struct port dest={true,true,BOOTSTRAP};violations=0;
 assert(ipc_validate_local_port(0,&dest,7)==MACH_MSG_SUCCESS && !violations);cases++;
 printf("%u production reply-port policy cases passed\n",cases);
}
'''
with tempfile.TemporaryDirectory(prefix='bootstrap-reply-',dir='/tmp') as tmp:
    p = Path(tmp)/'test.c'
    p.write_text(harness+fn+tests)
    for flags in ([], ['-fsanitize=address,undefined','-fno-omit-frame-pointer']):
        subprocess.run(['clang','-std=gnu11','-Wall','-Wextra','-Werror',*flags,str(p),'-o',str(Path(tmp)/'test')],check=True)
        subprocess.run([str(Path(tmp)/'test')],check=True)
