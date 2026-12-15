#!/usr/bin/env python3
"""Production USB DMA admission + takeover ordering, without hardware access."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = Path(os.environ.get('USB_SOURCE', root / 'drivers/board/usb.c')).read_text()
admit = source[source.index('static bool\nusb_dma_ready'):source.index('static vm_offset_t usb_dwc')]
take = source[source.index('static bool\nud_take'):source.index('static void\nud_start_controller')]
take = source[source.index('static bool\nud_dma_span'):source.index('static void\nud_stall(')] + take
take = take.replace('__asm__ volatile ("dsb sy" ::: "memory");', '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
defines = '\n'.join(line for line in source.splitlines() if line.startswith('#define ') and not line.startswith(('#define rd(', '#define wr(')))
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
typedef uintptr_t vm_offset_t;
static uint32_t smmu[0x2000 / 4], wrapper[0x100 / 4], regs[0x10000 / 4];
static bool mapped, ensured, halt_ok, phy_ok, pipe_ok;
static unsigned reads, ensured_count, starts, event_writes, commands, cases, ep_writes, ep_configs;
static int fail_command;
static uint32_t ud_saved_hs, ud_saved_ss;
static bool ud_wrapper_changed, usb_inactive_only;
static bool ud_speed_changed, ignore_cfg;
static uint32_t ud_saved_speed;
static uint32_t arena[UD_SIZE/4], ignore_reg;
static uint64_t trb_address;
enum { EP0_SETUP };
static struct { vm_offset_t qs, dma; uint64_t dma_pa, dma_bus; unsigned evt_pos, cmd_fails, state; bool xfer_active[6]; uint8_t xfer_res[6]; } ud;
static vm_offset_t ml_io_map(uint64_t pa, size_t size) {
    assert(pa == SMMU_PA && size == SMMU_SIZE);
    return mapped ? (uintptr_t)smmu : 0;
}
static uint32_t rd(vm_offset_t base, unsigned offset) {
    if (base == (uintptr_t)smmu) { assert(offset < sizeof(smmu)); reads++; }
    else { assert(base == (uintptr_t)wrapper && offset < sizeof(wrapper)); }
    return *(uint32_t *)(base + offset);
}
static uint32_t dwc_rd(unsigned reg) { assert(reg < sizeof(regs)); return regs[reg / 4]; }
static void dwc_wr(unsigned reg, uint32_t value) {
    assert(reg < sizeof(regs));
    if (reg == DCFG) {
        assert((regs[DSTS/4] & DSTS_DEVCTRLHLT) && !event_writes && !commands);
        assert(ensured && pipe_ok && !usb_inactive_only);
        if (ignore_cfg) return;
    }
    if (reg == DALEPENA) {
        assert(regs[DSTS / 4] & DSTS_DEVCTRLHLT); ep_writes++;
    }
    if (reg == GEVNTADRLO || reg == GEVNTADRHI || reg == GEVNTSIZ) {
        assert(ensured && regs[DCFG/4] == 0x480800); event_writes++;
    }
    if (reg == ignore_reg) return;
    if (reg == DCTL) {
        if (value & DCTL_RUN_STOP) { starts++; regs[DSTS / 4] = 0; }
        else if (halt_ok) regs[DSTS / 4] = DSTS_DEVCTRLHLT;
    }
    if (reg == GEVNTCOUNT) regs[reg/4] -= value;
    else regs[reg / 4] = value;
}
static void delay(unsigned us) { (void)us; }
static void say(const char *fmt, ...) { (void)fmt; }
static bool ud_ensure_smmu_and_phy(void) { ensured = true; ensured_count++; return phy_ok; }
static bool usb_qusb2_pipe(vm_offset_t qs) {
 (void)qs; assert(regs[DSTS/4]&DSTS_DEVCTRLHLT); assert(ensured); return pipe_ok;
}
static int ud_epcmd(unsigned ep, unsigned cmd, unsigned a, unsigned b, unsigned c) {
    (void)b; (void)c;
    assert(regs[DSTS / 4] & DSTS_DEVCTRLHLT);
    if (cmd == DEPCMD_STARTTRANSFER) trb_address = (uint64_t)a << 32 | b;
    if (cmd == DEPCMD_SETEPCONFIG) {
        assert(ep < 2 && ((a >> 3) & 0x7ff) == 64); ep_configs++;
    }
    return (int)++commands == fail_command ? -1 : 0;
}
'''
tests = r'''
static void reset(bool wide) {
    memset(smmu, 0, sizeof(smmu)); memset(regs, 0, sizeof(regs)); memset(wrapper, 0, sizeof(wrapper));
    mapped = halt_ok = phy_ok = pipe_ok = true; ensured = false;
    reads = ensured_count = starts = event_writes = commands = 0;
    ep_writes = ep_configs = 0; fail_command = -1;
    ud_wrapper_changed = usb_inactive_only = false;
    ignore_cfg = ud_speed_changed = ud.xfer_active[0] = false;
    regs[DCFG/4] = 0x4808f4; regs[DEVTEN/4] = 0x277; trb_address=0;
    regs[GHWPARAMS0/4]=0x4020400a; ignore_reg=0; ud.dma=(uintptr_t)arena; ud.dma_bus=0;
    ud.qs = (uintptr_t)wrapper; ud.dma_pa = 0x140000000ULL; ud.evt_pos = 55;
    smmu[0] = (wide ? 8u : 0u) | (1u << 10); smmu[0x20 / 4] = 4;
    regs[DCTL / 4] = DCTL_RUN_STOP;
    regs[DALEPENA / 4] = 0x3f;
}
static void entry(unsigned n, bool wide, unsigned stream, unsigned mask, unsigned type, bool valid) {
    smmu[(0x800 + n * 4) / 4] = stream | mask << 16 | (!wide && valid ? 1u << 31 : 0);
    smmu[(0xc00 + n * 4) / 4] = type << 16 | (wide && valid ? 1u << 10 : 0);
}
static void expect(bool ok) { assert(usb_dma_ready() == ok); cases++; }
int main(void) {
    for (unsigned w = 0; w < 2; w++) {
        bool wide = w != 0;
        for (unsigned ok=0;ok<2;ok++) {
            reset(wide); usb_inactive_only=true; phy_ok=ok;
            entry(0, wide, USB_STREAM, 0, 1, true);
            assert(!ud_take() && ensured_count==1 && reads==0);
            assert(!event_writes && !commands && !starts && !ep_writes && regs[DALEPENA/4]==0x3f); cases++;
        }
        reset(wide); mapped = false; expect(false); assert(reads == 0);
        reset(wide); smmu[0] |= 1; expect(false);
        reset(wide); expect(false);
        reset(wide); smmu[0] &= ~(1u << 10); expect(false); /* unmatched-pass isn't qualification */
        reset(wide); smmu[0x20 / 4] = 0; expect(false);
        reset(wide); smmu[0x20 / 4] = 129; expect(false);
        for (unsigned type = 0; type < 4; type++) {
            reset(wide); entry(0, wide, USB_STREAM, 0, type, true); expect(type == 1);
        }
        reset(wide); entry(0, wide, USB_STREAM, 0, 1, false); expect(false);
        reset(wide); entry(0, wide, USB_STREAM ^ 1, 0, 1, true); expect(false);
        reset(wide); entry(0, wide, USB_STREAM ^ 1, 1, 1, true); expect(false);
        reset(wide); entry(0, wide, USB_STREAM, 1, 1, true); expect(false);
        assert(!ud_take() && !event_writes && !commands && !starts); cases++;
        reset(wide); entry(0, wide, USB_STREAM, 0, 1, true); entry(1, wide, USB_STREAM, 0, 1, true); expect(false);
        reset(wide); entry(0, wide, USB_STREAM, 0, 1, true); entry(1, wide, USB_STREAM ^ 1, 1, 0, true); expect(false);
        reset(wide); entry(0, wide, USB_STREAM, 0, 1, true); entry(3, wide, USB_STREAM ^ 1, 0, 0, true); expect(true);
        reset(wide); entry(0, wide, USB_STREAM, 0, 0, true);
        assert(!ud_take()); assert(ensured_count == 1 && event_writes == 0 && commands == 0 && starts == 0); cases++;
        assert(ud_wrapper_changed && ud_saved_hs == 0 && ud_saved_ss == 0);
        reset(wide); entry(0, wide, USB_STREAM, 0, 1, true);
        assert(ud_take()); assert(event_writes == 3 && commands == 6 && starts == 1 && ud.evt_pos == 0); cases++;
        assert(ep_configs == 2 && ep_writes == 2 && regs[DALEPENA / 4] == 3);
        assert(regs[GEVNTADRHI / 4] == 1 && regs[GEVNTADRLO / 4] == 0x40000000);
        assert(trb_address==ud.dma_bus+UD_TRB_OUT && arena[UD_TRB_OUT/4]==0x40001040);
        assert(arena[UD_TRB_OUT/4+1]==1 && arena[UD_TRB_OUT/4+2]==8);
        assert(arena[UD_TRB_OUT/4+3]==(TRBCTL_SETUP|TRB_HWO|TRB_LST|TRB_ISP_IMI|TRB_IOC));
        assert(ud_speed_changed && ud_saved_speed==4 && regs[DCFG/4]==0x480800);
        const unsigned stuck[]={DCTL,DEVTEN,DALEPENA,GEVNTCOUNT};
        for(unsigned i=0;i<4;i++) {
            reset(wide); entry(0,wide,USB_STREAM,0,1,true);
            regs[DSTS/4]=DSTS_DEVCTRLHLT; regs[GEVNTCOUNT/4]=124; ignore_reg=stuck[i];
            assert(!ud_take() && !commands && !starts);
            if(i<3) assert(!ensured && !event_writes);
            cases++;
        }
        reset(wide); entry(0,wide,USB_STREAM,0,1,true); regs[GEVNTCOUNT/4]=124;
        assert(ud_take() && !regs[GEVNTCOUNT/4] && starts==1); cases++;
        reset(wide); entry(0,wide,USB_STREAM,0,1,true); regs[DALEPENA/4]=0; ignore_reg=DALEPENA;
        assert(!ud_take() && commands==5 && !starts); cases++;
        reset(wide); entry(0,wide,USB_STREAM,0,1,true); regs[DEVTEN/4]=0; ignore_reg=DEVTEN;
        assert(!ud_take() && !commands && !starts); cases++;
        const unsigned faults[]={GEVNTADRLO,GEVNTADRHI,GEVNTSIZ};
        for (unsigned i=0;i<3;i++) {
            reset(wide); entry(0,wide,USB_STREAM,0,1,true); ignore_reg=faults[i];
            assert(!ud_take() && commands==0 && !starts); cases++;
        }
        const uint64_t invalid[]={0,1,0x1001,UINT64_MAX-4095};
        for(unsigned i=0;i<4;i++) {
            reset(wide); entry(0,wide,USB_STREAM,0,1,true); ud.dma_pa=invalid[i];
            assert(!ud_take() && !event_writes && !commands && !starts); cases++;
        }
        reset(wide); entry(0,wide,USB_STREAM,0,1,true); regs[GHWPARAMS0/4]=32u<<24;
        ud.dma_pa=0x100000000ULL-UD_SIZE+4096;
        assert(!ud_take() && !event_writes && !commands); cases++;
        ud.dma_pa-=4096; assert(ud_take() && ud.dma_bus==ud.dma_pa); cases++;
        reset(wide); regs[DSTS/4]=DSTS_DEVCTRLHLT; ud.dma_bus=0x212340000ull;
        ud_start_trb(EP_RX,UD_TRB_RX,UD_RX,UD_RX_MAX,TRBCTL_NORMAL);
        assert(commands==1 && trb_address==0x212341020ull && ud.xfer_active[EP_RX]);
        assert(arena[UD_TRB_RX/4]==0x12342000 && arena[UD_TRB_RX/4+1]==2); cases++;
        ud_start_trb(EP_RX,UD_SIZE-8,0,8,0);
        ud_start_trb(EP_RX,UD_SIZE,0,8,0);
        ud_start_trb(EP_RX,UD_TRB_RX,UD_SIZE-1,2,0);
        ud_start_trb(EP_RX,UD_TRB_RX,UINT32_MAX,2,0);
        ud_start_trb(6,UD_TRB_RX,0,1,0);
        ud.dma_bus=0; ud_start_trb(EP_RX,UD_TRB_RX,0,1,0);
        assert(commands==1 && arena[UD_TRB_RX/4]==0x12342000); cases+=6;
        reset(wide); ignore_cfg=true; entry(0,wide,USB_STREAM,0,1,true);
        assert(!ud_take() && !event_writes && !commands && !starts && ud_speed_changed); cases++;
        reset(wide); fail_command=6; entry(0,wide,USB_STREAM,0,1,true);
        assert(!ud_take() && commands==6 && !starts && !ud.xfer_active[0]); cases++;
        reset(wide); regs[DCFG/4]=0x4808f0; entry(0,wide,USB_STREAM,0,1,true);
        assert(ud_take() && !ud_speed_changed && starts==1); cases++;
        reset(wide); phy_ok = false; entry(0, wide, USB_STREAM, 0, 1, true);
        assert(!ud_take()); assert(ensured && reads == 0 && event_writes == 0 && commands == 0 && starts == 0); cases++;
        reset(wide); halt_ok = false; entry(0, wide, USB_STREAM, 0, 1, true);
        assert(!ud_take()); assert(!ensured && reads == 0 && event_writes == 0 && starts == 0); cases++;
        assert(ep_writes == 0 && regs[DALEPENA / 4] == 0x3f);
        reset(wide);pipe_ok=false;entry(0,wide,USB_STREAM,0,1,true);
        assert(!ud_take() && ensured && event_writes==0 && commands==0 && starts==0);cases++;
        for (int fail = 1; fail <= 5; fail++) {
            reset(wide); fail_command = fail; entry(0, wide, USB_STREAM, 0, 1, true);
            assert(!ud_take()); assert(commands == (unsigned)fail && starts == 0);
            assert(ep_writes == 1 && regs[DALEPENA / 4] == 0); cases++;
        }
    }
    printf("USB physical-DMA admission and takeover: %u scenarios PASS\n", cases);
}
'''
with tempfile.TemporaryDirectory(prefix='usb-dma-', dir='/tmp') as tmp:
    path = Path(tmp)
    c = path / 'test.c'
    c.write_text(defines + '\n' + harness + '\n' + admit + '\n' + take + '\n' + tests)
    for strict in (False, True):
        exe = path / ('strict' if strict else 'normal')
        flags = ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fno-omit-frame-pointer'] if strict else ['-O2']
        subprocess.run([os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        *flags, str(c), '-o', str(exe)], check=True)
        subprocess.run([str(exe)], env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
                                           UBSAN_OPTIONS='halt_on_error=1'), check=True)
