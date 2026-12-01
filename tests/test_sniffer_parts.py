# SPDX-License-Identifier: MIT
"""The sniffer's other parts, each on its own: the radio's bring-up over the WM's mailbox
(radio.c) against a model of that page, the decimation filters against their requirements and
the script that designs them, the down-converter (ddc.c) against its definition, the vendored
FFT against its upstream release, and the stream's server (server.c) with connections that keep
up, come late, or do not read at all."""
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

import sniffer_build as build

try:
    import numpy as np
except ImportError:
    np = None

ROOT = Path(__file__).resolve().parents[1]
SNIFFER = ROOT / 'services/sniffer'
COMMON = ROOT / 'services/common'
NEEDS_CC = unittest.skipUnless(build.have_compiler(), 'needs a C compiler')

# kissfft 131.1.0 (commit 8f47a67f595a6641c566087bf5277034be64f24d), as released
KISSFFT = {'kiss_fft.c': '3e8af99313c7e94f952ac12db46d3d5c5dd4a9bf93e0c32d43efa5fe39724051',
           'kiss_fft.h': '9d6c7ddf520932c0aad669c86c064a24e571e594681be9f1491c14c9c9c75693',
           '_kiss_fft_guts.h': 'dd1731891d0fff0e297198847de39216c5c8b9677ea4fe53160d1f6c74218d40',
           'kiss_fft_log.h': '48b089fccb815b535dcbee88bbcabac702b5f29408563d2cc1d8a311be089afc',
           'COPYING': 'a2840585f8411be8e6826a31ef15ae65c950bd74a2437a73b013398a934ad0c6'}
# minmea v1.0.0 (commit a8745af0462870c1297fa4b8ee1ce13192485c3c), as released
MINMEA = {'minmea.c': '3b30b322e513389b39a4e9610120a67cd8d1f8521bf541cff724b8e21e20fbe1',
          'minmea.h': 'dbfec3f7a1b168bd2729b7d4edef7722850823dc2b69f25eb26ae8c5a7171eac',
          'COPYING': 'ee820ff0db4ce628569e0975ac27dc926052a9f85d102b101edb104311ef4d90',
          'LICENSE.MIT': '92c301a7d025048ae6a2f36669c5bbca5f448f65f20249f1e3cb88cdc3816b49',
          'LICENSE.grants': '55c4f57f78f3d7851ec2ca074b2bacd8f77e88cf9404f351fdf4b8f7f9392aaf'}


def c_defines(path, prefix):
    """{NAME: number} of a header's #defines beginning with `prefix`."""
    out = {}
    for name, value in re.findall(rf'^#define\s+({prefix}\w+)\s+(\S+)', Path(path).read_text(), re.M):
        try:
            out[name] = int(value.rstrip('uUlL'), 0)
        except ValueError:
            pass
    return out


@NEEDS_CC
class RadioTest(unittest.TestCase):
    """radio.c: what a bring-up asks of our WM, and what it makes of the answers."""

    def run_check(self, *mode):
        out = subprocess.run([build.radio_check(), *mode], capture_output=True, text=True, env=build.ENV)
        self.assertEqual(out.returncode, 0, out.stderr[-2000:])
        lines = out.stdout.splitlines()
        return lines[:-2], lines[-2], lines[-1]

    def test_bring_up_is_the_controllers_sequence(self):
        ops = c_defines(ROOT / 'firmware/radio/radio_cmd.h', 'RADIO_OP_')
        calls, result, eeprom = self.run_check()
        self.assertEqual(result.strip(), 'result 0')
        self.assertEqual(eeprom, 'eeprom landed')
        bringup, setup, capture, select = (ops[f'RADIO_OP_{n}'] for n in ('BRINGUP', 'SETUP', 'CAPTURE', 'SELECT'))
        want = [f'radio {bringup} 0 0 0 0']
        # as host/w1700k/radio.py brings the unit up: the other bands first, at their widest and
        # out of the way, then band 0 on the plan, which is the one selected
        for band, hz, bw, filt in ((1, 5250_000_000, 3, 320), (2, 6105_000_000, 3, 320), (0, 2442_000_000, 2, 160)):
            want += [f'rf 3 band {band} {filt} 0', f'radio {setup} {band} {hz & 0xFFFFFFFF} {hz >> 32} {bw}',
                     f'radio {capture} {band} {bw} 0 0']
        want += [f'radio {select} 0 0 0 0', 'rf 2 band 0 3 9', 'rf 6 band 0 0 0']
        self.assertEqual(calls, want)

    def test_rf_commands_are_the_firmwares(self):
        # the numbers radio_check prints are the ones host/w1700k/rf.py sends
        text = (ROOT / 'host/w1700k/rf.py').read_text()
        names = re.search(r'(?m)^((?:RF_\w+,\s*)+RF_\w+)\s*=\s*range\(1,', text).group(1).replace(' ', '').split(',')
        self.assertEqual([names.index(f'RF_{n}') + 1 for n in ('TUNE', 'GAIN', 'FILTER', 'LOCKS')], [1, 2, 3, 6])
        self.assertIn('RF_GAIN_AGC = 0xFFFFFFFF', text.replace('0xffffffff', '0xFFFFFFFF'))

    def test_failures_are_said(self):
        ops = c_defines(ROOT / 'firmware/radio/radio_cmd.h', 'RADIO_OP_')
        for mode, text in ((['trap'], r'our WM trapped: cause 0x5'),
                           (['unlocked'], r"band 0's synthesizer is not in lock at 2442\.000 MHz"),
                           (['version'], r'the WM is version \d+ and this program was built for \d+'),
                           (['fail', str(ops['RADIO_OP_SETUP'])], r'setup: result \d+ \(failure 1 at 0x820e3000\)')):
            with self.subTest(mode=mode):
                _, result, _ = self.run_check(*mode)
                self.assertRegex(result, r'^result -1 ' + text)

    def test_a_command_is_not_posted_over_one_still_running(self):
        # a stream is acknowledged when it ends: until then the mailbox is its, and a second
        # command would overwrite the first's arguments under the WM
        calls, result, _ = self.run_check('busy')
        self.assertEqual(result.strip(), 'result -1 a radio command is still running')
        self.assertEqual(calls, [])


class FilterTest(unittest.TestCase):
    """The decimators' taps (services/common/src/ddc_taps.h)."""

    @staticmethod
    def taps(name):
        text = (COMMON / 'src/ddc_taps.h').read_text()
        body = re.search(rf'{name.lower()}\[{name}_SIDE\] = {{([^}}]*)}}', text).group(1)
        side = [float(v.strip().rstrip('f')) for v in body.split(',') if v.strip()]
        count = int(re.search(rf'#define {name}_SIDE (\d+)', text).group(1))
        assert len(side) == count
        full = [0.0] * (4 * count - 1)
        centre = 2 * count - 1
        full[centre] = 0.5
        for k, v in enumerate(side):            # the taps at odd distances from the centre
            full[centre + 2 * k + 1] = full[centre - 2 * k - 1] = v
        return full

    @unittest.skipUnless(np is not None, 'needs NumPy')
    def test_they_pass_the_channel_and_stop_what_folds_onto_it(self):
        # (passband: the channel's 10.5 MHz of 160 Msps; 11.2 MHz of 80; 8.5 MHz of 40. What
        # folds onto the passband when the rate is halved lies as far from half the rate.)
        for name, passband, stop_db in (('DDC_HB_FIRST', 10.5 / 160, -60), ('DDC_HB_WIDE', 0.14, -60),
                                        ('DDC_HB_SHARP', 8.5 / 40, -60)):
            h = np.array(self.taps(name))
            f = np.linspace(0, 0.5, 4001)
            gain = np.abs(np.exp(-2j * np.pi * np.outer(f, np.arange(len(h)))) @ h)
            self.assertLess(np.max(np.abs(20 * np.log10(gain[f <= passband]))), 0.02, name)
            self.assertLess(np.max(20 * np.log10(gain[f >= 0.5 - passband])), stop_db, name)
            self.assertAlmostEqual(float(np.sum(h)), 1.0, places=2)

    @unittest.skipUnless(shutil.which('uv') or 'scipy' in sys.modules or __import__('importlib').util.find_spec('scipy'),
                         'needs uv or SciPy')
    def test_the_header_is_what_the_design_script_prints(self):
        script = SNIFFER / 'tools/design_filters.py'
        if __import__('importlib').util.find_spec('scipy'):
            cmd = [sys.executable, str(script)]
        else:
            cmd = ['uv', 'run', '--script', str(script)]
        out = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
        if out.returncode and 'uv' in cmd[0]:
            self.skipTest('uv could not fetch the script\'s dependencies')
        self.assertEqual(out.returncode, 0, out.stderr[-2000:])
        want = [float(v) for v in re.findall(r'-?\d\.\d+e[-+]\d+', out.stdout)]
        have = [float(v) for v in re.findall(r'-?\d\.\d+e[-+]\d+', (COMMON / 'src/ddc_taps.h').read_text())]
        self.assertEqual(len(want), len(have))
        for a, b in zip(want, have):            # the design is deterministic; libraries differ in the last digits
            self.assertAlmostEqual(a, b, delta=2e-6)


@unittest.skipUnless(np is not None and build.have_compiler(), 'needs NumPy and a C compiler')
class DownConverterTest(unittest.TestCase):
    """The down-converter (sniffer/src/ddc.c) against what it is defined to be: the capture less
    its offset, turned by the channel's distance from the LO as the capture counts its samples,
    and halved in rate by each of its filters in turn (plain convolution here, every other
    sample kept). The stream's samples lie where it says they do, and are the same samples
    however they are asked for: at once, a few at a time, or with stretches passed over."""

    STAGES = {160e6: ('DDC_HB_FIRST', 'DDC_HB_WIDE', 'DDC_HB_SHARP'), 80e6: ('DDC_HB_WIDE', 'DDC_HB_SHARP'),
              40e6: ('DDC_HB_SHARP',)}
    SLICES = 40
    TONES = ((0.0113, 900), (0.171, 2000), (-0.3312, 1500))

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        rng = np.random.default_rng(12)
        n = cls.SLICES * 2048
        # noise over all of the band, and three tones (frequency as a share of the rate, level)
        t = np.arange(n)
        x = (rng.standard_normal(n) + 1j * rng.standard_normal(n)) * 300
        for f, level in cls.TONES:
            x += level * np.exp(2j * np.pi * f * t)
        cls.i = np.clip(np.round(x.real), -8192, 8191).astype(np.int64)
        cls.q = np.clip(np.round(x.imag), -8192, 8191).astype(np.int64)
        cls.path = os.path.join(cls.tmp.name, 'band.iq')
        (((cls.i & 0x3FFF) << 16) | (cls.q & 0x3FFF)).astype('<u4').tofile(cls.path)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def stream(self, fs, lo, channel, first, last, dc, steps):
        """What ddc_check read: its figures, and the samples of each reading step."""
        out = os.path.join(self.tmp.name, 'stream.cf32')
        cmd = [build.ddc_check(), self.path, out, str(int(fs / 1e6)), repr(lo), str(channel), str(first), str(last),
               repr(dc.real), repr(dc.imag), *map(str, steps)]
        result = subprocess.run(cmd, capture_output=True, text=True, env=build.ENV)
        self.assertEqual(result.returncode, 0, result.stderr[-3000:])
        figures = json.loads(result.stdout)
        samples = np.fromfile(out, dtype=np.complex64)
        parts, at = [], 0
        for got in figures['got']:
            parts.append(samples[at:at + got])
            at += got
        self.assertEqual(at, len(samples))
        return figures, parts

    def defined(self, fs, lo, channel, first, dc):
        """The stream by its definition: where in the capture it begins, and its samples."""
        decim = int(fs / 20e6)
        begins = max(first - 256, 0)
        begins -= begins % decim
        hz = (2484e6 if channel == 14 else 2407e6 + 5e6 * channel) - lo
        n = np.arange(begins, len(self.i))
        x = ((self.i[begins:] - dc.real) + 1j * (self.q[begins:] - dc.imag)) * np.exp(-2j * np.pi * hz * n / fs)
        delay, scale = 0, 1
        for name in self.STAGES[fs]:
            h = np.array(FilterTest.taps(name))
            x = np.convolve(x, h)[::2]                      # sample k: the filter centred (len - 1) / 2 back
            delay += scale * (len(h) - 1) // 2
            scale *= 2
        return begins - delay, x

    def close(self, got, want, what):
        self.assertEqual(len(got), len(want), what)
        # single precision through four multiplications and some fifty additions, of samples
        # up to 8191: a few hundredths
        self.assertLess(float(np.max(np.abs(got - want))) if len(got) else 0.0, 0.05, what)

    def test_the_stream_is_the_channel_as_defined(self):
        cases = ((160e6, 2442e6, 1), (160e6, 2442e6, 7), (160e6, 2442e6, 13), (160e6, 2449.5e6, 6),
                 (160e6, 2440e6, 13),            # 32 MHz off: an oscillator of five samples, an odd period
                 (80e6, 2427e6, 3), (80e6, 2437e6, 11), (40e6, 2437e6, 6), (40e6, 2439.75e6, 14))
        for fs, lo, channel in cases:
            with self.subTest(fs=fs, lo=lo, channel=channel):
                decim, first, last = int(fs / 20e6), 3000, self.SLICES * 2048 - 5000
                figures, (got,) = self.stream(fs, lo, channel, first, last, 31 - 17j, [10 ** 6])
                begins, want = self.defined(fs, lo, channel, first, 31 - 17j)
                self.assertEqual(figures['begins'], begins)
                # to the capture's sample `last`, in whole samples of the stream
                self.assertEqual(len(got), (last - (begins + sum(self.delays(fs)))) // decim)
                self.close(got, want[:len(got)], 'all of it')
                self.assertEqual(figures['converted'], len(got) * decim)
                # the stream's first sample at or after the capture's sample `first`
                at = figures['stream_of_first']
                self.assertTrue(begins + (at - 1) * decim < first <= begins + at * decim)
                # And without the definition's help: a tone within 8.5 MHz of the channel's
                # centre is in the stream at its level; one 11.5 MHz or more from it, wherever
                # the halvings fold it to, is 55 dB down or under what the noise lets be seen.
                hz = (2484e6 if channel == 14 else 2407e6 + 5e6 * channel) - lo
                k = np.arange(64, len(got))
                for f, level in self.TONES:
                    off = (f * fs - hz + fs / 2) % fs - fs / 2      # as the capture's rate lets it be told
                    folded = (off + 10e6) % 20e6 - 10e6
                    seen = abs(np.mean(got[64:] * np.exp(-2j * np.pi * folded * k / 20e6)))
                    if abs(off) <= 8.5e6:
                        self.assertAlmostEqual(seen / level, 1.0, delta=0.02, msg=f'{off / 1e6:.1f} MHz off')
                    elif abs(off) >= 11.5e6:
                        self.assertLess(seen, level * 10 ** (-55 / 20) + 4 * 300 / np.sqrt(len(k)),
                                        f'{off / 1e6:.1f} MHz off, folded to {folded / 1e6:.1f}')

    def delays(self, fs):
        scale = 1
        for name in self.STAGES[fs]:
            yield scale * (len(FilterTest.taps(name)) - 1) // 2
            scale *= 2

    def test_however_it_is_read_it_is_the_same_stream(self):
        for fs, lo, channel in ((160e6, 2442e6, 11), (80e6, 2427e6, 1), (40e6, 2437e6, 6)):
            with self.subTest(fs=fs):
                first, last = 5000, self.SLICES * 2048 - 3000
                _, (whole,) = self.stream(fs, lo, channel, first, last, 0j, [10 ** 6])
                steps = [1, 2, 3, 63, 64, 65, 255, 257, 1000, 7, 4096, 1, 10 ** 6]
                _, parts = self.stream(fs, lo, channel, first, last, 0j, steps)
                self.assertEqual([len(p) for p in parts[:-1]], steps[:-1])
                self.assertTrue(np.array_equal(np.concatenate(parts), whole), 'sample for sample')

    def test_passing_over_samples_leaves_the_rest_where_they_were(self):
        # Short of what the filters hold, more than that, across slices, and to the stream's
        # end: what is read afterwards is the stream's sample at that place, to the last bit of
        # it (the filters have by then forgotten everything that was not read), and what was
        # passed over was not converted.
        for fs, lo, channel in ((160e6, 2442e6, 1), (80e6, 2427e6, 6), (40e6, 2437e6, 6)):
            with self.subTest(fs=fs):
                decim, first, last = int(fs / 20e6), 2048, self.SLICES * 2048 - 2048
                figures, (whole,) = self.stream(fs, lo, channel, first, last, 5 + 5j, [10 ** 6])
                steps = [100, -5, 50, -33, 20, -1000, 300, -64, 64, -2500, 10, -1, 1, -700, 1200, -10 ** 6, 5]
                skipped, parts = self.stream(fs, lo, channel, first, last, 5 + 5j, steps)
                at, read = 0, 0
                parts = iter(parts)
                for step in steps:
                    if step < 0:
                        at += -step
                        continue
                    part = next(parts)
                    want = whole[at:at + step]
                    self.assertTrue(np.array_equal(part, want), f'{step} samples at {at}')
                    at += len(want)
                    read += len(want)
                self.assertEqual(read, 100 + 50 + 20 + 300 + 64 + 10 + 1 + 1200, 'nothing behind the end')
                # each stretch read costs its own samples and what fills the filters before it
                self.assertLess(skipped['converted'], (read + 9 * 100) * decim)
                self.assertLess(skipped['converted'], 0.5 * figures['converted'])


class VendoredTest(unittest.TestCase):
    def test_kissfft_is_the_release(self):
        folder = COMMON / 'third_party/kissfft'
        self.assertEqual({p.name for p in folder.iterdir()} - {'README.md'}, set(KISSFFT))
        for name, digest in KISSFFT.items():
            self.assertEqual(hashlib.sha256((folder / name).read_bytes()).hexdigest(), digest, name)
        self.assertIn('8f47a67f595a6641c566087bf5277034be64f24d', (folder / 'README.md').read_text())

    def test_minmea_is_the_release(self):
        folder = COMMON / 'third_party/minmea'
        self.assertEqual({p.name for p in folder.iterdir()} - {'README.md'}, set(MINMEA))
        for name, digest in MINMEA.items():
            self.assertEqual(hashlib.sha256((folder / name).read_bytes()).hexdigest(), digest, name)
        self.assertIn('a8745af0462870c1297fa4b8ee1ce13192485c3c', (folder / 'README.md').read_text())

    def test_what_is_carried_is_built_and_its_terms_go_with_it(self):
        # Every library under services/common/third_party/ is compiled into the program, and the
        # licence it is used under is put in the unit's root beside the program.
        import importlib.util
        spec = importlib.util.spec_from_file_location('rootfs_build', ROOT / 'platform/rootfs/build.py')
        rootfs = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(rootfs)
        carried = {p.name for p in (COMMON / 'third_party').iterdir()}
        self.assertEqual(carried, {'kissfft', 'minmea'})
        self.assertEqual({Path(source).parent.name for source in build.script.VENDORED}, carried)
        self.assertEqual({name.split('/')[0] for name in rootfs.SNIFFER_LICENSES}, carried)
        self.assertEqual(set(rootfs.SNIFFER_LICENSES), {'kissfft/COPYING', 'minmea/LICENSE.MIT', 'minmea/LICENSE.grants'})
        for name, path in rootfs.SNIFFER_LICENSES.items():
            self.assertEqual(path, COMMON / 'third_party' / name)
            self.assertTrue(path.is_file(), name)


@NEEDS_CC
class ServerTest(unittest.TestCase):
    """server.c: one ring, every connection its own place in it."""

    PREAMBLE = b'PREAMBLE\n'

    @staticmethod
    def free_port():
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', 0))
            return probe.getsockname()[1]

    def connect(self, port, rcvbuf=None):
        for _ in range(400):
            s = socket.socket()
            if rcvbuf:
                s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, rcvbuf)
            try:
                s.connect(('127.0.0.1', port))
                self.addCleanup(s.close)
                return s
            except OSError:
                s.close()
                time.sleep(0.02)
        raise AssertionError('the server never listened')

    @staticmethod
    def read_all(sock, into):
        sock.settimeout(30)
        try:
            while chunk := sock.recv(65536):
                into.append(chunk)
        except OSError:
            pass

    def blocks(self, data, length):
        """The block numbers in `data` after the preamble; every block whole and as it was made."""
        self.assertEqual(data[:len(self.PREAMBLE)], self.PREAMBLE)
        body = data[len(self.PREAMBLE):]
        self.assertEqual(len(body) % length, 0, 'a stream ends between blocks')
        numbers = []
        for at in range(0, len(body), length):
            n = int.from_bytes(body[at:at + 4], 'little')
            self.assertEqual(body[at + 4:at + length], bytes((n + i) & 0xFF for i in range(4, length)), f'block {n}')
            numbers.append(n)
        return numbers

    def test_every_connection_gets_whole_blocks_from_when_it_came(self):
        port, length, count = self.free_port(), 1000, 600
        server = subprocess.Popen([build.server_check(), str(port), str(1 << 20), str(count), str(length), '2', '300'],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=build.ENV)
        got = [[], [], []]
        first, second = self.connect(port), self.connect(port)
        second.sendall(b'GET / HTTP/1.0\r\n\r\n' * 50)      # what a connection says is read and dropped
        threads = [threading.Thread(target=self.read_all, args=(s, g)) for s, g in ((first, got[0]), (second, got[1]))]
        for t in threads:
            t.start()
        time.sleep(0.15)                                     # the others are some hundred blocks in
        late = self.connect(port)
        threads.append(threading.Thread(target=self.read_all, args=(late, got[2])))
        threads[-1].start()
        stdout, stderr = server.communicate(timeout=120)
        for t in threads:
            t.join(30)
        self.assertEqual(server.returncode, 0, stderr[-2000:])
        stats = json.loads(stdout)
        self.assertEqual((stats['accepted'], stats['dropped']), (3, 0))
        # Each of them without Nagle's algorithm: the server's wake every 20 ms is the batching,
        # and the kernel's would hold a wake's last part back until the one before is
        # acknowledged, which a receiver that sends nothing does late.
        self.assertEqual(stats['nodelay'], 3)
        for data in got[:2]:
            self.assertEqual(self.blocks(b''.join(data), length), list(range(count)))
        numbers = self.blocks(b''.join(got[2]), length)
        self.assertEqual(numbers, list(range(numbers[0], count)), 'from a block\'s start to the end')
        self.assertGreater(numbers[0], 50)
        self.assertLessEqual(numbers[0], 300)

    def test_a_connection_that_does_not_read_is_closed_and_costs_the_others_nothing(self):
        port, length, count = self.free_port(), 4000, 1500           # 6 MB through a ring of 256 KiB
        server = subprocess.Popen([build.server_check(), str(port), str(1 << 18), str(count), str(length), '2'],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=build.ENV)
        got = []
        reader, stalled = self.connect(port), self.connect(port, rcvbuf=4096)
        thread = threading.Thread(target=self.read_all, args=(reader, got))
        thread.start()
        stdout, stderr = server.communicate(timeout=180)
        thread.join(30)
        self.assertEqual(server.returncode, 0, stderr[-2000:])
        stats = json.loads(stdout)
        self.assertEqual(self.blocks(b''.join(got), length), list(range(count)))
        self.assertEqual((stats['accepted'], stats['dropped'], stats['connected']), (2, 1, 1))
        # what the stalled one was sent before it was closed is the stream's beginning, and it ends
        left = []
        self.read_all(stalled, left)
        data = b''.join(left)
        self.assertEqual(data[:len(self.PREAMBLE)], self.PREAMBLE)
        self.assertLess(len(data), count * length)
        whole = (len(data) - len(self.PREAMBLE)) // length
        self.assertEqual(self.blocks(data[:len(self.PREAMBLE) + whole * length], length), list(range(whole)))

    def test_what_a_connection_has_been_sent_is_one_threads_to_know(self):
        """The server's thread sends; another asks how things stand and, at the end, waits for
        the connections to have everything. Neither reads what the first writes without an
        order between them: the thread sanitizer watches a run with connections coming, being
        counted and being waited for."""
        program = build.server_check(threads=True)
        if program is None:
            self.skipTest('this compiler has no thread sanitizer')
        port, length, count = self.free_port(), 1000, 400
        server = subprocess.Popen([program, str(port), str(1 << 20), str(count), str(length), '2', '200'],
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        got = [[], [], []]

        def client(into):
            with self.connect(port) as sock:
                self.read_all(sock, into)
        threads = [threading.Thread(target=client, args=(into,)) for into in got[:2]]
        for t in threads:
            t.start()
        time.sleep(0.2)
        threads.append(threading.Thread(target=client, args=(got[2],)))
        threads[-1].start()
        stdout, stderr = server.communicate(timeout=180)
        for t in threads:
            t.join(30)
        if 'FATAL: ThreadSanitizer' in stderr:      # its own trouble with the machine (the layout of memory, mostly)
            self.skipTest('the thread sanitizer does not run here: ' +
                          next(line for line in stderr.splitlines() if 'FATAL: ThreadSanitizer' in line)[:200])
        self.assertNotIn('ThreadSanitizer', stderr, stderr[-3000:])
        self.assertEqual(server.returncode, 0, stderr[-2000:])
        self.assertEqual(json.loads(stdout)['accepted'], 3)
        for data in got[:2]:            # and the wait at the end still lets them have everything
            self.assertEqual(self.blocks(b''.join(data), length), list(range(count)))

    def test_an_address_that_is_not_there_yet(self):
        # 127.0.0.1 always is; a bad one is refused when the server is made
        out = subprocess.run([build.server_check(), '1', '100', '1', '100', '0'], capture_output=True, text=True, env=build.ENV)
        self.assertEqual(out.returncode, 1, 'a ring that is no power of two')


class SourceTest(unittest.TestCase):
    def test_no_text_is_put_together_by_adding_up_what_snprintf_returns(self):
        """`n += snprintf(buf + n, size - n, ...)`: snprintf() returns the length the whole
        text would have had, so once a piece is cut short n is past the end, the size left
        has wrapped around to nearly all of memory, and the next piece is written outside the
        buffer. (The sanitizers do not see it: the write lands in something else that is
        there.) The status was put together so; it is written into its file by fprintf() now
        (main.c, report), and this keeps the pattern from coming back."""
        adding = re.compile(r'\+=\s*v?sn?printf\s*\(')
        sources = (sorted((SNIFFER / 'src').glob('*.[ch]')) + sorted((COMMON / 'src').glob('*.[ch]'))
                   + sorted((SNIFFER / 'tests').glob('*.[ch]')))
        self.assertGreater(len(sources), 20)
        for source in sources:
            for number, line in enumerate(source.read_text().splitlines(), 1):
                self.assertIsNone(adding.search(line), f'{source.name}:{number}: {line.strip()}')


if __name__ == '__main__':
    unittest.main()
