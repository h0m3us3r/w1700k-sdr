# SPDX-License-Identifier: MIT
"""tools/rx_eval.py: the channel detector, the figures made of its records, the line search and the
reading of the stream's ring, on samples made here."""
import math
import struct
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
sys.path.insert(0, str(ROOT / 'tests'))

try:
    import numpy as np
except ImportError:                                       # pragma: no cover
    np = None

if np is not None:
    import rx_eval
    import stream_shm


def tone(n, rate, hz, amplitude, phase=0.3):
    return amplitude * np.exp(1j * (2 * np.pi * hz * np.arange(n) / rate + phase))


def noise(rng, n, sigma):
    """Complex noise of power sigma^2 a sample."""
    return sigma / math.sqrt(2) * (rng.standard_normal(n) + 1j * rng.standard_normal(n))


@unittest.skipIf(np is None, 'numpy is not installed')
class TheDetector(unittest.TestCase):
    RATE = 2_000_000.0                                    # small blocks: 8192 samples at 500 Hz

    def detector(self, **kw):
        return rx_eval.Detector(self.RATE, kw.pop('offset_hz', 200e3), 500.0, kw.pop('span_hz', 20e3), **kw)

    def test_a_block_is_whole_slots_of_small_factors_and_says_its_bandwidth(self):
        for rate, per in ((40e6, 2048), (160e6, 2048), (320e6, 2048), (80e6, 1024)):
            n, bw = rx_eval.block_length(rate, 500.0, per)
            self.assertEqual(n % per, 0)
            self.assertAlmostEqual(bw, rx_eval.ENBW_BINS * rate / n)
            self.assertLess(abs(bw - 500) / 500, 0.05, (rate, bw))
            m = n // per
            for f in (2, 3, 5):
                while m % f == 0:
                    m //= f
            self.assertEqual(m, 1, 'no prime over 5 in the slot count')
        self.assertEqual([rx_eval.smooth(n) for n in (1, 7, 313, 157, 1024)], [1, 6, 320, 160, 1024])

    def test_a_tone_reads_its_power_and_noise_its_power_in_the_bandwidth(self):
        rng = np.random.default_rng(1)
        d = self.detector()
        sigma, amplitude = 30.0, 500.0
        for _ in range(200):
            d.add(tone(d.length, self.RATE, d.offset, amplitude) + noise(rng, d.length, sigma))
        r = d.result()
        in_bw = sigma ** 2 * d.bw / self.RATE              # the noise's power in the measurement bandwidth
        self.assertAlmostEqual(10 * math.log10(r['power'] / amplitude ** 2), 0, delta=0.05)
        self.assertAlmostEqual(10 * math.log10(r['noise'] / in_bw), 0, delta=0.25)
        self.assertAlmostEqual(d.offset, 200e3, delta=d.bin_hz)

    def test_noise_alone_reads_the_same_in_the_channel_and_beside_it(self):
        rng = np.random.default_rng(2)
        d = self.detector()
        for _ in range(400):
            d.add(noise(rng, d.length, 30.0))
        r = d.result()
        self.assertAlmostEqual(10 * math.log10(r['power'] / r['noise']), 0, delta=0.6)   # one bin of 400 blocks
        # the strongest of ~160 noisy bins beside the channel stands a little over the noise
        self.assertLess(10 * math.log10(r['line'] / r['noise']), 1.5)

    def test_a_blocker_5_khz_away_90_db_up_does_not_reach_the_channel(self):
        """The report's nearest unwanted signal: 5 kHz from the channel. A tone 90 dB over the
        noise in the bandwidth must leave the channel's reading where it was, and is left out of
        the search for lines when the detector is told where it is."""
        rng = np.random.default_rng(3)
        sigma = 30.0
        told, blind, quiet = self.detector(blocker_hz=5e3), self.detector(), self.detector()
        in_bw = sigma ** 2 * told.bw / self.RATE
        amplitude = math.sqrt(in_bw * 10 ** 9)
        for _ in range(100):
            n = noise(rng, told.length, sigma)
            x = n + tone(told.length, self.RATE, told.offset + 5e3 + 37.0, amplitude)   # not on a bin
            told.add(x)
            blind.add(x)
            quiet.add(n)
        a, b, q = told.result(), blind.result(), quiet.result()
        self.assertAlmostEqual(10 * math.log10(a['power'] / q['power']), 0, delta=0.1)
        self.assertAlmostEqual(10 * math.log10(a['noise'] / q['noise']), 0, delta=0.3)
        self.assertLess(10 * math.log10(a['line'] / a['noise']), 3.0, 'told of the blocker: no line')
        self.assertGreater(10 * math.log10(b['line'] / b['noise']), 80, 'not told: it is the line')
        self.assertAlmostEqual(b['line_offset_hz'], 5e3, delta=2 * told.bin_hz)

    def test_a_channel_that_does_not_fit_is_refused(self):
        with self.assertRaisesRegex(ValueError, 'do not fit'):
            rx_eval.Detector(self.RATE, 995e3, 500.0, 20e3)


@unittest.skipIf(np is None, 'numpy is not installed')
class TheFigures(unittest.TestCase):
    BW = 489.4

    def record(self, power, noise, line=None, dbm=None, **kw):
        return dict({'power_dbfs': power, 'noise_dbfs': noise, 'line_dbfs': noise + 1.0 if line is None else line,
                     'bw_hz': self.BW, 'input_dbm': dbm}, **kw)

    def mds_records(self, nf_db, gain_db, loss_db, levels):
        """What a receiver of that noise figure and gain (dBm at its input to dBFS) reads with a
        generator behind `loss_db`."""
        noise_dbm = -174 + nf_db + 10 * math.log10(self.BW)
        noise = noise_dbm + gain_db
        out = [self.record(noise, noise)]
        for dbm in levels:
            p = 10 * math.log10(10 ** ((dbm - loss_db + gain_db) / 10) + 10 ** (noise / 10))
            out.append(self.record(p, noise, dbm=dbm))
        return out

    def test_noise_figure_by_the_mds(self):
        records = self.mds_records(nf_db=7.5, gain_db=62.0, loss_db=20.3, levels=range(-135, -85, 5))
        r = rx_eval.noise_figure_mds(records, loss_db=20.3)
        self.assertAlmostEqual(r['nf_db'], 7.5, delta=0.01)
        self.assertAlmostEqual(r['gain_db'], 62.0, delta=0.01)
        self.assertAlmostEqual(r['mds_dbm'], -174 + 7.5 + 10 * math.log10(self.BW), delta=0.01)
        # the report's reading, where the points pass 3 dB over the noise: between two points 5 dB apart
        self.assertAlmostEqual(r['by_crossing']['nf_db'], 7.5, delta=0.6)
        fine = rx_eval.noise_figure_mds(self.mds_records(7.5, 62.0, 20.3, [x / 2 for x in range(-270, -200)]), 20.3)
        self.assertAlmostEqual(fine['by_crossing']['nf_db'], 7.5, delta=0.05)

    def test_the_mds_needs_both_kinds_of_record(self):
        with self.assertRaisesRegex(ValueError, 'generator off'):
            rx_eval.noise_figure_mds([self.record(-90, -100, dbm=-100)])

    def test_noise_figure_by_the_y_factor(self):
        """NF = ENR - 10 log10(10^(Y/10) - 1): a receiver of noise factor F reads (ENR + F) / F
        with the source on against off."""
        for nf, enr, loss in ((5.0, 15.0, 0.0), (12.0, 15.0, 0.15), (25.0, 15.0, 0.0)):
            f, e = 10 ** (nf / 10), 10 ** ((enr - loss) / 10)
            y = 10 * math.log10((e + f) / f)
            r = rx_eval.noise_figure_y(-80.0 + y, -80.0, enr, loss)
            self.assertAlmostEqual(r['nf_db'], nf, delta=1e-6)
            self.assertAlmostEqual(r['y_db'], y)
        with self.assertRaises(ValueError):
            rx_eval.noise_figure_y(-80.0, -80.0, 15.0)

    def test_blocking_dynamic_range(self):
        """The first of two things: the noise beside the channel 3 dB up, or a line 3 dB over it."""
        off = [self.record(-100, -100, line=-99.0, blocker_hz=5e3)]
        by_noise = off + [self.record(-100, -100 + rise, line=-99 + rise, dbm=dbm, blocker_hz=5e3)
                          for dbm, rise in ((-60, 0.0), (-50, 0.5), (-40, 2.0), (-30, 6.0))]
        r = rx_eval.blocking(by_noise, mds_dbm=-140.0, loss_db=0.5)
        self.assertAlmostEqual(r['by_noise_dbm'], -37.5)                      # 3 dB between 2 and 6
        self.assertAlmostEqual(r['pin_dbm'], -38.0)
        self.assertAlmostEqual(r['bdr_db'], 102.0)
        by_line = off + [self.record(-100, -100, line=line, dbm=dbm, blocker_hz=5e3)
                         for dbm, line in ((-60, -99.0), (-50, -98.0), (-40, -92.0))]
        r = rx_eval.blocking(by_line, mds_dbm=-140.0)
        self.assertIsNone(r['by_noise_dbm'])
        self.assertAlmostEqual(r['by_line_dbm'], -50 + 10 * 2 / 6)            # 4 dB over the noise: 3 and the 1 it stood at
        self.assertAlmostEqual(r['bdr_db'], r['pin_dbm'] + 140.0)
        r = rx_eval.blocking(off + [self.record(-100, -100, line=-99, dbm=-60, blocker_hz=5e3)], mds_dbm=-140.0)
        self.assertNotIn('bdr_db', r, 'not reached in the levels recorded')

    def test_crossing(self):
        self.assertAlmostEqual(rx_eval.crossing([(0, 0.0), (10, 10.0)], 2.5), 2.5)
        self.assertIsNone(rx_eval.crossing([(0, 0.0), (10, 1.0)], 2.5))
        self.assertEqual(rx_eval.crossing([(0, 5.0), (10, 6.0)], 2.5), 0, 'over it from the first point')


@unittest.skipIf(np is None, 'numpy is not installed')
class TheLines(unittest.TestCase):
    def test_lines_are_found_over_a_floor_that_is_not_flat(self):
        """A terminated receiver's spectrum: noise that falls away at the band's edges (a filter),
        the LO's line, and two lines of its own, one of them weak and on the slope."""
        rng = np.random.default_rng(5)
        rate, nfft, frames = 40e6, 8192, 300
        shape = np.fft.ifftshift(1 / (1 + (np.linspace(-1, 1, nfft, endpoint=False) / 0.7) ** 8))

        def frame():
            x = np.fft.ifft(np.fft.fft(noise(rng, nfft, 20.0)) * np.sqrt(shape))
            return x + 40.0 + tone(nfft, rate, 3.2e6 + 1234.0, 6.0) + tone(nfft, rate, -15.5e6, 0.8)

        psd, n = rx_eval.spectrum((frame() for _ in range(frames)), nfft)
        self.assertEqual(n, frames)
        floor, lines = rx_eval.find_lines(psd, rate, threshold_db=10.0)
        in_bin = 20.0 ** 2 * rx_eval.ENBW_BINS / nfft
        self.assertAlmostEqual(floor, rx_eval.dbfs(in_bin), delta=1.5)        # the median is on the flat part
        found = {round(line['offset_hz'] / 1e5) / 10: line for line in lines}
        self.assertEqual(sorted(found), [-15.5, 0.0, 3.2], lines)
        self.assertTrue(found[0.0]['dc'] and not found[3.2]['dc'])
        self.assertAlmostEqual(found[3.2]['dbfs'], rx_eval.dbfs(36.0), delta=0.6)   # between two bins: the window's scallop
        self.assertAlmostEqual(found[0.0]['dbfs'], rx_eval.dbfs(1600.0), delta=0.1)
        self.assertGreater(found[-15.5]['over_db'], 10)

    def test_noise_alone_has_no_line(self):
        rng = np.random.default_rng(6)
        psd, _ = rx_eval.spectrum((noise(rng, 4096, 20.0) for _ in range(400)), 4096)
        self.assertEqual(rx_eval.find_lines(psd, 40e6, threshold_db=10.0)[1], [])


class FakeRing:
    """A w1700k-stream object in a bytearray, as much of it as rx_eval reads."""
    RING = 64

    def __init__(self, channels=1):
        f = stream_shm.FIELDS
        self.tags_at, self.samples_at = 1024, 1024 + 8 * self.RING
        self.map = bytearray(self.samples_at + self.RING * stream_shm.SLICE * 4)
        for name, value in (('ring_slices', self.RING), ('tags_offset', self.tags_at), ('samples_offset', self.samples_at),
                            ('run', 1), ('newest', 0), ('run_channels', channels)):
            struct.pack_into('<Q', self.map, f[name], value)
        self.shm = stream_shm.Shm.__new__(stream_shm.Shm)
        self.shm.map = self.map
        self.newest = 0

    def publish(self, samples=None, tag=None):
        """One more slot: `samples` int16 (SLICE, 2), by default its own index in every I."""
        i = self.newest
        slot = i & (self.RING - 1)
        if samples is None:
            samples = np.zeros((stream_shm.SLICE, 2), dtype='<i2')
            samples[:, 0] = i
            samples[:, 1] = np.arange(stream_shm.SLICE) % 1000
        self.map[self.samples_at + slot * 8192:self.samples_at + (slot + 1) * 8192] = np.asarray(samples, dtype='<i2').tobytes()
        struct.pack_into('<Q', self.map, self.tags_at + 8 * slot, stream_shm.tag(1, i) if tag is None else tag)
        self.newest += 1
        struct.pack_into('<Q', self.map, stream_shm.FIELDS['newest'], self.newest)


@unittest.skipIf(np is None, 'numpy is not installed')
class TheStream(unittest.TestCase):
    def test_blocks_are_consecutive_samples_each_newer_than_the_last(self):
        ring = FakeRing()
        for _ in range(20):
            ring.publish()
        feed = iter(range(1000))

        def sleep(_):
            next(feed)
            ring.publish()                                 # the stream goes on while the reader waits

        got = []
        for z in rx_eval.blocks(ring.shm, 4 * stream_shm.SLICE, seconds=3 * 4 * stream_shm.SLICE, rate=1.0, sleep=sleep):
            slots = z.real.reshape(4, stream_shm.SLICE)[:, 0].astype(int).tolist()
            self.assertEqual(slots, list(range(slots[0], slots[0] + 4)), 'four slots in a row')
            self.assertTrue((z.imag[:1000] == np.arange(1000)).all())
            got.append(slots[0])
        self.assertEqual(len(got), 3)
        self.assertEqual(got[0], 20 - 8 - 4, 'the newest there is, a margin behind the newest slot')
        self.assertTrue(all(b >= a + 4 for a, b in zip(got, got[1:])), got)

    def test_a_stretch_with_a_lost_slot_is_passed_over(self):
        ring = FakeRing()
        for i in range(40):
            ring.publish(tag=stream_shm.tag(1, i) | stream_shm.TAG_LOST if i == 30 else None)
        self.assertIsNone(rx_eval.read_slots(ring.shm, 28, 4, 1))
        self.assertIsNone(rx_eval.read_slots(ring.shm, 20, 4, 2), 'another run')
        ok = rx_eval.read_slots(ring.shm, 24, 4, 1)
        self.assertEqual(ok[:, 0, 0].tolist(), [24, 25, 26, 27])

    def test_a_stretch_over_the_rings_end_is_read_in_order(self):
        ring = FakeRing()
        for _ in range(70):
            ring.publish()
        got = rx_eval.read_slots(ring.shm, 61, 6, 1)        # slots 61, 62, 63, then 0, 1, 2 of the ring
        self.assertEqual(got[:, 0, 0].tolist(), [61, 62, 63, 64, 65, 66])

    def test_one_channel_of_two(self):
        ring = FakeRing(channels=2)
        half = stream_shm.SLICE // 2
        for i in range(30):
            s = np.zeros((stream_shm.SLICE, 2), dtype='<i2')
            s[:half, 0], s[half:, 0] = 100 + i, 200 + i    # channel 0, then channel 1, of each slot
            ring.publish(s)
        z = next(rx_eval.blocks(ring.shm, 2 * half, channel=1, seconds=1, rate=1.0))
        self.assertEqual(sorted(set(z.real.astype(int).tolist())), [200 + 20, 200 + 21], 'channel 1 of two slots in a row')

    def test_no_stream_gives_no_block(self):
        ring = FakeRing()
        clock = iter(range(0, 1000, 3))
        self.assertEqual(list(rx_eval.blocks(ring.shm, stream_shm.SLICE, seconds=1, rate=1.0, wait=10.0,
                                             sleep=lambda _: None, clock=lambda: next(clock))), [])


if __name__ == '__main__':
    unittest.main()
