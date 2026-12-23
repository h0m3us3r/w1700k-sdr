# SPDX-License-Identifier: MIT
"""Controller state transitions on a simulated unit running our firmware, and the `serve`
protocol."""
import hashlib
import io
import json
import threading
import time
import unittest
from dataclasses import replace
from fractions import Fraction
from pathlib import Path
from unittest import mock

import host_fake
from host_fake import RADIO_ERR_HW, RADIO_ERR_ORDER
from w1700k import cli
from w1700k import config as host_config
from w1700k import radio, rf, stream, wm
from w1700k.stream import StreamError
from w1700k.controller import (LOCK_MARGIN_HZ, LOCK_RESOLUTION_HZ, ControlError, Controller, Refused, handle,
                               packing_fits, packing_for, paths_for, serve)

def setup(band, hz, bw):
    """SETUP's arguments: band, the LO's low and high words, the bandwidth class."""
    return ('setup', (band, hz & 0xFFFFFFFF, hz >> 32, bw))


# BRINGUP's argument 0: no MT7975 stage, as every board has always been brought up
STOCK_LOAD = [('bringup', (0,)), setup(0, 2_442_000_000, 3), ('capture', (0, 3)), setup(2, 6_105_000_000, 3),
              ('capture', (2, 3)), setup(1, 5_250_000_000, 3), ('capture', (1, 3)), ('select', (1,))]


class ControllerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = host_fake.temp_dir()
        self.config = host_fake.make_config(self.tmp.name)
        self.unit = host_fake.FakeUnit()
        self.dev = self.unit.device
        self.events = []
        self.ctl = Controller(self.config, emit=self.events.append, unit=self.unit)
        self.ctl.attach()

    def tearDown(self):
        self.ctl.close()
        self.tmp.cleanup()

    def loaded(self, band=1, narrow0=False):
        """Loaded with `band` captured; narrow0: band 0 at 40 Msps (raw fits one link)."""
        if narrow0:
            self.ctl.bands[0] = radio.BandConfig(0, 2_442_000_000, 40_000_000).validate()
        self.ctl.load(band)
        self.dev.radio_commands.clear()
        self.dev.rf_ops.clear()
        self.dev.sequence.clear()
        self.events.clear()

    def commands(self):
        return [name for name, _ in self.dev.radio_commands]

    def logs(self):
        return [e['text'] for e in self.events if e.get('event') == 'log']


class Load(ControllerTest):
    def test_load_sequence(self):
        """Driver reload, ownership, RESET_MT, our set; the EEPROM, BRINGUP, per band (the captured band
        last) its analog filter (FILTER, before SETUP's DCOC), SETUP and CAPTURE, SELECT;
        every band's lock read."""
        self.ctl.load(1)
        self.assertEqual(self.unit.module_replacements, 1)
        self.assertEqual(self.dev.downloads, [('acquire',), ('--reset',), ('acquire',), ('rom',), ('w1700k_rom_patch.bin',),
                                              ('w1700k_wm.bin',), ('w1700k_dsp.bin', '--dsp'), ('w1700k_wa.bin', '--wa')])
        self.assertEqual(self.dev.eeprom(), self.config.eeprom.read_bytes()[:7680])
        self.assertEqual(self.dev.radio_commands, STOCK_LOAD)
        ops = self.dev.rf_ops
        self.assertEqual([o for o in ops if o[0] == rf.RF_FILTER], [(rf.RF_FILTER, b, 320, 0) for b in (0, 2, 1)])
        self.assertEqual(ops[-1], (rf.RF_LOCKS, 0, 0, 0))
        self.assertEqual({o[0] for o in ops[:-1]}, {rf.RF_FILTER, rf.RF_TUNE}, 'filters, then the lock probe')
        # the lock probe: each band's span LOCK_MARGIN_HZ inside the edges, to the search's resolution
        for band, (lo, hi) in self.dev.lock_span.items():
            got_lo, got_hi = self.ctl.lo_lock[band]
            for got, edge, inward in ((got_lo, lo, 1), (got_hi, hi, -1)):
                self.assertLessEqual(0, (got - edge) * inward - LOCK_MARGIN_HZ, band)
                self.assertLessEqual((got - edge) * inward - LOCK_MARGIN_HZ, LOCK_RESOLUTION_HZ, band)
        self.assertEqual(self.dev.lo, {0: 2_441_999_999, 1: 5_250_000_000, 2: 6_105_000_000}, 'retuned home')
        self.assertEqual(self.dev.icap_band, 1)
        self.assertFalse(self.dev.wa_up, 'the WA starts with the first packed stream, not at load')
        state = self.ctl.state()
        self.assertTrue(state['radio']['loaded'])
        self.assertEqual(state['radio']['bands_ready'], [0, 1, 2])
        self.assertEqual(state['radio']['synth_locked'], [True, True, True])
        self.assertIsNone(state['radio']['mt7975'], 'no MT7975 stage asked, none taken')
        self.assertEqual(state['stream'], {'running': False, 'packing': None, 'packing_manual': False,
                                           'link_mbps': None, 'second_mbps': None, 'interfaces': [], 'needs': 1,
                                           'sample_rate': 320_000_000, 'center_hz': 5_250_000_000,
                                           'channels': 1})
        progress = [e['fraction'] for e in self.events if e.get('event') == 'progress']
        self.assertEqual((progress[0], progress[-1]), (0.0, 1.0))
        self.assertIsNone(state['error'])

    def test_second_load_skips_staged_files(self):
        self.ctl.load(0)
        pushes = [c for c in self.unit.log if isinstance(c, str) and c.startswith('push /tmp/w1700k-fw/')]
        self.ctl.load(0)
        again = [c for c in self.unit.log if isinstance(c, str) and c.startswith('push /tmp/w1700k-fw/')]
        self.assertEqual(len(pushes), 4)
        self.assertEqual(again, pushes)
        self.assertEqual(self.unit.module_replacements, 2)

    def test_radio_command_failure(self):
        """A refused radio command names the command, the firmware's reason and its failure record."""
        self.dev.radio_failures['setup'] = (RADIO_ERR_HW, 2, 0x24CA7)
        with self.assertRaises(ControlError) as caught:
            self.ctl.load(1)
        self.assertEqual(str(caught.exception), 'setup: hardware access failed (A-die poll timed out at 0x24ca7)')
        state = self.ctl.state()
        self.assertFalse(state['radio']['loaded'])
        self.assertEqual(state['error'], str(caught.exception))
        self.assertEqual(self.commands(), ['bringup', 'setup'])

    def test_radio_result_without_failure_record(self):
        self.dev.radio_failures['bringup'] = (RADIO_ERR_ORDER, 0, 0)
        with self.assertRaisesRegex(ControlError, '^bringup: a prerequisite has not run$'):
            self.ctl.load()

    def test_nothing_is_downloaded_onto_a_rom_the_firmware_is_not_written_for(self):
        """The patch redirects ROM instructions and calls ROM routines by address: on another ROM
        those addresses hold something else, an eFuse writer among it."""
        self.dev.rom = self.dev.rom[:0x1234] + b'\xff' + self.dev.rom[0x1235:]     # one byte of 64 KiB
        with self.assertRaises(RuntimeError) as caught:
            self.ctl.load()
        text = str(caught.exception)
        self.assertIn("this radio's ROM is not the one our firmware is written for", text)
        self.assertIn(hashlib.sha256(self.dev.rom).hexdigest(), text, 'what it found, to report')
        self.assertIn('Nothing was downloaded', text)
        self.assertIn('"unknown_rom": true', text)
        self.assertEqual(self.dev.downloads, [('acquire',), ('--reset',), ('acquire',), ('rom',)])
        self.assertEqual(self.dev.radio_commands, [])
        self.assertFalse(self.ctl.state()['radio']['loaded'])

    def test_told_to_it_loads_onto_an_unknown_rom_and_says_so(self):
        self.dev.rom = bytes(len(self.dev.rom))
        ctl = Controller(replace(self.config, unknown_rom=True), emit=self.events.append, unit=self.unit)
        ctl.load()
        self.assertEqual(self.dev.downloads[3:], [('rom',), ('w1700k_rom_patch.bin',), ('w1700k_wm.bin',),
                                                  ('w1700k_dsp.bin', '--dsp'), ('w1700k_wa.bin', '--wa')])
        self.assertTrue(any('ROM is not one our firmware is written for' in line and 'unknown_rom' in line
                            for line in self.logs()), self.logs())

    def test_a_rom_that_cannot_be_read_is_not_taken_for_the_right_one(self):
        self.dev.rom_read_failure = 0x00803000
        with self.assertRaisesRegex(RuntimeError, 'ROM read at 0x00803000 failed'):
            self.ctl.load()
        self.assertEqual(self.dev.downloads, [('acquire',), ('--reset',), ('acquire',), ('rom',)])

    def test_our_wm_is_unlocked_after_a_load_only_when_the_configuration_says_so(self):
        self.ctl.load()
        self.assertEqual(self.dev.st('unlock'), 0, 'locked: the guard on raw programs and calls is on')
        self.assertFalse(any('unlocked' in line for line in self.logs()))
        ctl = Controller(replace(self.config, raw_access=True), emit=self.events.append, unit=self.unit)
        ctl.load()
        self.assertEqual(self.dev.st('unlock'), 0x4B4C4E55)
        self.assertTrue(any('our WM is unlocked' in line and 'raw_access' in line for line in self.logs()), self.logs())

    def test_download_failure(self):
        self.dev.download_failure = 'w1700k_wm.bin'
        with self.assertRaisesRegex(RuntimeError, 'wm download failed: phase_name WAIT_DOWNLOAD, errno Timer expired'):
            self.ctl.load()
        self.assertEqual(self.dev.radio_commands, [])
        self.assertFalse(self.ctl.state()['radio']['loaded'])

    def test_state_survives_a_new_controller(self):
        self.ctl.load(2)
        self.ctl.start()
        other = Controller(self.config, unit=self.unit)
        other.attach()
        self.assertEqual(other.state()['radio'], self.ctl.state()['radio'])
        self.assertEqual(other.state()['stream'], self.ctl.state()['stream'])
        other.stop()
        self.assertFalse(self.dev.streaming)
        other.close()

    def test_state_of_another_boot_is_ignored(self):
        self.ctl.load(2)
        record = json.loads(self.unit.files['/tmp/w1700k-state.json'])
        record['boot_id'] = 'an earlier boot'
        self.unit.files['/tmp/w1700k-state.json'] = json.dumps(record).encode()
        other = Controller(self.config, unit=self.unit)
        other.attach()
        self.assertFalse(other.state()['radio']['loaded'])
        other.close()

    def unnamed(self, saved=()):
        """A controller whose configuration names no EEPROM file, on a host where `saved` units
        have a copy from their installation."""
        data = Path(self.tmp.name) / 'data'
        for serial, image in saved:
            (data / 'units' / serial).mkdir(parents=True)
            (data / 'units' / serial / 'eeprom.bin').write_bytes(image)
        for name, value in (('DATA_DIR', data), ('USER_EEPROM', data / 'none.bin')):
            patch = mock.patch.object(host_config, name, value)
            patch.start()
            self.addCleanup(patch.stop)
        ctl = Controller(replace(self.config, eeprom=None), unit=self.unit)
        self.addCleanup(ctl.close)
        return ctl

    @staticmethod
    def calibration(fill):
        return b'\x90\x79' + bytes([fill]) * 7678 + b'\xff' * (16384 - 7680)

    def test_the_unit_is_given_its_own_calibration_not_another_units(self):
        """Two units installed from one host: neither saved copy is taken on trust."""
        self.unit.calibration = self.calibration(3)
        ctl = self.unnamed(saved=(('A', self.calibration(1)), ('B', self.calibration(2))))
        ctl.load()
        self.assertEqual(self.dev.eeprom(), self.calibration(3)[:7680])

    def test_a_unit_that_gives_none_gets_the_one_saved_copy(self):
        ctl = self.unnamed(saved=(('A', self.calibration(1)),))
        ctl.load()
        self.assertEqual(self.dev.eeprom(), self.calibration(1)[:7680])

    def test_a_unit_that_gives_none_among_several_saved_copies_is_not_guessed(self):
        ctl = self.unnamed(saved=(('A', self.calibration(1)), ('B', self.calibration(2))))
        with self.assertRaisesRegex(ControlError, 'several units have a saved one'):
            ctl.load()
        self.assertEqual(self.unit.module_replacements, 0)

    def test_what_is_in_the_partition_must_be_a_calibration(self):
        self.unit.calibration = b'\xff' * 16384
        ctl = self.unnamed(saved=(('A', self.calibration(1)),))
        ctl.load()
        self.assertEqual(self.dev.eeprom(), self.calibration(1)[:7680])

    def test_missing_eeprom(self):
        self.config.eeprom.unlink()
        with self.assertRaises(ControlError):
            self.ctl.load()
        self.assertIn('EEPROM', self.ctl.state()['error'])
        self.assertEqual(self.unit.module_replacements, 0, 'checked before the driver is touched')


class Streaming(ControllerTest):
    def test_start_raw_and_stop(self):
        self.loaded(0, narrow0=True)
        self.ctl.start()
        self.assertEqual(self.dev.radio_commands, [('stream', (0,))])
        self.assertTrue(self.dev.streaming and self.dev.route_armed)
        argv = ' '.join(self.dev.pump_argv)
        self.assertIn('--go 0x0090f008 0x474f474f', argv)
        self.assertIn('--stop 0x0090f008 0x504f5453', argv)
        self.assertIn('--export eth1 10.77.0.1 10.77.0.10 02:00:00:00:00:01 7700 --ports 8', argv)
        self.assertFalse(self.dev.wa_up, 'no WA for raw')
        state = self.ctl.state()
        self.assertEqual((state['stream']['running'], state['stream']['packing']), (True, 'raw'))
        self.ctl.stop()
        self.assertFalse(self.dev.streaming or self.dev.route_armed)
        self.assertIsNone(self.ctl.state()['stream']['packing'])
        self.assertIn('stream stopped: 1000 chunks in 1.0 s', self.logs())

    def test_a_stop_says_when_the_port_sent_less_than_it_was_handed(self):
        """The driver hands the port a million datagrams and the port's own counter gains 840,000:
        the rest was dropped inside the unit, where nothing else counts it, and the stop says so.
        The count from before the stream is kept with the stream's state, so the session that
        stops it need not be the one that started it."""
        self.loaded(0, narrow0=True)
        self.dev.ports['eth1'].sent = 5_000                 # what the port had sent before
        self.dev.stream_counts = {'export': {'slices': 1_000_000}}
        self.dev.stream_frames = {'eth1': 840_000}
        self.ctl.start()
        other = Controller(self.config, emit=self.events.append, unit=self.unit)
        other.attach()
        other.stop()
        other.close()
        self.assertIn('160000 of the 1000000 datagrams handed to the unit\'s port did not leave it (16 %): eth1 sent '
                      '840000 frames. Nothing else counts them: they were dropped inside the unit after the '
                      'driver\'s queue, as when the far end holds a port back with pause frames or a link drops out',
                      self.logs())

    def test_a_stop_says_what_an_export_that_fell_behind_passed_over(self):
        """A far end that stalls for longer than the ring holds costs the slices of its stall: the
        driver's export passes over them and goes on, and the stop says how many. An export that
        did not finish sending in the time it was given ends with a result, and the stop says that."""
        self.loaded(0, narrow0=True)
        self.dev.stream_counts = {'export': {'slices': 1_000_000, 'unsent': 129_473, 'max_lag': 130_944}}
        self.dev.stream_frames = {'eth1': 1_000_000}
        self.ctl.start()
        self.ctl.stop()
        self.assertIn('the driver\'s export fell behind and passed over 129473 completions (at most 130944 behind)',
                      self.logs())
        self.assertFalse([line for line in self.logs() if 'export ended with' in line])
        self.events.clear()
        self.dev.stream_counts = {'export': {'slices': 1_000_000, 'unsent': 300, 'result': -110}}
        self.ctl.start()
        self.ctl.stop()
        self.assertIn('the driver\'s export ended with -110: 300 completions were not sent', self.logs())

    def test_a_stop_says_nothing_of_a_port_that_sent_what_it_was_handed(self):
        """The port's count takes in what else it sent, and by itself runs a little low: neither a
        port that sent more than the stream's datagrams nor one a few frames short is spoken of."""
        self.loaded(0, narrow0=True)
        self.dev.stream_counts = {'export': {'slices': 8_000_000}}
        for frames in (8_000_400, 8_000_000, 7_999_700, 7_999_201):
            with self.subTest(frames=frames):
                self.dev.stream_frames = {'eth1': frames}
                self.ctl.start()
                self.ctl.stop()
                self.assertFalse([line for line in self.logs() if 'did not leave' in line])
                self.events.clear()
        self.dev.stream_frames = {'eth1': 7_999_199}        # more than 1 in 10,000 short
        self.ctl.start()
        self.ctl.stop()
        self.assertTrue([line for line in self.logs() if line.startswith('801 of the 8000000 datagrams')])

    def test_two_channels_are_asked_of_the_radio_and_cost_twice_the_rate(self):
        """Two receive chains of a band in one stream. The radio, the unit and the link carry two
        channels at a rate as they carry one at twice it, so the packing is that rate's: 2 x 80
        Msps on a 5 Gbit/s link is packed as 160 Msps is."""
        self.loaded(1)
        self.ctl.configure(1, sample_rate=80_000_000)
        self.ctl.gain(lna=3, lpf=6)                         # a gain set by hand is left alone
        self.dev.radio_commands.clear()
        self.dev.link_mbps = 5000
        self.ctl.start(channels=2)
        self.assertEqual((self.dev.radio_commands, self.dev.stream_paths), ([('stream', (2,))], 2))
        state = self.ctl.state()
        self.assertEqual((state['stream']['running'], state['stream']['packing'], state['stream']['channels'],
                          state['stream']['sample_rate']), (True, 'full', 2, 80_000_000))
        self.assertEqual((state['rf']['agc'], state['rf']['lna'], state['rf']['lpf']), (False, 3, 6))
        self.ctl.tune(5_500_000_000)                        # the LO moves under it, as under any stream
        self.assertTrue(self.dev.streaming)
        self.ctl.stop()
        self.assertEqual(self.ctl.state()['stream']['channels'], 1)
        self.assertEqual(self.ctl.state()['rf']['lna'], 3, 'the gain set by hand stays')
        self.dev.radio_commands.clear()
        self.ctl.start()                                    # the next stream is one channel again
        self.assertEqual((self.dev.radio_commands, self.dev.stream_paths), ([('stream', (0,))], 0),
                         'the command as it always was')
        self.assertEqual(self.ctl.state()['stream']['packing'], 'raw')

    def test_a_running_streams_channels_are_switched_by_a_stop_and_a_start(self):
        """A stream cannot change its channels as it runs, so a start that names the other number
        stops it and starts it again with that many: two channels at 80 Msps are packed as 160
        Msps is, and one again as before. A start that names none, or the number the stream has,
        leaves it running untouched."""
        self.loaded(1)
        self.ctl.configure(1, sample_rate=80_000_000)
        self.dev.link_mbps = 5000
        self.ctl.start()
        self.assertEqual((self.ctl.state()['stream']['packing'], self.ctl.state()['stream']['channels']), ('raw', 1))
        self.assertTrue(self.ctl.state()['rf']['agc'])
        self.dev.radio_commands.clear()
        for untouched in (None, 1):
            self.ctl.start(channels=untouched)
            self.assertEqual(self.dev.radio_commands, [], 'the stream runs on')
        self.ctl.start(channels=2)
        self.assertEqual([c for c in self.dev.radio_commands if c[0] == 'stream'], [('stream', (2,))])
        state = self.ctl.state()
        self.assertEqual((state['stream']['running'], state['stream']['packing'], state['stream']['channels']),
                         (True, 'full', 2))
        self.assertFalse(state['rf']['agc'], 'two channels have one fixed gain')
        self.assertTrue(any('started again with two channels' in text for text in self.logs()), self.logs())
        self.dev.radio_commands.clear()
        self.ctl.start()                                    # no number named: the two channels run on
        self.assertEqual(self.dev.radio_commands, [])
        self.ctl.start(channels=1)
        state = self.ctl.state()
        self.assertEqual((state['stream']['running'], state['stream']['packing'], state['stream']['channels']),
                         (True, 'raw', 1))
        self.assertTrue(state['rf']['agc'], 'one channel has its AGC again')
        self.assertTrue(self.dev.streaming)

    def test_a_switch_the_radio_or_the_link_refuses_leaves_the_stream_running(self):
        """Whether the other number of channels can be streamed is found out before the stream is
        stopped: two channels at 320 Msps are refused, and the one-channel stream runs on."""
        self.loaded(1)                                      # 320 Msps
        self.ctl.start()
        self.dev.radio_commands.clear()
        with self.assertRaisesRegex(Refused, 'two channels are streamed up to 160 Msps each'):
            self.ctl.start(channels=2)
        self.assertEqual(self.dev.radio_commands, [], 'nothing was stopped or started')
        state = self.ctl.state()
        self.assertEqual((state['stream']['running'], state['stream']['channels']), (True, 1))
        self.assertTrue(self.dev.streaming)

    def test_two_channels_stay_two_through_another_sample_rate_or_band(self):
        """The stream is stopped, the rate or the band changed, and the stream started again as it
        was: of two channels, packed for what they now cost, the service told again."""
        self.loaded(1)
        self.ctl.configure(1, sample_rate=80_000_000)
        self.dev.link_mbps = 5000
        self.ctl.start(channels=2)
        self.dev.radio_commands.clear()
        self.ctl.configure(1, sample_rate=40_000_000)
        state = self.ctl.state()
        self.assertEqual((state['stream']['running'], state['stream']['channels'], state['stream']['sample_rate'],
                          state['stream']['packing']), (True, 2, 40_000_000, 'raw'))
        self.assertEqual(self.commands(), ['rate', 'capture', 'select', 'stream'])
        self.assertEqual((self.dev.radio_commands[-1], self.dev.stream_paths), (('stream', (0,)), 2), 'raw, of two paths')
        self.dev.radio_commands.clear()
        self.ctl.configure(2, sample_rate=160_000_000)          # another band, at a rate two channels can have
        state = self.ctl.state()
        self.assertEqual((state['radio']['band'], state['stream']['running'], state['stream']['channels'],
                          state['stream']['sample_rate'], state['stream']['packing']),
                         (2, True, 2, 160_000_000, 'split'))
        self.assertEqual(self.dev.stream_paths, 2)
        self.dev.radio_commands.clear()
        self.ctl.configure(1)                                   # back, at the rate that band has: the same way
        state = self.ctl.state()
        self.assertEqual((state['radio']['band'], state['stream']['channels'], state['stream']['sample_rate']),
                         (1, 2, 40_000_000))
        self.assertEqual(self.commands(), ['select', 'stream'], 'started again on the other band, not switched under way')
        self.assertTrue(self.dev.streaming)

    def test_a_rate_or_band_two_channels_cannot_have_is_refused_and_the_stream_runs_on(self):
        """Refused before anything is stopped: two channels go up to 160 Msps each."""
        self.loaded(1)
        self.ctl.configure(1, sample_rate=80_000_000)
        self.dev.link_mbps = 5000
        self.ctl.start(channels=2)
        self.dev.radio_commands.clear()
        for change in (dict(band=1, sample_rate=320_000_000), dict(band=2), dict(band=0, sample_rate=320_000_000)):
            with self.subTest(change=change):
                with self.assertRaisesRegex(ControlError, 'two channels are streamed up to 160 Msps each'):
                    self.ctl.configure(**change)
        state = self.ctl.state()
        self.assertEqual((state['radio']['band'], state['stream']['running'], state['stream']['channels'],
                          state['stream']['sample_rate']), (1, True, 2, 80_000_000))
        self.assertEqual(self.dev.radio_commands, [], 'nothing was asked of the radio')
        self.assertTrue(self.dev.streaming)

    def test_two_channels_at_160_msps_are_split_on_a_5_gbit_link_as_320_msps_is(self):
        self.loaded(1)
        self.ctl.configure(1, sample_rate=160_000_000)
        self.dev.link_mbps = 5000
        self.ctl.start(channels=2)
        self.assertEqual((self.ctl.state()['stream']['packing'], self.dev.stream_paths), ('split', 2))

    def test_two_channels_get_one_fixed_gain_and_a_stop_gives_the_agc_back(self):
        """Under the AGC each chain's gain steps by itself, and with it the ratio and the phase
        between the two channels. So a two-channel stream fixes one gain on both chains, unless
        one was set by hand, and says so; the stop that was asked for puts the AGC back."""
        self.loaded(1)
        self.ctl.configure(1, sample_rate=80_000_000)
        self.assertTrue(self.ctl.state()['rf']['agc'])
        self.ctl.start(channels=2)
        rfs = self.ctl.state()['rf']
        self.assertEqual((rfs['agc'], rfs['lna'], rfs['lpf']), (False, 2, 5))
        self.assertIn('two channels: the gain is fixed at LNA 2, LPF 5 on both chains', ' '.join(self.logs()))
        other = Controller(self.config, unit=self.unit)     # another session finds it so
        other.attach()
        self.assertEqual(other.state()['stream']['channels'], 2)
        other.close()
        self.ctl.stop()
        self.assertTrue(self.ctl.state()['rf']['agc'])

    def test_two_channels_are_refused_where_the_radio_cannot_give_them(self):
        """At 320 Msps each (more than the radio moves), and where 320 Msps is captured at 640
        (another datapath, which the radio refuses too). Nothing is started or changed."""
        self.loaded(1)                                      # band 1 at 320 Msps
        with self.assertRaisesRegex(ControlError, 'two channels are streamed up to 160 Msps each'):
            self.ctl.start(channels=2)
        self.ctl.configure(2, sample_rate=320_000_000, capture_rate=640_000_000)
        with self.assertRaisesRegex(ControlError, 'captured at 640'):
            self.ctl.start(channels=2)
        self.assertFalse(self.dev.streaming)
        self.assertEqual(self.commands().count('stream'), 0)
        with self.assertRaisesRegex(ValueError, 'channels: 1 or 2'):
            self.ctl.start(channels=3)
        state = self.ctl.state()
        self.assertEqual((state['stream']['channels'], state['rf']['agc']), (1, True))

    def test_the_hosts_stream_service_is_told_the_channels_before_the_radio_is(self):
        told = []
        with mock.patch('w1700k.controller.announce_channels', side_effect=lambda n, name: told.append(
                (n, name, self.commands().count('stream'))) or True):
            ctl = Controller(replace(self.config, export=replace(self.config.export, service='/w1700k-test')),
                             emit=self.events.append, unit=self.unit)
            ctl.attach()
            ctl.load(1)
            ctl.configure(1, sample_rate=80_000_000)
            self.dev.radio_commands.clear()
            ctl.start(channels=2)
            ctl.stop()
            ctl.start()
            ctl.stop()
            ctl.close()
        self.assertEqual(told, [(2, '/w1700k-test', 0), (1, '/w1700k-test', 1)], 'each before its STREAM command')
        self.assertNotIn('was told', ' '.join(self.logs()))

    def test_two_channels_with_no_service_to_tell_are_started_and_it_is_said(self):
        self.loaded(1)
        self.ctl.configure(1, sample_rate=80_000_000)
        self.ctl.start(channels=2)                          # the tests' configuration names no service
        self.assertTrue(self.dev.streaming)
        self.assertIn('no w1700k-stream of this user on this host was told that the stream has two channels',
                      ' '.join(self.logs()))

    def test_a_stream_our_wm_refuses_is_reported_and_no_pump_is_started_on_it(self):
        self.loaded(1)
        self.dev.set_st('radio_state', self.dev.st('radio_state') & ~host_fake.CAPTURE(1))    # as after a RATE
        with self.assertRaisesRegex(StreamError, 'our WM refused the stream: the radio is not up, or no band is '
                                                 'selected whose capture path is set up'):
            self.ctl.start()
        self.assertEqual([name for name, _ in self.dev.radio_commands], ['stream'])
        self.assertFalse(self.dev.streaming or self.dev.route_armed or self.dev.wa_up)
        self.assertIsNone(getattr(self.dev, 'pump_argv', None), 'the pump would wait for a producer that is not there')
        self.assertFalse(self.ctl.state()['stream']['running'])

    def test_a_stream_this_host_would_drop_is_not_started(self):
        """With no destination MAC configured the stream comes to this host, whose interface must
        take its packets: one with a 1500-byte MTU drops 8 KiB slices and says nothing."""
        self.loaded(0, narrow0=True)
        self.ctl.config = replace(self.config, export=replace(self.config.export, dst_mac=None))
        link = ('enx0', '02:00:00:00:00:02', 1500)
        with mock.patch('w1700k.controller.local_link_for', return_value=link) as lookup:
            with self.assertRaisesRegex(StreamError, "this host's enx0 has an MTU of 1500, and packing raw sends "
                                                     'packets of 8236 bytes.*sudo init/host/link up enx0 '
                                                     r'10\.77\.0\.10/24 9216'):
                self.ctl.start()
            lookup.assert_called_with('10.77.0.10')
            self.assertFalse(self.dev.streaming)
            self.assertEqual(self.dev.radio_commands, [], 'refused before anything was asked of the radio')
            lookup.return_value = ('enx0', '02:00:00:00:00:02', 9000)
            self.ctl.start()
            self.assertIn('--export eth1 10.77.0.1 10.77.0.10 02:00:00:00:00:02 7700', ' '.join(self.dev.pump_argv))
            self.ctl.stop()
            # seven-bit slices of 1792 bytes: five to a datagram of the unit's 9216-byte MTU
            with self.assertRaisesRegex(StreamError, 'packing 7 sends packets of 9068 bytes'):
                self.ctl.start('7')

    def test_raw_then_half_without_reload(self):
        self.loaded(0, narrow0=True)
        self.ctl.start()
        self.ctl.stop()
        self.ctl.configure(1)
        self.ctl.start()
        self.assertTrue(self.dev.wa_up)
        self.assertEqual(self.ctl.state()['stream']['packing'], 'half')
        self.ctl.stop()
        self.ctl.configure(0)
        self.ctl.start()
        self.assertEqual(self.dev.radio_commands, [('stream', (0,)), ('select', (1,)), ('stream', (1,)),
                                                   ('select', (0,)), ('stream', (0,))])
        self.assertEqual(self.unit.module_replacements, 1)

    def test_packing_follows_the_rate(self):
        self.loaded(1)
        self.ctl.start()
        self.assertEqual(self.ctl.state()['stream']['packing'], 'half')
        self.ctl.start()                                    # already running so: nothing
        self.assertEqual(self.commands(), ['stream'])

    def test_a_slower_link_packs_every_chunk(self):
        """160 Msps does not fit a 5 Gbit/s link raw: every chunk goes out packed (full), which
        the WA packs half of; the port's speed is read at the start."""
        self.loaded(1)
        self.ctl.configure(1, sample_rate=160_000_000)
        self.dev.radio_commands.clear()
        self.dev.link_mbps = 5000
        self.ctl.start()
        self.assertEqual(self.dev.radio_commands, [('stream', (2,))])
        self.assertTrue(self.dev.wa_up)
        self.assertEqual(self.ctl.state()['stream']['packing'], 'full')
        self.ctl.stop()
        self.assertFalse(self.dev.streaming or self.dev.route_armed)

    def test_packing_by_link(self):
        """Raw where it fits, else every chunk packed up to 160 Msps, else every other chunk, else
        reduced to the most bits per sample that fit."""
        for mbps, rate, packing in ((10000, 160_000_000, 'raw'), (10000, 320_000_000, 'half'),
                                    (5000, 80_000_000, 'raw'), (5000, 160_000_000, 'full'),
                                    (2500, 40_000_000, 'raw'), (2500, 80_000_000, 'full'),
                                    (2500, 160_000_000, '14'), (1000, 80_000_000, '8'), (1000, 40_000_000, '16'),
                                    (5000, 320_000_000, 'split')):
            self.assertEqual(packing_for(rate, mbps), packing, (mbps, rate))
        for mbps, rate in ((2500, 320_000_000), (1000, 160_000_000), (100, 40_000_000)):
            with self.assertRaises(ControlError):
                packing_for(rate, mbps)
        self.assertFalse(packing_fits('full', 320_000_000, 10000), 'the packers carry every chunk to 160 Msps')
        self.assertFalse(packing_fits('14', 320_000_000, 10000), 'the SoC alone reduces up to 160 Msps')
        self.assertFalse(packing_fits('split', 160_000_000, 10000), 'split is for where the SoC alone cannot')
        # small datagrams: more of the link, and no more of them than the senders manage
        self.assertEqual(packing_for(40_000_000, 5000, 1456), 'raw')
        self.assertEqual(packing_for(80_000_000, 5000, 1456), 'full', '80 Msps raw would be 234k datagrams/s')
        self.assertEqual(packing_for(80_000_000, 1000, 1456), '8')
        self.assertEqual(packing_for(160_000_000, 10000, 1456), '8', '156k datagrams/s; split is whole slices only')
        with self.assertRaisesRegex(ControlError, 'more than the unit sends'):
            packing_for(320_000_000, 10000, 1456)

    def test_a_rate_the_link_cannot_carry_is_refused(self):
        self.loaded(1)
        self.dev.link_mbps = 2500
        with self.assertRaisesRegex(ControlError, r'320 Msps needs 4\.59 Gbit/s on the link even reduced to 14 bits '
                                                  r'\(split between the radio and the unit.*carries 2\.5 '):
            self.ctl.start()
        with self.assertRaisesRegex(ControlError, 'packing 14 is set by hand.*only up to 160 Msps, not 320'):
            self.ctl.start('14')
        self.assertIsNone(self.ctl.state()['error'], 'a refused request is not an error of the receiver')
        self.assertEqual(self.dev.radio_commands, [])
        self.assertFalse(self.dev.streaming)
        self.ctl.configure(1, sample_rate=160_000_000)
        self.dev.link_mbps = 1000
        with self.assertRaisesRegex(ControlError, r'160 Msps needs 1\.17 Gbit/s on the link even at 7 bits per '
                                                  r'sample, and the link carries 1 '):
            self.ctl.start()

    def test_split_packing_at_320_msps(self):
        """320 Msps on 5 Gbit/s: the radio reduces every other chunk, the unit's senders the rest;
        the driver's export and the senders both run."""
        self.loaded(1)
        self.dev.link_mbps = 5000
        self.ctl.start()
        self.assertEqual(self.dev.radio_commands, [('stream', (3,))])
        self.assertTrue(self.dev.wa_up)
        self.assertEqual(self.ctl.state()['stream']['packing'], 'split')
        text = ' '.join(self.dev.pump_argv)
        self.assertIn('--export eth1 10.77.0.1 10.77.0.10 ', text)
        self.assertIn('--drain-ms 3000 --send 10.77.0.1 10.77.0.10 7700 --ports 8 --senders 2 --format 14 --split '
                      '--datagram 9188 --cpu 3', text)
        self.assertNotIn('--export-cpu', text, 'the export thread shares the senders\' CPUs')
        self.ctl.stop()
        self.assertFalse(self.dev.streaming or self.dev.route_armed)
        # by hand it is for 320 Msps only
        self.ctl.configure(1, sample_rate=160_000_000)
        with self.assertRaisesRegex(ControlError, 'packing split is set by hand; it is for whole slices above 160'):
            self.ctl.start('split')

    def test_split16_by_hand_where_the_link_carries_it(self):
        """The same at 16 bits (5.23 Gbit/s at 320 Msps): never chosen by itself, split staying the
        packing a link gives; set by hand it streams where the link carries it, on the radio's
        split16 schedule with the senders at 16 bits, and is refused where it does not (5 Gbit/s)
        and below 320 Msps."""
        self.assertAlmostEqual(stream.wire_rate('split16', 320_000_000) / 1e9, 5.2259375, places=6)
        for mbps in (5000, 7000, 10000):
            self.assertNotEqual(packing_for(320_000_000, mbps), 'split16', mbps)
        self.assertEqual(packing_for(320_000_000, 7000), 'split', 'split stays the one chosen at 320 Msps')
        self.assertFalse(packing_fits('split16', 320_000_000, 5000))
        self.assertTrue(packing_fits('split16', 320_000_000, 7000))
        self.assertFalse(packing_fits('split16', 160_000_000, 10000), 'where the SoC alone cannot, as split')
        self.loaded(1)
        self.dev.link_mbps = 10000
        self.ctl.start('split16')
        self.assertEqual(self.dev.radio_commands, [('stream', (4,))])
        self.assertTrue(self.dev.wa_up)
        state = self.ctl.state()['stream']
        self.assertEqual((state['packing'], state['packing_manual']), ('split16', True))
        text = ' '.join(self.dev.pump_argv)
        self.assertIn('--export eth1 10.77.0.1 10.77.0.10 ', text)
        self.assertIn('--drain-ms 3000 --send 10.77.0.1 10.77.0.10 7700 --ports 8 --senders 2 --format 16 --split '
                      '--datagram 9188 --cpu 3', text)
        self.ctl.stop()
        self.assertFalse(self.dev.streaming or self.dev.route_armed)
        self.dev.radio_commands.clear()
        self.dev.link_mbps = 5000
        with self.assertRaisesRegex(ControlError, r'packing split16 is set by hand, and it needs 5\.23 Gbit/s on the '
                                                  r'link, and the link carries 5 .*packing split is 14 bits in 4\.59'):
            self.ctl.start('split16')
        self.assertEqual(self.dev.radio_commands, [])
        self.assertFalse(self.dev.streaming)
        self.ctl.start()
        self.assertEqual(self.ctl.state()['stream']['packing'], 'split', 'chosen, on the same link')
        self.ctl.stop()
        self.dev.link_mbps = 10000
        self.ctl.configure(1, sample_rate=160_000_000)
        with self.assertRaisesRegex(ControlError, 'packing split16 is set by hand; it is for whole slices above 160'):
            self.ctl.start('split16')

    def test_a_reduced_packing_where_no_lossless_one_fits(self):
        """160 Msps on 2.5 Gbit/s: the radio streams raw and the unit's senders reduce it to 14 bits."""
        self.loaded(1)
        self.ctl.configure(1, sample_rate=160_000_000)
        self.dev.radio_commands.clear()
        self.dev.link_mbps = 2500
        self.ctl.start()
        self.assertEqual(self.dev.radio_commands, [('stream', (0,))])
        self.assertFalse(self.dev.wa_up)
        self.assertEqual(self.ctl.state()['stream']['packing'], '14')
        text = ' '.join(self.dev.pump_argv)
        self.assertIn('--send 10.77.0.1 10.77.0.10 7700 --ports 8 --senders 2 --format 14 --datagram 9188 --cpu 3', text)
        self.assertNotIn('--export', text)
        # a rate a lossless packing carries: restarted with that one
        self.ctl.configure(1, sample_rate=80_000_000)
        self.assertEqual(self.ctl.state()['stream']['packing'], 'full')
        self.assertIn('--export eth1', ' '.join(self.dev.pump_argv))
        self.ctl.stop()
        self.assertFalse(self.dev.streaming or self.dev.route_armed)

    def test_small_datagrams(self):
        """export.piece: every packing leaves through the senders, in pieces a small MTU carries."""
        self.loaded(0, narrow0=True)
        self.dev.mtu = 1500
        self.ctl.config = replace(self.config, export=replace(self.config.export, piece=1456))
        self.ctl.start()
        self.assertEqual(self.ctl.state()['stream']['packing'], 'raw')
        text = ' '.join(self.dev.pump_argv)
        self.assertIn('--send 10.77.0.1 10.77.0.10 7700 --ports 8 --senders 2 --piece 1456 --cpu 3', text)
        self.assertNotIn('--format', text)

    def test_link_cap_from_the_configuration(self):
        """export.link_mbps below the port's speed is the link (an adapter that carries less)."""
        self.loaded(1)
        self.ctl.configure(1, sample_rate=160_000_000)
        self.ctl.config = replace(self.config, export=replace(self.config.export, link_mbps=5000))
        self.ctl.start()
        self.assertEqual(self.ctl.state()['stream']['packing'], 'full')

    def test_a_port_without_a_speed_counts_as_10g(self):
        self.loaded(1)
        self.dev.link_mbps = None
        self.ctl.start()
        self.assertEqual(self.ctl.state()['stream']['packing'], 'half')

    def test_packing_override(self):
        self.loaded(0, narrow0=True)
        self.ctl.start('full')
        self.assertEqual(self.dev.radio_commands, [('stream', (2,))])
        self.assertEqual(self.ctl.state()['stream']['packing'], 'full')
        with self.assertRaises(ValueError):
            self.ctl.start('lzma')

    def test_packing_set_by_hand_in_the_configuration(self):
        """export.packing is every stream's packing, whatever the link: the state says it was set
        by hand, and a band switch keeps the stream running where the packers carry the rate."""
        self.ctl.config = replace(self.config, export=replace(self.config.export, packing='half'))
        self.loaded(0, narrow0=True)
        self.dev.link_mbps = 1000                       # not consulted
        self.ctl.start()
        stream_state = self.ctl.state()['stream']
        self.assertEqual((stream_state['packing'], stream_state['packing_manual'], stream_state['link_mbps']),
                         ('half', True, 1000))
        self.ctl.configure(1)                           # 320 Msps: still half, switched mid-stream
        self.assertEqual(self.dev.radio_commands, [('stream', (1,))])
        self.assertEqual(self.ctl.state()['radio']['band'], 1)
        self.ctl.stop()
        self.assertFalse(self.ctl.state()['stream']['packing_manual'])

    def test_packing_set_by_hand_stays_across_a_restart(self):
        """`start --packing` holds for that stream, also where a new rate restarts it."""
        self.loaded(0, narrow0=True)
        self.ctl.start('half')
        self.ctl.configure(0, sample_rate=80_000_000)
        self.assertEqual([c for c in self.dev.radio_commands if c[0] == 'stream'], [('stream', (1,)), ('stream', (1,))])
        self.assertEqual((self.ctl.state()['stream']['packing'], self.ctl.state()['stream']['packing_manual']),
                         ('half', True))
        self.ctl.stop()
        self.ctl.start()                                # the next stream is chosen automatically again
        self.assertEqual((self.ctl.state()['stream']['packing'], self.ctl.state()['stream']['packing_manual']),
                         ('raw', False))

    def test_full_by_hand_beyond_the_packers_is_refused(self):
        self.ctl.config = replace(self.config, export=replace(self.config.export, packing='full'))
        self.loaded(1)                                  # 320 Msps
        with self.assertRaisesRegex(ControlError, 'only up to 160 Msps'):
            self.ctl.start()
        self.assertEqual(self.dev.radio_commands, [])

    def test_mid_stream_change_the_link_cannot_carry(self):
        """Refused before the stream is touched: it keeps running as it was."""
        self.loaded(0, narrow0=True)
        self.dev.link_mbps = 1500
        self.ctl.start()
        for change in (lambda: self.ctl.configure(1), lambda: self.ctl.configure(0, sample_rate=320_000_000)):
            with self.assertRaises(ControlError):
                change()
            self.assertEqual(self.dev.radio_commands, [('stream', (0,))])
            self.assertTrue(self.dev.streaming)
            self.assertEqual((self.ctl.state()['radio']['band'], self.ctl.state()['stream']['packing']), (0, 'raw'))

    def test_start_loads_when_needed(self):
        self.ctl.start()
        self.assertEqual(self.unit.module_replacements, 1)
        self.assertEqual(self.commands(), [name for name, _ in STOCK_LOAD] + ['stream'])
        self.assertTrue(self.ctl.state()['stream']['running'])

    def test_small_mtu_refused(self):
        self.loaded(0)
        self.dev.mtu = 1500
        with self.assertRaisesRegex(stream.StreamError, 'MTU is 1500'):
            self.ctl.start()
        self.assertFalse(self.dev.streaming)
        self.assertEqual(self.dev.radio_commands, [])

    def test_ctl_timeout_while_the_stream_sets_up(self):
        self.loaded(0)
        self.dev.setup_timeouts = 2
        self.ctl.start()
        self.assertTrue(self.ctl.state()['stream']['running'])

    def test_stream_ending_on_its_own(self):
        self.loaded(0)
        self.ctl.start()
        self.unit.end_stream(3)                              # the producer saw an overrun
        self.ctl.poll()
        state = self.ctl.state()
        self.assertFalse(state['stream']['running'])
        self.assertEqual(state['error'], 'the stream ended: overrun')
        self.ctl.start()
        self.assertTrue(self.ctl.state()['stream']['running'])
        self.assertEqual(self.unit.module_replacements, 1)

    def test_wa_left_in_the_packer(self):
        self.loaded(1)
        self.ctl.start()
        self.dev.wa_stuck = True
        self.ctl.stop()
        self.assertIn('stream clean-up: the WA did not leave the packer; reload the firmware', self.logs())
        self.assertTrue(self.dev.route_armed, 'the route stays while a core may read the pool')
        self.assertFalse(self.ctl.state()['stream']['running'])

    def test_unlocked_synthesizer_is_reported(self):
        self.loaded(1)
        self.dev.sx_status[2] = 2
        self.dev.unlocking[2] = 2             # and its retunes do not lock either: only a power cycle helps
        self.ctl.start()
        state = self.ctl.state()
        self.assertTrue(state['stream']['running'])
        self.assertEqual(state['radio']['synth_locked'], [True, True, False])
        self.assertIn('band 2 synthesizer unlocked', state['error'])
        self.assertIn('power-cycle', state['error'])
        self.ctl.stop()
        self.ctl.load()
        self.assertEqual(self.ctl.state()['radio']['synth_locked'], [True, True, False],
                         'a reload does not reset the A-dies')


class TwoPorts(ControllerTest):
    """export.second: a stream that the first link does not carry leaves by two ports of the unit,
    the driver's export sharing it by their links and the unit's senders taking them in turn."""
    SECOND = host_config.ExportPath('eth2', '10.77.1.1', '10.77.1.10', '02:00:00:00:00:02')
    BOTH = ('--export eth1 10.77.0.1 10.77.0.10 02:00:00:00:00:01 7700 '
            '--export eth2 10.77.1.1 10.77.1.10 02:00:00:00:00:02 7700')
    CROSSED = ('--export eth2 10.77.0.1 10.77.0.10 02:00:00:00:00:01 7700 '
               '--export eth1 10.77.1.1 10.77.1.10 02:00:00:00:00:02 7700')

    def two(self, first=None, **second):
        """The configuration with a second path (`second`: its fields as they differ), and the
        first's link_mbps."""
        export = replace(self.config.export, link_mbps=first, second=replace(self.SECOND, **second))
        self.ctl.config = replace(self.config, export=export)

    def links(self, first, second):
        self.dev.link_mbps = first
        self.dev.ports['eth2'].speed = second

    def at(self, rate, band=1):
        self.loaded(band)
        self.ctl.configure(band, sample_rate=rate)
        self.dev.radio_commands.clear()
        self.events.clear()

    def argv(self):
        return ' '.join(self.dev.pump_argv)

    def asked(self, word):
        return [c for c in self.unit.log if isinstance(c, str) and word in c]

    def test_a_stream_either_link_carries_leaves_by_both_and_needs_one(self):
        """With a second path a stream leaves by both ports also where one link carries it: either
        cable may then go and the stream is whole. The record says it needs one of the two."""
        self.loaded(0, narrow0=True)
        self.ctl.start()
        alone = self.argv()
        self.assertNotIn('eth2', alone)
        self.assertEqual((self.ctl.state()['stream']['interfaces'], self.ctl.state()['stream']['needs']), (['eth1'], 1))
        self.ctl.stop()
        self.events.clear()
        self.two()
        self.dev.far_macs = {'eth1': '02:00:00:00:00:01', 'eth2': '02:00:00:00:00:02'}
        self.ctl.start()
        self.assertIn(self.BOTH, self.argv())
        stream_state = self.ctl.state()['stream']
        self.assertEqual((stream_state['interfaces'], stream_state['needs'], stream_state['link_mbps'],
                          stream_state['second_mbps']), (['eth1', 'eth2'], 1, 10000, 10000))
        self.assertTrue(any('leaves by eth1 and eth2' in text and 'which either carries alone' in text
                            for text in self.logs()), self.logs())
        self.assertEqual(json.loads(self.unit.files['/tmp/w1700k-state.json'])['needs'], 1)

    def test_a_stream_by_one_path_leaves_by_the_port_its_cable_is_on(self):
        """With one path, the port is the one whose far end is the host's: the one the configuration
        names where that answers or nothing can be told, else the unit's other stream port. The
        driver's export goes by that port, and the unit's senders by a host route to it."""
        first = '02:00:00:00:00:01'
        self.loaded(0, narrow0=True)
        for what, far, port in (('as configured', {'eth1': first}, 'eth1'), ('on the other port', {'eth2': first}, 'eth2'),
                                ('nothing answers', {}, 'eth1'), ('another machine there', {'eth2': '02:00:00:00:00:99'}, 'eth1')):
            with self.subTest(what):
                self.dev.far_macs = far
                self.ctl.start()
                self.assertIn(f'--export {port} 10.77.0.1 10.77.0.10 {first} 7700', self.argv())
                self.assertEqual(self.ctl.state()['stream']['interfaces'], [port])
                said = any('is at the far end of eth2, not of eth1' in text for text in self.logs())
                self.assertEqual(said, port == 'eth2')
                self.ctl.stop()
                self.events.clear()
        # A stream the unit's senders carry: by a route to the port.
        self.ctl.configure(0, sample_rate=80_000_000)
        self.dev.link_mbps = 1000
        self.dev.ports['eth2'].speed = 1000
        self.dev.far_macs = {'eth2': first}
        self.ctl.start()
        self.assertEqual((self.ctl.state()['stream']['interfaces'], self.dev.routes), (['eth2'], {'10.77.0.10': 'eth2'}))

    def test_raw_by_two_ports_where_one_link_does_not_carry_it(self):
        """160 Msps raw is 5.17 Gbit/s: by one 5 Gbit/s link it would be packed (full); by two,
        each given 97 % of its link by the driver, it goes raw. Another session finds the paths."""
        self.at(160_000_000)
        self.links(5000, 5000)
        self.two()
        self.ctl.start()
        self.assertEqual(self.ctl.state()['stream']['packing'], 'raw')
        self.assertIn(self.BOTH + ' --ports 8 --drain-ms 3000 --export-cpu 2 --cpu 3', self.argv())
        self.assertNotIn('--link', self.argv())
        self.assertNotIn('--send', self.argv())
        self.assertIn('packing raw leaves by eth1 and eth2: 5.17 Gbit/s of the 9.70 the two carry', self.logs())
        self.assertEqual(self.dev.sender_addresses, [], "the driver's export needs no address on the port")
        self.assertEqual(len(self.asked('--info')), 1, "the driver's word that it exports by two ports")
        other = Controller(self.ctl.config, unit=self.unit)
        other.attach()
        self.assertEqual(other.state()['stream']['interfaces'], ['eth1', 'eth2'])
        other.close()
        self.ctl.stop()
        self.assertEqual(self.ctl.state()['stream']['interfaces'], [])

    def test_a_stop_says_when_the_two_ports_sent_less_than_they_were_handed(self):
        """By two ports the datagrams of the driver's export and of the unit's senders are counted
        together against what the two ports sent, and each port's part is named."""
        self.at(160_000_000)
        self.links(5000, 5000)
        self.two()
        self.dev.stream_counts = {'export': {'slices': 600_000},
                                  'send': {'senders': 2, 'slices': 400_000, 'datagrams': 400_000}}
        self.dev.stream_frames = {'eth1': 500_000, 'eth2': 300_000}
        self.ctl.start()
        self.ctl.stop()
        self.assertTrue([line for line in self.logs() if line.startswith(
            '200000 of the 1000000 datagrams handed to the unit\'s ports did not leave it (20 %): eth1 sent 500000 '
            'and eth2 sent 300000 frames.')], self.logs())
        self.events.clear()
        self.dev.stream_frames = {'eth1': 500_200, 'eth2': 500_000}
        self.ctl.start()
        self.ctl.stop()
        self.assertFalse([line for line in self.logs() if 'did not leave' in line])
        self.dev.ports.pop('eth2')                          # a port whose count cannot be read: nothing is said
        self.assertEqual(self.ctl.stream.port_frames(['eth1', 'eth2']), {'eth1': self.dev.ports['eth1'].sent})

    def test_the_packing_is_chosen_for_what_the_two_carry(self):
        """The driver's export: the two links together, 97 % of each. The unit's senders, which take
        the paths in turn: twice the lesser, and only where they reach the second's far end."""
        for first, second, rate, packing, paths in (
                (10000, 10000, 320_000_000, 'raw', 2), (10000, 5000, 320_000_000, 'raw', 2),
                (5000, 5000, 160_000_000, 'raw', 2), (2500, 2500, 160_000_000, 'full', 2),
                (2500, 2500, 80_000_000, 'raw', 2), (2500, 2500, 320_000_000, 'split', 2),
                (5000, 2500, 320_000_000, 'split', 1), (1000, 1000, 80_000_000, '16', 2),
                (1000, 1000, 160_000_000, '8', 2), (10000, 10000, 160_000_000, 'raw', 1)):
            with self.subTest(links=(first, second), rate=rate):
                self.assertEqual(packing_for(rate, first, None, second), packing)
                self.assertEqual(paths_for(packing, rate, first, None, second), paths)
        self.assertEqual(packing_for(80_000_000, 1000, None, 1000, senders_second=False), '8')
        self.assertEqual(packing_for(80_000_000, 1000, 1456, 1000), packing_for(80_000_000, 1000, 1456),
                         'a stream in pieces has one path')
        self.assertFalse(packing_fits('raw', 320_000_000, 5000, None, 5000), '10.34 Gbit/s of 9.70')
        with self.assertRaisesRegex(ControlError, r'320 Msps needs 4\.59 Gbit/s .*the two paths carry 1 and 1 '):
            packing_for(320_000_000, 1000, None, 1000)

    def test_what_a_paths_far_end_takes_is_told_the_driver(self):
        """link_mbps of either path: the packing is chosen for it, and the driver gives that path no
        more than 97 % of it (--link)."""
        self.at(160_000_000)
        self.two(first=4500, link_mbps=4000)
        self.ctl.start()
        self.assertEqual(self.ctl.state()['stream']['packing'], 'raw')
        self.assertIn('--export eth1 10.77.0.1 10.77.0.10 02:00:00:00:00:01 7700 --link 4500 '
                      '--export eth2 10.77.1.1 10.77.1.10 02:00:00:00:00:02 7700 --link 4000 --ports 8', self.argv())
        self.assertEqual(self.ctl.state()['stream']['second_mbps'], 4000)

    def test_without_a_usable_second_port_the_stream_leaves_by_one_and_says_so(self):
        """Its port down or missing, its MTU or its far end's too small for the packing: the stream
        is started by the first path, packed for that one, and the reason is said."""
        self.at(160_000_000)
        self.links(5000, 5000)
        self.two()
        port = self.dev.ports['eth2']
        for what, spoil, said in (
                ('down', lambda: setattr(port, 'up', False), 'export.second: eth2 is down'),
                ('missing', lambda: self.dev.ports.pop('eth2'), 'export.second: the unit has no interface eth2'),
                ('a small MTU', lambda: setattr(port, 'mtu', 1500),
                 'export.second: eth2 MTU is 1500; packing raw needs'),
        ):
            with self.subTest(what):
                spoil()
                self.ctl.start()
                self.assertEqual(self.ctl.state()['stream']['packing'], 'full')
                self.assertEqual(self.ctl.state()['stream']['interfaces'], ['eth1'])
                self.assertNotIn('eth2', self.argv())
                self.assertTrue(any(said in text and text.endswith('the stream leaves by eth1 alone')
                                    for text in self.logs()), self.logs())
                self.ctl.stop()
                self.events.clear()
                self.dev.ports['eth2'] = port = host_fake.FakePort(5000)
        # the second path's far end on this host, with an MTU that drops the stream's datagrams
        self.two(dst_mac=None)
        here = {'10.77.1.10': ('enx1', '02:00:00:00:00:12', 1500)}
        with mock.patch('w1700k.controller.local_link_for', side_effect=lambda ip: here[ip]):
            self.ctl.start()
        self.assertEqual(self.ctl.state()['stream']['packing'], 'full')
        self.assertIn("this host's enx1 has an MTU of 1500", ' '.join(self.logs()))

    def test_a_driver_or_a_tool_from_before_two_ports(self):
        """The driver's export by two ports needs W1700K_SDR_CAP_EXPORT_PLAN; the unit's senders by
        two need only mt7996-stream of this build, which says what the driver can do (--info)."""
        self.at(160_000_000)
        self.links(5000, 5000)
        self.two()
        self.dev.capabilities &= ~stream.CAP_EXPORT_PLAN
        self.ctl.start()
        self.assertEqual((self.ctl.state()['stream']['packing'], self.ctl.state()['stream']['interfaces']),
                         ('full', ['eth1']))
        self.assertIn("the unit's driver does not export by two ports (W1700K_SDR_CAP_EXPORT_PLAN): install the "
                      'module of this build: the stream leaves by eth1 alone', self.logs())
        self.ctl.stop()
        self.ctl.configure(1, sample_rate=80_000_000)
        self.links(1000, 1000)
        self.ctl.start()
        self.assertEqual((self.ctl.state()['stream']['packing'], self.ctl.state()['stream']['interfaces']),
                         ('16', ['eth1', 'eth2']), 'the senders by two all the same')
        self.ctl.stop()
        self.dev.stream_tool = 'old'
        self.events.clear()
        self.ctl.start()
        self.assertEqual((self.ctl.state()['stream']['packing'], self.ctl.state()['stream']['interfaces']),
                         ('8', ['eth1']))
        self.assertIn('install the clients of this build', ' '.join(self.logs()))

    def test_the_two_paths_take_the_ports_as_they_are_cabled(self):
        """The driver's export is addressed by MAC, port by port: by the wrong port it arrives
        nowhere. Each port is asked who is at its far end before such a start, and with the two
        cables the other way round each path takes the other's port and keeps its addresses.
        Anything but a clean exchange is left as configured, and said where it is known wrong."""
        first, second = '02:00:00:00:00:01', '02:00:00:00:00:02'
        self.at(160_000_000)
        self.links(5000, 5000)
        self.two()
        for what, far, argv, said in (
                ('as configured', {'eth1': first, 'eth2': second}, self.BOTH, None),
                ('the other way round', {'eth1': second, 'eth2': first}, self.CROSSED,
                 'the cables are the other way round: eth2 reaches 10.77.0.10 and eth1 reaches 10.77.1.10'),
                ('nothing answers', {}, self.BOTH, None),
                ('one port answers', {'eth1': second}, self.BOTH,
                 'eth1 reaches 02:00:00:00:00:02, not 02:00:00:00:00:01'),
                ('another machine', {'eth1': '02:00:00:00:00:99', 'eth2': second}, self.BOTH,
                 'eth1 reaches 02:00:00:00:00:99')):
            with self.subTest(what):
                self.dev.far_macs = far
                self.ctl.start()
                self.assertIn(argv, self.argv())
                log = ' '.join(self.logs())
                if said:
                    self.assertIn(said, log)
                else:
                    self.assertNotIn('reaches', log)
                self.ctl.stop()
                self.events.clear()
        # A split stream's senders go through the unit's network stack: each path's far end gets a
        # route by the port it is cabled to, and the stream leaves by both as the export does.
        self.ctl.configure(1, sample_rate=320_000_000)
        self.links(2500, 2500)
        self.dev.far_macs = {'eth1': second, 'eth2': first}
        self.ctl.start()
        self.assertIn(self.CROSSED.replace(' 7700 ', ' 7700 --link 1627 ') + ' --link 1627 --ports 8', self.argv())
        self.assertEqual(self.dev.routes, {'10.77.0.10': 'eth2', '10.77.1.10': 'eth1'})
        self.assertEqual(self.ctl.state()['stream']['interfaces'], ['eth2', 'eth1'])

    def test_the_senders_by_two_paths(self):
        """80 Msps on two 1 Gbit/s links: 16 bits, half of it by each path; the second port is
        given the address its senders send from. Where the second's far end is not in the network of
        its address the senders cannot reach it, and the stream is 8 bits by one path."""
        self.at(80_000_000)
        self.links(1000, 1000)
        self.two()
        self.ctl.start()
        self.assertEqual(self.ctl.state()['stream']['packing'], '16')
        self.assertIn('--send 10.77.0.1 10.77.0.10 7700 --send 10.77.1.1 10.77.1.10 7700 --ports 8 --senders 2 '
                      '--format 16 --datagram 9188 --cpu 3', self.argv())
        self.assertNotIn('--export', self.argv())
        self.assertEqual(self.dev.sender_addresses, [('eth2', '10.77.1.1/24')])
        self.assertEqual(self.dev.routes, {'10.77.0.10': 'eth1', '10.77.1.10': 'eth2'},
                         'the senders go by the routing table: a route for each path, by its port')
        self.ctl.stop()
        self.two(dst_ip='10.77.2.10')
        self.ctl.start()
        self.assertEqual((self.ctl.state()['stream']['packing'], self.ctl.state()['stream']['interfaces']),
                         ('8', ['eth1']))
        self.assertNotIn('--send 10.77.1.1', self.argv())

    def test_a_split_stream_by_two_ports(self):
        """320 Msps on two 2.5 Gbit/s links (a W1701K's two ports): the radio's chunks by the
        driver's export over both, the senders' by both in turn: 2.3 Gbit/s each."""
        self.at(320_000_000)
        self.links(2500, 2500)
        self.two()
        self.dev.far_macs = {'eth1': '02:00:00:00:00:01', 'eth2': '02:00:00:00:00:02'}
        self.ctl.start()
        self.assertEqual(self.ctl.state()['stream']['packing'], 'split')
        self.assertIn(self.paced(1627, 1627) + ' --ports 8 --drain-ms 3000 --send 10.77.0.1 10.77.0.10 7700 '
                      '--send 10.77.1.1 10.77.1.10 7700 --ports 8 --senders 2 --format 14 --split', self.argv())
        self.assertEqual(self.dev.sender_addresses, [('eth2', '10.77.1.1/24')])

    def paced(self, first, second):
        return (f'--export eth1 10.77.0.1 10.77.0.10 02:00:00:00:00:01 7700 --link {first} '
                f'--export eth2 10.77.1.1 10.77.1.10 02:00:00:00:00:02 7700 --link {second}')

    def test_a_split_streams_export_is_told_what_the_senders_leave_of_each_link(self):
        """The driver's export of a split stream is told, of each link, what the senders leave of
        the 97.5 % a stream may take: they send 0.86 Gbit/s by each path. The export, held to 97 %
        of what it is told, and the senders together then stay within that share of the port, and
        the export still has room for all of its own. The state keeps the links as they are."""
        self.at(320_000_000)
        self.dev.far_macs = {'eth1': '02:00:00:00:00:01', 'eth2': '02:00:00:00:00:02'}
        senders = stream.split_rates(320_000_000)[1] / 2e6
        self.assertAlmostEqual(senders, 859.2, places=1)
        for first, second, told in ((2500, 2500, (1627, 1627)), (5000, 2500, (4139, 1627)),
                                    (5000, 5000, (4139, 4139))):
            with self.subTest(links=(first, second)):
                self.links(first, second)
                self.two()
                self.ctl.start('split')
                self.assertIn(self.paced(*told) + ' --ports 8', self.argv())
                for link, mbps in zip((first, second), told):
                    self.assertLessEqual(mbps * 0.97 + senders, link * 0.975)
                self.assertGreaterEqual(sum(told) * 0.97 * 1e6, stream.split_rates(320_000_000)[0])
                state = self.ctl.state()['stream']
                self.assertEqual((state['link_mbps'], state['second_mbps']), (first, second))
                self.ctl.stop()
        # What a path's far end takes (link_mbps) is the link the senders' share comes off.
        self.links(5000, 5000)
        self.two(first=4500, link_mbps=4000)
        self.ctl.start('split')
        self.assertIn(self.paced(3637, 3134) + ' --ports 8', self.argv())

    def test_split16_by_two_ports(self):
        """split16 by hand on two 5 Gbit/s links, neither of which carries its 5.2 Gbit/s alone: by
        both, as split goes by two, the driver's export told what the senders (at 16 bits, 0.82 Gbit/s
        by each path) leave of each link; refused on two links that do not carry it between them.
        This is split's rule applied to split16: by two ports it has not been run on a unit."""
        self.at(320_000_000)
        self.dev.far_macs = {'eth1': '02:00:00:00:00:01', 'eth2': '02:00:00:00:00:02'}
        senders = stream.split_rates(320_000_000, 'split16')[1] / 2e6
        self.assertAlmostEqual(senders, 816.0, places=1)
        self.links(5000, 5000)
        self.two()
        self.ctl.start('split16')
        self.assertIn(self.paced(4184, 4184) + ' --ports 8 --drain-ms 3000 --send 10.77.0.1 10.77.0.10 7700 '
                      '--send 10.77.1.1 10.77.1.10 7700 --ports 8 --senders 2 --format 16 --split', self.argv())
        self.assertLessEqual(4184 * 0.97 + senders, 5000 * 0.975)
        self.assertGreaterEqual(2 * 4184 * 0.97 * 1e6, stream.split_rates(320_000_000, 'split16')[0])
        state = self.ctl.state()['stream']
        self.assertEqual((state['packing'], state['packing_manual'], state['needs']), ('split16', True, 2))
        self.ctl.stop()
        self.links(2500, 2500)
        self.two()
        with self.assertRaisesRegex(ControlError, r'packing split16 is set by hand, and it needs 5\.23 Gbit/s on the '
                                                  r'link, and the two paths carry 2\.5 and 2\.5 .*split is 14 bits in 4\.59'):
            self.ctl.start('split16')

    def test_a_running_stream_keeps_its_paths_through_a_band_switch(self):
        """A switch mid-stream keeps a packing that the stream's paths carry; one that needs a second
        path the stream does not have restarts it, by both."""
        self.ctl.bands[0] = radio.BandConfig(0, 2_442_000_000, 160_000_000).validate()
        self.ctl.bands[2] = radio.BandConfig(2, 6_105_000_000, 40_000_000).validate()
        self.at(160_000_000)
        self.links(5000, 5000)
        self.two()
        self.ctl.start()
        self.dev.radio_commands.clear()
        self.ctl.configure(0)
        self.assertEqual(self.commands(), [], 'switched under way')
        self.assertEqual(self.ctl.state()['stream']['interfaces'], ['eth1', 'eth2'])
        self.ctl.configure(2)                          # 40 Msps: one path carries it, the two still do
        self.assertEqual(self.commands(), [])
        self.ctl.stop()
        self.ctl.start()                               # started at 40 Msps: by both, and needs one
        stream_state = self.ctl.state()['stream']
        self.assertEqual((stream_state['interfaces'], stream_state['needs']), (['eth1', 'eth2'], 1))
        self.dev.radio_commands.clear()
        self.ctl.configure(0)                          # 160 Msps raw takes both: switched under way
        self.assertEqual(self.commands(), [])
        stream_state = self.ctl.state()['stream']
        self.assertEqual((stream_state['packing'], stream_state['interfaces'], stream_state['needs']),
                         ('raw', ['eth1', 'eth2'], 2))


class RfControl(ControllerTest):
    def test_tune_gain_filter_trim(self):
        """RF commands on our WM, with or without a stream."""
        self.loaded(1)
        self.ctl.tune(5_300_000_000)
        self.ctl.gain(lna=2, lpf=9)
        self.ctl.filter(80)
        self.assertEqual(self.ctl.trim(7), [0x10700] * 4)
        self.assertEqual(self.dev.rf_ops, [(rf.RF_TUNE, 1, 5_300_000_000 & 0xFFFFFFFF, 1), (rf.RF_GAIN, 1, 2, 9),
                                           (rf.RF_FILTER, 1, 80, 0), (rf.RF_TRIM, 1, 7, 0)])
        state = self.ctl.state()
        self.assertEqual((state['rf']['lo_hz'], state['stream']['center_hz']), (5_300_000_000, 5_300_000_000))
        self.assertEqual((state['rf']['agc'], state['rf']['lna'], state['rf']['lpf']), (False, 2, 9))
        self.assertEqual(state['rf']['filter_mhz'], 80)
        self.assertEqual(state['rf']['lo_range_hz'], list(self.ctl.lo_lock[1]))
        self.ctl.gain(agc=True)
        self.assertEqual(self.dev.rf_ops[-1], (rf.RF_GAIN, 1, rf.RF_GAIN_AGC, 0))
        self.assertEqual((self.ctl.state()['rf']['agc'], self.ctl.state()['rf']['lna']), (True, None))
        self.assertEqual(self.dev.radio_commands, [], 'RF control is no radio command')

    def test_the_filter_follows_the_sample_rate(self):
        """Each band's analog filter is as wide as its sample rate, at load and at a new rate: it
        is the anti-alias filter, and the width the roll-off correction applies to."""
        self.ctl.bands[0] = radio.BandConfig(0, 2_442_000_000, 40_000_000).validate()
        self.ctl.load(0)
        filters = {o[1]: o[2] for o in self.dev.rf_ops if o[0] == rf.RF_FILTER}
        self.assertEqual(filters, {0: 40, 1: 320, 2: 320})
        self.assertEqual((self.ctl.state()['rf']['filter_mhz'], self.ctl.state()['rf']['filter_follows_rate']), (40, True))
        self.dev.rf_ops.clear()
        self.ctl.configure(0, sample_rate=160_000_000)
        self.assertEqual([o for o in self.dev.rf_ops if o[0] == rf.RF_FILTER], [(rf.RF_FILTER, 0, 160, 0)])
        self.assertEqual(self.ctl.state()['rf']['filter_mhz'], 160)
        self.dev.rf_ops.clear()
        self.ctl.configure(2, sample_rate=320_000_000, capture_rate=640_000_000)     # 640/2: the widest
        self.assertEqual([o for o in self.dev.rf_ops if o[0] == rf.RF_FILTER], [], 'already 320 MHz')
        self.assertEqual(self.ctl.state()['rf']['filter_mhz'], 320)

    def test_a_filter_set_by_hand_holds_until_told_to_follow(self):
        self.ctl.bands[0] = radio.BandConfig(0, 2_442_000_000, 160_000_000).validate()
        self.ctl.load(0)
        self.ctl.filter(80)
        self.assertEqual((self.ctl.state()['rf']['filter_mhz'], self.ctl.state()['rf']['filter_follows_rate']), (80, False))
        self.dev.rf_ops.clear()
        self.ctl.configure(0, sample_rate=40_000_000)
        self.assertEqual([o for o in self.dev.rf_ops if o[0] == rf.RF_FILTER], [], 'kept across a new rate')
        self.assertEqual(self.ctl.state()['rf']['filter_mhz'], 80)
        self.ctl.filter_follow(True)                         # every band back to its rate
        self.assertEqual([o for o in self.dev.rf_ops if o[0] == rf.RF_FILTER], [(rf.RF_FILTER, 0, 40, 0)])
        self.assertEqual((self.ctl.state()['rf']['filter_mhz'], self.ctl.state()['rf']['filter_follows_rate']), (40, True))
        self.ctl.filter_follow(False)                        # nothing moves: the filters stay as they are
        self.assertEqual(len([o for o in self.dev.rf_ops if o[0] == rf.RF_FILTER]), 1)
        self.assertFalse(self.ctl.state()['rf']['filter_follows_rate'])
        # a controller that attaches later sees the choice
        other = Controller(self.config, unit=self.unit)
        other.attach()
        self.assertFalse(other.state()['rf']['filter_follows_rate'])
        other.close()

    def test_filter_follow_request(self):
        self.loaded(1)
        self.ctl.filter(80)
        handle(self.ctl, {'id': 1, 'op': 'filter_follow', 'on': True})
        self.assertEqual((self.ctl.state()['rf']['filter_mhz'], self.ctl.state()['rf']['filter_follows_rate']), (320, True))
        with self.assertRaises(ValueError):
            handle(self.ctl, {'id': 2, 'op': 'filter_follow', 'on': 'yes'})

    def test_while_streaming(self):
        self.loaded(0)
        self.ctl.start()
        self.ctl.tune(2_450_000_000)
        self.assertTrue(self.dev.streaming)
        self.assertEqual(self.dev.lo[0], 2_450_000_000)
        self.assertEqual(self.ctl.state()['rf']['lo_range_hz'], list(self.ctl.lo_lock[0]))

    def test_status(self):
        self.loaded(1)
        self.ctl.tune(5_300_000_000)
        self.ctl.gain(lna=2, lpf=9)
        self.ctl.filter(80)
        out = self.ctl.rf_status()
        self.assertEqual(out, {'band': 1, 'vco_hz': 8_480_000_000, 'vco': 'locked', 'firmware_lo_khz': 5_300_000,
                               'filter_codes': [2] * 4, 'gain': ['lna 2 lpf 9'] * 4})
        self.assertEqual(self.dev.rf_ops[-2:], [(rf.RF_STATUS, 1, 0, 0), (rf.RF_LOCKS, 0, 0, 0)])

    def test_refusals(self):
        self.loaded(1)
        for call in (lambda: self.ctl.tune(3_000_000_000), lambda: self.ctl.filter(30),
                     lambda: self.ctl.gain(lna=2), lambda: self.ctl.gain(lna=5, lpf=0)):
            with self.assertRaises(ValueError):
                call()
        self.assertEqual(self.dev.rf_ops, [])

    def test_not_loaded(self):
        with self.assertRaisesRegex(ControlError, 'not loaded'):
            self.ctl.tune(5_300_000_000)

    def test_synth_unlocked(self):
        self.loaded(1)
        self.dev.unlocking[1] = 1
        with self.assertRaisesRegex(rf.SynthUnlocked, 'band 1 synthesizer unlocked: the VCO did not lock at '
                                                      '5300.000 MHz \\(too low\\)'):
            self.ctl.tune(5_300_000_000)
        state = self.ctl.state()
        self.assertEqual(state['radio']['synth_locked'], [True, False, True])
        self.assertEqual(state['rf']['lo_hz'], 5_250_000_000)
        del self.dev.unlocking[1]
        self.ctl.tune(5_300_000_000)
        self.assertEqual(self.ctl.state()['radio']['synth_locked'], [True, True, True])


class PhaseKeeping(ControllerTest):
    """Each lock of a band's synthesizer leaves its chains at random in one of two phases half a
    turn apart; a retune by the frequency words alone (HOLD) leaves them as they are."""

    M = 1_000_000

    def two_channels(self, band=1):
        self.loaded(band)
        self.ctl.configure(band, sample_rate=80_000_000)
        self.ctl.start(channels=2)
        self.dev.rf_ops.clear()
        self.events.clear()
        return self.ctl.state()['rf']['relocks']

    def kinds(self):
        return [op[0] for op in self.dev.rf_ops if op[0] in (rf.RF_TUNE, rf.RF_HOLD)]

    def lo(self, mhz, band=1):
        return radio.actual_lo(band, mhz * self.M)

    def test_a_two_channel_stream_is_retuned_with_its_lock_kept(self):
        """Wherever the lock reaches: no new lock, the count of them unchanged, the LO the band's."""
        count = self.two_channels()
        locks = self.dev.locks[1]
        for mhz in (5260, 5234, 5266, 5250):
            self.ctl.tune(mhz * self.M)
            self.assertEqual(self.ctl.state()['rf']['lo_hz'], self.lo(mhz))
        self.assertEqual(self.kinds(), [rf.RF_HOLD] * 4)
        self.assertEqual((self.dev.locks[1], self.ctl.state()['rf']['relocks']), (locks, count))
        self.assertEqual(self.ctl.state()['radio']['lo_hz'], self.lo(5250))
        self.assertEqual(self.logs(), [])

    def test_beyond_the_locks_reach_it_locks_again_and_says_so(self):
        """The stream follows wherever it is tuned: past the reach the synthesizer locks again, the
        count moves and a warning names what may have happened. From there the lock is kept again."""
        count = self.two_channels()
        self.ctl.tune(5300 * self.M)
        self.assertEqual(self.kinds(), [rf.RF_HOLD, rf.RF_TUNE])
        self.assertEqual(self.ctl.state()['rf']['relocks'], count + 1)
        self.assertTrue(any('locked again' in line and 'half a turn' in line for line in self.logs()), self.logs())
        self.ctl.tune(5310 * self.M)
        self.assertEqual(self.kinds()[2:], [rf.RF_HOLD])
        self.assertEqual(self.ctl.state()['rf']['relocks'], count + 1)

    def test_one_channel_locks_again_as_it_always_did(self):
        self.loaded(1)
        count = self.ctl.state()['rf']['relocks']
        self.ctl.tune(5260 * self.M)
        self.ctl.start()
        self.ctl.tune(5255 * self.M)
        self.assertEqual(self.kinds(), [rf.RF_TUNE] * 2)
        self.assertEqual(self.ctl.state()['rf']['relocks'], count + 2)

    def test_keep_is_kept_or_refused(self):
        """Asked for by hand, with or without a stream: within reach the lock is kept; beyond it the
        tune is refused and nothing has moved."""
        self.loaded(1)
        count = self.ctl.state()['rf']['relocks']
        self.ctl.tune(5262 * self.M, 'keep')
        with self.assertRaisesRegex(ControlError, 'not reached from its lock'):
            self.ctl.tune(5300 * self.M, 'keep')
        self.assertEqual(self.kinds(), [rf.RF_HOLD] * 2)
        state = self.ctl.state()
        self.assertEqual((state['rf']['lo_hz'], state['rf']['relocks']), (self.lo(5262), count))

    def test_relock_is_a_new_lock_under_two_channels_too(self):
        count = self.two_channels()
        self.ctl.tune(5255 * self.M, 'relock')
        self.assertEqual(self.kinds(), [rf.RF_TUNE])
        self.assertEqual(self.ctl.state()['rf']['relocks'], count + 1)
        with self.assertRaisesRegex(ValueError, 'keep or relock'):
            self.ctl.tune(5255 * self.M, 'either')

    def test_a_lock_that_did_not_follow_is_locked_again(self):
        """Judged by the tuning voltage. The band is not left on a loop that may not hold: it is
        locked again at the target, counted and said; asked to keep the phase, that is an error."""
        count = self.two_channels()
        self.dev.hold_vtune[1] = 30
        self.ctl.tune(5260 * self.M)
        self.assertEqual(self.kinds(), [rf.RF_HOLD, rf.RF_TUNE])
        state = self.ctl.state()
        self.assertEqual((state['rf']['lo_hz'], state['rf']['relocks']), (self.lo(5260), count + 1))
        self.assertTrue(any('tuning voltage reads 30' in line for line in self.logs()), self.logs())
        with self.assertRaisesRegex(ControlError, 'locked again there'):
            self.ctl.tune(5265 * self.M, 'keep')
        self.assertEqual(self.ctl.state()['rf']['relocks'], count + 2)
        self.assertEqual(self.ctl.state()['rf']['lo_hz'], self.lo(5265))

    def test_a_band_with_no_lock_has_none_to_keep(self):
        count = self.two_channels()
        self.dev.unlocking[1] = 2
        with self.assertRaises(rf.SynthUnlocked):
            self.ctl.tune(5400 * self.M)
        self.dev.rf_ops.clear()
        del self.dev.unlocking[1]
        with self.assertRaisesRegex(ControlError, 'no lock to keep'):
            self.ctl.tune(5405 * self.M, 'keep')
        self.ctl.tune(5405 * self.M)
        self.assertEqual(self.kinds(), [rf.RF_TUNE])
        self.assertEqual(self.ctl.state()['rf']['relocks'], count + 2)

    def test_the_count_of_locks_is_each_bands_and_outlives_the_session(self):
        """Loading locks every band (and searches each one's range); another session reads on."""
        self.loaded(1)
        counts = dict(self.ctl.relocks)
        self.assertTrue(all(counts[b] > 0 for b in counts), counts)
        self.ctl.tune(5300 * self.M)
        self.ctl.close()
        self.ctl = Controller(self.config, emit=self.events.append, unit=self.unit)
        self.ctl.attach()
        self.assertEqual(self.ctl.relocks, {**counts, 1: counts[1] + 1})

    def test_a_configure_that_moves_the_lo_keeps_the_lock_too(self):
        count = self.two_channels()
        self.ctl.configure(1, lo_hz=5258 * self.M)
        self.assertEqual(self.kinds(), [rf.RF_HOLD])
        self.assertEqual(self.ctl.state()['rf']['relocks'], count)

    def test_rephase_starts_one_chain_again_and_is_counted_with_the_locks(self):
        """What a new lock does to every chain's phase, done to one: whoever measured a phase
        between the channels sees by the count that it may have turned."""
        count = self.two_channels()
        self.ctl.rephase()
        handle(self.ctl, {'op': 'rephase', 'chain': 0})
        self.assertEqual(self.dev.rephases, [(1, 1), (1, 0)])
        self.assertEqual(self.ctl.state()['rf']['relocks'], count + 2)
        self.assertEqual(self.kinds(), [], 'no retune')
        self.assertTrue(self.dev.streaming)
        for chain in (4, -1, True):
            with self.assertRaises(ValueError):
                self.ctl.rephase(chain)
        self.assertEqual(len(self.dev.rephases), 2)

    def test_rephase_needs_a_loaded_radio(self):
        with self.assertRaisesRegex(ControlError, 'not loaded'):
            self.ctl.rephase()

    def test_serve_takes_the_phase_of_a_tune(self):
        self.loaded(1)
        handle(self.ctl, {'op': 'tune', 'hz': 5260 * self.M, 'phase': 'keep'})
        handle(self.ctl, {'op': 'tune', 'hz': 5270 * self.M})
        self.assertEqual(self.kinds(), [rf.RF_HOLD, rf.RF_TUNE])


class BandSwitch(ControllerTest):
    def test_mid_stream_switch(self):
        """A ready band at the same sample rate: one RF band command, the stream keeps running."""
        self.loaded(1)
        self.ctl.start()
        self.ctl.configure(2)
        self.assertTrue(self.dev.streaming)
        self.assertEqual(self.dev.rf_ops[-2:], [(rf.RF_BAND, 2, 0, 0), (rf.RF_LOCKS, 0, 0, 0)])
        self.assertEqual(self.dev.icap_band, 2)
        self.assertEqual(self.dev.radio_commands, [('stream', (1,))])
        self.assertTrue(any(t.startswith('capturing band 2 from ICAP0 write pointer 0x') for t in self.logs()))
        state = self.ctl.state()
        self.assertEqual((state['radio']['band'], state['stream']['center_hz']), (2, 6_105_000_000))
        self.assertEqual(self.unit.module_replacements, 1)

    def test_raw_stream_to_a_wide_band_restarts_packed(self):
        self.loaded(0, narrow0=True)
        self.ctl.start()
        self.ctl.configure(1)
        self.assertEqual(self.dev.radio_commands, [('stream', (0,)), ('select', (1,)), ('stream', (1,))])
        self.assertEqual(self.dev.icap_band, 1)
        self.assertEqual(self.ctl.state()['stream']['packing'], 'half')
        self.assertEqual(self.unit.module_replacements, 1)

    def test_idle_switch(self):
        self.loaded(1)
        self.ctl.configure(0)
        self.assertEqual(self.dev.radio_commands, [('select', (0,))])
        self.assertEqual(self.ctl.state()['radio']['band'], 0)
        self.ctl.configure(0, 320_000_000, 2_442_000_000)
        self.assertEqual(len(self.dev.radio_commands), 1, 'already captured')

    def test_new_rate_on_the_running_band(self):
        """Stop, RATE and CAPTURE of that band, SELECT, start again with the new rate's packing; no
        SETUP, the LO stays."""
        self.loaded(1)
        self.ctl.start()
        self.ctl.configure(1, sample_rate=160_000_000)
        self.assertEqual(self.dev.radio_commands, [('stream', (1,)), ('rate', (1, 2)), ('capture', (1, 2)),
                                                   ('select', (1,)), ('stream', (0,))])
        state = self.ctl.state()
        self.assertTrue(state['stream']['running'])
        self.assertEqual((state['radio']['lo_hz'], state['radio']['sample_rate']), (5_250_000_000, 160_000_000))
        self.assertEqual((state['stream']['sample_rate'], state['stream']['packing']), (160_000_000, 'raw'))
        self.assertEqual(self.unit.module_replacements, 1)

    def test_lo_alone_mid_stream(self):
        """A new LO is one TUNE, the stream keeps running; the band keeps the LO the grid realises."""
        self.loaded(1)
        self.ctl.start()
        self.ctl.configure(1, lo_hz=5_530_000_007)
        self.assertEqual(self.dev.radio_commands, [('stream', (1,))])
        self.assertEqual(self.dev.rf_ops[-1], (rf.RF_TUNE, 1, 5_530_000_007 & 0xFFFFFFFF, 1))
        state = self.ctl.state()
        self.assertTrue(state['stream']['running'])
        lo = radio.actual_lo(1, 5_530_000_007)
        self.assertEqual((state['radio']['lo_hz'], state['rf']['lo_hz']), (lo, lo))
        self.assertLess(abs(lo - 5_530_000_007), radio.lo_step(1, lo))

    def test_failed_rate_is_not_ready(self):
        """A band whose RATE failed is not ready; configuring it again runs RATE again."""
        self.loaded(1)
        self.dev.radio_failures['rate'] = (RADIO_ERR_HW, 2, 0x14CA7)
        with self.assertRaises(ControlError):
            self.ctl.configure(1, sample_rate=160_000_000)
        self.assertEqual(self.ctl.state()['radio']['bands_ready'], [0, 2])
        other = Controller(self.config, unit=self.unit)
        other.attach()
        self.assertEqual(other.state()['radio']['bands_ready'], [0, 2], 'saved so')
        other.close()
        self.ctl.configure(1, sample_rate=160_000_000)
        self.assertEqual(self.commands(), ['rate', 'rate', 'capture', 'select'])
        self.assertEqual(self.ctl.state()['radio']['bands_ready'], [0, 1, 2])

    def test_configure_before_load_loads(self):
        self.ctl.configure(2, 320_000_000)
        self.assertIn(setup(2, 6_105_000_000, 3), self.dev.radio_commands)
        self.assertEqual(self.dev.radio_commands[-1], ('select', (2,)))
        self.assertTrue(self.ctl.state()['radio']['loaded'])

    def test_bad_configuration(self):
        self.loaded(1)
        for bad in (dict(sample_rate=640_000_000), dict(lo_hz=3_000_000_000), dict(lo_hz=2_079_999_999)):
            with self.assertRaises(ValueError):
                self.ctl.configure(0, **bad)
        self.assertEqual(self.dev.radio_commands, [])

    def test_half_640_on_band_2(self):
        """640/2: RATE and CAPTURE at the 320 MHz class, the stream at 320 Msps, packed half; the
        320 Msps class again is another RATE. Other bands refuse it before any command."""
        self.loaded(2)
        self.ctl.start()
        self.ctl.configure(2, 320_000_000, capture_rate=640_000_000)
        self.assertEqual(self.dev.radio_commands[1:], [('rate', (2, 4)), ('capture', (2, 4)), ('select', (2,)),
                                                       ('stream', (1,))])
        state = self.ctl.state()
        self.assertEqual((state['radio']['sample_rate'], state['radio']['capture_rate'], state['stream']['packing']),
                         (320_000_000, 640_000_000, 'half'))
        self.dev.radio_commands.clear()
        self.ctl.configure(2, 320_000_000)
        self.assertEqual(self.dev.radio_commands[:2], [('rate', (2, 3)), ('capture', (2, 3))])
        self.assertEqual(self.ctl.state()['radio']['capture_rate'], 320_000_000)
        self.dev.radio_commands.clear()
        for band in (0, 1):
            with self.assertRaisesRegex(ValueError, 'band 2 only'):
                self.ctl.configure(band, 320_000_000, capture_rate=640_000_000)
        self.assertEqual(self.dev.radio_commands, [])

    def test_rate_alone(self):
        """Another sample rate is RATE + CAPTURE: the LO, the gain and the filter stay."""
        self.loaded(0)
        self.ctl.tune(2_450_000_000)
        self.ctl.filter(20)
        self.dev.radio_commands.clear()
        self.ctl.configure(0, sample_rate=40_000_000)
        self.assertEqual(self.dev.radio_commands, [('rate', (0, 0)), ('capture', (0, 0)), ('select', (0,))])
        rfs = self.ctl.state()['rf']
        self.assertEqual((rfs['lo_hz'], rfs['filter_mhz'], self.ctl.state()['stream']['sample_rate']),
                         (2_450_000_000, 20, 40_000_000))


class Serve(ControllerTest):
    def test_protocol(self):
        lines = [{'id': 1, 'op': 'status'}, {'id': 2, 'op': 'load', 'band': 0}, {'id': 3, 'op': 'start'},
                 {'id': 4, 'op': 'tune', 'hz': 2_450_000_000}, {'id': 5, 'op': 'bogus'},
                 {'id': 6, 'op': 'gain', 'agc': True}, {'id': 7, 'op': 'configure', 'band': 1, 'sample_rate': 320_000_000},
                 {'id': 8, 'op': 'filter', 'mhz': 'wide'}, {'id': 9, 'op': 'stop'}]
        stdin = io.StringIO(''.join(json.dumps(x) + '\n' for x in lines) + 'not json\n')
        stdout = io.StringIO()
        ctl = Controller(self.config, unit=self.unit)
        thread = threading.Thread(target=serve, args=(ctl, stdin, stdout, 0.05))
        thread.start()
        thread.join(30)
        self.assertFalse(thread.is_alive())
        out = [json.loads(line) for line in stdout.getvalue().splitlines()]
        replies = {o['id']: o for o in out if 'id' in o}
        self.assertEqual(sorted(replies), list(range(1, 10)))
        self.assertEqual(len([o for o in out if 'id' in o]), 9, 'exactly one reply per request')
        self.assertEqual([i for i in replies if not replies[i]['ok']], [5, 8])
        self.assertEqual(replies[5]['error'], "unknown op 'bogus'")
        self.assertEqual(replies[8]['error'], 'mhz: expected int')
        self.assertEqual(replies[4]['state']['rf']['lo_hz'], 2_450_000_000)
        self.assertEqual(replies[7]['state']['stream']['packing'], 'half')
        self.assertEqual(replies[7]['state']['radio']['band'], 1)
        self.assertFalse(replies[9]['state']['stream']['running'])
        events = [o['event'] for o in out if 'event' in o]
        self.assertIn('state', events)
        self.assertIn('progress', events)
        self.assertIn('log', events)                    # the malformed line


    def test_handle_checks_arguments(self):
        for request, error in (({'op': 'configure', 'band': 1, 'sample_rate': '80'}, 'sample_rate: expected int'),
                               ({'op': 'tune', 'hz': True}, 'hz: expected'),
                               ({'op': 'load', 'band': '1'}, 'band: expected int')):
            with self.assertRaisesRegex(ValueError, error):
                handle(self.ctl, request)
        self.assertEqual(self.dev.radio_commands, [])
        self.assertEqual(handle(self.ctl, {'op': 'load'}), {})
        self.assertEqual(self.ctl.state()['radio']['band'], 1)
        handle(self.ctl, {'op': 'gain', 'lna': 1, 'lpf': 2})
        self.assertEqual(self.dev.rf_ops[-1], (rf.RF_GAIN, 1, 1, 2))

class Sessions(ControllerTest):
    """Two controllers on one unit (the spectrum page's and a SoapySDR program's, say): each reads
    the unit's state record before an operation and whenever it polls, and adopts the other's
    changes; a long operation is written there first, and the other waits its turn."""

    STATE = '/tmp/w1700k-state.json'

    def other(self):
        events = []
        other = Controller(self.config, emit=events.append, unit=self.unit)
        other.attach()
        self.addCleanup(other.close)
        events.clear()
        return other, events

    def record(self):
        return json.loads(self.unit.files[self.STATE])

    def write(self, **changes):
        self.unit.files[self.STATE] = json.dumps(dict(self.record(), **changes)).encode()

    def test_a_poll_adopts_what_another_session_changed(self):
        self.loaded(1)
        other, events = self.other()
        self.ctl.tune(5_300_000_000)
        self.assertNotEqual(other.state()['rf']['lo_hz'], self.ctl.state()['rf']['lo_hz'], 'not before it looks')
        other.poll()
        self.assertEqual(other.state()['rf'], self.ctl.state()['rf'])
        self.assertEqual(events[-1]['state']['rf']['lo_hz'], self.ctl.state()['rf']['lo_hz'], 'and it says so')
        events.clear()
        other.poll()
        self.assertEqual(events, [], 'nothing new: nothing said')
        other.gain(lna=3, lpf=4)
        self.ctl.poll()
        self.assertEqual((self.ctl.state()['rf']['lna'], self.ctl.state()['rf']['lpf']), (3, 4), 'and the other way')

    def test_an_operation_acts_on_the_receiver_as_it_is_now(self):
        self.loaded(1)
        other, _ = self.other()
        self.ctl.configure(0, sample_rate=40_000_000)
        other.start()                                       # without a poll in between
        state = other.state()
        self.assertEqual((state['radio']['band'], state['stream']['sample_rate'], state['stream']['packing']),
                         (0, 40_000_000, 'raw'), 'the band and rate the first session set, not its own stale ones')
        self.ctl.poll()
        self.assertEqual(self.ctl.state()['stream'], state['stream'])

    def test_a_stream_another_session_stopped_did_not_end_by_itself(self):
        self.loaded(0, narrow0=True)
        other, events = self.other()
        self.ctl.start()
        other.poll()
        self.assertTrue(other.state()['stream']['running'])
        self.ctl.stop()
        other.poll()
        self.assertEqual((other.state()['stream']['running'], other.state()['error']), (False, None))
        self.assertFalse([e for e in events if e.get('event') == 'log' and e['level'] == 'error'])

    def test_a_long_operation_is_written_to_the_unit_while_it_runs(self):
        seen = []
        push = self.unit.push

        def watching(data, remote, mode=None):
            if remote == self.STATE:
                record = json.loads(data)
                seen.append((record['busy'], record['session'] == self.ctl.session))
            return push(data, remote, mode)

        self.unit.push = watching
        self.ctl.load(1)
        self.assertEqual(seen[0], ('loading', True), 'before anything else')
        self.assertEqual(seen[-1], (None, True), 'and taken back at the end')
        self.assertTrue(all(busy == 'loading' for busy, _ in seen[:-1]))
        seen.clear()
        self.ctl.tune(5_300_000_000)
        self.assertEqual({busy for busy, _ in seen}, {None}, 'a short one is not')

    def test_another_sessions_long_operation_is_shown_and_waited_for(self):
        self.loaded(1)
        other, events = self.other()
        self.write(session='someone', busy='configuring', busy_since=time.monotonic())
        other.poll()
        self.assertEqual(other.state()['busy'], 'configuring')

        def done():
            time.sleep(0.5)
            self.write(busy=None, busy_since=None)

        waiter = threading.Thread(target=done)
        began = time.monotonic()
        waiter.start()
        other.tune(5_300_000_000)
        waiter.join()
        self.assertGreaterEqual(time.monotonic() - began, 0.5, 'the tune waited for it')
        self.assertIsNone(other.state()['busy'])
        self.assertEqual(other.state()['rf']['lo_hz'], radio.actual_lo(1, 5_300_000_000))

    def test_a_stream_is_not_called_ended_while_another_session_restarts_it(self):
        self.loaded(0, narrow0=True)
        self.ctl.start()
        other, events = self.other()
        self.write(session='someone', busy='configuring', busy_since=time.monotonic())
        self.unit.end_stream()                              # that session stopped it, and has not said so yet
        other.poll()
        self.assertIsNone(other.state()['error'])
        self.assertTrue(other.state()['stream']['running'], 'as the record still says')

    def test_a_session_that_died_in_a_long_operation_is_not_waited_for_for_ever(self):
        self.loaded(1)
        other, _ = self.other()
        self.write(session='someone', busy='loading', busy_since=time.monotonic() - 1000)
        other.poll()
        self.assertIsNone(other.state()['busy'])
        began = time.monotonic()
        other.tune(5_300_000_000)
        self.assertLess(time.monotonic() - began, 2)

    def test_a_reboot_of_the_unit_is_noticed(self):
        self.loaded(1)
        self.unit.boot_id = 'the next boot'
        del self.unit.files[self.STATE]
        self.ctl.poll()
        self.assertFalse(self.ctl.state()['radio']['loaded'])
        self.assertIn('the unit has rebooted: its radio is not loaded', self.logs())

    def test_the_units_own_reader_of_the_record_still_finds_what_it_looks_for(self):
        """w1700k-led takes the first match of each key: what a session adds comes after them all."""
        self.loaded(1)
        keys = list(self.record())
        for key in ('session', 'busy', 'busy_since'):
            self.assertGreater(keys.index(key), max(keys.index(k) for k in ('loaded', 'band', 'bands', 'packing')))


class BoardWithBandOff(ControllerTest):
    """The W1701K's 577 board: its bring-up brings bands 1 and 2 up and leaves band 0 (an MT7975)
    off, and our WM refuses every command of band 0 (host_fake FakeDevice.bands_off)."""
    OFF = 'band 0 is not available on this board: its die is an MT7975'

    def setUp(self):
        super().setUp()
        self.dev.bands_off = {0}

    def test_a_load_sets_up_bands_1_and_2(self):
        self.ctl.load()
        self.assertEqual(self.dev.radio_commands,
                         [('bringup', (0,)), setup(2, 6_105_000_000, 3), ('capture', (2, 3)), setup(1, 5_250_000_000, 3),
                          ('capture', (1, 3)), ('select', (1,))])
        self.assertFalse([o for o in self.dev.rf_ops if o[1] == 0 and o[0] != rf.RF_LOCKS], 'nothing of band 0')
        self.assertEqual(self.dev.rf_ops[-1], (rf.RF_LOCKS, 0, 0, 0))
        state = self.ctl.state()
        self.assertEqual((state['radio']['loaded'], state['radio']['band']), (True, 1))
        self.assertEqual((state['radio']['bands_up'], state['radio']['bands_ready']), ([1, 2], [1, 2]))
        self.assertEqual(state['radio']['synth_locked'], [None, True, True])
        self.assertIsNone(state['radio']['mt7975'])
        self.assertEqual(sorted(self.ctl.lo_lock), [1, 2])
        self.assertIsNone(state['error'])

    def test_band_0_is_refused_and_says_why(self):
        """Once a load has found the board: before anything is sent. Before: the load runs,
        captures band 1, and then the request is refused."""
        with self.assertRaisesRegex(Refused, self.OFF):
            self.ctl.configure(0)
        self.assertEqual(self.commands()[0], 'bringup')
        self.assertEqual(self.ctl.state()['radio']['band'], 1)
        self.assertTrue(self.ctl.state()['radio']['loaded'])
        self.assertIsNone(self.ctl.state()['error'], 'a refusal, not an error of the receiver')
        self.dev.radio_commands.clear()
        replacements = self.unit.module_replacements
        for request in (lambda: self.ctl.configure(0), lambda: self.ctl.configure(0, 40_000_000),
                        lambda: self.ctl.load(0)):
            with self.assertRaisesRegex(Refused, self.OFF + r'.*; bands 1 and 2 are$'):
                request()
        self.assertEqual((self.dev.radio_commands, self.unit.module_replacements), ([], replacements))
        self.assertTrue(any(self.OFF in text for text in self.logs()))

    def test_a_load_of_the_board_whose_band_captured_before_is_off_now_captures_another(self):
        """After a session with band 0 up (its MT7975 asked for), a load without the configuration
        key and without a band asked: no refusal, band 1 captured, and the log says why."""
        self.ctl.band = 0
        self.ctl.load()
        state = self.ctl.state()
        self.assertEqual((state['radio']['loaded'], state['radio']['band'], state['error']), (True, 1, None))
        self.assertTrue(any('band 0, captured before, is not up in this load' in text and 'band 1 is captured instead'
                            in text for text in self.logs()))

    def test_a_load_asked_for_band_0_on_a_unit_not_loaded_yet(self):
        with self.assertRaisesRegex(Refused, self.OFF):
            self.ctl.load(0)
        self.assertEqual((self.ctl.state()['radio']['loaded'], self.ctl.state()['radio']['band']), (True, 1))

    def test_bands_1_and_2_work_as_on_a_w1700k(self):
        self.loaded(1)
        self.ctl.start()
        self.ctl.configure(2)
        self.assertEqual(self.dev.rf_ops[-2:], [(rf.RF_BAND, 2, 0, 0), (rf.RF_LOCKS, 0, 0, 0)])
        self.ctl.tune(6_200_000_000)
        self.ctl.configure(2, sample_rate=160_000_000)
        self.ctl.filter_follow(True)
        self.assertEqual(self.ctl.state()['radio']['synth_locked'], [None, True, True])
        self.ctl.stop()
        self.ctl.configure(1, 40_000_000, 5_200_000_000)
        self.ctl.start(channels=2)
        self.ctl.tune(5_210_000_000)                      # two channels: the lock kept (HOLD), LOCKS read
        self.assertEqual([o[0] for o in self.dev.rf_ops[-2:]], [rf.RF_HOLD, rf.RF_LOCKS])
        self.ctl.stop()
        self.assertFalse([o for o in self.dev.rf_ops if o[1] == 0 and o[0] != rf.RF_LOCKS], 'nothing of band 0')
        self.assertFalse([c for c in self.dev.radio_commands if c[0] != 'stream' and c[1][:1] == (0,)])
        self.assertIsNone(self.ctl.state()['error'])

    def test_another_session_knows_band_0_is_off(self):
        self.loaded(1)
        other = Controller(self.config, unit=self.unit)
        other.attach()
        self.assertEqual(other.state()['radio']['bands_up'], [1, 2])
        with self.assertRaisesRegex(Refused, self.OFF):
            other.configure(0)
        self.assertEqual(self.dev.radio_commands, [])
        other.close()

    def test_a_w1700k_has_every_band_up(self):
        self.dev.bands_off = set()
        self.ctl.load()
        self.assertEqual(self.ctl.state()['radio']['bands_up'], [0, 1, 2])
        self.assertEqual(self.dev.radio_commands, STOCK_LOAD)


def mt7975_lo(hz):
    """The LO the W1701K's MT7975 realises (rfctl.c mt7975_tune), worked out here as the formula
    says: N.F = floor((LO 2^20 + 15 MHz) / 30 MHz), the LO rounded to the nearest Hz, ties to even."""
    q = (hz * 2 ** 20 + 15_000_000) // 30_000_000
    return round(Fraction(q * 30_000_000, 2 ** 20))


class W1701KWithItsMT7975(ControllerTest):
    """A W1701K whose configuration asks for its MT7975's bring-up ("mt7975": "on"): BRINGUP takes
    stage on, band 0 is up beside bands 1 and 2, and the controller drives it as that die (host_fake
    FakeDevice.is_mt7975): its lock span probed in TUNE's 2150..2850 MHz, its LO, LOCKS's words,
    its filter given after its SETUP and every RATE, every RF command in its own form but HOLD,
    refused first."""
    M = 1_000_000
    MT7975 = r"is not available on band 0 of this board: its die is an MT7975 \(the W1701K's 2\.4 GHz die\)"

    def setUp(self):
        super().setUp()
        self.dev.bands_off = {0}
        self.ctl.close()
        self.config = replace(self.config, mt7975='on')
        self.ctl = Controller(self.config, emit=self.events.append, unit=self.unit)
        self.ctl.attach()

    def kinds(self):
        return [op[0] for op in self.dev.rf_ops]

    def test_dcoc_codes_out_of_range_are_said_once_and_kept(self):
        """What a band's DC-offset calibration found out of range (the status block's radio_dcoc
        words, firmware/radio/dcoc.h DCOC_FAIL_*) is a warning, once a band while it stays the
        same, and part of the state: here band 0's fine codes on chains 0 and 1 (its MT7975 keeps
        them as its engine left them) and band 1's coarse ones on chain 1."""
        self.dev.dcoc_words = {0: 0b0101, 1: 0b1000}
        self.ctl.load()
        warnings = [t for t in self.logs() if 'DC-offset calibration' in t]
        self.assertEqual(warnings, [
            'band 0: its DC-offset calibration left codes out of range (chain 0 fine, chain 1 fine): '
            'those chains keep a larger DC offset',
            'band 1: its DC-offset calibration left codes out of range (chain 1 coarse): '
            'those chains keep a larger DC offset'])
        self.assertEqual(self.ctl.state()['rf']['dcoc_out_of_range'], [[1, 'coarse']], 'band 1 is the one captured')
        self.events.clear()
        self.ctl.configure(0)
        self.assertEqual(self.ctl.state()['rf']['dcoc_out_of_range'], [[0, 'fine'], [1, 'fine']])
        self.assertEqual([t for t in self.logs() if 'DC-offset calibration' in t], [], 'said already')
        self.dev.dcoc_words = {}
        self.ctl.load(0)
        self.assertEqual(self.ctl.state()['rf']['dcoc_out_of_range'], [], 'a later calibration in range clears it')

    def test_a_load_brings_band_0_up_on_it(self):
        """BRINGUP's argument the stage; every band set up as on a W1700K, but band 0's SETUP without
        its DCOC, then its FILTER (SETUP writes MediaTek's filter of the class), then its DCOC at
        that filter, before its CAPTURE; the filter at most 160 MHz. Its lock span probed as the
        other bands' by TUNE alone, within TUNE's 2150..2850 MHz, to the edges its words show (the
        simulated unit's: the unit's), each LOCK_MARGIN_HZ inside; the band tuned back to its LO
        after. LOCKS reads three bands."""
        self.ctl.load()
        band0 = [setup(0, 2_442_000_000, 3 | wm.RADIO_CHAN_NO_DCOC), ('dcoc', (0,))]
        self.assertEqual(self.dev.radio_commands, [('bringup', (3,))] + band0 + STOCK_LOAD[2:])
        self.assertEqual([o for o in self.dev.rf_ops if o[0] == rf.RF_FILTER],
                         [(rf.RF_FILTER, 0, 160, 0)] + [(rf.RF_FILTER, b, 320, 0) for b in (2, 1)])
        band0 = [o for o in self.dev.rf_ops if o[1] == 0 and o[0] != rf.RF_LOCKS]
        self.assertEqual(band0[0], (rf.RF_FILTER, 0, 160, 0))
        self.assertEqual({o[0] for o in band0[1:]}, {rf.RF_TUNE}, 'the probe: tunes alone')
        home = (rf.RF_TUNE, 0, mt7975_lo(2_442_000_000), 0)              # the LO its SETUP realised
        self.assertEqual((band0[1], band0[-1]), (home, home), 'from its LO, and back to it')
        self.assertTrue(all(2_150_000_000 <= o[2] <= 2_850_000_000 for o in band0[1:]))
        self.assertEqual(self.dev.lo[0], mt7975_lo(2_442_000_000))
        at = self.dev.sequence.index(('rf', rf.RF_FILTER, 0, 160, 0))
        self.assertEqual(self.dev.sequence[at - 1:at + 3],
                         [('radio', 'setup') + setup(0, 2_442_000_000, 3 | wm.RADIO_CHAN_NO_DCOC)[1],
                          ('rf', rf.RF_FILTER, 0, 160, 0), ('radio', 'dcoc', 0), ('radio', 'capture', 0, 3)])
        self.assertEqual(self.dev.filter[0], 3)
        self.assertEqual(self.dev.rf_ops[-1], (rf.RF_LOCKS, 0, 0, 0))
        state = self.ctl.state()
        self.assertEqual((state['radio']['loaded'], state['radio']['bands_up'], state['radio']['bands_ready'],
                          state['radio']['mt7975']), (True, [0, 1, 2], [0, 1, 2], 'on'))
        self.assertEqual(state['radio']['synth_locked'], [True, True, True])
        low, high = self.ctl.lo_lock[0]
        _, rail, d78, _, _ = host_fake.MT7975_EDGES
        margin, resolution = LOCK_MARGIN_HZ, LOCK_RESOLUTION_HZ
        self.assertTrue(rail + margin <= low <= rail + margin + resolution, low)
        self.assertTrue(d78 - margin - resolution <= high <= d78 - margin, high)
        self.assertEqual(sorted(self.ctl.lo_lock), [0, 1, 2])
        self.assertEqual((self.ctl.bands[0].lo_hz, self.dev.lo[0]), (mt7975_lo(2_442_000_000),) * 2)
        self.assertEqual(mt7975_lo(2_442_000_000), 2_441_999_989, 'not the MT7976 grid point (2441999999)')
        self.assertEqual(self.ctl.rf[0]['filter_mhz'], 160, 'its widest, at 320 Msps')
        self.assertIsNone(state['error'])

    def test_band_0_streams_at_40_msps(self):
        """`w1700k band 0 --rate 40` and `w1700k start`: RATE and CAPTURE of band 0, SELECT, a raw
        stream, and every band's lock read; a tune mid-stream is one TUNE."""
        self.loaded(1)
        parse = cli.build_parser().parse_args
        cli.run_command(self.ctl, parse(['band', '0', '--rate', '40']))
        self.assertEqual(self.dev.radio_commands, [('rate', (0, 0)), ('capture', (0, 0)), ('select', (0,))])
        self.assertEqual(self.dev.sequence, [('radio', 'rate', 0, 0), ('rf', rf.RF_FILTER, 0, 40, 0), ('radio', 'capture', 0, 0),
                                             ('radio', 'select', 0)], 'its filter after its RATE')
        self.assertEqual((self.dev.filter[0], self.ctl.state()['rf']['filter_mhz']), (1, 40))
        cli.run_command(self.ctl, parse(['start']))
        self.assertEqual(self.dev.radio_commands[-1], ('stream', (0,)))
        self.assertTrue(self.dev.streaming)
        self.assertEqual(self.dev.icap_band, 0)
        self.assertEqual(self.dev.rf_ops[-1], (rf.RF_LOCKS, 0, 0, 0))
        state = self.ctl.state()
        self.assertEqual((state['radio']['band'], state['stream']['packing'], state['stream']['sample_rate'],
                          state['stream']['center_hz']), (0, 'raw', 40_000_000, mt7975_lo(2_442_000_000)))
        self.assertEqual(state['radio']['synth_locked'], [True, True, True])
        self.assertIsNone(state['error'])
        cli.run_command(self.ctl, parse(['tune', '2437M']))
        self.assertEqual(self.dev.rf_ops[-1], (rf.RF_TUNE, 0, 2_437_000_000, 0))
        self.assertEqual(self.ctl.state()['stream']['center_hz'], 2_437_000_008)
        self.assertTrue(self.dev.streaming)
        self.ctl.stop()
        self.assertFalse(self.dev.streaming)
        self.ctl.configure(1)                                  # back to band 1, as on any board
        self.assertEqual(self.dev.icap_band, 1)

    def test_a_load_asked_for_band_0_captures_it(self):
        self.ctl.load(0)
        self.assertEqual((self.ctl.state()['radio']['band'], self.dev.icap_band), (0, 0))
        self.assertEqual(self.dev.radio_commands[-1], ('select', (0,)))

    def test_status_reads_its_own_words(self):
        """`status --rf` of it: its STATUS (the LO its words give, the done flag and band code, every
        chain's filter row and gain), then every band's lock."""
        self.loaded(0)
        out = self.ctl.rf_status()
        self.assertEqual(out, {'band': 0, 'die': 'MT7975', 'lo_hz': mt7975_lo(2_442_000_000), 'vt': 8 * 2441 + 1,
                               'vco': 'done', 'done_word': f'{host_fake.MT7975_DONE_WORD:#010x}',
                               'vco_band_code': host_fake.mt7975_band_code(mt7975_lo(2_442_000_000)),
                               'filter_codes': [3] * 4, 'filter_mhz': [160] * 4, 'filter_b00': [0x20] * 4,
                               'gain': ['agc'] * 4})
        self.assertEqual(self.dev.rf_ops, [(rf.RF_STATUS, 0, 0, 0), (rf.RF_LOCKS, 0, 0, 0)])
        shown = cli.run_command(self.ctl, cli.build_parser().parse_args(['status', '--rf']))
        self.assertEqual(shown['rf_registers'], out)
        self.assertEqual((shown['radio']['band'], shown['radio']['lo_hz'], shown['radio']['sample_rate'],
                          shown['radio']['synth_locked']), (0, mt7975_lo(2_442_000_000), 320_000_000, [True, True, True]))
        self.assertIsNone(cli.run_command(self.ctl, cli.build_parser().parse_args(['status'])))
        self.ctl.configure(1)
        self.assertEqual(self.ctl.rf_status()['band'], 1)
        self.assertEqual(self.dev.rf_ops[-2], (rf.RF_STATUS, 1, 0, 0), 'the other bands as before')

    def test_its_lo_range_and_the_lo_it_realises(self):
        """Its range is the lock span found at load (test_a_load_brings_band_0_up_on_it); a tune
        outside it is refused as on the other bands, a configuration outside TUNE's 2150..2850 MHz
        as before."""
        self.loaded(0)
        low, high = span = self.ctl.lo_lock[0]
        self.assertEqual(self.ctl.state()['rf']['lo_range_hz'], list(span))
        for hz in (low, 2_412_000_000, 2_437_000_000, 2_441_000_123, 2_484_000_000, 2_700_000_000, high):
            self.ctl.tune(hz)
            self.assertEqual(self.dev.rf_ops[-1], (rf.RF_TUNE, 0, hz, 0))
            self.assertEqual((self.ctl.state()['rf']['lo_hz'], self.ctl.state()['radio']['lo_hz'], self.dev.lo[0]),
                             (mt7975_lo(hz),) * 3)
        self.dev.rf_ops.clear()
        for hz in (low - 1, high + 1, 2_150_000_000, 2_800_000_000):
            with self.assertRaisesRegex(ValueError, rf'band 0 locks {low / 1e6:.1f}-{high / 1e6:.1f} MHz on this unit'):
                self.ctl.tune(hz)
        for hz in (2_149_999_999, 2_900_000_000):
            with self.assertRaisesRegex(ValueError, r'band 0 tunes 2\.15-2\.85 GHz on its MT7975'):
                self.ctl.configure(0, lo_hz=hz)
        self.assertEqual((self.dev.rf_ops, self.dev.radio_commands), ([], []), 'refused before anything is sent')
        self.ctl.configure(0, sample_rate=80_000_000, lo_hz=2_462_000_000)
        self.assertEqual(self.dev.radio_commands, [('rate', (0, 1)), ('capture', (0, 1)), ('select', (0,))])
        self.assertEqual(self.ctl.state()['radio']['lo_hz'], mt7975_lo(2_462_000_000))

    def test_its_filter_follows_the_rate_and_is_given_again_after_every_rate(self):
        """Its RATE writes MediaTek's filter of the class (its class words are its filter), so its
        filter is sent after every RATE, before CAPTURE: the rate's while filters follow it (as on
        the other bands, one class wider than MediaTek's: 40 MHz at 40 Msps), at most 160 MHz (its
        widest: 320 Msps gets the 160 MHz filter, and so no roll-off correction, which is for a
        filter as wide as the rate); one set by hand is given again as it is."""
        self.loaded(0)
        for rate, mhz, row in ((40, 40, 1), (80, 80, 2), (160, 160, 3), (320, 160, 3)):
            self.dev.sequence.clear()
            self.ctl.configure(0, sample_rate=rate * self.M)
            self.assertEqual(self.dev.sequence[:3], [('radio', 'rate', 0, radio.RATE_CODE[(rate * self.M,) * 2]),
                                                     ('rf', rf.RF_FILTER, 0, mhz, 0),
                                                     ('radio', 'capture', 0, radio.RATE_CODE[(rate * self.M,) * 2])], rate)
            self.assertEqual((self.dev.filter[0], self.ctl.state()['rf']['filter_mhz']), (row, mhz), rate)
        self.ctl.configure(0, sample_rate=80 * self.M)
        self.ctl.filter(40)
        self.assertEqual((self.dev.filter[0], self.ctl.state()['rf']['filter_follows_rate']), (1, False))
        self.dev.rf_ops.clear()
        self.ctl.configure(0, sample_rate=160 * self.M)
        self.assertEqual([o for o in self.dev.rf_ops if o[0] == rf.RF_FILTER], [(rf.RF_FILTER, 0, 40, 0)],
                         'the one set by hand, given again after the RATE')
        self.assertEqual((self.dev.filter[0], self.ctl.state()['rf']['filter_mhz']), (1, 40))
        self.ctl.configure(0, lo_hz=2_437_000_000)            # a tune: no RATE, the filter stays
        self.assertEqual(self.dev.filter[0], 1)
        self.events.clear()
        self.ctl.filter(320)
        self.assertEqual((self.dev.rf_ops[-1], self.ctl.state()['rf']['filter_mhz']), ((rf.RF_FILTER, 0, 160, 0), 160))
        self.assertTrue(any('its MT7975 has no filter wider than 160 MHz' in line for line in self.logs()), self.logs())
        self.ctl.filter_follow(True)
        self.assertEqual((self.dev.rf_ops[-1], self.ctl.state()['rf']['filter_mhz']), ((rf.RF_FILTER, 0, 160, 0), 160))
        self.ctl.configure(1)
        self.dev.rf_ops.clear()
        self.ctl.configure(1, sample_rate=80 * self.M)
        self.assertEqual([o for o in self.dev.rf_ops if o[0] == rf.RF_FILTER], [(rf.RF_FILTER, 1, 80, 0)], 'band 1 as before')

    def test_trim_takes_it(self):
        """TRIM: chains 0, 2 and 3, chain 1's word read."""
        self.loaded(0)
        self.assertEqual(self.ctl.trim(7), [0x0CE10700, 0x0CE01000, 0x0CE10700, 0x0CE10700])
        self.assertEqual(self.dev.rf_ops, [(rf.RF_TRIM, 0, 7, 0)])

    def test_rephase_takes_it(self):
        """REPHASE of any of its four chains, counted with the locks."""
        self.loaded(0)
        relocks = self.ctl.state()['rf']['relocks']
        self.ctl.rephase(3)
        self.assertEqual((self.dev.rephases, self.ctl.state()['rf']['relocks']), ([(0, 3)], relocks + 1))
        with self.assertRaisesRegex(ValueError, r'chain: 0\.\.3'):
            self.ctl.rephase(4)

    def test_gain_takes_it_and_band_1_is_as_before(self):
        self.loaded(0)
        self.ctl.gain(lna=2, lpf=9)
        self.assertEqual(self.dev.rf_ops[-1], (rf.RF_GAIN, 0, 2, 9))
        self.assertEqual((self.ctl.state()['rf']['agc'], self.ctl.state()['rf']['lna']), (False, 2))
        self.assertIsNone(self.ctl.state()['error'])
        self.ctl.configure(1)
        self.dev.rf_ops.clear()
        self.ctl.filter(80)
        self.assertEqual(self.ctl.trim(7), [0x10700] * 4)
        self.ctl.rephase()
        self.assertEqual(self.kinds(), [rf.RF_FILTER, rf.RF_TRIM, rf.RF_REPHASE])

    def test_a_tune_with_the_lock_kept_is_refused_first(self):
        """No HOLD of it: `tune --keep-phase` is refused with a sentence, nothing sent, nothing
        changed; a tune that locks again runs."""
        self.loaded(0)
        relocks = self.ctl.state()['rf']['relocks']
        with self.assertRaisesRegex(Refused, f'^a tune with the lock kept {self.MT7975}, and its synthesizer does not '
                                             'follow its frequency words alone$'):
            self.ctl.tune(2_440_000_000, 'keep')
        self.assertEqual((self.dev.rf_ops, self.dev.radio_commands), ([], []))
        self.assertEqual((self.ctl.state()['rf']['relocks'], self.ctl.state()['error']), (relocks, None))
        self.ctl.tune(2_440_000_000, 'relock')
        self.assertEqual(self.dev.rf_ops[-1][:2], (rf.RF_TUNE, 0))

    def test_two_channels_of_band_0_lock_again_and_say_so(self):
        """No HOLD of it: a tune under two channels locks again, is counted, and says what that may do."""
        self.loaded(0)
        self.ctl.configure(0, sample_rate=80_000_000)
        self.ctl.start(channels=2)
        self.assertEqual((self.dev.stream_paths, self.ctl.state()['stream']['channels']), (2, 2))
        self.dev.rf_ops.clear()
        self.events.clear()
        relocks = self.ctl.state()['rf']['relocks']
        self.ctl.tune(2_450_000_000)
        self.assertEqual(self.kinds(), [rf.RF_TUNE])
        self.assertEqual(self.ctl.state()['rf']['relocks'], relocks + 1)
        self.assertTrue(any('its MT7975 has no HOLD: locked again at 2450.000 MHz' in line and
                            'half a turn' in line for line in self.logs()), self.logs())
        self.assertTrue(self.dev.streaming)

    def test_its_done_flag_is_its_lock(self):
        """A tune whose done flag is clear is an unlocked synthesizer, and so is a LOCKS that reads it
        clear; either says it of the MT7975."""
        self.loaded(0)
        self.dev.unlocking[0] = 1
        with self.assertRaisesRegex(rf.SynthUnlocked, r"band 0 synthesizer unlocked: its MT7975's done flag \(0xd7c "
                                                      r'\[21\]\) is clear after the tune to 2450\.000 MHz'):
            self.ctl.tune(2_450_000_000)
        state = self.ctl.state()
        self.assertEqual((state['radio']['synth_locked'], state['rf']['lo_hz']), ([False, True, True], mt7975_lo(2_442_000_000)))
        del self.dev.unlocking[0]
        self.ctl.tune(2_450_000_000)
        self.assertEqual(self.ctl.state()['radio']['synth_locked'], [True, True, True])
        self.dev.sx_status[0] = 1                          # what LOCKS reads of it now: clear
        self.ctl.start()
        state = self.ctl.state()
        self.assertEqual(state['radio']['synth_locked'], [False, True, True])
        self.assertEqual(state['error'], "band 0 synthesizer unlocked: its MT7975's done flag (0xd7c [21]) is clear; "
                                         'if it stays unlocked, power-cycle the unit')

    def test_another_session_drives_band_0_as_the_mt7975(self):
        """The die band 0 is goes with the receiver's state on the unit, not with a session's
        configuration: one that does not ask for the stage drives the band the last load brought up."""
        self.loaded(0)
        for config in (self.config, replace(self.config, mt7975='none')):
            with self.subTest(mt7975=config.mt7975):
                other = Controller(config, unit=self.unit)
                other.attach()
                self.assertEqual((other.state()['radio']['mt7975'], other.state()['radio']['bands_up']), ('on', [0, 1, 2]))
                other.tune(2_437_000_000)
                self.assertEqual(self.dev.lo[0], 2_437_000_008)
                other.filter(320)
                self.assertEqual((self.dev.rf_ops[-1], other.state()['rf']['filter_mhz']), ((rf.RF_FILTER, 0, 160, 0), 160))
                self.assertEqual(other.rf_status()['die'], 'MT7975')
                other.close()

    def test_the_stages_below_on_leave_band_0_off(self):
        for stage, arg in (('top', 1), ('init', 2)):
            with self.subTest(stage=stage):
                self.dev.radio_commands.clear()
                self.dev.rf_ops.clear()
                ctl = Controller(replace(self.config, mt7975=stage), emit=self.events.append, unit=self.unit)
                ctl.load()
                self.assertEqual(self.dev.radio_commands[0], ('bringup', (arg,)))
                self.assertEqual(self.dev.radio_commands[1:], [setup(2, 6_105_000_000, 3), ('capture', (2, 3)),
                                                               setup(1, 5_250_000_000, 3), ('capture', (1, 3)),
                                                               ('select', (1,))])
                state = ctl.state()
                self.assertEqual((state['radio']['bands_up'], state['radio']['mt7975'], state['radio']['synth_locked']),
                                 ([1, 2], stage, [None, True, True]))
                self.assertFalse([o for o in self.dev.rf_ops if o[1] == 0 and o[0] != rf.RF_LOCKS])
                with self.assertRaisesRegex(Refused, r"^band 0 is not available on this board: its die is an MT7975 "
                                                     rf"\(the W1701K's 2\.4 GHz die\), which this load brought up to stage "
                                                     rf'{stage} of its bring-up only; band 0 is up from stage on '
                                                     r'\("mt7975": "on"\); bands 1 and 2 are$'):
                    ctl.configure(0)
                ctl.close()

    def test_loaded_without_it_band_0_waits_for_a_load(self):
        """The unit loaded by a configuration without the stage: band 0 is refused, saying that a
        load brings it up; a load asked for band 0 is not refused before it runs, and captures it."""
        plain = Controller(replace(self.config, mt7975='none'), unit=self.unit)
        plain.load()
        plain.close()
        ctl = Controller(self.config, emit=self.events.append, unit=self.unit)
        self.addCleanup(ctl.close)
        ctl.attach()
        with self.assertRaisesRegex(Refused, r'which the last load did not bring up: a load brings band 0 up, as the '
                                             r'configuration now asks \("mt7975": "on"\); bands 1 and 2 are$'):
            ctl.configure(0)
        self.dev.radio_commands.clear()
        ctl.load(0)
        self.assertEqual(self.dev.radio_commands[0], ('bringup', (3,)))
        state = ctl.state()
        self.assertEqual((state['radio']['band'], state['radio']['bands_up'], state['radio']['mt7975']), (0, [0, 1, 2], 'on'))

    def test_band_0_outside_what_it_tunes_is_set_up_at_its_default(self):
        """A band 0 LO from before (the MT7976 takes 2.07..2.75 GHz) that the MT7975 is not tuned to:
        SETUP at the default 2442 MHz instead, and said."""
        self.ctl.bands[0] = radio.BandConfig(0, 2_100_000_000, 40_000_000).validate()
        self.ctl.load()
        self.assertIn(setup(0, 2_442_000_000, 0 | wm.RADIO_CHAN_NO_DCOC), self.dev.radio_commands)
        self.assertEqual(self.ctl.state()['radio']['bands_ready'], [0, 1, 2])
        self.assertTrue(any('band 0 was at 2100.000 MHz, which its MT7975 is not tuned to' in line
                            for line in self.logs()), self.logs())


class StageAskedOfAW1700K(ControllerTest):
    """A board without an MT7975 (the W1700K's 677) refuses an MT7975 stage at the identification,
    before anything is written: the load fails, and says why in words."""

    def test_the_load_fails_and_says_why(self):
        for stage, arg in (('on', 3), ('top', 1)):
            with self.subTest(stage=stage):
                self.dev.radio_commands.clear()
                ctl = Controller(replace(self.config, mt7975=stage), emit=self.events.append, unit=self.unit)
                with self.assertRaises(ControlError) as caught:
                    ctl.load()
                text = str(caught.exception)
                self.assertEqual(text, f'bringup: our firmware refused the MT7975 stage "{stage}" that the configuration '
                                       f'asks for ("mt7975": "{stage}"): only the W1701K\'s board has an MT7975, and this '
                                       'board has none. Nothing of the bring-up ran; leave "mt7975" out of the '
                                       'configuration to load it')
                self.assertEqual(self.dev.radio_commands, [('bringup', (arg,))])
                state = ctl.state()
                self.assertEqual((state['radio']['loaded'], state['radio']['mt7975'], state['error']), (False, None, text))
                ctl.close()
        self.dev.radio_commands.clear()
        self.ctl.load()                                       # without the key, as ever
        self.assertEqual(self.dev.radio_commands, STOCK_LOAD)
        self.assertIsNone(self.ctl.state()['error'])

    def test_another_failure_of_bringup_is_not_taken_for_it(self):
        self.dev.bands_off = {0}
        self.dev.radio_failures['bringup'] = (RADIO_ERR_HW, 2, 0x24CA7)
        ctl = Controller(replace(self.config, mt7975='on'), unit=self.unit)
        self.addCleanup(ctl.close)
        with self.assertRaisesRegex(ControlError, r'^bringup: hardware access failed \(A-die poll timed out at 0x24ca7\)$'):
            ctl.load()


if __name__ == '__main__':
    unittest.main()
