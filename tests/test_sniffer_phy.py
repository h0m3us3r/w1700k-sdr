# SPDX-License-Identifier: MIT
"""The sniffer's 802.11 receiver (sniffer/src: phy.c, ofdm.c, dsss.c, viterbi.c, crc.c) against
the reference transmitter (wifi_ref.py), and both against what IEEE Std 802.11 prints: the
SIGNAL field of its worked example coded and interleaved, the HT-SIG and PLCP header check
sequences of its examples, the scrambler's sequence. Every rate the receiver takes, at a
signal-to-noise ratio a little above where it gives out, with a carrier offset and the clock
offset that goes with it; long frames, an echo, what it must recognise without demodulating,
and what it must leave alone."""
import json
import random
import subprocess
import tempfile
import unittest
import zlib
from pathlib import Path

import sniffer_build as build

try:
    import numpy as np
    import wifi_ref as w
except ImportError:
    np = None

NEEDS = unittest.skipUnless(np is not None and build.have_compiler(), 'needs NumPy and a C compiler')
FMT = {'dsss': 1, 'ofdm': 2, 'ht': 3, 'vht': 4, 'he': 5, 'eht': 6}
DECODED, UNSUPPORTED, TRUNCATED, UNWANTED = 0, 1, 3, 4       # (2: let go by a caller that was behind)
PEEK = 16       # octets of a PSDU the receiver shows before it reads the rest (wifi.h, WIFI_PEEK)


@NEEDS
class ReferenceTest(unittest.TestCase):
    """The reference transmitter against the standard's own numbers."""

    def test_signal_field_of_the_standards_example(self):
        # Annex I: 36 Mbit/s, 100 octets. SIGNAL, its coded bits and its interleaved bits.
        bits = w.signal_field(36, 100)
        self.assertEqual(''.join(map(str, bits)), '101100010011000000000000')
        coded = w.conv_encode(bits)
        self.assertEqual(''.join(map(str, coded)), '110100011010000100000010001111100111000000000000')
        self.assertEqual(''.join(map(str, w.interleave(coded, 1))),
                         '100101001101000000010100100000110010010010010100')

    def test_scrambler_sequence_and_pilot_polarity(self):
        # 17.3.5.5: the 127 bits from the all-ones state begin 00001110 11110010 ...
        seq = w.scramble_sequence(0x7F, 127)
        self.assertEqual(''.join(map(str, seq[:32])), '00001110111100101100100100000010')
        self.assertTrue((seq == w.scramble_sequence(0x7F, 254)[127:]).all())
        self.assertEqual(list(w.POLARITY[:8]), [1, 1, 1, 1, -1, -1, -1, 1])

    def test_ht_sig_crc_of_the_standards_example(self):
        m = [int(c) for c in '1111000100100110000000001110000000']
        self.assertEqual(list(w.crc8(m)), [1, 0, 1, 0, 1, 0, 0, 0])

    def test_plcp_crc_of_the_standards_example(self):
        # 15.2.3.6: DBPSK, 192 us: SIGNAL 0x0A, SERVICE 0, LENGTH 192
        head = [int(c) for c in '01010000' '00000000' '0000001100000000']
        self.assertEqual(''.join(map(str, w.crc16_plcp(head))), '0101101101010111')
        self.assertEqual(list(w.plcp_header(1, 24)[:8]), [0, 1, 0, 1, 0, 0, 0, 0])

    def test_interleavers_are_permutations(self):
        for n_bpsc in (1, 2, 4, 6):
            for n_sd, n_col in ((48, 16), (52, 13)):
                m = w.interleave_map(n_sd * n_bpsc, n_bpsc, n_col)
                self.assertEqual(sorted(m), list(range(n_sd * n_bpsc)))

    def test_ofdm_fields_have_unit_power_and_their_lengths(self):
        self.assertEqual(len(w.stf()), 160)
        self.assertEqual(len(w.ltf()), 160)
        self.assertAlmostEqual(float(np.mean(abs(w.stf()) ** 2)), 1.0, places=6)
        self.assertAlmostEqual(float(np.mean(abs(w.ltf()) ** 2)), 1.0, places=6)
        self.assertTrue(np.allclose(w.stf()[:16], w.stf()[16:32]))
        ppdu = w.ofdm_ppdu(bytes(100), 36)
        self.assertEqual(len(ppdu), 320 + 80 + 80 * -(-(16 + 800 + 6) // 144))

    def test_fcs_is_the_standard_librarys_crc32(self):
        frame = w.beacon('x')
        self.assertEqual(int.from_bytes(frame[-4:], 'little'), zlib.crc32(frame[:-4]))


@NEEDS
class ChecksTest(unittest.TestCase):
    """The receiver's check sequences and its Viterbi decoder on their own."""

    def crc(self, kind, arg):
        return int(subprocess.run([build.phy_check(), '--crc', kind, arg], capture_output=True, text=True,
                                  env=build.ENV, check=True).stdout, 16)

    def test_crc32_is_the_standard_librarys(self):
        rng = random.Random(4)
        for n in (0, 1, 4, 37, 1500):
            data = bytes(rng.randrange(256) for _ in range(n))
            self.assertEqual(self.crc('32', data.hex()), zlib.crc32(data))

    def test_crc16_and_crc8_are_the_standards_examples(self):
        self.assertEqual(self.crc('16', '01010000' '00000000' '0000001100000000'), 0b0101101101010111)
        self.assertEqual(self.crc('8', '1111000100100110000000001110000000'), 0b10101000)

    def run_viterbi(self, lines, scalar=False, encode=False):
        out = subprocess.run([build.viterbi_check(scalar), *(['encode'] if encode else [])], input='\n'.join(lines) + '\n',
                             capture_output=True, text=True, env=build.ENV, check=True)
        return out.stdout.split()

    def test_encoder_is_the_references(self):
        rng = np.random.default_rng(2)
        msgs = [rng.integers(0, 2, n) for n in (1, 7, 24, 500)]
        got = self.run_viterbi([''.join(map(str, m)) for m in msgs], encode=True)
        self.assertEqual(got, [''.join(map(str, w.conv_encode(m))) for m in msgs])

    def test_decoder_undoes_the_encoder_through_errors_and_punctures(self):
        rng = np.random.default_rng(5)
        lines, want = [], []
        for trial in range(40):
            n = int(rng.integers(30, 2000))
            msg = rng.integers(0, 2, n)
            terminated = trial % 2 == 0
            punctured = trial % 3 == 0
            if terminated:
                msg[-6:] = 0
            sent = (2 * w.conv_encode(msg).astype(int) - 1) * 50
            soft = sent + rng.integers(-20, 21, 2 * n)
            # Whole bits wrong, each as sure of itself as a right one: one in 40 coded bits at
            # rate 1/2 (free distance 10) and one in 100 at rate 3/4 (free distance 5), far
            # enough apart that the right message stays the most likely one.
            flip = np.arange(20, 2 * n - 20, 100 if punctured else 40) + rng.integers(0, 10)
            soft[flip] = -sent[flip]
            if punctured:
                soft[3::6] = 0
                soft[4::6] = 0
            lines.append(f'{0 if terminated else -1} ' + ' '.join(map(str, np.clip(soft, -127, 127))))
            # without tail bits the last few are anybody's guess: compare all but the last 30
            want.append(''.join(map(str, msg if terminated else msg[:-30])))
        for scalar in (False, True):
            got = self.run_viterbi(lines, scalar)
            for g, m, line in zip(got, want, lines):
                self.assertEqual(g[:len(m)], m, f'scalar={scalar} end={line.split()[0]}')

    def test_decoder_finds_a_most_likely_message(self):
        # Whatever comes in, noise included: no message is more likely than the one it puts out,
        # by the reference's plain decoder over the same values.
        rng = np.random.default_rng(8)
        softs, ends = [], []
        for trial in range(24):
            n = int(rng.integers(8, 700))
            if trial % 4 == 3:
                soft = rng.integers(-127, 128, 2 * n)                   # nothing but noise
            else:
                msg = rng.integers(0, 2, n)
                soft = (2 * w.conv_encode(msg).astype(int) - 1) * 20 + rng.integers(-60, 61, 2 * n)
            if trial % 3 == 1:
                soft[3::6] = 0
                soft[4::6] = 0
            elif trial % 3 == 2:
                soft[3::4] = 0
            softs.append(np.clip(soft, -127, 127))
            ends.append(0 if trial % 2 else -1)
        lines = [f'{end} ' + ' '.join(map(str, soft)) for soft, end in zip(softs, ends)]
        for scalar in (False, True):
            for got, soft, end in zip(self.run_viterbi(lines, scalar), softs, ends):
                bits = np.array([int(c) for c in got], dtype=np.uint8)
                _, best = w.viterbi_ml(soft, 0 if end == 0 else None)
                self.assertEqual(w.code_metric(bits, soft), best, f'scalar={scalar} end={end} n={len(bits)}')
                if end == 0:
                    self.assertFalse(bits[-6:].any())

    def test_vector_and_plain_decoders_agree_on_noise(self):
        rng = np.random.default_rng(6)
        lines = ['-1 ' + ' '.join(map(str, rng.integers(-127, 128, 2 * 3000))) for _ in range(6)]
        self.assertEqual(self.run_viterbi(lines, False), self.run_viterbi(lines, True))


@NEEDS
class ReceiverTest(unittest.TestCase):
    """The receiver over one channel at 20 Msps."""

    @classmethod
    def setUpClass(cls):
        cls.tool = build.phy_check()
        cls.dir = tempfile.TemporaryDirectory()

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def receive(self, x, *args):
        path = Path(self.dir.name) / 'x.cf32'
        np.asarray(x).astype(np.complex64).tofile(path)
        out = subprocess.run([self.tool, str(path), *args], capture_output=True, text=True, env=build.ENV)
        self.assertEqual(out.returncode, 0, out.stderr[-3000:])
        return [json.loads(line) for line in out.stdout.splitlines()]

    @staticmethod
    def air(waves, snr_db, cfo_hz=0.0, gap=500, lead=700, seed=1, amp=300.0, carrier=2437e6, taps=None, where=None):
        """PPDUs one after the other with silence between, through a carrier offset (and the
        clock offset of the same crystal), an echo, and noise: `snr_db` over the 20 MHz sampled.
        `where`: a list that takes the sample each begins at."""
        rng = np.random.default_rng(seed)
        parts, at = [np.zeros(lead, complex)], lead
        for wave in waves:
            if taps is not None:
                wave = np.convolve(wave, taps)
            if cfo_hz:
                wave = w.resample(wave, 20e6 * (1 + cfo_hz / carrier), 20e6, cutoff=9.7e6)
            parts += [wave * amp / np.sqrt(np.mean(abs(wave) ** 2)), np.zeros(gap, complex)]
            if where is not None:
                where.append(at)
            at += len(wave) + gap
        x = np.concatenate(parts)
        x = x * np.exp(2j * np.pi * cfo_hz * np.arange(len(x)) / 20e6)
        sigma = amp * 10 ** (-snr_db / 20)
        return x + (rng.standard_normal(len(x)) + 1j * rng.standard_normal(len(x))) * sigma / np.sqrt(2)

    def frames(self, n, octets, seed=3):
        rng = random.Random(seed)
        return [w.data_frame(bytes(rng.randrange(256) for _ in range(octets)), seq=i) for i in range(n)]

    def check_all(self, make, snr_db, cfo_hz, fmt, n=6, octets=120, **air):
        frames = self.frames(n, octets)
        got = self.receive(self.air([make(f) for f in frames], snr_db, cfo_hz, **air))
        good = [g for g in got if g['fcs']]
        self.assertEqual([g['psdu'] for g in good], [f.hex() for f in frames],
                         f'{len(good)} of {n} at {snr_db} dB')
        # The offset is measured over the long training field's two periods of 64 samples: no
        # estimate from them is closer than this (and the 20 MHz sampled hold 64/52 of the
        # noise that the subcarriers in use do, which is the ratio the receiver reports).
        sigma = 20e6 / (2 * np.pi * 64 * np.sqrt(64 * 10 ** (snr_db / 10))) if fmt != FMT['dsss'] else 0
        for g in good:
            self.assertEqual((g['format'], g['why']), (fmt, DECODED))
            self.assertAlmostEqual(g['cfo_hz'], cfo_hz, delta=max(2500, 4.5 * sigma))
            self.assertAlmostEqual(g['snr_db'], snr_db + (0.9 if fmt != FMT['dsss'] else 0), delta=3.5)
        return good

    def test_ofdm_every_rate_near_its_sensitivity(self):
        # (rate, dB): two to three above where the receiver measured 100 % of 100-octet frames
        for rate, snr in ((6, 7), (9, 9), (12, 10), (18, 13), (24, 15), (36, 19), (48, 23), (54, 24)):
            with self.subTest(rate=rate):
                good = self.check_all(lambda f: w.ofdm_ppdu(f, rate), snr, 35e3 if rate % 12 else -90e3, FMT['ofdm'])
                self.assertEqual({g['rate_500k'] for g in good}, {2 * rate})

    def test_ht_every_mcs_and_guard_interval(self):
        for mcs, snr in ((0, 8), (1, 11), (2, 13), (3, 16), (4, 20), (5, 24), (6, 26), (7, 27)):
            for sgi in (False, True):
                with self.subTest(mcs=mcs, sgi=sgi):
                    good = self.check_all(lambda f: w.ht_ppdu(f, mcs, sgi=sgi), snr, -60e3, FMT['ht'], n=4)
                    self.assertEqual({(g['mcs'], g['short_gi'], g['ht_sig_ok']) for g in good}, {(mcs, int(sgi), 1)})

    def test_dsss_every_rate_and_preamble(self):
        for rate, snr in ((1, 1), (2, 6), (5.5, 7), (11, 11)):
            for short in (False, True):
                if short and rate == 1:
                    continue
                with self.subTest(rate=rate, short=short):
                    good = self.check_all(lambda f: w.chips_to_samples(w.dsss_ppdu(f, rate, short), 20e6), snr,
                                          48e3, FMT['dsss'], n=4, gap=900)
                    self.assertEqual({(g['rate_500k'], g['short_preamble']) for g in good},
                                     {(int(2 * rate), int(short))})

    def test_dsss_wherever_a_symbol_begins_between_samples(self):
        frame = self.frames(1, 80)[0]
        for lead44 in (0, 3, 9, 14, 20, 31):       # samples at 44 Msps before the first chip
            with self.subTest(lead44=lead44):
                chips = np.concatenate([np.zeros(lead44), np.repeat(w.dsss_ppdu(frame, 11), 4)])
                x = self.air([w.resample(chips, 44e6, 20e6, cutoff=9e6)], 14, -30e3, gap=900)
                self.assertEqual([g['psdu'] for g in self.receive(x) if g['fcs']], [frame.hex()])

    def test_frames_right_at_the_start_of_a_stream(self):
        # A burst's stream begins a few microseconds before its frame: wherever in the first
        # search block the frame begins, and however its symbols lie on the samples.
        frame = self.frames(1, 60)[0]
        for name, make, snr in (('dsss 1', lambda f: w.chips_to_samples(w.dsss_ppdu(f, 1), 20e6), 8),
                                ('dsss 11 short', lambda f: w.chips_to_samples(w.dsss_ppdu(f, 11, True), 20e6), 16),
                                ('ofdm 12', lambda f: w.ofdm_ppdu(f, 12), 14), ('ht 2', lambda f: w.ht_ppdu(f, 2), 16)):
            missed = []
            for lead in list(range(0, 44)) + list(range(47, 400, 7)):
                got = self.receive(self.air([make(frame)], snr, 20e3, lead=lead, gap=900, seed=lead))
                if [g['psdu'] for g in got if g['fcs']] != [frame.hex()]:
                    missed.append(lead)
            with self.subTest(name=name):
                self.assertEqual(missed, [])

    def test_long_frames_with_the_clock_off_by_forty_parts_per_million(self):
        # 40 ppm of 2.4 GHz is 97 kHz; over a 1500-octet frame the symbols slide by a sample and more
        for cfo in (97e3, -97e3):
            for name, make, snr, octets in (('ofdm 6', lambda f: w.ofdm_ppdu(f, 6), 12, 1500),
                                            ('ofdm 54', lambda f: w.ofdm_ppdu(f, 54), 28, 4000),
                                            ('ht 7 sgi', lambda f: w.ht_ppdu(f, 7, sgi=True), 30, 8000),
                                            ('dsss 1', lambda f: w.chips_to_samples(w.dsss_ppdu(f, 1), 20e6), 8, 600),
                                            ('dsss 11', lambda f: w.chips_to_samples(w.dsss_ppdu(f, 11), 20e6), 16, 2300)):
                with self.subTest(name=name, cfo=cfo):
                    self.check_all(make, snr, cfo, FMT[name.split()[0]], n=2, octets=octets, gap=900)

    def test_an_echo_within_the_guard_interval(self):
        taps = np.zeros(9, complex)
        taps[0], taps[3], taps[8] = 1, 0.5j, -0.25           # echoes 150 and 400 ns late
        for name, make, snr in (('ofdm 24', lambda f: w.ofdm_ppdu(f, 24), 22),
                                ('ht 5', lambda f: w.ht_ppdu(f, 5), 30),
                                ('dsss 2', lambda f: w.chips_to_samples(w.dsss_ppdu(f, 2), 20e6), 14)):
            with self.subTest(name=name):
                frames = self.frames(4, 200)
                got = self.receive(self.air([make(f) for f in frames], snr, 20e3, taps=taps, gap=900))
                self.assertEqual([g['psdu'] for g in got if g['fcs']], [f.hex() for f in frames])

    def test_frames_a_sifs_apart_and_of_different_kinds(self):
        frames = self.frames(4, 60)
        waves = [w.ofdm_ppdu(frames[0], 24), w.ofdm_ppdu(w.ack(), 24), w.ht_ppdu(frames[1], 3),
                 w.chips_to_samples(w.dsss_ppdu(frames[2], 2, True), 20e6), w.ofdm_ppdu(frames[3], 6)]
        where = []
        got = self.receive(self.air(waves, 25, 10e3, gap=200, where=where))              # 10 us
        self.assertEqual([g['psdu'] for g in got], [frames[0].hex(), w.ack().hex(), frames[1].hex(),
                                                    frames[2].hex(), frames[3].hex()])
        self.assertEqual([g['format'] for g in got], [2, 2, 3, 1, 2])
        # where each began: within a sample of where it was put (a DSSS preamble's first symbols
        # are the search's, so its start is known to a symbol's fraction only)
        for g, at in zip(got, where):
            self.assertAlmostEqual(g['start'], at, delta=1 if g['format'] != 1 else 12)

    def test_ampdu_is_one_psdu(self):
        mpdus = [w.qos_data_frame(bytes([i]) * (40 + 13 * i), seq=i) for i in range(5)]
        got = self.receive(self.air([w.ht_ppdu(w.ampdu(mpdus), 4, aggregation=True)], 26))
        self.assertEqual(len(got), 1)
        self.assertEqual((got[0]['aggregation'], got[0]['psdu']), (1, w.ampdu(mpdus).hex()))

    def test_what_it_recognises_and_does_not_demodulate(self):
        frame = self.frames(1, 300)[0]
        cases = {'two streams': dict(mcs=8), 'ldpc': dict(mcs=3, ldpc=True), '40 MHz': dict(mcs=3, cbw40=True),
                 'stbc': dict(mcs=3, stbc=1)}
        for name, sig in cases.items():
            with self.subTest(name=name):
                wave = w.ht_ppdu(frame, sig.pop('mcs') % 8, **sig) if name != 'two streams' else None
                if wave is None:        # MCS 8 announced over what one stream carries: the header is what is read
                    wave = self.announce_mcs(frame, 8)
                got = self.receive(self.air([wave], 25))
                self.assertEqual(len(got), 1)
                self.assertEqual((got[0]['format'], got[0]['why'], got[0]['ht_sig_ok']), (FMT['ht'], UNSUPPORTED, 1))
                self.assertFalse(got[0]['psdu'])

    @staticmethod
    def announce_mcs(frame, mcs):
        real = w.ht_sig

        def fake(m, *a, **k):
            return real(mcs, *a, **k)
        w.ht_sig = fake
        try:
            return w.ht_ppdu(frame, 0)
        finally:
            w.ht_sig = real

    def later_format(self, l_length, first, second):
        """A preamble and L-SIG at 6 Mbit/s, then two symbols of the caller's and noise-like data."""
        rng = np.random.default_rng(9)
        sig = w.conv_encode(w.signal_field(6, l_length))
        syms = [w.stf(), w.ltf(), w.bpsk_symbol(sig, 0)]
        for n, kind in enumerate((first, second), 1):
            bits = sig if kind == 'repeat' else rng.integers(0, 2, 48).astype(np.uint8)
            syms.append(w.bpsk_symbol(bits, n, rotate=1j if kind == 'qbpsk' else 1.0))
        syms.append((rng.standard_normal(80 * 12) + 1j * rng.standard_normal(80 * 12)) / np.sqrt(2))
        return np.concatenate(syms)

    def test_later_formats_by_their_signal_fields(self):
        for name, l_length, first, second in (('vht', 60, 'bpsk', 'qbpsk'), ('he', 61, 'repeat', 'bpsk'),
                                              ('he', 62, 'repeat', 'qbpsk'), ('eht', 60, 'repeat', 'bpsk'),
                                              ('ofdm', 60, 'bpsk', 'bpsk')):
            with self.subTest(name=name, l_length=l_length):
                got = self.receive(self.air([self.later_format(l_length, first, second)], 20))
                self.assertEqual(len(got), 1)
                self.assertEqual(got[0]['format'], FMT[name])
                self.assertEqual(got[0]['l_length'], l_length)
                if name != 'ofdm':
                    self.assertEqual(got[0]['why'], UNSUPPORTED)
                    # passed over to where L-SIG says it ends
                    self.assertEqual(got[0]['end'] - got[0]['start'], 400 + 80 * -(-(22 + 8 * l_length) // 24))

    def kinds(self):
        """Every way of sending a frame that the receiver reads: (name, what makes the PPDU, a
        signal-to-noise ratio it is received at, the gap in samples it needs before the next)."""
        for rate in (6, 9, 12, 18, 24, 36, 48, 54):
            yield f'ofdm {rate}', (lambda f, rate=rate: w.ofdm_ppdu(f, rate)), 28, 200
        for mcs in range(8):
            for sgi in (False, True):
                yield (f'ht {mcs}' + (' sgi' if sgi else ''),
                       (lambda f, mcs=mcs, sgi=sgi: w.ht_ppdu(f, mcs, sgi=sgi)), 30, 200)
        for rate in (1, 2, 5.5, 11):
            for short in (False, True):
                if not (short and rate == 1):
                    yield (f'dsss {rate}' + (' short' if short else ''),
                           (lambda f, rate=rate, short=short: w.chips_to_samples(w.dsss_ppdu(f, rate, short), 20e6)),
                           18, 900)

    def test_a_frame_is_judged_by_its_first_octets(self):
        # Asked the way the sniffer asks when only management frames are wanted: a data frame
        # is shown by its first sixteen octets and passed over to where it ends, and the beacon
        # right behind it is read whole. Every rate, both guard intervals, both preambles.
        data = [w.data_frame(bytes(range(256)) * 3, seq=n, sa='02:00:00:00:07:%02x' % n) for n in range(2)]
        beacons = [w.beacon('behind a frame nobody wanted', bssid='02:00:00:00:09:%02x' % n, seq=n) for n in range(2)]
        frames = [data[0], beacons[0], data[1], beacons[1]]
        for name, make, snr, gap in self.kinds():
            with self.subTest(name=name):
                x = self.air([make(f) for f in frames], snr, 15e3, gap=gap)
                whole, asked = self.receive(x), self.receive(x, '--peek')
                self.assertEqual([g['psdu'] for g in whole], [f.hex() for f in frames])
                self.assertEqual([(g['why'], g['psdu'], g['fcs']) for g in asked],
                                 [(UNWANTED, '', False), (DECODED, beacons[0].hex(), True),
                                  (UNWANTED, '', False), (DECODED, beacons[1].hex(), True)])
                for g, full, frame in zip(asked, whole, frames):
                    # what it was shown is what was sent (a beacon short enough to have been read
                    # whole by then is not asked about)
                    self.assertIn(g['head'], (frame[:PEEK].hex(), None) if frame in beacons else (frame[:PEEK].hex(),))
                    self.assertEqual(whole[asked.index(g)]['head'], None, 'nobody asks unless told to')
                    # and it is the same PPDU with the same header, ending where the whole one
                    # does (an HT one's end is L-SIG's when it is not read: a symbol's length off)
                    same = ('format', 'rate_500k', 'mcs', 'short_gi', 'short_preamble', 'length', 'start', 'psdu_start')
                    self.assertEqual([g[k] for k in same], [full[k] for k in same])
                    self.assertAlmostEqual(g['end'], full['end'], delta=80 if g['format'] == FMT['ht'] else 0)

    def test_the_early_look_loses_no_frame_that_reading_it_whole_delivers(self):
        # The first octets of an OFDM frame are decoded before the rest of it is: at levels
        # where a good share of frames fail, with what the decoder had to correct all through
        # them, the look must not take for something else a beacon that then checks. (Rate 3/4
        # at 9 Mbit/s is the code with the fewest bits to a symbol and the most taken out.)
        for name, make, snr in (('ofdm 6', lambda f: w.ofdm_ppdu(f, 6), 2.6), ('ofdm 9', lambda f: w.ofdm_ppdu(f, 9), 4.0),
                                ('ofdm 48', lambda f: w.ofdm_ppdu(f, 48), 17.8), ('ofdm 54', lambda f: w.ofdm_ppdu(f, 54), 19.4),
                                ('ht 0', lambda f: w.ht_ppdu(f, 0), 3.6), ('ht 7', lambda f: w.ht_ppdu(f, 7), 21.6)):
            with self.subTest(name=name):
                frames = [w.beacon('network %02d ' % n + 'x' * 150, bssid='02:00:00:00:03:%02x' % n, seq=n)
                          for n in range(30)]
                x = self.air([make(f) for f in frames], snr, 20e3, gap=600, seed=len(name) + int(snr))
                whole = {g['psdu'] for g in self.receive(x) if g['fcs']}
                asked = self.receive(x, '--peek')
                self.assertEqual({g['psdu'] for g in asked if g['fcs']}, whole)
                self.assertTrue(0.2 * len(frames) < len(whole) < len(frames), f'{len(whole)}: not a level that tells')
                self.assertGreater(sum(g['head'] is not None for g in asked), len(whole) - 1, 'and they were asked about')

    def test_short_frames_are_read_without_asking(self):
        # No longer than the octets the look takes and the symbols behind them that settle the
        # decoder: read whole, and whoever asked for less sorts them out.
        cases = [('an ACK at 24', w.ofdm_ppdu(w.ack(), 24), w.ack(), 200),
                 ('an ACK at 6', w.ofdm_ppdu(w.ack(), 6), w.ack(), 200),
                 ('sixteen octets at 1', w.chips_to_samples(w.dsss_ppdu(w.fcs(bytes(range(12))), 1), 20e6),
                  w.fcs(bytes(range(12))), 900),
                 ('an aggregate of one short frame', w.ht_ppdu(w.ampdu([w.ack()]), 0, aggregation=True),
                  w.ampdu([w.ack()]), 200)]
        for name, wave, psdu, gap in cases:
            with self.subTest(name=name):
                got = self.receive(self.air([wave], 25, gap=gap), '--peek')
                self.assertEqual([(g['why'], g['psdu'], g['head']) for g in got], [(DECODED, psdu.hex(), None)])

    def test_an_aggregate_is_shown_from_its_first_delimiter(self):
        mpdus = [w.qos_data_frame(bytes([i]) * 300, seq=i) for i in range(4)]
        psdu = w.ampdu(mpdus)
        got = self.receive(self.air([w.ht_ppdu(psdu, 5, aggregation=True)], 28), '--peek')
        self.assertEqual([(g['why'], g['aggregation'], g['head']) for g in got], [(UNWANTED, 1, psdu[:PEEK].hex())])
        self.assertEqual(psdu[3], 0x4E, 'the delimiter, and the frame control behind it')

    def test_a_frame_cut_off_is_said_to_be(self):
        frame = self.frames(1, 1000)[0]
        x = self.air([w.ofdm_ppdu(frame, 6)], 25, gap=0)[:20000]
        got = self.receive(x)
        self.assertEqual([(g['format'], g['why']) for g in got], [(2, TRUNCATED)])

    def test_noise_and_what_is_not_wifi_yield_nothing(self):
        rng = np.random.default_rng(11)
        n = 200000
        t = np.arange(n) / 20e6
        noise = (rng.standard_normal(n) + 1j * rng.standard_normal(n)) * 100
        tone = 300 * np.exp(2j * np.pi * 3.1e6 * t)
        # a megahertz of frequency-shift keying, as Bluetooth is
        data = np.repeat(rng.integers(0, 2, n // 20) * 2 - 1, 20)[:n]
        fsk = 300 * np.exp(2j * np.pi * np.cumsum(data * 250e3) / 20e6 + 2j * np.pi * -4e6 * t)
        for name, x in (('noise', noise), ('tone', noise + tone), ('fsk', noise + fsk)):
            with self.subTest(name=name):
                self.assertEqual(self.receive(x), [])

    def test_the_stream_in_small_pieces_is_the_same_stream(self):
        frames = self.frames(3, 300)
        x = self.air([w.ofdm_ppdu(frames[0], 36), w.ht_ppdu(frames[1], 6, sgi=True),
                      w.chips_to_samples(w.dsss_ppdu(frames[2], 11), 20e6)], 30, 15e3)
        whole = self.receive(x)
        self.assertEqual([g['psdu'] for g in whole], [f.hex() for f in frames])
        self.assertEqual(self.receive(x, '--chunk', '97'), whole)


if __name__ == '__main__':
    unittest.main()
