#!/usr/bin/env python3
"""Run production OpenDuet allocation + loader window selection on POCO DTBs.

Read-only source/boot-image/live-Android-DTB audit, not XNU-run placement proof.
Uses source extraction because OpenDuet's other code is AArch64 firmware.
"""
import hashlib
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
workspace = root.parent
sys.path.insert(0, str(root / 'boot/opencore'))
from Library.OcBootImageLib import stock_dtbs  # noqa: E402

boot = Path(os.environ.get('ADSP_BOOT_IMAGE', str(workspace /
    'local/inputs/boot.img')))
blob = stock_dtbs(boot.read_bytes())
assert hashlib.sha256(blob).hexdigest() == os.environ['ADSP_DTBS_SHA256']
duet_source = Path(os.environ.get('ADSP_DUET_SOURCE', str(root / 'boot/opencore/Platform/OpenDuet'))).resolve()
source = (duet_source / 'OpenDuet.c').read_text()

def section(start, end):
    # Firmware trees use both one-line and newline-separated return types.
    # Match whitespace only; keep the actual function bodies unmodified.
    def position(marker):
        pattern = r'\s+'.join(re.escape(part) for part in marker.split())
        match = re.search(pattern, source)
        assert match, f'missing production source marker: {marker!r}'
        return match.start()
    return source[position(start):position(end)]

harness = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "Efi.h"
#define PAGE 4096ULL
static void fail(const char *s, uint64_t n) { fprintf(stderr,"%s %llu\n",s,(unsigned long long)n); abort(); }
'''
harness += section('struct duet_config {', 'extern struct duet_config duet_config;')
harness += '\nstatic struct duet_config duet_config = {.payload_base=0xf0000000ULL, .payload_max=0x04000000ULL};\n'
# Keep the firmware's short-circuit comparisons: memcmp is NOT equivalent for
# short property strings at the very end of a DTB's string table.
harness += section('static int\nbytes_same', '/* --- the UART')
harness += section('#define FDT_BEGIN_NODE', 'static int\nin_fb')
harness += section('#define MAX_DESCRIPTORS', 'static efi_status\nbs_allocate_pool')
harness += r'''
/* Compile the actual loader selection against OpenDuet's actual map services.
 * Only console output and the unrelated payload/GOP definitions are shimmed. */
#define EFI_ERROR(s) (((s) >> 63) != 0)
static efi_status loader_get_map(uint64_t *n,void *out,uint64_t *key,uint64_t *stride,uint32_t *version)
{ return bs_get_memory_map(n,out,key,stride,version); }
static struct {
 efi_status (*get_memory_map)(uint64_t *,void *,uint64_t *,uint64_t *,uint32_t *);
 efi_status (*allocate_pages)(int,int,uint64_t,uint64_t *);
 efi_status (*free_pages)(uint64_t,uint64_t);
} services = { loader_get_map, bs_allocate_pages, bs_free_pages }, *BS=&services;
struct payload_info { uint64_t forced_base; };
static void print(const char *s, ...) { (void)s; }
static void format_into(char *out, size_t n, const char *s, ...) { (void)out; (void)n; (void)s; }
/* The loader and OpenDuet use different names for the same UEFI ABI field. */
#define phys_start physical_start
'''
harness += (root / 'arch/arm64/boot/src/conventions.h').read_text()
harness += (root / 'arch/arm64/boot/src/window.c').read_text()
harness += '\n#undef phys_start\n'
harness += r'''
#define ADSP_LO 0x8c500000ULL
#define ADSP_HI 0x8e300000ULL
#define RMTFS_LO 0xf6301000ULL
#define RMTFS_HI 0xf6501000ULL
static const uint64_t wifi_ranges[][2] = {
 {0x8c500000ULL,0x8e300000ULL}, /* ADSP 30 MiB */
 {0x8e300000ULL,0x8e400000ULL}, /* WLAN MSA 1 MiB */
 {0x8e400000ULL,0x95c00000ULL}, /* MPSS 120 MiB */
 {0x96900000ULL,0x96b00000ULL}, /* MBA 2 MiB */
 {0xf6301000ULL,0xf6501000ULL}, /* RMTFS 2 MiB */
};
static int overlaps(uint64_t lo, uint64_t hi) {
 for(unsigned i=0;i<sizeof(wifi_ranges)/sizeof(wifi_ranges[0]);i++)
  if(lo<wifi_ranges[i][1] && hi>wifi_ranges[i][0]) return 1;
 return 0;
}
int main(int argc, char **argv) {
 assert(argc==2 || argc==3); FILE *f=fopen(argv[1],"rb"); assert(f);
 /* A valid short property name need not have 15 readable bytes after it. */
 char *short_name=malloc(2); assert(short_name); memcpy(short_name,"x",2);
 assert(!bytes_same(short_name,"#address-cells",15));
 assert(!starts(short_name,"reserved-memory")); free(short_name);
 assert(!fseek(f,0,SEEK_END)); long size=ftell(f); assert(size>40); rewind(f);
 uint8_t *dtb=malloc((size_t)size); assert(dtb && fread(dtb,1,(size_t)size,f)==(size_t)size); fclose(f);
 read_tree(dtb); assert(reserved_count);
 /* Stock boot DTBs have no RAM reg until ABL populates it. Use an explicit
  * modeled span containing the ADSP region; do not call this a live RAM map. */
 if(!ram_count) { add_range(ram,&ram_count,0x80000000ULL,0x180000000ULL); puts("ABL RAM reg absent: modeled 0x80000000..0x200000000 span"); }
 else puts("Captured live Android ABL-populated RAM entries (not XNU run placement)");
 for(unsigned r=0;r<sizeof(wifi_ranges)/sizeof(wifi_ranges[0]);r++) {
  int covered=0;
  for(unsigned i=0;i<reserved_count;i++)
   covered |= reserved[i].base<=wifi_ranges[r][0] && reserved[i].end>=wifi_ranges[r][1];
  assert(covered);
 }
 for(unsigned i=0;i<ram_count;i++) { usable[usable_count].base=(ram[i].base+PAGE-1)&~(PAGE-1); usable[usable_count++].end=ram[i].end&~(PAGE-1); }
 for(unsigned i=0;i<reserved_count;i++) subtract(reserved[i].base,reserved[i].end);
 for(unsigned i=0;i<usable_count;i++) assert(!overlaps(usable[i].base,usable[i].end));
 assert(beryllium && !incomplete_ranges);
 /* Exercise a modeled physical mapping around the host tree, then discard it. */
 unsigned saved=usable_count;
 uintptr_t page=(uintptr_t)dtb & ~(PAGE-1);
 assert(saved+1 < MAX_RANGES*2);
 usable[usable_count++]=(struct range){page-4*PAGE,page+((be32(dtb+4)+2*PAGE-1)&~(PAGE-1))};
 assert(map_build(dtb,(uint8_t *)(page-3*PAGE+1),PAGE));
 assert(!map_take(page-2*PAGE,1,EfiLoaderData) && !map_take(page,1,EfiLoaderData));
 map_count=0;
 assert(!map_build(dtb,(uint8_t *)(page-1),2));
 map_count=0;
 assert(!map_build(dtb,(uint8_t *)ADSP_LO,PAGE));
 assert(!resident_claim(UINT64_MAX-1,4,EfiBootServicesData));
 map_count=0;
 usable_count=saved;
 /* Missing resident addresses fail admission but leave the production RAM
  * descriptors available for the standalone allocator probes below. */
 assert(!map_build(dtb,(uint8_t *)(uintptr_t)0x100000,0x1000));
 if(argc==3) {
  /* Exercise resident exclusions without pretending these modeled addresses
   * were observed in a live XNU boot. Match the retained decompressed image's
   * approximate footprint, then use production allocation for loader/pool. */
  const uint64_t image_pages=(0x3000000+PAGE-1)/PAGE;
  uint64_t resident=0;
  for(unsigned i=0;i<map_count;i++) {
   if(map[i].type==EfiConventionalMemory && map[i].pages>=image_pages) { resident=map[i].physical_start; break; }
  }
  assert(resident && !overlaps(resident,resident+image_pages*PAGE));
  assert(map_take(resident,image_pages,EfiBootServicesCode));
  uint64_t loader=0,pool=0;
  assert(bs_allocate_pages(AllocateAnyPages,EfiLoaderCode,256,&loader)==EFI_SUCCESS);
  assert(bs_allocate_pages(AllocateAnyPages,EfiBootServicesData,16,&pool)==EFI_SUCCESS);
  assert(!overlaps(loader,loader+256*PAGE) && !overlaps(pool,pool+16*PAGE));
  puts("Modeled resident image/loader/pool allocations marked before window selection");
 }
 efi_memory_descriptor original[MAX_DESCRIPTORS];
 unsigned original_count=map_count;
 memcpy(original,map,sizeof(map));
 struct payload_info pi={0};
 assert(choose_window(&pi));
 assert(win_size && !overlaps(win_base,win_base+win_size));
 assert(low_dma && !overlaps(low_dma,low_dma+LOW_DMA_SIZE));
 assert(!(win_base < PAYLOAD_BASE+PAYLOAD_MAX_SIZE && win_base+win_size > PAYLOAD_BASE));
 assert(!(low_dma < PAYLOAD_BASE+PAYLOAD_MAX_SIZE && low_dma+LOW_DMA_SIZE > PAYLOAD_BASE));
 assert(low_dma+LOW_DMA_SIZE<=0x100000000ULL);
 unsigned after_claim=map_count;
 assert(choose_window(&pi) && map_count==after_claim); /* cached selection */
 printf("Loader production window=%#llx size=%#llx low-DMA=%#llx; ADSP/payload excluded\n",
  (unsigned long long)win_base,(unsigned long long)win_size,(unsigned long long)low_dma);
 /* A forced base must not bypass the allocator's carveout exclusion. */
 memcpy(map,original,sizeof(map)); map_count=original_count; win_base=win_size=low_dma=0;
 pi.forced_base=ADSP_LO & ~(BASE_ALIGN-1);
 assert(!choose_window(&pi) && !win_size && !low_dma);
 memcpy(map,original,sizeof(map)); map_count=original_count; win_base=win_size=low_dma=0;
 pi.forced_base=RMTFS_LO & ~(BASE_ALIGN-1);
 assert(!choose_window(&pi) && !win_size && !low_dma);
 memcpy(map,original,sizeof(map)); map_count=original_count;
 uint64_t at=ADSP_LO;
 assert(bs_allocate_pages(AllocateAddress,EfiLoaderData,(ADSP_HI-ADSP_LO)/PAGE,&at)==EFI_NOT_FOUND);
 /* Neither the first nor the very last page may be claimed independently. */
 at=ADSP_LO; assert(bs_allocate_pages(AllocateAddress,EfiLoaderData,1,&at)==EFI_NOT_FOUND);
 at=ADSP_HI-PAGE; assert(bs_allocate_pages(AllocateAddress,EfiLoaderData,1,&at)==EFI_NOT_FOUND);
 at=RMTFS_LO;
 assert(bs_allocate_pages(AllocateAddress,EfiLoaderData,(RMTFS_HI-RMTFS_LO)/PAGE,&at)==EFI_NOT_FOUND);
 at=RMTFS_LO; assert(bs_allocate_pages(AllocateAddress,EfiLoaderData,1,&at)==EFI_NOT_FOUND);
 at=RMTFS_HI-PAGE; assert(bs_allocate_pages(AllocateAddress,EfiLoaderData,1,&at)==EFI_NOT_FOUND);
 at=0xffffffffULL;
 assert(bs_allocate_pages(AllocateMaxAddress,EfiLoaderData,0x8000000/PAGE,&at)==EFI_SUCCESS);
 assert(!overlaps(at,at+0x8000000));
 printf("DTB: RAM=%u reservations=%u, ADSP/WLAN-MSA/MPSS/MBA/RMTFS excluded; standalone 32-bit allocation probe=%#llx\n",ram_count,reserved_count,(unsigned long long)at);
 /* Stress every subsequent pool/page allocation, not only the first one. */
 for(unsigned i=0;i<64;i++) { at=0; if(bs_allocate_pages(AllocateAnyPages,EfiBootServicesData,16,&at)!=EFI_SUCCESS) break; assert(!overlaps(at,at+16*PAGE)); }
 free(dtb); return 0;
}
'''

with tempfile.TemporaryDirectory(prefix='adsp-memory-', dir='/tmp') as tmp:
    tmp = Path(tmp)
    c = tmp / 'audit.c'
    c.write_text(harness)
    trees = []
    at = 0
    while at < len(blob):
        assert blob[at:at + 4] == b'\xd0\x0d\xfe\xed'
        size = struct.unpack_from('>I', blob, at + 4)[0]
        assert size >= 40 and at + size <= len(blob)
        tree = tmp / f'{len(trees)}.dtb'
        tree.write_bytes(blob[at:at + size])
        trees.append(tree)
        at += size
    live = os.environ.get('ADSP_LIVE_DTB')
    if live:
        tree = Path(live).resolve()
        assert tree.read_bytes()[:4] == b'\xd0\x0d\xfe\xed'
        trees.append(tree)
        print('Live Android DTB SHA256:', hashlib.sha256(tree.read_bytes()).hexdigest(), flush=True)
    for mode, flags in [('normal', []), ('sanitized', ['-fsanitize=address,undefined',
            '-fno-sanitize-recover=all', '-fno-omit-frame-pointer'])]:
        exe = tmp / mode
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra',
            '-Wno-unused-function', '-Wno-unused-variable', '-O1', *flags, '-I' + str(duet_source),
            str(c), '-o', str(exe)], check=True)
        for tree in trees:
            subprocess.run([str(exe), str(tree)], check=True)
            subprocess.run([str(exe), str(tree), 'resident'], check=True)
        print(f'OpenDuet/loader production memory audit: {len(trees)} DTBs x 2 resident models passed ({mode})', flush=True)
print('DTB bundle SHA256:', hashlib.sha256(blob).hexdigest())
print('OpenDuet source directory:', duet_source)
print('OpenDuet.c SHA256:', hashlib.sha256(source.encode()).hexdigest())
print('LIMITATION: source/DTB audit only; captured Android live DTB is not an XNU-run placement capture; resident placement remains unqualified.')
