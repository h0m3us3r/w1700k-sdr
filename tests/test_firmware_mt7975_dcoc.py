# SPDX-License-Identifier: MIT
"""The W1701K's MT7975 (die 0, band 0) RX DC-offset calibration on the host: firmware/radio/dcoc.c's
MT7975 path (hw/adie/mt7975_dcoc.h) built with the rest of the radio code and the free-running HAL
mock, driven by tests/radio_smoke.c at stage ON from die 0's measured power-on image, as
test_firmware_radio.MT7975Stages drives the stages.

The DCOC's die-0 accesses are held to tests/data/mt7975/dcoc*.expect, MediaTek's sequence from the
stock WM's code with the port's deviations applied explicitly (generated outside the repository by
research/mt7975-plan/dcoc/gen_dcoc.py from the decode's oracle, not from our code). Nothing of it has
run on a unit.
"""
import subprocess
import tempfile
import unittest
from collections import Counter
from pathlib import Path

import test_firmware_radio as radio_tests

ROOT = radio_tests.ROOT
DATA = radio_tests.DATA
CC = radio_tests.CC
MT7975_INIT, MT7975_ON = radio_tests.MT7975_INIT, radio_tests.MT7975_ON
RADIO_ERR_ARG, RADIO_ERR_HW = radio_tests.RADIO_ERR_ARG, radio_tests.RADIO_ERR_HW
HAL_FAIL_STATE = radio_tests.HAL_FAIL_STATE
EE_DCOC_OFF = 0x1AE                      # adie.h ADIE_DCOC_EE_OFF: [1] the fine item off, [0] the coarse one
TX_BITS = 0x01F80004 | 1 << 28 | 1 << 29  # rfmodes.h ADIE_CHAIN_EN_TX_MASK | TXDET_B | TXDET_A
ARB_SCR = ('820e3000', '820f3000', '830e3000')


def expected(name):
    return radio_tests.expected(name)


def die0(lines):
    return radio_tests.die0(lines)


def fields(line):
    """(kind, k, index, value) of a die-0 line."""
    f = line.split()
    return f[0], int(f[2], 16), int(f[3], 16), int(f[4], 16)


@unittest.skipUnless(CC, 'a native C compiler (cc) is needed')
class MT7975Dcoc(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        cls.binary = tmp / 'radio_smoke'
        subprocess.run(
            [CC, '-std=c11', '-O2', '-Wall', '-Werror', '-fcommon', f'-I{ROOT / "include"}', f'-I{radio_tests.RADIO}',
             '-o', str(cls.binary), str(ROOT / 'tests' / 'radio_smoke.c'), *map(str, radio_tests.SOURCES),
             str(radio_tests.RADIO / 'tests' / 'mock.c')], check=True)
        cls.eeproms = {}
        for off in (0, 1, 2, 3):
            ee = bytearray(radio_tests.synthetic_eeprom_w1701k())
            ee[EE_DCOC_OFF] = off
            cls.eeproms[off] = tmp / f'eeprom-w1701k-{off}.bin'
            cls.eeproms[off].write_bytes(ee)
        cls.runs = {}

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_(self, mode, stage=MT7975_ON, off=0, por=None):
        key = (mode, stage, off, por)
        if key not in self.runs:
            env = dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_MT7975=str(stage), RADIO_SMOKE_EFUSE=radio_tests.EFUSE_RUN,
                       RADIO_SMOKE_DIE0_POR=str(por or DATA / 'die0-por.txt'))
            self.runs[key] = radio_tests.RadioCode.load.__func__(self, mode, self.eeproms[off], **env)
        return self.runs[key]

    def segments(self, run, name, arg):
        return [lines for n, a, lines in run['segments'] if (n, a) == (name, arg)]

    def results(self, run, name, arg):
        return [r for r in run['results'] if (r['name'], r['arg']) == (name, arg)]

    def assert_mediateks(self, lines, want, what):
        """The die-0 accesses of lines are want's exactly, in order, and want's D-die writes ('W
        addr value mask') appear among the D-die writes in that order, at their places between the
        die-0 accesses (MT7975Stages.assert_mediateks)."""
        at = 0
        for line in lines:
            f = line.split()
            if line.startswith(('AR 0 ', 'AW 0 ')):
                self.assertLess(at, len(want), f'{what}: more die-0 accesses than MediaTek\'s: {line}')
                self.assertEqual(line, want[at], f'{what}: access {at}')
                at += 1
            elif f[0] == 'W' and at < len(want) and want[at].startswith('W '):
                addr, value, mask = (int(x, 16) for x in want[at].split()[1:])
                if int(f[1], 16) == addr and int(f[2], 16) & mask == value:
                    at += 1
        self.assertEqual(at, len(want), f'{what}: stopped at {want[at] if at < len(want) else None}')

    def accesses(self, run):
        return [line for _, _, lines in run['segments'] for line in lines]

    # --- MediaTek's sequence ---

    def test_the_dcoc_step_and_command_are_mediateks(self):
        """After SETUP band 0 without its DCOC: the DCOC step, and the DCOC command after RATE to
        BW40 and back, are MediaTek's fine and coarse items on k 0..3, access for access (the RATEs
        leave the state the DCOC reads as SETUP did); each succeeds with no failure recorded."""
        run = self.run_('steps')
        segs = self.segments(run, 'dcoc', 0)
        self.assertEqual(len(segs), 2)
        for i, lines in enumerate(segs):
            self.assert_mediateks(lines, expected('dcoc'), f'dcoc {i}')
        for r in self.results(run, 'dcoc', 0):
            self.assertEqual((r['res'], r['fail']), (0, (0, 0, 0)), r)

    def test_setup_ends_with_its_dcoc(self):
        """SETUP band 0 (commands): MediaTek's channel set and synthesizer, then the DCOC as the
        step makes it; the DCOC command after the RATEs the same; every command succeeds."""
        run = self.run_('commands')
        (setup,) = self.segments(run, 'setup', 0)
        self.assert_mediateks(setup, expected('setup') + expected('dcoc'), 'setup with its DCOC')
        (dcoc,) = self.segments(run, 'dcoc', 0)
        self.assert_mediateks(dcoc, expected('dcoc'), 'dcoc command')
        for r in run['results']:
            self.assertEqual((r['res'], r['fail']), (0, (0, 0, 0)), r)
        self.assertTrue(run['tail'].startswith('OK '), run['tail'])

    def test_setup_with_no_dcoc_leaves_it_out(self):
        """RADIO_CHAN_NO_DCOC (the steps run's SETUPs): band 0's SETUP is the channel set and the
        synthesizer alone."""
        run = self.run_('steps')
        (setup,) = self.segments(run, 'setup', 0)
        self.assertEqual(die0(setup), [line for line in expected('setup') if line.startswith('A')])

    def test_the_eeprom_turns_either_item_off(self):
        """EEPROM 0x1ae [1] leaves the fine item out, [0] the coarse one, both: nothing, as on the
        other dies; the save is made once per chain either way."""
        for off, name in ((1, 'dcoc-fine'), (2, 'dcoc-step')):
            for mode in ('steps', 'commands'):
                run = self.run_(mode, off=off)
                for lines in self.segments(run, 'dcoc', 0):
                    self.assert_mediateks(lines, expected(name), f'{name} {mode}')
        for mode in ('steps', 'commands'):
            run = self.run_(mode, off=3)
            for lines in self.segments(run, 'dcoc', 0):
                self.assertEqual([line for line in lines if line.startswith('A')], [], mode)
            for r in self.results(run, 'dcoc', 0):
                self.assertEqual((r['res'], r['fail']), (0, (0, 0, 0)), r)

    def test_below_on_dcoc_of_band_0_is_refused(self):
        """Stage INIT: band 0 is still off, so its DCOC step and command are a bad argument and
        reach nothing."""
        run = self.run_('steps', MT7975_INIT)
        for r in self.results(run, 'dcoc', 0):
            self.assertEqual((r['res'], r['fail']), (RADIO_ERR_ARG, (0, 0, 0)), r)
        for lines in self.segments(run, 'dcoc', 0):
            self.assertEqual(lines, [])

    # --- what it writes ---

    def test_every_register_it_writes_is_put_back(self):
        """Each register the DCOC writes is read first (the save) and ends with the value read:
        the chain-state words included, given back as they were (0 and 0)."""
        for mode, off in (('steps', 0), ('commands', 0), ('steps', 1), ('steps', 2)):
            for lines in self.segments(self.run_(mode, off=off), 'dcoc', 0):
                first, last = {}, {}
                for kind, k, idx, value in map(fields, die0(lines)):
                    if kind == 'AR':
                        first.setdefault((k, idx), value)
                    else:
                        self.assertIn((k, idx), first, f'written before it was saved: k {k} {idx:#x}')
                        last[(k, idx)] = value
                self.assertTrue(last)
                self.assertEqual({key: last[key] for key in last}, {key: first[key] for key in last}, (mode, off))
                self.assertEqual({last[(k, 0x1E4)] for k in range(4)} | {last[(k, 0x1E8)] for k in range(4)}, {0})

    def test_it_takes_the_chains_with_the_receive_states_alone(self):
        """The chain-state words get MediaTek's receive states (fine: 0x8003fbcb, coarse: 0x0003fbcb;
        on k 1..3 with [7:6] cleared), the override [31], and back 0: no transmit bit, never the
        transmit template 0x1d8 or another state word."""
        lines = die0(self.segments(self.run_('steps'), 'dcoc', 0)[0])
        states = Counter((k, idx, value) for kind, k, idx, value in map(fields, lines)
                         if kind == 'AW' and (0x1D4 <= idx <= 0x1E8 or idx == 0x250))
        want = {(0, 0x1E4, 0x8003FBCB), (0, 0x1E4, 0x0003FBCB)}
        for k in (1, 2, 3):
            want |= {(k, 0x1E4, 0x8003FBCB), (k, 0x1E4, 0x8003FB0B), (k, 0x1E4, 0x0003FBCB), (k, 0x1E4, 0x0003FB0B)}
        want |= {(k, 0x1E8, 0x80000000) for k in range(4)} | {(k, i, 0) for k in range(4) for i in (0x1E4, 0x1E8)}
        self.assertEqual(set(states), want)

    def test_nothing_of_it_can_transmit_or_reach_a_hazard(self):
        """In every run at stage ON, and in the DCOC's segments in particular: the MAC's transmit
        disabled in every ARB_SCR word written; no die-0 chain-state word written with a transmit
        bit, nor 0x1d8 but RF init's template; no die-0 index unaligned, no bank above k 3, nothing
        of TOP 0x200..0x2ff but the TOP init's two writes; and the DCOC itself writes no TOP word
        (TOP 0x070 included) and reads none."""
        for mode in ('steps', 'commands'):
            for off in (0, 1, 2):
                run = self.run_(mode, off=off)
                for line in self.accesses(run):
                    f = line.split()
                    if f[0] == 'W' and f[1] in ARB_SCR:
                        self.assertTrue(int(f[2], 16) & 0x100, line)
                    if not line.startswith(('AR 0 ', 'AW 0 ')):
                        continue
                    kind, k, idx, value = fields(line)
                    self.assertTrue(k <= 3 or k == 15, line)
                    self.assertEqual(idx % 4, 0, line)
                    if k == 15 and 0x200 <= idx <= 0x2FF:
                        self.assertIn(line, ('AW 0 f 2c4 00000000', 'AW 0 f 2c8 00000072'))
                    if kind == 'AW' and k <= 3 and (0x1D4 <= idx <= 0x1E8 or idx == 0x250):
                        if idx == 0x1D8:
                            self.assertEqual(value, 0x01F823C5, line)
                        elif (idx, value) not in ((0x1D4, 0x001023C5), (0x1DC, 0x0013FBCB)):
                            self.assertFalse(value & TX_BITS, line)
                for lines in self.segments(run, 'dcoc', 0):
                    dcoc = die0(lines)
                    self.assertTrue(dcoc or off == 3)
                    self.assertFalse([line for line in dcoc if line.split()[2] == 'f'], 'no TOP word')
                    self.assertFalse([line for line in dcoc if line.split()[3] == '1d8'])

    def test_its_fine_codes_are_checked_where_the_die_keeps_them(self):
        """The fine item's result rows read after its body where this die keeps them (the MT7976's
        rows at 0x9a0 + 4 (i - 0x8e0), found on the unit), in MediaTek's row order, and checked as
        on the other dies: a code outside 0x18..0x68 sets the chain's DCOC_FAIL_FINE bit in
        dcoc_fail[0] and writes nothing (MediaTek's defaults go to the MT7976's indices here); in
        range, as at power-on, dcoc_fail[0] is 0. Nothing of the coarse item is checked."""
        rows = [0x9A8, 0x9C0, 0x9A4, 0x9BC, 0x9A0, 0x9B8]
        for line in die0(self.segments(self.run_('steps'), 'dcoc', 0)[0]):
            kind, k, idx, value = fields(line)
            self.assertFalse(kind == 'AW' and idx in rows, line)
        reads = [fields(line)[1:3] for line in die0(self.segments(self.run_('steps'), 'dcoc', 0)[0])
                 if fields(line)[0] == 'AR' and fields(line)[2] in rows]
        self.assertEqual(reads, [(k, i) for k in range(4) for i in rows], 'each chain once, after its fine body')
        self.assertEqual(self.results(self.run_('steps'), 'dcoc', 0)[0]['dcoc_fail'], (0, 0, 0))
        por = Path(self.tmp.name) / 'die0-por-code.txt'
        por.write_text((DATA / 'die0-por.txt').read_text() + '2 9a4 40407f40\n')
        run = self.run_('steps', por=por)
        first = self.results(run, 'dcoc', 0)[0]
        self.assertEqual((first['res'], first['dcoc_fail'][0]), (0, 1 << 2 * 2), 'chain 2, the fine item')
        self.assertFalse([line for line in die0(self.segments(run, 'dcoc', 0)[0])
                          if fields(line)[0] == 'AW' and fields(line)[2] in rows])
        off = self.run_('steps', off=1, por=por)                      # the coarse item off: the same
        self.assertEqual(self.results(off, 'dcoc', 0)[0]['dcoc_fail'][0], 1 << 4)
        fine_off = self.run_('steps', off=2, por=por)                 # the fine item off: nothing checked
        self.assertEqual(self.results(fine_off, 'dcoc', 0)[0]['dcoc_fail'][0], 0)

    def test_a_chain_found_with_a_transmit_bit_is_not_touched(self):
        """Ours: should a chain-state word hold a transmit bit when the DCOC saves it (nothing of
        ours writes one), the DCOC stops at that chain's save, before any write to it, with the
        word in the failure record; the chains before it are done and given back."""
        por = Path(self.tmp.name) / 'die0-por-tx.txt'
        por.write_text((DATA / 'die0-por.txt').read_text() + '1 1e4 01f823c5\n')
        run = self.run_('steps', por=por)
        first = self.results(run, 'dcoc', 0)[0]
        self.assertEqual((first['res'], first['fail'][:2]), (RADIO_ERR_HW, (HAL_FAIL_STATE, 0 << 16 | 1 << 12 | 0x1E4)))
        lines = die0(self.segments(run, 'dcoc', 0)[0])
        chain0 = [line for line in expected('dcoc') if line.startswith('A')]
        chain0 = chain0[:next(i for i, line in enumerate(chain0) if line.startswith('AR 0 1 '))]
        self.assertEqual(lines[:len(chain0)], chain0)
        rest = lines[len(chain0):]
        self.assertEqual(len(rest), 18, 'chain 1\'s save, and nothing more')
        self.assertFalse([line for line in rest if line.startswith('AW')])


if __name__ == '__main__':
    unittest.main()
