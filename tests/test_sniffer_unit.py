# SPDX-License-Identifier: MIT
"""The sniffer on the unit: the control script that init runs (w1700k-sniffer: what it starts
the receiver with, how it is stopped for the host and started again, and the firmware load,
against programs that stand in for the driver's clients), DHCP on the export port
(w1700k-dhcp: the configuration it serves from, and a lease taken from BusyBox's own server and
client across a pair of network namespaces), and what the root filesystem's build puts beside
them. The scripts are held to BusyBox's shell where there is one, as on the unit."""
import hashlib
import importlib.util
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OVERLAY = ROOT / 'platform/rootfs/overlay'
SNIFFER = OVERLAY / 'usr/sbin/w1700k-sniffer'
DHCP = OVERLAY / 'usr/sbin/w1700k-dhcp'
# The scripts are run by the system's sh: BusyBox's own shell, where a distribution builds it to
# prefer its applets, would run its sleep and pidof in place of the stand-ins on PATH. It reads
# them all the same (test_busybox_reads_the_scripts).
SHELL = ['sh']
POSIX = unittest.skipUnless(os.name == 'posix' and shutil.which('sh'), 'needs a POSIX shell')

sys.path.insert(0, str(ROOT / 'platform'))
_spec = importlib.util.spec_from_file_location('rootfs_build', ROOT / 'platform/rootfs/build.py')
rootfs = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(rootfs)

ROM = bytes((7 * i + i // 4096) & 0xFF for i in range(65536))
EEPROM = b'\x90\x79' + bytes(range(256)) * 63 + bytes(254)          # 16384 octets


def firmware_set(directory, rom=ROM):
    """A firmware set as firmware/build.py leaves one (its files invented), for `rom`."""
    directory.mkdir(parents=True, exist_ok=True)
    entries = []
    for role, name, flags in (('patch', 'w1700k_rom_patch.bin', []), ('wm', 'w1700k_wm.bin', []),
                              ('dsp', 'w1700k_dsp.bin', ['--dsp']), ('wa', 'w1700k_wa.bin', ['--wa'])):
        data = (role * 100).encode()
        (directory / name).write_bytes(data)
        entries.append({'role': role, 'file': name, 'size': len(data), 'sha256': hashlib.sha256(data).hexdigest(),
                        'flags': flags})
    (directory / 'firmware.json').write_text(json.dumps({
        'schema': 4, 'rom': {'base': 0x00800000, 'size': len(rom), 'sha256': [hashlib.sha256(rom).hexdigest()]},
        'containers': entries}))
    return entries


@POSIX
class Unit(unittest.TestCase):
    """A directory that stands in for a unit: its configuration, its firmware set, and programs
    on PATH that log how they were called."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-unit-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.bin, self.run_dir, self.fw = self.tmp / 'bin', self.tmp / 'run', self.tmp / 'fw'
        self.bin.mkdir()
        self.log = self.tmp / 'calls'
        self.log.write_text('')
        (self.tmp / 'sniffer.conf').write_bytes((OVERLAY / 'etc/w1700k/sniffer.conf').read_bytes())
        (self.tmp / 'network.conf').write_bytes((OVERLAY / 'etc/w1700k/network.conf').read_bytes())
        # the root's firmware directory, as platform/rootfs/build.py lays it out
        firmware_set(self.tmp / 'built')
        for name, (data, _) in rootfs.firmware_files(self.tmp / 'built').items():
            (self.fw / Path(name).name).parent.mkdir(parents=True, exist_ok=True)
            (self.fw / Path(name).name).write_bytes(data)
        (self.tmp / 'rom').write_bytes(ROM)
        (self.tmp / 'mtd').write_text('dev:    size   erasesize  name\nmtd0: 00100000 00020000 "bootloader"\n'
                                      'mtd3: 00400000 00020000 "calibration"\nmtd4: 0f000000 00020000 "ubi"\n')
        (self.tmp / 'mtd3ro').write_bytes(bytes(5 * 4096) + EEPROM + bytes(4096))
        self.fake('mt7996-probe', '''
case "$*" in
*--acquire) [ -e "$UNIT/refuse-acquire" ] && exit 1; exit 0 ;;
*--raw*) dd if="$UNIT/rom" of="$5" bs=4096 skip=$(( ($2 - 0x00800000) / 4096 )) count=1 2>/dev/null ;;
esac''')
        self.fake('mt7996-download', '[ -e "$UNIT/fail-$(basename "$2")" ] && exit 1; exit 0')
        self.fake('w1700k-sniffd', 'exit 0')
        self.fake('sleep', 'exit 0')
        self.fake('pidof', 'exit 1')
        self.env = dict(os.environ, PATH=f'{self.bin}{os.pathsep}{os.environ["PATH"]}', UNIT=str(self.tmp),
                        W1700K_SNIFFER_CONF=str(self.tmp / 'sniffer.conf'), W1700K_NETWORK_CONF=str(self.tmp / 'network.conf'),
                        W1700K_FIRMWARE=str(self.fw), W1700K_SNIFFER_RUN=str(self.run_dir), W1700K_DEVICE='/dev/null',
                        W1700K_STATE=str(self.tmp / 'state.json'), W1700K_MTD_TABLE=str(self.tmp / 'mtd'),
                        W1700K_MTD_DEV=str(self.tmp / 'mtd'), W1700K_DHCP_RUN=str(self.tmp / 'dhcp'))

    def fake(self, name, body):
        """A program on PATH that appends its name and arguments to the log, then does `body`."""
        path = self.bin / name
        path.write_text(f'#!/bin/sh\necho "{name} $*" >> "$UNIT/calls"\n{body}\n')
        path.chmod(0o755)

    def script(self, path, *args):
        return subprocess.run([*SHELL, str(path), *args], capture_output=True, text=True, env=self.env, timeout=120)

    def calls(self):
        return self.log.read_text().splitlines()

    def configure(self, name, **values):
        path = self.tmp / name
        lines = [line for line in path.read_text().splitlines() if line.split('=')[0] not in values]
        path.write_text('\n'.join(lines + [f'{key}={value}' for key, value in values.items() if value is not None]) + '\n')


class ControlTest(Unit):
    def test_what_the_receiver_is_started_with(self):
        result = self.script(SNIFFER, 'args')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.split('\n')[:-1], [
            '--device', '/dev/null', '--listen', '10.77.0.1', '--port', '57012', '--format', 'pcapng',
            '--header', 'ppi', '--frames', 'mgmt', '--rate', '160',
            '--lo', '2442e6', '--channels', '1-13', '--gain', 'auto', '--noise-dbm', '-95', '--workers', '2',
            '--pump-cpu', '1',
            '--load', f'{SNIFFER} load', '--eeprom', f'{self.run_dir}/eeprom.bin', '--status', f'{self.run_dir}/status.json',
            '--state', f'{self.tmp}/state.json', '--beacon-dedup-ms', '250', '--triband', '--mac-dwell-ms', '110'])

    def test_the_configuration_reaches_the_command_line(self):
        self.configure('network.conf', EXPORT_ADDRESS='10.9.8.1/16')
        self.configure('sniffer.conf', SNIFFER_PORT='4000', SNIFFER_FORMAT='pcap', SNIFFER_FRAMES='all', SNIFFER_RATE='80',
                       SNIFFER_LO='2427e6', SNIFFER_CHANNELS='1-6', SNIFFER_GAIN='3,9', SNIFFER_BAD_FCS='1',
                       SNIFFER_PHY_RECORDS='0', SNIFFER_HEADER='radiotap', SNIFFER_NOISE_DBM='-92.5',
                       SNIFFER_EXTRA='"--cal -52 --open-db 6"')
        args = self.script(SNIFFER, 'args').stdout.split('\n')[:-1]
        for flag, value in (('--listen', '10.9.8.1'), ('--port', '4000'), ('--format', 'pcap'), ('--frames', 'all'),
                            ('--rate', '80'), ('--lo', '2427e6'), ('--channels', '1-6'), ('--gain', '3,9'), ('--cal', '-52'),
                            ('--open-db', '6'), ('--header', 'radiotap'), ('--noise-dbm', '-92.5')):
            self.assertEqual(args[args.index(flag) + 1], value, flag)
        self.assertIn('--bad-fcs', args)
        self.assertIn('--no-phy-records', args)
        self.configure('sniffer.conf', SNIFFER_LISTEN='192.168.1.1')
        args = self.script(SNIFFER, 'args').stdout.split('\n')
        self.assertEqual(args[args.index('--listen') + 1], '192.168.1.1')

    def test_a_unit_surveys_unless_it_is_told_otherwise(self):
        # The file a unit ships with asks for management frames, and a file from before the
        # choice existed gets them too: what the program itself does when nothing is said
        # (tests/test_sniffer_wideband.py).
        shipped = (OVERLAY / 'etc/w1700k/sniffer.conf').read_text()
        self.assertIn('\nSNIFFER_FRAMES=mgmt\n', shipped)
        self.configure('sniffer.conf', SNIFFER_FRAMES=None)
        args = self.script(SNIFFER, 'args').stdout.split('\n')
        self.assertEqual(args[args.index('--frames') + 1], 'mgmt')
        # ... and behind the header the program writes when nothing is said: PPI
        self.assertIn('\nSNIFFER_HEADER=ppi\n', shipped)
        self.configure('sniffer.conf', SNIFFER_HEADER=None)
        args = self.script(SNIFFER, 'args').stdout.split('\n')
        self.assertEqual(args[args.index('--header') + 1], 'ppi')

    def test_a_unit_says_levels_by_the_noise_unless_it_is_told_otherwise(self):
        # -95 dBm for the noise of the receiver's front end: the file's figure, the script's
        # where the file has none, and the program's own (tests/test_sniffer_levels.py)
        shipped = (OVERLAY / 'etc/w1700k/sniffer.conf').read_text()
        self.assertIn('\nSNIFFER_NOISE_DBM=-95\n', shipped)
        self.assertIn('.noise_dbm = -95.0f', (ROOT / 'services/sniffer/src/main.c').read_text())
        for setting, said in ((None, '-95'), ('-90.5', '-90.5'), ('none', 'none')):
            self.configure('sniffer.conf', SNIFFER_NOISE_DBM=setting)
            args = self.script(SNIFFER, 'args').stdout.split('\n')
            self.assertEqual(args[args.index('--noise-dbm') + 1], said)

    def receiver(self, **said):
        """The unit's own w1700k-gps, standing in: what `status` says of the receiver."""
        said = dict(dict(gps='on', start='on', port='on'), **said)
        self.fake('w1700k-gps', '\n'.join(f'echo {key}={value}' for key, value in said.items()))

    def gps_args(self):
        args = self.script(SNIFFER, 'args').stdout.split('\n')[:-1]
        return args[args.index('--gps'):args.index('--gps') + 4] + [a for a in args if a == '--set-clock'] \
            if '--gps' in args else None

    def test_the_gps_receiver_is_read_where_its_owner_keeps_it_on(self):
        # No receiver command at all (a root from before it), a receiver whose port the loader
        # left disabled (it is off, or the board has none): the sniffer is not told of one.
        self.assertIsNone(self.gps_args())
        self.receiver(gps='off', start='off', port='off')
        self.assertIsNone(self.gps_args())
        self.assertIn('w1700k-gps status', self.calls())
        # Kept on by its owner: its port, at its speed, and the clock set by it.
        self.receiver()
        self.assertEqual(self.gps_args(), ['--gps', '/dev/ttyS2', '--gps-baud', '921600', '--set-clock'])
        # ... the power line as it is now is not asked: a receiver switched on later is heard then
        self.receiver(gps='off')
        self.assertEqual(self.gps_args(), ['--gps', '/dev/ttyS2', '--gps-baud', '921600', '--set-clock'])
        self.receiver()
        self.configure('sniffer.conf', SNIFFER_GPS_CLOCK='0', SNIFFER_GPS_BAUD='115200')
        self.assertEqual(self.gps_args(), ['--gps', '/dev/ttyS2', '--gps-baud', '115200'])
        # Told to leave it alone, it does not so much as ask.
        self.configure('sniffer.conf', SNIFFER_GPS='0', SNIFFER_GPS_CLOCK=None, SNIFFER_GPS_BAUD=None)
        self.log.write_text('')
        self.assertIsNone(self.gps_args())
        self.assertEqual(self.calls(), [])
        # A settings file from before there was the choice: as the one shipped now.
        self.configure('sniffer.conf', SNIFFER_GPS=None, SNIFFER_HEADER=None)
        self.assertEqual(self.gps_args(), ['--gps', '/dev/ttyS2', '--gps-baud', '921600', '--set-clock'])
        args = self.script(SNIFFER, 'args').stdout.split('\n')
        self.assertEqual(args[args.index('--header') + 1], 'ppi')
        shipped = (OVERLAY / 'etc/w1700k/sniffer.conf').read_text()
        for line in ('SNIFFER_GPS=1', 'SNIFFER_GPS_CLOCK=1', 'SNIFFER_GPS_BAUD=921600', 'SNIFFER_HEADER=ppi'):
            self.assertIn(f'\n{line}\n', shipped)

    def test_whether_the_port_is_there_is_the_gps_commands_to_say(self):
        # The command itself (w1700k-gps), with a line tool that says the receiver runs and the
        # device tree of this boot as the loader handed it over.
        line = self.tmp / 'line'
        line.write_text('#!/bin/sh\necho gps=on\n')
        line.chmod(0o755)
        (self.tmp / 'cmdline').write_text('console=ttyS0,115200 ro w1700k.gps=on\n')
        command = self.bin / 'w1700k-gps'
        command.write_text(f'#!/bin/sh\nexec sh "{OVERLAY}/usr/sbin/w1700k-gps" "$@"\n')
        command.chmod(0o755)
        self.env.update(W1700K_GPS_LINE=str(line), W1700K_GPS_CMDLINE=str(self.tmp / 'cmdline'),
                        W1700K_GPS_RUN=str(self.tmp / 'gps-run'), W1700K_GPS_PORT_STATUS=str(self.tmp / 'port-status'),
                        W1700K_GPS_PORT=str(self.tmp / 'ttyS2'))
        for status, there in ((None, False), ('disabled', False), ('okay', True)):
            (self.tmp / 'port-status').unlink(missing_ok=True)
            if status:
                (self.tmp / 'port-status').write_bytes(status.encode() + b'\0')
            args = self.gps_args()
            self.assertEqual(args and args[:2], ['--gps', str(self.tmp / 'ttyS2')] if there else None, status)

    def test_the_real_program_takes_that_command_line(self):
        # every option `args` can print is one w1700k-sniffd knows (its usage text is the list)
        usage = (ROOT / 'services/sniffer/src/main.c').read_text()
        self.configure('sniffer.conf', SNIFFER_BAD_FCS='1', SNIFFER_PHY_RECORDS='0')
        self.receiver()
        words = [word for word in self.script(SNIFFER, 'args').stdout.split('\n') if word.startswith('--')]
        self.assertTrue({'--gps', '--gps-baud', '--set-clock', '--header'} <= set(words))
        for word in words:
            self.assertIn(f'"{word}"', usage, word)

    def test_init_runs_the_receiver_and_keeps_running_it(self):
        result = self.script(SNIFFER, 'run')
        self.assertEqual(result.returncode, 0, result.stderr)
        non_pidof = [c for c in self.calls() if not c.startswith('pidof ')]
        self.assertEqual(len(non_pidof), 1)
        self.assertTrue(non_pidof[0].startswith('w1700k-sniffd --device /dev/null --listen 10.77.0.1 --port 57012 '))

    def test_run_yields_when_other_sniffer_or_stream_holds_radio(self):
        (self.tmp / 'state.json').write_text('{"session": "elrs", "busy": "sniffing ELRS"}')
        self.script(SNIFFER, 'run')
        self.assertEqual(self.calls()[-1], 'sleep 5', 'must yield when state.json names another sniffer')
        (self.tmp / 'state.json').unlink()
        self.fake('pidof', 'echo 12345; exit 0')
        self.script(SNIFFER, 'run')
        self.assertEqual(self.calls()[-1], 'sleep 5', 'must yield when another daemon or mt7996-stream runs')

    def test_stopped_stays_stopped_until_started(self):
        self.assertEqual(self.script(SNIFFER, 'stop').returncode, 0)
        self.assertTrue((self.run_dir / 'hold').exists())
        self.script(SNIFFER, 'run')
        self.assertEqual(self.calls()[-1], 'sleep 5', 'init is made to wait, the receiver is not started')
        status = self.script(SNIFFER, 'status')
        self.assertEqual((status.returncode, json.loads(status.stdout)), (1, {'state': 'stopped'}))
        self.assertEqual(self.script(SNIFFER, 'start').returncode, 0)
        self.script(SNIFFER, 'run')
        self.assertTrue(self.calls()[-1].startswith('w1700k-sniffd '))

    def test_not_at_boot_when_the_configuration_says_so_but_on_request(self):
        self.configure('sniffer.conf', SNIFFER_ENABLE='0')
        self.script(SNIFFER, 'run')
        self.assertEqual(self.calls()[-1], 'sleep 5')
        self.script(SNIFFER, 'start')
        self.script(SNIFFER, 'run')
        self.assertTrue(self.calls()[-1].startswith('w1700k-sniffd '))

    def test_stop_ends_the_receiver_and_clears_what_it_published(self):
        # a receiver that takes its time: a real process, found by a pidof that looks for it
        (self.tmp / 'state.json').write_text('{"loaded": true, "busy": "sniffing 802.11 on the unit (w1700k-sniffer stop frees the radio)"}')
        self.run_dir.mkdir()
        (self.run_dir / 'status.json').write_text('{"state":"sniffing"}\n')
        sleeper = subprocess.Popen(['/bin/sh', '-c', 'trap "exit 0" TERM; while :; do /bin/sleep 0.05; done'])
        self.addCleanup(sleeper.kill)
        threading.Thread(target=sleeper.wait, daemon=True).start()     # as init does: no zombie is left to be found
        self.fake('pidof', f'kill -0 {sleeper.pid} 2>/dev/null && echo {sleeper.pid} || exit 1')
        self.fake('sleep', '/bin/sleep "$@"')
        self.assertEqual(json.loads(self.script(SNIFFER, 'status').stdout), {'state': 'sniffing'})
        result = self.script(SNIFFER, 'stop')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(sleeper.wait(10), 0, 'it was asked to end, not killed')
        self.assertFalse((self.tmp / 'state.json').exists())
        self.assertFalse((self.run_dir / 'status.json').exists())

    def test_stop_leaves_the_hosts_own_state_alone(self):
        (self.tmp / 'state.json').write_text('{"loaded": true, "busy": null}')
        self.script(SNIFFER, 'stop')
        self.assertTrue((self.tmp / 'state.json').exists())

    def test_usage(self):
        self.assertEqual(self.script(SNIFFER, 'frobnicate').returncode, 2)
        self.assertEqual(self.script(SNIFFER).returncode, 2)

    @unittest.skipUnless(shutil.which('busybox'), 'needs BusyBox')
    def test_busybox_reads_the_scripts(self):
        for path in sorted((OVERLAY / 'usr/sbin').iterdir()) + [OVERLAY / 'etc/init.d/rcS']:
            if path.read_bytes().startswith(b'#!/bin/sh'):
                result = subprocess.run(['busybox', 'sh', '-n', str(path)], capture_output=True, text=True)
                self.assertEqual((result.returncode, result.stderr), (0, ''), path.name)
        # and runs one: the command line it would start the receiver with
        result = subprocess.run(['busybox', 'sh', str(SNIFFER), 'args'], capture_output=True, text=True, env=self.env)
        self.assertEqual(result.stdout, self.script(SNIFFER, 'args').stdout)
        result = subprocess.run(['busybox', 'sh', str(DHCP), 'config'], capture_output=True, text=True, env=self.env)
        self.assertEqual(result.stdout, self.script(DHCP, 'config').stdout)


class LoadTest(Unit):
    def load(self):
        return self.script(SNIFFER, 'load')

    def test_the_hosts_sequence_from_the_units_own_files(self):
        result = self.load()
        self.assertEqual(result.returncode, 0, result.stderr)
        acquire = 'mt7996-probe /dev/null 0x00901000 4 --acquire'
        reads = [f'mt7996-probe /dev/null 0x{0x00800000 + at:08x} 4096 --raw {self.run_dir}/rom.part'
                 for at in range(0, 65536, 4096)]
        downloads = [f'mt7996-download /dev/null {self.fw}/{name} --i-understand{flags}'
                     for name, flags in (('w1700k_rom_patch.bin', ''), ('w1700k_wm.bin', ''), ('w1700k_dsp.bin', ' --dsp'),
                                         ('w1700k_wa.bin', ' --wa'))]
        self.assertEqual(self.calls(), [acquire, 'mt7996-download /dev/null --reset', acquire, *reads, *downloads])
        self.assertEqual((self.run_dir / 'eeprom.bin').read_bytes(), EEPROM)
        self.assertFalse((self.run_dir / 'rom.bin').exists(), 'the ROM is not kept')

    def test_it_is_the_sequence_of_the_hosts_controller(self):
        # host/w1700k/radio.py: the same tools, addresses and flags (the host's `w1700k load`)
        text = (ROOT / 'host/w1700k/radio.py').read_text()
        for piece in ("'0x00901000', '4', '--acquire'", "'--reset'", "'--raw'", "'--i-understand'", 'ROM_READ = 4096',
                      "UNIT_EEPROM_OFFSET = 0x5000", "EEPROM_BYTES, EEPROM_FILE_BYTES = 7680, 16384",
                      "EEPROM_CHIP_ID = b'\\x90\\x79'", '"calibration"$'):
            self.assertIn(piece, text, piece)
        script = SNIFFER.read_text()
        self.assertIn('bs=4096 skip=5 count=4', script)           # 0x5000, 16384 octets
        self.assertIn(hashlib.sha256(b'\x90\x79').hexdigest(), script)

    def test_another_rom_gets_nothing(self):
        (self.tmp / 'rom').write_bytes(ROM[:-1] + b'\x00')
        result = self.load()
        self.assertEqual(result.returncode, 1)
        self.assertIn('is not one our firmware is written for; nothing was downloaded', result.stderr)
        self.assertEqual([c for c in self.calls() if '--i-understand' in c], [])

    def test_a_container_that_is_not_the_manifests_stops_everything_first(self):
        (self.fw / 'w1700k_wm.bin').write_bytes(b'something else')
        result = self.load()
        self.assertEqual(result.returncode, 1)
        self.assertIn('w1700k_wm.bin is not the wm of the manifest', result.stderr)
        self.assertEqual(self.calls(), [], 'the radio was not touched')
        (self.fw / 'w1700k_wm.bin').unlink()
        self.assertIn('w1700k_wm.bin is missing', self.load().stderr)

    def test_failures_of_the_tools_are_said(self):
        (self.tmp / 'refuse-acquire').write_text('')
        result = self.load()
        self.assertEqual((result.returncode, self.calls()), (1, ['mt7996-probe /dev/null 0x00901000 4 --acquire']))
        self.assertIn('host ownership was not given', result.stderr)
        (self.tmp / 'refuse-acquire').unlink()
        (self.tmp / 'fail-w1700k_dsp.bin').write_text('')
        result = self.load()
        self.assertEqual(result.returncode, 1)
        self.assertIn('dsp download failed', result.stderr)
        self.assertFalse(any('w1700k_wa.bin' in call for call in self.calls()), 'nothing after the one that failed')

    def test_calibration_data_that_is_not_there_or_not_an_eeprom(self):
        (self.tmp / 'mtd3ro').write_bytes(bytes(9 * 4096))
        result = self.load()
        self.assertEqual(result.returncode, 1)
        self.assertIn('does not hold an MT7996 EEPROM image', result.stderr)
        (self.tmp / 'mtd').write_text('mtd0: 00100000 00020000 "bootloader"\n')
        self.assertIn('no calibration partition', self.load().stderr)

    def test_no_firmware_set_no_driver(self):
        self.env['W1700K_FIRMWARE'] = str(self.tmp / 'absent')
        self.assertIn('no firmware set', self.load().stderr)
        self.env.update(W1700K_FIRMWARE=str(self.fw), W1700K_DEVICE=str(self.tmp / 'no-device'))
        self.assertIn('the radio driver is not loaded', self.load().stderr)


class ManifestTest(unittest.TestCase):
    """platform/rootfs/build.py: the firmware set as the root holds it."""

    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-fw-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.entries = firmware_set(self.tmp)

    def test_the_manifest_says_what_firmware_json_says(self):
        files = rootfs.firmware_files(self.tmp)
        self.assertEqual(sorted(Path(name).name for name in files),
                         sorted([e['file'] for e in self.entries] + ['firmware.json', 'manifest']))
        self.assertTrue(all(name.startswith('usr/share/w1700k/firmware/') and mode == 0o644 for name, (_, mode) in files.items()))
        manifest = files['usr/share/w1700k/firmware/manifest'][0].decode()
        self.assertIn('ROM_BASE=0x00800000\nROM_SIZE=65536\n', manifest)
        self.assertIn(f"ROM_SHA256='{hashlib.sha256(ROM).hexdigest()}'", manifest)
        images = manifest.split("IMAGES='")[1].rstrip("'\n").split('\n')
        self.assertEqual(images, [' '.join([e['role'], e['file'], e['sha256'], *e['flags']]) for e in self.entries])

    def test_what_a_shell_must_not_read_is_refused(self):
        described = json.loads((self.tmp / 'firmware.json').read_text())
        for change, text in ((lambda d: d['containers'][1].update(file='a b.bin'), 'malformed entry for wm'),
                             (lambda d: d['containers'][2].update(flags=['--dsp; reboot']), 'malformed entry for dsp'),
                             (lambda d: d['containers'][3].update(file="x'$(reboot)"), 'malformed entry for wa'),
                             (lambda d: d['rom'].update(sha256=["'; reboot"]), 'malformed rom'),
                             (lambda d: d.update(schema=5), 'schema 4'),
                             (lambda d: d['containers'].reverse(), 'in that order'),
                             (lambda d: d['containers'][0].update(size=1), 'does not match firmware.json')):
            with self.subTest(text=text):
                broken = json.loads(json.dumps(described))
                change(broken)
                (self.tmp / 'firmware.json').write_text(json.dumps(broken))
                with self.assertRaisesRegex(rootfs.BuildError, text):
                    rootfs.firmware_files(self.tmp)

    def test_the_real_set_when_it_is_built(self):
        if not (ROOT / 'firmware/build/firmware.json').is_file():
            self.skipTest('the firmware is not built (uv run build.py firmware)')
        files = rootfs.firmware_files()
        described = json.loads(files['usr/share/w1700k/firmware/firmware.json'][0])
        for entry in described['containers']:
            data = files[f'usr/share/w1700k/firmware/{entry["file"]}'][0]
            self.assertEqual(hashlib.sha256(data).hexdigest(), entry['sha256'])

    def test_the_root_holds_the_sniffer_and_says_which_files_are_programs(self):
        files = rootfs.overlay_files(with_sdr=False)
        programs = {name for name, (_, mode) in files.items() if mode == 0o755}
        self.assertEqual({name for name in files if name.startswith(('usr/sbin/', 'etc/init.d/'))}, programs)
        self.assertLessEqual({'usr/sbin/w1700k-sniffer', 'etc/init.d/rcS'}, programs)
        if DHCP.is_file():
            self.assertIn('usr/sbin/w1700k-dhcp', programs)
        self.assertEqual({mode for _, mode in files.values()}, {0o644, 0o755})
        self.assertIn('etc/w1700k/sniffer.conf', files)
        # every program begins with the line that says what runs it
        for name in programs:
            self.assertTrue(files[name][0].startswith(b'#!/bin/sh\n'), name)
        inittab = files['etc/inittab'][0].decode().splitlines()
        self.assertIn('::respawn:/usr/sbin/w1700k-sniffer run', inittab)
        if DHCP.is_file():
            self.assertIn('::respawn:/usr/sbin/w1700k-dhcp', inittab)
            fragment = (ROOT / 'platform/rootfs/busybox.fragment').read_text().splitlines()
            self.assertIn('CONFIG_UDHCPD=y', fragment)
            self.assertNotIn('# CONFIG_UDHCPD is not set', fragment)

    @unittest.skipUnless(shutil.which('git') and (ROOT / '.git').exists(), 'needs the git checkout')
    def test_the_modes_are_the_repositorys(self):
        listed = subprocess.run(['git', '-C', str(ROOT), 'ls-files', '-s', '--', 'platform/rootfs/overlay'],
                                capture_output=True, text=True, check=True).stdout.splitlines()
        for line in listed:
            mode, _, _, path = line.split(None, 3)
            name = Path(path).relative_to('platform/rootfs/overlay').as_posix()
            self.assertEqual(rootfs.overlay_mode(name), 0o755 if mode == '100755' else 0o644, name)

    def test_the_host_stops_the_sniffer_before_it_takes_the_radio(self):
        text = (ROOT / 'host/w1700k/radio.py').read_text()
        script = text[text.index("script = (f'set -e"):text.index("f'insmod {module}")]
        self.assertLess(script.index('{SNIFFER} stop'), script.index('pidof mt7996-stream'))
        self.assertIn("SNIFFER = '/usr/sbin/w1700k-sniffer'", text)

    def test_a_units_own_configuration_is_carried_into_its_root(self):
        sys.path.insert(0, str(ROOT / 'init'))
        from initkit import provision
        unit = self.tmp / 'unit'
        unit.mkdir()
        # a host key in Dropbear's form (two strings: its type, and 64 octets); not a key anyone has
        key = struct.pack('>I', 11) + b'ssh-ed25519' + struct.pack('>I', 64) + bytes(range(64))
        self.assertNotIn('etc/w1700k/sniffer.conf', provision.private_files(unit, None, key))
        (unit / 'sniffer.conf').write_text('SNIFFER_ENABLE=0\n')
        files = provision.private_files(unit, None, key)
        self.assertEqual(files['etc/w1700k/sniffer.conf'], (b'SNIFFER_ENABLE=0\n', 0o644))


@unittest.skipUnless(DHCP.is_file(), 'w1700k-dhcp is not in this branch')
class DhcpTest(Unit):
    def config(self):
        result = self.script(DHCP, 'config')
        return result, dict(line.split(None, 1) for line in result.stdout.splitlines()
                            if line and not line.startswith(('#', 'option')))

    def test_the_export_subnet_and_nothing_more(self):
        result, config = self.config()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(config, {'interface': 'eth1', 'start': '10.77.0.100', 'end': '10.77.0.199', 'max_leases': '100',
                                  'lease_file': f'{self.tmp}/dhcp/leases', 'pidfile': f'{self.tmp}/dhcp/pid'})
        options = [line.split()[1:] for line in result.stdout.splitlines() if line.startswith('option')]
        self.assertEqual(options, [['subnet', '255.255.255.0'], ['lease', '3600']],
                         'no router and no name server: a host keeps its own way out')

    def test_the_mgmt_subnet_serves_lan3(self):
        result = self.script(DHCP, 'config', 'mgmt')
        self.assertEqual(result.returncode, 0, result.stderr)
        cfg = dict(line.split(None, 1) for line in result.stdout.splitlines()
                   if line and not line.startswith(('#', 'option')))
        self.assertEqual(cfg, {'interface': 'lan3', 'start': '192.168.1.100', 'end': '192.168.1.199',
                               'max_leases': '100', 'lease_file': f'{self.tmp}/dhcp/leases',
                               'pidfile': f'{self.tmp}/dhcp/pid'})
        options = [line.split()[1:] for line in result.stdout.splitlines() if line.startswith('option')]
        self.assertEqual(options, [['subnet', '255.255.255.0'], ['lease', '3600']])

    def test_a_network_conf_from_before_dhcp_gets_the_defaults(self):
        (self.tmp / 'network.conf').write_text('MGMT_IF=lan3\nMGMT_ADDRESS=192.168.1.1/24\nEXPORT_IF=eth1\n'
                                               'EXPORT_ADDRESS=10.20.30.1/24\nEXPORT_MTU=9216\n')
        _, config = self.config()
        self.assertEqual((config['start'], config['end']), ('10.20.30.100', '10.20.30.199'))

    def test_other_prefixes_need_whole_addresses(self):
        self.configure('network.conf', EXPORT_ADDRESS='172.16.0.1/20')
        result, _ = self.config()
        self.assertEqual(result.returncode, 1)
        self.assertIn('must be a whole address', result.stderr)
        self.configure('network.conf', EXPORT_DHCP_START='172.16.1.10', EXPORT_DHCP_END='172.16.2.200', EXPORT_DHCP_LEASE='600')
        result, config = self.config()
        self.assertEqual((config['start'], config['end'], config['max_leases']), ('172.16.1.10', '172.16.2.200', '254'))
        self.assertIn('option subnet 255.255.240.0', result.stdout)
        self.assertIn('option lease 600', result.stdout)
        for length, mask in (('8', '255.0.0.0'), ('16', '255.255.0.0'), ('23', '255.255.254.0'), ('30', '255.255.255.252')):
            self.configure('network.conf', EXPORT_ADDRESS=f'172.16.0.1/{length}')
            self.assertIn(f'option subnet {mask}\n', self.config()[0].stdout, length)

    def test_turned_off_it_waits(self):
        self.configure('network.conf', EXPORT_DHCP='0')
        self.fake('udhcpd', 'exit 0')
        result = self.script(DHCP)
        self.assertEqual((result.returncode, self.calls()), (0, ['sleep 60']))

    def test_without_the_address_it_waits_and_says_so(self):
        self.fake('udhcpd', 'exit 0')
        self.fake('ip', 'exit 0')                   # an interface without the address
        result = self.script(DHCP)
        self.assertEqual(self.calls()[-1], 'sleep 60')
        self.assertIn('eth1 does not have 10.77.0.1 yet', result.stderr)
        self.fake('ip', 'echo "    inet 10.77.0.1/24 brd 10.77.0.255 scope global eth1"')
        self.script(DHCP)
        self.assertEqual(self.calls()[-1], f'udhcpd -f {self.tmp}/dhcp/udhcpd.conf')

    @unittest.skipUnless(os.name == 'posix' and os.geteuid() == 0 and shutil.which('ip') and shutil.which('busybox')
                         and all(a in subprocess.run(['busybox', '--list'], capture_output=True, text=True).stdout.split()
                                 for a in ('udhcpd', 'udhcpc')), 'needs root, iproute2 and BusyBox with udhcpd and udhcpc')
    def test_a_host_on_the_port_is_given_an_address_of_the_pool(self):
        tag = f'{os.getpid() % 100000}'
        unit, host, port, plug = f'w1u{tag}', f'w1h{tag}', f'wu{tag}', f'wh{tag}'

        def ip(*args, check=True):
            return subprocess.run(['ip', *args], capture_output=True, text=True, check=check)

        for space in (unit, host):
            if ip('netns', 'add', space, check=False).returncode:
                self.skipTest('network namespaces cannot be made here')
            self.addCleanup(ip, 'netns', 'del', space, check=False)
        ip('link', 'add', port, 'netns', unit, 'type', 'veth', 'peer', 'name', plug, 'netns', host)
        ip('-n', unit, 'link', 'set', 'lo', 'up')
        ip('-n', unit, 'link', 'set', port, 'up')
        ip('-n', unit, 'address', 'add', '10.77.0.1/24', 'dev', port)
        ip('-n', host, 'link', 'set', plug, 'up')
        self.configure('network.conf', EXPORT_IF=port)
        # The unit's side: the script itself, with BusyBox's udhcpd in place of the fakes.
        for name in ('udhcpd', 'sleep', 'ip'):
            (self.bin / name).unlink(missing_ok=True)
        (self.bin / 'udhcpd').symlink_to(shutil.which('busybox'))
        server = subprocess.Popen(['ip', 'netns', 'exec', unit, 'busybox', 'sh', str(DHCP)], env=self.env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        self.addCleanup(server.kill)
        # The host's side: BusyBox's client, which hands what it was offered to a script.
        got = self.tmp / 'lease'
        hook = self.tmp / 'hook'
        hook.write_text(f'#!/bin/sh\n[ "$1" = bound ] && env | grep -E "^(ip|subnet|router|dns|lease|serverid|mtu)=" > {got}\nexit 0\n')
        hook.chmod(0o755)
        client = None
        for _ in range(20):                     # the server needs a moment to be listening
            client = subprocess.run(['ip', 'netns', 'exec', host, 'busybox', 'udhcpc', '-i', plug, '-n', '-q', '-f',
                                     '-t', '3', '-T', '1', '-s', str(hook)], capture_output=True, text=True, timeout=60)
            if client.returncode == 0 and got.exists():
                break
            time.sleep(0.3)
        server.terminate()
        said = server.communicate(timeout=60)[1]            # (and its pipe is closed)
        self.assertTrue(got.exists(), f'no lease: {client.stderr[-600:]} / {said[-600:]}')
        lease = dict(line.split('=', 1) for line in got.read_text().splitlines())
        last = int(lease['ip'].rsplit('.', 1)[1])
        self.assertEqual(lease['ip'].rsplit('.', 1)[0], '10.77.0')
        self.assertTrue(100 <= last <= 199, lease['ip'])
        self.assertEqual((lease['subnet'], lease['serverid'], lease['lease']), ('255.255.255.0', '10.77.0.1', '3600'))
        self.assertNotIn('router', lease)
        self.assertNotIn('dns', lease)
        self.assertNotIn('mtu', lease)


if __name__ == '__main__':
    unittest.main()
