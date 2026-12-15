#define HAKIOS_OOPS_DEVICE_CONFIGURED 1
/* Exercise the production dedicated terminal logger with mock firmware I/O. */
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "../arch/arm64/boot/efi.h"
#ifndef TEST_DISABLED
#define HAKIOS_LOADER_OOPS_FINAL 1
#endif
static struct { const char *name; } platform = {"beryllium"}, *PLAT = &platform;
static int str_eq(const char *a, const char *b) { return strcmp(a,b)==0; }
static int owns_list = 1;
static int hc_known = 1;
#define HC_UTRLDBR 0x58
static uint32_t doorbell;
static uint32_t hc_rd(uint32_t off) { assert(off==HC_UTRLDBR); return doorbell; }
static int hc_list_is_uefis(void) { return owns_list; }
static void print(const char *format, ...) { (void)format; }
static uint64_t ufs_fnv(uint64_t h, const uint8_t *p, uint64_t n) {
 while(n--) { h=(h^*p++)*0x100000001b3ULL; }
 return h;
}
static char input[2*1024*1024];
static const char *staged_data = input;
static uint64_t staged_len;
static uint8_t block_buffer[4*1024*1024];
static uint32_t ufs_crc32(const uint8_t *p,uint64_t n) {
 uint32_t c=~0u;
 while(n--) { c^=*p++;for(unsigned i=0;i<8;i++) c=(c>>1)^(0xedb88320u & (0u-(c&1))); }
 return ~c;
}
static efi_boot_services services, *BS=&services;
#include "../arch/arm64/boot/src/oops_final.c"
static uint8_t disk[2*1024*1024];
static unsigned writes, reads, flushes, step, fail_step;
static int corrupt, raw_disk;
static int fail(void) { return ++step == fail_step; }
static efi_status wr(efi_block_io *b,uint32_t id,uint64_t lba,uint64_t n,void *p) {
 (void)b;assert(id==1);writes++;
 assert(lba==1536+(raw_disk?4096:0) && n<=sizeof(disk) && n%4096==0);
 if(fail()) return EFI_ERROR_BIT|7;
 memcpy(disk,p,n);return 0;
}
static efi_status rd(efi_block_io *b,uint32_t id,uint64_t lba,uint64_t n,void *p) {
 (void)b;assert(id==1);reads++;
 assert(lba==1536+(raw_disk?4096:0) && n<=sizeof(disk) && n%4096==0);
 if(fail()) return EFI_ERROR_BIT|7;
 memcpy(p,disk,n);if(corrupt)((uint8_t*)p)[80]^=1;return 0;
}
static efi_status fl(efi_block_io *b) { (void)b;flushes++;return fail()?EFI_ERROR_BIT|7:0; }
static efi_block_media media;
static efi_block_io bio;
static efi_partition_info info;
static uint8_t gpt_header[4096],gpt_table[4096];
static unsigned gpt_reads, freed;
static efi_handle handle;
static efi_status locate(int type,const efi_guid *g,void *key,uint64_t *n,efi_handle **h) {
 (void)g;(void)key;assert(type==ByProtocol);*n=1;*h=&handle;return 0;
}
static efi_status protocol(efi_handle h,const efi_guid *g,void **p) {
 (void)h;(void)g;*p=&bio;return 0;
}
static efi_status free_handles(void *h) { assert(h==&handle);freed++;return 0; }
static efi_status gpt_read(efi_block_io *b,uint32_t id,uint64_t lba,uint64_t n,void *p) {
 (void)b;assert(id==1 && n==4096 && (lba==1 || lba==2));gpt_reads++;
 memcpy(p,lba==1?gpt_header:gpt_table,4096);return 0;
}
static void make_gpt(void) {
 memset(gpt_header,0,sizeof(gpt_header));memset(gpt_table,0,sizeof(gpt_table));
 memcpy(gpt_header,"EFI PART",8);
 uint32_t size=92,count=32,entry_size=128;
 uint64_t here=1,table=2;
 efi_guid disk_guid={0};
 memcpy(gpt_header+12,&size,4);memcpy(gpt_header+24,&here,8);
 memcpy(gpt_header+56,&disk_guid,16);memcpy(gpt_header+72,&table,8);
 memcpy(gpt_header+80,&count,4);memcpy(gpt_header+84,&entry_size,4);
 memcpy(gpt_table,&info.type_guid,16);memcpy(gpt_table+16,&info.unique_guid,16);
 memcpy(gpt_table+32,&info.start_lba,8);memcpy(gpt_table+40,&info.end_lba,8);
 memcpy(gpt_table+56,info.name,72);
 uint32_t crc=ufs_crc32(gpt_table,4096);memcpy(gpt_header+88,&crc,4);
 crc=ufs_crc32(gpt_header,92);memcpy(gpt_header+16,&crc,4);
}
static void reset(void) {
 memset(disk,0xa5,sizeof(disk));memset(input,'x',sizeof(input));
 writes=reads=flushes=step=fail_step=0;corrupt=raw_disk=0;owns_list=1;
 hc_known=1;doorbell=0;platform.name="beryllium";oops_final_requested=1;oops_final_candidates=0;oops_final_bio=NULL;
 oops_final_token=0x12345678;staged_len=10000;
 media=(efi_block_media){.media_id=1,.present=1,.logical=1,.block_size=4096,.io_align=4096,.last_block=4095};
 bio=(efi_block_io){.media=&media,.write_blocks=wr,.read_blocks=rd,.flush_blocks=fl};
 info=(efi_partition_info){.type=2,.start_lba=4096,.end_lba=8191,
 .type_guid={0xc549751f,0x0a51,0x4334,{0xa8,0x5e,0x7d,0x3f,0x4f,0xdb,0x31,0x27}},
 .unique_guid={0},
 .name={'o','o','p','s',0}};
 gpt_reads=freed=0;
 services=(efi_boot_services){.locate_handle_buffer=locate,.handle_protocol=protocol,.free_pool=free_handles};
}
static void offer(void) { oops_final_offer(&info,&bio,0,raw_disk); }
static void save(void) { oops_final_save(2,42); }
static void refused(void) { offer();save();assert(!writes && !reads && !flushes); }
int main(void) {
#ifdef TEST_DISABLED
 reset();assert(PLAT==&platform && BS==&services);oops_final_prepare();assert(!gpt_reads && !freed);
 refused();puts("terminal logger compile-time disabled PASS");
#else
 for(int raw=0;raw<2;raw++) {
  reset();raw_disk=raw;media.logical=!raw;media.last_block=raw?30040000:4095;
  offer();save();assert(writes==3 && flushes==3 && reads==1 && !memcmp(disk,"HFIN0001",8));
  uint64_t w[7];memcpy(w,disk+8,sizeof(w));
  assert(w[0]==staged_len && w[1]==ufs_fnv(0xcbf29ce484222325ULL,(uint8_t*)input,staged_len));
  assert(w[2]==0x12345678 && w[3]==2 && w[4]==42 && !w[5] && !w[6]);
  assert(!memcmp(disk+64,input,staged_len));
 }
 // Every identity/geometry/policy mismatch must issue zero writes, not guess.
 for(unsigned test=0;test<20;test++) {
  reset();switch(test) {
  case 0:oops_final_requested=0;break;
  case 1:platform.name="dipper";break;
  case 2:info.name[0]='l';break;
  case 3:info.type=1;break;
  case 4:info.type_guid.a++;break;
  case 5:info.unique_guid.a++;break;
  case 6:info.start_lba++;break;
  case 7:info.end_lba++;break;
  case 8:info.attributes=1;break;
  case 9:media.present=0;break;
  case 10:media.read_only=1;break;
  case 11:media.block_size=512;break;
  case 12:media.last_block--;break;
  case 13:media.io_align=16384;break;
  case 14:media.logical=0;break;
  case 15:owns_list=0;break;
  case 16:bio.read_blocks=NULL;break;
  case 17:bio.write_blocks=NULL;break;
  case 18:bio.flush_blocks=NULL;break;
  case 19:staged_len=0;break;
  }refused();
 }
 reset();oops_final_offer(&info,&bio,1,0);save();assert(!writes);
 reset();hc_known=0;refused();
 reset();doorbell=1;refused();
 reset();offer();offer();save();assert(!writes); // ambiguous duplicate
 reset();staged_len=OOPS_FINAL_ROOM-64;offer();save();assert(writes==3 && reads==1);
 reset();staged_len=OOPS_FINAL_ROOM-63;refused();
 reset();raw_disk=1;media.logical=0;media.last_block=8190;refused();
 // At each failed write/flush/read, stop immediately; never publish valid
 // magic before both payload writes/flushes succeeded. No retries.
 for(unsigned i=1;i<=7;i++) {
  reset();fail_step=i;offer();save();assert(step==i);
  if(i>=2 && i<=5) assert(memcmp(disk,"HFIN0001",8));
 }
 reset();corrupt=1;offer();save();assert(step==7 && reads==1);
 // Real pre-entry GPT discovery with CRCs and exact disk/partition identity.
 for(unsigned test=0;test<8;test++) {
  reset();media.logical=0;media.last_block=30038015;bio.read_blocks=gpt_read;make_gpt();
  switch(test) {
   case 1:gpt_header[16]^=1;break; // header CRC
   case 2:gpt_table[88]^=1;break; // table CRC
   case 3:media.last_block--;break;
   case 4:gpt_header[56]^=1;break; // disk GUID
   case 5:owns_list=0;break;
   case 6:hc_known=0;break;
   case 7:doorbell=1;break;
  }
   oops_final_prepare();
   assert((oops_final_bio==&bio)==(test==0));assert(!writes);
   static const unsigned expected_reads[]={2,1,2,0,1,0,0,0};
   assert(gpt_reads==expected_reads[test] && freed==(test<5));
 }
 puts("terminal logger identity/bounds/commit/failure tests PASS");
#endif
 return 0;
}
