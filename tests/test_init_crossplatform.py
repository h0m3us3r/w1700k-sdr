# SPDX-License-Identifier: MIT
"""Cross-platform behaviour of init/install.py and init/initkit (Linux, macOS, Windows)."""
import argparse
import importlib.util
import os
from pathlib import Path
import queue
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'init'), str(Path(__file__).resolve().parent)]
from initkit import config, log, provision, session, tftp, uart  # noqa: E402
from initkit.console import StepFailed  # noqa: E402


def _load_install_py():
    spec = importlib.util.spec_from_file_location('init_install_py', ROOT / 'init/install.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ConfigCrossPlatformTest(unittest.TestCase):
    def test_windows_and_macos_defaults_without_geteuid(self):
        with tempfile.TemporaryDirectory() as tmp:
            missing = Path(tmp) / 'install.json'
            for plat in ('win32', 'darwin'):
                with self.subTest(platform=plat), \
                        mock.patch.object(config.sys, 'platform', plat), \
                        mock.patch.object(config, 'os', mock.Mock(spec=['environ', 'name'])):
                    loaded = config.load(missing)
                    self.assertEqual(loaded['uart'], 'auto')
                    self.assertEqual(loaded['stock_transport'], 'serial')

    def test_explicit_install_json_overrides_non_linux_defaults(self):
        with tempfile.TemporaryDirectory() as tmp:
            cfg = Path(tmp) / 'install.json'
            cfg.write_text('{"uart": "COM4", "stock_transport": "tftp"}')
            with mock.patch.object(config.sys, 'platform', 'win32'), \
                    mock.patch.object(config, 'os', mock.Mock(spec=['environ', 'name'])):
                loaded = config.load(cfg)
            self.assertEqual(loaded['uart'], 'COM4')
            self.assertEqual(loaded['stock_transport'], 'tftp')
            self.assertEqual(loaded['stock_port'], 69)


class SessionCrossPlatformTest(unittest.TestCase):
    def test_local_interface_falls_back_to_udp_bind_without_ip_command(self):
        with mock.patch.object(session.shutil, 'which', return_value=None):
            self.assertEqual(session.local_interface('127.0.0.1'), '127.0.0.1')
            # TEST-NET-3 address is not assigned to any local interface.
            self.assertIsNone(session.local_interface('203.0.113.254'))

    def test_resolve_uart_auto_picks_single_usb_port(self):
        ports = [
            ('/dev/ttyS0', 'Built-in serial', False),
            ('COM4', 'CP2102N USB to UART Bridge', True),
        ]
        dev, err = session.resolve_uart('auto', ports=ports)
        self.assertEqual(dev, 'COM4')
        self.assertIsNone(err)

    def test_resolve_uart_auto_reports_zero_and_multiple_ports(self):
        dev, err = session.resolve_uart('auto', ports=[])
        self.assertIsNone(dev)
        self.assertIn('no serial ports detected', err)

        ports = [
            ('/dev/cu.usbserial-1', 'FT232R', True),
            ('/dev/cu.usbserial-2', 'CP2102', True),
        ]
        dev, err = session.resolve_uart('auto', ports=ports)
        self.assertIsNone(dev)
        self.assertIn('multiple serial ports detected', err)
        self.assertIn('/dev/cu.usbserial-1', err)
        self.assertIn('/dev/cu.usbserial-2', err)

    def test_uart_free_works_without_fcntl_or_termios(self):
        fake_serial = mock.MagicMock()
        fake_port = mock.MagicMock()
        fake_serial.Serial.return_value = fake_port
        with mock.patch.dict(sys.modules, {'serial': fake_serial}), \
                mock.patch.object(session, 'fcntl', None), \
                mock.patch.object(session, 'termios', None):
            self.assertIsNone(session.uart_free('COM4'))
        self.assertEqual(fake_port.port, 'COM4')
        fake_port.open.assert_called_once()
        fake_port.close.assert_called_once()

    def test_preflight_resolves_auto_uart_and_lists_available_ports_on_failure(self):
        with tempfile.TemporaryDirectory() as tmp:
            settings = argparse.Namespace(uart='auto', host_ip='127.0.0.1',
                                          device_ip='192.168.1.1', stock_port=7071,
                                          stock_transport='serial', transfer_port=0,
                                          data_dir=Path(tmp))
            ports = [('COM7', 'USB Serial', True)]
            with mock.patch.object(session, 'local_interface', return_value='127.0.0.1'), \
                    mock.patch.object(session, 'port_free', return_value=None), \
                    mock.patch.object(session, 'available_ports', return_value=ports), \
                    mock.patch.object(session, 'uart_free', return_value='Access is denied'):
                with self.assertRaises(SystemExit) as raised:
                    session.preflight(settings)
            self.assertEqual(settings.uart, 'COM7')
            self.assertIn('COM7', str(raised.exception))
            self.assertIn('available: COM7 (USB Serial)', str(raised.exception))

    def test_preflight_defers_network_when_interface_is_down_before_power_on(self):
        with tempfile.TemporaryDirectory() as tmp:
            settings = argparse.Namespace(uart='COM4', host_ip='192.168.1.10',
                                          device_ip='192.168.1.1', stock_port=7071,
                                          stock_transport='serial', transfer_port=7070,
                                          data_dir=Path(tmp))
            with mock.patch.object(session, 'local_interface', return_value=None), \
                    mock.patch.object(session, 'uart_free', return_value=None), \
                    mock.patch('builtins.print') as printed:
                deferred = session.preflight(settings)
            self.assertTrue(deferred)
            said = ' '.join(str(c.args[0]) for c in printed.call_args_list if c.args)
            self.assertIn('not active yet', said)

    def test_deferred_tftp_retries_eaddrnotavail_until_interface_comes_up(self):
        with tempfile.TemporaryDirectory() as tmp:
            attempts = []
            real_serve = tftp.serve

            def flaky_serve(root, address, port, *args, **kwargs):
                attempts.append(len(attempts))
                if len(attempts) < 3:
                    raise OSError(10049, 'Cannot assign requested address')
                return real_serve(root, '127.0.0.1', 0, *args, **kwargs)

            server = tftp.ServerThread(Path(tmp), '192.168.1.10', 7070,
                                       name='tftp-transfer', defer_bind=True)
            with mock.patch.object(tftp, 'serve', side_effect=flaky_serve):
                server.start()
                try:
                    # start() returns immediately while waiting for link up; wait_ready() binds.
                    server.wait_ready(timeout=5.0)
                    self.assertGreaterEqual(len(attempts), 3)
                    self.assertIsNotNone(server.bound)
                finally:
                    server.stop()

    def test_session_wait_for_tftp_raises_step_failed_if_link_never_comes_up(self):
        with tempfile.TemporaryDirectory() as tmp:
            server = tftp.ServerThread(Path(tmp), '203.0.113.254', 7070,
                                       name='tftp-transfer', defer_bind=True)
            server.start()
            try:
                sess = session.Session(None, None, None, Path(tmp), servers=[server])
                with mock.patch('builtins.print'):
                    with self.assertRaisesRegex(StepFailed, '203.0.113.254:7070'):
                        sess.wait_for_tftp('tftp-transfer', timeout=0.1)
            finally:
                server.stop()


class WindowsUartReaderTest(unittest.TestCase):
    """Exercise ConsoleSession's Windows (non-select, non-FIFO) reader path."""

    def test_polling_reader_handles_idle_timeouts_rx_and_tx_without_mkfifo_or_select(self):
        rx_queue = queue.Queue()
        tx_chunks = []

        class FakeWinSerial:
            def __init__(self, **kwargs):
                self.kwargs = kwargs
                self.dtr = True
                self.rts = True
                self.port = None
                self.closed = False

            @property
            def in_waiting(self):
                return 0

            def open(self):
                pass

            def close(self):
                self.closed = True

            def flush(self):
                pass

            def write(self, data):
                tx_chunks.append(bytes(data))
                return len(data)

            def read(self, size):
                try:
                    return rx_queue.get(timeout=self.kwargs['timeout'])
                except queue.Empty:
                    return b''

        fake_mod = mock.Mock(Serial=FakeWinSerial)
        events = []
        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.dict(sys.modules, {'serial': fake_mod}), \
                mock.patch.object(uart, 'fcntl', None), \
                mock.patch.object(uart, 'termios', None), \
                mock.patch.object(uart.sys, 'platform', 'win32'), \
                mock.patch.object(uart, 'KEY_INTERVAL', 0.02):
            sess = uart.ConsoleSession('COM4', Path(tmp),
                                       lambda kind, **fields: events.append((kind, fields)))
            sess.open()
            try:
                self.assertIsNone(sess.control)
                self.assertFalse(sess.fifo.exists())
                # Let an idle timeout cycle happen: must NOT fail as disconnect.
                time.sleep(0.06)
                sess.check()
                # Deliver boot countdown -> catcher should interrupt and verify.
                rx_queue.put(b'Hit any key to stop autoboot: 4\r\n')
                self.assertTrue(sess.wait(lambda: sess.catcher.state == 'interrupting', 1.0,
                                          'interrupting'))
                rx_queue.put(b'\r\nECNT> ')
                self.assertTrue(sess.wait(lambda: sess.catcher.state == 'verifying', 1.0,
                                          'verifying'))
                token = sess.catcher.token
                rx_queue.put(b'\r\n' + token + b'\r\nECNT> ')
                self.assertEqual(sess.wait_for_catch(1.5), 'confirmed')
                self.assertTrue(tx_chunks)
                self.assertIn(b'ECNT>', (Path(tmp) / 'rx.bin').read_bytes())
            finally:
                sess.close()


class TftpAndLogWindowsTest(unittest.TestCase):
    def test_prioritize_tolerates_missing_os_nice(self):
        lines = []
        fake_os = mock.Mock(spec=[])        # neither sched_setscheduler nor nice
        with mock.patch.object(tftp, 'os', fake_os):
            tftp.prioritize(lines.append)
        self.assertTrue(lines and 'left at default' in lines[0], lines)

    def test_private_file_uses_o_binary_when_present(self):
        with tempfile.TemporaryDirectory() as tmp:
            target = Path(tmp) / 'secret'
            real_open = os.open
            seen_flags = []

            def spy_open(path, flags, mode=0o777):
                seen_flags.append(flags)
                return real_open(path, flags & ~0x8000, mode)

            with mock.patch.object(log.os, 'O_BINARY', 0x8000, create=True), \
                    mock.patch.object(log.os, 'open', side_effect=spy_open):
                log.private_file(target, b'line1\nline2\n')
            self.assertTrue(seen_flags and (seen_flags[0] & 0x8000))
            self.assertEqual(target.read_bytes(), b'line1\nline2\n')


class ProvisionCrossPlatformTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-prov-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.unit = self.tmp / 'unit'
        self.unit.mkdir()
        self.generic = self.tmp / 'generic.squashfs'
        self.generic.write_bytes(b'hsqs' + b'\x00' * 128)
        self.dropbear_key = provision._wire(b'ssh-ed25519', b'\x11' * 64)
        self.pub_key = b'ssh-ed25519 ' + provision.base64.b64encode(
            provision._wire(b'ssh-ed25519', b'\x22' * 32)) + b'\n'

    def test_mksquashfs_args_handles_4_6_and_4_5(self):
        with mock.patch.dict(provision._MKSQUASHFS_HELP, {}, clear=True):
            with mock.patch.object(provision.subprocess, 'run',
                                   return_value=mock.Mock(stdout='-repro-time -exit-on-error',
                                                          stderr='')):
                opts, env = provision._mksquashfs_args('/fake/mksquashfs46')
            self.assertIn('-repro-time', opts)
            self.assertIn('-exit-on-error', opts)
            self.assertNotIn('SOURCE_DATE_EPOCH', env)

            with mock.patch.object(provision.subprocess, 'run',
                                   return_value=mock.Mock(stdout='-mkfs-time -all-time -exit-on-error',
                                                          stderr='')):
                opts, env = provision._mksquashfs_args('/fake/mksquashfs45')
            self.assertNotIn('-repro-time', opts)
            self.assertIn('-mkfs-time', opts)
            self.assertIn('-all-time', opts)
            self.assertNotIn('SOURCE_DATE_EPOCH', env)

            with mock.patch.object(provision.subprocess, 'run',
                                   return_value=mock.Mock(stdout='usage', stderr='')):
                opts, env = provision._mksquashfs_args('/fake/mksquashfs_old')
            self.assertNotIn('-mkfs-time', opts)
            self.assertEqual(env['SOURCE_DATE_EPOCH'], '0')

    @unittest.skipUnless(os.name == 'posix', 'stand-in container tool is a shell script')
    def test_container_fallback_stages_files_and_writes_rootfs(self):
        bin_dir = self.tmp / 'bin'
        bin_dir.mkdir()
        record = self.tmp / 'docker.log'
        docker = bin_dir / 'docker'
        docker.write_text(
            '#!/bin/sh\n'
            f'echo "$*" >> "{record}"\n'
            'if [ "$1" = "image" ] && [ "$2" = "inspect" ]; then exit 0; fi\n'
            'if [ "$1" = "run" ]; then\n'
            '  for arg in "$@"; do\n'
            '    case "$arg" in\n'
            '      *:/work/prov)\n'
            '        hostdir="${arg%%:/work/prov}"\n'
            '        test -f "$hostdir/generic.squashfs" || exit 11\n'
            '        test -f "$hostdir/manifest.json" || exit 12\n'
            '        test -f "$hostdir/repack.py" || exit 13\n'
            '        printf "hsqsFAKEIMAGE" > "$hostdir/rootfs.squashfs"\n'
            '        exit 0\n'
            '      ;;\n'
            '    esac\n'
            '  done\n'
            '  exit 14\n'
            'fi\n'
            'exit 0\n'
        )
        docker.chmod(0o755)
        with mock.patch.object(provision, '_find_native_tools', return_value=None), \
                mock.patch.dict(os.environ, {'PATH': f'{bin_dir}{os.pathsep}{os.environ["PATH"]}',
                                             'W1700K_CONTAINER_ENGINE': 'docker'}):
            out = provision.build(self.unit, self.pub_key, self.dropbear_key,
                                  generic=self.generic, tools=self.tmp / 'no-tools')
        self.assertEqual(out, self.unit / 'rootfs.squashfs')
        self.assertEqual(out.read_bytes(), b'hsqsFAKEIMAGE')
        calls = record.read_text().splitlines()
        self.assertTrue(calls[0].startswith('image inspect w1700k-sdr-build:'))
        self.assertIn('python3 /work/prov/repack.py', calls[1])

    def test_missing_tools_and_no_container_raises_clear_error(self):
        with mock.patch.object(provision, '_find_native_tools', return_value=None), \
                mock.patch.object(provision, '_container_engine', return_value=None):
            with self.assertRaisesRegex(provision.ProvisionError, 'unsquashfs/mksquashfs not found'):
                provision.build(self.unit, self.pub_key, self.dropbear_key,
                                generic=self.generic, tools=self.tmp / 'no-tools')


class InstallPyCliTest(unittest.TestCase):
    def test_install_py_has_pep723_and_list_ports(self):
        text = (ROOT / 'init/install.py').read_text()
        self.assertTrue(text.startswith('#!/usr/bin/env -S uv run --script\n'))
        self.assertIn('"pyserial>=3.5"', text)
        mod = _load_install_py()
        with mock.patch.object(mod.session, 'available_ports',
                               return_value=[('COM4', 'USB-UART', True)]), \
                mock.patch('builtins.print') as printed:
            self.assertEqual(mod.main(['--list-ports']), 0)
        printed.assert_called_once_with('COM4\tUSB-UART [USB]')

    def test_flash_py_and_export_ip_known_hosts(self):
        from initkit import remote
        text = (ROOT / 'init/flash.py').read_text()
        self.assertTrue(text.startswith('#!/usr/bin/env -S uv run --script\n'))
        self.assertIn('"pyserial>=3.5"', text)
        with tempfile.TemporaryDirectory() as tmp:
            unit = Path(tmp)
            db_key = provision._wire(b'ssh-ed25519', b'\x33' * 64)
            (unit / provision.HOST_KEY).write_bytes(db_key)
            pub = provision.host_public_key(db_key).decode()
            provision.write_known_hosts(unit, pub, ('192.168.1.1', '10.77.0.1'))
            lines = (unit / provision.KNOWN_HOSTS).read_text().splitlines()
            self.assertEqual(lines, [f'192.168.1.1 {pub}', f'10.77.0.1 {pub}'])
            # Pre-existing unit directory with only 192.168.1.1 gets 10.77.0.1 added automatically.
            (unit / provision.KNOWN_HOSTS).write_text(f'192.168.1.1 {pub}\n')
            settings = argparse.Namespace(device_ip='10.77.0.1')
            remote.Link(settings, unit)
            self.assertIn(f'10.77.0.1 {pub}', (unit / provision.KNOWN_HOSTS).read_text().splitlines())


if __name__ == '__main__':
    unittest.main()


class InstallPeripheralOptInTest(unittest.TestCase):
    def test_install_cli_accepts_enable_ble_and_gps(self):
        script = (ROOT / 'init/install.py').read_text()
        self.assertIn('--enable-ble', script)
        self.assertIn('--enable-gps', script)
        legacy = (ROOT / 'init/install').read_text()
        self.assertIn('--enable-ble', legacy)
        self.assertIn('--enable-gps', legacy)

    def test_enable_peripherals_runs_keep_and_reboots(self):
        from initkit import steps

        calls = []
        fake_session = mock.MagicMock()
        with mock.patch.object(steps, 'command', side_effect=lambda c, cmd, **kw: calls.append(cmd)), \
             mock.patch.object(steps.unit, 'boot_linux', return_value='W1700K_BOOT_READY') as boot:
            res = steps.enable_peripherals(fake_session, enable_ble=True, enable_gps=True)
        self.assertEqual(calls, ['/usr/sbin/w1700k-efr32 on --keep', '/usr/sbin/w1700k-gps on --keep'])
        boot.assert_called_once_with(fake_session.console, fake_session.log, 'reboot')
        self.assertEqual(res, 'W1700K_BOOT_READY')

    def test_enable_peripherals_noop_when_both_false(self):
        from initkit import steps

        fake_session = mock.MagicMock()
        with mock.patch.object(steps, 'command') as cmd, \
             mock.patch.object(steps.unit, 'boot_linux') as boot:
            res = steps.enable_peripherals(fake_session, enable_ble=False, enable_gps=False)
        self.assertIsNone(res)
        cmd.assert_not_called()
        boot.assert_not_called()
