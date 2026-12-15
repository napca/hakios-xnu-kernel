#!/usr/bin/env python3
"""Production XNU descriptor export + ath10k synthetic node, no device access."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
lx = (root / 'drivers/board/lx.c').read_text()
bus = (root / 'kernel/lx/src-ath10k/lx_ath10k_bus.c').read_text()
export = lx[lx.index('int\nlx_os_snoc_description'):lx.index('int\nlx_os_firmware')]
node = bus[bus.index('static struct resource membase'):bus.index('const struct property *\nof_find_property')]
properties = bus[bus.index('const struct property *\nof_find_property'):bus.index('int of_property_read_u32_index')]
prepare = bus[bus.index('int lx_prepare(void)'):bus.index('static void stop_generation')]
harness = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "include/board/lx.h"
#include "workbench/peripheral_fixture.h"
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
#define IORESOURCE_MEM 0x200
struct resource { unsigned long long start, end; unsigned flags; };
struct property { const char *name; int length; const void *value; };
struct device_node { const char *name, *full_name; const struct property *properties; int nproperties; };
static struct hakios_board board;
static const struct hakios_board *selected;
static unsigned backend, cases, bases, pools;
static int export_fail, base_fail, pool_fail, corrupt;
const struct hakios_board *hakios_board(void) { return selected; }
unsigned lx_backend_id(void) { return backend; }
@EXPORT@
/* Corruption is injected between real producer and real consumer, not in their
 * validation logic. This models a bad/older boundary implementation. */
static int described(struct lx_snoc_description *out) {
 if(export_fail) return export_fail;
 int ret=lx_os_snoc_description(out);if(ret) return ret;
 switch(corrupt) {
 case 1:out->mmio_base=0;break;case 2:out->mmio_size=0;break;
 case 3:out->mmio_base++;break;case 4:out->mmio_size++;break;
 case 5:out->mmio_base=~0ull-4095;out->mmio_size=8192;break;
 case 6:out->calibration_variant[0]=0;break;
 case 7:memset(out->calibration_variant,'x',sizeof(out->calibration_variant));break;
 case 8:out->host_cap_policy=3;break;
 }
 return 0;
}
#define lx_os_snoc_description described
@NODE@
@PROPERTIES@
static int lx_base_init(void) { bases++;return base_fail; }
static int lx_pool_init(void) { pools++;return pool_fail; }
@PREPARE@
#undef lx_os_snoc_description
static void reset(void) {
 board=passive_snoc_board;selected=&board;backend=LX_BACKEND_ATH10K;
 bases=pools=0;export_fail=base_fail=pool_fail=corrupt=0;
}
static void denied(void) {
 struct lx_snoc_description before,after;memset(&before,0xa5,sizeof(before));after=before;
 assert(lx_os_snoc_description(&after)==ENXIO && !memcmp(&before,&after,sizeof(before)));
 struct lx_snoc_description old=description;struct resource resource=membase;
 assert(lx_prepare()==ENXIO && !bases && !pools);
 assert(!memcmp(&old,&description,sizeof(old)) && !memcmp(&resource,&membase,sizeof(resource)));cases++;
}
int main(void) {
 reset();assert(lx_os_snoc_description(NULL)==EINVAL);cases++;
 reset();selected=NULL;denied();
 reset();selected=&(struct hakios_board){0};denied();
 for(unsigned b=0;b<3;b++){reset();backend=b==0?LX_BACKEND_NONE:b==1?LX_BACKEND_ATH11K:99;denied();}
 reset();board.wifi_snoc.calibration_variant=NULL;denied();
 reset();board.wifi_snoc.calibration_variant="bad/name";denied();
 reset();board.wifi_snoc.host_cap_policy=3;denied();
 reset();board.wifi_snoc.ce_intids[1]=board.wifi_snoc.ce_intids[0];denied();
 for(unsigned policy=0;policy<3;policy++) {
  reset();board.wifi_snoc.host_cap_policy=policy;
  assert(!lx_prepare() && bases==1 && pools==1);
  assert(membase.start==board.wifi_snoc.mmio_base && membase.end==membase.start+board.wifi_snoc.mmio_size-1);
  assert(membase.flags==IORESOURCE_MEM && description.host_cap_policy==policy);
  const char *variant=NULL;assert(!of_property_read_string(&node,"qcom,calibration-variant",&variant));
  assert(!strcmp(variant,board.wifi_snoc.calibration_variant));
  assert(of_find_property(&node,"qcom,snoc-host-cap-skip-quirk",NULL)!=NULL ? policy==1 : policy!=1);
  assert(of_find_property(&node,"qcom,snoc-host-cap-8bit-quirk",NULL)!=NULL ? policy==2 : policy!=2);
  assert(node.nproperties==(policy?3:2));cases++;
 }
 reset();char longest[64];memset(longest,'a',63);longest[63]=0;board.wifi_snoc.calibration_variant=longest;
 assert(!lx_prepare() && !strcmp(description.calibration_variant,longest));cases++;
 for(int mode=0;mode<=8;mode++) {
  reset();corrupt=mode;if(!mode) export_fail=EIO;
  struct lx_snoc_description before=description;struct resource resource=membase;
  struct property props[3];memcpy(props,properties,sizeof(props));int count=node.nproperties;
  assert(lx_prepare()==(mode?EINVAL:EIO) && !bases && !pools);
  assert(!memcmp(&before,&description,sizeof(before)) && !memcmp(&resource,&membase,sizeof(resource)));
  assert(!memcmp(props,properties,sizeof(props)) && count==node.nproperties);cases++;
 }
 reset();base_fail=1;assert(lx_prepare()==ENOMEM && bases==1 && pools==0);cases++;
  reset();pool_fail=1;assert(lx_prepare()==ENOMEM && bases==1 && pools==1);cases++;
  reset();pool_fail=EBUSY;assert(lx_prepare()==EBUSY && bases==1 && pools==1);cases++;
 /* Standard after a quirk clears stale properties; variant is a copied value. */
 reset();assert(!lx_prepare());board.wifi_snoc.calibration_variant="changed";
 assert(strcmp(description.calibration_variant,"changed"));
 board.wifi_snoc.host_cap_policy=0;assert(!lx_prepare() && node.nproperties==2 && !properties[2].name);cases++;
 printf("LX WCN3990 description and synthetic node: %u scenarios PASS\n",cases);
}
'''
code = harness.replace('@EXPORT@', export).replace('@NODE@', node).replace('@PROPERTIES@', properties).replace('@PREPARE@', prepare)
with tempfile.TemporaryDirectory(prefix='lx-snoc-description-', dir='/tmp') as directory:
    work = Path(directory)
    (work / 'test.c').write_text(code)
    for mode in ('normal', 'sanitized'):
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O1', *flags,
                        '-I' + str(root), '-I' + str(root / 'drivers'), str(work / 'test.c'), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], check=True, env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
