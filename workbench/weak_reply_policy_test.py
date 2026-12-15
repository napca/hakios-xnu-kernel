#!/usr/bin/env python3
"""Test actual weak-reply policy callback and construct-entitlement branch."""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('xnu', type=Path)
args = p.parse_args()
policy = (args.xnu/'osfmk/ipc/ipc_policy.c').read_text()
callback = re.search(r'static bool\nipc_sec_policy_should_apply_weak_reply_port\([\s\S]*?^}',policy,re.M)[0]
assert 'if (!weak_reply_port_entitlement_enforced)' in callback
assert re.search(r'static TUNABLE\(bool, weak_reply_port_entitlement_enforced, "weak_reply_port_entitlement_enforced", true\)',policy)
source = (args.xnu/'osfmk/ipc/mach_port.c').read_text()
branch = source.split('\tconst char *port_policy_entitlement = ',1)[1].split('\n\t/*\n\t *\tStep 2.',1)[0]
branch = '\tconst char *port_policy_entitlement = '+branch
prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define MPO_WEAK_REPLY_PORT 0x4000
#define IPC_POLICY_ENHANCED_V1 1
#define IPC_SEC_POLICY_DISALLOW_CONSTRUCT_WEAK_REPLY_PORT_WITHOUT_ENTITLEMENT 7
#define IPC_SEC_POLICY_VIOLATION_ACTION_DENY 1
#define IP_NULL 0
#define KERN_DENIED 5
#define kGUARD_EXC_INVALID_MPO_ENTITLEMENT 66
typedef int ipc_sec_policy_violation_action_t;
static bool weak_reply_port_entitlement_enforced=true,entitled,sip;
static unsigned triaged,guards;
struct config { const char *pol_construct_entitlement; };
static struct config configs[]={{0},{"weak-reply"},{"ool-connection"}};
static struct config *ipc_policy(unsigned type) {return &configs[type];}
static bool ipc_should_apply_policy(unsigned pol,unsigned mask) {return pol&mask;}
static bool IOCurrentTaskHasEntitlement(const char *s) {assert(s);return entitled;}
#if XNU_TARGET_OS_OSX && CONFIG_CSR
static bool SIP_is_enabled(void) {return sip;}
#endif
'''
suffix = r'''
static int ipc_triage_policy_violation(int pol,int space,unsigned flags,int sub,void *port,int aux) {
 assert(pol==7 && space==42 && (flags&MPO_WEAK_REPLY_PORT) && !sub && !port && !aux);
 triaged++;if(ipc_sec_policy_should_apply_weak_reply_port()){guards++;return 1;}return 0;
}
static void mach_port_guard_exception(unsigned flags,int sub,int flavor) {
 assert(flags && !sub && flavor==66);guards++;
}
static int construct(unsigned type,unsigned policy,unsigned flags) {
 struct {unsigned io_type;} label={type};
 struct {unsigned flags;} storage={flags},*options=&storage;
 int space=42;
BRANCH
 return 0;
}
int main(void) {
 unsigned cases=0;
 for(unsigned en=0;en<2;en++)
 for(unsigned ent=0;ent<2;ent++)
 for(unsigned enhanced=0;enhanced<2;enhanced++)
 for(unsigned s=0;s<2;s++)
 for(unsigned type=0;type<3;type++) {
  weak_reply_port_entitlement_enforced=en;entitled=ent;sip=s;(void)sip;guards=triaged=0;
  unsigned flags=type==1?0x4010:type==2?0x10010:0x10;
  bool checked=type && enhanced && !ent;
  bool weak_enforced=en;
#if XNU_TARGET_OS_OSX && CONFIG_CSR
  weak_enforced=weak_enforced && sip;
#endif
  bool denied=checked && (type==2 || weak_enforced);
  assert(construct(type,enhanced,flags)==(denied?KERN_DENIED:0));
  assert(guards==(unsigned)denied && triaged==(unsigned)(checked && type==1));cases++;
 }
 printf("%u production weak-reply construction policy cases passed\n",cases);
}
'''.replace('BRANCH',branch)
with tempfile.TemporaryDirectory(prefix='weak-reply-',dir='/tmp') as tmp:
    src=Path(tmp)/'test.c'
    src.write_text(prefix+callback+suffix)
    for mac in (0,1):
        for flags in ([],['-fsanitize=address,undefined','-fno-omit-frame-pointer']):
            subprocess.run(['clang','-std=c11','-Wall','-Wextra','-Werror',f'-DXNU_TARGET_OS_OSX={mac}',f'-DCONFIG_CSR={mac}',*flags,str(src),'-o',str(Path(tmp)/'test')],check=True)
            subprocess.run([str(Path(tmp)/'test')],check=True)
