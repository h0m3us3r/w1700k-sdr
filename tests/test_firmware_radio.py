# SPDX-License-Identifier: MIT
"""Our WM's radio code on the host: every module of firmware/radio/ (hal_wm.c aside) built natively
with the free-running HAL mock (firmware/radio/tests/mock.c) and driven by tests/radio_smoke.c
through a cold load, and the RF command builder against the host-built programs it replaced.

There is no EEPROM image in the repository (it is per-unit calibration), so the test writes a
synthetic one (synthetic_eeprom). An all-zero image does not make the modules refuse: every band
then reads as absent and the per-band PHY init and the FEM pin mux are silently skipped, so the
image sets the bytes that select the code paths of this board.

mock.c and radio.c each define radio_ee and radio_id (tentative definitions); -fcommon merges them.
"""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from collections import Counter
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RADIO = ROOT / 'firmware' / 'radio'
sys.path.insert(0, str(ROOT / 'host'))

from w1700k import radio, rf  # noqa: E402

CC = shutil.which('cc')
SOURCES = sorted(p for p in RADIO.glob('*.c') if p.name != 'hal_wm.c')

# radio_cmd.h RADIO_STATE_*
IDENTIFIED, PATCH_INIT, COMMON, POOL, POST, UP = 1 << 0, 1 << 1, 1 << 2, 1 << 3, 1 << 15, 1 << 16
BAND = lambda b: 1 << (4 + b)          # noqa: E731
RF = lambda d: 1 << (8 + d)            # noqa: E731
CHAN = lambda b: 1 << (20 + b)         # noqa: E731
CAPTURE = lambda b: 1 << (24 + b)      # noqa: E731
OFF = lambda b: 1 << (17 + b)          # noqa: E731
SELECTED = lambda b: 1 << (28 + b)     # noqa: E731
BROUGHT_UP = IDENTIFIED | PATCH_INIT | COMMON | POOL | POST | UP | sum(BAND(b) | RF(b) for b in range(3))
# The W1701K's 577 board: bands 1 and 2, band 0 off.
BROUGHT_UP_577 = IDENTIFIED | PATCH_INIT | COMMON | POOL | POST | UP | sum(BAND(b) | RF(b) for b in (1, 2)) | OFF(0)
RADIO_ERR_ARG, RADIO_ERR_ORDER, RADIO_ERR_HW = 2, 3, 4
HAL_FAIL_STATE = 5
STRAP, HW_REV = 0x700056F0, 0x70010204   # conn.h MT7996_CBTOP_PAD_GPIO, MT7996_CBTOP_HW_REV
STRAP_577 = 0x00008400                  # the W1701K's (docs/boards/w1701k.md)
MT7975, MT7976, MT7977 = 0x79758A02, 0x79768A20, 0x79778A10
CTL_BAD_ARG = 7                         # probe_page.h MT7996_PROBE_CTL_BAD_ARG
# Band 0's own D-die blocks (hw/mt7996 headers): its PHY (band << 20, below LMAC band 2's
# 0x830e0000), its LMAC, its CONN AFE and its WFSYS_ON block.
BAND0_BLOCKS = {'PHY': (0x83000000, 0x830E0000), 'LMAC': (0x820E0000, 0x820F0000),
                'CONN AFE': (0x7C043000, 0x7C044000), 'WFSYS_ON': (0x81031000, 0x81032000)}
# Of those, the words every band's own steps write, as MediaTek's do: the band-0 / band-1 PLL
# clock-gate pulse of each band's PHY init (WFSYS_ON LPCR_DIS(0), LPCR_EN(0)) and the gain-step
# programmer's mirror words of each band's channel set (phy_cal.h MT7996_PHY_FW_GAINSTEP_*, no
# band term).
SHARED_IN_BAND0 = {0x81031008, 0x81031004, 0x8303FC10, 0x8303FC14}
# Words with a field per band, which each band's own steps read-modify-write: band 0's field of
# each (conn.h MT7996_CONN_PWR_800 CONN_PWR_800_BAND0, MT7996_WF_TOP_ON_BAND_RST [0]).
BAND0_FIELDS = {0x81026800: 0x3F, 0x8102000C: 0x1}
DIE0_EFUSE = {0x471, 0xBA6}             # secure.h MT7996_EFUSE_7976_SEL, MT7996_EFUSE_ADIE_TRIM(0)


def synthetic_eeprom():
    """7680 bytes; the radio code reads only these (every other byte 0):
      0x190..0x194  MT7996_PHY_EE_CONF_*: band select 1, 2, 3, TX paths 4, 4, 4, RX paths 4, 4, 5
                    (this board's); a band whose select is 0 is absent
      0x196..0x198  MT7996_PHY_EE_196: ELNA, EPA and [3] set, so the FEM pin mux
                    and the channel set's EPA tables run on every band
      0x199..0x19b  MT7996_PHY_EE_199: [2] the FEM type on band 0; [3] clear (set, the post init
                    refuses: its other path is not decoded)
      0x19c..0x19e  MT7996_PHY_EE_19C, the FEM pin polarities; 0x1a4 MT7996_PHY_EE_1A4; 0x1ae
                    ADIE_DCOC_EE_OFF: 0, so both DCOC items run
      0xbaa, 0x57e, 0x127e  MT7996_PHY_EE_RCAL, the dies' R-cal bytes: valid, made-up codes
      0x1269, 0x126f        ADIE_EE_XTAL_TRIM and its signed offset: made up
      0x65e..0x6f9  MT7996_CHSET_EE_RXG, the RX gain offsets per band, chain and subband: a small
                    signed pattern"""
    ee = bytearray(7680)
    ee[0:2] = (0x7990).to_bytes(2, 'little')          # MT7996_PHY_EE_CHIP_ID
    conf = {0: 1, 1: 2, 2: 3, 3: 4, 4: 4, 5: 4, 6: 4, 7: 4, 8: 5}       # field f: 3 bits at 0x190 + f / 2
    for f, value in conf.items():
        ee[0x190 + f // 2] |= value << 3 * (f % 2)
    ee[0x196:0x199] = bytes((0x0B,) * 3)
    ee[0x199:0x19C] = bytes((0x04, 0x00, 0x00))
    ee[0xBAA], ee[0x57E], ee[0x127E] = 0x85, 0x90, 0x91
    ee[0x1269], ee[0x126F] = 0x60, 0x42
    for i in range(0x65E, 0x6FA):
        ee[i] = ((i * 5) % 7 - 3) & 0xFF
    return bytes(ee)


def synthetic_eeprom_w1701k():
    """synthetic_eeprom() with band 0's front-end bytes as the W1701K's: 0x196 = 0x08 (no external
    PA or LNA: the MT7975's internal ones) and 0x199 = 0x0c (the FEM type [2], and [3], the E90 path
    the post init takes on an MT7975 and refuses on any other band it brings up), and the MT7975's
    two E90 bytes per chain (mt7975.h MT7975_EE_E90_A / _B: 0x803 + 0x1c k and the next), made up as
    research/mt7975-plan/gen/gen_mt7975.py's E90_BYTES. Bands 1 and 2 as synthetic_eeprom()'s."""
    ee = bytearray(synthetic_eeprom())
    ee[0x196], ee[0x199] = 0x08, 0x0C
    for k in range(4):
        ee[0x803 + 0x1C * k], ee[0x804 + 0x1C * k] = 0x02 + k, 0x20 - 4 * k
    return bytes(ee)


def in_band0(address):
    return next((name for name, (lo, hi) in BAND0_BLOCKS.items() if lo <= address < hi), None)


def without_band0_fields(lines):
    """An access log with band 0's field of every BAND0_FIELDS word taken out of the values."""
    out = []
    for line in lines:
        f = line.split()
        if f[0] in ('W', 'R') and int(f[1], 16) in BAND0_FIELDS:
            line = f'{f[0]} {f[1]} {int(f[2], 16) & ~BAND0_FIELDS[int(f[1], 16)]:08x}'
        out.append(line)
    return out


def digest(ops):
    return hashlib.sha256(json.dumps([list(o) for o in ops]).encode()).hexdigest()[:16]


def sha256(text):
    return hashlib.sha256(text.encode()).hexdigest()


def pinned_rf_ops():
    """Every RF command on every band, refusals included, in an order that leaves each HOLD a lock
    to move from: the programs the RF builder makes for a W1700K's 677 board."""
    m, ops = 1_000_000, []
    for band, lo in ((0, 2442 * m), (1, 5250 * m), (2, 6105 * m)):
        ops += [(rf.RF_TUNE | band << 8, lo & 0xFFFFFFFF, lo >> 32),
                (rf.RF_HOLD | band << 8, (lo + 4 * m) & 0xFFFFFFFF, (lo + 4 * m) >> 32),
                (rf.RF_REPHASE | band << 8, 1, 0), (rf.RF_GAIN | band << 8, 2, 9),
                (rf.RF_GAIN | band << 8, rf.RF_GAIN_AGC, 0), (rf.RF_TRIM | band << 8, 7, 0),
                (rf.RF_STATUS | band << 8, 0, 0), (rf.RF_BAND | band << 8, 0, 0)]
        ops += [(rf.RF_FILTER | band << 8, mhz, 0) for mhz in sorted(rf.FILTER_CODE)]
    ops += [(rf.RF_LOCKS, 0, 0), (rf.RF_TUNE | 3 << 8, 5250 * m & 0xFFFFFFFF, 5250 * m >> 32),
            (rf.RF_STATUS | 3 << 8, 0, 0), (rf.RF_BAND | 3 << 8, 0, 0), (99, 0, 0)]
    return ops


# The W1700K's board (strap 677) as tests/radio_smoke.c runs it: the SHA-256 of the mock's access
# log (stdout) and of its result lines (stderr) in both modes, and of the RF builder's programs of
# pinned_rf_ops() in its three modes, as the tree made them before the 577 board was admitted
# (commit ff95889), and since then with the gain hold alone added (phy.h MT7996_PHY_GAIN_HOLD_*):
# one read of BN +0x8200 after each channel set, one of the band's gain word in each capture
# set-up (ten reads in all), and GAIN's programs, which now take or give back the hold. The
# bring-up and the RF commands of a 677 board stay these, access for access.
PINNED_677 = {
    'steps log': 'ce233afef73b2ee718573d64f06c2ca662a8a4cef4bd69fb58f2a69da63a0bb8',
    'steps results': 'acea6933320e1299651421a7fe5de9dc026895d9d609659322afe5718fee454a',
    'commands log': '5b8268563649481e716fe5c390299fd938d174609f7718408be77e939ecfb2bc',
    'commands results': '3039f67b7850de5809edd16e80945f755f38700a43ea6fe82ec4f91dada5d909',
    'rfctl': '4ad4a71a55ff07313d5e7358dd4bc0ce1f02346d017885495075adce76ffb043',
    'rfctl-uncal': '38452e81ca57a7c039a71cb3a0957208c878baf820ae6fe85a3a6feb6241a696',
    'rfctl-rc=13': '6219ad095871501a903a72cc4f3e2537b847191540fe0f8dc7601e5ec62f0bf9',
}


@unittest.skipUnless(CC, 'a native C compiler (cc) is needed')
class RadioCode(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        cls.binary = tmp / 'radio_smoke'
        subprocess.run([CC, '-std=c11', '-O2', '-Wall', '-Werror', '-fcommon', f'-I{ROOT / "include"}', f'-I{RADIO}',
                        '-o', str(cls.binary), str(ROOT / 'tests' / 'radio_smoke.c'), *map(str, SOURCES),
                        str(RADIO / 'tests' / 'mock.c')], check=True)
        cls.eeprom = tmp / 'eeprom.bin'
        cls.eeprom.write_bytes(synthetic_eeprom())
        cls.steps = cls.load('steps')
        cls.commands = cls.load('commands')
        cls.eeprom_577 = tmp / 'eeprom-w1701k.bin'
        cls.eeprom_577.write_bytes(synthetic_eeprom_w1701k())
        cls.steps_577 = cls.load('steps', cls.eeprom_577, RADIO_SMOKE_BOARD='577')
        cls.commands_577 = cls.load('commands', cls.eeprom_577, RADIO_SMOKE_BOARD='577')

    def arm(self, paths):
        """(the arm's writes, the disarm's): [(address, value)] each, in order."""
        out = subprocess.run([str(self.binary), 'arm', paths], capture_output=True, text=True, check=True).stdout
        before, _, after = out.partition('disarm\n')
        parse = lambda text: [(int(a, 16), int(v, 16)) for op, a, v in (line.split() for line in text.splitlines())
                              if op == 'W']
        self.assertEqual(len(out.splitlines()) - 1, len(parse(before)) + len(parse(after)), 'writes, and nothing else')
        return parse(before), parse(after)

    def test_a_stream_of_two_paths_is_armed_as_one_is_but_for_the_packer(self):
        """ICAP0's 64 -> 128 packer makes a beat four sample times of path 0; with it off a beat is
        two sample times of each of the band's two capture paths (iq_format.h). That one word is
        all that differs, the route's hazardous grants are driven by neither, and a disarm leaves
        the packer off either way."""
        ROUTE, CR10 = 0x88009000, 0x80023000 + 0x90 + 4 * 10
        one, one_off = self.arm('one')
        two, two_off = self.arm('two')
        self.assertEqual(dict(one)[CR10], 1 << 16)
        self.assertEqual(dict(two)[CR10], 0)
        self.assertEqual([w for w in one if w[0] != CR10], [w for w in two if w[0] != CR10])
        self.assertEqual(one_off, two_off)
        self.assertEqual(dict(one_off)[CR10], 0)
        for writes in (one, two, one_off, two_off):
            grants = {a: v for a, v in writes if a in (ROUTE + 0x00, ROUTE + 0x08)}
            self.assertFalse(any(grants.values()), 'cap_route.h HAZARD: +0x00 and +0x08 are never driven')
            self.assertFalse(any(v & 0x00ffffff for a, v in writes if a == ROUTE + 0x04),
                             'nor the low 24 bits of +0x04')
        self.assertEqual(one[-1][0], CR10, 'the packer is set last, once ICAP0 is stopped over the ring')

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    @classmethod
    def load(cls, mode, eeprom=None, **environment):
        out = subprocess.run([str(cls.binary), str(eeprom or cls.eeprom), mode], capture_output=True, text=True,
                             check=True, env=dict(os.environ, **environment))
        results = [line.split() for line in out.stderr.splitlines() if line.startswith('result ')]
        results = [dict(name=f[1], arg=int(f[2]), res=int(f[4]), fail=(int(f[6]), int(f[7], 16), int(f[8])),
                        state=int(f[10], 16)) for f in results]
        segments, current = [], None
        for line in out.stdout.splitlines():
            if line.startswith('# step '):
                name, arg = line.split()[2:]
                current = (name, int(arg), [])
                segments.append(current)
            else:
                current[2].append(line)
        return {'results': results, 'segments': segments, 'log': out.stdout, 'stderr': out.stderr,
                'tail': out.stderr.splitlines()[-1]}

    def accesses(self, run):
        return [line for _, _, lines in run['segments'] for line in lines]

    def segment(self, name, arg, run=None):
        return next(lines for n, a, lines in (run or self.steps)['segments'] if (n, a) == (name, arg))

    def kinds(self, name, arg):
        return Counter(line.split()[0] for line in self.segment(name, arg) if not line.startswith('#'))

    def test_every_command_succeeds(self):
        """No module refused or recorded a HAL failure; the state words as radio_cmd.h names them."""
        for run in (self.steps, self.commands):
            for r in run['results']:
                self.assertEqual((r['res'], r['fail']), (0, (0, 0, 0)), r)
            self.assertTrue(run['tail'].startswith('OK '), run['tail'])
        states = {(r['name'], r['arg']): r['state'] for r in self.commands['results']}
        self.assertEqual(states[('bringup', 0)], BROUGHT_UP)
        self.assertEqual(states[('setup', 2)], BROUGHT_UP | sum(CHAN(b) for b in range(3)) | CAPTURE(0) | CAPTURE(1))
        self.assertEqual(states[('select', 1)], BROUGHT_UP | sum(CHAN(b) | CAPTURE(b) for b in range(3)) | 1 << 29,
                         'and which band ICAP listens to (RADIO_STATE_SELECTED), for STREAM to hold to')
        self.assertEqual([r['name'] for r in self.steps['results'][:10]],
                         ['patch_init', 'pool', 'common', 'band', 'band', 'band', 'rf_init', 'rf_init', 'rf_init',
                          'post'])

    def test_bringup_is_its_steps(self):
        """BRINGUP makes exactly the accesses of its steps in radio.c's order, and CHANSET those of
        the channel set followed by the band's DCOC."""
        self.assertEqual(self.accesses(self.commands), self.accesses(self.steps))

    def test_stable(self):
        self.assertEqual(self.load('steps')['log'], self.steps['log'])

    def pinned(self):
        """PINNED_677's digests of this tree."""
        out = {}
        for mode in ('steps', 'commands'):
            run = getattr(self, mode)
            out[f'{mode} log'] = sha256(run['log'])
            out[f'{mode} results'] = sha256(run['stderr'])
        args = [str(x) for op in pinned_rf_ops() for x in op]
        for mode in ('rfctl', 'rfctl-uncal', 'rfctl-rc=13'):
            out[mode] = sha256(subprocess.run([str(self.binary), mode, *args], capture_output=True, text=True,
                                              check=True).stdout)
        return out

    def test_a_677_board_is_sent_what_it_was(self):
        """Every access of the W1700K's bring-up, set-up, capture, rate, DCOC and select, every
        result and state word, and every RF command's program, as before the 577 board was
        admitted: the digests of PINNED_677."""
        self.assertEqual(self.pinned(), PINNED_677)

    def test_access_counts(self):
        """A-die transactions as the module headers state them: RF init 778 (MT7976) and 628 (MT7977,
        rfinit.h), DCOC about 890 / 1,420 / 1,770 on bands 0 / 1 / 2 (dcoc.h)."""
        adie = lambda name, arg: self.kinds(name, arg)['AW'] + self.kinds(name, arg)['AR']   # noqa: E731
        self.assertEqual([adie('rf_init', d) for d in range(3)], [778, 628, 628])
        for band, about in enumerate((890, 1420, 1770)):
            self.assertAlmostEqual(adie('dcoc', band), about, delta=about // 100)
        self.assertEqual(self.segment('pool', 0), ['# rom call 00822b92(100, 0, 1c0, 1)'])
        for name, arg, lines in self.steps['segments']:
            if name != 'pool':
                self.assertTrue(lines, f'{name} {arg} made no access')
        for band in range(3):
            self.assertGreater(self.kinds('band', band)['W'], 4000, 'the per-band PHY words and tables')
            self.assertEqual(adie('capture', band), 0)

    def test_bands_touch_their_own_die(self):
        """Band b's per-band steps reach only A-die b (die = band)."""
        for band in range(3):
            for name in ('rf_init', 'setup', 'dcoc'):
                dies = {int(line.split()[1], 16) for line in self.segment(name, band) if line[0] == 'A'}
                self.assertEqual(dies, {band}, f'{name} {band}')

    def test_no_route_word_written(self):
        """The load never writes the capture route block (rf.ROUTE_GRANTS: a grant hangs the MCU);
        only a stream arms the route."""
        route = re.compile(r'W 880090[0-2][0-9a-f] ')
        self.assertFalse([line for line in self.accesses(self.commands) if route.match(line)])

    def test_nothing_a_load_does_can_transmit_or_burn_a_fuse(self):
        """Every access of bring-up, the three bands' set-up and DCOC, capture, rate and select, as
        the mock logs them. This is a receiver: the MAC's transmit stays disabled in every word
        written to it, no A-die chain is given a transmit bit, and the eFuse controller, the
        semaphores and the ROM (but for the pool's layout) are left alone."""
        arb = {'820e3000': 0, '820f3000': 1, '830e3000': 2}                # MT7996_LMAC_ARB_SCR(band)
        tx_dis, rx_dis, chain_tx = 1 << 8, 1 << 9, 0x01F80004             # ..._TX_DIS, _RX_DIS; ADIE_CHAIN_EN_TX_MASK
        for run in (self.commands, self.steps):
            received = set()
            for line in self.accesses(run):
                f = line.split()
                if f[0] == 'W' and f[1] in arb:
                    self.assertTrue(int(f[2], 16) & tx_dis, f'the MAC\'s transmit enabled: {line}')
                    if not int(f[2], 16) & rx_dis:
                        received.add(arb[f[1]])
                if f[0] == 'AW' and int(f[3], 16) == 0x010:                # ADIE_CHAIN_EN
                    self.assertFalse(int(f[4], 16) & chain_tx, f'a chain\'s transmit blocks enabled: {line}')
                if f[0] in ('W', 'R'):
                    address = int(f[1], 16)
                    self.assertFalse(0x70021000 <= address < 0x70022000, f'the eFuse controller: {line}')
                    self.assertFalse(0x7C070000 <= address < 0x7C070400, f'a semaphore: {line}')
                if line.startswith('# rom call'):
                    self.assertEqual(line, '# rom call 00822b92(100, 0, 1c0, 1)', 'the pool layout, and no other ROM routine')
            self.assertEqual(received, {0, 1, 2}, 'and each band was set receiving, with transmit disabled in the same word')
        chains = {line.split()[4] for line in self.accesses(self.commands)
                  if line.startswith('AW') and int(line.split()[3], 16) == 0x010}
        self.assertEqual(chains, {'00000000', '0003fbcb', '8003fbcb'}, 'off, receive, and receive under DCOC: no other state')

    def test_setting_a_band_receiving_disables_transmit_whatever_the_word_held(self):
        """Not left to the reset value: with transmit found enabled, the word written when a band
        is set receiving disables it."""
        run = self.load('commands', RADIO_SMOKE_ARB_SCR='0xf0007000')         # the reset value less TX_DIS and RX_DIS
        written = [int(line.split()[2], 16) for band in range(3) for line in self.segment('capture', band, run)
                   if line.startswith(('W 820e3000', 'W 820f3000', 'W 830e3000'))]
        self.assertEqual(len(written), 3)
        self.assertEqual({value & 0x300 for value in written}, {0x100}, 'TX_DIS set and RX_DIS clear, on each band')

    def test_capture_keeps_the_gain_hold_while_the_gain_is_forced(self):
        """The gain hold (phy.h MT7996_PHY_GAIN_HOLD_*: BN +0x8200 [21] [29], +0x8550 [1], +0x8d60
        [29]): a channel set writes +0x8200 and +0x8d60 again, and with the gain forced the samples
        then carry runs of zeros. Every capture set-up (after SETUP and RATE) clears the hold's bits
        when the band's gain word is forced, and nothing else of the words; under the AGC it leaves
        them as the channel set wrote them."""
        bn = lambda band, off: 0x83080000 + (band << 20) + off          # noqa: E731
        masks = {0x8200: 0x20200000, 0x8550: 0x2, 0x8D60: 1 << 29}

        def last_write(lines, addr):
            written = [int(f[2], 16) for f in (line.split() for line in lines if line.startswith('W '))
                       if int(f[1], 16) == addr]
            return written[-1] if written else None

        forced = self.load('commands', RADIO_SMOKE_RXGAIN=f'{0x929203:#x}')
        for band in range(3):
            self.assertTrue(last_write(self.segment('setup', band, forced), bn(band, 0x8D60)) & 1 << 29, 'table B sets it')
            for off, mask in masks.items():
                self.assertIsNone(last_write(self.segment('capture', band, self.commands), bn(band, off)),
                                  'the AGC: the words as the channel set left them')
                value = last_write(self.segment('capture', band, forced), bn(band, off))
                self.assertIsNotNone(value, f'band {band} +{off:#x}: forced, the hold is cleared')
                self.assertFalse(value & mask, f'band {band} +{off:#x}')

    def test_select_is_the_band_switch(self):
        """SELECT leaves ICAPCR8 of the three ICAPs as the RF band switch writes it mid-stream."""
        band_switch = self.rfctl((rf.RF_BAND | 1 << 8, 0, 0))[0]
        writes = [(a, b) for op, a, b, _ in band_switch['ops'] if op == rf.W32]
        last = {}
        for line in self.segment('select', 1):
            kind, addr, value = line.split()
            if kind == 'W':
                last[int(addr, 16)] = int(value, 16)
        self.assertEqual(sorted(last.items()), sorted(writes))
        self.assertEqual(len(writes), 3)

    # --- the RF command builder (rfctl.c) ---

    def rfctl(self, *ops, mode='rfctl'):
        args = [str(x) for op in ops for x in op]
        out = subprocess.run([str(self.binary), mode, *args], capture_output=True, text=True, check=True).stdout
        return [json.loads(line) for line in out.splitlines()]

    def tune(self, band, hz):
        return self.rfctl((rf.RF_TUNE | band << 8, hz & 0xFFFFFFFF, hz >> 32))[0]

    def test_tune_programs(self):
        """Op for op the hardware-validated programs host/w1700k/rf.py built before (their digests),
        presets always written, with the FRAC word's bit 0 now always clear (the SX ignores it:
        include/hw/adie/sx.h ADIE_SX_FRAC_STEP_LSB; 5250 and 6105 MHz were even already); the LO
        the words give; the health reads reported."""
        for band, hz, skip, want in ((0, 2_442_000_000, 0, 'ec104fb9c406c99d'),
                                     (1, 5_250_000_000, 0, 'a485f7ec75d15ce6'),
                                     (2, 7_400_000_000, 0, 'e6ad5f9f90f7bffe'),
                                     (2, 6_105_000_000, 45, '2f806ee56af76621')):   # after its 45 presets
            p = self.tune(band, hz)
            self.assertEqual(p['res'], 0)
            self.assertEqual(digest(p['ops'][skip:]), want, (band, hz))
            self.assertEqual((p['out'], p['check']), (p['count'] - 5, p['count'] - 5))
            self.assertEqual(p['ops'][p['out']][0], rf.AR)
        self.assertEqual(self.tune(1, 5_250_000_000)['count'], 100)
        p = self.tune(2, 7_400_000_000)
        self.assertEqual(p['lo'] | p['lo_hi'] << 32, 7_399_999_995)

    def test_lo_on_the_grid(self):
        """Any Hz in range: the FRAC word is even and the LO reported is radio.actual_lo's."""
        cases = [(0, 2_080_000_000 + 1_637_003 * k) for k in range(0, 400, 3)] + \
                [(b, 4_650_000_000 + 13_840_007 * k) for b in (1, 2) for k in range(0, 200, 3)]
        progs = self.rfctl(*((rf.RF_TUNE | b << 8, hz & 0xFFFFFFFF, hz >> 32) for b, hz in cases))
        for (band, hz), p in zip(cases, progs):
            frac = [o[2] for o in p['ops'] if o[0] == rf.AW and o[1] & 0xFFF == 0xA4A]
            self.assertTrue(frac and all(f & 1 == 0 for f in frac), (band, hz))
            self.assertEqual(p['lo'] | p['lo_hi'] << 32, radio.actual_lo(band, hz), (band, hz))

    def hold_op(self, band, hz):
        return (rf.RF_HOLD | band << 8, hz & 0xFFFFFFFF, hz >> 32)

    def tune_op(self, band, hz):
        return (rf.RF_TUNE | band << 8, hz & 0xFFFFFFFF, hz >> 32)

    def test_hold_moves_the_frequency_words_alone(self):
        """A HOLD's program: the INT word, the FRAC word with its load bit (the two a TUNE to the same
        LO writes), the settling time, a TUNE's four health reads and the frequency note. Nothing of
        the lock: no preset, no band search, no lock step. No outcome is judged in the unit (the
        status word's flag is a full lock's)."""
        for band, sx, at, to in ((0, 0, 2_442_000_000, 2_450_000_000), (1, 4, 5_250_000_000, 5_262_500_000),
                                 (2, 4, 6_105_000_000, 6_089_000_000)):
            tune, hold, there = self.rfctl(self.tune_op(band, at), self.hold_op(band, to), self.tune_op(band, to))
            self.assertEqual(hold['res'], 0, band)
            ops = [tuple(o) for o in hold['ops']]
            words = {r: [o[2] for o in there['ops'] if o[0] == rf.AW and o[1] == rf.reg(band, sx, r)][-1]
                     for r in (0xA4B, 0xA4A)}
            self.assertEqual(ops[:2], [rf.aw(rf.reg(band, sx, 0xA4B), words[0xA4B]),
                                       rf.aw(rf.reg(band, sx, 0xA4A), words[0xA4A])], band)
            self.assertTrue(ops[1][2] >> 31, 'the load bit: without it the words are not taken')
            self.assertEqual(ops[2], rf.delay(500))
            self.assertEqual(hold['count'], 8)
            self.assertEqual((hold['out'], hold['check']), (3, 0xFFFFFFFF))
            self.assertEqual(ops[3:5], [rf.ar(rf.reg(band, sx, 0xCA4)), rf.ar(rf.reg(band, sx, 0xCD1))])
            self.assertEqual(ops[3:7], [tuple(o) for o in there['ops'][there['out']:there['out'] + 4]],
                             'the health reads of a TUNE')
            self.assertEqual((ops[7][0], ops[7][2]), (rf.AW, to // 1000))
            self.assertEqual(hold['lo'] | hold['lo_hi'] << 32, radio.actual_lo(band, to))

    def test_hold_reaches_only_from_the_lock(self):
        """Refused with no lock to keep, farther than the measured reach from where the band last
        locked (however many HOLDs came between: the reach is the lock's, not the last LO's), outside
        the band's range, and on an MT7977 where the target has other presets than the lock's."""
        m = 1_000_000
        self.assertEqual(self.rfctl(self.hold_op(1, 5250 * m))[0]['res'], CTL_BAD_ARG, 'never locked')
        res = [p['res'] for p in self.rfctl(
            self.tune_op(1, 5250 * m), self.hold_op(1, 5266 * m), self.hold_op(1, 5234 * m),
            self.hold_op(1, 5267 * m), self.hold_op(1, 5233 * m), self.hold_op(2, 5250 * m),
            self.hold_op(1, 5260 * m), self.hold_op(1, 5266 * m),            # 16 from the lock, 6 from the LO
            self.hold_op(1, 5270 * m),                                         # 10 from the LO, 20 from the lock
            self.tune_op(1, 5270 * m), self.hold_op(1, 5280 * m),
            # a lock's LO is the one its words gave, a few Hz off the one asked: the reach allows for it
            self.tune_op(1, 5530 * m), self.hold_op(1, 5546 * m), self.hold_op(1, 5546 * m + 2000))]
        self.assertEqual(res, [0, 0, 0, CTL_BAD_ARG, CTL_BAD_ARG, CTL_BAD_ARG, 0, 0, CTL_BAD_ARG, 0, 0,
                               0, 0, CTL_BAD_ARG])
        self.assertNotEqual(radio.actual_lo(1, 5530 * m), 5530 * m, 'the case is one off the grid')
        low = rf.LO_RANGE[0][0]
        res = [p['res'] for p in self.rfctl(self.tune_op(0, low + 4 * m), self.hold_op(0, low), self.hold_op(0, low - m),
                                            # the MT7976 uses more of its tuning range for a move: 12 MHz there
                                            self.tune_op(0, 2442 * m), self.hold_op(0, 2454 * m), self.hold_op(0, 2430 * m),
                                            self.hold_op(0, 2455 * m), self.hold_op(0, 2429 * m))]
        self.assertEqual(res, [0, 0, CTL_BAD_ARG, 0, 0, 0, CTL_BAD_ARG, CTL_BAD_ARG])
        self.assertEqual(rf.HOLD_REACH_HZ, {0: 12 * m, 1: 16 * m, 2: 16 * m}, 'the host says what the unit does')

    def test_hold_stays_on_the_locks_ratio(self):
        """An MT7977's VCO runs at 8/5 of the LO below 5926 MHz and 4/3 of it from there: a HOLD does
        not cross (the same LO is another VCO frequency), and on either side its words are the
        ratio's. Preset Groups and RCD ranges it does cross: they are steps of 80 MHz and more."""
        m = 1_000_000
        for band in (1, 2):
            res = [p['res'] for p in self.rfctl(
                self.tune_op(band, 5920 * m), self.hold_op(band, 5925 * m), self.hold_op(band, 5926 * m),
                self.tune_op(band, 5930 * m), self.hold_op(band, 5926 * m), self.hold_op(band, 5925 * m),
                self.tune_op(band, 5250 * m), self.hold_op(band, 5260 * m),       # Group 1 to Group 2
                self.tune_op(band, 5530 * m), self.hold_op(band, 5540 * m))]      # RCD range 0 to 1
            self.assertEqual(res, [0, 0, CTL_BAD_ARG, 0, 0, CTL_BAD_ARG, 0, 0, 0, 0], band)

    def test_rephase_switches_one_chain_and_nothing_else(self):
        """The chain's blocks to software control, receiving, off, and back to the D-die's: the
        order measured to start its LO path again. No transmit block is named, no other chain or
        die touched; a chain the band does not have is refused."""
        for band, chain in ((0, 1), (1, 1), (2, 4), (1, 0)):
            p = self.rfctl((rf.RF_REPHASE | band << 8, chain, 0))[0]
            self.assertEqual(p['res'], 0)
            ovr, en = rf.reg(band, chain, 0x011), rf.reg(band, chain, 0x010)
            self.assertEqual([tuple(o) for o in p['ops']],
                             [rf.aw(ovr, 0x80000000), rf.aw(en, 0x0003fbcb), rf.delay(1000), rf.aw(en, 0), rf.aw(ovr, 0)])
            self.assertFalse(0x0003fbcb & 0x31f80004, 'no transmit block, no transmit detector')
        refused = self.rfctl((rf.RF_REPHASE, 4, 0), (rf.RF_REPHASE | 1 << 8, 4, 0), (rf.RF_REPHASE | 2 << 8, 5, 0),
                             (rf.RF_REPHASE | 3 << 8, 0, 0))
        self.assertEqual([p['res'] for p in refused], [CTL_BAD_ARG] * 4)

    def test_programs(self):
        """Gain, filter, trim, status, locks and band switch as rf.py built them."""
        csd = lambda band, chain: 0x83000000 + (band << 20) + (chain << 16) + 0xC4    # noqa: E731
        gain, agc, filt, trim, status, locks, band = self.rfctl(
            (rf.RF_GAIN | 1 << 8, 2, 9), (rf.RF_GAIN | 1 << 8, rf.RF_GAIN_AGC, 0), (rf.RF_FILTER | 2 << 8, 80, 0),
            (rf.RF_TRIM, 7, 0), (rf.RF_STATUS | 2 << 8, 0, 0), (rf.RF_LOCKS, 0, 0), (rf.RF_BAND | 2 << 8, 0, 0))
        ops = lambda p: [tuple(o) for o in p['ops']]    # noqa: E731
        bn = lambda band, off: 0x83080000 + (band << 20) + off          # noqa: E731 (phy.h MT7996_PHY_BN)
        hold = lambda band, h8200, on: [rf.rmw32(bn(band, 0x8200), 0x20200000, h8200),    # noqa: E731
                                        rf.rmw32(bn(band, 0x8550), 0x2, 0x2 if on else 0),
                                        rf.rmw32(bn(band, 0x8D60), 1 << 29, 1 << 29 if on else 0)]
        # forced: the gain written, the receive path restarted so that it takes it (MAC RX_DIS pulsed, under a
        # mask that leaves TX_DIS as it is), a moment, then the hold taken; the AGC after it: the hold given
        # back first (a gain written under the hold does not reach the receiver, phy.h)
        arb = 0x820F3000                                   # phy_cal.h MT7996_LMAC_ARB_SCR(1)
        pulse = [rf.rmw32(arb, 1 << 9, 1 << 9), rf.rmw32(arb, 1 << 9, 0)]
        self.assertEqual(ops(gain), [rf.w32(csd(1, c), 0x929203) for c in range(4)] + pulse + [rf.delay(20)] +
                         hold(1, 0, False) + [rf.r32(csd(1, c)) for c in range(4)])
        self.assertEqual(gain['count'] - gain['out'], 4, 'every chain read back')
        self.assertEqual(ops(agc)[:7], hold(1, 0, True) + [rf.w32(csd(1, c), 0) for c in range(4)],
                         'under the AGC the hold given back (+0x8200 as the channel set left it: none here)')
        self.assertNotIn(pulse[0], ops(agc), 'the AGC takes its own gain: no restart')
        self.assertEqual(agc['count'] - agc['out'], 4)
        again, again2 = self.rfctl((rf.RF_GAIN | 1 << 8, 0, 0), (rf.RF_GAIN | 1 << 8, 2, 9))
        self.assertEqual(ops(again2)[:3], hold(1, 0, True), 'a new forced gain: the hold off before it is written')
        self.assertEqual(ops(again2)[3:10], [rf.w32(csd(1, c), 0x929203) for c in range(4)] + pulse + [rf.delay(20)])
        for p in (gain, agc, again, again2):
            for op in map(tuple, p['ops']):
                if op[0] in (rf.W32, rf.RMW32) and op[1] in (0x820E3000, 0x820F3000, 0x830E3000):
                    self.assertEqual(op[0], rf.RMW32, 'the MAC word only read-modified')
                    self.assertEqual(op[2], 1 << 9, 'RX_DIS alone: TX_DIS is never touched')
        self.assertEqual(ops(filt), [rf.aw(rf.reg(2, k, 0x100), 2) for k in range(5)] +
                         [rf.aw(rf.reg(2, k, 0x933), 2) for k in range(5)] +
                         [rf.ar(rf.reg(2, k, 0x1E8)) for k in range(5)])
        self.assertEqual(filt['out'], 10)
        self.assertEqual(ops(trim), [rf.armw(rf.reg(0, k, 0xE51), 0x11F00, 7 << 8 | 0x10000) for k in range(4)])
        sx = [rf.ar(rf.reg(2, 4, r)) for r in (0xA4B, 0xA4A, 0xA40, 0xCA4)]
        self.assertEqual(ops(status), sx + [rf.ar(rf.reg(2, 0, 0xBC8))] +
                         [rf.ar(rf.reg(2, k, 0x100)) for k in range(5)] + [rf.r32(csd(2, c)) for c in range(5)])
        self.assertEqual(ops(locks), [rf.ar(rf.reg(b, 0 if b == 0 else 4, r)) for r in (0xCA4, 0xCD1) for b in range(3)])
        self.assertEqual(ops(band), [rf.r32(0x800230B4)] + [rf.w32(a, 2) for a in (0x800230B0, 0x800240B0, 0x800250B0)]
                         + [rf.r32(0x800230B4)])
        for p in (trim, status, locks, band):
            self.assertEqual((p['out'], p['check'], p['lo'], p['lo_hi']), (0, 0xFFFFFFFF, 0, 0))
            self.assertLessEqual(p['count'] - p['out'], rf.RF_OUT_MAX)

    def test_mt7976_filters(self):
        """Band 0's filter independent of the bandwidth: codes 0..3 with MediaTek's 0x125 [22:20]
        and the RC code; 320 MHz is code 3 widened, the trim 9 under the RC code where that is
        not under 8 (mt7976.h; the next test).
        Refused before the bring-up has measured the RC code."""
        rc = 17                                            # radio_smoke RFCTL_RC_CODE
        narrow, wide = self.rfctl((rf.RF_FILTER, 160, 0), (rf.RF_FILTER, 320, 0))
        ops = lambda p: [tuple(o) for o in p['ops']]    # noqa: E731
        for p, code, ext, trim in ((narrow, 3, 0, rc), (wide, 3, 2, rc - 9)):
            self.assertEqual(ops(p), [rf.aw(rf.reg(0, k, 0x100), code) for k in range(4)] +
                             [rf.aw(rf.reg(0, k, 0x933), 2) for k in range(4)] +
                             [rf.armw(rf.reg(0, k, 0x125), 0x700000, ext << 20) for k in range(4)] +
                             [rf.armw(rf.reg(0, k, 0xE51), 0x11F00, trim << 8 | 0x10000) for k in range(4)] +
                             [rf.ar(rf.reg(0, k, 0x1E8)) for k in range(4)])
            self.assertEqual(p['out'], 16)
        uncal = self.rfctl((rf.RF_FILTER, 160, 0), (rf.RF_FILTER | 2 << 8, 320, 0), mode='rfctl-uncal')
        self.assertEqual([p['res'] for p in uncal], [CTL_BAD_ARG, 0])

    def test_the_widened_filters_trim_keeps_out_of_the_codes_that_oscillate(self):
        """The widened filter oscillates at a low trim, and where that begins goes by the code and
        not by how far it is under the calibrated one: a die calibrated to 13 oscillated at 4,
        which is 9 under, and was clean from 5 (mt7976.h). So the trim is 9 under the calibrated
        code but never under 8, and never over the calibrated code; the unwidened filter keeps
        the calibrated code whatever it is."""
        def trims(rc):
            narrow, wide = self.rfctl((rf.RF_FILTER, 160, 0), (rf.RF_FILTER, 320, 0), mode=f'rfctl-rc={rc}')
            found = []
            for p in (narrow, wide):
                words = {o[3] for o in map(tuple, p['ops']) if o[:3] == tuple(rf.armw(rf.reg(0, 0, 0xE51), 0x11F00, 0))[:3]}
                self.assertEqual(len(words), 1, 'one trim, on every chain')
                found.append((words.pop() >> 8) & 31)
            return tuple(found)
        self.assertEqual(trims(17), (17, 8), 'the die it was tuned on: as before')
        self.assertEqual(trims(13), (13, 8), 'the die that oscillated at 4')
        self.assertEqual(trims(31), (31, 22), 'far above the floor: 9 under')
        self.assertEqual(trims(18), (18, 9))
        for rc in range(9, 18):
            self.assertEqual(trims(rc), (rc, 8), rc)
        for rc in range(0, 9):
            self.assertEqual(trims(rc), (rc, rc), 'never raised over the calibrated code')
        self.assertGreater(min(trims(rc)[1] for rc in range(8, 32)), 4, 'the highest code seen to oscillate')

    def test_rate_keeps_lo_and_filter(self):
        """RATE re-runs the bandwidth part of the channel set only: no synthesizer word, no filter
        word, no DC-offset calibration on its die; a channel set before it is required."""
        rates = [lines for name, arg, lines in self.commands['segments'] if name == 'rate']
        self.assertEqual(len(rates), 2)
        filt = {0x100, 0x933, 0x125, 0xE51}
        for lines in rates:
            adie = [line.split() for line in lines if line.startswith(('AW', 'AR'))]
            idx = {int(f[3], 16) for f in adie if f[0] == 'AW'}
            self.assertFalse(idx & filt, 'a filter word written')
            self.assertFalse({i for i in idx if 0xA00 <= i <= 0xCFF}, 'a synthesizer word written')
            self.assertLess(len(adie), 200, 'no DCOC')
            self.assertGreater(len([line for line in lines if line.startswith('W ')]), 300, 'table B')
        self.assertEqual([r['res'] for r in self.commands['results'] if r['name'] == 'rate'], [0, 0])

    def test_refusals_match_the_host(self):
        """The firmware refuses exactly outside what rf.py accepts: LO ranges, gain and trim indices,
        filter widths, bands and commands."""
        for band, (lo, hi) in rf.LO_RANGE.items():
            self.assertEqual([self.tune(band, hz)['res'] for hz in (lo, hi, lo - 1, hi + 1)],
                             [0, 0, CTL_BAD_ARG, CTL_BAD_ARG])
        cases = [((rf.RF_GAIN, 4, 9), 0), ((rf.RF_GAIN, 5, 0), CTL_BAD_ARG), ((rf.RF_GAIN, 0, 10), CTL_BAD_ARG),
                 ((rf.RF_TRIM, 31, 0), 0), ((rf.RF_TRIM, 32, 0), CTL_BAD_ARG),
                 ((rf.RF_FILTER, 10, 0), CTL_BAD_ARG), ((rf.RF_FILTER, 640, 0), CTL_BAD_ARG),
                 ((rf.RF_STATUS | 3 << 8, 0, 0), CTL_BAD_ARG), ((rf.RF_BAND | 3 << 8, 0, 0), CTL_BAD_ARG),
                 ((0, 0, 0), CTL_BAD_ARG), ((99, 0, 0), CTL_BAD_ARG)]
        cases += [((rf.RF_FILTER, mhz, 0), 0) for mhz in rf.FILTER_CODE]
        results = self.rfctl(*(op for op, _ in cases))
        self.assertEqual([p['res'] for p in results], [want for _, want in cases])

    # --- the W1701K's 577 board: bands 1 and 2, band 0 off ---

    def test_a_577_board_has_bands_1_and_2_up(self):
        """BRINGUP and its steps succeed with bands 1 and 2 up and band 0 off (its BAND and RF
        bits clear, RADIO_STATE_OFF(0) set); every command of band 0 is a bad argument, with no
        failure recorded; bands 1 and 2 are set up, captured and selected."""
        for run in (self.steps_577, self.commands_577):
            self.assertTrue(run['tail'].startswith('OK '), run['tail'])
            for r in run['results']:
                want = RADIO_ERR_ARG if r['arg'] == 0 and r['name'] in ('band', 'rf_init', 'setup', 'dcoc', 'capture',
                                                                          'rate', 'select') else 0
                self.assertEqual((r['res'], r['fail']), (want, (0, 0, 0)), r)
        states = {(r['name'], r['arg']): r['state'] for r in self.commands_577['results']}
        self.assertEqual(states[('bringup', 0)], BROUGHT_UP_577)
        self.assertEqual(states[('select', 1)], BROUGHT_UP_577 | sum(CHAN(b) | CAPTURE(b) for b in (1, 2)) | SELECTED(1))
        self.assertEqual(self.steps_577['results'][9], dict(name='post', arg=0, res=0, fail=(0, 0, 0),
                                                            state=BROUGHT_UP_577 & ~UP))

    def test_a_577_board_sends_nothing_to_die_0_or_band_0(self):
        """Of die 0, its MT7975, only the chip ID is read; nothing of its eFuse; and of band 0's
        D-die blocks only the words every band's own steps write as MediaTek's do (the PLL gate
        pulse, the gain-step mirror words), which on a 677 board band 1's and 2's steps write
        too."""
        xo_id = self.load('xo_id', self.eeprom_577, RADIO_SMOKE_BOARD='577')
        for run in (self.steps_577, self.commands_577, xo_id):
            lines = [line.split() for line in self.accesses(run) if not line.startswith('#')]
            self.assertEqual([' '.join(f) for f in lines if f[0] in ('AW', 'AR') and int(f[1], 16) == 0],
                             [f'AR 0 f 02c {MT7975:08x}'])
            self.assertFalse([f for f in lines if f[0] == 'E' and int(f[1], 16) in DIE0_EFUSE])
            written = {int(f[1], 16) for f in lines if f[0] == 'W' and in_band0(int(f[1], 16))}
            self.assertLessEqual(written, SHARED_IN_BAND0, [hex(a) for a in written - SHARED_IN_BAND0])
            read = {}
            for f in lines:
                address = int(f[1], 16) if f[0] in ('W', 'R') else None
                if address in BAND0_FIELDS:
                    if f[0] == 'W':
                        self.assertEqual(int(f[2], 16) & BAND0_FIELDS[address], read.get(address, 0),
                                         f'band 0\'s field of {address:#x} kept')
                    read[address] = int(f[2], 16) & BAND0_FIELDS[address]
        for band in (1, 2):
            own = {int(line.split()[1], 16) for name in ('band', 'setup') for line in self.segment(name, band)
                   if line.startswith('W ')}
            self.assertLessEqual(SHARED_IN_BAND0, own, f'band {band} of a 677 board writes them itself')

    def test_a_577_board_sets_bands_1_and_2_up_as_a_677_board(self):
        """Bands 1 and 2's RF init, set-up, DCOC and capture are the 677 board's access for access
        (band 0's field of the words with one per band aside: on a 677 board band 0's own steps
        had set it), and their per-band PHY init too but for the strap it reads; of the shared
        steps, dies 1 and 2 get the words a 677 board's get."""
        normal = lambda lines: [line for line in lines if not line.startswith(f'R {STRAP:08x} ')]  # noqa: E731
        same = lambda name, band, run, run_677: self.assertEqual(  # noqa: E731
            without_band0_fields(self.segment(name, band, run)), without_band0_fields(self.segment(name, band, run_677)),
            (name, band))
        for band in (1, 2):
            for name in ('rf_init', 'setup', 'dcoc', 'capture'):
                same(name, band, self.steps_577, self.steps)
            for name in ('setup', 'capture'):          # SETUP with its DCOC
                same(name, band, self.commands_577, self.commands)
            self.assertEqual(normal(self.segment('band', band, self.steps_577)), normal(self.segment('band', band)))
        dies12 = lambda lines: {line for line in lines if line.startswith('AW') and line.split()[1] in '12'}  # noqa: E731
        for name in ('patch_init', 'common', 'post'):
            self.assertEqual(dies12(self.segment(name, 0, self.steps_577)), dies12(self.segment(name, 0)), name)

    def test_the_identification_alone_writes_no_a_die(self):
        """XO_ID: the strap, CBTOP and the XO, the three chip IDs and the D-die's revision, as the
        patch init begins; IDENTIFIED (and band 0 off on a 577 board), not PATCH_INIT."""
        for board, eeprom, state in (('677', self.eeprom, IDENTIFIED), ('577', self.eeprom_577, IDENTIFIED | OFF(0))):
            run = self.load('xo_id', eeprom, RADIO_SMOKE_BOARD=board)
            self.assertEqual([(r['res'], r['fail'], r['state']) for r in run['results']], [(0, (0, 0, 0), state)], board)
            lines = self.accesses(run)
            self.assertEqual([line for line in lines if line.startswith('A')],
                             [f'AR {d} f 02c {i:08x}' for d, i in enumerate((MT7975 if board == '577' else MT7976,
                                                                            MT7977, MT7977))])
            self.assertEqual(lines[0].split()[:2], ['R', f'{STRAP:08x}'])
            self.assertEqual(lines[-1].split()[:2], ['R', f'{HW_REV:08x}'])
            whole = self.steps_577 if board == '577' else self.steps
            self.assertEqual(self.segment('patch_init', 0, whole)[:len(lines)], lines, 'the head of the patch init')

    def test_boards_the_bring_up_does_not_take_are_refused_before_any_a_die_write(self):
        """Another combination, a 577 strap with any other SKU bit, a 577 board whose dies are not
        the MT7975 and two known MT7977s, or with an E1 D-die: BRINGUP fails with the strap or the
        word that was not taken, and nothing has been written to an A-die."""
        e2 = 0x8B00
        cases = [  # (environment, the failure's argument, refused at the strap)
            (dict(RADIO_SMOKE_STRAP=f'{2 << 15:#x}'), 2 << 15, True),                     # 607
            (dict(RADIO_SMOKE_STRAP=f'{3 << 15:#x}'), 3 << 15, True),                     # 507
            (dict(RADIO_SMOKE_STRAP=f'{1 << 17:#x}'), 1 << 17, True),                     # 677, die 2 only
            (dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_STRAP=f'{STRAP_577 | 1 << 17:#x}'), STRAP_577 | 1 << 17, True),
            (dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_STRAP=f'{STRAP_577 | 1 << 18:#x}'), STRAP_577 | 1 << 18, True),
            (dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_STRAP=f'{STRAP_577 | 1 << 19:#x}'), STRAP_577 | 1 << 19, True),
            (dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_CHIP_ID0=f'{MT7976:#x}'), MT7976, False),
            (dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_CHIP_ID0='0'), 0, False),          # a die that does not answer
            (dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_CHIP_ID0='0x79758a01'), 0x79758A01, False),
            (dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_CHIP_ID1='0x79778a20'), 0x79778A20, False),
            (dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_CHIP_ID2=f'{MT7975:#x}'), MT7975, False),
            (dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_HW_REV='0x8a00'), 0x8A00, False),
        ]
        for environment, arg, at_strap in cases:
            with self.subTest(**environment):
                run = self.load('commands', self.eeprom_577, **environment)
                first = run['results'][0]
                self.assertEqual((first['name'], first['res'], first['fail'], first['state']),
                                 ('bringup', RADIO_ERR_HW, (HAL_FAIL_STATE, arg, 1), 0))
                lines = self.accesses(run)
                self.assertFalse([line for line in lines if line.startswith('AW')])
                self.assertFalse([line for line in lines if line.startswith('AR') and line.split()[3] != '02c'])
                if at_strap:
                    self.assertEqual(self.segment('bringup', 0, run), [f'R {STRAP:08x} {arg:08x}'])
                # (SELECT has no prerequisite; the harness keeps the failure record between commands)
                for r in run['results'][1:]:
                    if r['name'] != 'select':
                        self.assertIn(r['res'], (RADIO_ERR_ARG, RADIO_ERR_ORDER), r)
        self.assertEqual(self.steps['results'][0]['fail'], (0, 0, 0), f'and unit A\'s E2 ({e2:#x}) is taken')

    def test_a_577_boards_band_0_takes_no_rf_command(self):
        """With band 0 off every RF command of it is refused, bands 1 and 2's programs are the 677
        board's, and LOCKS reads bands 1 and 2 alone, in band order."""
        ops = pinned_rf_ops()
        on_677 = self.rfctl(*ops)
        args = [str(x) for op in ops for x in op]
        out = subprocess.run([str(self.binary), 'rfctl', *args], capture_output=True, text=True, check=True,
                             env=dict(os.environ, RADIO_SMOKE_BANDS='6')).stdout
        on_577 = [json.loads(line) for line in out.splitlines()]
        for op, a, b in zip(ops, on_677, on_577):
            band = op[0] >> 8 & 0xFF
            if op[0] & 0xFF == rf.RF_LOCKS:
                self.assertEqual([tuple(o) for o in b['ops']],
                                 [rf.ar(rf.reg(band, 4, r)) for r in (0xCA4, 0xCD1) for band in (1, 2)])
            elif band == 0:
                self.assertEqual(b['res'], CTL_BAD_ARG, op)
            else:
                self.assertEqual(b, a, op)


# --- the W1701K's MT7975, brought up by stages when asked (radio_cmd.h RADIO_MT7975_*) ---

DATA = ROOT / 'tests' / 'data' / 'mt7975'
MT7975_TOP, MT7975_INIT, MT7975_ON = 1, 2, 3
STATE_MT7975 = 1 << 23                  # radio_cmd.h RADIO_STATE_MT7975
EFUSE_RUN = '0x471=0x0a,0xba6=0xc0,0xba7=0x80'   # the RF-init trace's run: every die-0 branch taken
HAL_FAIL_ARG = 4


def expected(name):
    """A tests/data/mt7975/*.expect list: die-0 lines ('AR 0 ...', 'AW 0 ...') and D-die writes
    ('W addr value mask'), MediaTek's for the step, from the static decodes (the file says how)."""
    return [line for line in (DATA / f'{name}.expect').read_text().splitlines() if line and not line.startswith('#')]


def die0(lines):
    return [line for line in lines if line.startswith(('AR 0 ', 'AW 0 '))]


@unittest.skipUnless(CC, 'a native C compiler (cc) is needed')
class MT7975Stages(unittest.TestCase):
    """The W1701K's 2.4 GHz die, an MT7975, by its stages: each stage's die-0 accesses are
    MediaTek's, access for access and value for value from the die's measured power-on image, as
    the static decodes of the unit's stock firmware give them (tests/data/mt7975, generated outside
    the repository from MediaTek's code and tables, not from ours); transmit stays off; and nothing
    changes on any board unless a stage is asked. None of it has run on a unit."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        cls.binary = tmp / 'radio_smoke'
        subprocess.run([CC, '-std=c11', '-O2', '-Wall', '-Werror', '-fcommon', f'-I{ROOT / "include"}', f'-I{RADIO}',
                        '-o', str(cls.binary), str(ROOT / 'tests' / 'radio_smoke.c'), *map(str, SOURCES),
                        str(RADIO / 'tests' / 'mock.c')], check=True)
        cls.eeprom = tmp / 'eeprom-w1701k.bin'
        cls.eeprom.write_bytes(synthetic_eeprom_w1701k())
        cls.runs = {}

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_(self, mode, stage, efuse=EFUSE_RUN, **environment):
        key = (mode, stage, efuse, tuple(sorted(environment.items())))
        if key not in self.runs:
            env = dict(RADIO_SMOKE_BOARD='577', RADIO_SMOKE_MT7975=str(stage),
                       RADIO_SMOKE_DIE0_POR=str(DATA / 'die0-por.txt'), **environment)
            if efuse:
                env['RADIO_SMOKE_EFUSE'] = efuse
            self.runs[key] = RadioCode.load.__func__(self, mode, self.eeprom, **env)
        return self.runs[key]

    def segment(self, run, name, arg):
        return next(lines for n, a, lines in run['segments'] if (n, a) == (name, arg))

    def results(self, run):
        return {(r['name'], r['arg']): r for r in run['results']}

    def assert_mediateks(self, lines, name):
        """The segment's die-0 accesses are the expect file's exactly, in order, and its D-die
        writes appear among the segment's D-die writes in that order, at their places between the
        die-0 accesses (other D-die traffic is the per-band init's own)."""
        want, at = expected(name), 0
        for line in lines:
            f = line.split()
            if line.startswith(('AR 0 ', 'AW 0 ')):
                self.assertLess(at, len(want), f'{name}: more die-0 accesses than MediaTek\'s: {line}')
                self.assertEqual(line, want[at], f'{name}: access {at}')
                at += 1
            elif f[0] == 'W' and at < len(want) and want[at].startswith('W '):
                addr, value, mask = (int(x, 16) for x in want[at].split()[1:])
                if int(f[1], 16) == addr and int(f[2], 16) & mask == value:
                    at += 1
        self.assertEqual(at, len(want), f'{name}: stopped at {want[at] if at < len(want) else None}')

    def test_without_a_stage_a_577_board_is_brought_up_as_before(self):
        """Stage 0 asked explicitly is the default: the access log and results of a 577 board
        brought up without the argument, and die 0's chip ID the only die-0 access."""
        for mode in ('steps', 'commands'):
            plain = RadioCode.load.__func__(self, mode, self.eeprom, RADIO_SMOKE_BOARD='577')
            zero = self.run_(mode, 0)
            self.assertEqual((zero['log'], zero['stderr']), (plain['log'], plain['stderr']), mode)
            self.assertEqual(die0(self.accesses(zero)), [f'AR 0 f 02c {MT7975:08x}'])

    def accesses(self, run):
        return [line for _, _, lines in run['segments'] for line in lines]

    def test_a_stage_is_refused_on_a_677_board_and_beyond_on(self):
        """On a 677 board, or as a stage above ON: BRINGUP fails with the argument recorded and
        nothing written but the strap read."""
        for env, stage in ((dict(RADIO_SMOKE_BOARD='677'), MT7975_TOP), (dict(), 4)):
            run = RadioCode.load.__func__(self, 'commands', self.eeprom, RADIO_SMOKE_MT7975=str(stage),
                                          **dict(dict(RADIO_SMOKE_BOARD='577'), **env))
            first = run['results'][0]
            self.assertEqual((first['name'], first['res'], first['fail'][:2], first['state']),
                             ('bringup', RADIO_ERR_HW, (HAL_FAIL_ARG, stage), 0))
            self.assertEqual(self.segment(run, 'bringup', stage), [f'R {STRAP:08x} {self.strap(env):08x}'])

    def strap(self, env):
        return 0 if env.get('RADIO_SMOKE_BOARD') == '677' else STRAP_577

    def test_top_writes_mediateks_patch_init_of_die_0_and_nothing_else(self):
        """Stage TOP: the AFE pulse (and on band 1 with eFuse 0x471 = 0xa), the MT7975 TOP init and
        the trims, as MediaTek's patch; without eFuse bytes the trims and the band-1 pulse are left
        out as MediaTek's are. Die 0 stays off: band 0's steps and commands are refused, the state
        has RADIO_STATE_MT7975 and RADIO_STATE_OFF(0), and nothing else reaches die 0."""
        for efuse, name in ((EFUSE_RUN, 'patch'), ('', 'patch-noefuse')):
            run = self.run_('steps', MT7975_TOP, efuse)
            lines = self.segment(run, 'patch_init', MT7975_TOP)
            self.assertEqual(die0(lines).count(f'AR 0 f 02c {MT7975:08x}'), 1, 'the chip ID read once')
            self.assert_mediateks([line for line in lines if line != f'AR 0 f 02c {MT7975:08x}'], name)
            others = [line for n, a, seg in run['segments'] if n != 'patch_init' for line in die0(seg)]
            self.assertEqual(others, [], 'die 0 is written by the patch init alone')
            r = self.results(run)
            self.assertEqual(r[('patch_init', MT7975_TOP)]['state'], IDENTIFIED | PATCH_INIT | OFF(0) | STATE_MT7975)
            for step in (('band', 0), ('rf_init', 0), ('setup', 0), ('capture', 0), ('rate', 0), ('select', 0)):
                self.assertEqual(r[step]['res'], RADIO_ERR_ARG, step)
            self.assertEqual(r[('post', 0)]['res'], 0)

    def test_init_runs_mediateks_band_0_init_rf_init_and_tail_on_die_0(self):
        """Stage INIT: MediaTek's boot-time E90 pass (chain 0xe90 [30]) in the common init, band 0's
        per-band PHY init with the MT7975 TOP-init branch, die 0's RF init
        (MediaTek's tables and the RC calibration on k 1, its code to k 0, 2, 3) and the tail's FEM
        and E90 words, each as MediaTek's; band 0 still takes no command."""
        run = self.run_('steps', MT7975_INIT)
        self.assert_mediateks(self.segment(run, 'common', 0), 'common')     # MediaTek's boot-time E90 pass
        self.assert_mediateks(self.segment(run, 'band', 0), 'band')
        self.assert_mediateks(self.segment(run, 'rf_init', 0), 'rfinit')
        self.assert_mediateks(self.segment(run, 'post', 0), 'post')
        r = self.results(run)
        for step in (('band', 0), ('rf_init', 0), ('post', 0)):
            self.assertEqual((r[step]['res'], r[step]['fail']), (0, (0, 0, 0)), step)
        self.assertEqual(r[('post', 0)]['state'], IDENTIFIED | PATCH_INIT | COMMON | POOL | POST | OFF(0) | STATE_MT7975 |
                         sum(BAND(b) | RF(b) for b in range(3)))
        for step in (('setup', 0), ('capture', 0), ('rate', 0), ('select', 0), ('dcoc', 0)):
            self.assertEqual(r[step]['res'], RADIO_ERR_ARG, step)

    def test_band_0s_d_die_words_are_a_677_boards_but_for_the_top_init(self):
        """The per-band PHY init of band 0 writes the D-die words a 677 board's band 0 does (MediaTek
        takes AdieSel 5 like 6 there, the decode's emulation found), but the TOP init's."""
        run = self.run_('steps', MT7975_INIT)
        top_init = {0x830AD480, 0x830AD49C, 0x830AD4A0}
        dd = lambda lines: [line for line in lines if line[0] in 'WR' and int(line.split()[1], 16) not in top_init  # noqa: E731
                            and not line.startswith(f'R {STRAP:08x} ')]
        w677 = RadioCode.load.__func__(self, 'steps', self.eeprom)
        self.assertEqual(dd(self.segment(run, 'band', 0)), dd(self.segment(w677, 'band', 0)))

    def test_on_sets_band_0_up_with_mediateks_channel_set_and_synthesizer(self):
        """Stage ON: band 0 on (no RADIO_STATE_OFF), SETUP band 0 at 2442 MHz / 160 MHz writes the
        MT7975's channel-set A-die part and its synthesizer as MediaTek's (with our four health
        reads after it) and the AdieSel-5 FCB words, RATE rewrites the A-die part alone; SETUP with
        its DCOC (commands) and the DCOC step and command run band 0's DCOC (held to MediaTek's in
        test_firmware_mt7975_dcoc); bands 1 and 2 as before."""
        for mode in ('steps', 'commands'):
            run = self.run_(mode, MT7975_ON)
            r = self.results(run)
            setup = self.segment(run, 'setup', 0)
            if mode == 'steps':                         # SETUP with RADIO_CHAN_NO_DCOC
                self.assert_mediateks(setup, 'setup')
            else:                                       # SETUP with its DCOC: test_firmware_mt7975_dcoc
                self.assertEqual(die0(setup)[:len(die0(expected('setup')))], die0(expected('setup')))
            fcb = [tuple(int(x, 16) for x in line.split()[1:3]) for line in expected('fcb')]
            writes = [tuple(int(x, 16) for x in line.split()[1:3]) for line in setup if line.startswith('W ')]
            self.assertEqual([w for w in writes if w[0] in {a for a, _ in fcb}], fcb)
            rates = [lines for n, a, lines in run['segments'] if (n, a) == ('rate', 0)]
            self.assertEqual([die0(lines) for lines in rates], [expected('rate-bw40'), expected('rate-bw160')])
            self.assertEqual(r[('setup', 0)]['res'], 0, mode)
            self.assertEqual(r[('capture', 0)]['res'], 0, mode)
            self.assertEqual((r[('dcoc', 0)]['res'], r[('dcoc', 0)]['fail']), (0, (0, 0, 0)), mode)
            self.assertFalse(r[('setup', 0)]['state'] & OFF(0))
            self.assertTrue(r[('setup', 0)]['state'] & STATE_MT7975)
            for band in (1, 2):
                self.assertEqual(r[('setup', band)]['res'], 0)

    def test_nothing_of_the_stages_can_transmit_or_reach_a_hazard(self):
        """In every stage: the MAC's transmit stays disabled in every ARB_SCR word written; die 0's
        chain-state templates get only RF init's values (MediaTek's table values) and the software
        pair 0x1e4 / 0x1e8 (the DCOC's) no transmit bit; no die-0 index is unaligned or in a bank above k 3; of TOP
        0x200..0x2ff only MediaTek's two writes, and no read; no ROM routine but the pool layout."""
        arb = {'820e3000', '820f3000', '830e3000'}
        for stage in (MT7975_TOP, MT7975_INIT, MT7975_ON):
            for mode in ('steps', 'commands'):
                run = self.run_(mode, stage)
                for line in self.accesses(run):
                    f = line.split()
                    if f[0] == 'W' and f[1] in arb:
                        self.assertTrue(int(f[2], 16) & 0x100, line)
                    if line.startswith('# rom call'):
                        self.assertEqual(line, '# rom call 00822b92(100, 0, 1c0, 1)')
                    if f[0] not in ('AR', 'AW') or f[1] != '0':
                        continue
                    k, idx, value = int(f[2], 16), int(f[3], 16), int(f[4], 16)
                    self.assertTrue(k <= 3 or k == 15, line)
                    self.assertEqual(idx % 4, 0, line)
                    if k == 15 and 0x200 <= idx <= 0x2FF:
                        self.assertIn(line, ('AW 0 f 2c4 00000000', 'AW 0 f 2c8 00000072'))
                    if f[0] == 'AW' and k <= 3 and idx in (0x1E4, 0x1E8):    # the DCOC's receive states, then 0
                        self.assertFalse(value & (0x01F80004 | 3 << 28), line)
                    elif f[0] == 'AW' and k <= 3 and (0x1D4 <= idx <= 0x1E8 or idx == 0x250):
                        self.assertIn((idx, value), ((0x1D8, 0x01F823C5), (0x1D4, 0x001023C5), (0x1DC, 0x0013FBCB)), line)

    def rfctl(self, *ops):
        args = [str(x) for op in ops for x in op]
        out = subprocess.run([str(self.binary), 'rfctl', *args], capture_output=True, text=True, check=True,
                             env=dict(os.environ, RADIO_SMOKE_BANDS='7', RADIO_SMOKE_RFCTL_MT7975='1')).stdout
        return [json.loads(line) for line in out.splitlines()]

    def test_of_the_rf_commands_band_0_takes_each_in_its_own_form(self):
        """On the MT7975: TUNE within 2400..2500 MHz (nothing judged of its health words), GAIN and
        BAND as on any band, the others in its own forms where it has one (the tests below); LOCKS
        reads band 0 by its done word k 0 0xd7c and its VCO band code k 0 0xd70, in the places of
        the other bands' status and tuning voltage. Bands 1 and 2 as on a 677 board."""
        m = 1_000_000
        tune, low, high, gain, band, hold, rephase, filt, trim, status, locks = self.rfctl(
            (rf.RF_TUNE, 2437 * m, 0), (rf.RF_TUNE, 2399 * m, 0), (rf.RF_TUNE, 2501 * m, 0), (rf.RF_GAIN, 2, 9),
            (rf.RF_BAND, 0, 0), (rf.RF_HOLD, 2438 * m, 0), (rf.RF_REPHASE, 1, 0), (rf.RF_FILTER, 20, 0),
            (rf.RF_TRIM, 7, 0), (rf.RF_STATUS, 0, 0), (rf.RF_LOCKS, 0, 0))
        self.assertEqual(tune['res'], 0)
        self.assertEqual(tune['check'], 0xFFFFFFFF)
        self.assertEqual([low['res'], high['res']], [CTL_BAD_ARG] * 2)
        q = round(2437 * m * (1 << 20) / 30_000_000)              # N.F = LO / 30 MHz in Q20
        self.assertEqual(tune['lo'] | tune['lo_hi'] << 32, round(q * 30_000_000 / (1 << 20)))
        ops = [tuple(o) for o in tune['ops']]
        self.assertEqual(ops[0], rf.w32(0x8300FC00, 2437000))
        self.assertEqual([o for o in ops if o[0] == rf.AW and o[1] == rf.reg(0, 0, 0xC6C)], [rf.aw(rf.reg(0, 0, 0xC6C), 0x8513BBBC)])
        self.assertEqual([o for o in ops if o[0] == rf.AW and o[1] == rf.reg(0, 0, 0xC70)], [rf.aw(rf.reg(0, 0, 0xC70), 0x4C29)])
        self.assertEqual(ops[tune['out']:], [rf.ar(rf.reg(0, 0, i)) for i in (0xD7C, 0xD70, 0xD74, 0xD78)])
        self.assertFalse([o for o in ops if o[0] & 0xFF in (rf.AW, rf.ARMW, rf.AR, rf.APOLL) and
                          (o[1] & 3 or o[1] >> 12 & 15 not in (0, 1, 2, 3, 15) or o[1] >> 16)],
                         'die 0 alone, aligned, k 0..3 and TOP only')
        self.assertEqual(len([o for o in ops if o[0] & 0xFF == rf.APOLL]), 12, 'three rounds of the done poll on each chain')
        for p in (gain, band, hold, rephase, filt, trim, status):
            self.assertEqual(p['res'], 0)
        self.assertEqual([tuple(o) for o in locks['ops']],
                         [rf.ar(rf.reg(0, 0, 0xD7C)), rf.ar(rf.reg(1, 4, 0xCA4)), rf.ar(rf.reg(2, 4, 0xCA4)),
                          rf.ar(rf.reg(0, 0, 0xD70)), rf.ar(rf.reg(1, 4, 0xCD1)), rf.ar(rf.reg(2, 4, 0xCD1))])
        on, plain = self.rfctl(*pinned_rf_ops()), RadioCode.rfctl(self, *pinned_rf_ops())
        for op, a, b in zip(pinned_rf_ops(), plain, on):
            if op[0] >> 8 & 0xFF in (1, 2) and op[0] & 0xFF != rf.RF_LOCKS:
                self.assertEqual(b, a, op)

    # --- the MT7975's own forms of the RF commands ---

    # MediaTek's rows (WM 0xe00b8f8e, mt7975.h MT7975_RXF_ROWS) by the class: 0x160 [31:30], 0xb04
    # [7:6], 0xb00 [29:24], 0xe2c = 0xe30.
    RXF_ROWS = {0: (0, 0, 0x08, 0x10001000), 1: (1, 1, 0x10, 0x10001000), 2: (2, 2, 0x20, 0x10001000),
                3: (3, 2, 0x20, 0x10141014)}

    def test_filter_writes_mediateks_class_words_of_its_code(self):
        """FILTER on the MT7975: per chain the channel set's five class words, in its order, from
        MediaTek's row of the code (20 << code MHz; 320 MHz takes the 160 MHz row, the widest
        there is), then every chain's 0x160, 0xb04, 0xb00 and 0xe2c read back; nothing judged.
        Widths that are no code refused."""
        ops = lambda p: [tuple(o) for o in p['ops']]    # noqa: E731
        progs = self.rfctl(*((rf.RF_FILTER, mhz, 0) for mhz in (20, 40, 80, 160, 320)))
        for code, p in enumerate(progs):
            f160, fb04, fb00, e2c = self.RXF_ROWS[min(code, 3)]
            writes = []
            for k in range(4):
                writes += [rf.armw(rf.reg(0, k, 0x160), 0xC0000000, f160 << 30), rf.armw(rf.reg(0, k, 0xB04), 0xC0, fb04 << 6),
                           rf.armw(rf.reg(0, k, 0xB00), 0x3F000000, fb00 << 24), rf.aw(rf.reg(0, k, 0xE2C), e2c),
                           rf.aw(rf.reg(0, k, 0xE30), e2c)]
            reads = [rf.ar(rf.reg(0, k, r)) for r in (0x160, 0xB04, 0xB00, 0xE2C) for k in range(4)]
            self.assertEqual(ops(p), writes + reads, code)
            self.assertEqual((p['res'], p['out'], p['check'], p['lo']), (0, 20, 0xFFFFFFFF, 0))
            self.assertEqual(p['count'] - p['out'], rf.RF_OUT_MAX)
        self.assertEqual(ops(progs[4]), ops(progs[3]), '320 MHz is the 160 MHz row')
        self.assertEqual([p['res'] for p in self.rfctl((rf.RF_FILTER, 10, 0), (rf.RF_FILTER, 640, 0), (rf.RF_FILTER, 0, 0),
                                                       (rf.RF_FILTER, 30, 0))], [CTL_BAD_ARG] * 4)

    def test_filter_writes_what_mediateks_channel_set_writes_for_that_class(self):
        """Applied where MediaTek's own RATE found the words (tests/data/mt7975 rate-*.expect, from
        its code, not ours), FILTER of the class's width leaves every chain's class words as that
        RATE does: 40 MHz the BW40 words, 160 and 320 MHz the BW160 words."""
        for name, mhz in (('rate-bw40', 40), ('rate-bw160', 160), ('rate-bw160', 320)):
            read, wrote = {}, {}
            for line in expected(name):
                f = line.split()
                if f[0] in ('AR', 'AW') and f[2] != 'f' and int(f[3], 16) in (0x160, 0xB04, 0xB00, 0xE2C, 0xE30):
                    (read if f[0] == 'AR' else wrote).setdefault((int(f[2]), int(f[3], 16)), int(f[4], 16))
            p = self.rfctl((rf.RF_FILTER, mhz, 0))[0]
            mine = {}
            for o in p['ops'][:p['out']]:
                key = (o[1] >> 12 & 15, o[1] & 0xFFF)
                mine[key] = (read[key] & ~o[2]) | o[3] if o[0] == rf.ARMW else o[2]
            self.assertEqual(mine, wrote, (name, mhz))
            self.assertEqual(len(mine), 20)

    def test_trim_sets_the_rc_code_on_the_banks_the_rc_calibration_does(self):
        """TRIM on the MT7975: in chain order, 0xe20 [12:8] = the code with [16] on k 0, k 2 and k 3,
        and k 1's word read: MediaTek's RC calibration writes the code there and never on k 1, its
        measuring bank (tests/data/mt7975/rfinit.expect: of k 1's 0xe20 only the start bit moves).
        Codes above 31 refused."""
        p = self.rfctl((rf.RF_TRIM, 7, 0))[0]
        self.assertEqual([tuple(o) for o in p['ops']],
                         [rf.armw(rf.reg(0, 0, 0xE20), 0x11F00, 7 << 8 | 0x10000), rf.ar(rf.reg(0, 1, 0xE20)),
                          rf.armw(rf.reg(0, 2, 0xE20), 0x11F00, 7 << 8 | 0x10000),
                          rf.armw(rf.reg(0, 3, 0xE20), 0x11F00, 7 << 8 | 0x10000)])
        self.assertEqual((p['out'], p['check'], p['count']), (0, 0xFFFFFFFF, 4))
        moved = {int(f[2]) for f in (line.split() for line in expected('rfinit')) if f[0] == 'AW' and f[3] == 'e20'
                 and int(f[4], 16) & 0x11F00 != 0x0CE01000 & 0x11F00}
        self.assertEqual(moved, {0, 2, 3}, 'the banks whose code field or [16] MediaTek writes')
        self.assertEqual([q['res'] for q in self.rfctl((rf.RF_TRIM, 31, 0), (rf.RF_TRIM, 32, 0))], [0, CTL_BAD_ARG])

    def test_status_reads_its_synthesizer_filter_and_gain_words(self):
        """STATUS on the MT7975: k 0's INT and VT words, its done word and VCO band code word, every
        chain's 0x160 and 0xb00, every chain's RXGAIN: 16 result words."""
        csd = lambda chain: 0x83000000 + (chain << 16) + 0xC4    # noqa: E731
        p = self.rfctl((rf.RF_STATUS, 0, 0))[0]
        self.assertEqual([tuple(o) for o in p['ops']],
                         [rf.ar(rf.reg(0, 0, r)) for r in (0xC6C, 0xC70, 0xD7C, 0xD70)] +
                         [rf.ar(rf.reg(0, k, 0x160)) for k in range(4)] + [rf.ar(rf.reg(0, k, 0xB00)) for k in range(4)] +
                         [rf.r32(csd(c)) for c in range(4)])
        self.assertEqual((p['res'], p['out'], p['check'], p['count']), (0, 0, 0xFFFFFFFF, rf.RF_OUT_MAX))

    def test_rephase_takes_a_chain_as_mediateks_dc_calibration_does(self):
        """REPHASE on the MT7975: the chain's software state to the receive state 0x0003fbcb (what
        MediaTek's coarse RX DC calibration writes there, WM 0xe004e48e), the override's [31] set
        by a read-modify-write (as MediaTek's), 1 ms, the blocks off, the override 0: no transmit
        bit anywhere, no other chain or register touched. Chain 4 refused (the die has four)."""
        for chain in range(4):
            p = self.rfctl((rf.RF_REPHASE, chain, 0))[0]
            sw, ovr = rf.reg(0, chain, 0x1E4), rf.reg(0, chain, 0x1E8)
            self.assertEqual([tuple(o) for o in p['ops']],
                             [rf.aw(sw, 0x0003FBCB), rf.armw(ovr, 0x80000000, 0x80000000), rf.delay(1000), rf.aw(sw, 0),
                              rf.aw(ovr, 0)], chain)
            self.assertEqual((p['res'], p['out'], p['check']), (0, 0, 0xFFFFFFFF))
        self.assertFalse((0x0003FBCB | 0x80000000) & (0x01F80004 | 1 << 28 | 1 << 29), 'no transmit block or detector')
        self.assertEqual(self.rfctl((rf.RF_REPHASE, 4, 0))[0]['res'], CTL_BAD_ARG)

    def test_hold_moves_its_frequency_words_alone_within_4_mhz_of_the_lock(self):
        """HOLD on the MT7975 (ours): the SX mailbox word, VT and the INT word with its load strobe
        (the words a TUNE to the same LO writes), 500 us, TUNE's four health reads; nothing of the
        lock step. Within 4 MHz of where the band last locked (not of its last LO) and of TUNE's
        range; refused with no lock."""
        m = 1_000_000
        tune, hold, there = self.rfctl((rf.RF_TUNE, 2437 * m, 0), (rf.RF_HOLD, 2440_500_000, 0), (rf.RF_TUNE, 2440_500_000, 0))
        words = {r: [o[2] for o in there['ops'] if o[0] == rf.AW and o[1] == rf.reg(0, 0, r)][-1] for r in (0xC6C, 0xC70)}
        self.assertEqual([tuple(o) for o in hold['ops']],
                         [rf.w32(0x8300FC00, 2_440_500), rf.aw(rf.reg(0, 0, 0xC70), words[0xC70]),
                          rf.aw(rf.reg(0, 0, 0xC6C), words[0xC6C]), rf.delay(500)] +
                         [rf.ar(rf.reg(0, 0, r)) for r in (0xD7C, 0xD70, 0xD74, 0xD78)])
        self.assertTrue(words[0xC6C] >> 31, 'the load strobe')
        self.assertEqual((hold['res'], hold['out'], hold['check']), (0, 4, 0xFFFFFFFF))
        self.assertEqual(hold['lo'] | hold['lo_hi'] << 32, radio.actual_lo(0, 2_440_500_000, mt7975=True))
        self.assertEqual(self.rfctl((rf.RF_HOLD, 2440 * m, 0))[0]['res'], CTL_BAD_ARG, 'never locked')
        # (the lock's LO is the one its words give, 2437000008 Hz, and the reach allows 1 kHz for that)
        self.assertEqual(radio.actual_lo(0, 2437 * m, mt7975=True), 2437 * m + 8)
        res = [p['res'] for p in self.rfctl(
            (rf.RF_TUNE, 2437 * m, 0), (rf.RF_HOLD, 2441 * m, 0), (rf.RF_HOLD, 2433 * m, 0), (rf.RF_HOLD, 2441 * m + 1009, 0),
            (rf.RF_HOLD, 2433 * m - 993, 0), (rf.RF_HOLD, 2441 * m, 0), (rf.RF_HOLD, 2442 * m, 0),   # 1 from the LO, 5 from the lock
            (rf.RF_TUNE, 2402 * m, 0), (rf.RF_HOLD, 2400 * m, 0), (rf.RF_HOLD, 2399 * m, 0),
            (rf.RF_TUNE, 2498 * m, 0), (rf.RF_HOLD, 2500 * m, 0), (rf.RF_HOLD, 2501 * m, 0))]
        self.assertEqual(res, [0, 0, 0, CTL_BAD_ARG, CTL_BAD_ARG, 0, CTL_BAD_ARG, 0, 0, CTL_BAD_ARG, 0, 0, CTL_BAD_ARG])
        self.assertEqual(rf.MT7975_HOLD_REACH_HZ, 4 * m, 'the host says what the unit does')

    GUARD_CHECK = r'''
#include <stdio.h>
#include <stdlib.h>
#include "guard.h"
/* argv[1]: the radio state word (hex); stdin: "reg read value" per A-die transaction (hex, 0/1,
 * hex); stdout: "denied" or "run" per line, by ctl_die_off_denied as the interpreter judges every
 * A-die transaction of an RF program (stream/ctl.h ctl_adie). */
int main(int argc, char **argv)
{
	unsigned reg, read, value, state = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 16) : 0;

	while (scanf("%x %u %x", &reg, &read, &value) == 3)
		puts(ctl_die_off_denied(reg, (int)read, value, state) ? "denied" : "run");
	return 0;
}
'''
    # radio_cmd.h: a W1701K brought up with its MT7975 on, band 0 set up and captured
    STATE_7975_ON = (0x2663866F & ~(1 << 17)) | STATE_MT7975 | 1 << 4 | 1 << 8 | 1 << 20 | 1 << 24

    def test_the_guard_runs_every_op_of_every_mt7975_program(self):
        """Every A-die transaction of every MT7975 program, judged as the interpreter judges RF
        programs (stream/guard.h ctl_die_off_denied with the MT7975 on): none denied. Each
        read-modify-write's write is the word it computes from die 0's power-on image as the
        programs before it left it. The judge is live: a transmit template write is denied."""
        tool = Path(self.tmp.name) / 'die_guard'
        source = Path(self.tmp.name) / 'die_guard.c'
        source.write_text(self.GUARD_CHECK)
        subprocess.run([CC, '-std=c11', '-O2', '-Wall', '-Wno-unused-function', f'-I{ROOT / "include"}',
                        f'-I{ROOT / "firmware" / "stream"}', '-o', str(tool), str(source)], check=True)
        m = 1_000_000
        commands = [(rf.RF_TUNE, 2437 * m, 0), (rf.RF_HOLD, 2440 * m, 0), (rf.RF_GAIN, 2, 9), (rf.RF_GAIN, rf.RF_GAIN_AGC, 0),
                    (rf.RF_TRIM, 7, 0), (rf.RF_STATUS, 0, 0), (rf.RF_LOCKS, 0, 0), (rf.RF_BAND, 0, 0)]
        commands += [(rf.RF_FILTER, mhz, 0) for mhz in (20, 40, 80, 160, 320)] + [(rf.RF_REPHASE, k, 0) for k in range(4)]
        die = {}
        for line in (DATA / 'die0-por.txt').read_text().splitlines():
            if line and not line.startswith('#'):
                k, index, value = line.split()
                die[rf.reg(0, 15 if k == 'f' else int(k), int(index, 16))] = int(value, 16)
        transactions = []
        for p in self.rfctl(*commands):
            self.assertEqual(p['res'], 0)
            for op, a, b, c in p['ops']:
                code = op & 0xFF
                if code in (rf.AR, rf.APOLL):
                    transactions.append((a, 1, 0))
                elif code == rf.AW:
                    transactions.append((a, 0, b))
                    die[a] = b
                elif code == rf.ARMW:
                    die[a] = (die.get(a, 0) & ~b) | c
                    transactions += [(a, 1, 0), (a, 0, die[a])]
                else:
                    self.assertIn(code, (rf.W32, rf.RMW32, rf.R32, rf.DELAY), 'no SAR, no other A-die op')
        self.assertGreater(len(transactions), 250)
        lines = ''.join(f'{a:x} {r} {v:x}\n' for a, r, v in transactions + [(rf.reg(0, 0, 0x1D8), 0, 0)])
        out = subprocess.run([str(tool), f'{self.STATE_7975_ON:x}'], input=lines, capture_output=True, text=True,
                             check=True).stdout.split()
        self.assertEqual(out[-1], 'denied', 'the transmit template')
        denied = [f'{"AR" if r else "AW"} {a:#x} {v:#x}' for (a, r, v), verdict in zip(transactions, out) if verdict != 'run']
        self.assertEqual(denied, [])
        self.assertEqual(len(out), len(transactions) + 1)


if __name__ == '__main__':
    unittest.main()
