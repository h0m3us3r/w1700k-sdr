# SPDX-License-Identifier: MIT
"""The ssh transport (unit.py): it must never hand the caller's stdin to ssh, and batched client
runs travel as one script and one tar.

ssh makes an inherited stdin non-blocking; in `w1700k serve` that stdin is the request pipe,
and the next empty read then ends the session as if the web server had closed it.
"""
import io
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'host'))
from w1700k import config, unit, wm  # noqa: E402
from w1700k.unit import Step, StepResult  # noqa: E402


class ControlDirectory(unittest.TestCase):
    """Whoever can put a socket where ssh looks for its control master is whom ssh talks to in the
    unit's place: the directory is this user's alone, or it is not used."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        patches = [mock.patch.object(unit.tempfile, 'tempdir', str(self.tmp)),
                   mock.patch.dict(os.environ, {}, clear=False), mock.patch.object(unit.atexit, 'register')]
        for patch in patches:
            patch.start()
            self.addCleanup(patch.stop)
        os.environ.pop('XDG_RUNTIME_DIR', None)
        self.named = self.tmp / f'w1700k-{os.getuid()}'

    def test_the_sessions_runtime_directory_when_it_is_private(self):
        runtime = self.tmp / 'run'
        runtime.mkdir(mode=0o700)
        os.environ['XDG_RUNTIME_DIR'] = str(runtime)
        self.assertEqual(unit._control_dir(), runtime)
        runtime.chmod(0o755)
        self.assertEqual(unit._control_dir(), self.named, 'one others can look into is not taken on its word')

    def test_without_one_a_directory_of_our_own_is_made_closed(self):
        self.assertEqual(unit._control_dir(), self.named)
        self.assertEqual(self.named.stat().st_mode & 0o777, 0o700)
        self.assertEqual(unit._control_dir(), self.named, 'and used again')

    def test_a_directory_somebody_made_first_under_that_name_is_not_used(self):
        for what, make in {'open to others': lambda: self.named.mkdir(mode=0o777) or self.named.chmod(0o777),
                           'a link to elsewhere': lambda: self.named.symlink_to(self.tmp),
                           'a file': lambda: self.named.write_text('')}.items():
            with self.subTest(what):
                make()
                chosen = unit._control_dir()
                self.assertNotEqual(chosen, self.named)
                self.assertTrue(chosen.name.startswith('w1700k-ssh-'), chosen)
                self.assertEqual(chosen.stat().st_mode & 0o777, 0o700, 'a fresh one, ours alone')
                unit.atexit.register.assert_called_with(shutil.rmtree, chosen, ignore_errors=True)
                if self.named.is_symlink() or self.named.is_file():
                    self.named.unlink()
                else:
                    self.named.rmdir()


class StdinTest(unittest.TestCase):
    def setUp(self):
        self.unit = unit.Unit(config.parse({}).unit)

    def run_with(self, **kwargs):
        done = subprocess.CompletedProcess([], 0, b'', b'')
        with mock.patch.object(unit.subprocess, 'run', return_value=done) as run:
            self.unit.run('true', **kwargs)
        return run.call_args.kwargs

    def test_no_input_reads_dev_null(self):
        kwargs = self.run_with()
        self.assertIs(kwargs.get('stdin'), subprocess.DEVNULL)
        self.assertNotIn('input', kwargs)

    def test_input_is_piped(self):
        kwargs = self.run_with(input=b'script')
        self.assertEqual(kwargs.get('input'), b'script')
        self.assertNotIn('stdin', kwargs)


class Batch(unittest.TestCase):
    def test_script_and_archive(self):
        steps = [Step(('/usr/sbin/mt7996-probe', '--out', unit.OUT, '--note', 'ab cd')), Step(('true',))]
        script = unit.batch_script(steps, '/tmp/b-$$')
        self.assertIn('"$d"/000.bin', script)
        self.assertIn("'ab cd'", script)
        self.assertIn('tar cf - .', script)
        buf = io.BytesIO()
        with tarfile.open(fileobj=buf, mode='w') as tar:
            for name, data in (('./000.rc', b'0\n'), ('./000.out', b'{}'), ('./000.bin', b'\x01\x02')):
                info = tarfile.TarInfo(name)
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
        results = unit.parse_batch(buf.getvalue(), 2)
        self.assertEqual(results[0], StepResult(0, b'{}', b'', b'\x01\x02'))
        self.assertIsNone(results[1])
        with self.assertRaises(unit.UnitError):
            unit.parse_batch(b'not a tar', 1)

    def test_batch_runs_locally(self):
        """The generated script under a real sh, with stand-in clients."""
        steps = [Step(('sh', '-c', 'echo hi; printf data > "$0"', unit.OUT)), Step(('false',)), Step(('true',))]
        script = unit.batch_script(steps, '/tmp/w1700k-test-$$')
        out = subprocess.run(['sh', '-s'], input=script.encode(), capture_output=True, check=True).stdout
        first, second, third = unit.parse_batch(out, 3)
        self.assertEqual((first.exit, first.stdout, first.data), (0, b'hi\n', b'data'))
        self.assertNotEqual(second.exit, 0)
        self.assertIsNone(third)


class Configuration(unittest.TestCase):
    def test_link_mbps(self):
        """export.link_mbps: the link's capacity where it is less than the port's speed."""
        self.assertIsNone(config.parse({}).export.link_mbps)
        self.assertEqual(config.parse({'export': {'link_mbps': 7000}}).export.link_mbps, 7000)
        for bad in (0, -1, 2.5, '5000', True):
            with self.assertRaises(config.ConfigError):
                config.parse({'export': {'link_mbps': bad}})

    def test_packing(self):
        """export.packing: set by hand; absent or null: automatic."""
        self.assertIsNone(config.parse({}).export.packing)
        self.assertIsNone(config.parse({'export': {'packing': None}}).export.packing)
        for name in config.PACKINGS:
            self.assertEqual(config.parse({'export': {'packing': name}}).export.packing, name)
        for bad in ('auto', 'FULL', 28, True):
            with self.assertRaises(config.ConfigError):
                config.parse({'export': {'packing': bad}})

    def test_piece(self):
        """export.piece: a slice's bytes per datagram; absent or null: whole slices."""
        self.assertIsNone(config.parse({}).export.piece)
        self.assertEqual(config.parse({'export': {'piece': 1456}}).export.piece, 1456)
        for bad in (0, 255, 8193, True, '1456'):
            with self.assertRaises(config.ConfigError):
                config.parse({'export': {'piece': bad}})

    def test_mt7975(self):
        """mt7975: how far a load brings up a W1701K's MT7975, by the stage's name; absent or null:
        none, BRINGUP's argument 0 as before. Anything else is refused, and says what it takes."""
        self.assertEqual(config.parse({}).mt7975, 'none')
        self.assertEqual(config.parse({'mt7975': None}).mt7975, 'none')
        self.assertEqual(config.MT7975_STAGES, tuple(wm.RADIO_MT7975), "BRINGUP's stages, by their names in order")
        for name in config.MT7975_STAGES:
            self.assertEqual(config.parse({'mt7975': name}).mt7975, name)
        for bad in ('ON', 'off', 'yes', '', 'stage on', 3, 0, True, ['on'], {'stage': 'on'}):
            with self.subTest(bad=bad):
                with self.assertRaisesRegex(config.ConfigError, r'^mt7975: one of none, top, init, on \(how far a load '
                                                                r"brings up a W1701K's 2\.4 GHz die, an MT7975; "
                                                                r'"on" brings band 0 up\), or left out; not '):
                    config.parse({'mt7975': bad})
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'config.json'
            path.write_text('{"mt7975": "on", "unit": {"host": "192.168.1.1"}}')
            self.assertEqual(config.load(path).mt7975, 'on')
            path.write_text('{"mt7975": "full"}')
            with self.assertRaisesRegex(config.ConfigError, f"^{re.escape(str(path))}: mt7975: one of .*; not 'full'$"):
                config.load(path)

    def test_second_path(self):
        """export.second: another port of the unit and another address of the host, the port numbers
        the first path's; absent or null: one path."""
        self.assertIsNone(config.parse({}).export.second)
        self.assertIsNone(config.parse({'export': {'second': None}}).export.second)
        export = config.parse({'export': {'second': {'interface': 'eth2', 'src_ip': '10.77.1.1',
                                                     'dst_ip': '10.77.1.10', 'link_mbps': 4500}}}).export
        self.assertEqual(export.second, config.ExportPath('eth2', '10.77.1.1', '10.77.1.10', None, 4500))
        self.assertEqual(export.paths(), [config.ExportPath('eth1', '10.77.0.1', '10.77.0.10', None, None),
                                          export.second])
        self.assertEqual(config.parse({}).export.paths(), [config.ExportPath('eth1', '10.77.0.1', '10.77.0.10')])
        good = {'interface': 'eth2', 'src_ip': '10.77.1.1', 'dst_ip': '10.77.1.10'}
        for bad, said in ((dict(good, interface='eth1'), 'another port'),
                          ({'interface': 'eth2', 'src_ip': '10.77.1.1'}, 'interface, src_ip and dst_ip are needed'),
                          (dict(good, dst_ip='host'), r'export\.second\.dst_ip: not an IPv4 address'),
                          (dict(good, dst_mac='02:00:00:00:00'), r'export\.second\.dst_mac'),
                          (dict(good, link_mbps=0), r'export\.second\.link_mbps'),
                          (dict(good, link_mbps=True), r'export\.second\.link_mbps'),
                          (dict(good, port=7701), 'unknown keys'),
                          ('eth2', 'expected an object')):
            with self.subTest(bad=bad):
                with self.assertRaisesRegex(config.ConfigError, said):
                    config.parse({'export': {'second': bad}})


if __name__ == '__main__':
    unittest.main()
