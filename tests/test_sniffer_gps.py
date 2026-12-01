# SPDX-License-Identifier: MIT
"""Where and when (sniffer/src/gps.c, and what the daemon does with it). The unit's GPS receiver
says where the unit is and what time it is, in NMEA 0183 sentences, and the sniffer serves every
frame with the last fix that had come when the frame was on the air and keeps its times, and the
unit's clock, to the receiver's.

Here a stand-in receiver says what a receiver says. The reader of its sentences is run alone
(sniffer/tests/gps_check.c); the port is a pseudo-terminal, which a second reader must find
taken; the daemon reads it as it would on a unit, with the radio left out (--gps-only) and with
a clock of its own in place of this machine's (sniffer/tests/fake_clock.c), which no test may
set; and recordings of the band are replayed with what the receiver said while they were made,
the captures read back by sniffer_pcap.py and by Wireshark's tshark."""
import calendar
import functools
import json
import math
import os
import re
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

import sniffer_build as build
import sniffer_pcap as pcap

try:
    import termios
except ImportError:         # not a system with terminals of this kind: the tests of the port are not run
    termios = None
try:
    import numpy as np
    import test_sniffer_wideband as wide
    import wifi_ref as w
except ImportError:
    np = None

ROOT = Path(__file__).resolve().parents[1]
PORT_LINK = ROOT / 'kernel/w1700k_sdr/port_link.c'
LINUX = sys.platform.startswith('linux') and build.have_compiler()
NEEDS = unittest.skipUnless(LINUX, 'needs Linux and a C compiler')
NEEDS_NUMPY = unittest.skipUnless(LINUX and np is not None, 'needs Linux, NumPy and a C compiler')
DAY = calendar.timegm((2026, 11, 22, 0, 0, 0)) * 10 ** 9        # the stand-in receiver's date, 221126
NOON = 12 * 3600.0


def sentence(body):
    return '$%s*%02X\r\n' % (body, functools.reduce(lambda a, b: a ^ b, body.encode(), 0))


def clock(t):
    """Seconds of the day as a sentence has them: hhmmss.sss."""
    ms = round(t * 1000)
    return '%02d%02d%02d.%03d' % (ms // 3600000, ms // 60000 % 60, ms // 1000 % 60, ms % 1000)


def utc_ns(t, day=DAY):
    return day + round(t * 1000) * 10 ** 6


def epoch_ns(text):
    """tshark's seconds since 1970, which has more digits than a float holds."""
    seconds, _, fraction = text.partition('.')
    return int(seconds) * 10 ** 9 + int(fraction.ljust(9, '0')[:9])


def angle(degrees, digits):
    """(ddmm.mmmmm, is it south or west, the degrees those digits say): an angle as a sentence has
    it, to a hundred-thousandth of a minute, which is more than most receivers send."""
    whole = int(abs(degrees))
    minutes = f'{(abs(degrees) - whole) * 60:08.5f}'
    return f'{whole:0{digits}d}{minutes}', degrees < 0, math.copysign(whole + float(minutes) / 60, degrees)


def moment(t, lat=47.6520575, lon=-122.3366998, alt=56.7, date='221126', valid='A', quality=1, sats=12, hdop=0.9,
           mode=3, errors=(1.5, 2.0, 3.5), order=('GGA', 'GSA', 'GST', 'RMC')):
    """What a receiver says of one instant, in `order`; and the fix that is. An altitude or errors
    of None are left out, as a receiver without them leaves them out."""
    la, south, lat = angle(lat, 2)
    lo, west, lon = angle(lon, 3)
    where = f'{la},{"S" if south else "N"},{lo},{"W" if west else "E"}'
    said = {
        'GGA': sentence(f'GNGGA,{clock(t)},{where},{quality},{sats:02d},{hdop},'
                        + (f'{alt},M,-17.2,M,,' if alt is not None else ',,,,,')),
        'GSA': sentence(f'GNGSA,A,{mode},01,02,03,04,05,06,07,08,,,,,1.5,{hdop},1.2,1'),
        'RMC': sentence(f'GNRMC,{clock(t)},{valid},{where},0.00,0.00,{date},,,A,V'),
        'GST': sentence('GNGST,%s,1.2,2.0,1.5,45.0,%s,%s,%s' % ((clock(t),) + tuple(errors))) if errors else '',
    }
    fix = {'lat': lat, 'lon': lon, 'alt': alt, 'time_ns': utc_ns(t), 'satellites': sats,
           'eph': math.hypot(errors[0], errors[1]) if errors else None, 'epv': errors[2] if errors else None}
    return ''.join(said[kind] for kind in order), fix


@NEEDS
class ReaderTest(unittest.TestCase):
    """Sentences in, fixes out."""

    def read(self, text, chunk=None):
        cmd = [build.gps_check()] + ([str(chunk)] if chunk else [])
        out = subprocess.run(cmd, input=text.encode('latin-1'), capture_output=True, env=build.ENV, timeout=120)
        self.assertEqual(out.returncode, 0, out.stderr.decode()[-3000:])
        *fixes, stats = [json.loads(line) for line in out.stdout.decode().splitlines()]
        return fixes, stats

    def same(self, got, fix, dims=3):
        self.assertEqual(got['dims'], dims)
        self.assertAlmostEqual(got['lat'], fix['lat'], delta=2e-9)
        self.assertAlmostEqual(got['lon'], fix['lon'], delta=2e-9)
        self.assertAlmostEqual(got['alt_m'], fix['alt'] if dims == 3 else 0.0, delta=1e-4)
        self.assertEqual(got['utc_ns'], fix['time_ns'])

    def test_a_fix_is_what_the_sentences_say_of_one_moment(self):
        text, fix = moment(NOON + 0.25)
        (got,), stats = self.read(text)
        self.same(got, fix)
        # 47 degrees and 39.12345 minutes, to the ninth decimal of a degree: in single precision
        # (the library's own conversion to degrees) the sixth would already be in doubt.
        self.assertAlmostEqual(got['lat'], 47 + 39.12345 / 60, delta=2e-9)
        self.assertAlmostEqual(got['lon'], -(122 + 20.20199 / 60), delta=2e-9)
        self.assertEqual((got['satellites'], got['differential'], got['hdop']), (12, 0, 0.9))
        self.assertAlmostEqual(got['eph_m'], 2.5, delta=1e-3)      # 1.5 m north-south and 2.0 m east-west
        self.assertAlmostEqual(got['epv_m'], 3.5, delta=1e-3)
        self.assertEqual(stats, {'sentences': 4, 'bad': 0, 'fixes': 1, 'searching': 0})

    def test_in_whatever_order_the_receiver_sends_them(self):
        # Given out when the second of RMC and GGA has come, whichever that is, and once.
        import itertools
        for order in itertools.permutations(('GGA', 'GSA', 'RMC')):
            with self.subTest(order=order):
                first, fix1 = moment(NOON, order=order, errors=None)
                second, fix2 = moment(NOON + 1, lat=47.66, order=order, errors=None)
                fixes, stats = self.read(first + second)
                self.assertEqual(len(fixes), 2)
                self.same(fixes[0], fix1)
                self.same(fixes[1], fix2)
                self.assertEqual((fixes[0]['eph_m'], fixes[0]['epv_m']), (-1, -1), 'no error figures were sent')
        # ... and not before: one of the two alone is not yet a fix
        fixes, _ = self.read(moment(NOON, order=('GGA', 'GSA'))[0])
        self.assertEqual(fixes, [])

    def test_in_whatever_pieces_they_arrive(self):
        text = ''.join(moment(NOON + k, lat=47.65 + k / 1000)[0] for k in range(5))
        whole = self.read(text)
        self.assertEqual(len(whole[0]), 5)
        for chunk in (1, 7, 64):
            self.assertEqual(self.read(text, chunk), whole, f'{chunk} bytes at a time')

    def test_what_is_not_a_sentence_is_counted_and_passed_over(self):
        good, fix = moment(NOON)
        gga, gsa, gst, rmc = good.splitlines(keepends=True)
        wrong = rmc.replace('*', '*0')[:-4] + '\r\n'                # its checksum is another's
        text = ('7,1.2,M,,*4F\r\n'                                  # the end of a sentence begun before we listened
                + gga + 'not a sentence\r\n' + '$GNRMC,no,checksum\r\n' + wrong
                + '\x00\xff\x00\r\n' + '$' + 'A' * 400 + '\r\n'     # noise, and a line no sentence is as long as
                + gsa + gst + 'junk' + rmc)                         # a sentence begins at its $, wherever that is
        (got,), stats = self.read(text)
        self.same(got, fix)
        self.assertEqual(stats, {'sentences': 4, 'bad': 6, 'fixes': 1, 'searching': 0})
        self.assertEqual(self.read(text, 3), ([got], stats))
        # A maker's own sentences are sentences, whatever they are called, and say nothing here:
        # the unit's receiver sends some every second, and they are not what `bad` counts.
        own = ''.join(sentence(body) for body in ('PAIR001,000,0', 'PAIREPE,2.5,3.1', 'PQ,1', 'GNEPE,2.5,3.1',
                                                  'GNZDA,120000.000,22,11,2026,,', 'GNVTG,0.00,T,,M,0.00,N,0.00,K,A',
                                                  'GNGLL,4739.12345,N,12220.20199,W,120000.000,A,A'))
        (got,), stats = self.read(gga + own + rmc)
        self.same(got, fix)
        self.assertEqual(stats, {'sentences': 9, 'bad': 0, 'fixes': 1, 'searching': 0})

    def test_whatever_is_said_to_it(self):
        # Six thousand sentences, each damaged in a field, cut short, drawn out or with octets
        # changed, and most with their checksum made right again, so that they are taken for
        # sentences and reach the code that reads their fields. The reader is built with the
        # sanitizers: it must read them all and end as it always does.
        import random
        rng = random.Random(1700)
        good = [line[1:].split('*')[0] for k in range(4)
                for line in moment(NOON + k, lat=-33.9 + k, lon=151.2, order=('GGA', 'GSA', 'RMC', 'GST'))[0].splitlines()]
        odd = ['', '-', '.', '-.5', 'x', '9' * 40, '0' * 20 + '.5', '99999999999', '1e9', 'N', '25', '61', '999999.999',
               '320013', '000000', '\x7f', '4739.12345678901', '-0', '+1', ',,']
        lines = []
        for _ in range(6000):
            body, how = rng.choice(good), rng.randrange(5)
            if how == 0:
                fields = body.split(',')
                fields[rng.randrange(len(fields))] = rng.choice(odd)
                body = ','.join(fields)
            elif how == 1:
                body = ','.join(body.split(',')[:rng.randrange(1, 9)])
            elif how == 2:
                octets = bytearray(body.encode('latin-1'))
                for _ in range(rng.randrange(1, 4)):
                    octets[rng.randrange(len(octets))] = rng.randrange(1, 256)
                body = octets.decode('latin-1')
            elif how == 3:
                body += ',' * rng.randrange(1, 40)
            else:
                body = ','.join([body] * rng.randrange(2, 5))
            check = functools.reduce(lambda a, b: a ^ b, body.encode('latin-1'), 0) if rng.random() < 0.85 else 0
            lines.append('$%s*%02X\r\n' % (body, check))
        fixes, stats = self.read(''.join(lines))
        self.assertGreater(stats['sentences'], 4000)
        self.assertGreater(stats['bad'], 100)
        for fix in fixes:               # and whatever it made of them is somewhere on Earth
            self.assertTrue(-90 <= fix['lat'] <= 90 and -180 <= fix['lon'] <= 180 and fix['dims'] in (2, 3), fix)
            self.assertTrue(fix['utc_ns'] == 0 or fix['utc_ns'] >= calendar.timegm((2024, 1, 1, 0, 0, 0)) * 10 ** 9)

    def test_no_fix_is_no_fix(self):
        for how in ({'valid': 'V'}, {'quality': 0}, {'quality': 6}, {'quality': 7}, {'quality': 8}, {'mode': 1},
                    {'lat': 91.5}, {'lon': 180.5}):
            with self.subTest(how=how):
                fixes, stats = self.read(moment(NOON, **how)[0] + moment(NOON + 1, **how)[0])
                self.assertEqual(fixes, [])
                self.assertEqual((stats['fixes'], stats['searching'], stats['bad']), (0, 1, 0))
        # a receiver that has not the time of day yet has nothing
        text = sentence('GNRMC,,V,,,,,,,,,,N,V') + sentence('GNGGA,,,,,,0,00,,,,,,,')
        self.assertEqual(self.read(text), ([], {'sentences': 2, 'bad': 0, 'fixes': 0, 'searching': 1}))
        # ... and one that finds its fix again is heard again
        fixes, stats = self.read(moment(NOON, valid='V')[0] + moment(NOON + 1)[0])
        self.assertEqual((len(fixes), stats['searching']), (1, 0))

    def test_two_dimensions_and_three(self):
        (got,), _ = self.read(moment(NOON, mode=2)[0])
        self.same(got, moment(NOON)[1], dims=2)             # GSA says two: the altitude is not one
        (got,), _ = self.read(moment(NOON, order=('GGA', 'RMC'))[0])
        self.assertEqual(got['dims'], 3)                    # nothing says: an altitude makes three
        (got,), _ = self.read(moment(NOON, alt=None, order=('GGA', 'RMC'))[0])
        self.assertEqual(got['dims'], 2)
        (got,), _ = self.read(moment(NOON, alt=None)[0])    # three said, and no altitude given: two
        self.assertEqual(got['dims'], 2)
        # one GSA a constellation: the most any of them says
        text, fix = moment(NOON, order=('GGA', 'GSA', 'RMC'))
        gga, gsa, rmc = text.splitlines(keepends=True)
        others = sentence('GAGSA,A,2,,,,,,,,,,,,,1.5,0.9,1.2,3') + sentence('GBGSA,A,1,,,,,,,,,,,,,1.5,0.9,1.2,4')
        (got,), _ = self.read(gga + others + gsa + rmc)
        self.assertEqual(got['dims'], 3)
        # ... in whatever order, and with each constellation's satellites in view after it
        seen = sentence('GPGSV,1,1,01,03,03,111,30')
        galileo, beidou = others.splitlines(keepends=True)
        for order in ((gsa, galileo, beidou), (beidou, gsa, galileo), (galileo, beidou, gsa)):
            (got,), _ = self.read(gga + ''.join(one + seen for one in order) + rmc)
            self.assertEqual(got['dims'], 3)
        self.assertEqual(self.read(gga + beidou + seen + beidou + rmc)[0], [], 'none of them has a fix')
        # a GSA that says neither none, two nor three says nothing
        (got,), _ = self.read(gga + sentence('GNGSA,A,61,01,02,03,,,,,,,,,,1.5,0.9,1.2,1') + rmc)
        self.assertEqual(got['dims'], 3)

    def test_the_time_needs_a_date_and_a_date_of_now(self):
        (got,), _ = self.read(moment(NOON, date='')[0])
        self.assertEqual((got['utc_ns'], got['dims']), (0, 3), 'where, without when')
        # 2007: a receiver whose week number has gone round. 2024 is the earliest believed.
        for date, said in (('080407', 0), ('311223', 0), ('010124', calendar.timegm((2024, 1, 1, 12, 0, 0)) * 10 ** 9),
                           ('321126', 0), ('001126', 0), ('221326', 0), ('220026', 0),      # no such day or month
                           ('290228', calendar.timegm((2028, 2, 29, 12, 0, 0)) * 10 ** 9)):
            (got,), _ = self.read(moment(NOON, date=date)[0])
            self.assertEqual(got['utc_ns'], said, date)

    def test_a_receiver_that_sends_only_one_of_the_two(self):
        # RMC alone: where and when, in two dimensions. Its first fix waits for the GGA that
        # never comes, until the next moment begins; from then on each is given out as it comes.
        said = [moment(NOON + k, lat=47.65 + k / 1000, order=('RMC',)) for k in range(3)]
        self.assertEqual(self.read(said[0][0])[0], [])
        fixes, _ = self.read(said[0][0] + said[1][0])
        self.assertEqual(len(fixes), 2)
        fixes, stats = self.read(''.join(text for text, _ in said))
        self.assertEqual(len(fixes), 3)
        for got, (_, fix) in zip(fixes, said):
            self.same(got, fix, dims=2)
            self.assertEqual(got['satellites'], 0)
        # GGA alone: where, without a date
        fixes, _ = self.read(''.join(moment(NOON + k, order=('GGA',))[0] for k in range(3)))
        self.assertEqual([(f['utc_ns'], f['dims'], f['satellites']) for f in fixes], [(0, 3, 12)] * 3)
        # one sentence lost of a receiver that sends both: that moment's fix late, none lost
        whole = [moment(NOON + k, lat=47.65 + k / 1000, order=('GGA', 'RMC')) for k in range(4)]
        text = whole[0][0] + whole[1][0].splitlines(keepends=True)[1] + whole[2][0] + whole[3][0]
        fixes, _ = self.read(text)
        self.assertEqual([round(f['lat'], 3) for f in fixes], [47.65, 47.651, 47.652, 47.653])

    def test_south_and_west_and_the_other_side_of_the_world(self):
        for lat, lon in ((-33.8567844, 151.2152967), (-54.8019121, -68.3029511), (64.1466, -21.9426), (0.0000017, 0.0000017),
                         (-0.0000017, -179.9999983), (89.9999983, 179.9999983)):
            with self.subTest(lat=lat, lon=lon):
                text, fix = moment(NOON, lat=lat, lon=lon)
                (got,), _ = self.read(text)
                self.same(got, fix)
                self.assertAlmostEqual(got['lat'], lat, delta=1e-7)
                self.assertAlmostEqual(got['lon'], lon, delta=1e-7)

    def test_a_sixth_decimal_of_a_minute(self):
        # The library holds a number as a 32-bit integer and a scale: ten digits, if they are
        # less than 2147483648. A receiver that sends a millionth of a minute has it read where
        # that fits and dropped (not rounded) where it does not: under two centimetres.
        for said, lat in (('1234.567891', 12 + 34.567891 / 60), ('4739.123456', 47 + 39.12345 / 60),
                          ('8959.999999', 89 + 59.99999 / 60)):
            text = (sentence(f'GNGGA,120000.000,{said},N,12220.201994,W,1,12,0.9,56.7,M,-17.2,M,,')
                    + sentence(f'GNRMC,120000.000,A,{said},N,12220.201994,W,0.00,0.00,221126,,,A,V'))
            (got,), _ = self.read(text)
            self.assertAlmostEqual(got['lat'], lat, delta=2e-9, msg=said)
            self.assertAlmostEqual(got['lon'], -(122 + 20.20199 / 60), delta=2e-9)

    def test_midnight(self):
        before, fix1 = moment(86399.0, order=('GGA', 'GSA', 'RMC', 'GST'))
        after, fix2 = moment(0.0, date='231126', errors=None)
        fixes, _ = self.read(before + after)
        self.assertEqual([f['utc_ns'] for f in fixes], [utc_ns(86399.0), utc_ns(86400.0)])
        self.assertAlmostEqual(fixes[1]['eph_m'], 2.5, delta=1e-3)  # the second before, across midnight

    def test_the_error_figures_are_of_the_moment_or_the_one_before(self):
        # This receiver sends GST after RMC: a fix is given the figures of the second before.
        order = ('GGA', 'GSA', 'RMC', 'GST')
        text = (moment(NOON, errors=(3.0, 4.0, 6.0), order=order)[0] + moment(NOON + 1, errors=(0.3, 0.4, 0.6), order=order)[0]
                + moment(NOON + 2, errors=None)[0] + moment(NOON + 5, errors=None)[0])
        fixes, _ = self.read(text)
        self.assertEqual([round(f['eph_m'], 3) for f in fixes], [-1, 5.0, 0.5, -1])
        self.assertEqual([round(f['epv_m'], 3) for f in fixes], [-1, 6.0, 0.6, -1])

    def test_a_corrected_fix_is_said_to_be_one(self):
        for quality, differential in ((1, 0), (2, 1), (3, 0), (4, 1), (5, 1)):
            (got,), _ = self.read(moment(NOON, quality=quality)[0])
            self.assertEqual(got['differential'], differential, quality)

    def test_a_clock_is_set_when_two_fixes_in_a_row_say_so(self):
        def decide(*off_ms):
            out = subprocess.run([build.gps_check(), '--clock', *(str(ms * 10 ** 6) for ms in off_ms)],
                                 capture_output=True, text=True, env=build.ENV)
            return [int(word) for word in out.stdout.split()]
        self.assertEqual(decide(100, -250, 0, 250), [0, 0, 0, 0], 'within a quarter of a second: left alone')
        self.assertEqual(decide(5000, 5010), [0, 1], 'the second fix that says the same')
        self.assertEqual(decide(-3000, -3100), [0, 1])
        self.assertEqual(decide(0, 900, 0, 0), [0, 0, 0, 0], 'one sentence held up on its way moves nothing')
        self.assertEqual(decide(5000, 6000, 7000, 7100), [0, 0, 0, 1], 'fixes that do not agree with each other')
        self.assertEqual(decide(5000, 5000, 0, 0, 5000, 5000), [0, 1, 0, 0, 0, 1], 'and again, when it is off again')
        self.assertEqual(decide(5000, 0, 5000), [0, 0, 0])
        day = 86400 * 1000
        self.assertEqual(decide(20000 * day, 20000 * day + 1), [0, 1], 'a clock that begins in 1970')


def port_link(directory):
    """The unit's link program, which hands a port to a host: the other reader a port can have."""
    program = Path(directory) / 'w1700k-port-link'
    result = subprocess.run([*build.CC, '-std=c11', '-O2', '-Wall', '-Wextra', '-Werror', str(PORT_LINK), '-o', str(program)],
                            capture_output=True, text=True)
    if result.returncode:
        raise AssertionError('port_link.c does not compile:\n' + result.stderr)
    return str(program)


@NEEDS
class PortTest(unittest.TestCase):
    """The receiver's port: opened at its speed, and one reader's at a time."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-gps-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.master, self.slave = os.openpty()
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, self.slave)
        self.port = os.ttyname(self.slave)
        self.held = []

    def tearDown(self):
        for process in self.held:
            if process.poll() is None:
                process.kill()
            process.wait()
            for stream in (process.stdin, process.stdout, process.stderr):
                if not stream.closed:
                    stream.close()

    def hold(self, port=None, baud=921600):
        """A reader that has opened the port (gps_open) and holds it until let go; or what it said."""
        process = subprocess.Popen([build.gps_check(), '--open', port or self.port, str(baud)], stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=build.ENV)
        self.held.append(process)
        said = process.stdout.readline().strip()
        if said != 'open':
            process.wait(timeout=20)
        return process, said

    def let_go(self, process):
        process.stdin.close()
        self.assertEqual(process.wait(timeout=20), 0)

    def test_it_is_opened_at_the_receivers_speed_and_raw(self):
        for baud, speed in ((921600, termios.B921600), (115200, termios.B115200), (460800, termios.B460800)):
            process, said = self.hold(baud=baud)
            self.assertEqual(said, 'open')
            attrs = termios.tcgetattr(self.slave)
            self.assertEqual((attrs[4], attrs[5]), (speed, speed), baud)
            self.assertFalse(attrs[3] & (termios.ICANON | termios.ECHO | termios.ISIG), 'raw: bytes as they come')
            self.assertFalse(attrs[0] & (termios.IXON | termios.IXOFF | termios.ICRNL))
            self.assertFalse(attrs[2] & (termios.CRTSCTS | termios.PARENB | termios.CSTOPB), '8N1, no flow control')
            self.assertEqual(attrs[2] & termios.CSIZE, termios.CS8)
            self.let_go(process)

    def test_a_port_has_one_reader(self):
        link = port_link(self.tmp)
        first, said = self.hold()
        self.assertEqual(said, 'open')
        # a second reader of ours, and the link that hands the port to a host, are both told
        _, said = self.hold()
        self.assertEqual(said, 'Device or resource busy')
        refused = subprocess.run([link, '--port', self.port, '--baud', '921600'], stdin=subprocess.DEVNULL,
                                 capture_output=True, text=True, timeout=20)
        self.assertEqual(refused.returncode, 1)
        self.assertEqual(refused.stdout, '')
        self.assertIn(f'{self.port} is being read by another program on the unit, and a port has one reader',
                      refused.stderr)
        self.assertIn('SNIFFER_GPS=0', refused.stderr)
        self.assertEqual(len(refused.stderr.splitlines()), 1, 'one line: the host shows the last')
        # ... and the port is theirs once the first has let go
        self.let_go(first)
        second, said = self.hold()
        self.assertEqual(said, 'open')
        self.let_go(second)
        # the other way round: while the link has the port, we do not
        linked = subprocess.Popen([link, '--port', self.port, '--baud', '921600'], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.addCleanup(linked.kill)
        deadline = time.monotonic() + 20        # the link is up when a byte comes through it
        while True:
            os.write(self.master, b'x')
            if select.select([linked.stdout], [], [], 0.2)[0]:
                break
            self.assertLess(time.monotonic(), deadline, 'the link did not come up')
        _, said = self.hold()
        self.assertEqual(said, 'Device or resource busy')
        linked.stdin.close()
        self.assertEqual(linked.wait(timeout=20), 0)
        linked.stdout.close()
        linked.stderr.close()
        third, said = self.hold()
        self.assertEqual(said, 'open')
        self.let_go(third)

    def test_what_is_not_a_port(self):
        (self.tmp / 'file').write_text(moment(NOON)[0])
        os.mkfifo(self.tmp / 'pipe')
        for port, baud, why in ((self.tmp / 'file', 921600, 'Inappropriate ioctl for device'),
                                (self.tmp / 'nothing', 921600, 'No such file or directory'),
                                (self.port, 9600, 'Invalid argument'), (self.port, 0, 'Invalid argument')):
            _, said = self.hold(str(port), baud)
            self.assertEqual(said, why, port)
        # a pipe is one: what a test, or a receiver somewhere else, writes into
        process, said = self.hold(str(self.tmp / 'pipe'))
        self.assertEqual(said, 'open')
        self.let_go(process)


def without_the_clock():
    """A prefix under which a command cannot set this machine's clock whoever runs it: the
    capability is dropped where it can be. (The daemon these tests run has no call that sets the
    clock at all; this is for the day somebody changes that.)"""
    drop = ['setpriv', '--bounding-set=-sys_time', '--inh-caps=-sys_time']
    if shutil.which('setpriv') and subprocess.run([*drop, 'true'], capture_output=True).returncode == 0:
        return drop
    return []


@NEEDS
class LocatorTest(unittest.TestCase):
    """The daemon reading a receiver as it does on a unit, the radio left out (--gps-only)."""

    @classmethod
    def setUpClass(cls):
        cls.program = build.sniffd_own_clock()
        if not shutil.which('nm'):
            raise unittest.SkipTest('needs nm, to see that the program under test cannot set the clock')
        imports = subprocess.run(['nm', '-D', '--undefined-only', cls.program], capture_output=True, text=True).stdout
        # The clock the daemon sets here is its own (fake_clock.c): the real call is not in it.
        assert 'clock_settime' not in imports, 'the daemon under test could set the clock of this machine'
        cls.prefix = without_the_clock()

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-gps-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.master, self.slave = os.openpty()
        self.addCleanup(os.close, self.master)
        self.addCleanup(os.close, self.slave)
        self.port = os.ttyname(self.slave)
        self.log = self.tmp / 'clock'
        self.log.write_text('')
        self.process = None
        self.began = time.monotonic()
        self.ahead = 0.0

    def tearDown(self):
        if self.process and self.process.poll() is None:
            self.process.kill()
            self.process.wait()

    def daemon(self, *args, port=None, log=True, wait='reading the GPS receiver'):
        env = dict(build.ENV)
        if log:
            env['W1700K_FAKE_CLOCK_LOG'] = str(self.log)
        self.out, self.err = (self.tmp / 'out').open('w+'), (self.tmp / 'err').open('w+')
        self.addCleanup(self.out.close)
        self.addCleanup(self.err.close)
        self.process = subprocess.Popen([*self.prefix, self.program, '--gps-only', '--gps', port or self.port, *args],
                                        stdout=self.out, stderr=self.err, env=env)
        if wait:
            self.until(lambda: wait in self.said())

    def said(self):
        return (self.tmp / 'err').read_text()

    def status(self):
        lines = (self.tmp / 'out').read_text().splitlines()
        return json.loads(lines[-1]) if lines else {}

    def until(self, condition, seconds=30):
        deadline = time.monotonic() + seconds
        while not condition():
            if time.monotonic() > deadline or self.process.poll() is not None:
                raise AssertionError(f'waited {seconds} s\n{(self.tmp / "out").read_text()[-1500:]}\n{self.said()[-1500:]}')
            time.sleep(0.02)

    def now(self):
        """The stand-in receiver's time of day: it runs with this machine's, from noon."""
        return NOON + self.ahead + round(time.monotonic() - self.began, 3)

    def say(self, t=None, to=None, **how):
        """One moment, said now and (unless told another) with the time it is now."""
        t = self.now() if t is None else t
        os.write(self.master if to is None else to, moment(t, **how)[0].encode())
        return t

    def sets(self):
        return [int(line) for line in self.log.read_text().split()]

    def say_until(self, done, most=40):
        """A moment every 150 ms, each with the time it is then, until done(); their times."""
        times = []
        while not done():
            self.assertLess(len(times), most, self.said()[-1500:])
            times.append(self.say())
            time.sleep(0.15)
        return times

    def set_by(self, value, times):
        """Was the clock set to the time of one of these fixes (and the moment it took to get
        here), and not of the first? The second, unless this machine held the daemon up for a
        quarter of a second just then: the fixes then do not agree, and it is a later one."""
        return any(utc_ns(t) <= value < utc_ns(t) + 50 * 10 ** 6 for t in times[1:])

    def stop(self):
        self.process.send_signal(signal.SIGTERM)
        self.assertEqual(self.process.wait(timeout=20), 0, self.said())

    def test_the_clock_is_set_when_two_fixes_say_so_and_then_kept(self):
        self.daemon('--set-clock')
        times = self.say_until(lambda: self.sets())
        self.assertGreaterEqual(len(times), 2, 'one fix alone sets nothing')
        for _ in range(3):
            times.append(self.say())
            time.sleep(0.15)
        self.until(lambda: self.status().get('fixes') == len(times))
        # by the second fix, to the second fix's time, and once: the clock is the receiver's now
        (first,) = self.sets()
        self.assertTrue(self.set_by(first, times), (first, [utc_ns(t) for t in times]))
        set_at = r'the clock was set by the GPS receiver: 2026-11-22 12:00:0\d UTC \(it was [0-9.]+ s (ahead|behind)\)'
        self.assertEqual(len(re.findall(set_at, self.said())), 1)
        status = self.status()
        self.assertEqual((status['receiver'], status['set_clock'], status['clock_sets'], status['clock_error']),
                         ('fix', True, 1, ''))
        self.assertEqual((status['dimensions'], status['satellites'], status['differential']), (3, 12, False))
        # one fix that is a second out is not believed, and the clock stays
        self.say(self.now() + 1.0)
        time.sleep(0.15)
        for _ in range(3):
            self.say()
            time.sleep(0.15)
        self.until(lambda: self.status().get('fixes') == len(times) + 4)
        self.assertEqual(len(self.sets()), 1)
        # the receiver finds its time was three seconds out (it has heard the leap seconds):
        # the second fix that says so sets the clock again
        self.ahead = 3.0
        times = self.say_until(lambda: len(self.sets()) == 2)
        self.assertTrue(self.set_by(self.sets()[1], times))
        self.until(lambda: self.status().get('clock_sets') == 2)
        self.stop()

    def test_unasked_it_leaves_the_clock_alone(self):
        self.daemon()
        for _ in range(4):
            self.say()
            time.sleep(0.15)
        self.until(lambda: self.status().get('fixes') == 4)
        status = self.status()
        self.assertEqual((status['receiver'], status['set_clock'], status['clock_sets']), ('fix', False, 0))
        self.assertEqual(self.sets(), [])
        self.assertNotIn('clock', self.said())
        self.stop()

    def test_a_clock_that_may_not_be_set_is_said_once(self):
        self.daemon('--set-clock', log=False)           # the stand-in clock refuses, as a kernel refuses a user
        for _ in range(7):
            self.say()
            time.sleep(0.15)
        self.until(lambda: self.status().get('fixes') == 7 and self.status().get('clock_error'))
        self.assertEqual(self.said().count('the clock cannot be set by the GPS receiver: Operation not permitted'), 1)
        status = self.status()
        self.assertEqual((status['clock_error'], status['clock_sets'], status['receiver']), ('Operation not permitted', 0, 'fix'))
        self.stop()

    def test_what_piled_up_is_not_the_time_now(self):
        # The daemon is stopped (as a debugger stops it) while the receiver goes on talking, and
        # let run again: what it then reads at once is seconds old. Five fixes a fifth of a
        # second apart agree with each other about the time, and are not believed.
        self.daemon('--set-clock')
        self.process.send_signal(signal.SIGSTOP)
        for k in range(5):
            self.say(self.now() + 0.2 * k)
        time.sleep(0.7)
        self.process.send_signal(signal.SIGCONT)
        self.until(lambda: self.status().get('fixes') == 5)
        self.assertEqual(self.sets(), [])
        # what is said from now on is
        self.ahead = 5.0
        times = self.say_until(lambda: self.sets())
        (only,) = self.sets()
        self.assertTrue(self.set_by(only, times))
        self.stop()

    def test_what_was_said_before_it_listened_is_not_heard(self):
        for _ in range(3):
            self.say()
        self.daemon('--set-clock')
        time.sleep(0.3)
        self.say()
        self.until(lambda: self.status().get('fixes') == 1)
        self.assertEqual((self.status()['sentences'], self.sets()), (4, []))
        self.stop()

    def test_what_it_says_of_the_receiver_and_never_where_the_unit_is(self):
        pipe = self.tmp / 'port'
        self.daemon(port=str(pipe), wait='No such file or directory; trying every 2 s')
        self.until(lambda: self.status().get('receiver') == 'absent')
        self.assertEqual((self.status()['why'], self.status()['fix_age_s']), ('No such file or directory', -1.0))
        os.mkfifo(pipe)
        self.until(lambda: 'reading the GPS receiver on' in self.said())
        self.until(lambda: self.status().get('receiver') == 'silent')
        writer = os.open(pipe, os.O_WRONLY)
        self.addCleanup(lambda: os.close(writer) if writer is not None else None)
        self.say(to=writer, valid='V', quality=0, mode=1)
        self.until(lambda: self.status().get('receiver') == 'searching')
        self.assertEqual((self.status()['satellites'], self.status()['dimensions'], self.status()['fixes']), (0, 0, 0))
        self.say(to=writer, quality=2, sats=17)
        self.until(lambda: self.status().get('receiver') == 'fix')
        status = self.status()
        self.assertEqual((status['satellites'], status['dimensions'], status['differential'], status['bad']),
                         (17, 3, True, 0))
        os.write(writer, b'what is this\r\n')
        # a fix is one for two and a half seconds; a receiver that then still talks is searching
        began = time.monotonic()
        while time.monotonic() - began < 4.5:
            self.say(to=writer, valid='V', quality=0, mode=1)
            time.sleep(0.5)
        self.until(lambda: self.status().get('receiver') == 'searching')
        self.assertEqual(self.status()['bad'], 1)
        os.close(writer)
        writer = None
        self.until(lambda: self.status().get('why') == 'the port closed')
        self.assertEqual(self.status()['receiver'], 'absent')
        self.stop()
        # Where the unit is, is in none of it: not in what the daemon printed, nor in what it said.
        everything = (self.tmp / 'out').read_text() + self.said()
        for digits in ('47.65', '4739', '122.33', '12220', '56.7'):
            self.assertNotIn(digits, everything)
        self.assertEqual(set(status), {'receiver', 'why', 'dimensions', 'differential', 'satellites',
                                       'sats_in_view', 'sats_with_snr', 'max_snr_db',
                                       'fix_age_s', 'sentences', 'bad', 'fixes', 'set_clock', 'clock_sets', 'clock_error'})

    def test_gsv_sats_in_view_and_snr_while_searching(self):
        # Multi-constellation NMEA 4.11 GSV (including trailing signal IDs like AG3352 sends):
        # sats_in_view, sats_with_snr, and max_snr_db are live even while receiver == "searching".
        path = self.tmp / 'status_gsv.json'
        self.daemon('--status', str(path))
        gsv_epoch = (
            sentence('GNGGA,015725.098,,,,,0,00,,,M,,M,,')
            + sentence('GNRMC,015725.098,V,,,,,,,291126,,,N,V')
            + '$GPGSV,1,1,01,24,,,27,1*66\r\n'
            + '$GLGSV,1,1,01,83,,,33,1*72\r\n'
            + '$GAGSV,1,1,00,7*73\r\n'
            + '$GBGSV,1,1,00,1*76\r\n'
        )
        os.write(self.master, gsv_epoch.encode('ascii'))
        self.until(lambda: self.status().get('sats_in_view') == 2)
        st = self.status()
        self.assertEqual(st['receiver'], 'searching')
        self.assertEqual((st['satellites'], st['sats_in_view'], st['sats_with_snr'], st['max_snr_db']),
                         (0, 2, 2, 33))
        # Multipart GSV (2 messages, 5 GPS sats, 3 with SNR up to 41 dB-Hz) + GL drops to 0:
        gsv_multi = (
            sentence('GPGSV,2,1,05,03,40,111,35,04,15,270,,06,60,010,41,13,06,292,00,1')
            + sentence('GPGSV,2,2,05,24,25,311,29,1')
            + sentence('GLGSV,1,1,00,1')
        )
        os.write(self.master, gsv_multi.encode('ascii'))
        self.until(lambda: self.status().get('sats_in_view') == 5)
        st2 = self.status()
        self.assertEqual((st2['sats_in_view'], st2['sats_with_snr'], st2['max_snr_db']), (5, 3, 41))
        self.stop()

    def test_the_status_file_says_the_same_and_is_whole(self):
        # What `w1700k-sniffer status` prints on a unit is this file: the receiver's part beside
        # the stream's, one object, and no position in it.
        path = self.tmp / 'status.json'
        self.daemon('--status', str(path), '--header', 'radiotap', '--frames', 'all')
        self.say(quality=2, sats=9)
        self.until(lambda: path.exists() and json.loads(path.read_text())['gps']['receiver'] == 'fix')
        status = json.loads(path.read_text())
        self.assertEqual((status['state'], status['error'], status['header'], status['wanted']),
                         ('receiver only', '', 'radiotap', 'all'))
        self.assertEqual((status['located'], status['stream_clock_sets'], status['frames']), (0, 0, 0))
        self.assertEqual(len(status['noise_dbfs']), 14)
        # what a frame's level in dBm would be by (test_sniffer_levels.py): the noise, taken as -95 dBm,
        # at the first of the ladder's gains
        self.assertEqual((status['levels'], status['noise_dbm'], status['gain_less_db']), ('estimated', -95.0, 0.0))
        self.assertNotIn('cal_db', status)
        self.assertEqual(status['gps'], dict(self.status(), fix_age_s=status['gps']['fix_age_s']))
        self.assertEqual((status['gps']['satellites'], status['gps']['differential']), (9, True))
        self.stop()
        for digits in ('47.65', '4739', '122.33', '12220', '56.7'):
            self.assertNotIn(digits, path.read_text())

    def test_the_status_file_says_what_levels_are_by(self):
        path = self.tmp / 'status.json'
        for args, said in ((('--cal', '-52', '--gain', '3,9'), ('measured', -52.0, -95.0, 0.0)),
                           (('--cal', '-52', '--noise-dbm', 'none'), ('measured', -52.0, None, 0.0)),
                           (('--noise-dbm', '-91.5', '--gain', 'agc'), ('estimated', None, -91.5, None)),
                           (('--noise-dbm', 'none'), ('none', None, None, 0.0))):
            self.daemon('--status', str(path), *args)
            self.until(path.exists)
            status = json.loads(path.read_text())
            self.assertEqual((status['levels'], status.get('cal_db'), status.get('noise_dbm'), status['gain_less_db']),
                             said, args)
            self.stop()
            path.unlink()

    def test_a_port_another_program_has_is_waited_for(self):
        holder = subprocess.Popen([build.gps_check(), '--open', self.port, '921600'], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, text=True, env=build.ENV)
        self.addCleanup(holder.kill)
        self.assertEqual(holder.stdout.readline().strip(), 'open')
        self.daemon(wait='another program has it; trying every 2 s')
        self.until(lambda: self.status().get('receiver') == 'busy')
        holder.stdin.close()
        holder.wait(timeout=20)
        holder.stdout.close()
        self.until(lambda: 'reading the GPS receiver on' in self.said())
        self.say()
        self.until(lambda: self.status().get('receiver') == 'fix')
        self.stop()

    def test_the_receiver_alone_takes_a_port_and_no_recording(self):
        for args in (['--gps-only'], ['--gps-only', '--gps', self.port, '--replay', 'x'],
                     ['--gps-only', '--gps', self.port, '--gps-baud', '9600']):
            result = subprocess.run([self.program, *args], capture_output=True, text=True, env=build.ENV, timeout=60)
            self.assertEqual(result.returncode, 2, args)
            self.assertIn('usage: w1700k-sniffd', result.stderr)


@NEEDS_NUMPY
class LocatedTest(unittest.TestCase):
    """Forty milliseconds of the band, and what the receiver said while they were recorded: a
    fix every ten of them (a receiver's second, made short), each a little further on."""

    FIXES = 4
    EVERY = 0.010

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        r = cls.replay = wide.Replay(cls.tmp.name, 0.040)
        b1, b6, b11 = (w.beacon(ssid, channel=ch) for ssid, ch in (('one', 1), ('six-six', 6), ('eleven', 11)))
        data = w.data_frame(bytes(range(200)))
        mpdus = [w.qos_data_frame(bytes([7 * i]) * (100 + 30 * i), seq=i) for i in range(3)]
        broken = data[:-1] + bytes([data[-1] ^ 0xFF])
        r.add('beacon at 6 Mbit/s', 'ofdm', w.ofdm_ppdu(b6, 6), 6, 0.0015, 25, [b6], rate=6, mgmt=True)
        r.add('beacon at 1 Mbit/s', 'dsss', w.dsss_ppdu(b1, 1), 1, 0.0050, 18, [b1], rate=1, mgmt=True)
        # on the air when the second fix comes: it began under the first
        r.add('beacon across a fix', 'dsss', w.dsss_ppdu(b1, 1), 1, 0.0098, 18, [b1], rate=1, mgmt=True)
        r.add('beacon at 12 Mbit/s', 'ofdm', w.ofdm_ppdu(b11, 12), 11, 0.0125, 24, [b11], rate=12, mgmt=True)
        r.add('data at 54 Mbit/s', 'ofdm', w.ofdm_ppdu(data, 54), 6, 0.0160, 30, [data], rate=54)
        r.add('beacon at 24 Mbit/s', 'ofdm', w.ofdm_ppdu(b1, 24), 1, 0.0215, 22, [b1], rate=24, mgmt=True)
        r.add('HT MCS 7, short guard interval', 'ht', w.ht_ppdu(data, 7, sgi=True), 11, 0.0250, 32, [data], mcs=7, sgi=True)
        r.add('A-MPDU of three', 'ht', w.ht_ppdu(w.ampdu(mpdus), 4, aggregation=True), 3, 0.0270, 28, mpdus, mcs=4,
              sgi=False)
        r.add('11 Mbit/s, short preamble', 'dsss-short', w.dsss_ppdu(b11, 11, short=True), 11, 0.0320, 20, [b11],
              rate=11, mgmt=True)
        r.add('two streams: its header only', 'ht', wide.announce_mcs(data, 9), 9, 0.0350, 26, [], mcs=9, header_only=True)
        r.add('a broken check sequence', 'ofdm', w.ofdm_ppdu(broken, 12), 6, 0.0370, 24, [broken], rate=12, bad=True)
        cls.path = r.write()
        said = [moment(NOON + k * cls.EVERY, lat=47.65 + k / 10000, lon=-122.33 - k / 5000, alt=round(56.7 + k, 1),
                       errors=(1.5 + k, 2.0, 3.5 + k)) for k in range(cls.FIXES)]
        cls.fixes = [fix for _, fix in said]
        cls.nmea = Path(cls.tmp.name) / 'receiver.nmea'
        cls.nmea.write_text(''.join(text for text, _ in said), newline='')
        cls.t0 = utc_ns(NOON)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_it(self, *args, frames=None, header=None, nmea=None, check=True):
        """The recording replayed with what the receiver said. Unasked (frames and header None),
        as a unit runs it: management frames, behind PPI."""
        return self.replay.run(self.path, '--gps', str(nmea or self.nmea), *args, frames=frames, header=header,
                               check=check)

    def of(self, cap, s):
        """The records of what was sent as `s`."""
        ppi = cap['linktype'] == pcap.LINKTYPE_PPI
        freq = round(w.channel_hz(s['channel']) / 1e6)
        return [r for r in cap['records'] if (r['ppi']['common']['freq'] if ppi else r['radiotap']['freq']) == freq
                and abs(r['t_ns'] - (self.t0 + round(s['at'] * 1e9))) < 2000]

    def located(self, cap, sent, forms):
        """Every record is of something sent, at its time by the receiver's clock, and says the
        fix that was the last to have come when it began: in each of `forms` ('ppi': the header's
        GPS field, 'option': the pcapng option) and in no other."""
        records = list(cap['records'])
        for s in sent:
            got = self.of(cap, s)
            self.assertEqual(sorted(r['frame'] for r in got), sorted(s['frames'] or [b'']), s['name'])
            fix = self.fixes[int(s['at'] / self.EVERY)]
            for r in got:
                records.remove(r)
                said = {'ppi': r['ppi'].get('gps') if 'ppi' in r else None, 'option': r['option']}
                self.assertEqual({form for form, where in said.items() if where is not None}, set(forms), s['name'])
                for form in forms:
                    where = said[form]
                    errors = 1e-5 if form == 'ppi' else 1e-4        # an error estimate, to 10^-6 m and to 10^-4 m
                    self.assertAlmostEqual(where['lat'], fix['lat'], delta=0.6e-7, msg=s['name'])
                    self.assertAlmostEqual(where['lon'], fix['lon'], delta=0.6e-7, msg=s['name'])
                    self.assertAlmostEqual(where['alt'], fix['alt'], delta=0.6e-4, msg=s['name'])
                    self.assertEqual(where['time_ns'], fix['time_ns'], s['name'])
                    self.assertAlmostEqual(where['eph'], fix['eph'], delta=errors, msg=s['name'])
                    self.assertAlmostEqual(where['epv'], fix['epv'], delta=errors, msg=s['name'])
                    self.assertEqual(set(where) - {'flags'}, {'lat', 'lon', 'alt', 'time_ns', 'eph', 'epv'})
                self.assertEqual(r['where'], said['ppi'] if 'ppi' in forms else said['option'])
                self.assertAlmostEqual(r['t_ns'], self.t0 + s['at'] * 1e9, delta=1000 if s['kind'].startswith('dsss') else 60)
        self.assertEqual(records, [], 'records of nothing that was sent')

    def mgmt(self):
        return [s for s in self.replay.sent if s.get('mgmt')]

    def everything(self, bad=False, headers=True):
        return [s for s in self.replay.sent if (bad or not s.get('bad')) and (headers or not s.get('header_only'))]

    def test_every_frame_says_where_it_was_received(self):
        # As a unit runs it, nothing asked: management frames behind PPI, in pcapng. The fix is
        # said twice: in the header's GPS field, and as an option of the packet's block in
        # Kismet's form.
        _, stats, cap, _ = self.run_it()
        self.assertEqual((cap['format'], cap['linktype'], cap['tsresol']), ('pcapng', pcap.LINKTYPE_PPI, 9))
        self.located(cap, self.mgmt(), forms=('ppi', 'option'))
        self.assertEqual((len(cap['records']), stats['frames'], stats['located']), (6, 6, 6))
        # the beacon on the air when the second fix came is where the first says, by where it began
        across = self.of(cap, self.replay.sent[2])[0]
        self.assertAlmostEqual(across['where']['lat'], self.fixes[0]['lat'], delta=0.6e-7)
        self.assertAlmostEqual(across['option']['lat'], self.fixes[0]['lat'], delta=0.6e-7)
        for s in self.mgmt():
            (r,) = self.of(cap, s)
            common, where = r['ppi']['common'], r['where']
            dsss = s['kind'].startswith('dsss')
            self.assertEqual(common['rate'], 2 * s['rate'], s['name'])
            self.assertEqual(common['channel_flags'], pcap.CHANNEL_2GHZ | (pcap.CHANNEL_CCK if dsss else pcap.CHANNEL_OFDM))
            self.assertEqual(common['flags'], pcap.PPI_FCS, 'the frame ends with its check sequence, which is good')
            # the times are the capture's, which is the receiver's: microseconds since 1970, at the MPDU
            self.assertAlmostEqual(common['tsft'], (self.t0 + s['at'] * 1e9) / 1000 + wide.LEAD_US[s['kind']], delta=1)
            # its level: as far over -95 dBm, which the receiver's noise is taken to be, as it was sent over the noise
            self.assertEqual(common['dbm_antnoise'], -95, s['name'])
            self.assertAlmostEqual(common['dbm_antsignal'] + 95, s['snr_db'], delta=3.5, msg=s['name'])
            self.assertEqual(where['flags'], pcap.PPI_GPS_FIX)
            self.assertNotIn('ht', r['ppi'])
        self.assertEqual([(s['received'], s['dropped']) for s in cap['stats']], [(6, 0)])
        self.assertAlmostEqual(cap['stats'][0]['t_ns'], self.t0 + 0.040e9, delta=20000)
        # ... which is what asking for PPI and for management frames gives
        _, _, asked, _ = self.run_it(frames='mgmt', header='ppi')
        self.assertEqual(sorted(r['packet'] for r in asked['records']), sorted(r['packet'] for r in cap['records']))
        self.assertEqual(sorted(str(r['option']) for r in asked['records']), sorted(str(r['option']) for r in cap['records']))
        # ... and is the capture there is without a receiver, but for where and when
        _, plain, bare, _ = self.replay.run(self.path, frames=None, header=None)
        self.assertEqual(sorted(r['frame'] for r in bare['records']), sorted(r['frame'] for r in cap['records']))
        self.assertEqual([(r['where'], r['option']) for r in bare['records']], [(None, None)] * 6)
        self.assertEqual(plain['located'], 0)
        self.assertEqual(sorted(r['t_ns'] + self.t0 for r in bare['records']), sorted(r['t_ns'] for r in cap['records']))

    def test_behind_radiotap_it_is_the_option(self):
        # radiotap has no field for a place: asked for radiotap, the fix is the option alone.
        _, stats, cap, _ = self.run_it(header='radiotap')
        self.assertEqual((cap['format'], cap['linktype']), ('pcapng', pcap.LINKTYPE_IEEE802_11_RADIOTAP))
        self.located(cap, self.mgmt(), forms=('option',))
        self.assertEqual((len(cap['records']), stats['frames'], stats['located']), (6, 6, 6))
        for r in cap['records']:
            rt = r['radiotap']
            self.assertEqual(rt['timestamp']['ts'], r['t_ns'])
            self.assertTrue(0 < rt['tsft'] - r['t_ns'] // 1000 < 250, 'microseconds since 1970, at the MPDU')
        # the frames are the frames, whatever stands before them, and the option is the same octets
        _, _, ppi, _ = self.run_it()
        self.assertEqual(sorted((r['t_ns'], r['frame'], str(r['option'])) for r in cap['records']),
                         sorted((r['t_ns'], r['frame'], str(r['option'])) for r in ppi['records']))

    def test_every_frame_of_every_kind_behind_radiotap(self):
        _, stats, cap, _ = self.run_it('--bad-fcs', frames='all', header='radiotap')
        self.located(cap, self.everything(bad=True), forms=('option',))
        self.assertEqual((stats['frames'], stats['bad_fcs'], stats['headers_only']), (11, 1, 1))
        self.assertEqual(stats['located'], len(cap['records']))
        self.assertEqual(len(cap['records']), 13, 'eleven frames, the broken one, and the PPDU that was not read')

    def test_every_frame_of_every_kind(self):
        _, stats, cap, _ = self.run_it('--bad-fcs', '--cal', '-20', frames='all')
        # PPI has no record without a frame: the PPDU that was not read is counted and not served
        self.located(cap, self.everything(bad=True, headers=False), forms=('ppi', 'option'))
        self.assertEqual((stats['frames'], stats['bad_fcs'], stats['headers_only'], len(cap['records'])), (11, 1, 1, 12))
        self.assertEqual(stats['located'], 12)
        by_name = {s['name']: self.of(cap, s) for s in self.replay.sent}
        (fast,) = by_name['HT MCS 7, short guard interval']
        self.assertEqual((fast['ppi']['ht']['index'], fast['ppi']['ht']['sgi']), (7, True))
        self.assertEqual(fast['ppi']['common']['rate'], 144, '72.2 Mbit/s')
        # the MPDUs of an aggregate, each the frame it is and none marked as part of one
        self.assertEqual(len(by_name['A-MPDU of three']), 3)
        for r in by_name['A-MPDU of three']:
            self.assertEqual((r['ppi']['ht']['index'], r['ppi']['ht']['sgi'], r['ppi']['common']['rate']), (4, False, 78))
        (bad,) = by_name['a broken check sequence']
        self.assertEqual(bad['ppi']['common']['flags'], pcap.PPI_FCS | pcap.PPI_BAD_FCS)
        _, _, radiotap, _ = self.run_it('--bad-fcs', '--cal', '-20', frames='all', header='radiotap')
        levels = {(r['t_ns'], r['frame']): r['radiotap'] for r in radiotap['records'] if r['frame']}
        for r in cap['records']:
            common, rt = r['ppi']['common'], levels[(r['t_ns'], r['frame'])]
            self.assertEqual((common['dbm_antsignal'], common['dbm_antnoise']), (rt['dbm_antsignal'], rt['dbm_antnoise']))
            if 'ht' in r['ppi']:
                self.assertEqual((r['ppi']['ht']['dbm_antsignal'], r['ppi']['ht']['dbm_antnoise']),
                                 (rt['dbm_antsignal'], rt['dbm_antnoise']))

    def test_classic_pcap_has_a_place_for_it_only_in_ppi(self):
        _, stats, cap, _ = self.run_it('--format', 'pcap', header='radiotap')
        self.assertEqual((cap['format'], cap['linktype']), ('pcap', pcap.LINKTYPE_IEEE802_11_RADIOTAP))
        self.assertEqual([r['where'] for r in cap['records']], [None] * 6)
        self.assertEqual(stats['located'], 0)
        _, stats, cap, _ = self.run_it('--format', 'pcap')
        self.assertEqual(stats['located'], 6)
        self.assertEqual((cap['format'], cap['linktype']), ('pcap', pcap.LINKTYPE_PPI))
        self.located(cap, self.mgmt(), forms=('ppi',))

    def test_a_fix_is_good_for_two_and_a_half_seconds(self):
        # The receiver lost its fix ten seconds before the recording and has it again after 20 ms
        # of it (the file says the first fix first: it is when the recording begins).
        old = moment(NOON - 10.0, lat=10.0, lon=10.0)[0]
        again, fix = moment(NOON + 0.020, lat=48.0, lon=-123.0)
        text = moment(NOON)[0] + old + again
        nmea = Path(self.tmp.name) / 'lost.nmea'
        nmea.write_text(text, newline='')
        _, stats, cap, _ = self.run_it(nmea=nmea)
        self.assertEqual(len(cap['records']), 6)
        for r in cap['records']:
            if r['t_ns'] < self.t0 + 0.020e9:
                self.assertIsNone(r['where'])
            else:
                self.assertAlmostEqual(r['where']['lat'], fix['lat'], delta=0.6e-7)
        self.assertEqual(stats['located'], 2)
        # a fix that came 2.48 s before the recording says where for its first 20 ms; one that
        # came 2.6 s before it says nothing
        for age, located in ((2.48, 4), (2.6, 0)):
            nmea.write_text(moment(NOON)[0] + moment(NOON - age)[0], newline='')
            _, stats, cap, _ = self.run_it(nmea=nmea)
            self.assertEqual(stats['located'], located, age)
            self.assertEqual(sum(r['where'] is not None for r in cap['records']), located)

    def test_where_without_error_figures_or_altitude(self):
        nmea = Path(self.tmp.name) / 'plain.nmea'
        nmea.write_text(moment(NOON, alt=None, errors=None, order=('RMC',))[0] + moment(NOON + 1, order=('RMC',))[0],
                        newline='')
        for header in ('radiotap', 'ppi'):
            _, _, cap, _ = self.run_it(header=header, nmea=nmea)
            for r in cap['records']:
                self.assertEqual(set(r['where']) - {'flags'}, {'lat', 'lon', 'time_ns'}, header)
                self.assertEqual(set(r['option']), {'lat', 'lon', 'time_ns'}, header)

    def test_a_file_that_places_nothing_is_refused(self):
        nmea = Path(self.tmp.name) / 'undated.nmea'
        for text, why in ((moment(NOON, date='')[0], 'no fix with a date in it'), ('', 'no fix with a date in it'),
                          (moment(NOON, valid='V', quality=0)[0], 'no fix with a date in it')):
            nmea.write_text(text, newline='')
            result, _, _, _ = self.run_it(nmea=nmea, check=False)
            self.assertEqual(result.returncode, 1)
            self.assertIn(why, result.stderr)
        result, _, _, _ = self.run_it(nmea=Path(self.tmp.name) / 'nothing', check=False)
        self.assertEqual(result.returncode, 1)
        self.assertIn('No such file or directory', result.stderr)

    def test_one_worker_or_four_the_same_capture(self):
        captures = []
        for workers in ('1', '4'):
            _, _, cap, _ = self.run_it('--workers', workers, frames='all')
            captures.append(sorted((r['t_ns'], r['packet']) for r in cap['records']))
        self.assertEqual(captures[0], captures[1])

    @unittest.skipUnless(shutil.which('tshark'), 'needs tshark')
    def test_wireshark_reads_where_out_of_ppi(self):
        _, _, cap, out = self.run_it('--workers', '1', '--bad-fcs', frames='all')
        fields = ['frame.time_epoch', 'frame.len', 'ppi.length', 'ppi.80211-common.chan.freq', 'ppi.80211-common.rate',
                  'ppi.80211-common.tsft', 'ppi.80211-common.flags.fcs-invalid', 'ppi.80211n-mac-phy.mcs',
                  'ppi_gps.lat', 'ppi_gps.lon', 'ppi_gps.alt', 'ppi_gps.eph', 'ppi_gps.epv', 'ppi_gps.gpstime',
                  'ppi_gps.gpsflagss.gps', 'wlan.fc.type_subtype', '_ws.malformed']
        result = subprocess.run(['tshark', '-r', str(out), '-T', 'fields', '-E', 'separator=|',
                                 *(x for f in fields for x in ('-e', f))], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = [dict(zip(fields, line.split('|'))) for line in result.stdout.splitlines()]
        self.assertEqual(len(rows), len(cap['records']))
        for row, r in zip(rows, cap['records']):
            common, where = r['ppi']['common'], r['where']
            self.assertEqual(row['_ws.malformed'], '')
            self.assertEqual(epoch_ns(row['frame.time_epoch']), r['t_ns'])
            self.assertEqual(int(row['frame.len']), len(r['packet']))
            self.assertEqual(int(row['ppi.length']), len(r['packet']) - len(r['frame']))
            self.assertEqual(int(row['ppi.80211-common.chan.freq']), common['freq'])
            self.assertEqual(float(row['ppi.80211-common.rate']), common['rate'] * 500, 'in kbit/s')
            self.assertEqual(int(row['ppi.80211-common.tsft']), common['tsft'])
            self.assertEqual(row['ppi.80211-common.flags.fcs-invalid'] in ('1', 'True'), bool(common['flags'] & pcap.PPI_BAD_FCS))
            self.assertEqual(row['ppi.80211n-mac-phy.mcs'], str(r['ppi']['ht']['index']) if 'ht' in r['ppi'] else '')
            self.assertAlmostEqual(float(row['ppi_gps.lat']), where['lat'], delta=1e-7)
            self.assertAlmostEqual(float(row['ppi_gps.lon']), where['lon'], delta=1e-7)
            self.assertAlmostEqual(float(row['ppi_gps.alt']), where['alt'], delta=1e-4)
            self.assertAlmostEqual(float(row['ppi_gps.eph']), where['eph'], delta=1e-5)
            self.assertAlmostEqual(float(row['ppi_gps.epv']), where['epv'], delta=1e-5)
            self.assertIn(row['ppi_gps.gpsflagss.gps'], ('1', 'True'))
            self.assertIn('Nov 22, 2026 12:00:00', row['ppi_gps.gpstime'])
            self.assertEqual(int(row['wlan.fc.type_subtype'], 0), (r['frame'][0] >> 2 & 3) << 4 | r['frame'][0] >> 4)

    @unittest.skipUnless(shutil.which('tshark'), 'needs tshark')
    def test_wireshark_reads_the_frames_whatever_it_makes_of_the_option(self):
        # A reader that does not know Kismet's option passes over it: the capture is the frames.
        _, _, cap, out = self.run_it('--workers', '1', header='radiotap')
        fields = ['frame.time_epoch', 'radiotap.channel.freq', 'wlan.fc.type_subtype', '_ws.malformed']
        result = subprocess.run(['tshark', '-r', str(out), '-T', 'fields', '-E', 'separator=|',
                                 *(x for f in fields for x in ('-e', f))], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = [dict(zip(fields, line.split('|'))) for line in result.stdout.splitlines()]
        self.assertEqual(len(rows), 6)
        for row, r in zip(rows, cap['records']):
            self.assertEqual(row['_ws.malformed'], '')
            self.assertEqual(epoch_ns(row['frame.time_epoch']), r['t_ns'])
            self.assertEqual(int(row['radiotap.channel.freq']), r['radiotap']['freq'])
            self.assertEqual(int(row['wlan.fc.type_subtype'], 0), 8, 'a beacon')

    @unittest.skipUnless(shutil.which('tcpdump'), 'needs tcpdump')
    def test_libpcap_reads_both_forms(self):
        # tcpdump's reading is libpcap's, which is also how Kismet's pcapfile source reads a
        # capture: every packet, the link type, and Kismet's option passed over.
        for header, link in (('radiotap', 'IEEE802_11_RADIO'), ('ppi', 'PPI')):
            _, _, cap, out = self.run_it(header=header)
            result = subprocess.run(['tcpdump', '-nn', '-r', str(out)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(f'link-type {link} ', result.stderr)
            self.assertEqual(len(result.stdout.splitlines()), len(cap['records']), header)
            self.assertEqual(result.stdout.count('Beacon'), 6, header)

    def _check_released(self, kind, runner):
        program = build.released(kind)
        if program is None:
            self.skipTest(f'no compiler for {kind} build')
        for header in ('radiotap', 'ppi'):
            _, _, want, _ = self.run_it('--workers', '1', header=header, frames='all')
            out = Path(self.tmp.name) / f'{kind}-{header}.pcapng'
            result = subprocess.run([*runner, program, '--replay', str(self.path), '--gps', str(self.nmea), '--write',
                                     str(out), '--workers', '1', '--header', header, '--frames', 'all'],
                                    capture_output=True, text=True, timeout=900)
            self.assertEqual(result.returncode, 0, result.stderr[-2000:])
            got = pcap.read(out.read_bytes())
            self.assertEqual(sorted((r['t_ns'], r['packet'], str(r['where']), str(r['option'])) for r in got['records']),
                             sorted((r['t_ns'], r['packet'], str(r['where']), str(r['option'])) for r in want['records']),
                             (kind, header))

    def test_the_program_as_built(self):
        self._check_released('host', [])

    def test_the_program_as_the_unit_runs_it(self):
        if not shutil.which('qemu-aarch64'):
            self.skipTest('needs qemu-aarch64')
        self._check_released('unit', ['qemu-aarch64'])


if __name__ == '__main__':
    unittest.main()
