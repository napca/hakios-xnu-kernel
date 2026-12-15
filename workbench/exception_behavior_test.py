#!/usr/bin/env python3
"""Extract current exception validation; retain bad-mask/right/flavor rejection."""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('xnu',type=Path)
args=p.parse_args()
source=(args.xnu/'osfmk/kern/ipc_tt.c').read_text()
names=('behavior_is_identity_protected','set_exception_behavior_violation',
       'exception_exposes_protected_ports','exception_is_identity_protected',
       'set_exception_behavior_allowed','set_exception_ports_validation')
functions=[]
for name in names:
    functions.append(re.search(r'(?:static (?:boolean_t|bool)|kern_return_t)\n'+name+r'\([\s\S]*?^}',source,re.M)[0])
assert 'TUNABLE(bool, thid_should_crash, "thid_should_crash", true)' in source
assert 'TUNABLE(bool, self_exception_legacy, "self_exception_legacy", false)' in source
prefix=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#define __unused __attribute__((unused))
typedef bool boolean_t;
typedef unsigned exception_mask_t;
typedef unsigned ipc_space_policy_t;
typedef int task_t;
typedef int ipc_port_t;
typedef int kern_return_t;
typedef int exception_behavior_t;
typedef int thread_state_flavor_t;
#define EXCEPTION_DEFAULT 1
#define EXCEPTION_STATE 2
#define EXCEPTION_STATE_IDENTITY 3
#define EXCEPTION_IDENTITY_PROTECTED 4
#define EXCEPTION_STATE_IDENTITY_PROTECTED 5
#define MACH_EXCEPTION_CODES 0x80000000u
#define MACH_EXCEPTION_BACKTRACE_PREFERRED 0x20000000u
#define MACH_EXCEPTION_MASK 0xe0000000u
#define EXC_MASK_VALID 0x3ffeu
#define IPC_POLICY_ENHANCED_V1 1
#define SET_EXCEPTION_ENTITLEMENT "set-exception"
#define IPC_ONLY_ONE_EXCEPTION_PORT "only-one"
#define kGUARD_EXC_EXCEPTION_BEHAVIOR_ENFORCE 6
#define KERN_SUCCESS 0
#define KERN_INVALID_ARGUMENT 4
#define KERN_INVALID_RIGHT 17
#define KERN_DENIED 53
#define TASK_NULL 0
#define IP_VALID(p) ((p)>0)
#define VALID_THREAD_STATE_FLAVOR(f) ((f)==6)
static bool thid_should_crash=true,self_exception_legacy,enhanced,simulated,translated,sip,entitled,only_one,right_valid=true;
static unsigned guards;
static int guard_behavior;
static unsigned guard_mask;
static void mach_port_guard_exception(int behavior,unsigned mask,int flavor) {
 assert(flavor==6);guards++;guard_behavior=behavior;guard_mask=mask;
}
static bool is_ux_handler_port(int p) {return p==2;}
static unsigned ipc_policy_for_task(int task) {(void)task;return enhanced;}
static bool ipc_should_apply_policy(unsigned policy,unsigned bit) {return (policy&bit)!=0;}
static bool SIP_is_enabled(void) {return sip;}
static int current_task(void) {return 42;}
static int current_proc(void) {return 43;}
static bool task_is_translated(int t) {assert(t==42);return translated;}
static bool proc_is_simulated(int p) {assert(p==43);return simulated;}
static const char *task_best_name(int t) {(void)t;return "test";}
static bool IOCurrentTaskHasEntitlement(const char *s) {(void)s;return entitled;}
static bool IOTaskHasEntitlement(int t,const char *s) {(void)t;(void)s;return only_one;}
static bool ipc_is_valid_exception_port(int t,int p) {(void)t;(void)p;return right_valid;}
static void kprintf(const char *fmt, const char *cur, const char *excepting) {
 (void)fmt;(void)cur;(void)excepting;
}
'''
tests=r'''
int main(void) {
 unsigned cases=0;
 for(unsigned legacy=0;legacy<2;legacy++)
 for(unsigned en=0;en<2;en++) for(unsigned task_kind=0;task_kind<3;task_kind++)
 for(unsigned policy=0;policy<2;policy++) for(unsigned sim=0;sim<2;sim++)
 for(unsigned tr=0;tr<2;tr++) for(unsigned sp=0;sp<2;sp++)
 for(unsigned ent=0;ent<2;ent++) for(unsigned one=0;one<2;one++)
 for(unsigned hard=0;hard<2;hard++) for(int port=0;port<3;port++)
 for(unsigned behavior=0;behavior<7;behavior++) for(unsigned extra=0;extra<4;extra++) {
  int task=task_kind==2?42:task_kind;
  self_exception_legacy=legacy;thid_should_crash=en;enhanced=policy;simulated=sim;translated=tr;sip=sp;entitled=ent;only_one=one;
  guards=0;guard_mask=0;guard_behavior=0;
  unsigned b=behavior|(extra&1?MACH_EXCEPTION_CODES:0)|(extra&2?MACH_EXCEPTION_BACKTRACE_PREFERRED:0);
  bool identity=behavior==2 || behavior==4 || behavior==5;
  bool invalid=(port && (behavior<1 || behavior>5)) ||
   ((behavior==4 || (extra&2)) && !(extra&1));
  bool violation=port==1 && (!task || policy) && !identity && !sim;
#if XNU_TARGET_OS_OSX && CONFIG_CSR
  violation=violation && sip;
#endif
#if CONFIG_ROSETTA
  violation=violation && !translated;
#endif
  if(legacy && task==42 && (behavior==1 || behavior==3)) violation=false;
  violation=!ent && ((task && one && policy && !hard) || violation);
  int expected=invalid?KERN_INVALID_ARGUMENT:en && violation?KERN_DENIED:KERN_SUCCESS;
  assert(set_exception_ports_validation(task,0x22,port,b,6,hard)==expected);
  assert(guards==(unsigned)(!invalid && en && violation));
  if(guards){assert(guard_mask==0x22 && (unsigned)guard_behavior==b);}
  cases++;
 }
 // thid_should_crash=0 never disables input validation.
 thid_should_crash=false;entitled=true;guards=0;
 assert(set_exception_ports_validation(1,0x80000000u,1,1,6,false)==KERN_INVALID_ARGUMENT);cases++;
 right_valid=false;
 assert(set_exception_ports_validation(1,0x22,1,1,6,false)==KERN_INVALID_RIGHT);cases++;
 right_valid=true;
 assert(set_exception_ports_validation(1,0x22,1,1,7,false)==KERN_INVALID_ARGUMENT);cases++;
 assert(!guards);
 printf("%u production exception validation/policy cases passed\n",cases);
 (void)SIP_is_enabled;(void)task_is_translated;
}
'''
with tempfile.TemporaryDirectory(prefix='exception-behavior-',dir='/tmp') as tmp:
    src=Path(tmp)/'test.c';src.write_text(prefix+'\n'.join(functions)+tests)
    for mac in (0,1):
        for flags in ([],['-fsanitize=address,undefined','-fno-omit-frame-pointer']):
            subprocess.run(['clang','-std=gnu11','-Wall','-Wextra','-Werror',f'-DXNU_TARGET_OS_OSX={mac}',f'-DCONFIG_CSR={mac}',f'-DCONFIG_ROSETTA={mac}',*flags,str(src),'-o',str(Path(tmp)/'test')],check=True)
            subprocess.run([str(Path(tmp)/'test')],check=True)
