#!/usr/bin/env python3
"""Ensure the imported SNOC fixture catches deliberate source-copy regressions."""
import signal
import subprocess

from lx_snoc_import_test import MODES, ce, code, compiled, function, linux, rx


# Change one guard in the assembled translation unit. Require the specific
# invariant to fail, even if a different assertion also aborts the process.
refill = 'ath10k_htt_rx_ring_refill'
receive = '_ath10k_ce_completed_recv_next_nolock_64'
MUTANTS = {
    'ce-inherit-source': ('ce-init-src-busy', 'src_ring->nentries || read >= nentries || read != write',
                          'src_ring->nentries || read >= nentries', 'err == -EIO && !programmed && desc[3].addr == 0xabcd'),
    'ce-inherit-dest': ('ce-init-dst-range', 'dest_ring->nentries || read >= nentries || read != write',
                        'dest_ring->nentries || read != write', 'err == -EIO && !programmed && desc[3].addr == 0xabcd'),
    'ce-hardware-credit': ('ce-htc', 'sw_index = src_ring->sw_index;\n\n\tif (unlikely(CE_RING_DELTA',
                           'sw_index = ath10k_ce_src_ring_read_index_from_ddr(ar, ce_state->id);\n\n\tif (unlikely(CE_RING_DELTA',
                           'send_cmd(p, next) == -ENOSR'),
    'ce-retain-rx': ('ce-rx', function(ce, receive), function((linux / 'ce.c').read_text(), receive),
                     '!r->per_transfer_context[0] && !r->per_transfer_context[1]'),
    'ce-past-producer': ('ce-invalid', 'CE_RING_DELTA(nentries_mask, sw_index, src_ring->write_index)',
                         'nentries_mask', 'err == (read_index == UINT32_MAX ? -ENODEV : -EIO) && !ctx'),
    'ce-mask-ddr': ('ce-ddr-invalid', 'if (read_index > nentries_mask ||', 'if (false ||',
                    'err == (read_index == UINT32_MAX ? -ENODEV : -EIO) && !ctx'),
    'ce-rollback': ('ce-htt', 'src_ring->write_index--;', '/* lost rollback */',
                    'doorbells == 1 && r->write_index == 2 && !lease(b)->length && !idr_find(&ar->htt.pending_tx, 1)'),
    'ce-publish': ('ce-htt', 'dma_wmb(); /* publish the whole gather before the doorbell */', '',
                   'barriers == doorbells + 1'),
    'ce-startup': ('rri-full', 'if (!ath10k_ce_priv(ar)->vaddr_rri) {', 'if (false) {',
                   'mission && ce.vaddr_rri'),
    'rri-inherited': ('rri-busy', 'read >= count || read != write ||',
                      'read >= count || write >= count ||', '!writes'),
    'rri-marker': ('rri-success', 'WRITE_ONCE(ce->vaddr_rri[i], ~0U);',
                   'WRITE_ONCE(ce->vaddr_rri[i], 0);',
                   '!err && interrupts == 1 && !power_offs && lx_pool_dma_available()'),
    'rri-publish': ('rri-success', 'dma_wmb();\n\tath10k_snoc_write32(ar, regs->ce_rri_low',
                    'ath10k_snoc_write32(ar, regs->ce_rri_low', 'barriers == 1 && !bases'),
    'rri-timeout': ('rri-timeout', 'if (value != CE_DDR_RRI_MASK) {', 'if (true) {',
                    'err == -ETIMEDOUT && ticks == 100 && writes == 3'),
    'rri-recheck': ('rri-moved', 'ret = ath10k_snoc_check_pipes(ar, indices, true, false);',
                    'ret = 0;', '!programmed && first_desc->addr == 0xabcd && last_desc->addr == 0xabcd'),
    'rri-final': ('rri-final', 'return ath10k_snoc_check_pipes(ar, indices, true, true);',
                  'return 0;', '!interrupts'),
    'recovery-retirement': ('rri-recovery', 'else\n\t\tlx_ath10k_wlan_retire();', '',
                            '!lx_pool_dma_available()'),
    'tx-lease': ('ordinary', 'tx->cb.paddr, tx->dma_len, DMA_TO_DEVICE',
                 'tx->cb.paddr, skb->len, DMA_TO_DEVICE', '!lease(s->skb)->length'),
    'partial-rx-refill': ('ordinary', function(rx, refill),
                          function((linux / 'htt_rx.c').read_text(), refill),
                          'ath10k_htt_rx_ring_refill(ar) == -ENOMEM && r->fill_cnt == 1'),
    'napi-retirement': ('ordinary', 'if (active) lx_pool_retire_dma();', '(void)active;',
                        '!bus.napi_enabled && !bus.pending && !lx_pool_dma_available()'),
    'wmi-ownership': ('ordinary', 'if (pkt_addr && pkt_addr->vaddr == msdu)', 'if (pkt_addr)',
                      'idr_find(&ar->wmi.mgmt_pending_tx, 0) == first'),
}


def main():
    for mode in MODES:
        with compiled(code, mode) as exe:
            for case in sorted({spec[0] for spec in MUTANTS.values()}):
                subprocess.run([exe, case], cwd=exe.parent, timeout=10, check=True)
        for name, (case, old, new, expected) in MUTANTS.items():
            if code.count(old) != 1 or old == new:
                raise SystemExit(f'{name} needs a unique source change')
            with compiled(code.replace(old, new), mode) as exe:
                result = subprocess.run([exe, case], cwd=exe.parent, timeout=10,
                                        stderr=subprocess.PIPE, text=True)
            if result.returncode != -signal.SIGABRT or f"`{expected}'" not in result.stderr:
                raise SystemExit(f'{name} ({case}, {mode}) expected assertion {expected!r}, '
                                 f'got status {result.returncode}\n{result.stderr}')
            print(f'{name} ({case}, {mode}) caught by {expected}', flush=True)
        print(f'SNOC {len(MUTANTS)} source-copy controls PASS ({mode})')


if __name__ == '__main__':
    main()
