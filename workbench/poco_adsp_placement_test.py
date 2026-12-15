#!/usr/bin/env python3
"""Offline POCO ADSP cross-check: split firmware, board, DTBs and retained loader log.

POCO_ADSP_RUN selects a retained run containing boot.img, final-loader-log.txt
and root-tree/fw. No boot, compilation, firmware modification or PAS operation.
"""
import os
from pathlib import Path
import re
import struct
import sys
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[1]
RUN = Path(os.environ['POCO_ADSP_RUN'])
LIVE = Path(os.environ['POCO_ADSP_LIVE_DTB'])
sys.dont_write_bytecode = True
sys.path[:0] = [str(ROOT / 'tools'), str(ROOT / 'boot/opencore')]
import boardfile, boards  # noqa: E402
from Library.OcBootImageLib import payload_entries, stock_dtbs  # noqa: E402
from Library.OcDeviceTreeLib import parse_dtb  # noqa: E402
from Library.OcDuetLib import CONFIG, CONFIG_AT  # noqa: E402


def load_plan(fw, mdt, base, size):
    """Like adsp.c, use the supplied physical addresses, including zero-file BSS."""
    if not 52 <= len(mdt) <= 16384 or mdt[:6] != b'\x7fELF\x01\x01':
        raise ValueError('invalid ELF32 metadata')
    offset, stride, count = struct.unpack_from('<I10xHH', mdt, 28)
    end = offset + stride * count
    if (offset, stride) != (52, 32) or not 3 <= count <= 48 or end > len(mdt):
        raise ValueError('invalid program table')
    headers = list(struct.iter_unpack('<8I', mdt[offset:end]))
    hashes = [h[4] for h in headers if (h[6] >> 24) & 7 == 2]
    if headers[0][4] != end or hashes != [len(mdt) - end] or not hashes[0]:
        raise ValueError('invalid packed metadata')
    loads = []
    for i, (kind, _, _, pa, filesz, memsz, flags, _) in enumerate(headers):
        if kind != 1 or (flags >> 24) & 7 == 2 or not memsz:
            continue
        if filesz > memsz or pa % 8 or pa < base or pa + memsz > base + size:
            raise ValueError(f'load {i} outside ADSP or invalid sizes/alignment')
        if filesz and (fw / f'adsp.b{i:02d}').stat().st_size != filesz:
            raise ValueError(f'wrong split file length for load {i}')
        loads.append((pa, pa + memsz, filesz))
    loads.sort()
    if not loads or loads[0][0] != base or any(a[1] > b[0] for a, b in zip(loads, loads[1:])):
        raise ValueError('missing base or overlapping loads')
    return loads


class Placement(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        path = ROOT / 'arch/arm64/boot/dts/beryllium/board.dts'
        board = boardfile.parse(path.read_text(), boards.BOARD_SCHEMA)
        adsp = board['adsp']
        cls.base, cls.size = adsp['memory'], adsp['memory_size']
        cls.remote = board['remoteproc_memory']
        cls.fw = RUN / 'root-tree' / adsp['firmware']
        cls.mdt = (cls.fw / 'adsp.mdt').read_bytes()
        cls.boot = (RUN / 'boot.img').read_bytes()

    def disjoint(self, label, start, size):
        self.assertTrue(0 < start < start + size <= 1 << 64, label)
        self.assertTrue(start + size <= self.base or start >= self.base + self.size,
                        f'{label} overlaps ADSP: {start:#x}+{size:#x}')

    def test_firmware(self):
        self.assertEqual((self.base, self.size), (self.remote['adsp'], self.remote['adsp_size']))
        for name in ('wlan_msa', 'mpss', 'mba', 'rmtfs'):
            self.disjoint(name, self.remote[name], self.remote[name + '_size'])
        plan = load_plan(self.fw, self.mdt, self.base, self.size)
        high = plan[-1][1]
        self.assertEqual((high + 4095) & ~4095, self.base + self.size)
        self.assertEqual(high, self.remote['wlan_msa'])
        print(f'{len(plan)} loads; {sum(p[2] for p in plan)} file bytes; '
              f'ADSP [{self.base:#x},{high:#x}), PAS span {self.size:#x}; '
              f'last load {high - plan[-1][0]:#x} bytes ({plan[-1][2]} from file)')

    def test_short_reservations(self):
        for size in (26 << 20, self.size - 4096, self.size - 1):
            with self.subTest(size=size), self.assertRaisesRegex(ValueError, 'outside ADSP'):
                load_plan(self.fw, self.mdt, self.base, size)

    def check_tree(self, blob):
        tree = parse_dtb(blob)
        reserved = tree.child('reserved-memory')
        self.assertEqual((reserved.cell('#address-cells'), reserved.cell('#size-cells')), (2, 2))
        # Some downstream unit-address suffixes are stale. Follow the LPASS
        # phandle and use reg for both the ADSP and its neighbours.
        refs = tree.find('/soc/qcom,lpass').cells('memory-region')
        self.assertEqual(len(refs), 1)
        matches = [n for n in reserved.children if n.cell('phandle') == refs[0]]
        self.assertEqual(len(matches), 1)
        adsp = matches[0]
        self.assertTrue(adsp.enabled() and 'no-map' in adsp.props)
        self.assertEqual(adsp.regs(), [(self.base, self.size)])
        for name, key in [('wlan_fw_region', 'wlan_msa'), ('modem_region', 'mpss')]:
            node = reserved.find(name)
            self.assertIn('no-map', node.props)
            self.assertEqual(node.regs(), [(self.remote[key], self.remote[key + '_size'])])
        for node in reserved.children:
            if node is not adsp:
                for start, size in node.regs():
                    if size:
                        self.disjoint(node.name, start, size)

    def test_reservations(self):
        bundle = stock_dtbs(self.boot)
        at = count = 0
        while at < len(bundle):
            size = struct.unpack_from('>I', bundle, at + 4)[0]
            self.assertTrue(40 <= size <= len(bundle) - at)
            self.check_tree(bundle[at:at + size])
            at += size
            count += 1
        self.assertEqual(count, 5)
        self.check_tree(LIVE.read_bytes())
        print(f'{count} embedded DTBs + captured Android DTB: LPASS and no-map ranges match')

    def test_recorded_placement(self):
        log = (RUN / 'final-loader-log.txt').read_text(errors='replace')

        def fields(pattern):
            found = re.findall(pattern, log, re.M)
            self.assertEqual(len(found), 1, pattern)
            return [int(v, 16) for v in (found if isinstance(found[0], str) else found[0])]

        self.assertIn('platform beryllium', log)
        window, length = fields(r'^phys window (\w+) size (\w+), claim status 0$')
        dma, = fields(r'^low DMA memory (\w+)$')
        args = re.search(r'^cmdline: .*?lowdma=0x(\w+) lowdma_mb=(\d+)\b', log, re.M)
        self.assertIsNotNone(args)
        self.assertEqual(dma, int(args[1], 16))
        dma_size = int(args[2]) << 20
        self.disjoint('XNU', window, length)
        self.disjoint('low DMA', dma, dma_size)

        # image= is loader.efi's __ImageBase, not ABL's OpenDuet address.
        page = struct.unpack_from('<I', self.boot, 36)[0]
        flat = zlib.decompress(self.boot[page:], 31)
        config = CONFIG.unpack_from(flat, CONFIG_AT)
        self.assertEqual(config[:2], (b'ODCF', 1))
        offset, payload, capacity = config[2:5]
        self.disjoint('configured payload area', payload, capacity)
        self.assertLessEqual(len(flat) - offset, capacity)
        loader = dict(payload_entries(flat[offset:]))['loader.efi']
        self.assertEqual(fields(r"^payload entry 'loader.efi' size (\w+)$"), [len(loader)])
        pe = struct.unpack_from('<I', loader, 60)[0]
        self.assertEqual(loader[pe:pe + 4], b'PE\0\0')
        image_size = struct.unpack_from('<I', loader, pe + 24 + 56)[0]
        image, = fields(r'^CurrentEL=.* image=(\w+)$')
        self.disjoint('loader.efi', image, (image_size + 4095) & ~4095)
        print(f'XNU {window:#x}+{length:#x}, low DMA {dma:#x}+{dma_size:#x}, '
              f'loader.efi {image:#x}+{image_size:#x}, configured payload {payload:#x}+{capacity:#x}: clear')
        print('Unverified: ABL placement of OpenDuet and original FDT; no PAS or clock qualification.')


if __name__ == '__main__':
    unittest.main()
