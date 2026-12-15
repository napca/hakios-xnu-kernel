#!/usr/bin/env python3
"""Production USB DHCP/TX bodies: packet bounds and failed copies, host only."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('USB_SOURCE', root / 'drivers/board/usb.c')).read_text()
dhcp = source[source.index('static inline void\nput32'):source.index('/* one Ethernet frame')]
tx = source[source.index('static void\nud_tx_kick_locked'):source.index('static errno_t\nud_if_output(ifnet_t ifp, mbuf_t m)\n{')]
defines = '\n'.join(line for line in source.splitlines() if line.startswith('#define ') and not line.startswith(('#define rd(', '#define wr(')))
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#define ETHER_HDR_LEN 14
#define ETHER_MAX_LEN 1518
#define ETHER_CRC_LEN 4
typedef int errno_t;
typedef void *ifnet_t;
struct packet { uint8_t bytes[2048]; size_t length, room; bool bad_copy; unsigned freed; };
typedef struct packet *mbuf_t;
static struct packet reply, packet;
static uint8_t memory[65536], ud_phone_mac[6] = {2,1,2,3,4,5};
static struct {
 uintptr_t dma; ifnet_t ifp; bool tx_busy, configured, ncm;
 unsigned txq_count, txq_head, tx_dropped, tx_frames, dhcp_answers;
 uint16_t ntb_seq; mbuf_t txq[UD_TXQ]; bool xfer_active[8];
} ud;
static unsigned outputs, starts, copies, allocs;
static size_t reply_room = sizeof(reply.bytes), sent_length;
#define MBUF_DONTWAIT 0
#define MBUF_TYPE_DATA 0
#define MBUF_EXT 1
static int mbuf_gethdr(int a, int b, mbuf_t *m) {
 (void)a; (void)b; memset(&reply,0,sizeof(reply)); reply.room=reply_room; *m=&reply; allocs++; return 0;
}
static int mbuf_mclget(int a, int b, mbuf_t *m) { (void)a; (void)b; (void)m; return 0; }
static int mbuf_flags(mbuf_t m) { (void)m; return MBUF_EXT; }
static size_t mbuf_maxlen(mbuf_t m) { return m->room; }
static void *mbuf_data(mbuf_t m) { return m->bytes; }
static void mbuf_freem(mbuf_t m) { assert(!m->freed++); }
static void mbuf_setlen(mbuf_t m, size_t n) { assert(n<=m->room); m->length=n; }
static void mbuf_pkthdr_setlen(mbuf_t m, size_t n) { assert(n==m->length); }
static size_t mbuf_pkthdr_len(mbuf_t m) { return m->length; }
static int mbuf_copydata(mbuf_t m, size_t at, size_t n, void *out) {
 copies++; assert((uintptr_t)out >= (uintptr_t)memory && (uintptr_t)out+n <= (uintptr_t)memory+sizeof(memory));
 if(m->bad_copy) { memset(out,0xee,n/2); return 22; }
 assert(at+n<=sizeof(m->bytes)); memcpy(out,m->bytes+at,n); return 0;
}
static errno_t ud_if_output(ifnet_t ifp, mbuf_t m) { (void)ifp; outputs++; mbuf_freem(m); return 0; }
static int say(const char *fmt, ...) { (void)fmt; return 0; }
static void ud_start_trb(unsigned ep, unsigned trb, unsigned at, unsigned n, unsigned ctl) {
 (void)trb; (void)ctl; assert(ep==EP_TX && at==UD_TX && n<=UD_FRAME_MAX); starts++; sent_length=n; ud.xfer_active[ep]=true;
}
'''
tests = r'''
static void be16(unsigned at, unsigned v) { memory[UD_RX+at]=v>>8; memory[UD_RX+at+1]=v; }
static void reset(void) {
 memset(&ud,0,sizeof(ud)); memset(memory,0xa5,sizeof(memory)); memset(&packet,0,sizeof(packet));
 ud.dma=(uintptr_t)memory; outputs=starts=copies=allocs=0; reply_room=sizeof(reply.bytes);
}
static void request(void) {
 reset(); uint8_t *p=memory+UD_RX; memset(p,0,350);
 p[12]=8; p[14]=0x45; p[23]=17; be16(16,272); be16(34,68); be16(36,67); be16(38,252);
 p[42]=1; p[43]=1; p[44]=6;
 memcpy(p+42+236,"\x63\x82\x53\x63\x35\x01\x01\xff",8);
}
static void rejected(unsigned length) { assert(!ud_dhcp(UD_RX,length)); assert(!outputs && !allocs); }
int main(int argc, char **argv) {
 assert(argc==2); const char *s=argv[1]; request(); uint8_t *p=memory+UD_RX;
 if(!strcmp(s,"valid")) {
  assert(ud_dhcp(UD_RX,286) && outputs==1 && reply.bytes[284]==2);
  request(); p[284]=3; assert(ud_dhcp(UD_RX,300) && outputs==1 && reply.bytes[284]==5);
 } else if(!strcmp(s,"ip_options")) {
  memmove(p+38,p+34,252); memset(p+34,0,4); p[14]=0x46; be16(16,276);
  assert(ud_dhcp(UD_RX,290) && outputs==1);
 } else if(!strcmp(s,"dont_fragment")) {
  p[20]=0x40; assert(ud_dhcp(UD_RX,286) && outputs==1);
 } else if(!strcmp(s,"ihl")) { p[14]=0x44; rejected(286);
 } else if(!strcmp(s,"ip_short")) { be16(16,267); rejected(286);
 } else if(!strcmp(s,"ip_long")) { be16(16,273); rejected(286);
 } else if(!strcmp(s,"fragment_more")) { p[20]=0x20; rejected(286);
 } else if(!strcmp(s,"fragment_offset")) { p[21]=1; rejected(286);
 } else if(!strcmp(s,"udp_short")) { be16(38,247); rejected(286);
 } else if(!strcmp(s,"udp_long")) { be16(38,253); rejected(286);
 } else if(!strcmp(s,"udp_padding")) { be16(38,248); rejected(300);
 } else if(!strcmp(s,"ip_padding")) { be16(16,268); rejected(300);
 } else if(!strcmp(s,"bad_option")) { be16(16,274); be16(38,254); p[285]=50; p[286]=4; rejected(300);
 } else if(!strcmp(s,"no_end")) { p[285]=0; rejected(286);
 } else if(!strcmp(s,"small_reply")) { reply_room=341; assert(ud_dhcp(UD_RX,286) && !outputs && allocs==1 && reply.freed==1);
 } else if(!strcmp(s,"tx_copy") || !strcmp(s,"tx_sizes") || !strcmp(s,"tx_large") || !strcmp(s,"tx_valid") || !strcmp(s,"tx_max")) {
  for(unsigned ncm=0;ncm<2;ncm++) {
   reset(); ud.ncm=ncm; ud.configured=true; ud.txq[0]=&packet; ud.txq_count=1; packet.length=60;
   if(!strcmp(s,"tx_copy")) packet.bad_copy=true;
   if(!strcmp(s,"tx_sizes")) packet.length=13;
   if(!strcmp(s,"tx_large")) packet.length=1515;
   if(!strcmp(s,"tx_max")) packet.length=1514;
   ud_tx_kick_locked(); assert(packet.freed==1 && ud.txq_count==0);
   if(!strcmp(s,"tx_valid") || !strcmp(s,"tx_max")) {
    assert(starts==1 && ud.tx_busy && ud.tx_frames==1 && !ud.tx_dropped && copies==1);
    assert(sent_length==packet.length+(ncm?NCM_TX_DGRAM_AT:0));
    assert(!memcmp(memory+UD_TX+(ncm?NCM_TX_DGRAM_AT:0),packet.bytes,packet.length));
   } else assert(!starts && !ud.tx_busy && !ud.tx_frames && ud.tx_dropped==1);
  }
 } else return 2;
 printf("USB packet %s PASS\n",s);
}
'''
scenarios = ('valid', 'ip_options', 'dont_fragment', 'ihl', 'ip_short', 'ip_long', 'fragment_more', 'fragment_offset',
             'udp_short', 'udp_long', 'udp_padding', 'ip_padding', 'bad_option', 'no_end',
             'small_reply', 'tx_copy', 'tx_sizes', 'tx_large', 'tx_valid', 'tx_max')
with tempfile.TemporaryDirectory(prefix='usb-packet-', dir='/tmp') as directory:
    work = Path(directory)
    code = work / 'test.c'
    code.write_text(defines + '\n' + harness + dhcp + tx + tests)
    for mode in os.environ.get('TEST_MODES', 'normal sanitized').split():
        flags = [] if mode == 'normal' else ['-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-fno-sanitize-recover=all']
        binary = work / mode
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-O1', *flags, str(code), '-o', str(binary)], check=True)
        selected = os.environ.get('PACKET_SCENARIOS', '').split() or scenarios
        for scenario in selected:
            subprocess.run([str(binary), scenario], check=True)
        print(f'USB packet: {len(selected)} scenarios PASS ({mode})', flush=True)
