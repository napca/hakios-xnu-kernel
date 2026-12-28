/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 yanei
 * TAS2557 firmware probe and bounded hard-muted power check. Independently written from the TI
 * firmware format and Qualcomm register interfaces, without vendor code.
 * Unmute is restricted to the bounded tone or clip check; no calibration or routing here.
 */
#include "mi8_tas2557.h"
#include "mi8_audio_ring.h"
#ifdef MI8_TAS_HOST_TEST
#include <string.h>
#include <stdio.h>
#else
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/debug.h>
#include <kdp/kdp_callout.h>
#include <pexpert/pexpert.h>
#include <mach/mach_types.h>
#include <mach/thread_act.h>
#include <vm/vm_kern.h>
#endif

struct cursor { const uint8_t *data; size_t size, at; bool bad; };
static const uint8_t *
take(struct cursor *c, size_t n)
{
	if (c->bad || n > c->size-c->at) { c->bad=true; return NULL; }
	const uint8_t *p=c->data+c->at; c->at+=n; return p;
}
static uint32_t
number(struct cursor *c, unsigned n)
{
	const uint8_t *p=take(c,n); uint32_t v=0;
	if (p) for (unsigned i=0;i<n;i++) v=(v<<8)|p[i];
	return v;
}
static bool
named(struct cursor *c)
{
	if (!take(c,64)) return false;
	while (!c->bad) if (!number(c,1)) return !c->bad;
	return false;
}
static bool
commands(const struct mi8_tas_block *b, mi8_tas_visit visit, void *ctx)
{
	for (uint32_t i=0;i<b->words;) {
		uint32_t at=i++; const uint8_t *p=b->commands+4*at, *values=p+3;
		unsigned n=1, wait=0; uint8_t book=p[0],page=p[1],reg=p[2];
		if (reg==0x81) { wait=((unsigned)book<<8)|page; n=0; }
		else if (reg==0x85) {
			n=((unsigned)book<<8)|page;
			if (!n || n>128 || (size_t)(b->words-i)*4<3+n) return false;
			p=b->commands+4*i; book=p[0]; page=p[1]; reg=p[2]; values=p+3;
			i+=(3+n+3)/4;
			if (i>b->words || reg+n>128) return false;
		} else if (reg>127) return false;
		if (visit && !visit(ctx,b,b->offset+12+4*at,book,page,reg,values,n,wait)) return false;
	}
	return true;
}
static bool
block(struct cursor *c, struct mi8_tas_block *b, uint32_t types, mi8_tas_visit v, void *ctx)
{
	memset(b,0,sizeof(*b)); b->offset=(uint32_t)c->at; b->type=number(c,4);
	b->p_present=(uint8_t)number(c,1); b->p_crc=(uint8_t)number(c,1);
	b->y_present=(uint8_t)number(c,1); b->y_crc=(uint8_t)number(c,1); b->words=number(c,4);
	if (c->bad || b->type>=32 || !(types & (1u<<b->type)) || b->p_present>1 || b->y_present>1 ||
	    !b->words || b->words>(c->size-c->at)/4) return false;
	b->commands=take(c,(size_t)b->words*4);
	return b->commands && commands(b,v,ctx);
}
bool
mi8_tas2557_parse(const uint8_t *raw, size_t size, struct mi8_tas_firmware *out,
    mi8_tas_visit visit, void *ctx)
{
	struct cursor c={raw,size,0,false}; struct mi8_tas_block plls[16], b;
	unsigned np,ng,nc; struct mi8_tas_firmware f={0};
	if (!raw || !out || size!=42730 || memcmp(raw,"5552",4)) return false;
	c.at=4;
	if (number(&c,4)!=size || number(&c,4)!=0x08fb9f42 || number(&c,4)!=0x68700 ||
	    number(&c,4)!=0x1010000 || number(&c,4)!=0x400) return false;
	(void)number(&c,4);
	if (!named(&c) || number(&c,4)!=0 || number(&c,4)!=2) return false;
	np=number(&c,2); if (!np || np>16) return false;
	for (unsigned i=0;i<np;i++) if (!named(&c) || !block(&c,&plls[i],1,visit,ctx)) return false;
	ng=number(&c,2); if (!ng || ng>16) return false;
	for (unsigned i=0;i<ng;i++) {
		if (!named(&c)) return false;
		(void)number(&c,1); (void)number(&c,2);
		if (!named(&c)) return false;
		unsigned n=number(&c,2); if (!n || n>16 || (!i && n!=1)) return false;
		for (unsigned j=0;j<n;j++) {
			if (!block(&c,&b,1u<<1,visit,ctx)) return false;
			if (!i) f.program=b;
		}
	}
	nc=number(&c,2); if (!nc || nc>64) return false;
	for (unsigned i=0;i<nc;i++) {
		if (!named(&c) || number(&c,2)!=1) return false;
		unsigned program=number(&c,1),pll=number(&c,1); uint32_t rate=number(&c,4);
		unsigned source=number(&c,1); uint32_t input=number(&c,4);
		if (program>=ng || pll>=np || !rate || !input || source>3) return false;
		if (!i) { if (program || pll || rate!=48000 || input!=1536000) return false; f.pll=plls[pll]; }
		if (!named(&c)) return false;
		unsigned n=number(&c,2),seen=0; if (!n || n>16) return false;
		for (unsigned j=0;j<n;j++) {
			if (!block(&c,&b,(1u<<3)|(1u<<4),visit,ctx) || (seen&(1u<<b.type))) return false;
			seen|=1u<<b.type;
			if (!i) { if (b.type==4) f.pre=b; else f.coeff=b; }
		}
	}
	/* This image has no calibration payload. Reject unsupported tails. */
	if (c.bad || c.at!=size || !f.program.commands || !f.pll.commands || !f.pre.commands || !f.coeff.commands) return false;
	*out=f; return true;
}

#define GCC 0x00100000u
#define SE 0x00894000u
#define PIN(n) (0x03500000u+0x1000u*(n))
#define VOTE (GCC+0x5200c)
#define VOTES ((1u<<6)|(1u<<7)|(1u<<15))
#define RCG (GCC+0x17624)
#define ERRORS ((1u<<1)|(1u<<2)|(1u<<3)|(0x3fu<<9))
/* gcc-sdm845.c: wrap0 M/S AHB and SE5 voted clocks, XO source 0/div1.
 * clk-rcg2.c: DFS +0x14, performance CFG +0x1c +4*level.
 * There is no QUP GDSC in the SDM845 GCC domain table or its I2C DT node.
 * No guessed power-domain register or RPMh request is used.
 */
static const uint32_t halts[]={GCC+0x17004,GCC+0x17008,GCC+0x17620};
static const uint16_t saved_regs[]={0x24,0x28,0x48,0x7c,0x254,0x258,0x260,0x264,
    0x26c,0x270,0x278,0x284,0x288,0x614,0x80c,0x810,0x814,0xe18,0xe1c,0xe30};
#define NSAVE (sizeof(saved_regs)/sizeof(saved_regs[0]))
struct tas {
	const struct mi8_tas_io *io; struct mi8_tas_result *r; uint64_t end;
	uint32_t votes,rcg_cfg,rcg_cmd,regs[NSAVE],pins[2],depth;
	unsigned book,page,word; bool clocks,se,pins_set,reset,rcg_changed,active;
	bool bb; uint32_t bb_io[2];
	bool guarded, firmware, selecting, tone, unmute_window; uint8_t default_fmt; unsigned lines;
};
static uint32_t rd(struct tas *t,uint32_t a) { return t->io->read(t->io->ctx,a); }
static void wr(struct tas *t,uint32_t a,uint32_t v) { t->io->write(t->io->ctx,a,v); }
static uint64_t now(struct tas *t) { return t->io->now(t->io->ctx); }
static bool fail(struct tas *t,const char *s) { if (!t->r->error) t->r->error=s; return false; }
#define LOG(t,...) do { if ((t)->io->log && (!(t)->guarded || (t)->lines++<((t)->tone?28u:18u))) (t)->io->log((t)->io->ctx,__VA_ARGS__); } while(0)
static bool pause_us(struct tas *t,unsigned us) {
	uint64_t n=now(t); if (n>=t->end || us>t->end-n) return fail(t,"deadline");
	t->io->delay(t->io->ctx,us); return true;
}
static bool poll(struct tas *t,uint32_t a,uint32_t mask,uint32_t value,unsigned count) {
	for (unsigned i=0;i<count;i++) { if ((rd(t,a)&mask)==value) return true; if (!pause_us(t,10)) break; }
	return false;
}
/* The boot firmware leaves SE5 with its FIFO interface off (GSI DMA only, as for the touch engine's
 * SE14), so the bus is driven by hand on its two pins: GPIO85 = SE L0 = SDA, GPIO86 = SE L1 = SCL,
 * the convention mi8_fts.c's bit-bang on SE14 (33 = L0 = SDA, 34 = L1 = SCL) runs on. Open drain:
 * low = output enabled with the latch at 0, high = input, the board's pull-ups. SE5 and its clocks
 * are not touched. */
#define BB_SDA 85
#define BB_SCL 86
#define BB_HALF_US 3
#define BB_RELEASED 0x000       /* gpio, input, no pull, 2 mA */
#define BB_LOW 0x200            /* gpio, output (latch 0 set before) */
static void bb_line(struct tas *t,unsigned pin,bool high) { wr(t,PIN(pin),high?BB_RELEASED:BB_LOW); }
static bool bb_level(struct tas *t,unsigned pin) { return rd(t,PIN(pin)+4)&1; }
static bool bb_scl_high(struct tas *t) {
	bb_line(t,BB_SCL,true);
	for (unsigned i=0;i<1000;i++) { if (bb_level(t,BB_SCL)) return pause_us(t,BB_HALF_US); if (!pause_us(t,1)) return false; }
	t->r->timeouts++;return fail(t,"SCL held low");
}
static bool bb_start(struct tas *t) {
	bb_line(t,BB_SDA,true);
	if (!pause_us(t,BB_HALF_US) || !bb_scl_high(t)) return false;
	if (!bb_level(t,BB_SDA)) { t->r->arbitration++;return fail(t,"SDA held low at start"); }
	bb_line(t,BB_SDA,false);if (!pause_us(t,BB_HALF_US)) return false;
	bb_line(t,BB_SCL,false);return pause_us(t,BB_HALF_US);
}
static bool bb_stop(struct tas *t) {
	bb_line(t,BB_SDA,false);
	if (!pause_us(t,BB_HALF_US) || !bb_scl_high(t)) return false;
	bb_line(t,BB_SDA,true);t->active=false;return pause_us(t,BB_HALF_US);
}
static bool bb_bit(struct tas *t,bool out,bool *in) {
	bb_line(t,BB_SDA,out);
	if (!pause_us(t,BB_HALF_US) || !bb_scl_high(t)) return false;
	if (in) *in=bb_level(t,BB_SDA);
	else if (out && !bb_level(t,BB_SDA)) { t->r->arbitration++;return fail(t,"arbitration"); }
	bb_line(t,BB_SCL,false);return true;
}
static bool bb_byte(struct tas *t,uint8_t out,uint8_t *in,bool ack) {
	uint8_t v=0;bool b=false,a=true;
	for (int i=7;i>=0;i--) { if (!bb_bit(t,in?true:((out>>i)&1),in?&b:NULL)) return false; v=(uint8_t)(v<<1|(in&&b)); }
	if (in) { *in=v;return bb_bit(t,!ack,NULL); }
	if (!bb_bit(t,true,&a)) return false;
	if (a) { t->r->nacks++;return fail(t,"NACK"); }
	return true;
}
static bool
bb_transfer(struct tas *t,bool receive,uint8_t *bytes,unsigned n,bool stretch)
{
	bool ok;
	t->r->transfers++;t->active=true;
	uint64_t limit=now(t)+50000;
	ok=bb_start(t) && bb_byte(t,(uint8_t)(0x4c<<1|(receive?1:0)),NULL,false);
	for (unsigned i=0;ok && i<n;i++) {
		if (now(t)>=limit) { ok=false; t->r->timeouts++; fail(t,"bb_transfer timeout"); break; }
		ok=receive?bb_byte(t,0,&bytes[i],i+1<n):bb_byte(t,bytes[i],NULL,false);
	}
	/* stretch: keep the bus for the repeated start of the read that follows.
	 * On timeout/error with stretch, still attempt STOP and report idle state. */
	bool stop_ok=false;
	if (!ok || !stretch) {
		stop_ok=bb_stop(t);
		if (!stop_ok && !ok) { /* STOP failed but transfer already failed; log */ }
	} else {
		/* stretch held: transfer ok, stretch requested. Return with active=true. */
		t->active=true;
		return true;
	}
	/* Verify bus idle after STOP: both lines high */
	bool idle=bb_level(t,BB_SDA) && bb_level(t,BB_SCL);
	t->active=false;
	return ok && stop_ok && idle;
}
static bool
bb_prepare(struct tas *t)
{
	t->r->stage="pins";
	for (unsigned i=0;i<2;i++) { t->pins[i]=rd(t,PIN(85+i));t->bb_io[i]=rd(t,PIN(85+i)+4); }
	t->pins_set=true;t->bb=true;
	for (unsigned i=0;i<2;i++) { wr(t,PIN(85+i)+4,t->bb_io[i]&~2u);wr(t,PIN(85+i),BB_RELEASED); }
	if (!pause_us(t,100)) return false;
	bool sda=bb_level(t,BB_SDA),scl=bb_level(t,BB_SCL);
	LOG(t,"mi8rp: 14: SE5 FIFO off: I2C by hand on GPIO85 (SDA) / GPIO86 (SCL), half period %u us; idle SDA=%u SCL=%u; CFG was %03x/%03x spkid=%u\n",
	    BB_HALF_US,sda,scl,t->pins[0],t->pins[1],rd(t,PIN(87)+4)&1);
	if (!sda || !scl) return fail(t,"bus lines not high at idle (pull-up supply?)");
	return true;
}
static bool
transfer(struct tas *t,bool receive,uint8_t *bytes,unsigned n,bool stretch)
{
	unsigned done=0; uint64_t limit=now(t)+20000; uint32_t status=0;
	if (!n || n>129 || now(t)>=t->end) return fail(t,"deadline/length");
	if (t->bb) return bb_transfer(t,receive,bytes,n,stretch);
	if (limit>t->end) limit=t->end;
	t->r->transfers++;
	wr(t,SE+0x618,0xffffffff); wr(t,SE+(receive?0x270:0x26c),n);
	t->active=true;
	wr(t,SE+0x600,((receive?2u:1u)<<27)|(0x4cu<<9)|(stretch?4u:0u));
	for (unsigned loops=0;loops<4000 && now(t)<limit;loops++) {
		status=rd(t,SE+0x610); if (status&ERRORS) break;
		if (receive) {
			uint32_t fifo=rd(t,SE+0x804),words=fifo&0x1ffffff,valid=fifo>>28&7;
			if (words>t->depth) return fail(t,"RX FIFO count");
			for (uint32_t i=0;i<words;i++) {
				uint32_t v=rd(t,SE+0x780); unsigned count=4;
				if (i+1==words && (fifo&0x80000000u) && valid && valid<4) count=valid;
				for (unsigned j=0;j<count;j++) { if (done>=n) return fail(t,"RX length"); bytes[done++]=(uint8_t)(v>>(8*j)); }
			}
			/* Drain complete when done==n AND no more FIFO data pending */
			if (done==n && !(fifo&0x80000000u) && !(fifo&0x1ffffff)) {
				/* Wait for transfer complete bit */
				for (unsigned drain_loops=0; drain_loops<1000 && now(t)<limit; drain_loops++) {
					status=rd(t,SE+0x610);
					if (status&1) {
						wr(t,SE+0x618,status); t->active=stretch;
						return done==n;
					}
					if (status&ERRORS) break;
					if (!pause_us(t,1)) break;
				}
			}
		} else if (!(status&1)) {
			uint32_t used=rd(t,SE+0x800)&0xfffffff;
			if (used>t->depth) return fail(t,"TX FIFO count");
			for (unsigned i=used;i<t->depth && done<n;i++) {
				uint32_t v=0; for (unsigned j=0;j<4 && done<n;j++) v|=(uint32_t)bytes[done++]<<(8*j);
				wr(t,SE+0x700,v);
			}
			/* TX complete when all bytes written and FIFO will drain */
			if (done==n) {
				/* Wait for TX FIFO empty and transfer complete */
				for (unsigned drain_loops=0; drain_loops<1000 && now(t)<limit; drain_loops++) {
					status=rd(t,SE+0x610);
					if (status&1) {
						wr(t,SE+0x618,status); t->active=stretch;
						return done==n;
					}
					if (status&ERRORS) break;
					if (!(rd(t,SE+0x800)&0xfffffff)) { /* TX FIFO empty */ }
					if (!pause_us(t,1)) break;
				}
			}
		}
		if (status&1) {
			wr(t,SE+0x618,status); t->active=stretch;
			return done==n || fail(t,"short transfer");
		}
		if (!pause_us(t,5)) break;
	}
	/* Timeout: attempt graceful cleanup before failing */
	if (t->active) {
		wr(t,SE+0x604,4); /* Stop command */
		for (unsigned stop_loops=0; stop_loops<200 && now(t)<limit; stop_loops++) {
			status=rd(t,SE+0x610);
			if (status&1) { wr(t,SE+0x618,status); break; }
			if (!pause_us(t,1)) break;
		}
	}
	if (status&(1u<<10)) { t->r->nacks++; return fail(t,"NACK"); }
	if (status&(1u<<13)) { t->r->arbitration++; return fail(t,"arbitration"); }
	if (status&ERRORS) return fail(t,"GENI error");
	t->r->timeouts++; return fail(t,"timeout");
}
static bool safe_write(unsigned, unsigned, unsigned);
/* Exact control values; gain is absent. Firmware has a separate, prevalidated
 * path and may only repeat the reset gain value, before any power sequence. */
static bool allowed_write(struct tas *t,unsigned reg,uint8_t v) {
	if (t->selecting) return reg==0 || reg==127;
	if (t->firmware) return safe_write(t->book,t->page,reg) &&
	    !(t->book==0 && t->page==0 && reg==6 && v!=0x7c);
	if (t->tone && t->unmute_window && !t->page && reg==7 && !v &&
	    (t->book==0 || t->book==100)) return true;
	static const uint8_t control[][4]={
	    {0,0,1,1},{0,0,33,1},
	    {0,0,21,5},{0,0,45,0x21},{0,0,46,0x21},{0,0,37,0x5a},
	    {0,1,106,0x71},{0,1,108,0x11},{0,1,109,0x11},{0,1,110,0x11},
	    {0,1,111,1},{0,1,64,7},{0,1,114,0x80},
	    {0,1,0x4d,0x15},{0,1,0x3d,1},{0,1,0x3e,1},
	    {0,0,5,0xa0},{0,0,5,0xa3},{0,0,4,0xf8},{0,0,0x2c,0x2b},
	    {0,0,0x2c,0},{100,0,7,1},{0,0,7,3},{0,0,4,0x60},
	    {0,0,5,0},{0,0,4,0},{0,1,0x3d,0},{0,1,0x3e,0},{0,1,0x4d,0}};
	if (!t->book && t->page==1 && reg==1) return v==t->default_fmt;
	for (unsigned i=0;i<sizeof(control)/sizeof(control[0]);i++)
		if (t->book==control[i][0] && t->page==control[i][1] && reg==control[i][2] && v==control[i][3]) return true;
	return false;
}
static bool session_cancelled(void);
static void session_invalidate(void);
static bool raw_write(struct tas *t,uint8_t reg,const uint8_t *v,unsigned n) {
	uint8_t buf[129]; if(!t->selecting)session_invalidate(); if(session_cancelled())return fail(t,"session cancelled"); if (!n || n>128 || reg+n>128) return fail(t,"register length");
	if (t->guarded) for (unsigned i=0;i<n;i++) if (!allowed_write(t,reg+i,v[i])) return fail(t,"write whitelist");
	buf[0]=reg;memcpy(buf+1,v,n);return transfer(t,false,buf,n+1,false);
}
static bool byte_write(struct tas *t,uint8_t reg,uint8_t v) { return raw_write(t,reg,&v,1); }
static bool select_byte(struct tas *t,uint8_t reg,uint8_t v) {
	t->selecting=true;bool ok=byte_write(t,reg,v);t->selecting=false;return ok;
}
static bool select_page(struct tas *t,unsigned book,unsigned page) {
	if (t->book!=book) { if (!select_byte(t,0,0) || !select_byte(t,127,(uint8_t)book)) return false; t->book=book;t->page=0; }
	if (t->page!=page) { if (!select_byte(t,0,(uint8_t)page)) return false; t->page=page; }
	return true;
}
static bool read_regs(struct tas *t,unsigned b,unsigned p,uint8_t reg,uint8_t *v,unsigned n) {
	return select_page(t,b,p) && transfer(t,false,&reg,1,true) && transfer(t,true,v,n,false);
}
static bool yram(unsigned b,unsigned p,unsigned r) {
	if (b==0 && p==53 && r>=44 && r<=48) return false;
	return (b==140 && ((p==42 && r>=88) || (p>=43 && p<=49 && r>=8) || (p==50 && r>=8 && r<=27))) ||
	    (b==0 && ((p>=50 && p<=60 && r>=8) || (p==61 && r>=8 && r<=27)));
}
static uint8_t crc_byte(uint8_t v) { for (unsigned i=0;i<8;i++) v=(uint8_t)((v<<1)^((v&128)?0x4d:0)); return v; }
struct download { struct tas *t; uint8_t y; unsigned differ; };
static bool safe_write(unsigned b,unsigned p,unsigned r) {
	/* Firmware is executable input: forbid power, mute, reset and page/book controls.
	 * Swaps and coefficients remain allowed in their own books/pages. */
	return r && !(p==0 && r==127) && !(b==0 && p==0 && (r==1 || r==4 || r==5 || r==7 || r==44)) &&
	    !(b==0 && p==1 && (r==61 || r==62 || r==77)) && !(b==100 && p==0 && r==7);
}
static bool validate_command(void *ctx,const struct mi8_tas_block *b,uint32_t at,uint8_t book,uint8_t page,uint8_t reg,const uint8_t *v,unsigned n,unsigned ms) {
	(void)b;(void)at;
	if (ms>100) return false;
	for (unsigned i=0;i<n;i++) if (!safe_write(book,page,reg+i) || (ctx && !book && !page && reg+i==6 && v[i]!=0x7c)) return false;
	return true;
}
static bool execute(void *ctx,const struct mi8_tas_block *b,uint32_t at,uint8_t book,uint8_t page,uint8_t reg,const uint8_t *v,unsigned n,unsigned ms) {
	struct download *d=ctx;struct tas *t=d->t;uint8_t got[128]; t->word=(at-b->offset-12)/4;t->r->commands++;
	if (!n) return pause_us(t,ms*1000);
	if (!select_page(t,book,page)) return false;
	t->firmware=true;bool written=raw_write(t,reg,v,n);t->firmware=false;
	if (!written) return false;
	if (b->y_present) {
		unsigned first=0,last=n;while(first<n && !yram(book,page,reg+first)) first++;
		while(last>first && !yram(book,page,reg+last-1)) last--;
		if (first<last) {
			/* Y memory is read a 32-bit word at a time: start at the word's first register (as TI's
			 * bulk read from the command's own start does), or a word entered in its middle reads 0
			 * (B0 P0x35 R0x33 of configuration 0, seen on the phone). */
			unsigned from=first;
			while (from>0 && ((reg+from)&3)) from--;
			if (!read_regs(t,book,page,(uint8_t)(reg+from),got,last-from)) return false;
			/* As TI's checksum: a single write must read back as written; a burst only adds what
			 * reads back to the block's Y sum, and that sum must match the file's. */
			for (unsigned i=first;i<last;i++) if (yram(book,page,reg+i)) {
				if (n==1 && got[i-from]!=v[i]) return fail(t,"Y readback MISMATCH");
				if (got[i-from]!=v[i] && d->differ++<4)
					LOG(t,"mi8rp: 14: burst readback B%u P%u R%u wrote %02x read %02x (word %u)\n",book,page,reg+i,v[i],got[i-from],t->word);
				d->y=(uint8_t)(d->y+crc_byte(got[i-from]));
			}
		}
	}
	return true;
}
static bool load(struct tas *t,const struct mi8_tas_block *b,const char *name) {
	struct download d={t,0,0};uint8_t p=0;t->r->stage=name;
	if (b->p_present && (!select_page(t,0,0) || !byte_write(t,33,1))) return false;
	if (!commands(b,execute,&d)) return false;
	if (b->p_present && !read_regs(t,0,0,32,&p,1)) return false;
	bool ok=(!b->p_present || p==b->p_crc) && (!b->y_present || d.y==b->y_crc);
	LOG(t,"mi8rp: 14: %s P=%s (%02x/%02x) Y=%s (%02x/%02x) burst bytes read back other than written=%u\n",name,
	    b->p_present?(p==b->p_crc?"match":"MISMATCH"):"absent",p,b->p_crc,
	    b->y_present?(d.y==b->y_crc?"match":"MISMATCH"):"absent",d.y,b->y_crc,d.differ);
	if (!ok) return fail(t,"CRC MISMATCH");
	t->r->blocks++;return true;
}
static bool
prepare_bus(struct tas *t)
{
	t->r->stage="protocol";
	uint32_t fw=rd(t,SE+0x68),fifo=rd(t,SE+0x64);
	t->votes=rd(t,VOTE);t->rcg_cmd=rd(t,RCG);t->rcg_cfg=rd(t,RCG+4);
	uint32_t dfs=rd(t,RCG+0x14),h[3];unsigned slot=0;
	for (unsigned i=0;i<3;i++) h[i]=rd(t,halts[i]);
	LOG(t,"mi8rp: 14: SE5 protocol=%u fifo_disabled=%u votes=%08x halt=%08x/%08x/%08x RCG=%08x/%08x DFS=%08x GDSC=not-exposed\n",(fw>>8)&255,fifo&1,t->votes,h[0],h[1],h[2],t->rcg_cmd,t->rcg_cfg,dfs);
	if (((fw>>8)&255)!=3) return fail(t,"protocol is not I2C");
	if (fifo&1) return bb_prepare(t);
	t->depth=(rd(t,SE+0xe24)>>16)&63;
	unsigned rxdepth=(rd(t,SE+0xe28)>>16)&63;
	if (t->depth<4 || rxdepth<4) return fail(t,"FIFO depth");
	if (rxdepth<t->depth) t->depth=rxdepth;
	/* Never cancel another owner's command or discard its pending FIFO/IRQ. */
	if (rd(t,SE+0x40)&3 || rd(t,SE+0x800) || rd(t,SE+0x804) || rd(t,SE+0x610) || rd(t,SE+0x640)) return fail(t,"SE busy");
	t->r->stage="clocks";
	if (t->rcg_cmd&0xf1) return fail(t,"RCG update pending");
	if (dfs&1) {
		bool found=false;
		for (slot=0;slot<8;slot++) {
			uint32_t cfg=rd(t,RCG+0x1c+4*slot);
			if ((cfg&0x371f)==1 || !(cfg&0x371f)) { found=true;break; }
		}
		if (!found) return fail(t,"no XO DFS level");
	}
	for (unsigned i=0;i<NSAVE;i++) t->regs[i]=rd(t,SE+saved_regs[i]);
	t->clocks=true;wr(t,VOTE,rd(t,VOTE)|VOTES);
	if (!(dfs&1) && (t->rcg_cfg&0x371f)!=1 && (t->rcg_cfg&0x371f)!=0) {
		t->rcg_changed=true;wr(t,RCG+4,(t->rcg_cfg&~0x371fu)|1);
		wr(t,RCG,rd(t,RCG)|1);
		if (!poll(t,RCG,1,0,100)) return fail(t,"RCG timeout");
	}
	for (unsigned i=0;i<3;i++) if (!poll(t,halts[i],1u<<31,0,200)) return fail(t,"clock halt");
	t->r->stage="SE configuration"; t->se=true;
	wr(t,SE+0xe18,0);wr(t,SE+0xe1c,0);wr(t,SE+0x614,0);
	wr(t,SE+0x28,rd(t,SE+0x28)|0x7f);wr(t,SE+0xe30,rd(t,SE+0xe30)|0xf);
	wr(t,SE+0x24,0x7f);wr(t,SE+0x20,1);wr(t,SE+0x258,rd(t,SE+0x258)&~1u);
	wr(t,SE+0x254,0);wr(t,SE+0x260,0x7f8fe);wr(t,SE+0x264,0xffefe);
	wr(t,SE+0x284,0x7f8fe);wr(t,SE+0x288,0xffefe);
	wr(t,SE+0x80c,1);wr(t,SE+0x810,t->depth-1);wr(t,SE+0x814,t->depth);
	wr(t,SE+0x7c,slot);wr(t,SE+0x48,7u<<4|1);
	/* Vendor 100 kHz table: XO 19.2 MHz /7, high10, low11, cycle26. */
	wr(t,SE+0x278,10u<<20|11u<<10|26);
	if (rd(t,SE+0x7c)!=slot || rd(t,SE+0x48)!=(7u<<4|1)) return fail(t,"SE clock readback");
	t->r->stage="pins";
	for (unsigned i=0;i<2;i++) t->pins[i]=rd(t,PIN(85+i));
	t->pins_set=true;
	for (unsigned i=0;i<2;i++) wr(t,PIN(85+i),4); /* qup5 function1, 2mA, no pull */
	for (unsigned i=0;i<2;i++) if (rd(t,PIN(85+i))!=4) return fail(t,"pin readback");
	LOG(t,"mi8rp: 14: XO DFS slot=%u I2C=100kHz spkid=%u (read only; goer selected from board evidence)\n",slot,rd(t,PIN(87)+4)&1);
	return true;
}
static void
restore(struct tas *t,uint64_t deadline)
{
	t->end=deadline;
	if (t->reset) { wr(t,PIN(76)+4,0);t->r->reset_low=(rd(t,PIN(76)+4)&3)==0; }
	else t->r->reset_low=(rd(t,PIN(76)+4)&3)==0;
	bool idle=true;
	bool se_idle=true;
	if (t->se) {
		if (t->active || (rd(t,SE+0x40)&3)) {
			wr(t,SE+0x604,4);se_idle=poll(t,SE+0x610,1u<<4,1u<<4,200);
			if (!se_idle) { wr(t,SE+0x604,2);se_idle=poll(t,SE+0x610,1u<<5,1u<<5,200); }
		}
		for (unsigned i=0;i<64 && (rd(t,SE+0x804)&0x1ffffff);i++) (void)rd(t,SE+0x780);
		wr(t,SE+0x618,0xffffffff);
		se_idle=se_idle && !(rd(t,SE+0x40)&3) && !(rd(t,SE+0x800)&0xfffffff) && !(rd(t,SE+0x804)&0x1ffffff);
		for (unsigned i=NSAVE;i>0;i--) wr(t,SE+saved_regs[i-1],t->regs[i-1]);
		for (unsigned i=0;i<NSAVE;i++) se_idle=se_idle && rd(t,SE+saved_regs[i])==t->regs[i];
	}
	bool bb_idle=true;
	if (t->bb && t->active) {
		/* GPIO helper continues after stretch timeout; STOP has idle result */
		bb_idle=bb_stop(t);
	}
	/* GPIO pins restoration continues regardless of SE/BB idle state */
	t->r->pins_restored=true;
	if (t->pins_set) for (unsigned i=0;i<2;i++) { wr(t,PIN(85+i),t->pins[i]);t->r->pins_restored&=rd(t,PIN(85+i))==t->pins[i]; }
	if (t->bb) for (unsigned i=0;i<2;i++) { wr(t,PIN(85+i)+4,t->bb_io[i]);t->r->pins_restored&=(rd(t,PIN(85+i)+4)&2)==(t->bb_io[i]&2); }

	/* STOP idle result recorded separately */
	t->r->bb_stop_idle=bb_idle;

	t->r->se_restored=se_idle;
	t->r->clocks_restored=true;
	if (t->clocks) {
		if (t->rcg_changed) {
			wr(t,RCG+4,t->rcg_cfg);wr(t,RCG,rd(t,RCG)|1);
			t->r->clocks_restored=poll(t,RCG,1,0,100) && rd(t,RCG+4)==t->rcg_cfg;
		}
		/* Preserve other SE/FTS/BT clock votes, including changes since entry. */
		wr(t,VOTE,(rd(t,VOTE)&~VOTES)|(t->votes&VOTES));
		t->r->clocks_restored&=(rd(t,VOTE)&VOTES)==(t->votes&VOTES);
	}
}
static struct {
	struct tas t;struct mi8_tas_io io;struct mi8_tas_result result;
	bool initialized, held, attempted, powered, stopped, shutdown, healthy, fault, mute_bad;
	unsigned samples;uint64_t startup;
	bool tone, unmute_attempted, unmuted, remuted;
	unsigned tone_peak, tone_blocks, live_samples;
	uint64_t run_start, unmute_at, mute_at, next_health;
} amp;
static bool
tas_run(const struct mi8_tas_io *io,const uint8_t *raw,size_t size,
    uint64_t deadline,struct mi8_tas_result *r,bool hold)
{
	struct mi8_tas_firmware fw;struct tas t={.io=io,.r=r,.end=deadline>100000?deadline-100000:0,.book=256,.page=256,.guarded=hold};
	uint8_t regs[16]={0},flags[3]={0};bool match=false;
	static const uint8_t reference[16]={0,0,0,0xa0,0,0,0x7c,3,0,0x25,8,0x18,0,0x20,0x33,0x28};
	if (!r || !io || !io->read || !io->write || !io->now || !io->delay) return false;
	memset(r,0,sizeof(*r));r->stage="firmware";
	if (!mi8_tas2557_parse(raw,size,&fw,NULL,NULL)) { fail(&t,"invalid firmware");goto out; }
	if (!commands(&fw.program,validate_command,hold?&t:NULL) || !commands(&fw.pll,validate_command,hold?&t:NULL) ||
	    !commands(&fw.pre,validate_command,hold?&t:NULL) || !commands(&fw.coeff,validate_command,hold?&t:NULL)) { fail(&t,"forbidden firmware command");goto out; }
	if (now(&t)>=t.end) { fail(&t,"deadline");goto out; }
	/* Entry must match the board's reset-low state; do not take a live amp. */
	if ((rd(&t,PIN(76)+4)&3) || (rd(&t,PIN(76))&0x3c)) { fail(&t,"reset entry state");goto out; }
	if (!prepare_bus(&t)) goto out;
	r->stage="reset";t.reset=true;
	wr(&t,PIN(76)+4,0);wr(&t,PIN(76),(rd(&t,PIN(76))&~0x3cu)|0x200);
	if (!pause_us(&t,5000)) goto out;
	wr(&t,PIN(76)+4,2);
	if (!pause_us(&t,2000) || !select_page(&t,0,0) || !byte_write(&t,1,1) || !pause_us(&t,1000)) goto out;
	t.book=t.page=256;r->stage="ID";
	if (!read_regs(&t,0,0,0,regs,16)) goto out;
	match=!memcmp(regs,reference,16);
	LOG(&t,"mi8rp: 14: B0P0 00..0f %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x regs=%s\n",regs[0],regs[1],regs[2],regs[3],regs[4],regs[5],regs[6],regs[7],regs[8],regs[9],regs[10],regs[11],regs[12],regs[13],regs[14],regs[15],match?"match":"MISMATCH");
	if (regs[3]!=0xa0) { fail(&t,"ID is not PG2.1");goto out; }
	/* Power/mute reset values must be known before any script is executed. */
	if (!match) { fail(&t,"reset registers MISMATCH");goto out; }
	/* What TI's driver writes between the software reset and the program (tas2557_load_default:
	 * default data, IRQ configuration, ASI1 16-bit, DOUT tri-state), so the chip is in Android's
	 * state before the download. None of it powers anything up. */
	{
		static const uint8_t p0[][2]={{21,0x05},{45,0x21},{46,0x21},{37,0x5a}};
		static const uint8_t p1[][2]={{106,0x71},{108,0x11},{109,0x11},{110,0x11},{111,0x01},{64,0x07},{114,0x80}};
		uint8_t fmt=0;r->stage="defaults";
		if (!select_page(&t,0,0)) goto out;
		for (unsigned i=0;i<4;i++) if (!byte_write(&t,p0[i][0],p0[i][1])) goto out;
		if (!select_page(&t,0,1)) goto out;
		for (unsigned i=0;i<7;i++) if (!byte_write(&t,p1[i][0],p1[i][1])) goto out;
		if (!read_regs(&t,0,1,1,&fmt,1)) goto out;
		t.default_fmt=(uint8_t)((fmt&~0x18u)|1);
		if (!byte_write(&t,1,t.default_fmt)) goto out;
		LOG(&t,"mi8rp: 14: defaults as TI's load_default; ASI1 format %02x -> %02x\n",fmt,(fmt&~0x18u)|1);
	}
	if (!load(&t,&fw.program,"prog0") || !load(&t,&fw.pll,"pll0") || !load(&t,&fw.pre,"cfg0 pre") || !load(&t,&fw.coeff,"cfg0 coeff")) goto out;
	if (hold) {
		uint8_t gain=0,mute=0;
		if (!read_regs(&t,0,0,6,&gain,1) || !read_regs(&t,0,0,7,&mute,1)) goto out;
		LOG(&t,"mi8rp: 15: download CRC match; R06=%02x hard mute=%02x; held in software shutdown\n",gain,mute);
		if (gain!=0x7c || (mute&3)!=3) { amp.mute_bad=(mute&3)!=3;fail(&t,"gain/mute readback");goto out; }
		r->ok=true; r->stage="held";
		amp.io=*io;amp.result=*r;amp.t=t;amp.t.io=&amp.io;amp.t.r=&amp.result;
		amp.held=true;return true;
	}
	r->stage="flags";
	if (!read_regs(&t,0,0,0x68,&flags[0],1) || !read_regs(&t,0,0,0x6c,&flags[1],1) || !read_regs(&t,0,0,0x64,&flags[2],1)) goto out;
	LOG(&t,"mi8rp: 14: INT1=%02x INT2=%02x PowerUpFlag=%02x (shutdown observation; PLL lock unknown)\n",flags[0],flags[1],flags[2]);
	r->ok=true;r->stage="complete";
out:
	restore(&t,deadline);
	if (!r->pins_restored || !r->clocks_restored || !r->se_restored || !r->reset_low || !r->bb_stop_idle) { r->ok=false;fail(&t,"restore incomplete"); }
	LOG(&t,"mi8rp: 14: tas2557 id=%02x regs=%s fw=goer blocks=%u/4 powered=no reset=%s pins=%s SE=%s clocks=%s BB_stop=%s result=%s stage=%s word=%u commands=%u transfers=%u NACK=%u arbitration=%u timeout=%u\n",regs[3],match?"match":"unconfirmed",r->blocks,r->reset_low?"low":"UNKNOWN",r->pins_restored?"restored":"Pending",r->se_restored?"restored":"Pending",r->clocks_restored?"restored":"Pending",r->bb_stop_idle?"idle":"Pending",r->error?r->error:"PASS",r->stage,t.word,r->commands,r->transfers,r->nacks,r->arbitration,r->timeouts);
	return r->ok;
}

bool mi8_tas2557_run(const struct mi8_tas_io *io,const uint8_t *raw,size_t size,uint64_t deadline,struct mi8_tas_result *r) {
	return tas_run(io,raw,size,deadline,r,false);
}
bool mi8_tas2557_hold(const struct mi8_tas_io *io,const uint8_t *raw,size_t size,uint64_t deadline) {
	if (amp.held) { mi8_tas2557_stop();return false; }
	memset(&amp,0,sizeof(amp));
	if (!io || !io->read || !io->write || !io->now || !io->delay) return false;
	amp.initialized=true;amp.io=*io;
	bool ok=tas_run(io,raw,size,deadline,&amp.result,true);
	if (!ok) { amp.stopped=true;amp.fault=true; }
	return ok;
}
bool mi8_tas2557_held(void) { return amp.held && !amp.stopped && (rd(&amp.t,PIN(76)+4)&3)==3; }
static bool power_write(unsigned b,unsigned p,unsigned r,uint8_t v) {
	return select_page(&amp.t,b,p) && byte_write(&amp.t,(uint8_t)r,v);
}
/* Tone-only gate: even a partially completed unmute must be muted on exit. */
bool mi8_tas2557_hold_tone(const struct mi8_tas_io *io,const uint8_t *raw,size_t size,uint64_t deadline) {
	bool ok=mi8_tas2557_hold(io,raw,size,deadline);
	amp.tone=true;amp.t.tone=true;
	return ok;
}
bool mi8_tas2557_audible(void) { return amp.tone && amp.unmuted && !amp.stopped && !amp.fault; }
void mi8_tas2557_tone_count(unsigned peak,unsigned blocks) { amp.tone_peak=peak;amp.tone_blocks=blocks; }
static bool tone_mute(void) {
	struct tas *t=&amp.t;uint8_t h=0,s=0;
	if (!power_write(100,0,7,1) || !pause_us(t,10000) || !power_write(0,0,7,3)) return false;
	/* Soft mute reads back what was written (01), not its power-on 07 (seen on the phone). */
	if (!read_regs(t,0,0,7,&h,1) || !read_regs(t,100,0,7,&s,1) || h!=3 || s!=1) {
		LOG(t,"mi8rp: 16: mute read back R07=%02x/%02x, expected 03/01\n",h,s);return false;
	}
	amp.remuted=true;amp.unmuted=false;amp.mute_at=now(t);
	LOG(t,"mi8rp: 16: muted at +%u ms; read back R07=%02x/%02x\n",(unsigned)((amp.mute_at-amp.run_start)/1000),h,s);
	return true;
}
static void tone_stop(void) {
	struct tas *t=&amp.t;uint64_t deadline=now(t)+100000;
	t->end=deadline-20000;t->unmute_window=false;
	bool ok=true;
	if (t->active && t->bb) ok=bb_stop(t);
	if (t->active && t->se) {
		wr(t,SE+0x604,4);ok=poll(t,SE+0x610,1u<<4,1u<<4,100);
		if (!ok) { wr(t,SE+0x604,2);ok=poll(t,SE+0x610,1u<<5,1u<<5,100); }
		wr(t,SE+0x618,0xffffffff);t->active=!ok;
	}
	t->book=t->page=256;
	/* After unmute the first register writes must mute, before disabling
	 * clock error detection. On any failure, restore starts with reset low. */
	if (amp.unmute_attempted) ok=ok && tone_mute();
	if (amp.attempted) {
		ok=ok && power_write(0,0,0x2c,0);
		if (!amp.unmute_attempted) ok=ok && power_write(100,0,7,1) && pause_us(t,10000) && power_write(0,0,7,3);
		ok=ok && power_write(0,0,4,0x60) && pause_us(t,2000) && power_write(0,0,5,0) &&
		    power_write(0,0,4,0) && power_write(0,1,0x3d,0) && power_write(0,1,0x3e,0) && power_write(0,1,0x4d,0);
	}
	amp.shutdown=ok;restore(t,deadline);amp.stopped=true;amp.held=false;
	if (!amp.mute_at) amp.mute_at=now(t); /* Include failed mute time until hard reset. */
	amp.unmuted=false;
	if (!ok || !amp.result.reset_low || !amp.result.pins_restored || !amp.result.se_restored || !amp.result.clocks_restored) amp.fault=true;
	LOG(t,"mi8rp: 16: shutdown=%s before AFE stop; reset=%s pins=%s\n",ok?"ok":"FAILED; hard reset fallback",
	    amp.result.reset_low?"low":"UNKNOWN",amp.result.pins_restored?"restored":"Pending");
}
static bool tone_health(bool live) {
	struct tas *t=&amp.t;uint8_t a=0,b=0,p=0,h=0,s=0;
	if (!read_regs(t,0,0,0x68,&a,1) || !read_regs(t,0,0,0x6c,&b,1) || !read_regs(t,0,0,0x64,&p,1) ||
	    !read_regs(t,0,0,7,&h,1) || !read_regs(t,100,0,7,&s,1)) return false;
	bool ok=!(a&0xfc) && !(b&0x0c) && (p&0xc0)==0xc0 && h==(live?0:3) && s==(live?0:7);
	LOG(t,"mi8rp: 16: health +%u ms: INT1=%02x INT2=%02x PowerUpFlag=%02x mute=%02x/%02x irq=%u -> %s\n",
	    (unsigned)((now(t)-amp.run_start)/1000),a,b,p,h,s,rd(t,PIN(30)+4)&1,ok?"ok":"FAULT");
	amp.samples++;if (live) amp.live_samples++;
	amp.healthy=ok;return ok;
}
/* The clip uses the same download, startup and shutdown transactions as the
 * diagnostic tone, with independent timing: preparation may precede a UI event
 * by minutes. Only the one play worker enters these functions. */
static unsigned clip_phase;
bool mi8_tas2557_hold_clip(const struct mi8_tas_io *io,const uint8_t *raw,size_t size,uint64_t deadline) {
 clip_phase=0;
 return mi8_tas2557_hold_tone(io,raw,size,deadline);
}
bool mi8_tas2557_clip_audible(void) { return amp.healthy && mi8_tas2557_audible(); }
bool mi8_tas2557_clip_clean(void) { return amp.stopped && amp.shutdown && amp.result.reset_low && !amp.fault; }
void mi8_tas2557_clip_status(char *out,size_t size) {
 snprintf(out,size,"mute=%s shutdown=%s reset=%s",amp.remuted?"03/01":amp.unmute_attempted?"FAILED":"not unmuted",
     amp.shutdown?"ok":"FAILED",amp.result.reset_low?"low":"UNKNOWN");
}
int mi8_tas2557_clip_warmup(uint64_t deadline) {
 struct tas *t=&amp.t;uint64_t n=now(t);
 if (!amp.held || amp.stopped || amp.fault || n>=deadline || deadline-n<500000) goto fault;
 t->end=n+400000; /* I2C latency is bounded independently of the PCM cadence. */
 if (!clip_phase) {
  amp.run_start=n;amp.attempted=true;
  if (!power_write(0,1,0x4d,0x15) || !power_write(0,1,0x3d,1) || !power_write(0,1,0x3e,1) ||
      !power_write(0,0,5,0xa0) || !power_write(0,0,5,0xa3) || !power_write(0,0,4,0xf8) ||
      !pause_us(t,2000) || !power_write(0,0,0x2c,0x2b)) goto fault;
  amp.powered=true;amp.startup=now(t);clip_phase=1;
  LOG(t,"mi8rp: clip startup at %llu us; hard mute kept\n",(unsigned long long)n);
  return 0;
 }
 if (clip_phase==1) {
  /* The validated path waits at least 200 ms before health and unmute. */
  if (n-amp.startup<200000) return 0;
  if (!tone_health(false)) goto fault;
  amp.unmute_attempted=true;amp.unmute_at=now(t);t->unmute_window=true;
  bool ok=power_write(0,0,7,0) && power_write(100,0,7,0);
  t->unmute_window=false;uint8_t h=255,soft=255;
  if (!ok || !read_regs(t,0,0,7,&h,1) || !read_regs(t,100,0,7,&soft,1) || h || soft) goto fault;
  amp.unmuted=true;clip_phase=2;
  LOG(t,"mi8rp: clip unmute at %llu us; health ok, mute=00/00, warmup=%u ms\n",
      (unsigned long long)amp.unmute_at,(unsigned)((now(t)-amp.run_start)/1000));
 }
 return mi8_tas2557_clip_audible()?1:-1;
fault:
 fail(t,"clip startup/health/budget failure");amp.fault=true;mi8_tas2557_stop();return -1;
}
static bool tone_tick(uint64_t elapsed,uint64_t deadline) {
	struct tas *t=&amp.t;uint64_t n=now(t);amp.run_start=n-elapsed;
	if (n>=deadline || deadline-n<200000) goto fault;
	t->end=n+50000;
	if (!amp.attempted && elapsed>=300000) {
		uint8_t g=0,h=0;
		if (elapsed>450000 || !read_regs(t,0,0,6,&g,1) || !read_regs(t,0,0,7,&h,1) || g!=0x7c || h!=3) goto fault;
		amp.attempted=true;
		if (!power_write(0,1,0x4d,0x15) || !power_write(0,1,0x3d,1) || !power_write(0,1,0x3e,1) ||
		    !power_write(0,0,5,0xa0) || !power_write(0,0,5,0xa3) || !power_write(0,0,4,0xf8) ||
		    !pause_us(t,2000) || !power_write(0,0,0x2c,0x2b)) goto fault;
		amp.powered=true;amp.startup=now(t);
		LOG(t,"mi8rp: 16: startup at +%u ms; hard mute kept R06=%02x\n",(unsigned)(elapsed/1000),g);
	}
	if (amp.powered && !amp.samples && now(t)-amp.startup>=200000 && !tone_health(false)) goto fault;
	if (!amp.unmute_attempted && elapsed>=600000) {
		if (!amp.healthy || elapsed>=900000) goto fault;
		amp.unmute_attempted=true;amp.unmute_at=now(t);t->unmute_window=true;
		bool ok=power_write(0,0,7,0) && power_write(100,0,7,0);
		t->unmute_window=false;uint8_t h=255,s=255;
		if (!ok || !read_regs(t,0,0,7,&h,1) || !read_regs(t,100,0,7,&s,1) || h || s) goto fault;
		amp.unmuted=true;amp.next_health=now(t)+250000;
		LOG(t,"mi8rp: 16: unmute at +%u ms after health ok; read back R07=%02x/%02x\n",(unsigned)((now(t)-amp.run_start)/1000),h,s);
	}
	if (amp.unmute_attempted && elapsed>=2050000) { mi8_tas2557_stop();return !amp.fault; }
	if (amp.unmuted && now(t)>=amp.next_health) {
		if (amp.live_samples>=6 || !tone_health(true)) goto fault;
		amp.next_health=now(t)+250000;
	}
	return !amp.fault;
fault:
	fail(t,"tone startup/health/budget failure");amp.fault=true;mi8_tas2557_stop();return false;
}
void mi8_tas2557_stop(void) {
	if (!amp.held || amp.stopped) return;
	if (amp.tone) { tone_stop();return; }
	struct tas *t=&amp.t;uint64_t deadline=now(t)+100000;
	t->end=deadline-20000;
	/* A failed transfer may leave a transaction open or the book unknown.
	 * Recover its boundary before selecting the shutdown registers. */
	bool ok=true;
	if (t->active && t->bb) ok=bb_stop(t);
	if (t->active && t->se) {
		wr(t,SE+0x604,4);ok=poll(t,SE+0x610,1u<<4,1u<<4,100);
		if (!ok) { wr(t,SE+0x604,2);ok=poll(t,SE+0x610,1u<<5,1u<<5,100); }
		wr(t,SE+0x618,0xffffffff);t->active=!ok;
	}
	t->book=t->page=256;
	if (amp.attempted) {
		ok=ok && power_write(0,0,0x2c,0) && power_write(100,0,7,1) && pause_us(t,10000) &&
		    power_write(0,0,7,3) && power_write(0,0,4,0x60) && pause_us(t,2000) &&
		    power_write(0,0,5,0) && power_write(0,0,4,0) && power_write(0,1,0x3d,0) &&
		    power_write(0,1,0x3e,0) && power_write(0,1,0x4d,0);
	}
	amp.shutdown=ok;restore(t,deadline);amp.stopped=true;amp.held=false;
	if (!ok || !amp.result.reset_low || !amp.result.pins_restored || !amp.result.se_restored || !amp.result.clocks_restored) amp.fault=true;
	LOG(t,"mi8rp: 15: amp shutdown=%s before AFE stop; reset=%s pins=%s%s\n",ok?"ok":"FAILED; hard reset fallback",
	    amp.result.reset_low?"low":"UNKNOWN",amp.result.pins_restored?"restored":"Pending",amp.fault?" FAULT":"");
}
bool mi8_tas2557_tick(uint64_t elapsed,uint64_t deadline) {
	if (!amp.held || amp.stopped) return true;
	if (amp.tone) return tone_tick(elapsed,deadline);
	struct tas *t=&amp.t;uint64_t n=now(t);
	if (n>=deadline || deadline-n<200000) { fail(t,"play budget");amp.fault=true;mi8_tas2557_stop();return false; }
	/* Every I2C operation while powered is bounded by a short sub-budget. */
	t->end=n+50000;
	if (!amp.attempted && elapsed>=300000) {
		if (elapsed>2000000) { fail(t,"late startup");amp.fault=true;mi8_tas2557_stop();return false; }
		uint8_t gain=0,mute=0;
		bool read_ok=read_regs(t,0,0,6,&gain,1) && read_regs(t,0,0,7,&mute,1);
		if (!read_ok || gain!=0x7c || (mute&3)!=3) {
			amp.mute_bad=read_ok && (mute&3)!=3;
			LOG(t,"mi8rp: 15: pre-start guard FAULT read=%u R06=%02x hard mute=%02x; no power writes\n",read_ok,gain,mute);
			goto fault;
		}
		amp.attempted=true;
		if (!power_write(0,1,0x4d,0x15) || !power_write(0,1,0x3d,1) || !power_write(0,1,0x3e,1) ||
		    !power_write(0,0,5,0xa0) || !power_write(0,0,5,0xa3) || !power_write(0,0,4,0xf8) ||
		    !pause_us(t,2000) || !power_write(0,0,0x2c,0x2b)) goto fault;
		amp.powered=true;amp.startup=now(t);
		LOG(t,"mi8rp: 15: amp startup at +%u ms (hard mute kept, unmute skipped, PCM zero); R06=%02x\n",(unsigned)(elapsed/1000),gain);
	}
	if (amp.powered && amp.samples<2 && now(t)-amp.startup>=(amp.samples?1200000u:200000u)) {
		uint8_t a=0,b=0,p=0,h=0,s=0;
		if (!read_regs(t,0,0,0x68,&a,1) || !read_regs(t,0,0,0x6c,&b,1) || !read_regs(t,0,0,0x64,&p,1) ||
		    !read_regs(t,0,0,7,&h,1) || !read_regs(t,100,0,7,&s,1)) goto fault;
		bool ok=!(a&0xfc) && !(b&0x0c) && (p&0xc0)==0xc0 && (h&3)==3;
		LOG(t,"mi8rp: 15: amp health +%u ms: INT1=%02x INT2=%02x PowerUpFlag=%02x mute=%02x/%02x irq=%u -> %s\n",
		    (unsigned)((now(t)-amp.startup)/1000),a,b,p,h,s,rd(t,PIN(30)+4)&1,ok?"ok":"FAULT");
		amp.samples++;amp.mute_bad=(h&3)!=3;if (!ok) goto fault;
		amp.healthy=amp.samples==2;
	}
	/* Leave at least 500 ms before the 3 s stream ends, even with the
	 * 100 ms emergency/restore allowance. */
	if (elapsed>=2300000) mi8_tas2557_stop();
	return !amp.fault;
fault:
	fail(t,"startup/health failure");amp.fault=true;mi8_tas2557_stop();return false;
}
void mi8_tas2557_report(const char *cleanup) {
	if (!amp.initialized || !amp.io.log) return;
	if (amp.tone) {
		amp.io.log(amp.io.ctx,"mi8rp: step 16: tone submitted=%s peak=%u blocks=%u health=%s unmuted_ms=%u muted=%s shutdown=%s reset=%s cleanup=%s%s\n",
		    amp.tone_blocks==50?"yes":amp.tone_blocks?"partial":"no",amp.tone_peak,amp.tone_blocks,amp.fault?"FAULT":amp.healthy?"ok":"unverified",
		    amp.unmute_at?(unsigned)((amp.mute_at-amp.unmute_at)/1000):0,amp.remuted?"yes":amp.unmute_attempted?"hard reset":"not unmuted",
		    amp.shutdown?"ok":amp.attempted?"fallback":"not powered",amp.result.reset_low?"low":"UNKNOWN",cleanup,
		    amp.result.reset_low && amp.result.pins_restored && amp.result.clocks_restored && amp.result.se_restored?"":" (amp restore Pending)");
		return;
	}
	amp.io.log(amp.io.ctx,"mi8rp: step 15: amp powered=%s health=%s muted=%s shutdown=%s reset=%s cleanup=%s%s\n",
	    amp.powered?"yes":amp.attempted?"partial":"no",amp.fault?"FAULT":amp.healthy?"ok":"unverified",amp.mute_bad?"FAULT":amp.powered?"hard":"unverified",
	    amp.shutdown?"ok":amp.attempted?"fallback":"not powered",amp.result.reset_low?"low":"UNKNOWN",cleanup,
	    amp.result.reset_low && amp.result.pins_restored && amp.result.clocks_restored && amp.result.se_restored?"":" (amp restore Pending)");
}


/* The session has one control thread and one feeder, and is never reused.
 * Request payload/zero counters precede a release request; the control thread
 * acquires it. LIVE timestamps/health precede release state; feeder acquires
 * state. Independently sampled counters are atomic too (including summaries).
 * amp and its bus remain private to the controller until it publishes done. */
_Static_assert(__atomic_always_lock_free(8,0),"session clocks require lock-free 64-bit atomics");
#define SA(p) __atomic_load_n(&(p),__ATOMIC_ACQUIRE)
#define SP(p,v) __atomic_store_n(&(p),(v),__ATOMIC_RELEASE)
static struct {
 unsigned state,request,zeros,wakes,mutes,checks,checks_ok,peak,blocks,trigger,reason,done,clean,expired,reset_low,window_blocks,window_peak;
 uint64_t live_start,live_total,max_warmup,mute_at;
 struct mi8_tas_block coeff;
 uint64_t warming_at,next_health,limit,check_us;
 uint8_t int1,int2,puf,check_y;
 const char *check_err;
 unsigned phase,verified,idle_wakes;
 uint64_t startup_us,wait_us,health_us,unmute_us,health_at,retry_at;
 bool health_retryable;
} session;
/* Startup already includes the vendor 2 ms delay. No additional post-startup
 * wait is specified by that sequence; allow 20 ms before checking readiness. */
#define SESSION_SETTLE_US 20000u
#define SESSION_HEALTH_BUDGET_US 200000u
static void session_invalidate(void){SP(session.verified,0);}
static bool session_resident;
static uint64_t session_duration_limit=230000000;
void mi8_tas_session_seconds(unsigned seconds){session_resident=seconds==0;session_duration_limit=(uint64_t)seconds*1000000+110000000;}
static bool session_cancelled(void){return SA(session.expired)!=0;}
void mi8_tas_session_snapshot(struct mi8_amp_snapshot *o) {
 o->state=SA(session.state);o->request=SA(session.request);
 o->wakes=SA(session.wakes);o->mutes=SA(session.mutes);o->checks=SA(session.checks);o->checks_ok=SA(session.checks_ok);
 o->peak=SA(session.peak);o->blocks=SA(session.blocks);o->reason=SA(session.reason);
 o->live_start=SA(session.live_start);o->live_total=SA(session.live_total);o->max_warmup=SA(session.max_warmup);
 o->startup_us=SA(session.startup_us);o->wait_us=SA(session.wait_us);o->health_us=SA(session.health_us);o->unmute_us=SA(session.unmute_us);
 o->idle_wakes=SA(session.idle_wakes);o->write_trigger=SA(session.trigger)==0;
 o->done=SA(session.done);o->clean=SA(session.clean);o->reset_low=SA(session.reset_low);
 o->int1=SA(session.int1);o->int2=SA(session.int2);o->puf=SA(session.puf);
}
bool mi8_tas_session_held(void) { unsigned s=SA(session.state);return s!=MI8_AMP_PREPARING && s!=MI8_AMP_LATCHED_OFF; }
void mi8_tas_session_wake(unsigned peak) {
 if (SA(session.state)!=MI8_AMP_OFF_READY || (!session_resident && SA(session.wakes)>=200) || SA(session.expired) || SA(session.request)) return;
 SP(session.trigger,peak);unsigned expected=0;
 (void)__atomic_compare_exchange_n(&session.request,&expected,1,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
}
void mi8_tas_session_mute(uint64_t n) {
 if (SA(session.request)) return;
 SP(session.mute_at,n);SP(session.zeros,0);unsigned expected=0;
 (void)__atomic_compare_exchange_n(&session.request,&expected,2,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
}
void mi8_tas_session_zero(void) { if (SA(session.request)==2) __atomic_fetch_add(&session.zeros,1,__ATOMIC_RELEASE); }
void mi8_tas_session_count(unsigned peak,bool nz) {
 if (peak>SA(session.peak)) SP(session.peak,peak);
 if (nz) {__atomic_fetch_add(&session.blocks,1,__ATOMIC_RELAXED);__atomic_fetch_add(&session.window_blocks,1,__ATOMIC_RELAXED);}
 if(peak>SA(session.window_peak))SP(session.window_peak,peak);
}
void mi8_tas_session_stop_request(void) { SP(session.request,3); }
void mi8_tas_session_expired(void) {
 /* Called before emergency reset-low. This never accesses the controller's
  * non-atomic amp/bus fields, and none of that storage may be freed/reused. */
 session_invalidate();SP(session.expired,1);SP(session.reason,8);SP(session.clean,0);SP(session.request,3);
}
static void session_reason(unsigned reason) { unsigned none=0;(void)__atomic_compare_exchange_n(&session.reason,&none,reason,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED); }
void mi8_tas_session_fault(void){session_reason(6);SP(session.clean,0);mi8_tas_session_stop_request();}
static void session_end(unsigned reason) {
 session_invalidate();session_reason(reason);
 bool live=amp.unmuted;uint64_t duration=0;
 if(live){
  uint64_t end=SA(session.request)==2?SA(session.mute_at):now(&amp.t);
  if(end>=SA(session.live_start))duration=end-SA(session.live_start);
  SP(session.live_total,SA(session.live_total)+duration);
 }
 mi8_audio_ring_live(false);SP(session.state,MI8_AMP_LATCHED_OFF);
 mi8_tas2557_stop();
 if(live && amp.remuted && amp.shutdown)__atomic_fetch_add(&session.mutes,1,__ATOMIC_RELAXED);
 SP(session.reset_low,amp.result.reset_low);
 SP(session.clean,!SA(session.reason) && amp.stopped && amp.shutdown && amp.result.reset_low && !amp.fault);
 /* Release marks the last use of amp/bus/firmware. Only thread exit follows. */
 SP(session.done,1);
}
/* Revisit only the Y bytes in the selected coefficient command stream. No
 * firmware, CRC reset, swap or control write is executed. Book/page selectors
 * and I2C register-address phases are necessary for reads; restore selectors.
 * The aligned word start is identical to download verification. */
static bool session_y_read(void *ctx,const struct mi8_tas_block *b,uint32_t at,uint8_t book,uint8_t page,uint8_t reg,const uint8_t *v,unsigned n,unsigned ms) {
 struct download *d=ctx;(void)b;(void)at;(void)v;(void)ms;uint8_t got[128];
 unsigned first=0,last=n;while(first<n && !yram(book,page,reg+first)) first++;
 while(last>first && !yram(book,page,reg+last-1)) last--;
 if (first==last) return true;
 unsigned from=first;while(from>0 && ((reg+from)&3)) from--;
 if (!read_regs(d->t,book,page,(uint8_t)(reg+from),got,last-from)) return false;
 for(unsigned i=first;i<last;i++) if(yram(book,page,reg+i)) d->y=(uint8_t)(d->y+crc_byte(got[i-from]));
 return true;
}
static bool session_check(void) {
 struct tas *t=&amp.t;unsigned book=t->book,page=t->page;struct download d={t,0,0};uint64_t start=now(t);
 t->end=start+1000000;
 bool ok=commands(&session.coeff,session_y_read,&d);
 if (!select_page(t,book,page)) ok=false;
 __atomic_fetch_add(&session.checks,1,__ATOMIC_RELAXED);
 const char *err=t->r->error;
 ok=ok && session.coeff.y_present && session.coeff.y_crc==0x5d && d.y==0x5d;
 SP(session.verified,ok);
 if(ok) __atomic_fetch_add(&session.checks_ok,1,__ATOMIC_RELAXED);
 uint64_t elapsed=now(t)-start;
 SP(session.check_us,elapsed);
 SP(session.check_y,d.y);
 if(!ok) SP(session.check_err,err?err:"crc");
 if(t->io->log)t->io->log(t->io->ctx,"audio: coefficient check Y=%02x expected=5d time=%llu ms%s%s %s\n",d.y,(unsigned long long)(elapsed/1000),err?" err=":"",err?err:"",ok?"ok":"FAILED");
 return ok;
}
/* TI SLASEC2B section 9.6.2.34/table 56: INT_DET_2 bit1 is Reserved,
 * not an identified alarm. Vendor tas2557-regmap.c uses mask 0x0c (CLK1/2).
 * Do not infer the reserved bit's internal function or change this mask. */
static bool session_health(bool live) {
 struct tas *t=&amp.t;uint8_t a=255,b=255,p=0,h=255,soft=255;
 bool ok=read_regs(t,0,0,0x68,&a,1)&&read_regs(t,0,0,0x6c,&b,1)&&read_regs(t,0,0,0x64,&p,1)&&read_regs(t,0,0,7,&h,1)&&read_regs(t,100,0,7,&soft,1);
 session.health_retryable=!live && ok && !(a&0xfc) && !(b&0x0c) && (p&0xc0)!=0xc0 && h==3 && soft==(SA(session.wakes)>1?1:7);
 ok=ok && !(a&0xfc) && !(b&0x0c) && (p&0xc0)==0xc0 && h==(live?0:3) && soft==(live?0:SA(session.wakes)>1?1:7);
 amp.healthy=ok;SP(session.int1,a);SP(session.int2,b);SP(session.puf,p); /* read by the PCM worker */
 if(t->io->log)t->io->log(t->io->ctx,"audio: health INT1=%02x INT2=%02x PUF=%02x mute=%02x/%02x %s\n",a,b,p,h,soft,ok?"ok":"FAILED");
 return ok;
}
static bool session_idle(void) {
 struct tas *t=&amp.t;t->end=now(t)+100000;
 bool ok=tone_mute() && power_write(0,0,0x2c,0) && power_write(0,0,4,0x60) && pause_us(t,2000) &&
     power_write(0,0,5,0) && power_write(0,0,4,0) && power_write(0,1,0x3d,0) && power_write(0,1,0x3e,0) && power_write(0,1,0x4d,0);
 amp.shutdown=ok;amp.powered=false;amp.healthy=false;
 if(!ok)return false;
 amp.unmute_attempted=false;amp.attempted=false;
 if(SA(session.trigger)==0 && !SA(session.window_blocks))__atomic_fetch_add(&session.idle_wakes,1,__ATOMIC_RELAXED);
 unsigned n=__atomic_add_fetch(&session.mutes,1,__ATOMIC_RELAXED);
 if(t->io->log)t->io->log(t->io->ctx,"audio: mute #%u at %llu us live=%llu ms blocks=%u out_peak=%u readback=03/01 shutdown=ok reset=high\n",n,(unsigned long long)now(t),(unsigned long long)((now(t)-SA(session.live_start))/1000),SA(session.window_blocks),SA(session.window_peak));
 return true;
}
bool mi8_tas_session_prepare(const struct mi8_tas_io *io,const uint8_t *raw,size_t size,uint64_t deadline) {
 struct mi8_tas_firmware fw;
 /* The launch path resets session before creating the sole controller. */
 SP(session.state,MI8_AMP_PREPARING);
 if (!mi8_tas2557_parse(raw,size,&fw,NULL,NULL) || !mi8_tas2557_hold_tone(io,raw,size,deadline)) { session_end(1);return false; }
 session.coeff=fw.coeff;session.limit=session_resident?(~(uint64_t)0>>1):now(&amp.t)+session_duration_limit;
 if(SA(session.expired)){session_end(8);return false;}
 SP(session.verified,1); /* Successful download already verified the selected Y bytes. */
 SP(session.state,MI8_AMP_OFF_READY);return true;
}
bool mi8_tas_session_tick(void) {
 if(SA(session.done))return false;
 struct tas *t=&amp.t;unsigned req=SA(session.request),state=SA(session.state);uint64_t n=now(t);
 if(req==3 || SA(session.expired) || n>=session.limit) {session_end(n>=session.limit?7:0);return false;}
 if(state==MI8_AMP_OFF_READY && req==1) {
  if(!session_resident && SA(session.wakes)>=200){SP(session.request,0);return true;}
  SP(session.state,MI8_AMP_WARMING);session.warming_at=n;
  if(!SA(session.verified) && !session_check()){session_end(2);return false;}
  if(SA(session.request)==3 || SA(session.expired)){session_end(0);return false;}
  uint64_t startup_begin=now(t);session_invalidate();session.health_at=session.retry_at=0;
  SP(session.health_us,0);SP(session.wait_us,0);SP(session.unmute_us,0);
  t->end=startup_begin+100000;amp.run_start=n;amp.attempted=true;amp.unmute_attempted=false;amp.remuted=false;
  if(!power_write(0,1,0x4d,0x15)||!power_write(0,1,0x3d,1)||!power_write(0,1,0x3e,1)||
      !power_write(0,0,5,0xa0)||!power_write(0,0,5,0xa3)||!power_write(0,0,4,0xf8)||!pause_us(t,2000)||!power_write(0,0,0x2c,0x2b)){session_end(3);return false;}
  amp.powered=true;amp.startup=now(t);SP(session.startup_us,amp.startup-startup_begin);__atomic_fetch_add(&session.wakes,1,__ATOMIC_RELAXED);
  /* Do not lose a concurrently posted stop request. */
  unsigned expected=1;(void)__atomic_compare_exchange_n(&session.request,&expected,0,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
 } else if(state==MI8_AMP_WARMING && n-amp.startup>=SESSION_SETTLE_US && n>=session.retry_at) {
  if(!session.health_at){session.health_at=n;SP(session.wait_us,n-amp.startup);}
  uint64_t health_end=session.health_at+SESSION_HEALTH_BUDGET_US;
  if(n>=health_end){session_end(4);return false;}
  t->end=health_end;
  bool healthy=session_health(false);SP(session.health_us,now(t)-session.health_at);
  if(!healthy){
   /* Retry only incomplete power-up flags. Alarms, bus failures and wrong
    * mute state still latch immediately; never clear/retry an alarm. */
   if(session.health_retryable && now(t)+2000<health_end){session.retry_at=now(t)+2000;return true;}
   session_end(4);return false;
  }
  if(SA(session.request)==3 || SA(session.expired)){session_end(0);return false;}
  amp.unmute_attempted=true;amp.unmute_at=now(t);t->unmute_window=true;
  bool ok=power_write(0,0,7,0)&&power_write(100,0,7,0);t->unmute_window=false;uint8_t h=255,soft=255;
  if(!ok||!read_regs(t,0,0,7,&h,1)||!read_regs(t,100,0,7,&soft,1)||h||soft){session_end(3);return false;}
  if(SA(session.expired)||SA(session.request)==3){session_end(0);return false;}
  amp.unmuted=true;uint64_t live=now(t),warm=live-session.warming_at;SP(session.unmute_us,live-amp.unmute_at);
  SP(session.live_start,live);if(warm>SA(session.max_warmup))SP(session.max_warmup,warm);
  session.next_health=live+500000;SP(session.window_blocks,0);SP(session.window_peak,0);SP(session.state,MI8_AMP_LIVE);mi8_audio_ring_live(true);
  if(t->io->log)t->io->log(t->io->ctx,"audio: wake #%u at %llu us trigger=%s trigger_peak=%u check=pre-verified warmup=%llu ms startup=%llu wait=%llu health=%llu unmute=%llu ms INT1=%02x INT2=%02x PUF=%02x\n",SA(session.wakes),(unsigned long long)session.warming_at,SA(session.trigger)?"peak":"write",SA(session.trigger),(unsigned long long)(warm/1000),(unsigned long long)(SA(session.startup_us)/1000),(unsigned long long)(SA(session.wait_us)/1000),(unsigned long long)(SA(session.health_us)/1000),(unsigned long long)(SA(session.unmute_us)/1000),session.int1,session.int2,session.puf);
 } else if(state==MI8_AMP_LIVE || state==MI8_AMP_MUTING) {
  if(state==MI8_AMP_LIVE && n>=session.next_health){t->end=n+50000;if(!session_health(true)){session_end(4);return false;}session.next_health=now(t)+500000;}
  if(req==2){
   mi8_audio_ring_live(false);SP(session.state,MI8_AMP_MUTING);
   if(SA(session.zeros)<8)return true;
   /* Eight successfully submitted zero blocks, not elapsed wall time. */
   uint64_t end=SA(session.mute_at),start=SA(session.live_start);
   uint64_t duration=end>=start?end-start:0;
   /* The feeder rejects data at the absolute admission deadline. A delayed
    * request observation/zero-tail is not additional admitted LIVE time. */
   SP(session.live_total,SA(session.live_total)+duration);
   if(!session_idle()){session_end(5);return false;}
   if(SA(session.request)==3 || SA(session.expired)){session_end(0);return false;}
   unsigned expected=2;(void)__atomic_compare_exchange_n(&session.request,&expected,0,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);
   SP(session.state,MI8_AMP_OFF_READY);
   /* Still the sole bus owner: a pending wake waits for this verification. */
   if(!session_check()){session_end(2);return false;}
  }
 }
 return true;
}
void mi8_tas_session_report(char *out,size_t size) {
 struct mi8_amp_snapshot c;mi8_tas_session_snapshot(&c);
 static const char *const reasons[]={"no","prepare","coefficient","startup","health","mute","stream","budget","controller-timeout"};
 snprintf(out,size,"wakes=%u mutes=%u live_total=%llu ms max_warmup=%llu ms out_peak=%u checks=%u/%u idle_wakes=%u last_trigger=%s startup=%llu wait=%llu health=%llu unmute=%llu ms latched=%s final reset=%s controller=%s",
 c.wakes,c.mutes,(unsigned long long)(c.live_total/1000),(unsigned long long)(c.max_warmup/1000),c.peak,c.checks_ok,c.checks,c.idle_wakes,c.write_trigger?"write":"peak",(unsigned long long)(c.startup_us/1000),(unsigned long long)(c.wait_us/1000),(unsigned long long)(c.health_us/1000),(unsigned long long)(c.unmute_us/1000),c.reason<9?reasons[c.reason]:"unknown",c.reset_low?"low":"Pending",c.done?"finished":SA(session.expired)?"retained FAILED":"running");
 if(c.checks){size_t used=strlen(out);if(used<size)snprintf(out+used,size-used," check=%llu ms",(unsigned long long)(SA(session.check_us)/1000));}
 if(c.reason==2){const char *err=SA(session.check_err);size_t used=strlen(out);if(used<size)snprintf(out+used,size-used," check_y=%02x check_err=%s",SA(session.check_y),err?err:"unknown");}
 if(session_resident){size_t used=strlen(out);if(used<size)snprintf(out+used,size-used," resident");}
 if(!session_resident && c.wakes>=200){size_t used=strlen(out);if(used<size)snprintf(out+used,size-used," wake budget exhausted");}
}
#ifndef MI8_TAS_HOST_TEST
extern vm_offset_t ml_io_map(vm_offset_t,vm_size_t);
extern const uint8_t *hakios_image_file(const char *,const char *,uint64_t *,int *);
extern void loader_log_putc(char);
static struct { uint32_t phys,size;vm_offset_t va; } maps[]={
	{GCC,0x60000,0},{SE,0x4000,0},{PIN(76),0x4000,0},{PIN(84),0x4000,0}
};
static vm_offset_t irq_page;
static vm_offset_t address(uint32_t pa) {
	if (pa==PIN(30)+4 && irq_page) return irq_page+0x2004;
	for (unsigned i=0;i<sizeof(maps)/sizeof(maps[0]);i++)
		if (pa>=maps[i].phys && pa-maps[i].phys<maps[i].size) return maps[i].va+pa-maps[i].phys;
	return 0;
}

/* KDP callouts run with interrupts disabled and other CPUs quiesced
 * (osfmk/kdp/kdp_callout.h). PANICLOG is dispatched before SavePanicInfo
 * (osfmk/kern/debug.c); no callback-side mapping, allocation, I2C or lock.
 * Panics that never reach this callout (including failed CPU rendezvous,
 * very early or deeply nested panics) are outside this guarantee. */
static volatile uint32_t *panic_reset;
static unsigned panic_amp_state; /* 0 reset low, 1 held/high, 2 panic latched */
static bool panic_registered;
static unsigned panic_test_enabled;
extern void debug_putc(char);
static bool amp_panic_reset(void) {
 unsigned armed=1;
 if(!panic_reset || !__atomic_compare_exchange_n(&panic_amp_state,&armed,2,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return false;
 *panic_reset=0; /* Only the reset output latch, never GPIO configuration. */
 __asm__ volatile("dsb sy":::"memory");
 return true;
}
static void amp_panic_callout(void *unused,kdp_event_t event) {
 (void)unused;
 if(event!=KDP_EVENT_PANICLOG || !amp_panic_reset())return;
 /* debug_putc only appends bounded bytes to the existing panic RAM buffer.
  * Do not use printf, native_log or the loader's log lock here. */
 static const char marker[]="audio: amp reset low (panic)\n";
 for(unsigned i=0;i<sizeof(marker)-1;i++)debug_putc(marker[i]);
}
static void amp_panic_bind(void) {
 if(panic_registered)return;
 panic_reset=(volatile uint32_t *)address(PIN(76)+4);
 kdp_register_callout(amp_panic_callout,NULL);
 panic_registered=true;
}
static void session_panic_configure(void) {
 uint32_t audio=0,request=0;
 PE_parse_boot_argn("audio",&audio,sizeof(audio));
 PE_parse_boot_argn("audio_panic_test",&request,sizeof(request));
 SP(panic_test_enabled,audio==5 && request==1);
}
static uint32_t native_read(void *ctx,uint32_t pa) { (void)ctx;return *(volatile uint32_t *)address(pa); }
static void native_write(void *ctx,uint32_t pa,uint32_t v) {
 (void)ctx;
 if(pa==PIN(76)+4 && v) {
  if(SA(session.expired) || SA(panic_amp_state)==2)return;
  /* The mapping and callback are installed before the first reset-high.
   * A panic quiesces all other CPUs before the reset callout, so no parked
   * writer can overwrite the panic reset. Panic does not resume this path. */
  if(panic_registered)SP(panic_amp_state,1);
 }
 *(volatile uint32_t *)address(pa)=v;
 if(pa==PIN(76)+4) {
  if(v && SA(session.expired))*(volatile uint32_t *)address(pa)=0;
  if(!v && panic_registered){unsigned armed=1;(void)__atomic_compare_exchange_n(&panic_amp_state,&armed,0,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED);}
 }
 __asm__ volatile("dsb sy":::"memory");
}
static uint64_t native_now(void *ctx) { uint64_t n;(void)ctx;absolutetime_to_nanoseconds(mach_absolute_time(),&n);return n/1000; }
/* Short bit-bang I2C waits must busy-spin: cpu_idle_latency is 0 on dipper,
 * so delay_for_interval() blocks and context-switches on every 3 us half-clock. */
static void native_delay(void *ctx,unsigned us) {
 (void)ctx;
 if (us <= 50) {
  uint64_t ticks, deadline;
  nanoseconds_to_absolutetime((uint64_t)us * NSEC_PER_USEC, &ticks);
  deadline = mach_absolute_time() + ticks;
  while (mach_absolute_time() < deadline) {
  }
  return;
 }
 delay_for_interval(us,NSEC_PER_USEC);
}
static void native_log(void *ctx,const char *fmt,...) {
	char line[600];va_list ap;(void)ctx;va_start(ap,fmt);vsnprintf(line,sizeof(line),fmt,ap);va_end(ap);
	for (const char *p=line;*p;p++) loader_log_putc(*p);printf("%s",line);
}
void mi8_tas_session_panic_tick(uint64_t n) {
 if(!SA(panic_test_enabled) || !panic_registered || SA(panic_amp_state)!=1)return;
 struct mi8_amp_snapshot a;mi8_tas_session_snapshot(&a);
 if(a.state!=MI8_AMP_LIVE || a.request || a.reason || a.wakes!=1 || n<a.live_start || n-a.live_start<1000000)return;
 SP(panic_test_enabled,0);
 native_log(NULL,"audio: panic hook armed\n");
 panic("audio panic test");
}
void mi8_tas2557_probe(uint64_t deadline) {
	uint64_t size=0;struct mi8_tas_result result;
	const uint8_t *fw=hakios_image_file("fw","tas2557_uCDSP_goer.bin",&size,NULL);
	if (!fw || size!=42730) { native_log(NULL,"mi8rp: 14: missing/invalid TAS2557 firmware; no hardware writes\n");return; }
	/* Permanent, aligned mappings: never ml_io_unmap with 16 KiB kernel pages. */
	for (unsigned i=0;i<sizeof(maps)/sizeof(maps[0]);i++) {
		if (!maps[i].va) maps[i].va=ml_io_map(maps[i].phys,maps[i].size);
		if (!maps[i].va) { native_log(NULL,"mi8rp: 14: MMIO mapping failed; no hardware writes\n");return; }
	}
	const struct mi8_tas_io io={NULL,native_read,native_write,native_now,native_delay,native_log};
	(void)mi8_tas2557_run(&io,fw,(size_t)size,deadline,&result);
}
void mi8_tas2557_prepare(uint64_t deadline) {
	uint64_t size=0;
	const uint8_t *fw=hakios_image_file("fw","tas2557_uCDSP_goer.bin",&size,NULL);
	for (unsigned i=0;i<sizeof(maps)/sizeof(maps[0]);i++) {
		if (!maps[i].va) maps[i].va=ml_io_map(maps[i].phys,maps[i].size);
		if (!maps[i].va) { native_log(NULL,"mi8rp: 15: MMIO mapping failed; TAS untouched\n");return; }
	}
	if (!irq_page) irq_page=ml_io_map(PIN(28),0x4000);
	if (!irq_page) { native_log(NULL,"mi8rp: 15: IRQ mapping failed; TAS untouched\n");return; }
	amp_panic_bind();
	const struct mi8_tas_io io={NULL,native_read,native_write,native_now,native_delay,native_log};
	(void)mi8_tas2557_hold(&io,fw,(size_t)size,deadline);
}
void mi8_tas2557_prepare_tone(uint64_t deadline) {
	uint64_t size=0;
	const uint8_t *fw=hakios_image_file("fw","tas2557_uCDSP_goer.bin",&size,NULL);
	for (unsigned i=0;i<sizeof(maps)/sizeof(maps[0]);i++) {
		if (!maps[i].va) maps[i].va=ml_io_map(maps[i].phys,maps[i].size);
		if (!maps[i].va) { native_log(NULL,"mi8rp: 16: MMIO mapping failed; TAS untouched\n");return; }
	}
	if (!irq_page) irq_page=ml_io_map(PIN(28),0x4000);
	if (!irq_page) { native_log(NULL,"mi8rp: 16: IRQ mapping failed; TAS untouched\n");return; }
	amp_panic_bind();
	const struct mi8_tas_io io={NULL,native_read,native_write,native_now,native_delay,native_log};
	(void)mi8_tas2557_hold_tone(&io,fw,(size_t)size,deadline);
}

void mi8_tas2557_prepare_clip(uint64_t deadline) {
	uint64_t size=0;
	const uint8_t *fw=hakios_image_file("fw","tas2557_uCDSP_goer.bin",&size,NULL);
	for (unsigned i=0;i<sizeof(maps)/sizeof(maps[0]);i++) {
		if (!maps[i].va) maps[i].va=ml_io_map(maps[i].phys,maps[i].size);
		if (!maps[i].va) { native_log(NULL,"mi8rp: 16: MMIO mapping failed; TAS untouched\n");return; }
	}
	if (!irq_page) irq_page=ml_io_map(PIN(28),0x4000);
	if (!irq_page) { native_log(NULL,"mi8rp: 16: IRQ mapping failed; TAS untouched\n");return; }
	amp_panic_bind();
	const struct mi8_tas_io io={NULL,native_read,native_write,native_now,native_delay,native_log};
	(void)mi8_tas2557_hold_clip(&io,fw,(size_t)size,deadline);
}

extern boolean_t thread_is_active(thread_t);
static thread_t session_thread;
static bool session_started;
static uint64_t session_prepare_deadline;
static void session_control_thread(void *arg,wait_result_t result) {
 (void)arg;(void)result;uint64_t size=0;
 const uint8_t *fw=hakios_image_file("fw","tas2557_uCDSP_goer.bin",&size,NULL);
 const struct mi8_tas_io io={NULL,native_read,native_write,native_now,native_delay,native_log};
 if(mi8_tas_session_prepare(&io,fw,(size_t)size,session_prepare_deadline))
  while(mi8_tas_session_tick()) delay_for_interval(2,NSEC_PER_MSEC);
 thread_terminate(current_thread());
}
bool mi8_tas_session_start(uint64_t deadline) {
 memset(&session,0,sizeof(session));SP(session.state,MI8_AMP_PREPARING);session_prepare_deadline=deadline;
 for(unsigned i=0;i<sizeof(maps)/sizeof(maps[0]);i++) {
  if(!maps[i].va)maps[i].va=ml_io_map(maps[i].phys,maps[i].size);
  if(!maps[i].va){SP(session.reason,1);SP(session.state,MI8_AMP_LATCHED_OFF);SP(session.done,1);return false;}
 }
 if(!irq_page)irq_page=ml_io_map(PIN(28),0x4000);
 if(irq_page){amp_panic_bind();session_panic_configure();}
 session_started=irq_page!=0;
 if(!irq_page || kernel_thread_start(session_control_thread,NULL,&session_thread)!=KERN_SUCCESS){SP(session.reason,1);SP(session.state,MI8_AMP_LATCHED_OFF);SP(session.done,1);return false;}
 /* Initialization only, before PCM/AFE exist; feeder never waits for wake/mute. */
 while(SA(session.state)==MI8_AMP_PREPARING && native_now(NULL)<deadline) delay_for_interval(2,NSEC_PER_MSEC);
 if(SA(session.state)==MI8_AMP_PREPARING){mi8_tas_session_expired();native_write(NULL,PIN(76)+4,0);SP(session.reset_low,(native_read(NULL,PIN(76)+4)&3)==0);return false;}
 return true;
}
bool mi8_tas_session_join(void) {
 if(!session_started || SA(session.expired))return false;
 mi8_tas_session_stop_request();uint64_t end=native_now(NULL)+300000;
 while((!SA(session.done) || (session_thread && thread_is_active(session_thread))) && native_now(NULL)<end)delay_for_interval(1,NSEC_PER_MSEC);
 if(!SA(session.done) || (session_thread && thread_is_active(session_thread))){
  mi8_tas_session_expired();native_write(NULL,PIN(76)+4,0);SP(session.reset_low,(native_read(NULL,PIN(76)+4)&3)==0);
  native_log(NULL,"audio: controller timeout FAILED; reset low; thread/resources retained until reboot\n");return false;
 }
 if(session_thread){thread_deallocate(session_thread);session_thread=NULL;}
 return SA(session.clean)!=0;
}

#endif
