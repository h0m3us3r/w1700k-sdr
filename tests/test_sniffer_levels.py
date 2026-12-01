# SPDX-License-Identifier: MIT
"""What the sniffer says a frame's level is, in dBm (sniffer/src/sniff.c, capture.c).

The receiver has no calibration. What it measures of a frame is how far the frame is over the
noise in its channel, and what it says is that far over a figure: what the noise of its front
end is taken to be (--noise-dbm, -95 unless said). These tests replay one recording of a
receiver whose gain goes down and comes back, as the daemon's own ladder of gains does on a
unit, with noise behind the gain that does not go down with it: so that the frames, sent three
times at the same levels, are under the same noise the first and the third time and under
relatively more of it the second. They must be given the same level all three times once the
daemon is told of the steps (--gain-steps here; on a unit it makes them itself), and by a
measured figure (--cal) as well."""
import shutil
import subprocess
import tempfile
import unittest

import sniffer_build as build
import sniffer_pcap as pcap

try:
    import numpy as np
    import test_sniffer_wideband as wide
    import wifi_ref as w
except ImportError:
    np = None

NEEDS = unittest.skipUnless(np is not None and build.have_compiler(), 'needs NumPy and a C compiler')
FS = 160e6
NOISE = -95                 # what the daemon takes the front end's noise to be, unasked
DOWN, UP = 0.012, 0.033     # when the gain goes down, and when it is back
LESS = 17.5                 # by how much: the ladder's fourth rung (LNA 1) under its first
BEHIND = 5.0                # the noise behind the gain, rms, where the front end's is 20
STEPS = f'{DOWN}:{LESS},{UP}:0'


def receiver(steps, behind_rms, seed=3):
    """What a receiver whose gain is changed does to what its front end takes in: from each
    step's time on it is that many dB down, and under it lies the noise of what comes behind
    the gain, which stays."""
    def through(x):
        gain = np.ones(len(x))
        for at, less_db in steps:
            gain[int(round(at * FS)):] = 10 ** (-less_db / 20)
        rng = np.random.default_rng(seed)
        behind = (rng.standard_normal(len(x)) + 1j * rng.standard_normal(len(x))) * behind_rms / np.sqrt(2)
        return x * gain + behind
    return through


@NEEDS
class LevelsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        r = cls.replay = wide.Replay(cls.tmp.name, 0.068, seed=11)
        beacons = {ch: w.beacon(f'network {ch}', channel=ch) for ch in (1, 6, 11)}
        data = w.data_frame(bytes(range(200)))
        # the same three beacons at the full gain, with the gain down, and with it back
        for when, base in (('full', 0.003), ('down', 0.024), ('back', 0.058)):
            for k, (ch, snr_db) in enumerate(((1, 25), (6, 30), (11, 20))):
                r.add(f'channel {ch}, {when}', 'ofdm', w.ofdm_ppdu(beacons[ch], 6), ch, base + 0.003 * k, snr_db,
                      [beacons[ch]], rate=6, when=when)
        r.add('HT, full', 'ht', w.ht_ppdu(data, 7), 13, 0.0104, 32, [data], mcs=7, when='full')
        cls.path = r.write(through=receiver([(DOWN, LESS), (UP, 0.0)], BEHIND))
        cls.cache = {}

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_it(self, *args, header='radiotap', where=False):
        """The capture of the recording replayed with `args` (once: it is the same every time);
        with `where`, the file it is in as well."""
        key = (args, header)
        if key not in self.cache:
            _, _, cap, path = self.replay.run(self.path, *args, frames='all', header=header)
            self.assertEqual(len(cap['records']), len(self.replay.sent), 'every frame, once')
            self.cache[key] = cap, path
        return self.cache[key] if where else self.cache[key][0]

    def of(self, cap, s):
        """The record of what was sent as `s`."""
        ppi = cap['linktype'] == pcap.LINKTYPE_PPI
        freq = round(w.channel_hz(s['channel']) / 1e6)
        (r,) = [r for r in cap['records'] if (r['ppi']['common']['freq'] if ppi else r['radiotap']['freq']) == freq
                and abs(r['t_ns'] - s['at'] * 1e9) < 2000]
        return r

    def sent(self, when):
        return [s for s in self.replay.sent if s['when'] == when and s['kind'] == 'ofdm']

    def levels(self, cap, when):
        """(signal, noise) in dBm of the three beacons sent `when`, in the order of their channels."""
        return [(self.of(cap, s)['radiotap'].get('dbm_antsignal'), self.of(cap, s)['radiotap'].get('dbm_antnoise'))
                for s in self.sent(when)]

    def packets(self, cap, when):
        return sorted(self.of(cap, s)['packet'] for s in self.sent(when))

    # ---- by the noise ------------------------------------------------------------------------------

    def test_a_frame_is_as_far_over_the_figure_as_over_the_noise(self):
        cap = self.run_it()
        for s in self.replay.sent:
            if s['when'] != 'full':
                continue
            rt = self.of(cap, s)['radiotap']
            self.assertEqual(rt['dbm_antnoise'], NOISE, s['name'])
            # how far it was sent over the noise, as well as the receiver finds that ...
            self.assertAlmostEqual(rt['dbm_antsignal'] - NOISE, s['snr_db'], delta=2.5, msg=s['name'])
            # ... which is what its levels against full scale say too
            self.assertAlmostEqual(rt['dbm_antsignal'] - NOISE, rt['db_antsignal'] - rt['db_antnoise'], delta=1,
                                   msg=s['name'])

    def test_ppi_says_the_same_levels(self):
        radiotap, ppi = self.run_it(), self.run_it(header='ppi')
        for s in self.replay.sent:
            rt, p = self.of(radiotap, s)['radiotap'], self.of(ppi, s)['ppi']
            said = (rt['dbm_antsignal'], rt['dbm_antnoise'])
            self.assertEqual((p['common']['dbm_antsignal'], p['common']['dbm_antnoise']), said, s['name'])
            if s['kind'] == 'ht':       # and again in the field an HT frame has, for the one antenna there is
                self.assertEqual((p['ht']['dbm_antsignal'], p['ht']['dbm_antnoise']), said)
        self.assertIn('ht', self.of(ppi, self.replay.sent[-1])['ppi'])

    def test_another_figure_moves_every_level_with_it(self):
        usual, other = self.run_it(), self.run_it('--noise-dbm', '-88')
        for when in ('full', 'down', 'back'):
            self.assertEqual(self.levels(other, when), [(sig + 7, noise + 7) for sig, noise in self.levels(usual, when)])
        # a figure with a fraction is a figure too
        half = self.run_it('--noise-dbm', '-88.5')
        for (sig, noise), (was, _) in zip(self.levels(half, 'full'), self.levels(other, 'full')):
            self.assertIn(was - sig, (0, 1))
            self.assertIn(noise, (-88, -89))

    def test_without_a_figure_no_level_is_said(self):
        cap = self.run_it('--noise-dbm', 'none')
        for s in self.replay.sent:
            rt = self.of(cap, s)['radiotap']
            self.assertNotIn('dbm_antsignal', rt)
            self.assertNotIn('dbm_antnoise', rt)
            self.assertIn('db_antsignal', rt, 'against full scale it still is')
        ppi = self.run_it('--noise-dbm', 'none', header='ppi')
        for s in self.replay.sent:
            p = self.of(ppi, s)['ppi']
            self.assertEqual((p['common']['dbm_antsignal'], p['common']['dbm_antnoise']), (None, None), 'PPI: not known')
            if s['kind'] == 'ht':
                self.assertEqual((p['ht']['dbm_antsignal'], p['ht']['dbm_antnoise']), (None, None))

    def test_what_is_not_a_figure_is_refused(self):
        for said in ('', 'loud', '-95dBm', '-200', '-121', '-59', '0', '95', 'nan', 'inf'):
            result = subprocess.run([build.sniffd(), '--replay', str(self.path), '--noise-dbm', said],
                                    capture_output=True, text=True, env=build.ENV)
            self.assertEqual(result.returncode, 2, said)
            self.assertIn('--noise-dbm: a level from -120 to -60, or none', result.stderr, said)
        for said in ('-120', '-60'):
            self.replay.run(self.path, '--noise-dbm', said)

    # ---- the gain goes down, and comes back -----------------------------------------------------------

    def test_untold_of_the_gain_the_frames_read_weaker_than_they_were(self):
        # What this is all for. With the gain 17.5 dB down the front end's noise is that far
        # down too, and the noise behind the gain is not: the channel's noise is down by some
        # 11 dB only, and a frame is that much less far over it than it is over the front end's.
        cap = self.run_it()
        for (full, _), (down, noise) in zip(self.levels(cap, 'full'), self.levels(cap, 'down')):
            self.assertTrue(5 <= full - down <= 8, (full, down))
            self.assertEqual(noise, NOISE)

    def test_told_of_the_gain_they_read_what_they_did_before(self):
        cap = self.run_it('--gain-steps', STEPS)
        self.assertEqual(self.levels(cap, 'full'), self.levels(self.run_it(), 'full'), 'nothing changes before the step')
        for (full, _), (down, noise) in zip(self.levels(cap, 'full'), self.levels(cap, 'down')):
            self.assertAlmostEqual(down, full, delta=1.5)
            # ... and the channel's noise is said as what it is with the gain down: more than the figure
            self.assertTrue(NOISE + 5 <= noise <= NOISE + 8, noise)
        # the frame is still as far over the noise as the receiver found it
        for s in self.sent('down'):
            rt = self.of(cap, s)['radiotap']
            self.assertAlmostEqual(rt['dbm_antsignal'] - rt['dbm_antnoise'], rt['db_antsignal'] - rt['db_antnoise'],
                                   delta=1, msg=s['name'])

    def test_back_at_the_full_gain_the_noise_is_all_the_front_ends_again(self):
        # the same octets as from a receiver that was told nothing: the level by the noise as it is
        told, untold = self.run_it('--gain-steps', STEPS), self.run_it()
        self.assertEqual(self.packets(told, 'back'), self.packets(untold, 'back'))
        self.assertEqual([noise for _, noise in self.levels(told, 'back')], [NOISE] * 3)

    def test_a_step_nobody_measured_changes_nothing(self):
        # the ladder's last rung: its gain was never measured, and the level is by the noise alone
        unknown = self.run_it('--gain-steps', f'{DOWN}:unknown,{UP}:0')
        untold = self.run_it()
        self.assertEqual(sorted(r['packet'] for r in unknown['records']), sorted(r['packet'] for r in untold['records']))

    def test_a_step_said_wrong_is_bounded_by_what_was_measured(self):
        untold = self.run_it()
        # Said smaller than it was: the noise is lower than the step allows for, so all of it
        # is the front end's, and the level is what it is by the noise.
        small = self.run_it('--gain-steps', f'{DOWN}:5,{UP}:0')
        self.assertEqual(self.packets(small, 'down'), self.packets(untold, 'down'))
        # Said 3 dB larger than it was: the levels are over by that, and by no more.
        large = self.run_it('--gain-steps', f'{DOWN}:{LESS + 3},{UP}:0')
        for (full, _), (down, _) in zip(self.levels(large, 'full'), self.levels(large, 'down')):
            self.assertAlmostEqual(down, full + 3, delta=1.5)

    def test_the_steps_are_a_recordings_and_in_order(self):
        for said in ('', '0.5', '0.5:', ':3', '0.5:3,', '0.5:3,0.2:0', '0.5:3,0.5:0', '-1:3', '0.5:-3', '0.5:101',
                     '0.5:3;1:0', '0.5:unknowns', 'unknown', ','.join(f'{0.001 * n}:1' for n in range(1, 18))):
            result = subprocess.run([build.sniffd(), '--replay', str(self.path), '--gain-steps', said],
                                    capture_output=True, text=True, env=build.ENV)
            self.assertNotEqual(result.returncode, 0, said)
            self.assertIn('--gain-steps', result.stderr, said)
        self.replay.run(self.path, '--gain-steps', ','.join(f'{0.001 * n}:1' for n in range(1, 17)))    # sixteen: all it keeps
        # a receiver that is running makes its own
        result = subprocess.run([build.sniffd(), '--gain-steps', STEPS], capture_output=True, text=True, env=build.ENV)
        self.assertEqual(result.returncode, 2)
        self.assertIn('--gain-steps: for a recording (--replay)', result.stderr)

    # ---- by a measured figure ------------------------------------------------------------------------

    def test_a_calibration_comes_before_the_noise(self):
        # -20: what the converter's full scale is in dBm, at the gain the recording began with
        for args in (('--cal', '-20'), ('--cal', '-20', '--noise-dbm', 'none'), ('--noise-dbm', '-70', '--cal', '-20')):
            cap = self.run_it(*args)
            for s in self.replay.sent:
                rt = self.of(cap, s)['radiotap']
                self.assertEqual(rt['dbm_antsignal'], rt['db_antsignal'] - 128 - 20, s['name'])
                self.assertEqual(rt['dbm_antnoise'], rt['db_antnoise'] - 128 - 20, s['name'])

    def test_a_calibration_follows_the_gain(self):
        cap = self.run_it('--cal', '-20', '--gain-steps', STEPS)
        for s in self.sent('down'):
            rt = self.of(cap, s)['radiotap']
            # full scale is as much more as the gain is less
            self.assertAlmostEqual(rt['dbm_antsignal'], rt['db_antsignal'] - 128 - 20 + LESS, delta=1, msg=s['name'])
            self.assertAlmostEqual(rt['dbm_antnoise'], rt['db_antnoise'] - 128 - 20 + LESS, delta=1, msg=s['name'])
        for (full, _), (down, _), (back, _) in zip(*(self.levels(cap, when) for when in ('full', 'down', 'back'))):
            self.assertAlmostEqual(down, full, delta=1.5)
            self.assertAlmostEqual(back, full, delta=1.5)

    def test_a_calibration_does_not_hold_where_the_gain_is_not_known(self):
        # ... there the level is by the noise, if there is a figure for it, and else not said
        cap = self.run_it('--cal', '-20', '--gain-steps', f'{DOWN}:unknown,{UP}:0')
        self.assertEqual(self.levels(cap, 'down'), self.levels(self.run_it(), 'down'))
        self.assertEqual(self.levels(cap, 'full'), self.levels(self.run_it('--cal', '-20'), 'full'))
        self.assertEqual(self.levels(cap, 'back'), self.levels(self.run_it('--cal', '-20'), 'back'))
        bare = self.run_it('--cal', '-20', '--noise-dbm', 'none', '--gain-steps', f'{DOWN}:unknown,{UP}:0')
        self.assertEqual(self.levels(bare, 'down'), [(None, None)] * 3)
        self.assertEqual(self.levels(bare, 'back'), self.levels(cap, 'back'))

    def test_a_calibration_needs_a_gain_that_is_known(self):
        # the radio's own AGC moves the gain unseen: a figure for full scale says nothing then
        result = subprocess.run([build.sniffd(), '--cal', '-20', '--gain', 'agc'], capture_output=True, text=True,
                                env=build.ENV)
        self.assertEqual(result.returncode, 2)
        self.assertIn('--cal: a calibration holds for a gain that is known', result.stderr)

    def test_a_level_is_never_what_ppi_reads_as_not_known(self):
        # -128 is "not known" in PPI: a level that low is said as -127
        cap = self.run_it('--cal', '-150', header='ppi')
        for s in self.replay.sent:
            common = self.of(cap, s)['ppi']['common']
            self.assertEqual((common['dbm_antsignal'], common['dbm_antnoise']), (-127, -127))
        cap = self.run_it('--cal', '200')
        self.assertEqual(self.levels(cap, 'full'), [(127, 127)] * 3)

    # ---- as Wireshark reads it ------------------------------------------------------------------------

    @unittest.skipUnless(shutil.which('tshark'), 'needs tshark')
    def test_tshark_reads_the_levels(self):
        for header, fields in (('radiotap', ('radiotap.dbm_antsignal', 'radiotap.dbm_antnoise')),
                               ('ppi', ('ppi.80211-common.dbm.antsignal', 'ppi.80211-common.dbm.antnoise'))):
            cap, path = self.run_it('--gain-steps', STEPS, header=header, where=True)
            result = subprocess.run(['tshark', '-r', str(path), '-T', 'fields', '-E', 'separator=|', '-e', 'frame.time_epoch',
                                     *(arg for f in fields for arg in ('-e', f))], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            read = sorted(tuple(int(v) for v in line.split('|')[1:]) for line in result.stdout.splitlines())
            said = [r['ppi']['common'] if header == 'ppi' else r['radiotap'] for r in cap['records']]
            self.assertEqual(read, sorted((h['dbm_antsignal'], h['dbm_antnoise']) for h in said), header)
            self.assertEqual(len(read), len(self.replay.sent))


if __name__ == '__main__':
    unittest.main()
