# SPDX-License-Identifier: MIT
"""What a stream is made of on the host: the band configurations and the EEPROM file (radio.py),
the pump's command line and the producer's result page (stream.py, against probe_page.h)."""
import struct
import unittest
from fractions import Fraction

import host_fake
from host_fake import ROOT
from w1700k import radio, stream, wm
from w1700k.config import ExportConfig, ExportPath
from w1700k.radio import BandConfig


class Bands(unittest.TestCase):
    def test_band_config(self):
        cfg = BandConfig(2, 6_105_000_000, 320_000_000).validate()
        self.assertEqual((cfg.rate_code, cfg.lo_hz, cfg.rf_band), (3, 6_105_000_000, '6g'))
        self.assertEqual(BandConfig(0, 2_442_000_000.0, 80_000_000).validate().lo_hz, 2_442_000_000)
        self.assertEqual(BandConfig(0, 2_441_000_123, 320_000_000).validate().rate_code, 3)
        self.assertEqual(BandConfig(1, 4_650_000_000, 40_000_000).validate().as_dict(),
                         {'lo_hz': 4_650_000_000, 'sample_rate': 40_000_000, 'capture_rate': 40_000_000})
        half = BandConfig(2, 6_105_000_000, 320_000_000, 640_000_000).validate()      # 640/2
        self.assertEqual((half.rate_code, half.sample_rate, half.capture_rate), (4, 320_000_000, 640_000_000))
        # outside TUNE's reach (radio.LO_RANGE); the span a unit locks is the controller's (lo_lock)
        for bad in (BandConfig(2, 6_105_000_000, 640_000_000), BandConfig(1, 5_250_000_000, 20_000_000),
                    BandConfig(1, 5_250_000_000, 320_000_000, 640_000_000),    # 640/2: band 2 only
                    BandConfig(0, 2_442_000_000, 320_000_000, 640_000_000),
                    BandConfig(2, 6_105_000_000, 160_000_000, 640_000_000),
                    BandConfig(0, 2_069_999_999, 40_000_000), BandConfig(0, 2_750_000_001, 40_000_000),
                    BandConfig(1, 4_639_999_999, 40_000_000), BandConfig(2, 8_000_000_001, 40_000_000),
                    BandConfig(3, 5_250_000_000, 40_000_000)):
            with self.assertRaises(ValueError):
                bad.validate()

    def test_lo_grid(self):
        """The LO each synthesizer realises (rfctl.c divider): 2 FRAC LSBs a step, ties to even."""
        self.assertEqual([round(radio.lo_step(b, hz), 4) for b, hz in ((0, 2.4e9), (1, 5.0e9), (1, 6.0e9))],
                         [2.9802, 11.9209, 14.3051])
        for band, hz in ((0, 2_442_000_001), (0, 2_080_000_000), (1, 5_250_000_006), (2, 7_409_999_999),
                         (1, 5_925_999_999), (1, 5_926_000_000)):
            lo = radio.actual_lo(band, hz)
            self.assertLessEqual(abs(lo - hz), radio.lo_step(band, hz) / 2 + 1, (band, hz, lo))
        self.assertEqual(radio.actual_lo(0, 2_450_000_000), 2_450_000_000)   # N = 98 exactly
        self.assertEqual(radio.actual_lo(0, 2_442_000_000), 2_441_999_999)   # N = 97.68: the nearest grid point

    def test_the_lo_of_a_w1701ks_mt7975(self):
        """Band 0 on a W1701K's MT7975 (rfctl.c mt7975_tune): N.F = LO / 30 MHz in Q20, rounded half
        up, and the LO those words give rounded to the nearest Hz, ties to even, as Python's round
        rounds the exact quotient; steps of 28.6 Hz. Without `mt7975` band 0 is the MT7976."""
        def reference(hz):
            q = (hz * 2 ** 20 + 15_000_000) // 30_000_000
            return q, round(Fraction(q * 30_000_000, 2 ** 20)), round(q * 30_000_000 / 2 ** 20)
        for hz in (2_400_000_000, 2_412_000_000, 2_437_000_000, 2_441_000_123, 2_442_000_000, 2_462_000_000,
                   2_484_000_000, 2_499_999_999, 2_500_000_000) + tuple(range(2_400_000_000, 2_500_000_001, 7_777_777)):
            q, exact, by_float = reference(hz)
            self.assertEqual(radio.actual_lo(0, hz, mt7975=True), exact, hz)
            self.assertEqual(exact, by_float, hz)
            self.assertLessEqual(abs(exact - hz), 30_000_000 / 2 ** 21 + 1, hz)
        self.assertEqual(reference(2_437_000_000)[0], 0x513BBBC, "the INT word's N.F the firmware test holds TUNE to")
        self.assertEqual([radio.actual_lo(0, hz, mt7975=True) for hz in (2_437_000_000, 2_442_000_000, 2_500_000_000)],
                         [2_437_000_008, 2_441_999_989, 2_499_999_990])
        # the LO falls half-way between two Hz: to the even one, up and down
        self.assertEqual(Fraction(reference(2_439_960_924)[0] * 30_000_000, 2 ** 20), Fraction(4_879_921_875, 2))
        self.assertEqual(radio.actual_lo(0, 2_439_960_924, mt7975=True), 2_439_960_938)
        self.assertEqual(Fraction(reference(2_440_195_299)[0] * 30_000_000, 2 ** 20), Fraction(4_880_390_625, 2))
        self.assertEqual(radio.actual_lo(0, 2_440_195_299, mt7975=True), 2_440_195_312)
        self.assertAlmostEqual(radio.lo_step(0, 2.45e9, mt7975=True), 28.6102, places=4)
        self.assertEqual(radio.actual_lo(0, 2_442_000_000), 2_441_999_999, 'band 0 is the MT7976 unless told')
        self.assertEqual(radio.actual_lo(1, 5_530_000_007, mt7975=True), radio.actual_lo(1, 5_530_000_007),
                         'bands 1 and 2 are not the MT7975')

    def test_the_mt7975_tunes_2150_to_2850_mhz(self):
        self.assertEqual(radio.lo_range(0, mt7975=True), (2_150_000_000, 2_850_000_000))
        self.assertEqual([radio.lo_range(b) for b in (0, 1, 2)], [radio.LO_RANGE[b] for b in (0, 1, 2)])
        self.assertEqual(radio.lo_range(1, mt7975=True), radio.LO_RANGE[1])
        for hz in (2_150_000_000, 2_442_000_000, 2_850_000_000):
            self.assertEqual(BandConfig(0, hz, 40_000_000).validate(mt7975=True).lo_hz, hz)
        for hz in (2_149_999_999, 2_850_000_001, 2_100_000_000, 2_900_000_000):
            with self.assertRaisesRegex(ValueError, 'band 0 tunes 2.15-2.85 GHz on its MT7975'):
                BandConfig(0, hz, 40_000_000).validate(mt7975=True)
        BandConfig(0, 2_100_000_000, 40_000_000).validate()                 # the MT7976 tunes it
        with self.assertRaisesRegex(ValueError, '640/2 is band 2 only'):
            BandConfig(0, 2_442_000_000, 320_000_000, 640_000_000).validate(mt7975=True)
        self.assertEqual(BandConfig(0, 2_442_000_000, 320_000_000).validate(mt7975=True).rate_code, 3)
        self.assertEqual(BandConfig(2, 6_105_000_000, 320_000_000).validate(mt7975=True).lo_hz, 6_105_000_000)

    def test_defaults_and_codes(self):
        self.assertEqual({b: (c.lo_hz, c.sample_rate) for b, c in radio.DEFAULT_BANDS.items()},
                         {0: (2_442_000_000, 320_000_000), 1: (5_250_000_000, 320_000_000),
                          2: (6_105_000_000, 320_000_000)})
        # radio_cmd.h SETUP / RATE bandwidth classes 20 / 40 / 80 / 160 MHz
        self.assertEqual(radio.RATE_CODE, {(40_000_000, 40_000_000): 0, (80_000_000, 80_000_000): 1,
                                           (160_000_000, 160_000_000): 2, (320_000_000, 320_000_000): 3,
                                           (320_000_000, 640_000_000): 4})

    def test_eeprom_file(self):
        data = bytes(range(256)) * 30 + b'\xff' * (16384 - 7680)
        self.assertEqual(radio.eeprom_image(data), data[:7680])
        self.assertEqual(radio.eeprom_image(data[:7680]), data[:7680])
        with self.assertRaises(radio.RadioError):
            radio.eeprom_image(bytes(7680) + b'\x01' + bytes(16384 - 7681))
        with self.assertRaises(radio.RadioError):
            radio.eeprom_image(bytes(100))


class Pump(unittest.TestCase):
    def test_command_line(self):
        argv = stream.stream_argv('/usr/sbin/mt7996-stream', ExportConfig(), '02:00:00:00:00:02')
        text = ' '.join(argv)
        self.assertEqual(argv[:2], ['/usr/sbin/mt7996-stream', '/dev/w1700k-sdr'])
        self.assertIn('--stop 0x0090f008 0x504f5453', text)
        self.assertIn('--go 0x0090f008 0x474f474f', text)
        self.assertIn('--export eth1 10.77.0.1 10.77.0.10 02:00:00:00:00:02 7700 --ports 8', text)
        self.assertIn('--idle-ms 300', text)
        self.assertIn('--drain-ms 3000', text)
        self.assertIn('--export-cpu 2 --cpu 3', text)
        self.assertNotIn('--pulse', argv, 'our WM runs the producer: no IRQ5 pulse')

    def test_command_line_of_the_senders(self):
        """A reduced packing, or small datagrams, leave through the pump's own senders."""
        argv = stream.stream_argv('/usr/sbin/mt7996-stream', ExportConfig(), '02:00:00:00:00:02', '7')
        text = ' '.join(argv)
        self.assertIn('--send 10.77.0.1 10.77.0.10 7700 --ports 8 --senders 2 --format 7 --cpu 3', text)
        self.assertNotIn('--export', text)
        self.assertIn('--go 0x0090f008 0x474f474f', text)
        argv = stream.stream_argv('/usr/sbin/mt7996-stream', ExportConfig(piece=1456), '02:00:00:00:00:02', 'full')
        self.assertIn('--send 10.77.0.1 10.77.0.10 7700 --ports 8 --senders 2 --piece 1456 --cpu 3', ' '.join(argv))
        # with the port's MTU known, a datagram carries as many whole slices as fit
        argv = stream.stream_argv('/usr/sbin/mt7996-stream', ExportConfig(), '02:00:00:00:00:02', '14', 9216)
        self.assertIn('--format 14 --datagram 9188 --cpu 3', ' '.join(argv))

    def test_command_line_of_a_split_stream(self):
        """split and split16: the driver's export (the radio's chunks) and the senders (the raw ones,
        at 14 or 16 bits) both, the radio's own schedule by its code."""
        for packing, fmt, code in (('split', '14', 3), ('split16', '16', 4)):
            text = ' '.join(stream.stream_argv('/usr/sbin/mt7996-stream', ExportConfig(), '02:00:00:00:00:02', packing, 9216))
            self.assertIn('--export eth1 10.77.0.1 10.77.0.10 02:00:00:00:00:02 7700 --ports 8 --drain-ms 3000 '
                          '--send 10.77.0.1 10.77.0.10 7700 --ports 8 --senders 2 '
                          f'--format {fmt} --split --datagram 9188 --cpu 3', text)
            self.assertNotIn('--export-cpu', text)
            self.assertEqual(stream.firmware_packing(packing), packing)
            self.assertEqual(wm.RADIO_PACKING[packing], code)
            self.assertTrue(stream.uses_sender(packing) and stream.uses_export(packing))

    def test_command_line_by_two_ports(self):
        """With a second path the driver's export goes by both ports (--link where a path's far end
        takes less than its port), and the senders by both addresses in turn."""
        second = ExportPath('eth2', '10.77.1.1', '10.77.1.10', '02:00:00:00:00:03', 2500)
        one = stream.stream_argv('/usr/sbin/mt7996-stream', ExportConfig(), '02:00:00:00:00:02')
        two = stream.stream_argv('/usr/sbin/mt7996-stream', ExportConfig(), '02:00:00:00:00:02', second=second)
        self.assertIn('--export eth1 10.77.0.1 10.77.0.10 02:00:00:00:00:02 7700 '
                      '--export eth2 10.77.1.1 10.77.1.10 02:00:00:00:00:03 7700 --link 2500 '
                      '--ports 8 --drain-ms 3000 --export-cpu 2 --cpu 3', ' '.join(two))
        self.assertEqual([a for a in two if a not in one], ['eth2', '10.77.1.1', '10.77.1.10', '02:00:00:00:00:03',
                                                            '--link', '2500'])
        capped = stream.stream_argv('/usr/sbin/mt7996-stream', ExportConfig(link_mbps=200_000), '02:00:00:00:00:02',
                                    second=second)
        self.assertIn('02:00:00:00:00:02 7700 --link 100000 --export eth2', ' '.join(capped), 'the most the tool takes')
        text = ' '.join(stream.stream_argv('/usr/sbin/mt7996-stream', ExportConfig(), '02:00:00:00:00:02', '16', 9216,
                                           second))
        self.assertIn('--send 10.77.0.1 10.77.0.10 7700 --send 10.77.1.1 10.77.1.10 7700 --ports 8 --senders 2 '
                      '--format 16 --datagram 9188 --cpu 3', text)
        self.assertNotIn('--export', text)
        text = ' '.join(stream.stream_argv('/usr/sbin/mt7996-stream', ExportConfig(), '02:00:00:00:00:02', 'split',
                                           9216, second))
        self.assertIn('--export eth2 10.77.1.1 10.77.1.10 02:00:00:00:00:03 7700 --link 2500 --ports 8 --drain-ms 3000 '
                      '--send 10.77.0.1 10.77.0.10 7700 --send 10.77.1.1 10.77.1.10 7700 --ports 8', text)
        self.assertEqual((stream.uses_export('raw'), stream.uses_export('split'), stream.uses_export('14'),
                          stream.uses_export('raw', 1456)), (True, True, False, False))

    def test_datagram_rate(self):
        self.assertAlmostEqual(stream.datagram_rate('raw', 80_000_000, 1456), 234375)
        self.assertAlmostEqual(stream.datagram_rate('14', 160_000_000, 1456), 234375)
        self.assertAlmostEqual(stream.datagram_rate('half', 320_000_000, 1456), 859375)


class Link(unittest.TestCase):
    def test_wire_rate(self):
        """One datagram per chunk: 8192 or 7168 bytes and 82 of headers, preamble and gap."""
        self.assertAlmostEqual(stream.wire_rate('raw', 320_000_000) / 1e9, 10.3425, places=4)
        self.assertAlmostEqual(stream.wire_rate('half', 320_000_000) / 1e9, 9.7025, places=4)
        self.assertAlmostEqual(stream.wire_rate('full', 160_000_000) / 1e9, 4.53125, places=4)
        self.assertEqual(stream.WIRE_OVERHEAD, 16 + 8 + 20 + 14 + 4 + 8 + 12)

    def test_split_rates(self):
        """A split stream in its two parts: five chunks of eight are the radio's, which the driver
        exports, three the unit's senders'; together they are the stream on the wire."""
        export, senders = stream.split_rates(320_000_000)
        self.assertAlmostEqual(export / 1e9, 2.8672, places=4)
        self.assertAlmostEqual(senders / 1e9, 1.7184, places=4)
        self.assertAlmostEqual(export + senders, stream.wire_rate('split', 320_000_000))
        # split16: eleven chunks of sixteen are the radio's, five the senders'
        export, senders = stream.split_rates(320_000_000, 'split16')
        self.assertAlmostEqual(export / 1e9, 156_250 * 22 / 32 * (4100 + 82) * 8 / 1e9, places=9)
        self.assertAlmostEqual(senders / 1e9, 156_250 * 10 / 32 * (4096 + 82) * 8 / 1e9, places=9)
        self.assertAlmostEqual(export + senders, stream.wire_rate('split16', 320_000_000))

    def test_wire_rate_reduced_and_in_pieces(self):
        """A reduced chunk is 2048 samples at its bits per pair; each piece pays the 82 bytes again."""
        for packing, bits in stream.REDUCED.items():
            self.assertEqual(stream.REDUCED_CHUNK[packing], 2048 * bits // 8)
        self.assertAlmostEqual(stream.wire_rate('14', 320_000_000) / 1e9, 4.5825, places=4)
        self.assertAlmostEqual(stream.wire_rate('7', 320_000_000) / 1e9, 2.3425, places=4)
        self.assertAlmostEqual(stream.wire_rate('8', 80_000_000) / 1e9, 0.665625, places=5)
        self.assertAlmostEqual(stream.wire_rate('14', 320_000_000, 1456) / 1e9, 4.7875, places=4)   # 3 pieces
        self.assertAlmostEqual(stream.wire_rate('raw', 40_000_000, 1456) / 1e9, 1.356875, places=5)  # 6 pieces
        # split: 10 chunks of 16 from the radio (3588 bytes), 6 from the senders (3584), a datagram each
        self.assertAlmostEqual(stream.wire_rate('split', 320_000_000) / 1e9, 4.585625, places=5)
        # split16: 22 of 32 from the radio (4100 bytes), 10 from the senders (4096): more than 5 Gbit/s
        self.assertAlmostEqual(stream.wire_rate('split16', 320_000_000) / 1e9,
                               156_250 * (22 / 32 * (4100 + 82) + 10 / 32 * (4096 + 82)) * 8 / 1e9, places=9)
        self.assertAlmostEqual(stream.wire_rate('split16', 320_000_000) / 1e9, 5.226, places=3)
        self.assertEqual(stream.SPLITS, {'split': ('14', 3588), 'split16': ('16', 4100)})

    def test_mtu_needed(self):
        self.assertEqual(stream.mtu_needed('raw'), 8236)
        self.assertEqual(stream.mtu_needed('full'), 8236, 'the driver checks for a whole raw slice')
        self.assertEqual(stream.mtu_needed('14'), 3584 + 44)
        self.assertEqual(stream.mtu_needed('7'), 1792 + 44)
        self.assertEqual(stream.mtu_needed('raw', 1456), 1500)
        self.assertEqual(stream.mtu_needed('8', 4000), 2048 + 44)
        self.assertEqual(stream.mtu_needed('split'), 8236, 'the driver\'s export runs too')
        self.assertEqual(stream.mtu_needed('split16'), 8236)

    def test_largest_packet_and_the_receiving_mtu(self):
        self.assertEqual(stream.largest_packet('raw', None, 9216), 8236)
        self.assertEqual(stream.largest_packet('full', None, 9216), 8236)
        self.assertEqual(stream.largest_packet('split', None, 9216), 8236)
        self.assertEqual(stream.largest_packet('split16', None, 9216), 28 + 2 * 4112,
                         'the senders\' two slices to a datagram, larger than the export\'s')
        self.assertEqual(stream.largest_packet('split16'), 8236, "the unit port's MTU not known: the export's")
        self.assertEqual(stream.largest_packet('14', None, 9216), 28 + 2 * 3600, 'two slices to a datagram')
        self.assertEqual(stream.largest_packet('7', None, 9216), 28 + 5 * 1808)
        self.assertEqual(stream.largest_packet('7', None, 1900), 28 + 1808, 'never less than one')
        self.assertEqual(stream.largest_packet('14'), 3628, "the unit port's MTU not known: a slice")
        self.assertEqual(stream.largest_packet('raw', 1456, 9216), 1500)
        self.assertEqual(stream.largest_packet('8', 1456, 9216), 1500)
        stream.check_host_mtu('enx0', 9000, '10.77.0.10', 'raw', None, 9216)
        stream.check_host_mtu('enx0', 1500, '10.77.0.10', 'raw', 1456, 9216)
        with self.assertRaisesRegex(stream.StreamError, 'enx0 has an MTU of 1500.*8236 bytes.*init/host/link up enx0'):
            stream.check_host_mtu('enx0', 1500, '10.77.0.10', 'raw', None, 9216)
        with self.assertRaisesRegex(stream.StreamError, '9068 bytes'):
            stream.check_host_mtu('enx0', 9000, '10.77.0.10', '7', None, 9216)

    def test_interface_speed(self):
        unit = host_fake.FakeUnit()
        s = stream.Stream(unit)
        self.assertEqual(s.check_interface('eth1'), (10000, 9216))
        unit.device.link_mbps = 5000
        self.assertEqual(s.check_interface('eth1'), (5000, 9216))
        unit.device.link_mbps = None
        self.assertEqual(s.check_interface('eth1'), (None, 9216))
        with self.assertRaisesRegex(stream.StreamError, 'MTU is 1500; packing 14 needs at least 3628'):
            s.check_mtu('eth1', 1500, '14')
        s.check_mtu('eth1', 1500, '14', 1456)
        with self.assertRaises(stream.StreamError):
            s.check_interface('eth9')


class ResultPage(unittest.TestCase):
    def page(self, status, wa_status=0):
        values = [0] * (len(stream.RES32) + 2 * len(stream.RES64))
        values[0], values[stream.RES32.index('wa_status')] = status, wa_status
        values[len(stream.RES32)] = 500                                   # chunks
        values[len(stream.RES32) + 2] = 720_000_000                       # cycles
        return struct.pack('<2I', stream.DONE_MAGIC, status) + bytes(8) + struct.pack(f'<{len(values)}I', *values)

    def test_parse(self):
        result = stream.parse_result(self.page(7), {'at': 'stream'})
        self.assertEqual((result.status, result.chunks, result.seconds, result.ok, result.text), (7, 500, 1.0, True,
                                                                                              'stopped'))
        self.assertEqual(result.reader, {'at': 'stream'})
        overrun = stream.parse_result(self.page(3))
        self.assertEqual((overrun.overrun, overrun.ok, overrun.text), (True, False, 'overrun'))
        self.assertEqual(stream.parse_result(bytes(len(self.page(7)))).text, 'not reached')
        self.assertEqual(stream.parse_result(b'').text, 'no result page')
        self.assertTrue(stream.wa_exited(self.page(7, 0x101)))
        self.assertFalse(stream.wa_exited(self.page(7, 0x001)))

    def test_layout_mirrors_probe_page(self):
        h = host_fake.header_defines(ROOT / 'include' / 'hw' / 'hw_bits.h',
                                     ROOT / 'include' / 'hw' / 'mt7996' / 'probe_page.h')
        self.assertEqual((stream.DONE_AT, stream.DONE_MAGIC, stream.GO_ADDR, stream.GO_MAGIC, stream.STOP_MAGIC),
                         (h['MT7996_PROBE_WM_DONE'], h['MT7996_PROBE_DONE_MAGIC'], h['MT7996_PROBE_WM_GO'],
                          h['MT7996_PROBE_GO_MAGIC'], h['MT7996_PROBE_STOP_MAGIC']))
        res = h['MT7996_PROBE_WM_RES'] - stream.DONE_AT
        for i, name in enumerate(stream.RES32):
            self.assertEqual(4 * i, h[f'MT7996_PROBE_RES_{name.upper()}'], name)
        for i, name in enumerate(stream.RES64):
            self.assertEqual(4 * len(stream.RES32) + 8 * i, h[f'MT7996_PROBE_RES_{name.upper()}'], name)
        self.assertEqual(4 * stream.RESULT_WORDS, res + h['MT7996_PROBE_RES_SIZE'])
        codes = {h[n]: n for n in h if n.startswith('MT7996_PROBE_RES_ST_')}
        self.assertEqual(sorted(stream.STATUS), [-1] + sorted(set(codes) - {1}), '1 (the full duration): not ours')
        self.assertEqual(stream.STATUS[7], 'stopped')
        self.assertEqual(stream.MIN_MTU, 8192 + 44)                       # a slice and its headers

    def test_the_export_by_two_ports_mirrors_the_driver(self):
        """What the controller plans two paths by is what the driver gives each (the uapi header)."""
        h = host_fake.header_defines(ROOT / 'include' / 'uapi' / 'w1700k_sdr.h')
        self.assertEqual(stream.CAP_EXPORT_PLAN, h['W1700K_SDR_CAP_EXPORT_PLAN'])
        self.assertEqual(round(stream.EXPORT_LINK * 100), h['W1700K_SDR_EXPORT_LINK_PERCENT'])
        self.assertEqual(stream.LINK_MBPS_MAX, h['W1700K_SDR_EXPORT_LINK_MAX'])
        paths = host_fake.header_defines(ROOT / 'kernel' / 'w1700k_sdr' / 'export-paths.h')
        self.assertEqual(stream.WIRE_OVERHEAD - 16, paths['SDR_PATHS_WIRE'],
                         "the driver's choice of path counts a datagram's wire bytes as the host does")


if __name__ == '__main__':
    unittest.main()
