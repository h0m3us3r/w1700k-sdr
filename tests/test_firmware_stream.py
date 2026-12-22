# SPDX-License-Identifier: MIT
"""The stream firmware's packing schedules: the table stream/blob.py generates against the
RADIO_PACKING_* codes the host sends, and stream.h's helpers built natively (tests/stream_sched.c)
against that table: every chunk's role, its index among its packer's chunks and its buffer."""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'firmware'))
sys.path.insert(0, str(ROOT / 'host'))

import host_fake  # noqa: E402
from stream import blob  # noqa: E402
from w1700k import stream as host_stream, wm  # noqa: E402

CC = shutil.which('cc')
POOL, RING, CHUNK, PACKED = 0xE0400000, 0x100000, 8192, 7168      # mcu_map.h, layout.h, iq_format.h
WA_NBUF, WM_NBUF = 3, 4                                           # probe_page.h *_PACKBUF_COUNT


class Table(unittest.TestCase):
    def test_codes(self):
        """A packing's index in blob.PACKINGS is its RADIO_PACKING_* code, and the host's."""
        h = host_fake.header_defines(ROOT / 'firmware' / 'radio' / 'radio_cmd.h')
        names = [p.name for p in blob.PACKINGS]
        self.assertEqual([h[f'RADIO_PACKING_{n.upper()}'] for n in names], list(range(len(names))))
        self.assertEqual(h['RADIO_PACKINGS'], len(names))
        self.assertEqual(wm.RADIO_PACKING, {n: i for i, n in enumerate(names)})
        self.assertEqual({p.name: (p.wa + p.wm) / blob.PERIOD for p in blob.PACKINGS}, host_stream.PACKED_SHARE)

    def test_schedules(self):
        """Each packer's positions are disjoint, spread evenly and numbered in order."""
        for packing in blob.PACKINGS:
            wa_mask, wm_mask, slots = blob.schedule(packing)
            self.assertEqual(wa_mask & wm_mask, 0, packing.name)
            self.assertEqual((bin(wa_mask).count('1'), bin(wm_mask).count('1')), (packing.wa, packing.wm))
            for mask in (wa_mask, wm_mask):
                at = [i for i in range(blob.PERIOD) if mask >> i & 1]
                self.assertEqual([slots[i] for i in at], list(range(len(at))), packing.name)
                if at:
                    gaps = {(b - a) % blob.PERIOD or blob.PERIOD for a, b in zip(at, at[1:] + at[:1])}
                    # Shares that are not equal take their places among the same positions, so
                    # a packer's steps differ by one more; split16's by two more (its WA has two
                    # neighbours in a row twice a period: see test_split16_has_the_radio_take_more).
                    allowed = 1 if packing.wa == packing.wm else 3 if packing is blob.SPLIT16 else 2
                    self.assertLessEqual(max(gaps) - min(gaps), allowed, f'{packing.name}: spread as evenly as it goes')
        self.assertEqual(blob.schedule(blob.RAW)[:2], (0, 0))
        wa_mask, wm_mask, _ = blob.schedule(blob.HALF)
        # Which chunks are packed is what the SoC and the host go by: every other one, as always.
        self.assertEqual(wa_mask | wm_mask, 0x55555555, 'half packs every other chunk')
        self.assertEqual((wa_mask, wm_mask), (0x51114444, 0x04441111), 'half: 9 chunks of 32 for the WA, 7 for the WM')
        self.assertEqual((blob.HALF.wa, blob.HALF.wm), (9, 7), 'the WM has the stream to publish and control to run besides')
        wa_mask, wm_mask, _ = blob.schedule(blob.FULL)
        self.assertEqual(wa_mask | wm_mask, (1 << blob.PERIOD) - 1, 'full packs every chunk')
        self.assertEqual((wa_mask, wm_mask), (0xAAAAAAAA, 0x55555555), 'the packers alternate')
        wa_mask, wm_mask, _ = blob.schedule(blob.SPLIT)
        self.assertEqual((wa_mask, wm_mask), (0x52494912, 0x09121249), 'split: 11 chunks of 32 for the WA, 9 for the WM')
        # Which chunks the radio reduces is what the SoC and the host go by, and it is what it was
        # with 5 of 16 each: 10 of every 16, in the same places.
        self.assertEqual(wa_mask | wm_mask, 0x5B5B5B5B, 'split: the same 10 of every 16, 6 left raw for the SoC')
        self.assertEqual((blob.SPLIT.wa, blob.SPLIT.wm), (11, 9), 'the WM has the stream to publish and control to run besides')
        self.assertTrue(blob.SPLIT.reduce and not any(p.reduce for p in (blob.RAW, blob.HALF, blob.FULL)))

    def test_split16_has_the_radio_take_more(self):
        """split16 reduces at 8 bits of I and of Q (reduce16.S), which costs the radio's cores less
        than 7 do: the WA takes 12 of every 32 chunks and the WM 10, 22 in all, and the SoC the 10
        between. A 13th for the WA, or an 11th for the WM, overran. The turns are dealt as for every
        schedule, which gives the WA chunks 13 and 14 (and 29 and 30) in a row; dealt so that neither
        packer ever has two in a row, the WA's chunks cost it some 400 cycles more each and it
        overran in 8 of 9 streams [measured on a W1700K with the firmware of the branch this
        schedule was brought over from]. So the masks are held to what was measured."""
        self.assertEqual(''.join('A' if blob.schedule(blob.SPLIT16)[0] >> k & 1 else
                                 'M' if blob.schedule(blob.SPLIT16)[1] >> k & 1 else '.' for k in range(16)),
                         'MAM.AM.AM.AM.AA.')
        wa_mask, wm_mask, _ = blob.schedule(blob.SPLIT16)
        self.assertEqual((blob.SPLIT16.wa, blob.SPLIT16.wm, blob.SPLIT16.reduce), (12, 10, 2))
        self.assertEqual((wa_mask, wm_mask), (0x64926492, 0x09250925))
        self.assertEqual(wa_mask | wm_mask, 0x6DB76DB7, 'the same 11 of every 16, 5 left raw for the SoC')
        self.assertEqual(blob.PACKINGS.index(blob.SPLIT16), 4, 'after the ones that had their codes before it')
        self.assertEqual(blob.schedule(blob.SPLIT)[:2], (0x52494912, 0x09121249), 'split is what it was')

    def test_defines(self):
        defines = blob.schedule_defines()
        self.assertEqual(defines['PERIOD'], '32u')
        self.assertEqual(defines['SCHEDULES'].count('{'), 2 * len(blob.PACKINGS))


@unittest.skipUnless(CC, 'a C compiler is needed to build stream.h natively')
class Helpers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp, 'stream_sched')
            defines = [f'-D{k}={v}' for k, v in blob.schedule_defines().items()]
            subprocess.run([CC, '-std=gnu11', '-O1', '-Wall', '-Werror', '-Wno-unused-function',
                            '-Wno-int-to-pointer-cast', f'-I{ROOT / "include"}', f'-I{ROOT / "firmware" / "stream"}',
                            *defines, str(ROOT / 'tests' / 'stream_sched.c'), '-o', str(exe)], check=True)
            lines = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.splitlines()
        cls.rows = [tuple(int(v, 0) for v in line.split()) for line in lines if not line.startswith('first')]
        cls.first = {int(p): (int(wa), int(wm)) for _, p, wa, wm in (l.split() for l in lines if l.startswith('first'))}

    def test_roles_and_indices(self):
        for code, packing in enumerate(blob.PACKINGS):
            wa_mask, wm_mask, slots = blob.schedule(packing)
            rows = [r for r in self.rows if r[0] == code]
            self.assertEqual(len(rows), 4 * blob.PERIOD)
            for _, k, role, index, address in rows:
                bit = 1 << k % blob.PERIOD
                want = 2 if wa_mask & bit else 1 if wm_mask & bit else 0
                self.assertEqual(role, want, (packing.name, k))
                if role:
                    n = packing.wa if role == 2 else packing.wm
                    self.assertEqual(index, k // blob.PERIOD * n + slots[k % blob.PERIOD], (packing.name, k))
                else:
                    self.assertEqual(address, POOL + k * CHUNK % RING, 'a raw chunk goes out of the capture ring')
            if wa_mask:
                self.assertEqual(self.first[code][0], min(i for i in range(blob.PERIOD) if wa_mask >> i & 1))
            if wm_mask:
                self.assertEqual(self.first[code][1], min(i for i in range(blob.PERIOD) if wm_mask >> i & 1))

    def test_buffers_cycle(self):
        """A packer's chunks take its buffers in turn: a buffer comes round again only after the
        packer's whole set, and no buffer overlaps another or the capture ring."""
        for code, packing in enumerate(blob.PACKINGS):
            for role, count in ((2, WA_NBUF), (1, WM_NBUF)):
                used = [(index, address) for p, _, r, index, address in self.rows if p == code and r == role]
                if not used:
                    continue
                self.assertEqual([i for i, _ in used], list(range(len(used))), 'indices run on from 0')
                addresses = [a for _, a in used]
                self.assertEqual(len(set(addresses)), count, packing.name)
                for i, address in enumerate(addresses):
                    self.assertEqual(address, addresses[i % count], (packing.name, role, i))
                spans = sorted(set(addresses))
                for a, b in zip(spans, spans[1:]):
                    self.assertGreaterEqual(b - a, PACKED, 'buffers do not overlap')
                self.assertFalse(any(POOL <= a < POOL + RING for a in spans))


if __name__ == '__main__':
    unittest.main()
