# SPDX-License-Identifier: MIT
"""The guard on a host's raw programs (firmware/stream/guard.h), built for this host as it is: which
ops a locked WM does not run. What is on the list lets the radio transmit, programs an eFuse, or
is an access the headers mark HAZARD, or reaches a die the board's bring-up leaves alone (the
W1701K's MT7975); what the host's own flows need is not on it."""
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CC = shutil.which(os.environ.get('CC', 'cc'))
TOP = 15                                        # an A-die's TOP bank
# Our WM's radio state word (firmware/radio/radio_cmd.h RADIO_STATE_*): a 677 board brought up,
# set up and selected, and the W1701K's 577 board the same with band 0 off (RADIO_STATE_OFF(0)).
STATE_677 = 0x2771877F
STATE_577 = 0x2663866F


def areg(die, k, index):
    return die << 16 | k << 12 | index


@unittest.skipUnless(CC, 'a native C compiler (cc) is needed')
class Guard(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.tool = Path(cls.tmp.name) / 'guard_check'
        subprocess.run([CC, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', f'-I{ROOT / "include"}',
                        f'-I{ROOT / "firmware/stream"}', '-o', str(cls.tool), str(ROOT / 'tests/guard_check.c')], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def judge(self, *ops, state=None):
        """For each (name, a, b, c): True when the guard denies it, with our WM's radio state word
        `state` (None: not given, which is 0)."""
        words = [word if n == 0 else f'{word:x}' for op in ops for n, word in enumerate((*op, 0, 0, 0)[:4])]
        head = [] if state is None else [f'state={state:x}']
        out = subprocess.run([str(self.tool), *head, *words], capture_output=True, text=True, check=True).stdout.split()
        self.assertEqual(len(out), len(ops))
        return [line == 'denied' for line in out]

    def denied(self, *ops, state=None):
        for op, verdict in zip(ops, self.judge(*ops, state=state)):
            self.assertTrue(verdict, f'ran: {op[0]} ' + ' '.join(f'{w:#x}' for w in op[1:]))

    def run_(self, *ops, state=None):
        for op, verdict in zip(ops, self.judge(*ops, state=state)):
            self.assertFalse(verdict, f'denied: {op[0]} ' + ' '.join(f'{w:#x}' for w in op[1:]))

    def test_the_efuse_controller_is_neither_written_nor_read(self):
        self.denied(('W32', 0x70021008, 0x400000C0), ('RMW32', 0x70021008, 0xFF, 0xC0), ('R32', 0x70021008),
                    ('POLL', 0x70021000, 1, 1), ('R32', 0x70021FFC), ('W32', 0x7002100A, 0))
        self.run_(('R32', 0x70020FFC), ('R32', 0x70022000), ('W32', 0x70022000, 1))

    def test_no_semaphore_is_touched_a_read_takes_it(self):
        self.denied(('R32', 0x7C070030), ('POLL', 0x7C070030, 1, 1), ('W32', 0x7C070230, 1), ('R32', 0x7C070000),
                    ('R32', 0x7C0703FC))
        self.run_(('R32', 0x7C070400), ('R32', 0x7C06FFFC))

    def test_the_macs_transmit_disable_is_the_radio_codes_alone(self):
        for arb in (0x820E3000, 0x820F3000, 0x830E3000):
            self.denied(('W32', arb, 0xF0007000), ('W32', arb, 0xF0007300), ('RMW32', arb, 0x100, 0), ('RMW32', arb, 0x200, 0))
            self.run_(('R32', arb), ('POLL', arb, 0x100, 0x100), ('W32', arb + 4, 0), ('W32', arb - 4, 0))

    def test_no_capture_route_grant_is_driven(self):
        self.denied(('W32', 0x88009000, 1), ('W32', 0x88009008, 0x80000000), ('W32', 0x88009004, 1),
                    ('RMW32', 0x88009000, 0, 0x10), ('RMW32', 0x88009004, 0xFF, 0x00800000))
        self.run_(('W32', 0x88009000, 0), ('W32', 0x88009004, 0x01000000), ('W32', 0x88009004, 0xFF000000),
                  ('RMW32', 0x88009004, 0xFF000000, 0x03000000), ('W32', 0x8800900C, 0xFFFFFFFF), ('R32', 0x88009000))

    def test_no_chain_is_given_a_transmit_block(self):
        for die in range(3):
            for k in range(5):
                enable = areg(die, k, 0x010)
                self.denied(('AW', enable, 0x01FA23C5), ('AW', enable, 0x0003FBCB | 4), ('AW', enable, 1 << 19),
                            ('AW', enable, 1 << 28), ('AW', enable, 1 << 29), ('ARMW', enable, 0, 1 << 24))
                self.run_(('AW', enable, 0x0003FBCB), ('AW', enable, 0x8003FBCB), ('AW', enable, 0x000023C1), ('AW', enable, 0),
                          ('ARMW', enable, 0x01F80004, 0), ('AR', enable), ('AW', areg(die, k, 0x011), 0x80000000))

    def test_the_front_ends_pins_and_the_words_that_lock_a_die_are_not_written(self):
        for die in range(3):
            self.denied(('AW', areg(die, TOP, 0x490), 1), ('AW', areg(die, TOP, 0x4A4), 0x10000), ('AW', areg(die, TOP, 0x4A6), 0),
                        ('ARMW', areg(die, TOP, 0x49C), 0xF, 1), ('AW', areg(die, TOP, 0x744), 0),
                        ('AW', areg(die, TOP, 0x060), 0), ('AW', areg(die, TOP, 0x664), 0), ('ARMW', areg(die, TOP, 0x060), 0xFFFFFFFF, 0))
            self.run_(('AW', areg(die, TOP, 0x48F), 1), ('AW', areg(die, TOP, 0x4A7), 1), ('AW', areg(die, TOP, 0x060), 0x06002010),
                      ('AW', areg(die, TOP, 0x664), 0xFFA428AF), ('AR', areg(die, TOP, 0x4A4)), ('AR', areg(die, TOP, 0x060)),
                      ('AW', areg(die, 0, 0x060), 0), ('AW', areg(die, TOP, 0x061), 0))

    def test_the_reads_that_wedge_a_die_are_not_made(self):
        for die in range(3):
            self.denied(('AR', areg(die, TOP, 0x222)), ('AR', areg(die, TOP, 0x200)), ('AR', areg(die, TOP, 0x2FF)),
                        ('APOLL', areg(die, TOP, 0x222), 1, 1), ('AR', areg(die, 1, 0x5AA)))
            self.run_(('AR', areg(die, TOP, 0x1FF)), ('AR', areg(die, TOP, 0x300)), ('AR', areg(die, 0, 0x5AA)),
                      ('AR', areg(die, 2, 0x5AA)), ('AR', areg(die, TOP, 0x000)), ('AW', areg(die, TOP, 0x222), 0))

    def test_no_raw_chip_select_is_reached(self):
        for k in range(8, 15):                                  # chip-select k - 8: "BT" is 2, "GPS" 4
            self.denied(('AR', areg(0, k, 0)), ('AW', areg(1, k, 0x10), 0), ('ARMW', areg(2, k, 0), 1, 1), ('APOLL', areg(0, k, 0), 1, 1))
        self.run_(('AR', areg(0, 4, 0)), ('AR', areg(0, TOP, 0)), ('AR', areg(0, 5, 0)), ('AR', areg(0, 7, 0)))

    def test_what_the_hosts_own_flows_post_is_run(self):
        """The EEPROM image into our WM's buffer and back (wm.py put_eeprom), a look at the mailbox
        page, and the ops an RF command is made of when a tool posts them itself."""
        self.run_(('W32', 0xE0100000, 0x12345678), ('R32', 0xE0100000), ('R32', 0x0090F300), ('W32', 0x0090F400, 1),
                  ('SAR', 1), ('DELAY', 0), ('AR', areg(1, 0, 0x004)), ('AW', areg(1, 0, 0x050), 0x1234),
                  ('ARMW', areg(0, 3, 0x100), 0xFF, 0x12), ('APOLL', areg(2, 4, 0x003), 1, 1), ('R32', 0x18060010),
                  ('POLL', 0x820E0000, 1, 1))

    # A sample of every kind of op on every die, MMIO among them, for the board tests below.
    SAMPLE = [(name, areg(die, k, index), 1, 1) for die in range(3) for name in ('AW', 'AR', 'ARMW', 'APOLL')
              for k, index in ((0, 0x004), (0, 0x010), (1, 0x5AA), (4, 0xA4B), (9, 0), (TOP, 0x00C), (TOP, 0x02C),
                               (TOP, 0x060), (TOP, 0x222), (TOP, 0x490), (TOP, 0x668))]
    SAMPLE += [('SAR', die) for die in range(4)] + [('DELAY', 0), ('R32', 0x70021008), ('W32', 0x820E3000, 0),
                                                    ('W32', 0xE0100000, 1), ('R32', 0x0090F300)]

    def test_a_677_board_and_one_not_yet_identified_are_judged_as_before(self):
        """No die is off on a 677 board, nor on any board before its bring-up has identified it:
        every op is judged as it was without the state word. (A 677 board never has
        RADIO_STATE_MT7975, bit 23, either: the bring-up refuses an MT7975 stage there.)"""
        before = self.judge(*self.SAMPLE)
        for state in (0, STATE_677, 0x00010000, 0xFFFFFFFF & ~(7 << 17) & ~(1 << 23)):
            self.assertEqual(self.judge(*self.SAMPLE, state=state), before, f'{state:#x}')

    def test_a_die_that_is_off_is_read_for_what_it_is_and_nothing_else(self):
        """The W1701K's die 0, off: its TOP sentinel and chip ID are read (stage 0 of its bench
        procedure reads them on a locked WM), every other op on it is denied, the synthesizer
        search included; dies 1 and 2, and MMIO, are judged as on a 677 board."""
        self.run_(('AR', areg(0, TOP, 0x00C)), ('AR', areg(0, TOP, 0x02C)), ('APOLL', areg(0, TOP, 0x02C), 0, 0),
                  state=STATE_577)
        self.denied(('AW', areg(0, TOP, 0x02C), 0), ('AW', areg(0, TOP, 0x00C), 0), ('AR', areg(0, TOP, 0x030)),
                    ('AR', areg(0, TOP, 0x02D)), ('AR', areg(0, 0, 0x02C)), ('AR', areg(0, 4, 0x00C)),
                    ('AW', areg(0, 0, 0x050), 0x1234), ('ARMW', areg(0, 3, 0x100), 0xFF, 0x12),
                    ('APOLL', areg(0, 4, 0x003), 1, 1), ('AR', areg(0, 0, 0x010)), ('AW', areg(0, TOP, 0xA00), 0xFFFFFFFF),
                    ('SAR', 0), state=STATE_577)
        others = [op for op in self.SAMPLE if not (op[0] in ('AW', 'AR', 'ARMW', 'APOLL') and op[1] >> 16 == 0)
                  and op[:2] != ('SAR', 0)]
        self.assertEqual(self.judge(*others, state=STATE_577), self.judge(*others))
        self.run_(('AR', areg(1, 0, 0x004)), ('AW', areg(2, 0, 0x050), 0x1234), ('SAR', 1), ('SAR', 2), state=STATE_577)

    # The W1701K's MT7975 under the bring-up asked for it (radio_cmd.h RADIO_STATE_MT7975, bit 23):
    # stages TOP and INIT keep band 0 off (RADIO_STATE_OFF(0)), ON turns it on.
    MT7975 = 1 << 23
    STATE_7975_OFF = STATE_577 | MT7975             # band 0 still off
    STATE_7975_ON = (STATE_577 & ~(1 << 17)) | MT7975 | 1 << 4 | 1 << 8 | 1 << 20 | 1 << 24

    def test_an_mt7975_off_is_read_by_its_own_map_and_not_written(self):
        """Under stages TOP and INIT a host's program may read die 0 back, every aligned register of
        k 0..3 and TOP that the census read at power-on, and write nothing to it; an unaligned
        index, a bank k 4..7 and TOP 0x200..0x2ff stay out of reach; dies 1 and 2 as before."""
        s = self.STATE_7975_OFF
        self.run_(('AR', areg(0, TOP, 0x00C)), ('AR', areg(0, TOP, 0x02C)), ('AR', areg(0, TOP, 0x070)),
                  ('AR', areg(0, TOP, 0x1FC)), ('AR', areg(0, TOP, 0x300)), ('AR', areg(0, TOP, 0xFFC)),
                  ('AR', areg(0, 0, 0x000)), ('AR', areg(0, 3, 0xFFC)), ('AR', areg(0, 1, 0x1D8)),
                  ('APOLL', areg(0, 0, 0xD7C), 0x200000, 0x200000), state=s)
        self.denied(('AR', areg(0, TOP, 0x00D)), ('AR', areg(0, 0, 0x002)), ('AR', areg(0, 1, 0x5AA)),
                    ('AR', areg(0, 4, 0x000)), ('AR', areg(0, 7, 0x100)), ('AR', areg(0, TOP, 0x200)),
                    ('AR', areg(0, TOP, 0x2C4)), ('AR', areg(0, TOP, 0x2FC)),
                    ('AW', areg(0, 0, 0x160), 0), ('AW', areg(0, TOP, 0x064), 0xFFFF), ('ARMW', areg(0, 0, 0xB04), 0xC0, 0x40),
                    ('AW', areg(0, TOP, 0x2C8), 0x72), ('SAR', 0), state=s)
        others = [op for op in self.SAMPLE if not (op[0] in ('AW', 'AR', 'ARMW', 'APOLL') and op[1] >> 16 == 0)
                  and op[:2] != ('SAR', 0)]
        self.assertEqual(self.judge(*others, state=s), self.judge(*others))

    def test_an_mt7975_on_is_written_but_never_given_a_transmit_state(self):
        """With band 0 on: writes to die 0 run, but none to the transmit template 0x1d8, none that
        sets a transmit block or detector in a chain-state word (0x1d4..0x1e8, 0x250), none to the
        analog-interface nibbles TOP 0x070 and none in TOP 0x200..0x2ff (MediaTek's 0x2c4 / 0x2c8
        values included: the firmware's alone); unaligned indices and k 4..7 stay denied."""
        s = self.STATE_7975_ON
        self.run_(('AW', areg(0, 0, 0x160), 0), ('AW', areg(0, TOP, 0x064), 0xFFFF), ('ARMW', areg(0, 3, 0xB04), 0xC0, 0x40),
                  ('AW', areg(0, 1, 0x1E4), 0x0003FBCB), ('AW', areg(0, 2, 0x1E8), 0x80000000), ('AW', areg(0, 0, 0x1E4), 0),
                  ('AW', areg(0, 0, 0x1DC), 0x0003FBCB), ('AW', areg(0, 0, 0x250), 0x000023C1),
                  ('ARMW', areg(0, 0, 0x1E4), 0x01F80004, 0), ('AR', areg(0, 0, 0x1D8)), ('AW', areg(0, 0, 0xE20), 0x0CE11000),
                  state=s)
        self.denied(*[('AW', areg(0, k, 0x1D8), v) for k in range(4) for v in (0, 0x01F823C5)], state=s)
        self.denied(*[('AW', areg(0, k, i), v) for k in range(4) for i in (0x1D4, 0x1DC, 0x1E0, 0x1E4, 0x1E8, 0x250)
                      for v in (0x01F823C5, 0x0003FBCB | 4, 1 << 19, 1 << 28, 1 << 29, 1 << 24)], state=s)
        # RF init's own templates 0x001023c5 / 0x0013fbcb carry bit 20 of the transmit mask: the
        # firmware writes them, a host's program none of them
        self.denied(('AW', areg(0, 0, 0x1D4), 0x001023C5), ('AW', areg(0, 0, 0x1DC), 0x0013FBCB), state=s)
        self.denied(('ARMW', areg(0, 1, 0x1E4), 0, 1 << 21), ('AW', areg(0, TOP, 0x070), 0x88880005),
                    ('AW', areg(0, TOP, 0x070), 5), ('AW', areg(0, TOP, 0x2C4), 0), ('AW', areg(0, TOP, 0x2C8), 0x72),
                    ('AR', areg(0, TOP, 0x222)), ('AW', areg(0, 0, 0x161), 0), ('AR', areg(0, 0, 0xFFE)),
                    ('AW', areg(0, 4, 0x000), 0), ('AR', areg(0, 5, 0x000)), ('SAR', 0), state=s)
        self.run_(('AR', areg(1, 0, 0x004)), ('AW', areg(2, 0, 0x050), 0x1234), ('SAR', 1), ('SAR', 2),
                  ('AW', areg(1, 0, 0x1D8), 0x01F823C5), state=s)

    def test_an_mt7975_rephase_runs_and_its_transmit_variants_do_not(self):
        """REPHASE's program on the MT7975 (rfctl.c mt7975_rephase: the receive state, the override's
        [31], 1 ms, 0, 0) runs on every chain, as a raw program too; the same with a transmit block or
        detector in the state word is denied, and the fine DC calibration's 0x8003fbcb runs."""
        s = self.STATE_7975_ON
        for k in range(4):
            sw, ovr = areg(0, k, 0x1E4), areg(0, k, 0x1E8)
            self.run_(('AW', sw, 0x0003FBCB), ('ARMW', ovr, 0x80000000, 0x80000000), ('DELAY', 0), ('AW', sw, 0),
                      ('AW', ovr, 0), ('AW', sw, 0x8003FBCB), state=s)
            self.denied(('AW', sw, 0x0003FBCB | 1 << 20), ('AW', sw, 0x0003FBCB | 1 << 2), ('AW', sw, 0x0003FBCB | 1 << 29),
                        ('ARMW', ovr, 0x80000000, 0x80000000 | 1 << 28), state=s)

    def test_without_the_mt7975_bit_die_0_is_judged_as_before(self):
        """The MT7975's rules are the bit's alone: a 577 board without a stage asked keeps die 0's
        two identifying reads, a 677 board its MT7976 rules."""
        self.assertEqual(self.judge(*self.SAMPLE, state=STATE_577 & ~self.MT7975), self.judge(*self.SAMPLE, state=STATE_577))
        self.assertEqual(self.judge(*self.SAMPLE, state=STATE_677), self.judge(*self.SAMPLE))


if __name__ == '__main__':
    unittest.main()
