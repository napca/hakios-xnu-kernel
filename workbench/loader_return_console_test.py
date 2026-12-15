#!/usr/bin/env python3
"""Exercise the production terminal-return ordering without ARM hardware."""
from pathlib import Path
import os
import re
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'arch/arm64/kernel/loader_return.c').read_text()
body = re.search(r'void\nloader_return\(void\)\n\{[\s\S]*?^}', source, re.M)[0]
# Only the architecture wait instruction is replaced. It remains nonreturning
# in production; the host records that USB refused handback using longjmp.
body = body.replace('__asm__ volatile ("wfe");', 'refused_handback();')
quiesces = list(dict.fromkeys(re.findall(r'\b(hakios_\w+_quiesce)\(\)', body)))
declarations = '\n'.join(
    f'static void {name}(void) {{ diagnostic(); }}'
    for name in quiesces if name != 'hakios_usb_quiesce'
)
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <setjmp.h>
#include <stdio.h>
#define FALSE false
static bool interrupts, suspended, closed, stopped, usb_ok, loader_panic_seen;
static int disableConsoleOutput;
#define TRUE true
static bool loader_return_entered;
static char *debug_buf_base, *debug_buf_ptr;
static unsigned diagnostics, suspends, jumps, persistence;
static uint32_t loader_keep_len;
static char loader_keep[1];
static jmp_buf done;
static void diagnostic(void) {
 assert(disableConsoleOutput && !interrupts && closed && stopped); diagnostics++;
}
static void hakios_ufs_close(void) { assert(disableConsoleOutput); closed=true; }
static void psci_smp_stop_others(void) { assert(disableConsoleOutput && closed); stopped=true; interrupts=false; }
static bool ml_set_interrupts_enabled(bool value) { assert(disableConsoleOutput && closed); bool old=interrupts; interrupts=value; return old; }
static bool hakios_usb_quiesce(void) { diagnostic(); return usb_ok; }
static void refused_handback(void) { assert(!usb_ok && !jumps); longjmp(done,2); }
static int ufshc_panic_oops(const uint8_t *data, uint32_t size, bool full) {
 assert(!closed && data && size && full); persistence++; return 0;
}
static void loader_log_linearize(void) { diagnostic(); }
static void loader_log_puts(const char *s) { (void)s; }
static void loader_log_putc(char c) { (void)c; }
static void loader_log_append_msgbuf(void) { diagnostic(); }
static void loader_jump(int reason, int code) { assert(!reason && !code && usb_ok); diagnostic(); jumps++; longjmp(done,1); }
@DECLARATIONS@
@BODY@
int main(int argc, char **argv) {
 (void)argv; assert(argc>=2 && argc<=5);
 // Each scenario is a fresh process: production's static quiescing is retained.
 interrupts=argc!=3; usb_ok=argc!=4; loader_panic_seen=argc==5;
 char panic[]="retained panic";
 if(loader_panic_seen) { debug_buf_base=panic; debug_buf_ptr=panic+sizeof(panic)-1; }
 int result=setjmp(done);
 if(!result) loader_return();
 assert(disableConsoleOutput && !suspends && !suspended && closed && stopped && !interrupts);
 assert(result==(usb_ok?1:2) && jumps==(usb_ok?1u:0u));
 assert(diagnostics>0 && persistence==(loader_panic_seen?1u:0u));
 puts("return console ordering PASS"); return 0;
}
'''.replace('@DECLARATIONS@', declarations).replace('@BODY@', body)
assert 'console_resume(' not in body
assert '\n\tconsole_suspend();' not in body, 'Suspend itself can wait on console locks'
console = (root.parent / 'xnu-12377-hakios/osfmk/console/serial_console.c').read_text()
write = console[console.index('void\nconsole_write('):]
assert write.index('if (disableConsoleOutput)') < write.index('console_io_allowed()')
unbuffered = re.search(r'void\nconsole_write_unbuffered\(char c\)\n\{[\s\S]*?^}', console, re.M)[0]
write = re.search(r'void\nconsole_write\(char \*str, int size\)\n\{[\s\S]*?^}', console, re.M)[0]
gate_test = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#define __improbable(x) (x)
#define CPU_CONS_BUF_SIZE 256
static int disableConsoleOutput;
static bool console_suspended, irq=true, poisoned;
static unsigned outputs, policies;
static bool is_console_initialized(void) { assert(!poisoned); return true; }
static bool pmap_in_ppl(void) { assert(!poisoned); return false; }
static bool console_io_allowed(void) { assert(!poisoned && irq); policies++; return true; }
static void _cnputs(char *s,int n,bool poll) { (void)s;(void)poll;assert(!poisoned);outputs+=(unsigned)n; }
static void _cnputc(char c,bool poll) { (void)c;(void)poll;assert(!poisoned);outputs++; }
static int get_preemption_level(void) { assert(!poisoned); return 0; }
static char storage[256];
static char *console_ring_reserve_space(int n) { assert(!poisoned && n<=256); return storage; }
static void console_ring_put(char **p,char c) { assert(!poisoned); *(*p)++=c; outputs++; }
static void console_ring_unreserve_space(void) { assert(!poisoned); }
static void console_ring_try_empty(bool fast) { (void)fast; assert(!poisoned); }
@WRITE@
@UNBUFFERED@
int main(void) {
 char text[]="retained log";
 console_write(text,12); console_write_unbuffered('x');
 assert(outputs==13 && policies==1);
 disableConsoleOutput=true; irq=false; poisoned=true;
 // Model console/video locks owned by a stopped CPU: no console internals
 // may be reached, even if the previously suspended console requests polling.
 for(unsigned i=0;i<2;i++) {
  console_suspended=i;
  console_write(text,12); console_write_unbuffered('x');
 }
 assert(outputs==13 && policies==1);
 puts("production buffered/unbuffered console gate bypasses poisoned locks PASS");
}
'''.replace('@WRITE@', write).replace('@UNBUFFERED@', unbuffered)
with tempfile.TemporaryDirectory(prefix='return-console-', dir='/tmp') as tmp:
    path = Path(tmp)
    for smp in (False, True):
        # Single CPU has no stop_others call: IRQ masking is its transition.
        variant = harness if smp else harness.replace(
            'bool old=interrupts; interrupts=value;',
            'bool old=interrupts; stopped=true; interrupts=value;')
        (path / 'test.c').write_text(variant)
        subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-function', '-O1', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', *(['-DGENERIC_PSCI_SMP'] if smp else []),
                        str(path / 'test.c'), '-o', str(path / 'test')], check=True)
        for count in range(1, 5):
            subprocess.run([str(path / 'test'), *(['scenario'] * count)], check=True,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
    (path / 'gate.c').write_text(gate_test)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(path / 'gate.c'), '-o', str(path / 'gate')], check=True)
    subprocess.run([str(path / 'gate')], check=True)
print('Terminal console: thread/IRQ entry, USB refusal, panic persistence; UP/SMP 8 sanitizer scenarios PASS')
