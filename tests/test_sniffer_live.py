# SPDX-License-Identifier: MIT
"""The daemon's life on a unit, run on a machine that has no radio.

Everything else here plays recordings back (w1700k-sniffd --replay). What a unit runs is the
other half of the program: load the firmware, bring the radio up, map the stream ring, start
the pump on a thread of its own, follow the ring, serve connections, write the status, and
when the stream ends start it again, or the whole session. For these tests the daemon is
built with a device of its own in place of the kernel's (sniffer/tests/fake_device.c: our
WM's mailbox by the model the radio check has, a ring, and a pump that plays a recording into
it and then lets the stream end for idleness, as the driver's does). The frames come out of a
connection as they would from a unit, and what can go wrong on one is made to: a thread that
cannot be made, a producer that never takes the stream's go word, a disk that is full.

The device is a model: it says nothing of the driver or the firmware themselves, and its pump
feeds a tenth of the radio's rate so that a receiver built with the sanitizers keeps up."""
import json
import os
import signal
import socket
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

import sniffer_build as build
import sniffer_pcap as pcap

try:
    import numpy as np
    import wifi_ref as w
    from test_sniffer_wideband import Replay
except ImportError:
    np = None

NEEDS = unittest.skipUnless(np is not None and build.have_compiler(), 'needs NumPy and a C compiler')
NETWORKS = (('one', 1), ('six-six', 6), ('eleven', 11), ('thirteen', 13))
# The radio's commands, as the model writes them down (wm_model.h): the gain's is "rf 2 band 0
# LNA LPF", and the stream is radio command 8.
TOP_GAIN, STREAM = 'rf 2 band 0 4 9', 'radio 8 0 0 0 0'


@NEEDS
class Live(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.tmp.name)
        r = Replay(cls.dir, 0.02)
        for n, (ssid, channel) in enumerate(NETWORKS):
            beacon = w.beacon(ssid, channel=channel, bssid=f'02:00:00:00:00:{channel:02x}')
            r.add(ssid, 'ofdm', w.ofdm_ppdu(beacon, 6), channel, 0.002 + 0.004 * n, 25, [beacon], rate=6)
        cls.recording = r.write()
        (cls.dir / 'eeprom.bin').write_bytes(bytes([0x90, 0x79]) + bytes((7 * i + 3) & 0xFF for i in range(2, 7680)))
        (cls.dir / 'device').write_bytes(b'')

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def live(self, until, *options, fault='', recording=None, limit=120, status=None, state='sniffing'):
        """The daemon on the device, with one connection, until the device's log says `until`
        (None: nothing in particular) and, with `status`, until that is true of the status the
        daemon writes while it is in `state`; then it is asked to stop. What it left: its exit
        status, the capture the connection was sent, the status file as it last was in that
        state and as it was left, the device's log and what the daemon said. Nothing here is
        waited for by the clock: how long a second of the daemon's takes is the machine's
        affair."""
        run = Path(tempfile.mkdtemp(dir=self.dir))
        log, status_file = run / 'log', run / 'status.json'
        with socket.socket() as probe:
            probe.bind(('127.0.0.1', 0))
            port = probe.getsockname()[1]
        env = dict(build.ENV, W1700K_FAKE_DEVICE=str(self.dir / 'device'), W1700K_FAKE_LOG=str(log),
                   W1700K_FAKE_RECORDING=str(recording or self.recording), W1700K_FAKE_FAULT=fault)
        daemon = subprocess.Popen(
            [build.sniffd_live(), '--device', str(self.dir / 'device'), '--load', f'echo loaded >> {run / "loads"}',
             '--eeprom', str(self.dir / 'eeprom.bin'), '--status', str(status_file), '--state', str(run / 'state.json'),
             '--listen', '127.0.0.1', '--port', str(port), '--frames', 'all', *options],
            env=env, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        self.addCleanup(daemon.kill)
        got, running, state_seen, reached = b'', None, False, False
        try:
            for _ in range(400):
                try:
                    connection = socket.create_connection(('127.0.0.1', port), timeout=5)
                    break
                except OSError:
                    time.sleep(0.02)
            else:
                self.fail('the daemon never listened')
            with connection:
                connection.settimeout(0.1)
                deadline = time.monotonic() + limit
                while time.monotonic() < deadline and daemon.poll() is None:
                    try:
                        got += connection.recv(1 << 16)
                    except socket.timeout:
                        pass
                    if status_file.exists() and f'"state":"{state}"' in (text := status_file.read_text()):
                        running = json.loads(text)
                        state_seen = state_seen or (run / 'state.json').exists()
                    if (until is None or (log.exists() and until in log.read_text())) and (
                            status is None or (running is not None and status(running))):
                        reached = True
                        break
                daemon.send_signal(signal.SIGTERM)
                connection.settimeout(60)
                while chunk := connection.recv(1 << 16):         # what was still to come, to its end
                    got += chunk
            _, said = daemon.communicate(timeout=60)
        finally:
            if daemon.poll() is None:
                daemon.kill()
                daemon.communicate()
        self.assertNotIn('Sanitizer', said, said[-3000:])
        self.assertNotIn('runtime error', said, said[-3000:])
        heard = log.read_text() if log.exists() else ''
        self.assertTrue(reached, f'never came to {until!r}:\n' + heard[-1500:] + said[-1500:])
        return dict(rc=daemon.returncode, cap=pcap.read(got), running=running,
                    left=json.loads(status_file.read_text()), log=heard.splitlines(), said=said,
                    loads=len((run / 'loads').read_text().splitlines()) if (run / 'loads').exists() else 0,
                    state_seen=state_seen,
                    state_left=(run / 'state.json').exists())

    def networks(self, cap):
        """The names of the networks in the beacons of a capture, by when they were received
        (frames come out as they are finished, which with two workers is not quite that)."""
        names = []
        for record in sorted(cap['records'], key=lambda record: record['t_ns']):
            frame = record['frame']
            self.assertEqual(frame[:2], b'\x80\x00', 'a beacon')
            names.append(frame[38:38 + frame[37]].decode())
        return names

    def pumps_one_at_a_time(self, log):
        """Every pump ended before the next began, and nothing ever waited behind one."""
        running = None
        for line in log:
            self.assertNotIn('waits behind', line)
            if line.startswith('pump ') and line.endswith(' begins'):
                self.assertIsNone(running, line)
                running = line.split()[1]
            elif line.startswith('pump ') and ' ends: ' in line:
                self.assertEqual(running, line.split()[1], line)
                running = None
        self.assertIsNone(running, 'a pump was left running')

    def test_a_stream_its_end_and_the_next(self):
        r = self.live('pump 3 ends', status=lambda status: status['frames'] >= 12)
        self.assertEqual(r['rc'], 0, r['said'][-2000:])
        # the frames, over and over as the recording is: every network of every pass, in order
        names = self.networks(r['cap'])
        self.assertGreaterEqual(len(names), 12)
        self.assertEqual(names[:12], [ssid for ssid, _ in NETWORKS] * 3)
        self.assertEqual(r['cap']['format'], 'pcapng')
        self.assertTrue(r['cap']['stats'], 'what was received and dropped, a second at a time')
        self.assertEqual({s['dropped'] for s in r['cap']['stats']}, {0})
        # one session: the firmware loaded once, the radio brought up once and at the top of the
        # gain, a stream asked for each time the one before had ended by itself
        self.assertEqual(r['loads'], 1)
        self.assertEqual([line for line in r['log'] if line.startswith('session')], ['session: the device taken for the host'])
        self.assertEqual(sum(line == TOP_GAIN for line in r['log']), 1)
        self.assertGreaterEqual(sum(line == STREAM for line in r['log']), 3)
        self.assertIn('pump 1 ends: nothing more coming, 1562 completions', r['log'])
        # (the last of them may have ended as the daemon was asked to stop, and then it says nothing)
        ended = sum(' ends: nothing more coming' in line for line in r['log'])
        self.assertIn(r['said'].count('the stream ended (pump 0, no error); starting it again'), (ended - 1, ended))
        self.pumps_one_at_a_time(r['log'])
        self.assertEqual(r['log'][-1], 'the ring unmapped')
        # what it says of itself while it runs, and when it has stopped
        status = r['running']
        self.assertEqual((status['state'], status['error'], status['listening'], status['clients'], status['write_error']),
                         ('sniffing', '', True, 1, ''))
        self.assertEqual((status['gain'], status['lna'], status['lpf'], status['gain_less_db'], status['levels']),
                         ('auto', 4, 9, 0.0, 'estimated'))
        self.assertEqual(status['gps']['receiver'], 'off')
        self.assertGreater(status['bytes_sent'], 0)
        self.assertEqual((r['left']['state'], r['left']['error']), ('stopped', ''))
        self.assertTrue(r['state_seen'], 'the state for the host and the LED, while it ran')
        self.assertFalse(r['state_left'], 'and taken away at the end')

    def test_a_thread_that_cannot_be_made(self):
        """The receiver's threads are the third to the fifth the program makes at its first
        stream (the server's and the pump's come before them): the detector's and the two
        workers'. Without the last of them the daemon took no notice: it went on with what
        had started, and where the stream ended it waited for a thread that had never been
        made. Now none of a receiver that cannot start is left running, the stream it was
        to read is ended, and the session is tried again."""
        for thread in (3, 4, 5):
            with self.subTest(thread=thread):
                r = self.live('pump 2 ends', fault=f'thread={thread}', status=lambda status: status['frames'] >= 4)
                self.assertEqual(r['rc'], 0, r['said'][-2000:])
                self.assertIn('w1700k-sniffd: no thread for the receiver; again in 5 s', r['said'])
                first = r['log'].index(f'thread {thread}: not made')
                self.assertTrue(any(line.startswith('pump 1 ends: a signal') for line in r['log'][first:]), r['log'])
                self.assertEqual(r['loads'], 2)
                self.pumps_one_at_a_time(r['log'])
                self.assertIn('pump 2 ends: nothing more coming, 1562 completions', r['log'])
                self.assertEqual(self.networks(r['cap'])[:4], [ssid for ssid, _ in NETWORKS], 'of the second session')

    def test_a_pump_that_cannot_be_made(self):
        """The second thread is the pump's: the stream that was asked for has nobody to carry
        it, and the session is tried again."""
        r = self.live('pump 1 ends', fault='thread=2', status=lambda status: status['frames'] >= 4)
        self.assertEqual(r['rc'], 0, r['said'][-2000:])
        self.assertIn('w1700k-sniffd: no thread for the pump; again in 5 s', r['said'])
        self.assertEqual(r['loads'], 2)
        self.pumps_one_at_a_time(r['log'])
        self.assertEqual(self.networks(r['cap'])[:4], [ssid for ssid, _ in NETWORKS])

    def test_a_producer_that_does_not_take_the_go_word(self):
        """The stream is asked for and its pump started, and the producer does nothing. The
        daemon gave up after ten seconds and left the pump where it was: it holds the device,
        so the next session waited behind it at its first look at the ring, for as long as the
        pump would run, which is seven days."""
        r = self.live('pump 2 ends', fault='deaf=1', status=lambda status: status['frames'] >= 4)
        self.assertEqual(r['rc'], 0, r['said'][-2000:])
        self.assertIn('w1700k-sniffd: the producer did not take the go word (pump: running); again in 5 s', r['said'])
        sessions = [n for n, line in enumerate(r['log']) if line.startswith('session')]
        self.assertGreaterEqual(len(sessions), 2)
        # the pump of the stream that did not start was stopped before anything else was tried
        self.assertIn('pump 1 ends: a signal, 0 completions', r['log'][sessions[0]:sessions[1]])
        self.pumps_one_at_a_time(r['log'])
        self.assertIn('stream 2: the go word taken', r['log'])
        self.assertEqual(self.networks(r['cap'])[:4], [ssid for ssid, _ in NETWORKS])

    def test_asked_to_stop_while_a_stream_is_starting(self):
        """The producer has not taken the go word yet (here it never will). The program does
        not wait out its ten seconds for it: the pump is stopped, and that takes time of its
        own, within what the unit's script allows a program that was told to end."""
        r = self.live('pump 1 begins', fault='deaf=1')
        self.assertEqual(r['rc'], 0, r['said'][-2000:])
        self.assertEqual((r['left']['state'], r['left']['error']), ('stopped', 'asked to stop while the stream was starting'))
        self.assertNotIn('did not take the go word', r['said'])
        self.assertIn('pump 1 ends: a signal, 0 completions', r['log'])
        self.pumps_one_at_a_time(r['log'])
        self.assertEqual(r['loads'], 1)

    def test_a_status_with_the_owners_words_in_it_is_still_a_document(self):
        """What went wrong is said with the owner's own words in it, a command or a path, and
        those may hold anything. A quote in one ended the status's string early, and the file
        was no JSON for whoever read it."""
        load = 'sh -c "exit 3" # C:\\x\ty'            # a quote, a backslash and a tab
        r = self.live(None, '--load', load, state='waiting', status=lambda status: True)
        self.assertEqual(r['rc'], 0, r['said'][-2000:])
        self.assertIn(f'w1700k-sniffd: the firmware did not load ({load}); again in 5 s', r['said'])
        self.assertEqual(r['running']['error'], f'the firmware did not load ({load})')
        self.assertEqual((r['left']['state'], r['left']['error']), ('stopped', f'the firmware did not load ({load})'))
        self.assertEqual(r['log'], [], 'the device was not touched')
        self.assertEqual(r['cap']['records'], [])

    @unittest.skipUnless(os.path.exists('/dev/full'), 'needs /dev/full')
    def test_a_disk_that_is_full_under_the_capture_file(self):
        """--write on a unit: the file ends, that is said once and in the status, and the
        connections are served on."""
        r = self.live('pump 2 ends', '--write', '/dev/full', status=lambda status: status['write_error'])
        self.assertEqual(r['rc'], 0, r['said'][-2000:])
        self.assertEqual(r['said'].count('/dev/full: No space left on device: the capture in the file ends here'), 1,
                         r['said'][-2000:])
        self.assertEqual(r['running']['write_error'], 'No space left on device')
        self.assertEqual(r['left']['write_error'], 'No space left on device')
        # what was received before it and after: none of it is missing from the connection
        received = r['running']['frames']
        self.assertGreaterEqual(received, 8)
        self.assertEqual(self.networks(r['cap'])[:received], ([ssid for ssid, _ in NETWORKS] * received)[:received])

    def test_the_gain_goes_down_a_rung_a_second_while_the_converter_is_full(self):
        """A band too loud for the gain: the daemon takes the gain down, tells the receiver of
        each step before the radio (the levels are by the gain a frame came with), and says
        where it is. The model's radio does not grow quieter for it, so it goes all the way."""
        (self.dir / 'loud').mkdir(exist_ok=True)
        loud = Replay(self.dir / 'loud', 0.01)
        beacon = w.beacon('loud', channel=6)
        loud.add('loud', 'ofdm', w.ofdm_ppdu(beacon, 6), 6, 0.002, 70, [beacon], rate=6)   # far past full scale
        r = self.live('rf 2 band 0 0 0', recording=loud.write(), status=lambda status: (status['lna'], status['lpf']) == (0, 0))
        self.assertEqual(r['rc'], 0, r['said'][-2000:])
        gains = [line for line in r['log'] if line.startswith('rf 2 band 0 ')]
        self.assertEqual(gains, [f'rf 2 band 0 {lna} {lpf}' for lna, lpf in ((4, 9), (3, 9), (2, 9), (1, 9), (0, 9), (0, 5), (0, 0))])
        status = r['running']
        self.assertEqual((status['gain'], status['lna'], status['lpf']), ('auto', 0, 0))
        self.assertIsNone(status['gain_less_db'], 'the last rung is the one nobody has measured')
        self.assertEqual(r['loads'], 1, 'the gain is changed in a session, not by a new one')


if __name__ == '__main__':
    unittest.main()
