# SPDX-License-Identifier: MIT
"""The sniffer whole (sniffer/src), over recordings of the 2.4 GHz band as the radio's stream
holds it: the reference transmitter's frames put on their channels of one wideband capture
(wifi_ref.Scene), replayed through the daemon itself (w1700k-sniffd --replay), and what it
writes read back by an independent reader (sniffer_pcap.py) and, where installed, by Wireshark's
tshark. Asked for all of them, every frame must come out once, on its channel, with its rate
and its time; unasked, the management frames must, and the rest must cost next to nothing; what
is not 802.11 must cost nothing; and a receiver that falls behind must say what it left out."""
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import unittest
from pathlib import Path

import sniffer_build as build
import sniffer_pcap as pcap

try:
    import resource
except ImportError:         # not a system with limits of this kind: the test that sets one is not run
    resource = None

try:
    import numpy as np
    import wifi_ref as w
except ImportError:
    np = None

NEEDS = unittest.skipUnless(np is not None and build.have_compiler(), 'needs NumPy and a C compiler')
LO = 2442e6            # the daemon's own: channel 7's centre, channels 1 to 13 within 40 MHz of it
LEAD_US = {'ofdm': 20, 'ht': 36, 'dsss': 192, 'dsss-short': 96}     # from the preamble's start to the PSDU


def announce_mcs(frame, mcs):
    """An HT PPDU whose HT-SIG says `mcs` over what MCS 0 carries: only the header is true."""
    real = w.ht_sig
    w.ht_sig = lambda m, *a, **k: real(mcs, *a, **k)
    try:
        return w.ht_ppdu(frame, 0)
    finally:
        w.ht_sig = real


def probe_response(beacon, to='02:00:00:00:00:77'):
    """What a beacon says, as its sender's answer to a probe: another kind of frame (subtype 5)."""
    return w.fcs(struct.pack('<H', 0x0050) + beacon[2:4] + w.mac(to) + beacon[10:-4])


class Replay:
    """A scene on disk and the daemon run over it."""

    def __init__(self, directory, seconds, fs=160e6, lo=LO, noise_rms=20.0, seed=5):
        self.dir, self.fs, self.lo = Path(directory), fs, lo
        self.scene = w.Scene(seconds, fs=fs, lo_hz=lo, noise_rms=noise_rms, seed=seed)
        self.sent = []
        self.runs = 0

    def add(self, name, kind, wave, channel, at, snr_db, frames, cfo_hz=0.0, **expect):
        fs_wave = 44e6 if kind.startswith('dsss') else 20e6
        wave = np.repeat(wave, 4) if kind.startswith('dsss') else wave
        self.scene.add(wave, fs_wave, channel, at, snr_db=snr_db, cfo_hz=cfo_hz)
        self.sent.append(dict(name=name, kind=kind, channel=channel, at=at, snr_db=snr_db, frames=frames, **expect))

    def write(self, dc=30 - 12j, ci16=False, **how):
        path = self.dir / ('scene.ci16' if ci16 else 'scene.iq')
        if ci16:        # as sdr-recv records: int16 I then int16 Q
            x = self.scene.samples(dc, **how)
            iq = np.empty(2 * len(x), dtype='<i2')
            iq[0::2] = np.clip(np.round(x.real), -8192, 8191)
            iq[1::2] = np.clip(np.round(x.imag), -8192, 8191)
            iq.tofile(path)
        else:
            self.scene.write(path, dc=dc, **how)
        return path

    def run(self, path, *args, check=True, frames='all', header='radiotap'):
        """The daemon over the recording: its result, the figures it prints, the capture it wrote
        (read back) and where. frames, header: what it is asked for, None for what it does
        unasked (management frames, behind PPI)."""
        self.runs += 1
        out = self.dir / f'out{self.runs}.cap'
        cmd = [build.sniffd(), '--replay', str(path), '--write', str(out), *args]
        if frames:
            cmd += ['--frames', frames]
        if header:
            cmd += ['--header', header]
        if (self.fs, self.lo) != (160e6, LO):       # the daemon's own are left to it
            cmd += ['--rate', str(int(self.fs / 1e6)), '--lo', repr(self.lo)]
        result = subprocess.run(cmd, capture_output=True, text=True, env=build.ENV, timeout=600)
        if check and result.returncode:
            raise AssertionError(f'w1700k-sniffd: {result.returncode}\n{result.stderr[-3000:]}')
        stats = json.loads(result.stdout.splitlines()[-1]) if result.returncode == 0 else None
        return result, stats, (pcap.read(out.read_bytes()) if result.returncode == 0 else None), out


class Matching:
    """A capture against what was put on the air."""

    def match(self, cap, sent, bad_fcs=False, phy_records=True):
        """Every record against what was sent; every frame sent against the records."""
        records = list(cap['records'])
        for s in sent:
            want = list(s['frames']) if (not s.get('bad') or bad_fcs) else []
            if s.get('header_only'):
                want = [b''] if phy_records else []
            got = [r for r in records if r['radiotap']['freq'] == round(w.channel_hz(s['channel']) / 1e6)
                   and abs(r['t_ns'] - s['at'] * 1e9) < 2000]
            self.assertEqual(sorted(r['frame'] for r in got), sorted(want), s['name'])
            refs = set()
            for r in got:
                records.remove(r)
                self.radio(r, s)
                refs.add(r['radiotap'].get('ampdu', {}).get('ref'))
            if s.get('ampdu') and got and not s.get('header_only'):
                self.assertEqual(len(refs), 1, 'one A-MPDU, one reference')
                self.assertEqual([r['radiotap']['ampdu']['last'] for r in got], [False] * (len(got) - 1) + [True])
                self.assertEqual([r['frame'] for r in got], s['frames'], 'subframes in their order')
        self.assertEqual(records, [], 'records of nothing that was sent')

    def radio(self, r, s):
        rt, kind = r['radiotap'], s['kind']
        name = s['name']
        self.assertEqual(rt['timestamp']['ts'], r['t_ns'], name)
        self.assertEqual((rt['timestamp']['unit'], rt['timestamp']['position']), (2, 1), 'nanoseconds, at the preamble')
        self.assertEqual((rt['timestamp']['accuracy'], rt['timestamp']['flags']), (50, 0x02), 'accuracy 50 ns, known')
        # where the preamble began: to a sample of the channel's stream (a DSSS one to a chip or two)
        self.assertAlmostEqual(r['t_ns'], s['at'] * 1e9, delta=1000 if kind.startswith('dsss') else 60, msg=name)
        if s.get('header_only'):        # no MPDU was read: somewhere in the preamble
            self.assertTrue(s['at'] * 1e6 - 1 <= rt['tsft'] <= s['at'] * 1e6 + 200, name)
        else:
            self.assertAlmostEqual(rt['tsft'], (s['at'] * 1e6 + LEAD_US[kind]), delta=1, msg=name)
        dsss = kind.startswith('dsss')
        self.assertEqual(rt['channel_flags'], pcap.CHANNEL_2GHZ | (pcap.CHANNEL_CCK if dsss else pcap.CHANNEL_OFDM), name)
        self.assertEqual(bool(rt['flags'] & pcap.FLAG_SHORT_PREAMBLE), kind == 'dsss-short', name)
        self.assertEqual(rt['antenna'], 0)
        self.assertAlmostEqual(rt['db_antsignal'] - rt['db_antnoise'], s['snr_db'], delta=3.5, msg=name)
        # in dBm as it is unless asked otherwise: as far over what the receiver's noise is taken to
        # be, -95 dBm, as the frame is over the noise (test_sniffer_levels.py)
        self.assertEqual(rt['dbm_antnoise'], -95, name)
        self.assertAlmostEqual(rt['dbm_antsignal'] + 95, rt['db_antsignal'] - rt['db_antnoise'], delta=1, msg=name)
        if kind == 'ht':
            self.assertNotIn('rate', rt)
            self.assertEqual((rt['mcs']['index'], rt['mcs']['sgi'], rt['mcs']['bw40'], rt['mcs']['greenfield']),
                             (s['mcs'], s.get('sgi', False), False, False), name)
            self.assertEqual(rt['mcs']['known'] & 0x1F, 0x1F, name)
        else:
            self.assertNotIn('mcs', rt)
            self.assertEqual(rt['rate'], 2 * s['rate'], name)
        if s.get('header_only'):
            self.assertEqual((rt['zero_length_psdu'], rt['flags'] & pcap.FLAG_FCS), (1, 0), name)
        else:
            self.assertNotIn('zero_length_psdu', rt)
            self.assertTrue(rt['flags'] & pcap.FLAG_FCS, 'the frame ends with its check sequence')
            self.assertEqual(bool(rt['flags'] & pcap.FLAG_BAD_FCS), bool(s.get('bad')), name)
        self.assertEqual('ampdu' in rt, bool(s.get('ampdu')) and not s.get('header_only'), name)
        if 'ampdu' in rt:
            self.assertTrue(rt['ampdu']['last_known'], name)
            self.assertTrue(rt['ampdu']['delimiter_crc_known'], name)


@NEEDS
class SceneTest(Matching, unittest.TestCase):
    """Thirteen milliseconds of a busy band."""

    MANAGEMENT = ('beacon at 6 Mbit/s', 'beacon at 1 Mbit/s', '11 Mbit/s, short preamble', 'beacon at 24 Mbit/s')

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        r = cls.replay = Replay(cls.tmp.name, 0.013)
        b1, b6, b11 = (w.beacon(ssid, channel=ch) for ssid, ch in (('one', 1), ('six-six', 6), ('eleven', 11)))
        data = w.data_frame(bytes(range(200)))
        mpdus = [w.qos_data_frame(bytes([7 * i]) * (100 + 30 * i), seq=i) for i in range(3)]
        broken = data[:-1] + bytes([data[-1] ^ 0xFF])
        r.add('beacon at 6 Mbit/s', 'ofdm', w.ofdm_ppdu(b6, 6), 6, 0.0015, 25, [b6], cfo_hz=30e3, rate=6)
        r.add('data at 54 Mbit/s', 'ofdm', w.ofdm_ppdu(data, 54), 6, 0.0022, 30, [data], cfo_hz=-20e3, rate=54)
        r.add('beacon at 1 Mbit/s', 'dsss', w.dsss_ppdu(b1, 1), 1, 0.0018, 15, [b1], cfo_hz=12e3, rate=1)
        r.add('HT MCS 7, short guard interval', 'ht', w.ht_ppdu(data, 7, sgi=True), 11, 0.0020, 32, [data],
              cfo_hz=5e3, mcs=7, sgi=True)
        r.add('11 Mbit/s, short preamble', 'dsss-short', w.dsss_ppdu(b11, 11, short=True), 11, 0.0040, 20, [b11],
              cfo_hz=-40e3, rate=11)
        r.add('beacon at 24 Mbit/s', 'ofdm', w.ofdm_ppdu(b1, 24), 1, 0.0070, 22, [b1], cfo_hz=50e3, rate=24)
        r.add('ACK', 'ofdm', w.ofdm_ppdu(w.ack(), 24), 13, 0.0082, 20, [w.ack()], rate=24)
        r.add('A-MPDU of three', 'ht', w.ht_ppdu(w.ampdu(mpdus), 4, aggregation=True), 3, 0.0090, 28, mpdus, mcs=4,
              sgi=False, ampdu=True)
        r.add('two streams: its header only', 'ht', announce_mcs(data, 9), 9, 0.0105, 26, [], mcs=9, sgi=False,
              header_only=True)
        r.add('a broken check sequence', 'ofdm', w.ofdm_ppdu(broken, 12), 6, 0.0113, 24, [broken], rate=12, bad=True)
        cls.path = r.write()
        cls.frames = sum(len(s['frames']) for s in r.sent if not s.get('bad'))        # 10

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_every_frame_once_on_its_channel(self):
        _, stats, cap, _ = self.replay.run(self.path)
        self.match(cap, self.replay.sent)
        self.assertEqual((cap['format'], cap['linktype'], cap['tsresol'], cap['if_name']),
                         ('pcapng', pcap.LINKTYPE_IEEE802_11_RADIOTAP, 9, 'w1700k-2g4'))
        self.assertEqual((stats['ppdus'], stats['frames'], stats['bad_fcs'], stats['dropped']), (10, self.frames, 1, 0))
        self.assertEqual(stats['headers_only'], 1)
        self.assertLessEqual(stats['bursts'], 12, 'bursts of nothing')
        self.assertEqual([r['dropped'] for r in cap['records']], [0] * len(cap['records']))
        self.assertEqual([(s['received'], s['dropped']) for s in cap['stats']], [(self.frames, 0)])

    def test_unasked_it_delivers_the_management_frames(self):
        # What the program does when nothing is said, and what a unit is configured to do: the
        # four beacons, each whole and checked, and nothing else. Passed over once their first
        # octets were read: the data at 54 Mbit/s and at MCS 7, the A-MPDU, and the frame whose
        # check sequence is wrong (it is never read that far). Read whole, being too short to
        # pass over, and not delivered: the ACK. Seen and not readable: the two streams.
        sent = [s for s in self.replay.sent if s['name'] in self.MANAGEMENT]
        _, stats, cap, _ = self.replay.run(self.path, frames=None, header=None)
        self.assertEqual((cap['format'], cap['linktype'], cap['tsresol']), ('pcapng', pcap.LINKTYPE_PPI, 9))
        self.assertEqual(len(cap['records']), 4)
        self.assertEqual((stats['ppdus'], stats['frames'], stats['unwanted'], stats['headers_only']), (10, 4, 5, 1))
        self.assertEqual((stats['bad_fcs'], stats['dropped'], stats['repeats']), (0, 0, 0))
        self.assertEqual([r['dropped'] for r in cap['records']], [0] * 4)
        self.assertEqual([(s['received'], s['dropped']) for s in cap['stats']], [(4, 0)])
        self.assertEqual([r['where'] for r in cap['records']], [None] * 4, 'no receiver was read: no place is said')
        # ... which is what asking for them gives, and with any number of workers
        for args in ((), ('--workers', '1'), ('--workers', '4'), ('--no-phy-records',)):
            _, again, asked, _ = self.replay.run(self.path, *args, frames='mgmt', header='ppi')
            self.assertEqual(sorted(r['packet'] for r in asked['records']), sorted(r['packet'] for r in cap['records']))
            self.assertEqual(again['unwanted'], 5)
        # ... and the frames it gives behind radiotap, asked for that: each at its time, on its
        # channel, at its rate, with its check sequence there and good
        _, _, radiotap, _ = self.replay.run(self.path, frames='mgmt')
        self.match(radiotap, sent)
        by_time = {r['t_ns']: r for r in radiotap['records']}
        for r in cap['records']:
            common, rt = r['ppi']['common'], by_time[r['t_ns']]['radiotap']
            self.assertEqual(r['frame'], by_time[r['t_ns']]['frame'])
            self.assertEqual((common['freq'], common['rate'], common['tsft'], common['channel_flags']),
                             (rt['freq'], rt['rate'], rt['tsft'], rt['channel_flags']))
            self.assertEqual(common['flags'], pcap.PPI_FCS)
            self.assertEqual((common['dbm_antsignal'], common['dbm_antnoise']), (rt['dbm_antsignal'], rt['dbm_antnoise']))

    def test_one_worker_or_four_the_same_capture(self):
        packets = []
        for workers in ('1', '4'):
            _, stats, cap, _ = self.replay.run(self.path, '--workers', workers)
            self.match(cap, self.replay.sent)
            # the A-MPDU reference carries the worker that received it: everything else is the same
            packets.append(sorted((r['t_ns'], r['frame'], r['radiotap']['freq']) for r in cap['records']))
        self.assertEqual(packets[0], packets[1])

    def test_classic_pcap(self):
        _, stats, cap, out = self.replay.run(self.path, '--format', 'pcap')
        self.assertEqual((cap['format'], cap['linktype'], cap['tsresol']), ('pcap', 127, 9))
        self.match(cap, self.replay.sent)
        self.assertEqual(stats['frames'], self.frames)

    def test_sdr_recv_recording_is_the_same_capture(self):
        _, _, words, _ = self.replay.run(self.path, '--workers', '1')
        _, _, ci16, _ = self.replay.run(self.replay.write(ci16=True), '--ci16', '--workers', '1')
        self.assertEqual([r['packet'] for r in ci16['records']], [r['packet'] for r in words['records']])

    def test_bad_check_sequences_and_headers_on_request(self):
        _, stats, cap, _ = self.replay.run(self.path, '--bad-fcs', '--no-phy-records')
        self.match(cap, self.replay.sent, bad_fcs=True, phy_records=False)
        self.assertEqual((stats['frames'], stats['bad_fcs']), (self.frames, 1))

    def test_calibration_gives_dbm(self):
        _, _, cap, _ = self.replay.run(self.path, '--cal', '-20')
        for r in cap['records']:
            rt = r['radiotap']
            self.assertEqual(rt['dbm_antsignal'], rt['db_antsignal'] - 128 - 20)
            self.assertEqual(rt['dbm_antnoise'], rt['db_antnoise'] - 128 - 20)

    def test_channels_can_be_left_out(self):
        _, stats, cap, _ = self.replay.run(self.path, '--channels', '1,11-13')
        self.match(cap, [s for s in self.replay.sent if s['channel'] in (1, 11, 13)])

    @unittest.skipUnless(shutil.which('tshark'), 'needs tshark')
    def test_wireshark_reads_it_the_same(self):
        _, _, cap, out = self.replay.run(self.path, '--workers', '1', '--bad-fcs')
        fields = ['frame.time_epoch', 'radiotap.length', 'radiotap.channel.freq', 'radiotap.datarate',
                  'radiotap.mcs.index', 'radiotap.flags.badfcs', 'wlan.fc.type_subtype', 'radiotap.ampdu.reference',
                  'radiotap.timestamp.ts', 'radiotap.db_antsignal', 'radiotap.mactime', 'frame.len', '_ws.malformed']
        known = subprocess.run(['tshark', '-G', 'fields'], capture_output=True, text=True).stdout
        optional = [f for f in ('radiotap.0_len_psdu.type', 'radiotap.timestamp.unit', 'radiotap.timestamp.spos',
                                'radiotap.timestamp.flags.accuracy', 'radiotap.ampdu.flags.delim_crc_known',
                                'radiotap.ampdu.flags.delim_crc_error', 'radiotap.ampdu.delim_crc')
                    if f'\t{f}\t' in known]
        zero = 'radiotap.0_len_psdu.type' if 'radiotap.0_len_psdu.type' in optional else None
        fields += optional
        result = subprocess.run(['tshark', '-r', str(out), '-T', 'fields', '-E', 'separator=|',
                                 *(x for f in fields for x in ('-e', f))], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = [dict(zip(fields, line.split('|'))) for line in result.stdout.splitlines()]
        self.assertEqual(len(rows), len(cap['records']))
        for row, r in zip(rows, cap['records']):
            rt = r['radiotap']
            self.assertEqual(row['_ws.malformed'], '')
            self.assertEqual(round(float(row['frame.time_epoch']) * 1e9), r['t_ns'])
            self.assertEqual(int(row['radiotap.timestamp.ts']), r['t_ns'])
            if 'radiotap.timestamp.unit' in row and row['radiotap.timestamp.unit']:
                self.assertEqual(int(row['radiotap.timestamp.unit'], 0), 2)
            if 'radiotap.timestamp.spos' in row and row['radiotap.timestamp.spos']:
                self.assertEqual(int(row['radiotap.timestamp.spos'], 0), 1)
            if 'radiotap.timestamp.flags.accuracy' in row and row['radiotap.timestamp.flags.accuracy']:
                self.assertIn(row['radiotap.timestamp.flags.accuracy'], ('1', 'True'))
            self.assertEqual(int(row['frame.len']), len(r['packet']))
            self.assertEqual(int(row['radiotap.channel.freq']), rt['freq'])
            self.assertEqual(int(row['radiotap.db_antsignal']), rt['db_antsignal'])
            self.assertEqual(row['radiotap.mcs.index'], str(rt['mcs']['index']) if 'mcs' in rt else '')
            self.assertEqual(row['radiotap.ampdu.reference'], str(rt['ampdu']['ref']) if 'ampdu' in rt else '')
            if 'ampdu' in rt and 'radiotap.ampdu.delim_crc' in row and row['radiotap.ampdu.delim_crc']:
                self.assertEqual(int(row['radiotap.ampdu.delim_crc'], 0), rt['ampdu']['delimiter_crc'])
            self.assertEqual(int(row['radiotap.mactime']), rt['tsft'])
            if zero:
                self.assertEqual(int(row[zero], 0) if row[zero] else None, 1 if 'zero_length_psdu' in rt else None)
            if 'rate' in rt:
                self.assertEqual(float(row['radiotap.datarate']), rt['rate'] / 2)
            if r['frame']:
                self.assertEqual(row['radiotap.flags.badfcs'] in ('1', 'True'), bool(rt['flags'] & pcap.FLAG_BAD_FCS))
                self.assertEqual(int(row['wlan.fc.type_subtype'], 0), (r['frame'][0] >> 2 & 3) << 4 | r['frame'][0] >> 4)

    def _check_released(self, kind, runner):
        _, every, want, _ = self.replay.run(self.path, '--workers', '1')
        _, some, survey, _ = self.replay.run(self.path, '--workers', '1', frames='mgmt')
        converted = {'all': every['converted'], 'mgmt': some['converted']}
        program = build.released(kind)
        if program is None:
            self.skipTest(f'no compiler for {kind} build')
        out = Path(self.tmp.name) / f'{kind}.pcapng'
        for frames, capture, count in (('all', want, self.frames), ('mgmt', survey, 4)):
            result = subprocess.run([*runner, program, '--replay', str(self.path), '--write', str(out), '--workers',
                                     '1', '--frames', frames, '--header', 'radiotap'],
                                    capture_output=True, text=True, timeout=900)
            self.assertEqual(result.returncode, 0, result.stderr[-2000:])
            got = pcap.read(out.read_bytes())
            self.assertEqual(len(got['records']), len(capture['records']), (kind, frames))
            for a, b in zip(got['records'], capture['records']):
                # the levels are floating point through another compiler's arithmetic: to a decibel
                levels = ('db_antsignal', 'db_antnoise')
                self.assertEqual((a['t_ns'], a['frame'], {k: v for k, v in a['radiotap'].items() if k not in levels}),
                                 (b['t_ns'], b['frame'], {k: v for k, v in b['radiotap'].items() if k not in levels}),
                                 (kind, frames))
                for level in levels:
                    self.assertAlmostEqual(a['radiotap'][level], b['radiotap'][level], delta=1, msg=kind)
            figures = json.loads(result.stdout.splitlines()[-1])
            self.assertEqual(figures['frames'], count, (kind, frames))
            # what was converted is counted in samples, not in time: the same on any processor
            self.assertEqual(figures['converted'], converted[frames], (kind, frames))

    def test_the_program_as_built(self):
        # What sniffer/build.py makes for this machine: the capture, record for record.
        self._check_released('host', [])

    def test_the_program_as_the_unit_runs_it(self):
        # What sniffer/build.py makes for the unit's aarch64 processor, run under qemu-aarch64.
        if not shutil.which('qemu-aarch64'):
            self.skipTest('needs qemu-aarch64')
        self._check_released('unit', ['qemu-aarch64'])

    def test_ampdu_delimiter_crc_flags_and_value(self):
        """A-MPDU radiotap flags must set delimiter_crc_known (0x0020) both when CRC is valid
        and when CRC is wrong (with delimiter_crc_error 0x0010), carrying the delimiter CRC octet."""
        with tempfile.TemporaryDirectory() as tmp:
            r = Replay(tmp, 0.006, seed=17)
            m0 = w.qos_data_frame(bytes([0x11]) * 80, seq=1)
            m1 = w.qos_data_frame(bytes([0x22]) * 96, seq=2)
            agg = bytearray(w.ampdu([m0, m1]))
            crc0 = agg[2]
            off1 = (4 + len(m0) + 3) & ~3
            self.assertEqual(agg[off1 + 3], 0x4E)
            agg[off1 + 2] ^= 0xFF  # corrupt delimiter CRC; subframe still accepted via valid MPDU FCS
            crc1_bad = agg[off1 + 2]
            r.add('ampdu mixed delim crc', 'ht', w.ht_ppdu(bytes(agg), 4, aggregation=True), 6, 0.0020, 28,
                  [m0, m1], mcs=4, sgi=False, ampdu=True)
            _, stats, cap, _ = r.run(r.write(), '--workers', '1')
            self.assertEqual(len(cap['records']), 2)
            a0, a1 = cap['records'][0]['radiotap']['ampdu'], cap['records'][1]['radiotap']['ampdu']
            self.assertEqual((a0['delimiter_crc_known'], a0['delimiter_crc_error'], a0['delimiter_crc']),
                             (True, False, crc0))
            self.assertEqual((a1['delimiter_crc_known'], a1['delimiter_crc_error'], a1['delimiter_crc']),
                             (True, True, crc1_bad))
            self.assertEqual((a0['last'], a1['last']), (False, True))

    def test_what_is_not_a_recording(self):
        short = Path(self.tmp.name) / 'short.iq'
        short.write_bytes(bytes(100))
        result, _, _, _ = self.replay.run(short, check=False)
        self.assertEqual(result.returncode, 1)
        self.assertIn('not a recording', result.stderr)
        result, _, _, _ = self.replay.run(Path(self.tmp.name) / 'absent.iq', check=False)
        self.assertEqual(result.returncode, 1)
        for bad in (['--lo', '2442.1e6'], ['--rate', '100'], ['--channels', '0'], ['--channels', '1,6,'],
                    ['--format', 'json'], ['--workers', '0'], ['--frames', 'some']):
            result = subprocess.run([build.sniffd(), '--replay', str(self.path), '--write', str(short) + '.out', *bad],
                                    capture_output=True, text=True, env=build.ENV)
            self.assertEqual(result.returncode, 2, bad)

    def test_a_number_that_is_none_is_refused(self):
        """Not taken for some number and run with: of a word atof() makes 0, and it takes any
        sign. `--drop-ms -1` read nothing of a recording and reported success; `--open-db x`
        opened a burst on every stretch of noise."""
        out = Path(self.tmp.name) / 'refused.cap'
        for option, value, said in (
                ('--shed-ms', '-5', '--shed-ms: milliseconds, 0 or more'), ('--shed-ms', 'abc', '--shed-ms: '),
                ('--drop-ms', '-1', '--drop-ms: milliseconds, 0 or more'), ('--drop-ms', 'nan', '--drop-ms: '),
                ('--open-db', '-99', '--open-db: '), ('--open-db', 'x', '--open-db: '), ('--open-db', '0.5', '--open-db: '),
                ('--open-db', '1e999', '--open-db: '), ('--filter', '0', '--filter: 20, 40, 80, 160 or 320 (MHz)'),
                ('--filter', '-40', '--filter: '), ('--filter', '37', '--filter: '), ('--cal', 'abc', '--cal: '),
                ('--cal', '1e9', '--cal: '), ('--serve-clients', '-1', '--serve-clients: 1 to 16'),
                ('--serve-clients', '17', '--serve-clients: '), ('--pump-cpu', 'zz', '--pump-cpu: '),
                ('--port', '57012x', '--port: 1 to 65535'), ('--port', '0', '--port: '), ('--workers', '2.5', '--workers: 1 to 8'),
                ('--rate', '80x', '--rate: 40, 80 or 160'), ('--lo', '', '--lo: '), ('--gps-baud', '921600 ', '--gps-baud: '),
                ('--gain', '3,9x', '--gain: auto, agc, or LNA,LPF'), ('--gain', '5,9', '--gain: '), ('--gain', '3', '--gain: '),
                ('--listen', 'localhost', '--listen: an IPv4 address'), ('--listen', 'A' * 4000, '--listen: ')):
            with self.subTest(option=option, value=value[:20]):
                result = subprocess.run([build.sniffd(), '--replay', str(self.path), '--write', str(out), option, value],
                                        capture_output=True, text=True, env=build.ENV)
                self.assertEqual(result.returncode, 2, result.stdout[-300:])
                self.assertIn('w1700k-sniffd: ' + said, result.stderr)
                self.assertFalse(out.exists(), 'nothing was begun')
        # and the numbers these take are still taken, the ends of their ranges included
        for option, value in (('--shed-ms', '0'), ('--drop-ms', '1e9'), ('--open-db', '6'), ('--open-db', '40'),
                              ('--filter', '80'), ('--cal', '-150'), ('--pump-cpu', '0'), ('--port', '65535'),
                              ('--lo', '2442000000.0'), ('--listen', '127.0.0.1'), ('--gain', '0,0'), ('--gain', '4,9'),
                              ('--gain', 'agc')):
            with self.subTest(option=option, value=value):
                result = subprocess.run([build.sniffd(), '--replay', str(self.path), '--write', str(out), option, value],
                                        capture_output=True, text=True, env=build.ENV)
                self.assertEqual(result.returncode, 0, result.stderr[-300:])

    def test_an_address_as_long_as_the_status_is_refused_before_it_is_written(self):
        """--gps-only wrote its status with whatever --listen said, and the text was put
        together by a pattern that writes past its buffer once a piece is cut short
        (test_sniffer_parts.py, SourceTest): four thousand characters went 1600 past the end
        of 3072, on the stack."""
        result = subprocess.run([build.sniffd(), '--gps-only', '--gps', '/dev/null', '--listen', 'A' * 4000,
                                 '--status', str(Path(self.tmp.name) / 'status.json')],
                                capture_output=True, text=True, env=build.ENV, timeout=60)
        self.assertEqual(result.returncode, 2)
        self.assertIn('--listen: an IPv4 address', result.stderr)

    @unittest.skipUnless(os.path.exists('/dev/full'), 'needs /dev/full')
    def test_a_capture_that_did_not_fit_the_disk_is_not_a_success(self):
        result = subprocess.run([build.sniffd(), '--replay', str(self.path), '--write', '/dev/full', '--frames', 'all'],
                                capture_output=True, text=True, env=build.ENV, timeout=600)
        self.assertEqual(result.returncode, 1, result.stderr[-500:])
        self.assertEqual(result.stderr.count('/dev/full: No space left on device: the capture in the file ends here'), 1,
                         result.stderr[-500:])
        # the receiver did its part, and says so as ever
        self.assertEqual(json.loads(result.stdout.splitlines()[-1])['frames'], self.frames)

    @staticmethod
    def with_memory(megabytes):
        """For a program about to be started: so much memory of its own (what it allocates
        and its threads' stacks, of 8 MB each whatever this machine gives them otherwise; a
        file it maps to read is not counted)."""
        def limit():
            hard = resource.getrlimit(resource.RLIMIT_STACK)[1]
            resource.setrlimit(resource.RLIMIT_STACK, (8 << 20 if hard == resource.RLIM_INFINITY else min(8 << 20, hard), hard))
            resource.setrlimit(resource.RLIMIT_DATA, (megabytes << 20, megabytes << 20))
        return limit

    @unittest.skipUnless(resource and hasattr(resource, 'RLIMIT_DATA') and sys.platform.startswith('linux'),
                         'needs Linux, where a limit on a program\'s data counts all that it allocates')
    def test_a_recording_larger_than_the_memory_it_may_have(self):
        """A recording is mapped, not read in: 160 Msps are 640 MB a second, and one of some
        length is more than a machine's memory, the unit's above all. Here the program may
        have 64 MB of its own (by itself it needs 48, most of it its threads' stacks) and is
        given a recording of 166 MB, the scene twenty times over."""
        long = Path(self.tmp.name) / 'long.iq'
        with long.open('wb') as stream:
            for _ in range(20):
                stream.write(self.path.read_bytes())
        self.addCleanup(long.unlink)
        out = Path(self.tmp.name) / 'long.cap'
        result = subprocess.run([build.sniffd(sanitize=False), '--replay', str(long), '--write', str(out), '--frames', 'all'],
                                capture_output=True, text=True, timeout=600, preexec_fn=self.with_memory(64))
        self.assertEqual(result.returncode, 0, result.stderr[-500:])
        self.assertGreater(long.stat().st_size, 2 * (64 << 20))
        self.assertEqual(json.loads(result.stdout.splitlines()[-1])['frames'], 20 * self.frames)
        # (--ci16 turns the words into the stream's own where they lie, in pages of its own:
        # that recording does need its size in memory, and says so when it has not got it)
        ci16 = Path(self.tmp.name) / 'long.ci16'
        ci16.write_bytes(self.replay.write(ci16=True).read_bytes() * 2)        # 16 MB
        self.addCleanup(ci16.unlink)
        result = subprocess.run([build.sniffd(sanitize=False), '--replay', str(ci16), '--ci16', '--write', str(out)],
                                capture_output=True, text=True, timeout=600, preexec_fn=self.with_memory(8))
        self.assertEqual(result.returncode, 1, result.stderr[-500:])
        self.assertIn(f'{ci16}: no room for it (15 MB of addresses, and of memory)', result.stderr)


@NEEDS
class BehindTest(Matching, unittest.TestCase):
    """A receiver that has fallen behind: what it still reads, what it leaves, and what it says.

    As if the recording's end were now. What began more than 16 ms before it is past saving.
    What began more than 8 ms before it is behind: management frames are still read, but not
    one whose sender has just been heard saying the same, and nothing else is. The rest is in
    time."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        r = cls.replay = Replay(cls.tmp.name, 0.020, seed=6)
        a = [w.beacon('network A', bssid='02:00:00:00:0a:01', channel=1, seq=n) for n in range(3)]
        b = [w.beacon('network B', bssid='02:00:00:00:0b:02', channel=1, seq=n) for n in range(2)]
        answer = probe_response(a[0])
        data = [w.data_frame(bytes(range(256)) * 2, seq=n) for n in range(3)]
        mpdus = [w.qos_data_frame(bytes([9 * i]) * 200, seq=i) for i in range(3)]
        cls.lost = ['data, long ago']
        cls.left = ['data', 'A again', 'A-MPDU', 'B again']               # behind, and passed over
        cls.repeats = ['A again', 'B again']
        r.add('data, long ago', 'ofdm', w.ofdm_ppdu(data[0], 54), 6, 0.0020, 28, [data[0]], rate=54)
        r.add('A', 'ofdm', w.ofdm_ppdu(a[0], 6), 1, 0.0050, 24, [a[0]], rate=6)
        r.add('data', 'ofdm', w.ofdm_ppdu(data[1], 54), 6, 0.0056, 28, [data[1]], rate=54)
        r.add('A again', 'ofdm', w.ofdm_ppdu(a[1], 6), 1, 0.0064, 24, [a[1]], rate=6)
        r.add('B', 'dsss', w.dsss_ppdu(b[0], 1), 1, 0.0072, 18, [b[0]], rate=1)
        r.add('A answers a probe', 'ofdm', w.ofdm_ppdu(answer, 6), 1, 0.0084, 24, [answer], rate=6)
        r.add('A-MPDU', 'ht', w.ht_ppdu(w.ampdu(mpdus), 4, aggregation=True), 11, 0.0090, 28, mpdus, mcs=4, ampdu=True)
        r.add('B again', 'dsss', w.dsss_ppdu(b[1], 1), 1, 0.0096, 18, [b[1]], rate=1)
        r.add('data, in time', 'ofdm', w.ofdm_ppdu(data[2], 54), 6, 0.0130, 28, [data[2]], rate=54)
        r.add('A, in time', 'ofdm', w.ofdm_ppdu(a[2], 6), 1, 0.0140, 24, [a[2]], rate=6)
        r.add('ACK, in time', 'ofdm', w.ofdm_ppdu(w.ack(), 24), 6, 0.0150, 24, [w.ack()], rate=24)
        cls.path = r.write()

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_behind(self, frames):
        return self.replay.run(self.path, '--shed-ms', '8', '--drop-ms', '16', '--workers', '1', frames=frames)

    def test_all_frames_asked_for(self):
        # Behind, every PPDU is still reported: the ones passed over as records without data.
        _, stats, cap, _ = self.run_behind('all')
        sent = [dict(s, frames=[], header_only=True) if s['name'] in self.left else s
                for s in self.replay.sent if s['name'] not in self.lost]
        self.match(cap, sent)
        self.assertEqual((stats['frames'], stats['headers_only'], stats['repeats'], stats['unwanted']), (6, 4, 2, 0))
        self.assertEqual(stats['dropped'], len(self.lost) + len(self.left))
        # every loss is on the record that follows it: the burst that was past saving on the
        # first, a PPDU passed over on its own
        self.assertEqual([(bool(r['frame']), r['dropped']) for r in cap['records']],
                         [(True, 1), (False, 1), (False, 1), (True, 0), (True, 0), (False, 1), (False, 1),
                          (True, 0), (True, 0), (True, 0)])
        self.assertEqual(cap['stats'][-1]['dropped'], stats['dropped'])
        for r in cap['records']:
            if not r['frame'] and r['radiotap']['freq'] == 2437:
                self.assertEqual(r['radiotap']['rate'], 108, 'a PPDU passed over keeps its rate')

    def test_management_frames_asked_for(self):
        # The same band for a survey: both networks, the answer to the probe, and network A
        # again once the receiver is in time. Of what was passed over, only the two repeats
        # were wanted and are counted as lost; nobody asked for the data.
        _, stats, cap, _ = self.run_behind('mgmt')
        kept = ('A', 'B', 'A answers a probe', 'A, in time')
        self.match(cap, [s for s in self.replay.sent if s['name'] in kept])
        self.assertEqual((stats['frames'], stats['repeats'], stats['unwanted']), (4, 2, 4))
        self.assertEqual(stats['dropped'], len(self.lost) + len(self.repeats))
        self.assertEqual([r['dropped'] for r in cap['records']], [1, 1, 0, 1])
        self.assertEqual(cap['stats'][-1]['dropped'], stats['dropped'])

    def test_in_time_nothing_is_a_repeat(self):
        # The same sender ten times a second is what a survey is made of: while the receiver
        # keeps up, every beacon is delivered.
        _, stats, cap, _ = self.replay.run(self.path, '--workers', '1', frames='mgmt')
        self.assertEqual((stats['frames'], stats['repeats'], stats['dropped']), (6, 0, 0))
        self.match(cap, [s for s in self.replay.sent if s['kind'] != 'ht' and s['frames'][0][0] & 0x0C == 0])


@NEEDS
class AirTest(unittest.TestCase):
    """What the band does to a receiver that takes all of it."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def frames_of(self, cap):
        return sorted((r['radiotap']['freq'], r['frame']) for r in cap['records'] if r['frame'])

    def test_an_exchange_and_two_channels_at_once(self):
        r = Replay(self.tmp.name, 0.008, lo=2449.5e6)        # between channels 6 and 11
        data, other, ack = w.data_frame(bytes(300), seq=1), w.data_frame(bytes(range(256)), seq=2), w.ack()
        # data, a SIFS, its ACK: one burst of the detector's, two PPDUs
        wave = w.ofdm_ppdu(data, 36)
        r.add('data', 'ofdm', wave, 6, 0.0020, 27, [data], rate=36)
        r.add('ack', 'ofdm', w.ofdm_ppdu(ack, 24), 6, 0.0020 + len(wave) / 20e6 + 10e-6, 24, [ack], rate=24)
        # at the same moment on channels 1 and 11, and a weaker one two channels from a strong one
        r.add('ch 1', 'ht', w.ht_ppdu(other, 5), 1, 0.0040, 30, [other], mcs=5)
        r.add('ch 11', 'ofdm', w.ofdm_ppdu(data, 18), 11, 0.00402, 22, [data], rate=18)
        r.add('ch 4', 'dsss', w.dsss_ppdu(data, 2), 4, 0.0050, 18, [data], rate=2)
        _, stats, cap, _ = r.run(r.write())
        self.assertEqual(self.frames_of(cap), sorted((round(w.channel_hz(s['channel']) / 1e6), s['frames'][0]) for s in r.sent))
        self.assertEqual(stats['frames'], 5)

    def test_a_long_frame_does_not_swallow_another_channels_frames(self):
        # A beacon at 1 Mbit/s on channel 6 lasts 2.3 ms, and channel 11 goes on meanwhile.
        # The detector first notices a frame by its leading edge, or by the skirt of a frame
        # on another channel that began just before it, and that can be two channels from
        # where the frame is: here the beacon begins as a frame on channel 11 does, a few
        # microseconds apart, three times over. What is then sent on channel 11 is five
        # channels from the beacon and has nothing to do with it.
        r = Replay(self.tmp.name, 0.016, seed=4)
        rng = np.random.default_rng(2)
        payload = bytes(rng.integers(0, 256, 300, dtype=np.uint8))
        n = 0

        def data(kind, rate, at, octets=300):
            nonlocal n
            frame = w.data_frame(payload[:octets] if octets <= 300 else payload * 5, seq=n)
            wave = w.dsss_ppdu(frame, rate) if kind == 'dsss' else w.ofdm_ppdu(frame, rate)
            r.add(f'channel 11, frame {n}', kind, wave, 11, at, 22, [frame], rate=rate)
            n += 1

        for episode, (t0, apart) in enumerate(((0.0020, 13e-6), (0.0065, 2e-6), (0.0110, 21e-6))):
            beacon = w.beacon(f'the long one {episode}', bssid=f'02:00:00:00:06:{episode:02x}', channel=6)[:-4]
            beacon = w.fcs(beacon + bytes([221, 200]) + bytes(200))
            other = w.beacon(f'meanwhile {episode}', bssid=f'02:00:00:00:0b:{episode:02x}', channel=11)
            data('dsss', 11, t0)
            r.add(f'beacon on channel 6, {episode}', 'dsss', w.dsss_ppdu(beacon, 1), 6, t0 + apart, 30, [beacon], rate=1)
            data('ofdm', 54, t0 + 0.000537, octets=1400)
            data('dsss', 11, t0 + 0.000873)
            data('ofdm', 54, t0 + 0.001409, octets=1400)
            r.add(f'beacon on channel 11, {episode}', 'ofdm', w.ofdm_ppdu(other, 6), 11, t0 + 0.001745, 22, [other], rate=6)
            data('ofdm', 54, t0 + 0.002221, octets=1400)
        path = r.write()
        _, stats, cap, _ = r.run(path)
        self.assertEqual(self.frames_of(cap), sorted((round(w.channel_hz(s['channel']) / 1e6), s['frames'][0]) for s in r.sent))
        self.assertEqual((stats['frames'], stats['duplicates']), (len(r.sent), 0))
        _, stats, cap, _ = r.run(path, frames='mgmt')
        self.assertEqual(self.frames_of(cap), sorted((round(w.channel_hz(s['channel']) / 1e6), s['frames'][0])
                                                     for s in r.sent if 'beacon' in s['name']))

    def test_weak_frames(self):
        # a little above where the detector opens (5 dB over a channel's noise)
        r = Replay(self.tmp.name, 0.012)
        beacon = w.beacon('far away', channel=1)
        r.add('6 Mbit/s at 9 dB', 'ofdm', w.ofdm_ppdu(beacon, 6), 1, 0.0020, 9, [beacon], rate=6)
        r.add('1 Mbit/s at 8 dB', 'dsss', w.dsss_ppdu(beacon, 1), 11, 0.0030, 8, [beacon], rate=1)
        r.add('MCS 0 at 10 dB', 'ht', w.ht_ppdu(beacon, 0), 6, 0.0080, 10, [beacon], mcs=0)
        _, stats, cap, _ = r.run(r.write())
        self.assertEqual(self.frames_of(cap), [(2412, beacon), (2437, beacon), (2462, beacon)])

    def test_a_long_frame_and_one_right_behind_it(self):
        r = Replay(self.tmp.name, 0.012)
        long_one, ack = w.data_frame(bytes(range(256)) + bytes(44), seq=3), w.ack()
        wave = w.dsss_ppdu(long_one, 1)                 # 2.8 ms: more than two hundred slices
        r.add('long', 'dsss', wave, 6, 0.0015, 20, [long_one], rate=1)
        r.add('ack', 'dsss', w.dsss_ppdu(ack, 1), 6, 0.0015 + len(wave) / 11e6 + 10e-6, 20, [ack], rate=1)
        _, stats, cap, _ = r.run(r.write())
        self.assertEqual(self.frames_of(cap), sorted([(2437, long_one), (2437, ack)]))

    def test_what_is_passed_over_is_not_converted(self):
        # Three long frames of data, 1.9 ms each, and a beacon a SIFS behind the last. Asked for
        # management frames, the receiver reads the beacon and a few symbols of each of the
        # others: the samples between never go through its down-converter, which is where most
        # of the work on a frame is.
        r = Replay(self.tmp.name, 0.012)
        beacon = w.beacon('behind the traffic', channel=6)
        data, at = [w.data_frame(bytes(1400), seq=n) for n in range(3)], 0.002
        for n, frame in enumerate(data):
            wave = w.ofdm_ppdu(frame, 6)
            r.add(f'data {n}', 'ofdm', wave, 6, at, 25, [frame], rate=6)
            at += len(wave) / 20e6 + (10e-6 if n == 2 else 150e-6)
        r.add('beacon', 'ofdm', w.ofdm_ppdu(beacon, 12), 6, at, 25, [beacon], rate=12)
        path = r.write()
        _, every, cap, _ = r.run(path)
        self.assertEqual(self.frames_of(cap), sorted((2437, f) for f in data + [beacon]))
        self.assertGreater(every['converted'], 0.45 * r.scene.n, 'half the recording is their frames')
        _, survey, cap, _ = r.run(path, frames='mgmt')
        self.assertEqual(self.frames_of(cap), [(2437, beacon)])
        self.assertEqual((survey['frames'], survey['unwanted'], survey['dropped']), (1, 3, 0))
        self.assertLess(survey['converted'], 0.08 * every['converted'])
        # and behind, with all frames asked for: the same saving, and each said to be missing
        _, shed, cap, _ = r.run(path, '--shed-ms', '0.001')
        self.assertEqual(self.frames_of(cap), [(2437, beacon)])
        self.assertEqual((shed['headers_only'], shed['dropped']), (3, 3))
        self.assertLess(shed['converted'], 0.08 * every['converted'])

    def test_a_beacon_right_behind_a_long_frame_of_another_kind(self):
        # 2.6 ms at 1 Mbit/s that nobody asked for, and ten microseconds behind it a beacon:
        # passed over to the chip, the search goes on where the beacon begins.
        r = Replay(self.tmp.name, 0.012)
        long_one, beacon = w.data_frame(bytes(range(256)) + bytes(44), seq=3), w.beacon('right behind it', channel=6)
        wave = w.dsss_ppdu(long_one, 1)
        r.add('long', 'dsss', wave, 6, 0.0015, 20, [long_one], rate=1)
        r.add('beacon', 'dsss', w.dsss_ppdu(beacon, 1), 6, 0.0015 + len(wave) / 11e6 + 10e-6, 20, [beacon], rate=1)
        path = r.write()
        _, every, cap, _ = r.run(path)
        self.assertEqual(self.frames_of(cap), sorted([(2437, long_one), (2437, beacon)]))
        _, survey, cap, _ = r.run(path, frames='mgmt')
        self.assertEqual(self.frames_of(cap), [(2437, beacon)])
        self.assertAlmostEqual(cap['records'][0]['t_ns'], r.sent[1]['at'] * 1e9, delta=1000)
        self.assertLess(survey['converted'], 0.5 * every['converted'])

    def test_a_management_frame_whose_check_sequence_is_wrong(self):
        # Not delivered, like any frame that does not check; on request it is, marked, and a
        # frame of another kind still is not.
        r = Replay(self.tmp.name, 0.008)
        beacon, data = w.beacon('whole', channel=11), w.data_frame(bytes(200))
        broken = w.beacon('not whole', bssid='02:00:00:00:00:0b', channel=11)
        broken, data = broken[:-1] + bytes([broken[-1] ^ 0x55]), data[:-1] + bytes([data[-1] ^ 0x55])
        r.add('beacon', 'ofdm', w.ofdm_ppdu(beacon, 6), 11, 0.0020, 22, [beacon], rate=6)
        r.add('broken beacon', 'ofdm', w.ofdm_ppdu(broken, 6), 11, 0.0030, 22, [broken], rate=6)
        r.add('broken data', 'ofdm', w.ofdm_ppdu(data, 24), 11, 0.0040, 22, [data], rate=24)
        r.add('broken beacon at 1 Mbit/s', 'dsss', w.dsss_ppdu(broken, 1), 1, 0.0050, 18, [broken], rate=1)
        path = r.write()
        _, stats, cap, _ = r.run(path, frames='mgmt')
        self.assertEqual(self.frames_of(cap), [(2462, beacon)])
        self.assertEqual((stats['frames'], stats['bad_fcs'], stats['unwanted']), (1, 2, 1))
        _, stats, cap, _ = r.run(path, '--bad-fcs', frames='mgmt')
        self.assertEqual(self.frames_of(cap), sorted([(2462, beacon), (2462, broken), (2412, broken)]))
        # (in the order they were on the air: two workers write each frame as they finish it)
        self.assertEqual([bool(rec['radiotap']['flags'] & pcap.FLAG_BAD_FCS)
                          for rec in sorted(cap['records'], key=lambda rec: rec['t_ns'])], [False, True, True])

    def test_a_survey_at_other_rates_of_the_stream(self):
        # The down-converter passes over samples in each of its three shapes (one, two or three
        # halvings): data, and a beacon a SIFS behind it, on every channel the capture holds.
        data, beacon = w.data_frame(bytes(range(250)) * 4, seq=8), w.beacon('at any rate')
        for fs, lo, channels in ((160e6, LO, (1, 6, 13)), (80e6, 2427e6, (1, 6)), (40e6, 2437e6, (6,))):
            with self.subTest(fs=fs):
                r = Replay(self.tmp.name, 0.012, fs=fs, lo=lo)
                for n, channel in enumerate(channels):
                    for kind, make, rate, at in (('ofdm', lambda f: w.ofdm_ppdu(f, 54), 54, 0.0040 + 0.0003 * n),
                                                 ('dsss', lambda f: w.dsss_ppdu(f, 11), 11, 0.0060 + 0.0015 * n)):
                        wave = make(data)
                        behind = at + len(wave) / (20e6 if kind == 'ofdm' else 11e6) + 10e-6
                        r.add(f'data ch {channel} {kind}', kind, wave, channel, at, 24, [data], rate=rate)
                        r.add(f'beacon ch {channel} {kind}', kind, make(beacon), channel, behind, 24, [beacon], rate=rate)
                path = r.write()
                _, every, cap, _ = r.run(path)
                self.assertEqual(len(self.frames_of(cap)), 4 * len(channels))
                _, survey, cap, _ = r.run(path, frames='mgmt')
                self.assertEqual(self.frames_of(cap), sorted((round(w.channel_hz(c) / 1e6), beacon) for c in channels * 2))
                self.assertEqual((survey['frames'], survey['unwanted']), (2 * len(channels), 2 * len(channels)))
                self.assertLess(survey['converted'], every['converted'])
                for rec in cap['records']:
                    at = next(s['at'] for s in r.sent if s['frames'] == [beacon]
                              and round(w.channel_hz(s['channel']) / 1e6) == rec['radiotap']['freq']
                              and (s['kind'] == 'dsss') == bool(rec['radiotap']['channel_flags'] & pcap.CHANNEL_CCK))
                    self.assertAlmostEqual(rec['t_ns'], at * 1e9, delta=1000)

    def test_what_is_not_wifi_costs_next_to_nothing(self):
        # Bluetooth-like hops (1 MHz of FSK, 400 us each, 25 dB over a channel's noise), a
        # carrier that stays, and a microwave oven's kind of sweep: no frames of theirs, few
        # bursts, and the frames between them still received.
        r = Replay(self.tmp.name, 0.020, seed=9)
        rng = np.random.default_rng(3)
        n, fs = r.scene.n, r.fs
        t = np.arange(n) / fs
        level = 20.0 * np.sqrt(20e6 / fs) * 10 ** (25 / 20)
        x = level * np.exp(2j * np.pi * (2426.3e6 - LO) * t)                      # the carrier
        for hop in range(40):
            first = int((0.0010 + hop * 0.00045) * fs)
            m = int(0.0004 * fs)
            bits = np.repeat(rng.integers(0, 2, m // 160 + 1) * 2 - 1, 160)[:m]
            f = (2402e6 + int(rng.integers(0, 79)) * 1e6) - LO
            x[first:first + m] += level * np.exp(2j * np.pi * (f * np.arange(m) / fs + np.cumsum(bits) * 160e3 / fs))
        sweep = 2455e6 - LO + 8e6 * np.sin(2 * np.pi * 300 * t)
        x += level * np.exp(2j * np.pi * np.cumsum(sweep) / fs) * (np.sin(2 * np.pi * 120 * t) > 0)
        r.scene.x += x
        # (the hop that begins at 15.4 ms is at 2480 MHz and the one at 5.5 ms at 2406: neither
        # is on the channel of the frame sent meanwhile)
        beacon, data = w.beacon('among them', channel=6), w.data_frame(bytes(range(64)))
        r.add('beacon', 'ofdm', w.ofdm_ppdu(beacon, 6), 6, 0.01542, 22, [beacon], rate=6)
        r.add('data', 'dsss', w.dsss_ppdu(data, 2), 11, 0.00552, 18, [data], rate=2)
        _, stats, cap, _ = r.run(r.write())
        self.assertEqual(self.frames_of(cap), [(2437, beacon), (2462, data)])
        self.assertEqual([r for r in cap['records'] if not r['frame']], [], 'headers of no PPDU')
        self.assertLessEqual(stats['bursts'], 16)

    def test_a_busy_channel_frame_after_frame_each_once(self):
        # 11 Mbit/s frames a tenth of a millisecond apart, strong enough that their edges open
        # bursts of their own beside the channel now and then: every frame once, none twice.
        r = Replay(self.tmp.name, 0.020, seed=3)
        rng = np.random.default_rng(1)
        payload = bytes(rng.integers(0, 256, 300, dtype=np.uint8))
        frames, at = [], 0.002
        while at < 0.0185:
            frame = w.data_frame(payload, seq=len(frames))
            wave = w.dsss_ppdu(frame, 11)
            r.add(f'frame {len(frames)}', 'dsss', wave, 6, at, 20, [frame], cfo_hz=float(rng.integers(-40, 41)) * 1e3, rate=11)
            frames.append(frame)
            at += len(wave) / 11e6 + 100e-6
        _, stats, cap, _ = r.run(r.write())
        self.assertGreater(len(frames), 25)
        self.assertEqual(sorted(r['frame'] for r in cap['records']), sorted(frames))
        self.assertEqual({r['radiotap']['freq'] for r in cap['records']}, {2437})
        self.assertEqual(stats['frames'], len(frames))

    def test_a_mirror_image_is_not_a_frame(self):
        # The capture is not corrected for the radio's I and Q paths: everything has a copy
        # mirrored about the LO, here 28 dB down. A strong beacon at 1 Mbit/s on channel 1 is,
        # conjugated, a valid frame on channel 13: it must be received once.
        r = Replay(self.tmp.name, 0.012)
        near, far, other = w.beacon('next to it', channel=1), w.beacon('far', channel=13), w.data_frame(bytes(90))
        r.add('strong', 'dsss', w.dsss_ppdu(near, 1), 1, 0.0015, 45, [near], rate=1)
        r.add('strong ofdm', 'ofdm', w.ofdm_ppdu(other, 24), 11, 0.0040, 44, [other], rate=24)
        r.add('its own', 'dsss', w.dsss_ppdu(far, 1), 13, 0.0060, 20, [far], rate=1)
        r.add('on a mirrored channel, alone', 'ofdm', w.ofdm_ppdu(other, 12), 3, 0.0090, 18, [other], rate=12)
        _, stats, cap, _ = r.run(r.write(image_db=28))
        self.assertEqual(self.frames_of(cap), sorted([(2412, near), (2462, other), (2472, far), (2422, other)]))
        self.assertEqual(stats['images'], 2)
        self.assertLessEqual(stats['bursts'], 6, 'the four frames, and next to nothing of the noise')

    def test_other_rates_of_the_stream(self):
        data = w.data_frame(bytes(range(100)), seq=4)
        # (the detector takes its first 64 slices for the noise: 3.3 ms of them at 40 Msps)
        for fs, lo, channels in ((80e6, 2427e6, (1, 6)), (40e6, 2437e6, (6,))):
            with self.subTest(fs=fs):
                r = Replay(self.tmp.name, 0.008, fs=fs, lo=lo)
                for n, channel in enumerate(channels):
                    r.add(f'ch {channel}', 'ofdm', w.ofdm_ppdu(data, 48), channel, 0.004 + 0.001 * n, 28, [data], rate=48)
                    r.add(f'ch {channel} dsss', 'dsss', w.dsss_ppdu(data, 5.5), channel, 0.0052 + 0.0006 * n, 18, [data],
                          rate=5.5)
                _, stats, cap, _ = r.run(r.write())
                self.assertEqual(self.frames_of(cap), sorted((round(w.channel_hz(c) / 1e6), data) for c in channels * 2))
                for rec in cap['records']:
                    at = next(s['at'] for s in r.sent if round(w.channel_hz(s['channel']) / 1e6) == rec['radiotap']['freq']
                              and (s['kind'] == 'dsss') == bool(rec['radiotap']['channel_flags'] & pcap.CHANNEL_CCK))
                    self.assertAlmostEqual(rec['t_ns'], at * 1e9, delta=1000)


@NEEDS
class ServedTest(unittest.TestCase):
    """The same capture to every connection (server.c)."""

    def test_two_connections_get_the_file(self):
        with tempfile.TemporaryDirectory() as tmp:
            r = Replay(tmp, 0.006)
            data = w.data_frame(bytes(range(256)) * 4, seq=5)
            for n in range(6):
                r.add(f'frame {n}', 'ofdm', w.ofdm_ppdu(w.fcs(data[:-4 - n]), 54), (1, 6, 11)[n % 3],
                      0.002 + 0.0006 * n, 28, [], rate=54)
            path = r.write()
            with socket.socket() as probe:
                probe.bind(('127.0.0.1', 0))
                port = probe.getsockname()[1]
            out = Path(tmp) / 'written.pcapng'
            daemon = subprocess.Popen([build.sniffd(), '--replay', str(path), '--write', str(out), '--listen', '127.0.0.1',
                                       '--port', str(port), '--serve-clients', '2', '--workers', '1', '--lo', repr(LO),
                                       '--frames', 'all'],
                                      stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=build.ENV)
            got = [b'', b'']

            def client(k):
                for _ in range(200):
                    try:
                        s = socket.create_connection(('127.0.0.1', port), timeout=10)
                        break
                    except OSError:
                        threading.Event().wait(0.05)
                else:
                    return
                with s:
                    if k:
                        s.sendall(b'what a client says is not read as anything')
                    while chunk := s.recv(65536):
                        got[k] += chunk

            threads = [threading.Thread(target=client, args=(k,)) for k in (0, 1)]
            for t in threads:
                t.start()
            stdout, stderr = daemon.communicate(timeout=120)
            for t in threads:
                t.join(30)
            self.assertEqual(daemon.returncode, 0, stderr[-2000:])
            written = out.read_bytes()
            self.assertEqual(json.loads(stdout.splitlines()[-1])['frames'], 6)
            self.assertEqual(len(pcap.read(written)['records']), 6)
            self.assertEqual(got[0], written)
            self.assertEqual(got[1], written)


if __name__ == '__main__':
    unittest.main()
