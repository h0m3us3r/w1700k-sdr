# SPDX-License-Identifier: MIT
"""mt7996-stream (kernel/w1700k_sdr/stream.c), built for this host: what it takes and refuses of a
stream by two ports before it opens the device. /dev/null is no device: a command line it takes
gets as far as opening it, and fails there with exit 1; one it refuses is a usage error, exit 2."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
CC = os.environ.get('CC', 'cc')
MAC = '02:00:00:00:00:01'


def another_interface():
    """An interface of this host besides lo, for a second --export (the tool looks the names up)."""
    try:
        names = sorted(p.name for p in Path('/sys/class/net').iterdir() if p.name != 'lo')
    except OSError:
        return None
    return names[0] if names else None


class StreamTool(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.tool = os.path.join(cls.tmp.name, 'mt7996-stream')
        subprocess.run([CC, '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror', f'-I{ROOT / "include/uapi"}',
                        f'-I{ROOT / "include"}', str(ROOT / 'kernel/w1700k_sdr/stream.c'), '-lpthread', '-lm',
                        '-o', cls.tool], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_tool(self, *args):
        return subprocess.run([self.tool, '/dev/null', *args], capture_output=True, text=True, timeout=10)

    def taken(self, *args):
        result = self.run_tool('--seconds', '1', *args)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn('/dev/null', result.stderr, 'as far as the device')
        self.assertNotIn('usage:', result.stderr)

    def refused(self, *args):
        result = self.run_tool('--seconds', '1', *args)
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn('usage:', result.stderr)

    def export(self, interface='lo', src='127.0.0.1', dst='127.0.0.1'):
        return ['--export', interface, src, dst, MAC, '7700']

    def test_one_export_is_as_it_was(self):
        self.taken(*self.export(), '--ports', '8', '--drain-ms', '3000', '--export-cpu', '2', '--cpu', '3')

    def test_two_exports_on_two_ports(self):
        other = another_interface()
        if other is None:
            self.skipTest('this host has no interface but lo')
        self.taken(*self.export(), '--link', '4500', *self.export(other, '127.0.0.2', '127.0.0.3'),
                   '--link', '2500', '--queue', '8', '--ports', '8', '--drain-ms', '3000')
        self.taken(*self.export(), *self.export(other), '--ports', '8')
        # with the senders as well: a split stream by two ports
        self.taken(*self.export(), *self.export(other), '--ports', '8', '--send', '127.0.0.1', '127.0.0.1', '7700',
                   '--send', '127.0.0.2', '127.0.0.3', '7700', '--format', '14', '--split')

    def test_what_is_refused_of_an_export_by_two_ports(self):
        other = another_interface() or 'lo'
        cases = {
            'a second --export on the same port': (*self.export(), *self.export()),
            'a third --export': (*self.export(), *self.export(other), *self.export(other)),
            '--link before any --export': ('--link', '4500', *self.export()),
            '--queue before any --export': ('--queue', '1', *self.export()),
            '--link of one export: it has no rate of its own': (*self.export(), '--link', '4500'),
            '--queue of one export': (*self.export(), '--queue', '8'),
            '--link 0': (*self.export(), *self.export(other), '--link', '0'),
            '--link above 100000': (*self.export(), *self.export(other), '--link', '100001'),
            '--link not a number': (*self.export(), *self.export(other), '--link', 'fast'),
            '--link without its value': (*self.export(), *self.export(other), '--link'),
            '--queue beyond 16 bits': (*self.export(), *self.export(other), '--queue', '65536'),
        }
        for what, args in cases.items():
            with self.subTest(what):
                self.refused(*args)

    def test_the_senders_by_two_paths(self):
        send = ('--send', '127.0.0.1', '127.0.0.1', '7700')
        self.taken(*send, '--send', '127.0.0.2', '127.0.0.3', '7700', '--ports', '8', '--senders', '2',
                   '--format', '14', '--datagram', '9188', '--cpu', '3')
        with self.subTest('three times'):
            self.refused(*send, *send, *send, '--format', '14')
        with self.subTest('beside an export, outside a split stream'):
            self.refused(*self.export(), *send, *send, '--format', '14')

    def test_a_split_streams_formats(self):
        """--split has the driver's export carry the radio's chunks and the senders the raw ones, at 14
        bits (split: the radio's at 7 of I and of Q) or 16 (split16: at 8); at no other format, and
        never without the export, the senders or whole slices."""
        send = ('--send', '127.0.0.1', '127.0.0.1', '7700', '--ports', '8', '--senders', '2')
        for fmt in ('14', '16'):
            with self.subTest(format=fmt):
                self.taken(*self.export(), *send, '--split', '--format', fmt, '--datagram', '9188')
        for bad in (('--format', '8'), ('--format', '7'), (), ('--format', '16', '--piece', '1456')):
            with self.subTest(arguments=bad):
                self.refused(*self.export(), *send, '--split', *bad)
        with self.subTest('without the export, which carries the radio\'s chunks'):
            self.refused(*send, '--split', '--format', '16')
        with self.subTest('without the senders, which carry the rest'):
            self.refused(*self.export(), '--ports', '8', '--split', '--format', '16')

    def test_info(self):
        """--info alone opens the device and says what the driver is; with anything else it is a usage
        error."""
        result = self.run_tool('--info')
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn('/dev/null', result.stderr)
        for more in (('--seconds', '1'), self.export()):
            with self.subTest(more=more):
                result = self.run_tool('--info', *more)
                self.assertEqual(result.returncode, 2, result.stderr)


if __name__ == '__main__':
    unittest.main()
