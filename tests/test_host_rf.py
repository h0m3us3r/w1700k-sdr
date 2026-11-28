# SPDX-License-Identifier: MIT
"""RF control (rf.py): the op encoding and constants against probe_page.h, the route-grant
refusal, the control mailbox (raw programs on our WM), and the RF commands our WM builds and runs."""
import unittest

import host_fake
from host_fake import ROOT
from w1700k import radio, rf, wm

HEADERS = [ROOT / 'include' / 'hw' / 'hw_bits.h', ROOT / 'include' / 'hw' / 'mt7996' / 'probe_page.h',
           ROOT / 'include' / 'hw' / 'mt7996' / 'cap_route.h']


class Mirrors(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.h = host_fake.header_defines(*HEADERS)

    def test_mailbox(self):
        h = self.h
        self.assertEqual((rf.CTL_BASE, rf.CTL_MAX, rf.RF_BLOCK, rf.RF_OUT_MAX),
                         (h['MT7996_PROBE_CTL_BASE'], h['MT7996_PROBE_CTL_MAX'], h['MT7996_PROBE_CTL_RF_BASE'],
                          h['MT7996_PROBE_CTL_RF_OUT_MAX']))
        self.assertEqual((rf.CTL_REQ, rf.CTL_COUNT, rf.CTL_CLEANUP, rf.CTL_OPS, rf.CTL_RES),
                         (h['MT7996_PROBE_CTL_REQ'], h['MT7996_PROBE_CTL_COUNT'], h['MT7996_PROBE_CTL_CLEANUP'],
                          h['MT7996_PROBE_CTL_OP'](0), h['MT7996_PROBE_CTL_RES'](0)))
        for i, name in enumerate(rf.STATE_WORDS):
            self.assertEqual(rf.CTL_BASE + 4 * i, h[f'MT7996_PROBE_CTL_{name.upper()}'], name)
        self.assertLessEqual(rf.RF_BLOCK + 16 + 4 * rf.RF_OUT_MAX, 0x00910000)

    def test_ops_and_codes(self):
        h = self.h
        names = ('END', 'W32', 'RMW32', 'R32', 'DELAY', 'POLL', 'AW', 'AR', 'ARMW', 'APOLL', 'SAR', 'RF')
        self.assertEqual([getattr(rf, n) for n in names], [h[f'MT7996_PROBE_CTL_OP_{n}'] for n in names])
        self.assertEqual(rf.SOFT, h['MT7996_PROBE_CTL_OP_SOFT'])
        codes = ('BAD_OP', 'TIMEOUT', 'TOO_MANY', 'SEMA', 'BUSY', 'SPI', 'BAD_ARG', 'DENIED', 'NOT_RUN')
        self.assertEqual(sorted(rf.STATUS), [h[f'MT7996_PROBE_CTL_{c}'] for c in codes])
        commands = ('TUNE', 'GAIN', 'FILTER', 'TRIM', 'STATUS', 'LOCKS', 'BAND')
        self.assertEqual([getattr(rf, f'RF_{c}') for c in commands], [h[f'MT7996_PROBE_CTL_RF_{c}'] for c in commands])
        self.assertEqual((rf.RF_GAIN_AGC, rf.RF_UNLOCKED),
                         (h['MT7996_PROBE_CTL_RF_GAIN_AGC'], h['MT7996_PROBE_CTL_RF_UNLOCKED']))
        self.assertEqual(rf.TOP, 15)

    def test_route_grants(self):
        h = self.h
        window = h['MT7996_CAP_ROUTE_GRANT_B_ALL']                # the capture window's grant, allowed
        self.assertEqual(rf.ROUTE_GRANTS, {h['MT7996_CAP_ROUTE_GRANT_A']: 0xFFFFFFFF,
                                           h['MT7996_CAP_ROUTE_GRANT_B']: ~window & 0xFFFFFFFF,
                                           h['MT7996_CAP_ROUTE_GRANT_C']: 0xFFFFFFFF})

    def test_the_mt7975s_synthesizer(self):
        """The W1701K's MT7975 as rf.py and radio.py read it: its done flag, TUNE's range there, and
        its frequency words' step and fraction (include/hw/adie/mt7975.h)."""
        h = host_fake.header_defines(ROOT / 'include' / 'hw' / 'hw_bits.h', ROOT / 'include' / 'hw' / 'adie' / 'mt7975.h')
        self.assertEqual(rf.MT7975_DONE, h['MT7975_SX_DONE_FLAG'])
        self.assertEqual(radio.MT7975_LO_RANGE, (h['MT7975_LO_TUNE_MIN_MHZ'] * 10 ** 6, h['MT7975_LO_TUNE_MAX_MHZ'] * 10 ** 6))
        self.assertEqual((radio.MT7975_LO_STEP_HZ, radio.MT7975_FRAC_BITS),
                         (h['MT7975_LO_STEP_KHZ'] * 1000, h['MT7975_SX_FRAC_BITS']))
        self.assertEqual(rf.NOT_DONE, 3, 'neither the VCO too low (1) nor too high (2)')
        self.assertEqual((rf.AT_RAIL, rf.MT7975_D70_STATE, rf.MT7975_D70_CODE_RAIL << rf.MT7975_D70_CODE_SHIFT,
                          rf.MT7975_D70_CODE_RAIL), (4, h['MT7975_SX_D70_STATE'], h['MT7975_SX_D70_CODE'],
                                                     h['MT7975_SX_D70_CODE_RAIL']))
        self.assertEqual(rf.MT7975_FILTER_MAX_MHZ, h['MT7975_FILTER_MAX_MHZ'])


class Ops(unittest.TestCase):
    def test_encoding(self):
        self.assertEqual(rf.delay(10), (rf.DELAY | 10 << 12, 0, 0, 0))
        self.assertEqual(rf.apoll(0x24CA7, 1 << 16, 1 << 16, 1000, soft=True),
                         (rf.APOLL | rf.SOFT | 1000 << 12, 0x24CA7, 1 << 16, 1 << 16))
        self.assertEqual(rf.reg(2, 4, 0xA4B), 0x24A4B)
        self.assertEqual(rf.reg(0, rf.TOP, 0x02C), 0x0F02C)
        self.assertEqual(rf.armw(0x100, 0xF0, 0x30), (rf.ARMW, 0x100, 0xF0, 0x30))
        self.assertEqual(rf.rf_op(rf.RF_TUNE, 2, 0x1_2345_6789 & 0xFFFFFFFF, 1), (rf.RF, 0x201, 0x23456789, 1))
        self.assertEqual(rf.rf_op(rf.RF_GAIN, 1, rf.RF_GAIN_AGC), (rf.RF, 0x102, 0xFFFFFFFF, 0))
        for bad in (lambda: rf.delay(1 << 20), lambda: rf.reg(3, 0, 0), lambda: rf.reg(0, 5, 0),
                    lambda: rf.reg(0, 0, 0x1000), lambda: rf.armw(0x100, 0xF0, 0x100), lambda: rf.rmw32(0, 1, 2)):
            with self.assertRaises(ValueError):
                bad()


class RouteGrants(unittest.TestCase):
    def test_builders_refuse(self):
        for addr in (0x88009000, 0x88009004, 0x88009008, 0x88009006):
            with self.assertRaises(ValueError):
                rf.w32(addr, 1)
            with self.assertRaises(ValueError):
                rf.rmw32(addr, 1, 1)
        # zeros and the capture-window grant do not grant a bank the MCU uses
        rf.w32(0x88009000, 0)
        rf.w32(0x88009004, 0xFF000000)
        rf.rmw32(0x88009004, 0xFF000000, 0xFF000000)
        rf.w32(0x8800900C, 0x10)
        rf.r32(0x88009004)

    def test_program_check(self):
        with self.assertRaises(ValueError):
            rf.check_program([rf.r32(0x800230B4), (rf.W32, 0x88009004, 0xFF, 0)])
        with self.assertRaises(ValueError):
            rf.check_program([(rf.RMW32 | rf.SOFT, 0x88009008, 1, 1)])
        rf.check_program([(rf.R32, 0x88009000, 0, 0), (rf.AW, 0x88009000, 1, 0)])

    def test_session_refuses_before_posting(self):
        unit = host_fake.FakeUnit()
        unit.device.boot_wm()
        session = rf.CtlSession(unit, own_wm=True)
        with self.assertRaises(ValueError):
            session.post([(rf.W32, 0x88009000, 1, 0)])
        self.assertEqual(unit.device.programs, [])


class Mailbox(unittest.TestCase):
    def setUp(self):
        self.unit = host_fake.FakeUnit()
        self.dev = self.unit.device
        self.dev.boot_wm()
        self.session = rf.CtlSession(self.unit, own_wm=True)

    def test_needs_our_wm_or_a_stream(self):
        with self.assertRaises(rf.NotStreaming):
            rf.CtlSession(self.unit).run([rf.r32(0x800230B4)])

    def test_program_round_trip(self):
        self.dev.mem[0x83000000] = 0x1234
        out = self.session.run([rf.r32(0x83000000), rf.w32(0x83000004, 7), rf.rmw32(0x83000004, 0xF0, 0x30),
                                rf.r32(0x83000004), rf.aw(rf.reg(1, 2, 0x100), 3), rf.armw(rf.reg(1, 2, 0x100), 0xC, 4),
                                rf.ar(rf.reg(1, 2, 0x100)), rf.delay(10)])
        self.assertEqual(out, [0x1234, 0, 0, 0x37, 0, 7, 7, 0])
        self.assertEqual(self.dev.programs[0][1], (rf.W32, 0x83000004, 7, 0))

    def test_long_program_split(self):
        out = self.session.run([rf.r32(0x83000000 + 4 * i) for i in range(300)])
        self.assertEqual(len(out), 300)
        self.assertEqual([len(p) for p in self.dev.programs], [128, 128, 44])
        with self.assertRaises(ValueError):
            self.session.post([rf.r32(0)] * 129)

    def test_failed_op_named(self):
        ops = [rf.r32(0x83000000)] * 129 + [(rf.POLL | 5 << 12, 0x83000000, 1, 1)]
        with self.assertRaisesRegex(rf.CtlError, '^op 129: timeout$'):
            self.session.run(ops)

    def test_soft_timeout_counted(self):
        self.session.run([rf.apoll(rf.reg(0, 0, 0xCA7), 1 << 16, 1 << 16, soft=True)])
        self.assertEqual(self.session.soft, 1)

    def test_program_still_running(self):
        self.dev.mem[rf.CTL_REQ] = 9
        with self.assertRaisesRegex(rf.CtlError, 'still running'):
            self.session.post([rf.r32(0)])

    def test_ioctl_timeout_and_ended_session(self):
        self.dev.ctl_timeouts = 1
        with self.assertRaises(rf.CtlTimeout):
            self.session.state()
        self.session.close()
        with self.assertRaisesRegex(rf.CtlError, 'session ended'):
            self.session.state()


class Commands(unittest.TestCase):
    """RF commands: one RF op each; the result words from the RF block."""

    def setUp(self):
        self.unit = host_fake.FakeUnit()
        self.dev = self.unit.device
        self.dev.boot_wm()
        self.session = rf.CtlSession(self.unit, own_wm=True)

    def test_tune(self):
        self.assertEqual(rf.tune(self.session, 1, 5_300_000_000), 5_300_000_000)
        self.assertEqual(rf.tune(self.session, 0, 2_442_000_000.0), radio.actual_lo(0, 2_442_000_000))
        self.assertEqual(self.dev.rf_ops, [(rf.RF_TUNE, 1, 5_300_000_000 & 0xFFFFFFFF, 1),
                                           (rf.RF_TUNE, 0, 2_442_000_000, 0)])
        self.assertEqual(len(self.dev.programs), 2, 'one RF op each')

    def test_tune_range(self):
        for band, hz in ((0, 2_000_000_000), (0, 2_800_000_000), (1, 4_600_000_000), (2, 8_100_000_000)):
            with self.assertRaises(ValueError):
                rf.tune(self.session, band, hz)
        self.assertEqual(self.dev.rf_ops, [])

    def test_unlocked(self):
        self.dev.unlocking[2] = 2
        with self.assertRaisesRegex(rf.SynthUnlocked, r'band 2 synthesizer unlocked: the VCO did not lock at '
                                                      r'6105.000 MHz \(too high\); if it stays unlocked, power-cycle'):
            rf.tune(self.session, 2, 6_105_000_000)
        self.assertEqual(rf.synth_locks(self.session), [True, True, False])

    def test_hold_waits_for_the_loop_and_judges_it(self):
        """A HOLD returns the LO once the status flag has cleared (LOCKS, read until it has) and the
        tuning voltage is in its window; refused, nothing moved; a loop that never settles, or
        settles at the edge of its range, is lost."""
        m, naps = 1_000_000, []
        with self.assertRaisesRegex(rf.HoldRefused, 'not reached from its lock'):
            rf.hold(self.session, 1, 5260 * m)                        # never locked
        rf.tune(self.session, 1, 5250 * m)
        self.dev.rf_ops.clear()
        self.assertEqual(rf.hold(self.session, 1, 5258 * m, sleep=naps.append), radio.actual_lo(1, 5258 * m))
        self.assertEqual(([op[0] for op in self.dev.rf_ops], naps), ([rf.RF_HOLD, rf.RF_LOCKS], []))
        self.dev.hold_reads[1] = 3                                    # a large move: the flag takes a while
        self.assertEqual(rf.hold(self.session, 1, 5266 * m, sleep=naps.append), radio.actual_lo(1, 5266 * m))
        self.assertEqual(naps, [rf.HOLD_POLL] * 3)
        with self.assertRaises(rf.HoldRefused):
            rf.hold(self.session, 1, 5267 * m)
        self.assertEqual(self.dev.lo[1], radio.actual_lo(1, 5266 * m), 'a refusal moves nothing')
        self.dev.hold_reads[1] = 10 ** 6
        with self.assertRaisesRegex(rf.HoldLost, 'still reads too high after 250 ms'):
            rf.hold(self.session, 1, 5250 * m, sleep=naps.append)
        self.assertEqual(len(naps), 3 + round(rf.HOLD_SETTLE / rf.HOLD_POLL))
        self.dev.hold_reads[1], self.dev.hold_vtune[1] = 0, 29
        with self.assertRaisesRegex(rf.HoldLost, 'tuning voltage reads 29, held within 3..28'):
            rf.hold(self.session, 1, 5250 * m)
        with self.assertRaises(ValueError):
            rf.hold(self.session, 0, 5250 * m)

    def test_rephase(self):
        rf.rephase(self.session, 1, 1)
        rf.rephase(self.session, 2, 4)
        self.assertEqual(self.dev.rephases, [(1, 1), (2, 4)])
        for band, chain in ((0, 4), (1, -1), (3, 0)):
            with self.assertRaises(ValueError):
                rf.rephase(self.session, band, chain)
        self.assertEqual(len(self.dev.rephases), 2)

    def test_synth_health(self):
        self.assertEqual(rf.synth_health(self.session), [(0, 15)] * 3)

    def test_synth_health_of_the_bands_that_are_up(self):
        """LOCKS reads the bands that are up alone, in band order: on the W1701K bands 1 and 2,
        band 0 none. Read as though every band were up, it is not taken for what it is not."""
        self.dev.bands_off, self.dev.sx_status[2] = {0}, 2
        self.assertEqual(rf.synth_health(self.session, (1, 2)), [None, (0, 15), (2, 15)])
        self.assertEqual(rf.synth_locks(self.session, (1, 2)), [None, True, False])
        with self.assertRaisesRegex(rf.CtlError, 'LOCKS read 2 synthesizers, and bands 0, 1, 2 are up'):
            rf.synth_health(self.session)
        with self.assertRaises(rf.CtlError):
            rf.tune(self.session, 0, 2_442_000_000)

    def test_gain_filter_trim(self):
        self.assertEqual(rf.set_gain(self.session, 0, 2, 9), [0x929203] * 4)
        self.assertEqual(rf.set_gain(self.session, 0), [0] * 4)
        self.assertEqual(rf.set_filter(self.session, 2, 320), [4] * 5)
        self.assertEqual(rf.set_trim(self.session, 1, 31), [0x11F00] * 4)
        self.assertEqual(self.dev.rf_ops, [(rf.RF_GAIN, 0, 2, 9), (rf.RF_GAIN, 0, rf.RF_GAIN_AGC, 0),
                                           (rf.RF_FILTER, 2, 320, 0), (rf.RF_TRIM, 1, 31, 0)])
        for bad in (lambda: rf.set_gain(self.session, 0, 2), lambda: rf.set_gain(self.session, 0, 5, 0),
                    lambda: rf.set_gain(self.session, 0, 0, 10), lambda: rf.set_filter(self.session, 0, 30),
                    lambda: rf.set_trim(self.session, 0, 32)):
            with self.assertRaises(ValueError):
                bad()
        self.assertEqual(len(self.dev.rf_ops), 4, 'refused on the host')

    def test_status(self):
        rf.tune(self.session, 0, 2_442_000_000)
        rf.set_gain(self.session, 0, 1, 3)
        out = rf.status(self.session, 0)
        self.assertAlmostEqual(out.pop('vco_hz'), 2_442_000_000 * 16 / 5, delta=10)   # MT7976: LO x 16/5
        self.assertEqual(out, {'band': 0, 'vco': 'locked', 'firmware_lo_khz': 2_442_000, 'filter_codes': [0] * 4,
                               'gain': ['lna 1 lpf 3'] * 4})
        self.assertEqual([rf._describe_gain(w) for w in (0, 0x3101, 0x8, 0xF4000000, 0xF4000004, 0xF4933303)],
                         ['agc', 'lna 1 lpf 3', '0x00000008', 'agc', 'agc', 'lna 3 lpf 9'])

    def test_band_switch(self):
        self.dev.ready()
        wm.Wm(self.unit, session=self.session).radio_post('stream', wm.RADIO_PACKING['raw'])
        self.dev.pump_start(['mt7996-stream'])
        self.assertTrue(self.session.streaming())
        before, after = rf.select_band(self.session, 2)
        self.assertNotEqual(before, after)
        self.assertEqual(self.dev.icap_band, 2)
        with self.assertRaises(ValueError):
            rf.select_band(self.session, 3)

    def test_refused_by_the_firmware(self):
        with self.assertRaisesRegex(rf.CtlError, '^RF command 99 band 0: RF command or argument refused$'):
            rf.rf_command(self.session, 99)

    def test_needs_our_wm(self):
        with self.assertRaisesRegex(rf.CtlError, 'need our own WM'):
            rf.rf_command(rf.CtlSession(self.unit), rf.RF_LOCKS)


class MT7975Commands(unittest.TestCase):
    """Band 0 on a W1701K whose MT7975 a load brought up (stage on): TUNE takes 2150..2850 MHz and
    judges nothing (the host judges its lock by its words), LOCKS reads its done word and VCO band
    code in the places of the other bands' status and tuning voltage, GAIN and BAND as on any band, the other commands in its own forms
    where it has one (rfctl.c band_mt7975; host_fake FakeDevice.is_mt7975). `mt7975` tells rf.py
    so."""

    M = 1_000_000

    def setUp(self):
        self.unit = host_fake.FakeUnit()
        self.dev = self.unit.device
        self.dev.boot_wm()
        self.dev.bands_off, self.dev.mt7975 = {0}, host_fake.MT7975_ON
        self.session = rf.CtlSession(self.unit, own_wm=True)

    def test_tune_takes_2150_to_2850_mhz_and_gives_the_mt7975s_lo(self):
        for mhz in (2400, 2437, 2484, 2500, 2700):
            hz = mhz * self.M
            self.assertEqual(rf.tune(self.session, 0, hz, mt7975=True), radio.actual_lo(0, hz, mt7975=True))
            self.assertEqual(self.dev.lo[0], radio.actual_lo(0, hz, mt7975=True))
        self.assertEqual(rf.tune(self.session, 0, 2_437_000_000, mt7975=True), 2_437_000_008)
        self.assertEqual(len(self.dev.rf_ops), 6, 'one RF op each')
        self.dev.rf_ops.clear()
        for hz in (2_149_999_999, 2_850_000_001, 2_100_000_000, 2_900_000_000):
            with self.assertRaisesRegex(ValueError, 'band 0 tunes 2.15-2.85 GHz on its MT7975'):
                rf.tune(self.session, 0, hz, mt7975=True)
        self.assertEqual(self.dev.rf_ops, [], 'refused on the host')
        with self.assertRaisesRegex(rf.RFRefused, 'refused'):
            rf.tune(self.session, 0, 2_100_000_000)          # told nothing, the host takes it for an MT7976's
        self.assertEqual(rf.tune(self.session, 1, 5_300_000_000, mt7975=True), 5_300_000_000)

    def test_a_tune_is_locked_by_its_words(self):
        """Its words as the unit read them about its lock range (mt7975.h MT7975_SX_D70_*), each a
        SynthUnlocked with its reason: 0xd70 [1:0] 1 below it and 2 above, the VCO band code at a
        rail, 0xd78 set; locked within it. LOCKS's two words give the same flags but 0xd78's."""
        M = self.M
        for hz, why in ((2_191_000_000, r"VCO state \(0xd70 \[1:0\]\) reads 1, below its lock range"),
                        (2_200_000_000, r'VCO band code \(0xd70 \[22:13\]\) is at a rail'),
                        (2_750_000_000, r"0xd78 reads 0x12, 0 at every lock"),
                        (2_800_000_000, r'VCO band code \(0xd70 \[22:13\]\) is at a rail'),
                        (2_830_000_000, r"VCO state \(0xd70 \[1:0\]\) reads 2, above its lock range")):
            with self.assertRaisesRegex(rf.SynthUnlocked, rf"band 0 synthesizer unlocked: its MT7975's {why} after the "
                                                          rf'tune to {hz / M:.3f} MHz'):
                rf.tune(self.session, 0, hz, mt7975=True)
        flags = []
        for hz in (2_191_000_000, 2_200_000_000, 2_750_000_000, 2_800_000_000, 2_830_000_000):
            self.dev.lo[0] = hz
            flags.append(rf.synth_health(self.session, (0, 1, 2), mt7975=True)[0][0])
        self.assertEqual(flags, [1, rf.AT_RAIL, 0, rf.AT_RAIL, 2], "LOCKS does not read 0xd78")
        for hz in (2_211_000_000, 2_437_000_000, 2_733_000_000):
            self.assertEqual(rf.tune(self.session, 0, hz, mt7975=True), radio.actual_lo(0, hz, mt7975=True))
            self.assertEqual(rf.synth_health(self.session, (0, 1, 2), mt7975=True)[0][0], 0)
        self.assertEqual(rf.mt7975_unlocked([host_fake.MT7975_DONE_WORD]), "its MT7975's done flag (0xd7c [21]) is clear",
                         'too few words: not a lock')

    def test_a_tune_whose_done_flag_is_clear_is_unlocked(self):
        """The firmware judges nothing of the MT7975's health words (never RF_UNLOCKED): the host
        reads the first, the done word, as LOCKS is read."""
        self.dev.unlocking[0] = 1
        with self.assertRaisesRegex(rf.SynthUnlocked, r"band 0 synthesizer unlocked: its MT7975's done flag "
                                                      r'\(0xd7c \[21\]\) is clear after the tune to 2437.000 MHz'):
            rf.tune(self.session, 0, 2_437_000_000, mt7975=True)
        self.assertEqual(self.dev.rf_ops[-1][0], rf.RF_TUNE)

    def test_locks_reads_three_bands_and_band_0_by_its_done_word_and_band_code(self):
        rf.tune(self.session, 0, 2_400_000_000, mt7975=True)
        self.dev.sx_status[2] = 2
        code = host_fake.mt7975_band_code(2_400_000_000)
        self.assertEqual((code, host_fake.mt7975_sx_words(2_400_000_000)[0]), (0x94E5, 0x94E53840), 'as the unit read')
        self.assertEqual(rf.locks_words(self.session),
                         [(host_fake.MT7975_DONE_WORD, 0x94E53840), (0, 15 << 12), (2, 15 << 12)])
        self.assertEqual(rf.synth_health(self.session, (0, 1, 2), mt7975=True), [(0, code), (0, 15), (2, 15)])
        self.assertEqual(rf.synth_locks(self.session, (0, 1, 2), mt7975=True), [True, True, False])
        rf.tune(self.session, 0, 2_500_000_000, mt7975=True)
        self.assertEqual(rf.synth_health(self.session, (0, 1, 2), mt7975=True)[0], (0, 0x6559), 'falls with the LO')
        self.dev.unlocking[0] = 1
        with self.assertRaises(rf.SynthUnlocked):
            rf.tune(self.session, 0, 2_450_000_000, mt7975=True)
        self.assertEqual(rf.synth_health(self.session, (0, 1, 2), mt7975=True)[0][0], rf.NOT_DONE)
        self.assertEqual(rf.synth_locks(self.session, (0, 1, 2), mt7975=True), [False, True, False])
        with self.assertRaisesRegex(rf.CtlError, 'LOCKS read 3 synthesizers, and bands 1, 2 are up'):
            rf.synth_health(self.session, (1, 2))
        self.assertEqual([op[0] for op in self.dev.rf_ops].count(rf.RF_LOCKS), 7)

    def test_status_reads_its_synthesizer_filter_and_gain_words(self):
        """STATUS of it, decoded: the LO its INT word gives, VT, the done flag and band code, every
        chain's filter row (and as MHz) and 0xb00 word, every chain's gain."""
        rf.tune(self.session, 0, 2_437_000_000, mt7975=True)
        rf.set_filter(self.session, 0, 40)
        rf.set_gain(self.session, 0, 2, 9)
        self.dev.rf_ops.clear()
        self.assertEqual(rf.status(self.session, 0, mt7975=True),
                         {'band': 0, 'die': 'MT7975', 'lo_hz': 2_437_000_008, 'vt': 8 * 2437 + 1, 'vco': 'done',
                          'done_word': '0x40350002', 'vco_band_code': host_fake.mt7975_band_code(2_437_000_000),
                          'filter_codes': [1] * 4, 'filter_mhz': [40] * 4, 'filter_b00': [0x10] * 4,
                          'gain': ['lna 2 lpf 9'] * 4})
        self.assertEqual(self.dev.rf_ops, [(rf.RF_STATUS, 0, 0, 0)])
        self.dev.unlocking[0] = 1
        with self.assertRaises(rf.SynthUnlocked):
            rf.tune(self.session, 0, 2_440_000_000, mt7975=True)
        self.assertEqual(rf.status(self.session, 0, mt7975=True)['vco'], 'not done')
        self.assertEqual(rf.status(self.session, 1)['band'], 1, 'the other bands as before')

    def test_no_hold_of_it_and_the_others_kept_as_they_were(self):
        with self.assertRaisesRegex(rf.HoldRefused, 'its MT7975 has no HOLD'):
            rf.hold(self.session, 0, 2_442_000_000, mt7975=True)
        self.assertEqual(self.dev.rf_ops, [], 'nothing sent')
        rf.tune(self.session, 1, 5250 * self.M)
        self.assertEqual(rf.hold(self.session, 1, 5258 * self.M, sleep=lambda s: None, bands=(0, 1, 2), mt7975=True),
                         radio.actual_lo(1, 5258 * self.M))

    def test_gain_takes_it(self):
        self.assertEqual(rf.set_gain(self.session, 0, 2, 9), [0x929203] * 4)
        self.assertEqual(rf.set_gain(self.session, 0), [0] * 4)

    def test_filter_takes_it(self):
        """Every chain's class words read back; 320 MHz is the 160 MHz row."""
        out = rf.set_filter(self.session, 0, 80)
        self.assertEqual(out, [2 << 30] * 4 + [0x1F0F8780] * 4 + [0x20402000] * 4 + [0x10001000] * 4)
        self.assertEqual(rf.set_filter(self.session, 0, 320), rf.set_filter(self.session, 0, 160))
        self.assertEqual(self.dev.filter[0], 3)

    def test_trim_takes_it(self):
        """Chains 0, 2 and 3 written, chain 1's word read."""
        self.assertEqual(rf.set_trim(self.session, 0, 7), [0x0CE10700, 0x0CE01000, 0x0CE10700, 0x0CE10700])

    def test_rephase_takes_it(self):
        rf.rephase(self.session, 0, 3)
        self.assertEqual(self.dev.rephases, [(0, 3)])
        with self.assertRaises(ValueError):
            rf.rephase(self.session, 0, 4)


if __name__ == '__main__':
    unittest.main()
