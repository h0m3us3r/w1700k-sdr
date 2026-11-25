# SPDX-License-Identifier: MIT
"""Installation and updates, run end to end against a simulated unit."""
import argparse
import contextlib
from pathlib import Path
import re
import shutil
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'init'), str(Path(__file__).resolve().parent)]
from initkit import backup, config, install, layout, provision, session, stock, update  # noqa: E402
from initkit import nand as parts  # noqa: E402
from initkit.config import partitions  # noqa: E402
from initkit.console import StepFailed  # noqa: E402
from initkit.log import RunLog  # noqa: E402
import init_fake_unit as fake  # noqa: E402

DUMP_BYTES = 0x420000
KV, LV = partitions.NANDS


class Bench(unittest.TestCase):
    """A data directory, built images and a simulated unit wired into the tools."""

    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.work = Path(work.name)
        images = self.work / 'images'
        images.mkdir()
        paths = {}
        for name, marker, size in (('LOADER', 'loader', 0x33e44), ('DUMPER', 'dumper', 0x2b000),
                                   ('SYSTEM_FIT', 'system', 0x90000),
                                   ('RECOVERY_FIT', 'recovery', 0xa0000),
                                   ('ROOTFS', 'hsqs', 0x30000)):
            paths[name] = images / name.lower()
            paths[name].write_bytes(fake.fit(marker, size))
        for nand in partitions.NANDS:
            (images / nand.durable_image).write_bytes(fake.fit(f'ubifs-{nand.name}', 0x20000))
        paths['IMAGES'] = images
        paths['DURABLES'] = tuple(images / nand.durable_image for nand in partitions.NANDS)
        for patcher in (mock.patch.multiple(config, **paths),
                        mock.patch.object(backup, 'DUMP_BYTES', DUMP_BYTES),
                        mock.patch('builtins.print')):
            patcher.start()
            self.addCleanup(patcher.stop)
        self.settings = argparse.Namespace(uart='/dev/null', host_ip='192.168.1.10',
                                           device_ip='192.168.1.1', stock_port=7071,
                                           stock_transport='tftp',
                                           transfer_port=7070, data_dir=self.work / 'data')
        self.unit_root = self.work / 'unit-root.squashfs'
        self.unit_root.write_bytes(fake.fit('hsqs-unit', 0x31000))
        self.unit = None

    def make_unit(self, **options):
        served = self.work / 'served'
        served.mkdir(exist_ok=True)
        self.unit = fake.FakeUnit(served, **options)
        return self.unit

    @contextlib.contextmanager
    def open_session(self, settings, tool, write=False, passive=False):
        log = RunLog(settings.data_dir, tool)
        self.unit.allow_mutating = write
        try:
            yield session.Session(settings, log, self.unit, self.unit.served)
        finally:
            log.close()

    def install(self, **options):
        key = 'ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA=='
        with mock.patch.object(install, 'open_session', self.open_session), \
                mock.patch.object(provision, 'authorized_key', return_value=key.encode()), \
                mock.patch.object(provision, 'provision', return_value=(self.unit_root, key)):
            return install.run(self.settings, **options)

    def flash(self, **options):
        with mock.patch.object(update, 'open_session', self.open_session), \
                mock.patch.object(provision, 'provision',
                                  return_value=(self.unit_root, 'ssh-ed25519 AAAA')):
            return update.run(self.settings, **options)

    def commands(self, state=None):
        return [line for at, line in self.unit.log if state is None or at == state]

    def index(self, pattern):
        for number, (_, line) in enumerate(self.unit.log):
            if re.search(pattern, line):
                return number
        self.fail(f'no command matches {pattern!r}')


class Port(Bench):
    """Which of U-Boot's Ethernet devices a transfer goes by is the board's (platform/boards.py),
    made the active device before the first transfer of each of our U-Boots: a W1701K's ports
    are on the SoC's SerDes, where the other boards send through its switch, and the dumper that
    could only use the switch read a W1701K's NAND and could not send it."""

    def chosen(self, state, transfer):
        """The device made active in `state`, which must be before its first `transfer` there."""
        lines = self.commands(state)
        first = next(number for number, line in enumerate(lines) if line.startswith(transfer))
        made = [(number, line) for number, line in enumerate(lines) if 'setenv ethact ' in line]
        self.assertTrue(made, f'no device was chosen at the {state}')
        self.assertLess(made[0][0], first, f'chosen after the first {transfer}')
        for _, line in made:
            self.assertRegex(line, r'^setenv ethact \S+; setenv ethrotate no$',
                             'and U-Boot is never left to go round the others')
        devices = {line.split()[2].rstrip(';') for _, line in made}
        self.assertEqual(len(devices), 1)
        return devices.pop()

    def test_a_w1700k_sends_by_the_switch(self):
        self.make_unit()
        self.assertEqual(self.install(), 0)
        self.assertEqual(self.chosen('dumper', 'tftpput'), 'airoha-gdm1')
        self.assertEqual(self.chosen('loader', 'tftpboot'), 'airoha-gdm1')

    def test_a_w1701k_sends_by_the_port_stock_started(self):
        self.make_unit(serial='W1701KTEST0001')
        self.assertEqual(self.install(), 0)
        self.assertEqual(self.chosen('dumper', 'tftpput'), 'airoha-gdm4')
        self.assertEqual(self.chosen('loader', 'tftpboot'), 'airoha-gdm4')
        self.assertIn('run board_id', self.commands('loader'), 'the loader is asked its name for the unit')

    def test_an_update_asks_the_loader_too(self):
        for serial, device in (('W1700KTEST0001', 'airoha-gdm1'), ('XR1710GTEST0001', 'airoha-gdm1'),
                               ('W1701KTEST0001', 'airoha-gdm4'), ('ZZ9000TEST0001', 'airoha-gdm1')):
            with self.subTest(serial=serial):
                self.settings.data_dir = self.work / serial     # a run's log is named by the second
                self.make_unit(installed=True, serial=serial)
                self.assertEqual(self.flash(fit=True), 0)
                self.assertEqual(self.chosen('loader', 'tftpboot'), device)

    def test_a_loader_that_names_no_board_is_sent_to_by_the_switch(self):
        """One from before boards were told apart has no `board_id`, and ran on the W1700K alone."""
        self.make_unit(installed=True, names_boards=False)
        self.assertEqual(self.flash(fit=True), 0)
        self.assertEqual(self.chosen('loader', 'tftpboot'), 'airoha-gdm1')

    def test_the_recovery_system_is_started_with_the_boards_own_tree(self):
        """The recovery FIT carries each board's device tree; the tool starts the one the loader
        would, by its name for the unit."""
        for serial, conf in (('W1700KTEST0001', 'conf-sdr'), ('XR1710GTEST0001', 'conf-sdr'),
                             ('W1701KTEST0001', 'conf-w1701k'), ('ZZ9000TEST0001', 'conf-sdr')):
            with self.subTest(serial=serial):
                self.settings.data_dir = self.work / ('recovery-' + serial)
                self.make_unit(installed=True, serial=serial)
                self.assertEqual(self.flash(recovery=True), 0)
                started = [line for line in self.commands('loader') if line.startswith('bootm ')]
                self.assertEqual(len(started), 1)
                self.assertTrue(started[0].endswith('#' + conf), started[0])
                self.assertEqual(self.chosen('loader', 'tftpboot'), 'airoha-gdm4' if conf == 'conf-w1701k' else 'airoha-gdm1')

    def test_the_table_has_a_device_for_every_board_and_for_none(self):
        sys.path.insert(0, str(ROOT / 'platform'))
        import boards
        self.assertEqual({board.key: board.uboot_port for board in boards.ALL},
                         {'w1700k': 'airoha-gdm1', 'xr1710g': 'airoha-gdm1', 'w1701k': 'airoha-gdm4'})
        self.assertEqual(boards.uboot_port(boards.UNKNOWN), 'airoha-gdm1')
        self.assertEqual(boards.uboot_port('a-board-a-newer-loader-names'), 'airoha-gdm1')


class Install(Bench):
    def test_a_stock_unit_is_backed_up_and_installed(self):
        unit = self.make_unit()
        self.assertEqual(self.install(), 0)
        serial = 'W1700KTEST0001'
        backup_file = config.unit_dir(self.settings.data_dir, serial) / backup.BACKUP_NAME
        self.assertEqual(backup_file.stat().st_size, DUMP_BYTES)
        self.assertEqual(backup.serial_in_backup(backup_file), serial)
        extent = layout.loader_extent(config.LOADER.stat().st_size)
        self.assertEqual(unit.loader_slot, config.LOADER.read_bytes() +
                         b'\xff' * (extent - config.LOADER.stat().st_size))
        self.assertEqual(unit.saved['bootcmd'], layout.stock_bootcmd(extent))
        self.assertEqual(unit.saved['bootcmd_orig'], fake.STOCK_BOOTCMD)
        self.assertEqual(unit.ubi['system']['fit'], config.SYSTEM_FIT.read_bytes())
        self.assertEqual(unit.ubi['system']['rootfs'], self.unit_root.read_bytes())
        self.assertEqual(unit.ubi['durable']['durable'], config.durable(KV).read_bytes())
        self.assertEqual(unit.state, 'linux')

    def test_an_untested_nand_stops_before_the_backup(self):
        unit = self.make_unit(part=LV)
        with self.assertRaises(StepFailed) as raised:
            self.install()
        message = str(raised.exception)
        for line in ('UNTESTED NAND IC DETECTED!', 'PLEASE SEND RAW NAND DUMP TO MAINTAINERS.',
                     'Restart with --i-dont-care-about-nand-corruption to continue at your '
                     'own risk.', 'W25N04LV (ID ef 8b 23)', 'init/rawdump'):
            self.assertIn(line, message)
        self.assertFalse(any(line.startswith(('mtd read', 'md.b', 'tftpput', 'flash',
                                              'saveenv', 'mtd erase', 'ubi '))
                             for line in self.commands()))
        self.assertEqual(unit.saved.get('bootcmd'), fake.STOCK_BOOTCMD)

    def test_an_install_with_no_login_key_needs_no_key_and_says_how_the_unit_gets_one(self):
        self.make_unit()
        key = 'ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIA=='
        with mock.patch.object(install, 'open_session', self.open_session), \
                mock.patch.object(provision, 'authorized_key', side_effect=provision.ProvisionError('no key')), \
                mock.patch.object(provision, 'provision', return_value=(self.unit_root, key)) as provisioned, \
                mock.patch('builtins.print') as printed:
            self.assertEqual(install.run(self.settings, no_login_key=True), 0)
        self.assertTrue(provisioned.call_args.kwargs['no_login_key'])
        said = ' '.join(str(call.args[0]) for call in printed.call_args_list if call.args)
        self.assertIn('It has no login key: give it one with its reset button (init/key)', said)
        self.assertNotIn('Log in with', said)

    def test_the_flag_installs_on_an_untested_nand_with_its_own_layout(self):
        unit = self.make_unit(part=LV)
        self.assertEqual(self.install(accept_untested=True), 0)
        self.assertEqual(unit.ubi['durable']['durable'], config.durable(LV).read_bytes())
        self.assertNotEqual(config.durable(LV).read_bytes(), config.durable(KV).read_bytes())
        sizes = {name: int(size, 16) for name, size, *_ in unit.created['system']}
        self.assertEqual(sizes['fit'], 64 * LV.leb)
        self.assertEqual(sizes['rootfs'], 30 * LV.leb)
        self.assertEqual(unit.state, 'linux')

    def test_a_pool_stock_does_not_share_stops_the_flagged_install(self):
        unit = self.make_unit(part=LV, stock_pool=165)
        with self.assertRaisesRegex(StepFailed, 'pool of 165 blocks and ours computes 163'):
            self.install(accept_untested=True)
        self.assertFalse(any(line.startswith(('tftpput', 'flash', 'saveenv', 'mtd erase'))
                             for line in self.commands()))
        self.assertEqual(unit.saved.get('bootcmd'), fake.STOCK_BOOTCMD)

    def test_a_unit_at_the_stock_prompt_is_reset_so_stock_reports_its_pool(self):
        unit = self.make_unit()
        unit.boot_stock()
        unit.buffer = ''
        self.install(backup_only=True)
        self.assertEqual(self.commands()[:2], ['<ctrl-c>', 'reset'])

    def test_a_backup_of_an_untested_nand_needs_no_flag(self):
        self.make_unit(part=LV)
        self.assertEqual(self.install(backup_only=True), 0)
        self.assertTrue(any(line.startswith('tftpput') for line in self.commands()))
        self.assertFalse(any(line.startswith(('flash ', 'saveenv', 'mtd erase', 'ubi '))
                             for line in self.commands()))

    def test_an_unsupported_nand_is_refused_even_with_the_flag(self):
        other = partitions.Nand('MX35LF4GE4AD', bytes.fromhex('c23703'), 0x1000, 128,
                                0x40000, tested=False)
        self.make_unit(part=other)
        with self.assertRaisesRegex(StepFailed, 'UNSUPPORTED NAND IC: ID c2 37 03'):
            self.install(accept_untested=True)
        self.assertFalse(any(line.startswith(('tftpput', 'flash', 'saveenv'))
                             for line in self.commands()))

    def test_the_order_keeps_the_unit_recoverable(self):
        self.make_unit()
        self.install()
        dump = self.index(r'^tftpput ')
        first_write = min(self.index(r'^flash erase'), self.index(r'^mtd erase'))
        self.assertLess(dump, first_write, 'the backup comes before any write')
        self.assertLess(self.index(r'^cmp\.b '), self.index(r'^saveenv'))
        readback_boot = next(number for number, (at, line) in enumerate(self.unit.log)
                             if at == 'stock' and line == f'bootm {layout.READBACK:#x}')
        self.assertLess(readback_boot, self.index(r'^saveenv'),
                        'the slot copy boots before stock is told to boot it')

    def test_only_project_partitions_are_erased(self):
        self.make_unit()
        self.install()
        erased = {}
        for partition, offset, length in self.unit.erased:
            erased[partition] = erased.get(partition, 0) + length
        self.assertEqual(erased, {'loader-b': 0xc0000, 'system': 0x2300000, 'durable': 0x1c00000})
        stock_writes = [line for line in self.commands('stock')
                        if line.startswith(('flash write', 'flash erase'))]
        self.assertTrue(all(' 0x600000 ' in line for line in stock_writes))

    def test_a_chip_the_dumper_cannot_translate_stops_before_anything(self):
        unit = self.make_unit(translation='none')
        with self.assertRaisesRegex(StepFailed, 'bad-block tables'):
            self.install()
        self.assertFalse(any(line.startswith(('md.b', 'tftpput', 'flash', 'saveenv'))
                             for line in self.commands()))
        self.assertEqual(unit.saved.get('bootcmd'), fake.STOCK_BOOTCMD)

    def test_the_backup_is_read_corrected_and_translated(self):
        self.make_unit()
        self.install()
        reads = [line for line in self.commands('dumper') if line.startswith('mtd read')]
        self.assertTrue(reads and all(line.startswith('mtd read.dontskipbad spi-nand0 ')
                                      for line in reads), reads)
        self.assertEqual(reads[-1].split()[4:], ['0', f'{DUMP_BYTES:#x}'])

    def test_the_console_is_woken_with_ctrl_c_never_an_empty_line(self):
        # An empty line at a U-Boot prompt repeats the previous command.
        self.make_unit()
        self.install()
        lines = [line for _, line in self.unit.log]
        self.assertEqual(lines[0], '<ctrl-c>')
        self.assertNotIn('', lines)

    def test_an_existing_backup_is_kept(self):
        directory = config.unit_dir(self.settings.data_dir, 'W1700KTEST0001')
        directory.mkdir(parents=True)
        existing = bytearray(DUMP_BYTES)
        existing[0x400000:0x400000 + len(fake.IDENTITY)] = fake.IDENTITY
        existing[0x405000:0x405000 + len(fake.CALIBRATION)] = fake.CALIBRATION
        (directory / backup.BACKUP_NAME).write_bytes(bytes(existing))
        self.make_unit()
        self.install()
        self.assertFalse(any(line.startswith('tftpput') for line in self.commands()))
        self.assertEqual((directory / backup.EEPROM_NAME).read_bytes()[:len(fake.CALIBRATION)],
                         fake.CALIBRATION)

    def test_backup_only_writes_nothing(self):
        self.make_unit()
        self.assertEqual(self.install(backup_only=True), 0)
        self.assertFalse(any(line.startswith(('flash ', 'saveenv', 'mtd erase', 'ubi '))
                             for line in self.commands()))

    def test_the_wrong_unit_is_refused_before_any_write(self):
        self.make_unit()
        with self.assertRaisesRegex(StepFailed, 'not W1700KOTHER'):
            self.install(expect_serial='W1700KOTHER')
        self.assertFalse(any(line.startswith(('flash ', 'saveenv', 'tftpput'))
                             for line in self.commands()))

    def test_an_installed_unit_needs_force(self):
        self.make_unit(installed=True)
        with self.assertRaisesRegex(StepFailed, 'already boots our loader'):
            self.install()


class StockTransport(Bench):
    """How the first image reaches stock U-Boot: its TFTP client, or `loadb`."""

    def serial(self, **options):
        self.settings.stock_transport = 'serial'
        return self.make_unit(**options)

    def untouched(self, unit):
        self.assertFalse(any(line.startswith(('flash', 'saveenv', 'mtd', 'bootm'))
                             for line in self.commands()))
        self.assertEqual(unit.saved.get('bootcmd'), fake.STOCK_BOOTCMD)

    def test_tftp_is_the_default(self):
        self.assertEqual(config.DEFAULTS['stock_transport'], 'tftp')
        self.make_unit()
        self.install()
        self.assertTrue(any(line.startswith('tftpboot ') for line in self.commands('stock')))
        self.assertFalse(any(line.startswith('loadb') for line in self.commands()))

    def test_over_serial_a_unit_is_installed_and_stock_fetches_nothing(self):
        unit = self.serial()
        self.assertEqual(self.install(), 0)
        stock_commands = self.commands('stock')
        self.assertIn(f'loadb {stock.STAGE_ADDRESS:#x}', stock_commands)
        self.assertFalse(any(line.startswith(('tftpboot', 'setenv serverip', 'setenv ipaddr'))
                             for line in stock_commands), stock_commands)
        self.assertEqual(unit.state, 'linux')

    def test_over_serial_the_image_is_still_checked_in_ram_before_it_is_booted(self):
        self.serial()
        self.install()
        order = [self.index(pattern) for pattern in (r'^loadb ', r'^crc32 0x89000000 ',
                                                     r'^iminfo 0x89000000', r'^bootm ')]
        self.assertEqual(order, sorted(order))

    def test_a_loader_update_goes_over_serial_too(self):
        unit = self.serial(installed=True)
        self.flash(loader=True)
        self.assertIn(f'loadb {stock.STAGE_ADDRESS:#x}', self.commands('stock'))
        self.assertFalse(any(line.startswith('tftpboot') for line in self.commands('stock')))
        self.assertTrue(unit.loader_slot.startswith(config.LOADER.read_bytes()))

    def test_an_image_kermit_let_through_wrong_is_caught_by_the_crc(self):
        unit = self.serial(line='corrupting')
        with self.assertRaisesRegex(StepFailed, 'corrupt in RAM'):
            self.install()
        self.untouched(unit)

    def test_a_size_stock_reports_wrong_stops_the_run(self):
        unit = self.serial(line='short')
        with self.assertRaisesRegex(StepFailed, 'not 176128 bytes'):
            self.install()
        self.untouched(unit)

    def test_a_line_that_carries_nothing_stops_the_run_and_frees_the_prompt(self):
        unit = self.serial(line='dead')
        with mock.patch.object(stock, 'PACKET_SECONDS', 0.002), \
                mock.patch.object(stock, 'PACKET_TRIES', 3), \
                self.assertRaisesRegex(StepFailed, 'did not go over the serial line.*'
                                                   '--stock-transport tftp'):
            self.install()
        # Ctrl-C, so stock is back at its prompt and not waiting for a packet.
        self.assertEqual(self.commands('stock')[-2:], [f'loadb {stock.STAGE_ADDRESS:#x}',
                                                       '<ctrl-c>'])
        self.untouched(unit)

    def test_a_stock_loader_without_loadb_says_to_use_tftp(self):
        unit = self.serial(loadb=False)
        with self.assertRaisesRegex(StepFailed, 'did not start `loadb`.*--stock-transport tftp'):
            self.install()
        self.untouched(unit)

    def test_a_tftp_piece_that_does_not_arrive_names_the_serial_way(self):
        self.make_unit()
        with mock.patch.object(stock, 'split', return_value=[('missing.p00', 100)]), \
                self.assertRaisesRegex(StepFailed, '--stock-transport serial'):
            self.install()


class Listeners(unittest.TestCase):
    """With the serial transport the tools listen for stock U-Boot nowhere."""

    def settings(self, transport):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        return argparse.Namespace(uart='/dev/null', host_ip='192.0.2.1',
                                  device_ip='192.0.2.2', stock_port=69, transfer_port=7070,
                                  stock_transport=transport, data_dir=Path(work.name))

    def test_only_tftp_needs_the_stock_port(self):
        for transport, ports in (('tftp', [69, 7070]), ('serial', [7070])):
            with self.subTest(transport):
                asked = []
                with mock.patch.object(session, 'local_interface', return_value='eth0'), \
                        mock.patch.object(session, 'uart_free', return_value=None), \
                        mock.patch.object(session, 'port_free',
                                          side_effect=lambda address, port: asked.append(port)):
                    session.preflight(self.settings(transport))
                self.assertEqual(asked, ports)

    def test_only_tftp_starts_a_server_for_stock(self):
        for transport, names in (('tftp', ['tftp-stock', 'tftp-transfer']),
                                 ('serial', ['tftp-transfer'])):
            with self.subTest(transport):
                started = []

                class Server:
                    def __init__(self, root, address, port, **options):
                        self.name = options['name']

                    def start(self):
                        started.append(self.name)

                    def stop(self):
                        pass

                console = mock.Mock()
                with mock.patch.object(session, 'preflight'), \
                        mock.patch.object(session.tftp, 'ServerThread', Server), \
                        mock.patch.object(session.uart, 'ConsoleSession', return_value=console), \
                        mock.patch('builtins.print'), \
                        session.open_session(self.settings(transport), 'test'):
                    pass
                self.assertEqual(started, names)

    def test_the_setting_is_one_of_the_two(self):
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / 'install.json'
            path.write_text('{"stock_transport": "serial"}')
            self.assertEqual(config.load(path)['stock_transport'], 'serial')
            path.write_text('{"stock_transport": "xmodem"}')
            with self.assertRaisesRegex(SystemExit, 'stock_transport is "tftp" or "serial"'):
                config.load(path)

    def test_every_console_tool_offers_the_flag(self):
        for tool in ('install', 'flash', 'restore', 'rawdump'):
            with self.subTest(tool):
                self.assertIn('config.add_arguments', (ROOT / 'init' / tool).read_text())


class Flash(Bench):
    def test_a_system_update_from_linux(self):
        unit = self.make_unit(installed=True)
        unit.state = 'linux'
        config.unit_dir(self.settings.data_dir, 'W1700KTEST0001').mkdir(parents=True)
        self.assertEqual(self.flash(fit=True, rootfs=True), 0)
        self.assertEqual(unit.ubi['system']['fit'], config.SYSTEM_FIT.read_bytes())
        self.assertEqual(unit.ubi['system']['rootfs'], self.unit_root.read_bytes())
        self.assertNotIn('saveenv', self.commands())
        self.assertFalse(any(line.startswith(('flash ', 'mtd erase')) for line in self.commands()))
        self.assertEqual(unit.state, 'linux')

    def test_a_current_volume_is_not_rewritten(self):
        unit = self.make_unit(installed=True)
        unit.ubi['system']['fit'] = config.SYSTEM_FIT.read_bytes()
        unit.state = 'loader'
        self.flash(fit=True)
        self.assertFalse(any(line.startswith('ubi write') for line in self.commands()))

    def test_a_loader_update_rewrites_the_slot_and_keeps_bootcmd(self):
        unit = self.make_unit(installed=True)
        unit.state = 'stock'
        self.flash(loader=True, boot=False)
        self.assertTrue(unit.loader_slot.startswith(config.LOADER.read_bytes()))
        self.assertNotIn('saveenv', self.commands())
        self.assertEqual(unit.state, 'loader')

    def test_recovery_boots_from_ram_without_writing(self):
        unit = self.make_unit(installed=True)
        unit.state = 'linux'
        self.flash(recovery=True)
        self.assertFalse(any(re.match(r'(ubi (write|create)|mtd erase|flash (erase|write)|saveenv)',
                                      line) for line in self.commands()))
        self.assertIn(f"setenv bootargs '{layout.recovery_bootargs()}'", self.commands())
        self.assertEqual(unit.state, 'linux')

    def durable_for(self, nand):
        unit = self.make_unit(installed=True, part=nand)
        unit.state = 'loader'
        self.flash(durable=True, boot=False)
        self.assertEqual(unit.ubi['durable']['durable'], config.durable(nand).read_bytes())

    def test_durable_storage_gets_the_w25n04kv_image(self):
        self.durable_for(KV)

    def test_durable_storage_gets_the_w25n04lv_image(self):
        self.durable_for(LV)

    # The layout upstream had until November 2026: a 2 MiB loader, `system` a megabyte further
    # up, `durable` reaching into stock's second slot, and the rest of the chip as `scratch`.
    OLDER = {'bootloader': (0x00000000, 0x00200000), 'uenv': (0x00200000, 0x00200000),
             'calibration': (0x00400000, 0x00200000), 'loader': (0x00600000, 0x00200000),
             'system': (0x00800000, 0x03000000), 'durable': (0x03800000, 0x02000000),
             'scratch': (0x05800000, 0x16600000), 'reserved-bmt': (0x1be00000, 0x04200000)}
    WRITES = r'(ubi (write|create)|mtd erase|flash (erase|write)|saveenv)'

    def test_a_unit_laid_out_by_an_older_version_is_told_so_before_anything_is_written(self):
        """Over the serial console, as over the network: every kind of update stops at the
        loader's own list of partitions and says how such a unit is moved."""
        for what in ({'fit': True, 'rootfs': True}, {'fit': True}, {'rootfs': True}, {'durable': True},
                     {'loader': True}):
            for state in ('linux', 'loader', 'stock'):
                with self.subTest(what=what, state=state):
                    # A run's log is named by the second: each run here gets its own place.
                    self.settings.data_dir = self.work / f'data-{"-".join(what)}-{state}'
                    config.unit_dir(self.settings.data_dir, 'W1700KTEST0001').mkdir(parents=True)
                    unit = self.make_unit(installed=True, layout=self.OLDER)
                    unit.state = state
                    with self.assertRaisesRegex(StepFailed, r'not laid out as these images expect \(durable, loader, '
                                                            r'loader-b, scratch, stock, system\).*init/install --force'
                                                            r'.*Nothing was written.*power cycle'):
                        self.flash(**what)
                    self.assertFalse(any(re.match(self.WRITES, line) for line in self.commands()))

    def test_the_layout_is_read_before_the_loader_is_replaced(self):
        unit = self.make_unit(installed=True)
        unit.state = 'linux'
        self.flash(loader=True, boot=False)
        self.assertLess(self.index(r'^mtd list$'), self.index(r'^flash erase '))

    def test_a_unit_laid_out_as_the_build_expects_is_updated(self):
        unit = self.make_unit(installed=True)
        unit.state = 'loader'
        self.flash(fit=True)
        self.assertIn('mtd list', self.commands('loader'))
        self.assertEqual(unit.ubi['system']['fit'], config.SYSTEM_FIT.read_bytes())

    def test_recovery_reads_no_layout(self):
        """It writes nothing and attaches no flash, and is how a unit in any state is looked at."""
        unit = self.make_unit(installed=True, layout=self.OLDER)
        unit.state = 'linux'
        self.flash(recovery=True)
        self.assertNotIn('mtd list', self.commands())

    def test_a_loader_that_lists_no_partitions_stops_the_run(self):
        unit = self.make_unit(installed=True, layout={'spi-nand0': (0, 0x420000)})
        unit.state = 'loader'
        with self.assertRaisesRegex(StepFailed, 'listed no partitions'):
            self.flash(fit=True)
        self.assertFalse(any(re.match(self.WRITES, line) for line in self.commands()))

    def test_a_loader_that_does_not_come_up_can_still_be_replaced(self):
        """The one case the layout cannot be read in is the one a loader update mends."""
        unit = self.make_unit(installed=True)
        unit.state = 'stock'
        reach, calls = update.unit.to_installed_loader, []

        def dead_once(console, log, state):
            calls.append(state)
            if len(calls) == 1:
                raise StepFailed('the loader did not answer')
            return reach(console, log, state)

        with mock.patch.object(update.unit, 'to_installed_loader', dead_once):
            self.flash(loader=True, boot=False)
        self.assertTrue(unit.loader_slot.startswith(config.LOADER.read_bytes()))
        self.assertTrue(any('did not come up' in str(call) for call in print.call_args_list))

    def test_an_uninstalled_unit_cannot_take_a_loader_update(self):
        unit = self.make_unit()
        unit.state = 'stock'
        with self.assertRaisesRegex(StepFailed, 'init/install'):
            self.flash(loader=True)


class Layout(unittest.TestCase):
    def test_the_loader_extent_is_whole_blocks_inside_the_slot(self):
        self.assertEqual(layout.loader_extent(0x33e44), 0x40000)
        self.assertEqual(layout.loader_extent(0x40000), 0x40000)
        with self.assertRaises(ValueError):
            layout.loader_extent(0x200001)

    def test_the_stock_bootcmd_names_both_addresses(self):
        self.assertEqual(layout.stock_bootcmd(0x40000),
                         'flash read 0x600000 0x40000 0x89000000; bootm 0x89000000')
        self.assertEqual(layout.bootcmd_extent(layout.stock_bootcmd(0x60000)), 0x60000)
        self.assertIsNone(layout.bootcmd_extent(fake.STOCK_BOOTCMD))
        self.assertIsNone(layout.bootcmd_extent('flash read 0x600000 0x40000 0x81800000'))

    def test_the_original_bootcmd_is_kept_once(self):
        commands = layout.save_bootcmd(0x40000, {'bootcmd': fake.STOCK_BOOTCMD})
        self.assertEqual(commands[0], f"setenv bootcmd_orig '{fake.STOCK_BOOTCMD}'")
        again = layout.save_bootcmd(0x40000, {'bootcmd': layout.stock_bootcmd(0x40000)})
        self.assertFalse(any('bootcmd_orig' in line for line in again))
        self.assertEqual(again[-1], 'saveenv')

    def test_volumes_are_created_in_id_order(self):
        self.assertEqual(layout.create_system_volumes(KV), [
            'ubi create ubootenv 0x4000 d 0', 'ubi create ubootenv2 0x4000 d 1',
            f'ubi create fit {128 * 0x1f000:#x} s 2', f'ubi create rootfs {66 * 0x1f000:#x} s 3'])
        self.assertEqual(layout.create_system_volumes(LV), [
            'ubi create ubootenv 0x4000 d 0', 'ubi create ubootenv2 0x4000 d 1',
            f'ubi create fit {64 * 0x3e000:#x} s 2', f'ubi create rootfs {30 * 0x3e000:#x} s 3'])

    def test_erase_steps_cover_the_partition_exactly(self):
        steps = layout.erase('system')
        self.assertEqual(steps[0], 'mtd erase system 0x0 0x1000000')
        self.assertEqual(len(steps), 3)
        self.assertEqual(len(layout.erase('durable')), 2)

    def test_a_volume_write_is_read_back(self):
        steps = [line for line, _ in layout.write_volume('fit', 'fit.img', 100, 'ab' * 32,
                                                         fit=True)]
        self.assertEqual(steps[-2], f'ubi read {layout.READBACK:#x} fit 0x64')
        self.assertEqual(steps[-1], f'hash sha256 {layout.READBACK:#x} 0x64')
        self.assertIn(f'iminfo {layout.LOAD:#x}', steps)


class Parts(unittest.TestCase):
    PROBE = 'spi-nand: {}, 512 MiB, {} KiB blocks of 64 x ({} + {}) bytes\n'

    def test_the_probe_line_names_the_part(self):
        for nand in partitions.NANDS:
            text = self.PROBE.format(nand.id.hex(' '), nand.block >> 10, nand.page, nand.oob)
            self.assertEqual(parts.identify(text + '* spi-nand0\n'), nand)

    def test_without_a_probe_line_the_geometry_decides(self):
        text = '  - block size: 0x40000 bytes\n  - min I/O: 0x1000 bytes\n  - OOB size: 256 bytes\n'
        self.assertEqual(parts.identify(text), LV)

    def test_a_probe_line_that_contradicts_the_part_is_refused(self):
        text = self.PROBE.format('ef aa 23', 256, 4096, 256)
        with self.assertRaisesRegex(StepFailed, 'not its own geometry'):
            parts.identify(text)

    def test_no_part_at_all_is_refused(self):
        with self.assertRaisesRegex(StepFailed, 'no SPI-NAND part'):
            parts.identify('* spi-nand0\n')

    def test_the_flag_turns_the_stop_into_a_warning(self):
        parts.require_tested(KV, False)
        with self.assertRaisesRegex(StepFailed, 'UNTESTED NAND IC DETECTED!'):
            parts.require_tested(LV, False)
        with mock.patch('builtins.print') as printed:
            parts.require_tested(LV, True)
        self.assertIn(parts.UNTESTED_FLAG, printed.call_args.args[0])

    def test_install_and_restore_offer_the_flag(self):
        for tool in ('install', 'restore'):
            self.assertIn('nand.UNTESTED_FLAG', (ROOT / 'init' / tool).read_text())
        self.assertEqual(parts.UNTESTED_FLAG, '--i-dont-care-about-nand-corruption')


class Parsing(unittest.TestCase):
    def test_md_output_round_trips(self):
        text = '88000000: 73 65 72 69 61 6c  serial\n88000006: ff ff  ..\n'
        self.assertEqual(backup.parse_md(text), b'serial\xff\xff')

    def test_identity_fields_stop_at_the_padding(self):
        fields = backup.parse_identity(fake.IDENTITY + b'\xff' * 8 + b'x=1\n')
        self.assertEqual(fields['serial_number'], 'W1700KTEST0001')
        self.assertNotIn('x', fields)
        with self.assertRaisesRegex(StepFailed, 'no usable serial'):
            backup.serial_from({'serial_number': '../x'})

    def test_only_a_translated_chip_is_backed_up(self):
        with self.assertRaisesRegex(StepFailed, 'bad-block tables'):
            backup.check_translated('  - translation: none')
        with self.assertRaisesRegex(StepFailed, 'bad-block tables'):
            backup.check_translated('  - flags: 0x0 (read-only)')
        backup.check_translated('  - translation: vendor BBT/BMT')

    def test_a_writable_chip_is_refused(self):
        with self.assertRaisesRegex(StepFailed, 'read-only'):
            backup.check_read_only('  - flags: 0x400 (writeable)')
        backup.check_read_only('  - flags: 0x0 (read-only)')


class Prompts(unittest.TestCase):
    def test_console_prompts_match_the_u_boot_configurations(self):
        from initkit import uart
        for state, defconfig in (('loader', 'loader/an7581_w1700k_sdr_defconfig'),
                                 ('dumper', 'dumper/an7581_w1700k_dumper_defconfig'),
                                 ('restorer', 'restorer/an7581_w1700k_restorer_defconfig')):
            text = (ROOT / 'platform' / defconfig).read_text()
            prompt = re.search(r'^CONFIG_SYS_PROMPT="(.*)"$', text, re.M).group(1)
            self.assertTrue(uart.PROMPTS[state].search(b'\n' + prompt.encode()), state)
            self.assertTrue(uart.SETTLED.search(prompt), state)


class Keys(unittest.TestCase):
    def test_an_openssh_key_converts_to_dropbear(self):
        if not shutil.which('ssh-keygen'):
            self.skipTest('ssh-keygen is unavailable')
        key = provision.generate_host_key()
        self.assertEqual(len(key), 83)
        self.assertEqual(key[:15], b'\0\0\0\x0bssh-ed25519')
        public = provision.host_public_key(key)
        self.assertTrue(public.startswith(b'ssh-ed25519 '))
        self.assertTrue(provision.fingerprint(public.decode()).startswith('SHA256:'))

    def test_a_non_key_is_refused(self):
        with tempfile.NamedTemporaryFile('w', suffix='.pub') as stream:
            stream.write('not a key\n')
            stream.flush()
            with self.assertRaises(provision.ProvisionError):
                provision.authorized_key(stream.name)


if __name__ == '__main__':
    unittest.main()
