# SPDX-License-Identifier: MIT
"""The receiver state machine: load, configure, start, stop and RF control, and `w1700k serve`.

The MT7996 runs only our firmware (firmware/: our ROM patch, WM and WA). A load downloads it,
hands it the unit's calibration EEPROM and has it bring the radio up from cold (BRINGUP), then
sets each band up at its LO and sample rate (FILTER, SETUP, CAPTURE); the captured band is the one
ICAP listens to (SELECT). There are no channels: a band is an LO in Hz (anywhere its synthesizer
locks), a sample rate and an analog filter, each changed on its own. Streams are one STREAM command each: our WM runs the producer it carries
until the pump's stop word. Every operation goes to our firmware as a command (wm.py, rf.py); the
host writes no radio register.

The radio's state is kept on the unit (STATE_FILE, in RAM: a reboot clears it, and the boot id
is checked), so separate CLI invocations and `serve` sessions see the same receiver: a controller
reads it before every operation, and a `serve` session every two seconds while it has nothing to
do, and adopts what another has changed. A long operation (load, configure, start, stop) is
written there before it begins, so that the others show it and wait their turn. Streams run
detached on the unit; a controller attaches to one that is already running.

Rules the hardware imposes:
- RF programs (tune, gain, filter, band switch) run in our WM between stream chunks, or in its
  main loop without a stream.
- The LO is one TUNE, also mid-stream. A new sample rate on the band being streamed stops the stream,
  runs RATE and restarts it; switching to another band is one ICAPCR8 write mid-stream.
- A stream's packing follows its sample rate and the link (packing_for): raw 14-bit IQ where it
  fits the unit port's speed, else every chunk packed to 28 bits (full, up to 160 Msps: all the
  radio's two packers carry), else every other chunk (half: 320 Msps on 10 GbE). Packing is
  lossless (8 samples in 7 words); a band switch keeps a running stream as it is where its packing
  carries the new rate. Where none of those fits, the unit's SoC requantises each slice to fewer
  bits with a scale of its own (stream.REDUCED: 16, 14, 8 or 7 bits per I/Q pair, the deepest
  that fits: 160 Msps is 14 bits on 2.5 Gbit/s, 80 Msps is 8 on 1); that is not lossless, and the
  SoC does it only up to 160 Msps (its memory bus cannot read a 320 Msps capture). At 320 Msps
  the split packing shares the work: the radio's cores reduce every other chunk to 14 bits and
  the SoC the ones between (4.6 Gbit/s: 5 Gbit/s carries it); split16 is the same at 16 bits
  (5.2 Gbit/s), only by hand and only where the link carries it. A rate no packing fits on the
  link is refused. Where that choice is wrong for a link, export.packing (or
  `start --packing`, `serve --packing`) sets the packing by hand: the link is then not consulted,
  only what the packers can do.
- With a second path (export.second), a stream that the first link does not carry leaves by both
  ports: the driver's export shares it by the two links (each given EXPORT_LINK of its own), the
  unit's senders take the two in turn (so twice the lesser link). The packing is chosen for what
  the two carry together, and the second path is used only where the first does not carry that
  packing. The driver's export is addressed by MAC, port by port, so each port is asked who is at
  its far end before such a start (_as_cabled).
- The analog filter is the receiver's only anti-alias filter: the converter samples at 320 MHz, and
  what the filter passes 320 MHz from the LO folds onto the band (18..20 dB down with the 320 MHz
  filter, 32 at 160, 45 at 80: include/hw/adie/mt7976.h). So each band's filter follows its sample
  rate (filter_for) unless one is set by hand, which holds until it is told to follow again.
- The W1701K's band 0 is an MT7975, off unless the configuration asks for its bring-up
  (config.mt7975, BRINGUP's argument). Brought up ("on"), the bring-up's state word says so
  (wm.STATE_MT7975 with band 0 up), and band 0 is that die from then on (Controller.mt7975): TUNE
  takes 2150..2850 MHz on it, and its lock span is found at load as the other bands' are, by its
  health words (rf.mt7975_unlocked); LOCKS reads its done word and its VCO band code, and every RF
  command but HOLD takes it in that die's own form. Its filter is its bandwidth class's words,
  which its SETUP and RATE write as MediaTek's: its FILTER comes after each of them, not before
  SETUP as on the other bands, and is at most 160 MHz wide (rf.MT7975_FILTER_MAX_MHZ). It has no
  HOLD (its synthesizer does not follow its frequency words alone): a tune with the lock kept is
  refused here first, before anything is sent, and a tune under two channels locks it again,
  saying so.
"""
import ipaddress
import json
import queue
import secrets
import sys
import threading
import time

from . import config, firmware, occupancy, rf, wm
from .config import local_link_for
from dataclasses import dataclass, replace

from .radio import (DEFAULT_BANDS, DEFAULT_FILTER_MHZ, MT7975_LO_RANGE, BandConfig, Radio, actual_lo,
                    eeprom_image, lo_range, unit_eeprom)
from .stream import (CAP_EXPORT_PLAN, EXPORT_LINK, GO_ADDR, PACKED_SHARE, REDUCED, REDUCED_MAX_RATE,
                     SENDER_MAX_DATAGRAMS, SPLIT, SPLIT16, SPLITS, Result, Stream, StreamError, check_host_mtu,
                     datagram_rate,
                     split_rates, uses_export, uses_sender, wire_rate)
from .service import announce_channels
from .unit import Unit

STATE_FILE = '/tmp/w1700k-state.json'
# The unit's boot id, its uptime in seconds, then the state file: what a controller follows.
READ_STATE = f'cat /proc/sys/kernel/random/boot_id; cut -d" " -f1 /proc/uptime; cat {STATE_FILE} 2>/dev/null; true'
# Another session's long operation is waited for this long, and believed for as long: a session
# killed in the middle of one leaves its mark behind.
BUSY_WAIT = 120.0
BANDS = (0, 1, 2)
DEFAULT_BAND = 1
# Why a band is off on a board (wm.bands_up): only the W1701K has one, band 0.
BAND_OFF = {0: "its die is an MT7975 (the W1701K's 2.4 GHz die), which our firmware brings up only when the "
               'configuration asks for it ("mt7975": "on", experimental)'}
BAND_OFF_STAGED = ("its die is an MT7975 (the W1701K's 2.4 GHz die), which this load brought up to stage {stage} "
                   'of its bring-up only; band 0 is up from stage on ("mt7975": "on")')
PACKINGS = config.PACKINGS
assert PACKINGS == tuple(PACKED_SHARE) + tuple(REDUCED)
# The order tried: lossless first, then the deepest. split is 14 bits where the unit alone cannot
# reduce (above REDUCED_MAX_RATE), the numbered ones where it can.
# split16 (16 bits at 320 Msps, 5.2 Gbit/s) is not among them: it is set by hand, and only where
# the link carries it.
AUTOMATIC = ('raw', 'full', 'half', SPLIT) + tuple(REDUCED)
FULL_MAX_RATE = 160_000_000       # the WM and the WA pack every chunk up to this rate, half of them above
TUNE_PHASE = ('keep', 'relock')       # a tune's say over the phase between a band's chains (Controller.tune)
TWO_CHANNELS_MAX_RATE = 160_000_000   # two channels at this rate each are what the radio moves at 320 Msps, its most
TWO_CHANNELS_GAIN = (2, 5)            # LNA and LPF index both chains are given when the AGC was on: mid-range
DEFAULT_LINK_MBPS = 10_000        # a port that reports no speed: the unit's 10 GbE
LINK_FILL = 0.975                 # the share of the link a stream may take (320 Msps half is 97.0 % of 10 GbE)
START_TIMEOUT = 10.0
# What a stream's ports sent is said at its stop where it is short of what they were handed by more
# than this share (and this many frames). The ports' counts run a little low by themselves
# [measured on a W1700K2, 2026-12-22: over a minute of 320 Msps by one port, 8.4 million frames, the
# adapter at the far end of eth2 counted 220 more than the port said it sent, and eth1's 288 more];
# the driver reads a port's counter and then clears it, which loses what is sent between the two.
PORTS_SHORT_SHARE = 1e-4
PORTS_SHORT_FRAMES = 100
COMMAND_TIMEOUT = 60.0


class ControlError(RuntimeError):
    pass


class Refused(ControlError):
    """A request turned down before anything changed: the receiver is as it was."""


LOCK_RESOLUTION_HZ = 100_000            # the lock-edge search's resolution
LOCK_NEAR_HZ = 20_000_000               # the edges lie this close to TUNE's reach: tried first
LOCK_MARGIN_HZ = 1_000_000              # the span kept inside the edges found (they wander ~0.1 MHz)


def two_paths_carry(packing, link_mbps, second_mbps):
    """Bits/s a stream under `packing` may put on two paths of these links (Mbit/s): the driver's
    export gives each path EXPORT_LINK of its link and shares the datagrams by them, so the two
    links together; the unit's senders take the paths in turn, half each, so twice the lesser link
    (a split stream has both, and is held to that)."""
    if uses_sender(packing):
        return 2 * min(link_mbps, second_mbps) * 1e6 * LINK_FILL
    return (link_mbps + second_mbps) * 1e6 * EXPORT_LINK


def paths_needed(packing, rate, link_mbps, second_mbps):
    """Of a stream's two paths, how many it needs: 1 where either link carries it alone (the
    other is there in case one goes), 2 where it takes both."""
    return 1 if wire_rate(packing, rate) <= min(link_mbps, second_mbps) * 1e6 * EXPORT_LINK else 2


def paths_for(packing, rate, link_mbps, piece=None, second_mbps=None, senders_second=True):
    """How many paths a stream at `rate` under `packing` needs: 1 where the link carries it, 2 where
    it needs a second path as well (`second_mbps`, that path's link; `senders_second` False where
    the unit's senders cannot use it), 0 where it does not fit, or the packers or the unit's senders
    cannot make it. A stream in pieces has one path."""
    if packing == 'full' and rate > FULL_MAX_RATE or packing in REDUCED and rate > REDUCED_MAX_RATE:
        return 0
    if packing in SPLITS and (piece or rate <= REDUCED_MAX_RATE):
        return 0                       # whole slices only, and only where the unit cannot do it alone
    if piece and datagram_rate(packing, rate, piece) > SENDER_MAX_DATAGRAMS:
        return 0
    need = wire_rate(packing, rate, piece)
    if need <= link_mbps * 1e6 * LINK_FILL:
        return 1
    if second_mbps and not piece and (senders_second or not uses_sender(packing)) and \
            need <= two_paths_carry(packing, link_mbps, second_mbps):
        return 2
    return 0


def packing_fits(packing, rate, link_mbps, piece=None, second_mbps=None, senders_second=True):
    """Whether a stream at `rate` under `packing` fits the link (or with a second path the two),
    the packers and the unit's senders."""
    return paths_for(packing, rate, link_mbps, piece, second_mbps, senders_second) > 0


def _links_carry(link_mbps, second_mbps=None):
    if not second_mbps:
        return f'the link carries {link_mbps / 1e3:g} (at most {LINK_FILL:.1%} of it)'
    return (f'the two paths carry {link_mbps / 1e3:g} and {second_mbps / 1e3:g} (the driver gives each '
            f"{EXPORT_LINK:.0%} of its link, the unit's senders half the stream each)")


def packing_for(rate, link_mbps=DEFAULT_LINK_MBPS, piece=None, second_mbps=None, senders_second=True):
    """The packing of a stream at `rate` on a link of `link_mbps` (and a second path's link of
    `second_mbps`, paths_for): raw where it fits, else every chunk packed (the most room on the
    link, lossless), else every other chunk, else reduced to the most bits that fit."""
    for packing in AUTOMATIC:
        if packing_fits(packing, rate, link_mbps, piece, second_mbps, senders_second):
            return packing
    if piece and not any(datagram_rate(p, rate, piece) <= SENDER_MAX_DATAGRAMS for p in AUTOMATIC if p != SPLIT):
        raise Refused(f'{rate / 1e6:g} Msps in datagrams of {piece} bytes (export.piece) is more than the '
                      f'unit sends: {datagram_rate(AUTOMATIC[-1], rate, piece) / 1e3:.0f} thousand a second '
                      f'even at {AUTOMATIC[-1]} bits per sample, of {SENDER_MAX_DATAGRAMS / 1e3:g}')
    if rate > REDUCED_MAX_RATE:
        need = wire_rate(SPLIT, rate)
        raise Refused(f'{rate / 1e6:g} Msps needs {need / 1e9:.2f} Gbit/s on the link even reduced to 14 bits '
                      f'(split between the radio and the unit, which is all they manage at that rate), '
                      f'and {_links_carry(link_mbps, second_mbps)}')
    need = wire_rate(AUTOMATIC[-1], rate, piece)
    raise Refused(f'{rate / 1e6:g} Msps needs {need / 1e9:.2f} Gbit/s on the link even at '
                  f'{AUTOMATIC[-1]} bits per sample, and {_links_carry(link_mbps, second_mbps)}')


@dataclass(frozen=True)
class Route:
    """How a stream is to leave: its packing; the first path's end on this host (local_link_for,
    or None), its MAC and its port's MTU; and where it takes a second path, that path
    (config.ExportPath, its dst_mac known), its end on this host and its port's MTU."""
    packing: str
    here: tuple | None
    dst_mac: str
    mtu: int
    second: config.ExportPath | None = None
    there: tuple | None = None
    second_mtu: int | None = None


def filter_for(cfg):
    """The analog filter that follows a band's sample rate: as wide as the rate (the widest the
    roll-off correction applies to, and no wider: the filter is what keeps aliases out), 320 MHz at
    640/2."""
    return min(DEFAULT_FILTER_MHZ, cfg.sample_rate // 1_000_000)


def default_rf(cfg, filter_mhz=DEFAULT_FILTER_MHZ):
    """A band's RF state after its SETUP. The analog filter is its own setting: it follows the
    sample rate, or is the one set by hand, kept across LO and sample-rate changes."""
    return {'lo_hz': cfg.lo_hz, 'agc': True, 'lna': None, 'lpf': None, 'filter_mhz': filter_mhz}


class Controller:
    def __init__(self, config, emit=None, unit=None):
        self.config = config
        self.emit = emit or (lambda event: None)
        self.unit = unit or Unit(config.unit)
        self.radio = Radio(self.unit, warn=lambda text: self._log('warn', text))
        self.stream = Stream(self.unit)
        self._ctl = None
        self.boot_id = None
        self.session = secrets.token_hex(4)   # this controller, among those that share the unit
        self._seen = None                 # the state file as this controller last wrote or read it
        self._unit_clock = None           # the unit's uptime minus this host's monotonic clock
        self.busy_other = None            # another session's long operation, and when it began
        self._busy_other_since = None     # (the unit's uptime)
        self.busy = None
        self.error = None
        self._reset()
        self.snapshot = self.state()

    def _reset(self):
        """The receiver of a unit that holds no state: nothing loaded, every band at its default."""
        self.loaded = False
        self.bands = dict(DEFAULT_BANDS)
        self.bands_ready = []
        self.bands_up = BANDS             # the bands the board's bring-up brings up (all, until a load says)
        # The stage the last load brought a W1701K's MT7975 up to, as its state word confirmed
        # (wm.STATE_MT7975); None where none was asked (every other board). 'on': band 0 is that die.
        self.mt7975 = None
        self.band = DEFAULT_BAND
        self.packing = None               # the running stream's packing; None: no stream
        self.channels = 1                 # a stream's channels: 1, or 2 (two chains of the band, sampled together)
        self.gain_was_agc = False         # a two-channel stream fixed the gain itself; a stop gives the AGC back
        self.link_mbps = None             # the export link's capacity, read at a stream start; None: not yet
        self.second_mbps = None           # the second path's (export.second), read so; None: none to use
        self.interfaces = []              # the unit's ports the running stream leaves by
        self.ports_sent = {}              # what each had sent when the stream started (stream.port_frames)
        self.needs = 1                    # how many of them it needs: 1 of two is a stream either carries
        self.packing_manual = None        # the running stream's packing as set by hand; None: chosen automatically
        self.filter_follows_rate = True   # each band's analog filter is filter_for() its sample rate
        self.rf = {b: default_rf(cfg, filter_for(cfg)) for b, cfg in self.bands.items()}
        self.synth_locked = [None] * len(BANDS)
        self.lo_lock = {}                 # band -> (lowest, highest) LO its synthesizer locks at, found at load
        # band -> its synthesizer's locks counted (None: its phase is not known to have been kept).
        # Each full lock leaves the band's chains at random in one of two phases half a turn apart
        # from each other: a comparison of two channels made under one count holds under that count.
        self.relocks = {b: 0 for b in BANDS}
        self.dcoc_fail = {b: 0 for b in BANDS}   # per band, its last DCOC's out-of-range word

    # --- state ---

    def state(self):
        cfg, rfs = self.bands[self.band], self.rf[self.band]
        return {
            'busy': self.busy or self.busy_other,
            'radio': {'loaded': self.loaded, 'band': self.band, 'rf_band': cfg.rf_band, 'lo_hz': cfg.lo_hz,
                      'sample_rate': cfg.sample_rate, 'capture_rate': cfg.capture_rate,
                      'bands_ready': sorted(self.bands_ready),
                      'bands_up': list(self.bands_up), 'mt7975': self.mt7975,
                      'synth_locked': list(self.synth_locked)},
            'stream': {'running': self.packing is not None, 'packing': self.packing,
                       'packing_manual': self.packing_manual is not None, 'link_mbps': self.link_mbps,
                       'second_mbps': self.second_mbps, 'interfaces': list(self.interfaces),
                       'needs': self.needs,
                       'sample_rate': cfg.sample_rate, 'center_hz': rfs['lo_hz'], 'channels': self.channels},
            'rf': dict(rfs, lo_range_hz=list(self.lo_lock.get(self.band, lo_range(self.band, self._mt7975(self.band)))),
                       filter_follows_rate=self.filter_follows_rate, relocks=self.relocks[self.band],
                       dcoc_out_of_range=[list(x) for x in wm.dcoc_out_of_range(self.dcoc_fail[self.band])]),
            'error': self.error,
        }

    def _changed(self):
        self.snapshot = self.state()
        self.emit({'event': 'state', 'state': self.snapshot})

    def _log(self, level, text):
        self.emit({'event': 'log', 'level': level, 'text': text})

    def _progress(self, text, fraction):
        self.emit({'event': 'progress', 'text': text, 'fraction': round(fraction, 3)})

    def _save(self):
        record = {'boot_id': self.boot_id, 'loaded': self.loaded, 'band': self.band,
                  'lo_lock': {str(b): list(v) for b, v in self.lo_lock.items()},
                  'bands': {str(b): c.as_dict() for b, c in self.bands.items()},
                  'bands_ready': self.bands_ready, 'packing': self.packing, 'link_mbps': self.link_mbps,
                  'second_mbps': self.second_mbps, 'interfaces': self.interfaces, 'needs': self.needs,
                  'ports_sent': self.ports_sent,
                  'bands_up': list(self.bands_up), 'mt7975': self.mt7975,
                  'channels': self.channels, 'gain_was_agc': self.gain_was_agc,
                  'packing_manual': self.packing_manual, 'filter_follows_rate': self.filter_follows_rate,
                  'rf': {str(b): v for b, v in self.rf.items()}, 'synth_locked': self.synth_locked,
                  'relocks': [self.relocks[b] for b in BANDS],
                  # last, after everything the unit's own reader of this file looks for: whose it
                  # is, and the long operation that session is in the middle of
                  'session': self.session, 'busy': self.busy,
                  'busy_since': self._unit_now() if self.busy else None}
        text = json.dumps(record)
        self.unit.push(text.encode(), STATE_FILE)
        self._seen = text

    def _unit_now(self):
        """The unit's uptime now, as far as the last reading of it tells; None before the first."""
        return None if self._unit_clock is None else round(time.monotonic() + self._unit_clock, 2)

    def attach(self):
        """Adopt the receiver state the unit holds for this boot, and a stream already running."""
        self._follow()
        self._check_stream()
        self._changed()

    def _follow(self):
        """Adopt what the unit holds where that is not what this controller last saw there:
        another session's change, or a reboot. True when the receiver is not as it was believed."""
        text = self.unit.check(READ_STATE)
        boot_id, _, rest = text.partition('\n')
        uptime, _, saved = rest.partition('\n')
        boot_id, saved = boot_id.strip(), saved.strip()
        try:
            self._unit_clock = float(uptime) - time.monotonic()
        except ValueError:
            pass
        if boot_id == self.boot_id and saved == self._seen:
            if self.busy_other and not self._busy_fresh():      # that session went away mid-operation
                self.busy_other = None
                self._changed()
                return True
            return False
        if self.boot_id is not None and boot_id != self.boot_id:
            self._log('warn', 'the unit has rebooted: its radio is not loaded')
            self._close_ctl()
            self._reset()
        self.boot_id, self._seen = boot_id, saved
        self.busy_other = None
        try:
            record = json.loads(saved) if saved else None
            if record and record.get('boot_id') == self.boot_id:
                self._restore(record)
        except (ValueError, KeyError, TypeError):
            self._log('warn', 'ignoring an unreadable receiver state on the unit')
        self._changed()
        return True

    def _busy_fresh(self):
        now, since = self._unit_now(), self._busy_other_since
        # (two sessions' readings of the unit's clock differ by their round trips: a mark that
        # seems to lie a moment ahead is a fresh one)
        return not isinstance(since, (int, float)) or now is None or now - since < BUSY_WAIT

    def _restore(self, record):
        bands = {int(b): BandConfig(int(b), **c).validate() for b, c in record['bands'].items()}
        rfs = {int(b): dict(v) for b, v in record['rf'].items()}
        if (sorted(bands) != list(BANDS) or sorted(rfs) != list(BANDS) or record['band'] not in BANDS
                or record['packing'] not in (None, *PACKINGS)
                or any(set(v) != set(default_rf(bands[b])) for b, v in rfs.items())):
            raise ValueError('inconsistent state')
        self.bands, self.band = bands, record['band']
        self.loaded, self.bands_ready = bool(record['loaded']), list(record['bands_ready'])
        self.packing = record['packing']
        self.channels = 2 if record.get('channels') == 2 and self.packing else 1
        self.gain_was_agc = bool(record.get('gain_was_agc')) and self.channels == 2
        link, second = record.get('link_mbps'), record.get('second_mbps')
        self.link_mbps = link if isinstance(link, int) and not isinstance(link, bool) and link > 0 else None
        self.second_mbps = second if isinstance(second, int) and not isinstance(second, bool) and second > 0 else None
        ports = record.get('interfaces')
        self.interfaces = list(ports) if self.packing and isinstance(ports, list) and len(ports) <= 2 and \
            all(isinstance(p, str) for p in ports) else []
        self.needs = 1 if record.get('needs') == 1 else max(1, len(self.interfaces))
        sent = record.get('ports_sent')
        self.ports_sent = {p: n for p, n in sent.items() if p in self.interfaces and isinstance(n, int)
                           and not isinstance(n, bool)} if isinstance(sent, dict) else {}
        manual = record.get('packing_manual')
        self.packing_manual = manual if manual in PACKINGS and self.packing else None
        self.filter_follows_rate = bool(record.get('filter_follows_rate', True))
        self.rf = rfs
        self.lo_lock = {int(b): tuple(v) for b, v in record.get('lo_lock', {}).items()}
        counts = record.get('relocks')
        if isinstance(counts, list) and len(counts) == len(BANDS) and all(type(v) is int and v >= 0 for v in counts):
            self.relocks = dict(zip(BANDS, counts))
        up = record.get('bands_up', BANDS)
        if isinstance(up, list) and up and set(up) <= set(BANDS):
            self.bands_up = tuple(sorted(up))
        stage = record.get('mt7975')
        self.mt7975 = stage if stage in config.MT7975_STAGES[1:] else None
        locks = record.get('synth_locked', [None] * len(BANDS))
        if len(locks) == len(BANDS) and all(v in (None, True, False) for v in locks):
            self.synth_locked = list(locks)
        busy = record.get('busy') if record.get('session') != self.session else None
        self._busy_other_since = record.get('busy_since')
        self.busy_other = busy if isinstance(busy, str) and self._busy_fresh() else None

    # --- operations ---

    def run(self, busy, operation, *args):
        """Run one operation with the busy flag set and errors recorded in the state. A request
        that is refused (Refused: the receiver stays as it was) is logged, not recorded: the
        state's error is what is wrong with the receiver, and it keeps the one it had."""
        before = self.error
        try:
            self._wait_turn()
        except Exception as exc:
            self.error = str(exc)
            self._log('error', self.error)
            self._changed()
            raise
        self.busy, self.error = busy, None
        self._changed()
        try:
            if busy:
                self._save()        # the other sessions show it, and wait
            return operation(*args)
        except Refused as exc:
            self.error = before
            self._log('error', str(exc))
            raise
        except Exception as exc:
            self.error = str(exc)
            self._log('error', self.error)
            raise
        finally:
            self.busy = None
            if busy:
                try:
                    self._save()
                except Exception as exc:        # the unit is gone: the others will see that themselves
                    self._log('warn', f'the receiver state was not saved: {exc}')
            self._changed()

    def _wait_turn(self):
        """The receiver as the unit holds it now, once no other session is in the middle of a long
        operation on it."""
        self._follow()
        deadline = time.monotonic() + BUSY_WAIT
        while self.busy_other and time.monotonic() < deadline:
            time.sleep(0.3)
            self._follow()
        if self.busy_other:
            self._log('warn', f'another session has been {self.busy_other} for {BUSY_WAIT:.0f} s: going ahead')
            self.busy_other = None

    def load(self, band=None):
        """Download our firmware and bring the radio up from cold, every band at its LO and sample rate."""
        return self.run('loading', self._load, band)

    def configure(self, band, sample_rate=None, lo_hz=None, capture_rate=None):
        """Capture `band`, optionally at another sample rate (RATE) and LO (TUNE); what is not given
        stays. A sample rate alone is captured at that rate; band 2's 640/2 is 320 Msps captured
        at 640 (radio.RATE_CODE)."""
        if band not in self.bands:
            raise ValueError('band 0, 1 or 2')
        self._check_band_up(band)
        cur = self.bands[band]
        if sample_rate is None:
            if capture_rate is not None:
                raise ValueError('a capture rate needs its sample rate')
            sample_rate, capture_rate = cur.sample_rate, cur.capture_rate
        cfg = BandConfig(band, cur.lo_hz if lo_hz is None else int(lo_hz), sample_rate,
                         capture_rate).validate(self._mt7975(band))
        self._check_lock_range(band, cfg.lo_hz)
        return self.run('configuring', self._configure, cfg)

    def start(self, packing=None, channels=None):
        """Start streaming; `packing` sets it by hand, as export.packing does for every stream.
        `channels` 2 streams two receive chains of the band (chains 0 and 1, the radio's two
        capture paths), sampled at the same instants, each at the band's sample rate: together
        they cost what one channel costs at twice that rate. The host's stream service is told
        first, and lays every slot out by channel (w1700k_stream.h). None: one channel.

        A stream that runs is left as it is, unless `channels` names another number than it has:
        then it is stopped and started again with that many (a stream cannot change its channels
        as it runs: its chunks do not say how many they hold). Whether the radio and the link
        carry it is found out first, so a number they refuse leaves the stream running."""
        if packing is not None and packing not in PACKINGS:
            raise ValueError(f'packing: one of {", ".join(PACKINGS)}')
        if channels not in (None, 1, 2):
            raise ValueError('channels: 1 or 2')
        return self.run('starting', self._start_or_switch, packing, channels)

    def _start_or_switch(self, packing, channels):
        if self.packing and channels is not None and channels != self.channels:
            return self._switch_channels(channels)
        return self._start(packing, channels)

    def _switch_channels(self, channels):
        """The running stream stopped and started again with `channels` channels, its packing set
        by hand kept. Refused before anything changes where that many are not streamed at this
        rate or do not fit the link; a start that fails after the stop is tried again with the
        channels the stream had, and the failure is raised either way."""
        before, manual = self.channels, self.packing_manual
        self._packing_at(self._stream_rate(self.bands[self.band], channels), manual)
        self._log('info', f'the stream is started again with {"two channels" if channels == 2 else "one channel"}')
        self._stop()
        if before == 2 and self.gain_was_agc:   # one channel has its AGC again, as after a stop that was asked
            self.gain_was_agc = False
            self._gain(True, None, None)
        self.channels = 1
        try:
            return self._start(manual, channels)
        except Exception:
            self._log('warn', f'it did not start with {channels}: started again as it was')
            try:
                self._start(manual, before)
            except Exception as again:
                self._log('error', f'and not as it was either: {again}')
            raise

    def stop(self):
        return self.run('stopping', self._stop_asked)

    def _stop_asked(self):
        """A stop that was asked for: the next stream is one channel again unless it says
        otherwise, and the AGC is back if two channels took it away."""
        result = self._stop()
        if self.channels != 1:
            self.channels = 1
            if self.gain_was_agc:
                self.gain_was_agc = False
                self._gain(True, None, None)
            self._save()
        return result

    def tune(self, hz, phase=None):
        """The active band's LO. `phase` is what becomes of the phase between the band's chains:
        None keeps it while a two-channel stream runs, wherever the synthesizer's lock reaches
        (rf.hold), and locks again otherwise; 'keep' keeps it or refuses; 'relock' locks again.
        Every new lock is counted in the state (rf.relocks)."""
        if phase not in (None, *TUNE_PHASE):
            raise ValueError(f'phase: {" or ".join(TUNE_PHASE)}')
        return self.run(None, self._tune, int(hz), phase)

    def rephase(self, chain=1):
        """Start one chain's LO path of the active band again: the phase between it and the band's
        other chains falls anew, at random, in one of its two states half a turn apart (what a
        new lock does to every chain, done to one with the synthesizer left alone). Counted with
        the locks (rf.relocks). For whoever can tell the states apart and wants a particular one
        (tools/two_channel.py align)."""
        return self.run(None, self._rephase, chain)

    def gain(self, agc=False, lna=None, lpf=None):
        return self.run(None, self._gain, agc, lna, lpf)

    def filter(self, mhz):
        """The active band's analog filter, set by hand: filters no longer follow the sample rate."""
        return self.run(None, self._filter, mhz)

    def filter_follow(self, on=True):
        """Whether every band's analog filter follows its sample rate; turned on, they are set to it."""
        return self.run(None, self._filter_follow, bool(on))

    def trim(self, code):
        """The active band's filter RC trim: every chain's trim word. Band 0's MT7975: chains 0, 2
        and 3 (rf.set_trim)."""
        self._require_loaded()
        return rf.set_trim(self._session(), self.band, code)

    def occupancy(self, seconds=occupancy.SECONDS, per_second=occupancy.PER_SECOND,
                  threshold_db=occupancy.THRESHOLD_DB, keep=False):
        """One occupancy report of the stream that runs: what the radio's DSP core saw in `seconds`
        of it, at about `per_second` snapshots a second (occupancy.py). keep: leave it running."""
        return self.run(None, self._occupancy, seconds, per_second, threshold_db, keep)

    def rf_status(self):
        """The active band's synthesizer, filter codes and gain words as the hardware reads them
        (band 0's MT7975: its own, rf.status)."""
        self._require_loaded()
        out = rf.status(self._session(), self.band, mt7975=self._mt7975(self.band))
        self._check_locks()
        self._changed()
        return out

    def poll(self):
        """Adopt what another session has changed, and notice a stream that ended on its own
        (overrun, lost source, killed pump)."""
        self._follow()
        self._check_stream()

    def _check_stream(self):
        if self.busy_other:
            return      # that session is stopping or restarting it: its end is not the stream's own
        if self.packing and self.stream.finished():
            result = self._finish_stream()
            self.error = f'the stream ended: {result.text}'
            self._log('error', self.error)
            self._changed()

    def close(self):
        self._close_ctl()
        self.unit.close()

    # --- implementation ---

    def _require_loaded(self):
        if not self.loaded:
            raise Refused('the radio is not loaded')

    def _mt7975(self, band):
        """Whether `band` is a W1701K's MT7975, brought up (band 0, as the last load's bring-up
        left it: config.mt7975 'on', wm.STATE_MT7975 and band 0 up)."""
        return band == 0 and self.mt7975 == 'on' and 0 in self.bands_up

    def _refuse_on_mt7975(self, band, what, why):
        """Refused before anything is sent: a command our firmware refuses for band 0's MT7975."""
        if self._mt7975(band):
            raise Refused(f'{what} is not available on band 0 of this board: its die is an MT7975 (the W1701K\'s '
                          f'2.4 GHz die), and {why}')

    def _link(self):
        return self.link_mbps or DEFAULT_LINK_MBPS

    def _second_link(self):
        """The second path's link as the last start read it, where a stream may take that path."""
        export = self.config.export
        return self.second_mbps if export.second and not export.piece else None

    def _senders_second(self):
        return self._sender_second(self.config.export) is not None

    @staticmethod
    def _sender_second(export):
        """export.second as a path for the unit's senders, which go through its network stack: the
        far end has to be in the network of the address they send from."""
        second = export.second
        if not second:
            return None
        try:
            near = ipaddress.ip_interface(f'{second.src_ip}/24').network
            return second if ipaddress.ip_address(second.dst_ip) in near else None
        except ValueError:
            return None

    def _carried(self, packing, rate):
        """Whether the running stream's paths carry `packing` at `rate`."""
        second = self._second_link() if len(self.interfaces) > 1 else None
        return packing_fits(packing, rate, self._link(), self.config.export.piece, second, self._senders_second())

    def _packing_at(self, rate, manual=None):
        """The packing of a stream at `rate`: the one set by hand (this stream's, else the
        configuration's) where the packers can do it, else the one the rate and the link (and a
        second path's) give."""
        manual = manual or self.config.export.packing
        if not manual:
            return packing_for(rate, self._link(), self.config.export.piece, self._second_link(),
                               self._senders_second())
        if manual == 'full' and rate > FULL_MAX_RATE:
            raise Refused(f'packing full is set by hand, and the radio packs every chunk only up to '
                          f'{FULL_MAX_RATE / 1e6:g} Msps, not {rate / 1e6:g}')
        if manual in REDUCED and rate > REDUCED_MAX_RATE:
            raise Refused(f'packing {manual} is set by hand, and the unit reduces the bits per sample only '
                          f'up to {REDUCED_MAX_RATE / 1e6:g} Msps, not {rate / 1e6:g}')
        if manual in SPLITS and (rate <= REDUCED_MAX_RATE or self.config.export.piece):
            raise Refused(f'packing {manual} is set by hand; it is for whole slices above '
                          f'{REDUCED_MAX_RATE / 1e6:g} Msps, where the unit cannot reduce a stream alone')
        # More than 5 Gbit/s on the wire: by hand, and only where the link (or the two paths) carries it.
        if manual == SPLIT16 and not packing_fits(SPLIT16, rate, self._link(), None, self._second_link(),
                                                  self._senders_second()):
            raise Refused(f'packing split16 is set by hand, and it needs {wire_rate(SPLIT16, rate) / 1e9:.2f} Gbit/s '
                          f'on the link, and {_links_carry(self._link(), self._second_link())}: '
                          f'packing split is 14 bits in {wire_rate(SPLIT, rate) / 1e9:.2f}')
        return manual

    def _tune(self, hz, phase=None):
        self._require_loaded()
        b = self.band
        self._check_lock_range(b, hz)
        self._retune(b, hz, phase)

    def _rephase(self, chain):
        self._require_loaded()
        if type(chain) is not int or not 0 <= chain < rf.CHAINS[self.band]:
            raise ValueError(f'chain: 0..{rf.CHAINS[self.band] - 1}')
        self.relocks[self.band] += 1
        self._save()
        rf.rephase(self._session(), self.band, chain)

    def _retune(self, b, hz, phase=None):
        """Band b's LO, by tune()'s rule for the phase between its chains."""
        must = phase == 'keep'
        keep = must or phase is None and bool(self.packing) and self.channels == 2 and b == self.band
        if keep and self._mt7975(b):
            # no HOLD of the MT7975 (its synthesizer does not follow its words alone): a tune, which locks again
            if must:
                self._refuse_on_mt7975(b, 'a tune with the lock kept', 'its synthesizer does not follow its frequency '
                                                                       'words alone')
            self._log('warn', f'band {b}: its MT7975 has no HOLD: locked again at {hz / 1e6:.3f} MHz, '
                              'and the phase between its channels may have turned half a turn')
            self._tune_band(b, hz)
            return
        if keep and self._hold_band(b, hz, must):
            return
        if keep:
            self._log('warn', f'band {b}: {hz / 1e6:.3f} MHz is beyond what its lock reaches; locked again, and '
                              'the phase between its channels may have turned half a turn')
        self._tune_band(b, hz)

    def _hold_band(self, b, hz, must):
        """Band b's LO moved with its lock kept (HOLD): whether it was. Not when the unit will not;
        `must` makes that a refusal. A lock that did not follow is locked again here either way,
        and with `must` that is an error once it is."""
        if self.synth_locked[b] is False:
            if must:
                raise Refused(f'band {b} has no lock to keep')
            return False
        try:
            actual = rf.hold(self._session(), b, hz, bands=self.bands_up, mt7975=self._mt7975(0))
        except rf.HoldRefused as exc:
            if must:
                raise Refused(f'{exc}; a tune that locks again reaches it, and may turn the phase between '
                              'the channels half a turn')
            return False
        except rf.HoldLost as exc:
            self._log('warn', f'{exc}; locking again')
            self._tune_band(b, hz)
            if must:
                raise ControlError(f'{exc}: the band was locked again there, and the phase between its '
                                   'channels may have turned half a turn')
            return True
        self.rf[b]['lo_hz'] = actual
        self.bands[b] = replace(self.bands[b], lo_hz=actual)
        self._save()
        return True

    def _check_lock_range(self, band, hz):
        span = self.lo_lock.get(band)
        if span and not span[0] <= hz <= span[1]:
            raise ValueError(f'band {band} locks {span[0] / 1e6:.1f}-{span[1] / 1e6:.1f} MHz on this unit')

    def _locks_at(self, band, hz):
        self.relocks[band] += 1
        try:
            rf.tune(self._session(), band, hz, mt7975=self._mt7975(band))
            return True
        except rf.SynthUnlocked:
            return False

    def _probe_lock(self, band):
        """Band's lockable LO span on this unit: from its LO (locked) towards each end of TUNE's reach,
        bisected on TUNE's lock result to LOCK_RESOLUTION_HZ, LOCK_MARGIN_HZ inside the edges found
        (they differ from die to die by tens of MHz); the band is retuned to its LO afterwards. A
        band whose LO does not lock keeps TUNE's reach. Band 0's MT7975 by its health words
        (rf.mt7975_unlocked), within its TUNE's reach."""
        home, reach = self.bands[band].lo_hz, lo_range(band, self._mt7975(band))
        if not self._locks_at(band, home):
            return tuple(reach)
        edges = []
        for bound in reach:
            inward = 1 if bound < home else -1
            if self._locks_at(band, bound):
                edges.append(bound)
                continue
            near = bound + inward * LOCK_NEAR_HZ
            good = near if self._locks_at(band, near) else home
            bad = bound
            while abs(bad - good) > LOCK_RESOLUTION_HZ:
                mid = (good + bad) // 2
                if self._locks_at(band, mid):
                    good = mid
                else:
                    bad = mid
            edges.append(good + inward * LOCK_MARGIN_HZ)
        self._locks_at(band, home)
        return tuple(edges)

    def _tune_band(self, b, hz):
        """Band b's LO (TUNE), mid-stream too; the LO realised is the band's from now on. Its
        synthesizer locks again, which is counted."""
        self.relocks[b] += 1
        try:
            actual = rf.tune(self._session(), b, hz, mt7975=self._mt7975(b))
        except rf.SynthUnlocked:
            self.synth_locked[b] = False
            self._save()
            raise
        self.rf[b]['lo_hz'] = actual
        self.bands[b] = replace(self.bands[b], lo_hz=actual)
        self.synth_locked[b] = True
        self._save()

    def _check_locks(self):
        """Every band's synthesizer lock; an unlocked band is an error that only a power cycle
        clears, not a reason to reload."""
        health = rf.synth_health(self._session(), self.bands_up, self._mt7975(0))
        self.synth_locked = [None if h is None else h[0] == 0 for h in health]
        self._save()
        unlocked = [self._unlocked(b, health[b][0]) for b, ok in enumerate(self.synth_locked) if ok is False]
        if unlocked:
            self.error = str(unlocked[0])
            self._log('error', '; '.join(map(str, unlocked)))

    def _unlocked(self, band, flag):
        return rf.SynthUnlocked(band, rf.mt7975_why(flag) if self._mt7975(band) else '')

    def _gain(self, agc, lna, lpf):
        self._require_loaded()
        if agc:
            lna = lpf = None
        elif lna is None or lpf is None:
            raise ValueError('gain: agc, or both lna and lpf')
        rf.set_gain(self._session(), self.band, lna, lpf)
        self.rf[self.band].update(agc=bool(agc), lna=lna, lpf=lpf)
        self._save()

    def _filter(self, mhz):
        self._require_loaded()
        if mhz not in rf.FILTER_CODE:
            raise ValueError(f'filter: one of {", ".join(map(str, rf.FILTER_CODE))} MHz')
        given = self._filter_cap(self.band, mhz)
        if given != mhz:
            self._log('info', f'band {self.band}: its MT7975 has no filter wider than {given} MHz (MediaTek\'s widest, '
                              f'the 160 MHz class\'s); {mhz} MHz gives it that one')
        rf.set_filter(self._session(), self.band, given)
        self.rf[self.band]['filter_mhz'] = given
        self.filter_follows_rate = False
        self._save()

    def _filter_follow(self, on):
        self.filter_follows_rate = on
        if on and self.loaded:
            for b in self.bands_up:
                self._follow_filter(b)
        self._save()

    def _follow_filter(self, b):
        """Band b's filter at its sample rate, if filters follow."""
        want = self._filter_cap(b, filter_for(self.bands[b]))
        if self.filter_follows_rate and self.rf[b]['filter_mhz'] != want:
            rf.set_filter(self._session(), b, want)
            self.rf[b]['filter_mhz'] = want

    def _filter_cap(self, band, mhz):
        """The filter a band is given for `mhz`: that one, but on band 0's MT7975 no wider than its
        widest (rf.MT7975_FILTER_MAX_MHZ: its FILTER 320 gives the 160 MHz class's words)."""
        return min(mhz, rf.MT7975_FILTER_MAX_MHZ) if self._mt7975(band) else mhz

    def _mt7975_filter(self, cfg):
        """Band 0's MT7975 after its SETUP or RATE at `cfg`: those write MediaTek's filter of the
        bandwidth class (its class words are its filter, include/hw/adie/mt7975.h), so its own is
        given again here, every time (the other bands' FILTER is independent of SETUP and RATE and
        comes before SETUP, for SETUP's DC-offset calibration to run at it; band 0's DC-offset
        calibration follows this in _set_band, so it runs at this filter too). Nothing on another
        band."""
        if not self._mt7975(cfg.band):
            return
        mhz = self._filter_at(cfg)
        rf.set_filter(self._session(), cfg.band, mhz)
        if cfg.band in self.rf:
            self.rf[cfg.band]['filter_mhz'] = mhz

    def _occupancy(self, seconds, per_second, threshold_db, keep):
        self._require_loaded()
        if not self.packing:
            raise Refused('occupancy is measured beside a stream: start one')
        if self.channels != 1:
            # The DSP reads a chunk as one chain's samples in time order; a two-channel stream's
            # chunks hold two chains, two samples of each in turn (iq_format.h).
            raise Refused('occupancy reads a stream of one channel: this one has two')
        if not 0 < seconds <= 600:
            raise ValueError('occupancy: up to 600 seconds')
        cfg, session = self.bands[self.band], self._session()
        every = max(1, round(seconds * per_second))
        if every > 0xFFFF:
            raise ValueError('occupancy: at most 65535 snapshots a report')
        last = occupancy.head(session)['seq']
        occupancy.on(session, occupancy.period_for(cfg.sample_rate, per_second), every, threshold_db)
        try:
            # A report takes as long as its snapshots take, and beside a 320 Msps stream the
            # firmware gets to fewer of them a second than were asked for.
            _, words = occupancy.wait(session, last, timeout=4 * seconds + 5)
        except occupancy.OccupancyError as exc:
            raise Refused(str(exc))     # nothing is wrong with the receiver: the stream goes on
        finally:
            if not keep:
                occupancy.off(session)
        result = occupancy.decode(words, cfg.sample_rate, self.rf[self.band]['lo_hz'])
        return dict(result, wifi=occupancy.wifi_channels(result))

    def _command(self, op, *args, timeout=COMMAND_TIMEOUT):
        """One radio command on our WM; raises ControlError with the firmware's reason."""
        return self._outcome(op, self._wm().radio(op, *args, timeout=timeout))

    @staticmethod
    def _outcome(op, res):
        """A radio command's outcome (wm.Wm.radio), or ControlError with the firmware's reason."""
        if res['res']:
            reason = wm.RADIO_RESULTS.get(res['res'], f'result {res["res"]}')
            if res['fails']:
                reason += f' ({wm.RADIO_FAILS.get(res["fail_code"], "failure")} {res["fail_arg"]:#x})'
            raise ControlError(f'{op}: {reason}')
        return res

    def _filter_of(self, band):
        """The analog filter the band is given, MHz."""
        return self._filter_at(self.bands[band])

    def _filter_at(self, cfg):
        """The analog filter band cfg.band is given at cfg's sample rate, MHz: the rate's while
        filters follow it, else the one set by hand (_filter_cap's on band 0's MT7975)."""
        if self.filter_follows_rate:
            mhz = filter_for(cfg)
        else:
            mhz = self.rf.get(cfg.band, {}).get('filter_mhz') or DEFAULT_FILTER_MHZ
        return self._filter_cap(cfg.band, mhz)

    def _set_band(self, cfg):
        """A band at its LO and sample rate (SETUP: everything that follows from them, the synthesizer,
        the DC-offset calibration at the band's filter) and its capture path. The analog filter is
        not part of it (FILTER, set at load before SETUP; band 0's MT7975 after it, _mt7975_filter).
        The band keeps the LO the synthesizer realises."""
        self.relocks[cfg.band] += 1
        if self._mt7975(cfg.band):
            # Band 0's MT7975 takes its filter after SETUP (_mt7975_filter): SETUP without its DCOC,
            # the filter, then the DC-offset calibration at that filter, as the other bands' SETUP
            # runs it at theirs.
            self._command('setup', cfg.band, cfg.lo_hz & 0xFFFFFFFF, cfg.lo_hz >> 32,
                          cfg.rate_code | wm.RADIO_CHAN_NO_DCOC)
            self._mt7975_filter(cfg)
            res = self._command('dcoc', cfg.band)
        else:
            res = self._command('setup', cfg.band, cfg.lo_hz & 0xFFFFFFFF, cfg.lo_hz >> 32, cfg.rate_code)
        self._dcoc_checked(cfg.band, res)
        self._command('capture', cfg.band, cfg.rate_code)
        self.bands[cfg.band] = replace(cfg, lo_hz=actual_lo(cfg.band, cfg.lo_hz, self._mt7975(cfg.band)))

    def _dcoc_checked(self, band, res):
        """What the band's DC-offset calibration found out of range (the result's dcoc word, wm.py
        dcoc_out_of_range), kept for the state and said once as a warning: the band works, with a
        larger offset on those chains (the MT7976 and MT7977 were given the item's default codes,
        the W1701K's MT7975 keeps what its engine left)."""
        word = res.get(f'dcoc{band}', 0)
        if word and word != self.dcoc_fail[band]:
            items = ', '.join(f'chain {chain} {item}' for chain, item in wm.dcoc_out_of_range(word))
            self._log('warn', f'band {band}: its DC-offset calibration left codes out of range ({items}): '
                              'those chains keep a larger DC offset')
        self.dcoc_fail[band] = word

    def _set_rate(self, cfg):
        """A band's sample rate alone (RATE: no synthesizer, no DCOC; LO and filter stay, but band 0's
        MT7975's filter, given again, _mt7975_filter), then its capture path."""
        self._command('rate', cfg.band, cfg.rate_code)
        self._mt7975_filter(cfg)
        self._command('capture', cfg.band, cfg.rate_code)

    def _check_band_up(self, band):
        """Refused: a band that is off on this board (as its last load found it)."""
        if band not in self.bands_up:
            if band == 0 and self.config.mt7975 == 'on' and self.mt7975 != 'on':
                done = f'brought up to stage {self.mt7975} only' if self.mt7975 else 'did not bring up'
                why = (f"its die is an MT7975 (the W1701K's 2.4 GHz die), which the last load {done}: a load brings "
                       'band 0 up, as the configuration now asks ("mt7975": "on")')
            elif band == 0 and self.mt7975:
                why = BAND_OFF_STAGED.format(stage=self.mt7975)
            else:
                why = BAND_OFF.get(band, 'its bring-up leaves it off')
            raise Refused(f'band {band} is not available on this board: {why}; '
                          f'band{"s" if len(self.bands_up) > 1 else ""} {" and ".join(map(str, self.bands_up))} '
                          f'{"are" if len(self.bands_up) > 1 else "is"}')

    def _bringup(self):
        """BRINGUP, with the MT7975 stage the configuration asks for as its argument (config.mt7975:
        'none' is 0, what every board has always been sent): the state word it leaves. A board
        without an MT7975 refuses a stage before anything is written (its identification records
        the stage as a bad argument), which is said as that."""
        stage = self.config.mt7975
        arg = wm.RADIO_MT7975[stage]
        out = self._wm().radio('bringup', arg, timeout=COMMAND_TIMEOUT)
        if arg and out['res'] == wm.RADIO_ERR_HW and out['fails'] and (out['fail_code'], out['fail_arg']) == \
                (wm.FAIL_ARG, arg):
            raise ControlError(f'bringup: our firmware refused the MT7975 stage "{stage}" that the configuration asks '
                               f'for ("mt7975": "{stage}"): only the W1701K\'s board has an MT7975, and this board has '
                               'none. Nothing of the bring-up ran; leave "mt7975" out of the configuration to load it')
        return self._outcome('bringup', out)['state']

    def _load(self, band=None):
        if band is not None:
            if band not in BANDS:
                raise ValueError('band 0, 1 or 2')
            if (self.mt7975 or 'none') == self.config.mt7975:
                self._check_band_up(band)   # the board as the last load found it, at the stage asked now
            self.band = band
        if self.packing:
            self._stop()
        self._close_ctl()
        fw = firmware.load(self.config.firmware_dir)
        eeprom = self._eeprom()
        self.loaded, self.bands_ready, self.lo_lock = False, [], {}
        self._save()
        self._progress('loading our firmware', 0.0)
        wm.load(self.radio, fw, self.config.unit.module, self.config.unknown_rom)
        w = self._wm()
        w.wait_running()
        if self.config.raw_access:
            w.unlock()
            self._log('warn', 'our WM is unlocked, as the configuration says (raw_access): raw programs and calls '
                              'reach anything, what could transmit and the eFuse included')
        self._progress('bringing the radio up', 0.3)
        w.put_eeprom(eeprom)
        self.mt7975 = None
        state = self._bringup()
        self.bands_up = wm.bands_up(state) or BANDS
        self.mt7975 = self.config.mt7975 if state & wm.STATE_MT7975 else None
        if self._mt7975(0) and not MT7975_LO_RANGE[0] <= self.bands[0].lo_hz <= MT7975_LO_RANGE[1]:
            self._log('warn', f'band 0 was at {self.bands[0].lo_hz / 1e6:.3f} MHz, which its MT7975 is not tuned to '
                              f'(our firmware tunes it {MT7975_LO_RANGE[0] / 1e6:.0f}-{MT7975_LO_RANGE[1] / 1e6:.0f} '
                              f'MHz): set up at {DEFAULT_BANDS[0].lo_hz / 1e6:.0f} MHz instead')
            self.bands[0] = replace(self.bands[0], lo_hz=DEFAULT_BANDS[0].lo_hz)
        asked = self.band if self.band not in self.bands_up else None    # off on this board
        if asked is not None:
            self.band = DEFAULT_BAND if DEFAULT_BAND in self.bands_up else self.bands_up[0]
            if band is None:                      # the band captured before, not one asked for now
                self._log('warn', f'band {asked}, captured before, is not up in this load '
                                  f'({BAND_OFF.get(asked, "its bring-up leaves it off")}): band {self.band} '
                                  'is captured instead')
        for i, b in enumerate([b for b in self.bands_up if b != self.band] + [self.band]):
            self._progress(f'band {b}', 0.5 + 0.15 * i)
            if not self._mt7975(b):         # the MT7975's comes after its SETUP (_mt7975_filter)
                rf.set_filter(self._session(), b, self._filter_of(b))   # before SETUP's DCOC
            self._set_band(self.bands[b])
            self.bands_ready.append(b)
        self._progress('lock ranges', 0.95)
        self.lo_lock = {b: self._probe_lock(b) for b in self.bands_up}
        self._command('select', self.band)
        self.loaded = True
        self.rf = {b: default_rf(cfg, self._filter_of(b)) for b, cfg in self.bands.items()}
        self.synth_locked = rf.synth_locks(self._session(), self.bands_up, self._mt7975(0))
        self._save()
        self._progress('ready', 1.0)
        if asked is not None and band is not None:   # loaded, capturing another band: the request is refused
            self._check_band_up(asked)

    def _wm(self):
        return wm.Wm(self.unit, session=self._session())

    def _eeprom(self):
        """The calibration to load: a file the user named; else what the unit itself carries, so
        that a host with several units never gives one unit another's; else the one saved copy."""
        try:
            path = config.eeprom_path(self.config)
            if path is None:
                own = unit_eeprom(self.unit)
                if own is not None:
                    return eeprom_image(own)
                path = config.saved_eeprom()
            return eeprom_image(path.read_bytes())
        except config.ConfigError as exc:
            raise ControlError(str(exc))
        except OSError as exc:
            raise ControlError(f'cannot read the calibration EEPROM {path}: {exc.strerror}')

    def _configure(self, cfg):
        b = cfg.band
        running = self.packing
        if not self.loaded:
            self.bands[b], self.band = cfg, b
            self._load(b)                 # the band asked for in this command
            return
        old = self.bands[b]
        manual = self.packing_manual
        if running:
            # refused before anything changes: what the stream's channels cost at that rate (two
            # channels have a highest rate of their own), and a packing for it
            needed = self._packing_at(self._stream_rate(cfg, self.channels), manual)
        if cfg.rate_code == old.rate_code and b in self.bands_ready:
            # the band's rate unchanged: switch the capture (mid-stream when the running packing
            # carries that rate, else restarted with the packing it needs), then the LO alone if it
            # moved
            if b != self.band:
                # a stream chosen automatically keeps a packing that its paths still carry; one set
                # by hand is that one. Two channels are started again on the other band (the switch
                # on a running ring is tried with one capture path only), and stay two.
                if running and self.channels == 1 and (
                        running == needed and (manual or self._carried(running, cfg.sample_rate))
                        or not manual and running not in REDUCED and running not in SPLITS
                        and self._carried(running, cfg.sample_rate)):
                    self._switch_mid_stream(b)
                else:
                    if running:
                        self._stop()
                    self._command('select', b)
                    self.band = b
                    self._save()
                    if running:
                        self._start(manual)
            if cfg.lo_hz != old.lo_hz:
                self._retune(b, cfg.lo_hz)
            return
        # another sample rate: RATE (no synthesizer: the LO, gain and filter stay), then the LO
        if running:
            self._stop()
        self.band = b
        if b in self.bands_ready:                 # not ready until its capture is set again
            self.bands_ready.remove(b)
            self._save()
        self._set_rate(replace(cfg, lo_hz=old.lo_hz))
        self.bands[b] = replace(old, sample_rate=cfg.sample_rate, capture_rate=cfg.capture_rate)
        self._follow_filter(b)
        self.bands_ready.append(b)
        self._command('select', b)
        self._save()
        if cfg.lo_hz != old.lo_hz:
            self._retune(b, cfg.lo_hz)
        if running:
            self._start(manual)

    def _switch_mid_stream(self, band):
        before, after = rf.select_band(self._session(), band)
        self.band = band
        if len(self.interfaces) > 1:      # the band's rate may take both paths where the last took one
            self.needs = paths_needed(self.packing, self._stream_rate(self.bands[band], self.channels),
                                      self._link(), self.second_mbps)
        self._save()
        self._log('info', f'capturing band {band} from ICAP0 write pointer {before:#x}..{after:#x}')
        self._check_locks()

    def _stream_rate(self, cfg, channels):
        """The rate a stream of `channels` channels costs: the radio, the unit and the link carry
        two channels at a band's rate exactly as they carry one at twice it. Two are refused where
        the capture is another datapath (the 320 MHz class, and so 640/2) and where twice the rate
        is more than the radio can move."""
        if channels == 1:
            return cfg.sample_rate
        if cfg.capture_rate != cfg.sample_rate or cfg.sample_rate > TWO_CHANNELS_MAX_RATE:
            raise Refused(f'two channels are streamed up to {TWO_CHANNELS_MAX_RATE / 1e6:g} Msps each, captured at '
                          f'that rate; band {cfg.band} is at {cfg.sample_rate / 1e6:g} (captured at '
                          f'{cfg.capture_rate / 1e6:g})')
        return 2 * cfg.sample_rate

    def _announce(self, channels):
        """The host's stream service told how many channels the stream about to start has, so
        that its first slot is already laid out for them."""
        name = self.config.export.service
        if name and announce_channels(channels, name):
            return
        if channels == 2:
            self._log('warn', 'no w1700k-stream of this user on this host was told that the stream has two channels '
                              '(none running, or one from before two channels): whoever reads it must know')

    def _equal_gain(self):
        """Two channels are compared with each other, so both chains get one fixed gain: under the
        AGC each chain's gain steps by itself, and their ratio and phase step with it. A gain set
        by hand is left as it is."""
        if self.rf[self.band]['agc']:
            self._gain(False, *TWO_CHANNELS_GAIN)
            self.gain_was_agc = True
            self._log('info', f'two channels: the gain is fixed at LNA {TWO_CHANNELS_GAIN[0]}, LPF '
                              f'{TWO_CHANNELS_GAIN[1]} on both chains instead of the AGC (set another with gain)')

    def _start(self, packing=None, channels=None):
        if self.packing:
            return
        if channels is None:
            channels = self.channels      # a stream this controller restarts keeps its channels
        if not self.loaded:
            self._load()
        export = self.config.export
        manual = packing or export.packing
        rate = self._stream_rate(self.bands[self.band], channels)
        route = self._route(export, rate, manual)
        exchanged = False
        if route.second:
            cabled = self._as_cabled(export)
            if cabled is not export:          # the ports' links as they are cabled
                export, route, exchanged = cabled, self._route(cabled, rate, manual), True
        if route.second:
            problem = self._second_problem(route)
            if problem:
                self._log('warn', f'{problem}: the stream leaves by {export.interface} alone')
                route = self._route(export, rate, manual, alone=True)
        if not route.second and not exchanged:
            reached = self._as_reached(export)
            if reached is not export:         # by the port its far end is on, at that port's link
                export, route = reached, self._route(reached, rate, manual, alone=True)
        packing, second = route.packing, route.second
        self.stream.check_mtu(export.interface, route.mtu, packing, export.piece)
        mtu = min(route.mtu, route.second_mtu) if second else route.mtu    # a datagram of the senders fits both
        if route.here:
            check_host_mtu(route.here[0], route.here[2], export.dst_ip, packing, export.piece, mtu)
        if uses_sender(packing, export.piece):
            # The senders go through the unit's network stack: by the port of each path, whichever
            # way round the cables are.
            if second:
                self.stream.sender_address(second.interface, second.src_ip)
            for path in (export, second) if second else (export,):
                self.stream.route_by(path.interface, path.dst_ip)
        needs = paths_needed(packing, rate, self._link(), self.second_mbps) if second else 1
        if second and needs == 1:
            self._log('info', f'packing {packing} leaves by {export.interface} and {second.interface}: '
                              f'{wire_rate(packing, rate) / 1e9:.2f} Gbit/s, which either carries alone if '
                              'the other\'s link goes')
        elif second:
            self._log('info', f'packing {packing} leaves by {export.interface} and {second.interface}: '
                              f'{wire_rate(packing, rate) / 1e9:.2f} Gbit/s of the '
                              f'{two_paths_carry(packing, self._link(), self.second_mbps) / 1e9:.2f} the two carry')
        if channels == 2:
            self._equal_gain()
        self._announce(channels)
        self.stream.install_own(self._wm(), packing, channels)
        paced, paced_second = self._export_paced(export, second, packing, rate)
        ports = [export.interface] + ([second.interface] if second else [])
        self.ports_sent = self.stream.port_frames(ports)      # before the stream's first frame
        self.stream.launch(paced, route.dst_mac, packing, mtu, paced_second)
        self.packing, self.packing_manual, self.channels = packing, manual, channels
        self.interfaces = ports
        self.needs = needs if second else 1
        self._save()
        try:
            self._wait_producer()
        except Exception:
            self._abort_start()
            raise
        self._check_locks()

    def _route(self, export, rate, manual, alone=False):
        """The packing of a stream at `rate` (`manual`: set by hand) and the paths it leaves by, each
        port's link read now (link_mbps, second_mbps): by the first alone where its link carries
        that packing, else also by the second (export.second) where it is usable, unless `alone`."""
        # Without a destination MAC in the configuration, the stream goes to this host.
        here = None if export.dst_mac else local_link_for(export.dst_ip)
        dst_mac = export.dst_mac or here[1]
        speed, mtu = self.stream.check_interface(export.interface)
        self.link_mbps = min((v for v in (speed, export.link_mbps) if v), default=None)
        port = None if alone else self._second_port(export)
        self.second_mbps = port[2] if port else None
        packing = self._packing_at(rate, manual)
        if not port or uses_sender(packing) and not self._senders_second():
            return Route(packing, here, dst_mac, mtu)
        path, there, _, second_mtu = port
        return Route(packing, here, dst_mac, mtu, path, there, second_mtu)

    def _second_port(self, export):
        """export.second as a stream may use it: (the path with its dst_mac, its end on this host
        or None, its link in Mbit/s, its port's MTU). None where there is none, where the stream is
        sent in pieces, and where its port or its far end cannot be used, which is said."""
        second = export.second
        if not second or export.piece:
            return None
        try:
            speed, mtu = self.stream.check_interface(second.interface)
            there = None if second.dst_mac else local_link_for(second.dst_ip)
        except (StreamError, config.ConfigError) as exc:
            self._log('warn', f'export.second: {exc}; the stream leaves by {export.interface} alone')
            return None
        link = min((v for v in (speed, second.link_mbps) if v), default=DEFAULT_LINK_MBPS)
        return replace(second, dst_mac=(second.dst_mac or there[1]).lower()), there, link, mtu

    def _second_problem(self, route):
        """Why the second path cannot take its part of this stream, or None: its port's MTU and its
        far end's (where that is this host), the unit's mt7996-stream (which must say what the
        driver can do), and the driver's export by two ports (W1700K_SDR_CAP_EXPORT_PLAN) where the
        export carries the stream."""
        second, packing = route.second, route.packing
        try:
            self.stream.check_mtu(second.interface, route.second_mtu, packing)
            if route.there:
                check_host_mtu(route.there[0], route.there[2], second.dst_ip, packing, None,
                               min(route.mtu, route.second_mtu))
        except StreamError as exc:
            return f'export.second: {exc}'
        caps = self.stream.capabilities()
        if caps is None:
            return ("the unit's mt7996-stream does not say what its driver can do (--info): it is from before the "
                    'stream by two ports; install the clients of this build')
        if uses_export(packing) and not caps & CAP_EXPORT_PLAN:
            return ("the unit's driver does not export by two ports (W1700K_SDR_CAP_EXPORT_PLAN): install the "
                    'module of this build')
        return None

    def _export_paced(self, export, second, packing, rate):
        """The two paths as the driver's export is told them for a split stream at `rate`: of each
        link, what the unit's senders leave of the share a stream may take (LINK_FILL). The
        driver holds its export to the link it is told (--link); the senders go through the
        network stack and are held by nothing. Told the links whole, the export sent up to 97 %
        of each beside the senders' third of it: more in a moment than the port takes, and the
        unit lost 0.9 % of the datagrams inside, after every send had succeeded [measured on a
        W1701K, two 2.5 GbE links at 320 Msps]. Other streams have only the one or the other, and
        are told the links as they are."""
        if packing not in SPLITS or not second:
            return export, second
        senders = split_rates(rate, packing)[1] / 2 / 1e6      # Mbit/s by each path: they take the two in turn

        def less(path, link):
            return replace(path, link_mbps=max(1, int((link * LINK_FILL - senders) / EXPORT_LINK)))
        return less(export, self._link()), less(second, self.second_mbps)

    # The unit's two fast ports: a stream by one of them may be cabled to the other.
    OTHER_PORT = {'eth1': 'eth2', 'eth2': 'eth1'}

    def _as_reached(self, export):
        """The export leaving by the port its far end is on, for a stream by one path: the port the
        configuration names where that reaches the host's end (or where nothing can be told), else
        the unit's other stream port (export.second's, or the other of eth1 and eth2) where that
        one is up and does. Asked of each port as _as_cabled asks (stream.far_mac). A second path
        in the configuration takes the port the first leaves."""
        second = export.second
        other = second.interface if second else self.OTHER_PORT.get(export.interface)
        if not other or other == export.interface:
            return export
        try:
            wanted = (export.dst_mac or local_link_for(export.dst_ip)[1]).lower()
        except config.ConfigError:
            return export
        if self.stream.far_mac(export.interface, export.dst_ip) == wanted:
            return export
        try:
            self.stream.check_interface(other)
        except StreamError:
            return export
        if self.stream.far_mac(other, export.dst_ip) != wanted:
            return export
        self._log('info', f'{export.dst_ip} is at the far end of {other}, not of {export.interface}: the stream '
                          f'leaves by {other}')
        return replace(export, interface=other,
                       second=replace(second, interface=export.interface) if second else None)

    def _as_cabled(self, export):
        """The export with its two paths' ports exchanged where the cables are the other way round:
        each port is asked which MAC answers at its far end (stream.far_mac), and where each reaches
        the other path's host end, each path takes the other's port and keeps its addresses and
        its link_mbps (what its far end takes). The driver's export is addressed by MAC, port by
        port, and sent by the wrong port it arrives nowhere, with nothing said. Anything but a
        clean exchange (a port that does not answer, a far end that is neither) is left as the
        configuration has it, and said where it is known to be wrong."""
        second = export.second
        paths, wanted = export.paths(), []
        for path in paths:
            try:
                host = None if path.dst_mac else local_link_for(path.dst_ip)
            except config.ConfigError:
                return export
            wanted.append((path.dst_mac or host[1]).lower())
        if wanted[0] == wanted[1]:
            return export
        found = [self.stream.far_mac(path.interface, path.dst_ip) for path in paths]
        if found == wanted[::-1]:
            self._log('info', f'the cables are the other way round: {second.interface} reaches {export.dst_ip} and '
                              f'{export.interface} reaches {second.dst_ip}; the stream\'s paths take the ports so')
            return replace(export, interface=second.interface, second=replace(second, interface=export.interface))
        for path, want, got in zip(paths, wanted, found):
            if got and got != want:
                self._log('warn', f'{path.interface} reaches {got}, not {want} ({path.dst_ip}): what is sent by it '
                                  'for that address does not arrive')
        return export

    def _wait_producer(self):
        """Running once the pump serves the mailbox and the producer has taken the go word."""
        session = self._session()
        deadline = time.monotonic() + START_TIMEOUT
        while time.monotonic() < deadline:
            try:
                values, via_pump = session.ctl(read=(GO_ADDR, 1))
            except rf.CtlTimeout:
                values, via_pump = [None], False          # the stream is still taking the device
            if via_pump and values[0] == 0:
                return
            if self.stream.finished():
                raise StreamError('the stream ended at start')
            time.sleep(0.2)
        raise StreamError('the WM producer did not take the go word')

    def _abort_start(self):
        self.stream.signal_stop()
        try:
            self.stream.wait_finished()
            result = self._finish_stream()
            self._log('error', f'stream start failed: {result.text}')
        except StreamError as exc:
            self._log('error', str(exc))
            self.packing = self.packing_manual = None
            self.interfaces, self.needs, self.ports_sent = [], 1, {}
            self._save()

    def _stop(self):
        if not self.packing:
            return None
        self.stream.signal_stop()
        self.stream.wait_finished()
        ports, ports_before = list(self.interfaces), dict(self.ports_sent)
        result = self._finish_stream()
        level = 'info' if result.ok else 'warn'
        self._log(level, f'stream {result.text}: {result.chunks} chunks in {result.seconds} s')
        sent = (result.reader or {}).get('send') or {}
        if sent.get('senders'):
            # the unit's own senders (a reduced packing, or small datagrams): what they could not carry
            short = sent.get('lapped', 0) or sent.get('errors', 0) or sent.get('rerouted', 0)
            other = sent.get('rerouted', 0)
            self._log('warn' if short else 'info',
                      f'the unit sent {sent.get("slices", 0)} slices in {sent.get("datagrams", 0)} datagrams; '
                      f'{sent.get("lapped", 0)} skipped (the senders fell behind), {sent.get("errors", 0)} send '
                      f'errors, {sent.get("busy", 0)} waits for the link'
                      + (f', {other} batches sent by the other path (their own did not reach its far end)'
                         if other else ''))
        exported = (result.reader or {}).get('export') or {}
        if exported.get('result'):
            self._log('warn', f'the driver\'s export ended with {exported.get("result")}: '
                              f'{exported.get("unsent", 0)} completions were not sent')
        elif exported.get('unsent'):
            # it goes on after falling behind: a far end that stalled for longer than the ring holds
            self._log('warn', f'the driver\'s export fell behind and passed over {exported.get("unsent")} '
                              f'completions (at most {exported.get("max_lag", 0)} behind)')
        split = (result.reader or {}).get('split') or {}
        if split.get('on'):
            # the radio's own chunks: how wide the shift it was given ranged (7 holds full scale)
            self._log('warn' if split.get('shift_errors') else 'info',
                      f'the radio reduced its chunks under shifts {split.get("shift_lowest")} to '
                      f'{split.get("shift_highest")} ({split.get("shift_writes", 0)} changes, '
                      f'{split.get("shift_errors", 0)} failed); the driver exported {exported.get("slices", 0)} of them')
        self._say_ports_short(ports, ports_before, exported.get('slices', 0) + sent.get('datagrams', 0))
        return result

    def _say_ports_short(self, ports, before, handed):
        """Says so where the stream's ports sent fewer frames than they were handed: `handed`
        datagrams by the driver's export and the unit's senders together, each one frame, against
        what each port's own counter gained since `before` (stream.port_frames at the start).

        Nothing else counts these. A port whose far end holds it back with pause frames sends
        less than it is given; the SoC's packet switch then drops the rest after the driver's
        queue, so the export sees nothing refused and the port's tx_dropped does not move
        [measured on a W1700K2, 2026-12-22: 320 Msps half by two ports into adapters that took 8.1
        of its 9.7 Gbit/s: 16 % of the datagrams, counted nowhere]. A link that drops out for a
        moment does the same. The ports' counts take in what else they sent (the control
        connection's frames), so what is said is at least what was lost, and a loss smaller than
        that traffic is not seen."""
        if not handed or not ports or set(before) != set(ports):
            return
        after = self.stream.port_frames(ports)
        if set(after) != set(ports) or any(after[p] < before[p] for p in ports):
            return
        each = {p: after[p] - before[p] for p in ports}
        short = handed - sum(each.values())
        if short <= max(PORTS_SHORT_FRAMES, handed * PORTS_SHORT_SHARE):
            return
        by_port = ' and '.join(f'{p} sent {n}' for p, n in each.items())
        self._log('warn', f'{short} of the {handed} datagrams handed to the unit\'s '
                          f'{"ports" if len(ports) > 1 else "port"} did not leave it '
                          f'({100 * short / handed:.3g} %): {by_port} frames. Nothing else counts them: '
                          'they were dropped inside the unit after the driver\'s queue, as when the far end '
                          'holds a port back with pause frames or a link drops out')

    def _finish_stream(self):
        packing = self.packing
        try:
            result = self.stream.collect_own(self._wm(), packing)
        except (StreamError, wm.WmError) as exc:
            self._log('warn', f'stream clean-up: {exc}')
            result = Result(0, 0, 0.0, False, None)
        self.packing = self.packing_manual = None
        self.interfaces, self.needs, self.ports_sent = [], 1, {}
        self._save()
        return result

    def _session(self):
        if self._ctl is None or self._ctl.process.poll() is not None:
            self._close_ctl()
            self._ctl = rf.CtlSession(self.unit, own_wm=True)
        return self._ctl

    def _close_ctl(self):
        if self._ctl is not None:
            self._ctl.close()
            self._ctl = None


# --- w1700k serve ---

def _require(args, key, kind, optional=False):
    value = args.get(key)
    if value is None and optional:
        return None
    if not isinstance(value, kind) or isinstance(value, bool) and kind is not bool:
        raise ValueError(f'{key}: expected {getattr(kind, "__name__", kind)}')
    return value


def handle(controller, request):
    """Run one request; the reply fields beyond id/ok."""
    op = request.get('op')
    if op == 'status':
        return {}
    if op == 'load':
        controller.load(_require(request, 'band', int, optional=True))
    elif op == 'configure':
        controller.configure(_require(request, 'band', int), _require(request, 'sample_rate', int, True),
                             _require(request, 'lo_hz', (int, float), True),
                             _require(request, 'capture_rate', int, True))
    elif op == 'start':
        controller.start(_require(request, 'packing', str, optional=True),
                         _require(request, 'channels', int, optional=True))
    elif op == 'stop':
        controller.stop()
    elif op == 'tune':
        controller.tune(_require(request, 'hz', (int, float)), _require(request, 'phase', str, optional=True))
    elif op == 'rephase':
        chain = _require(request, 'chain', int, optional=True)
        controller.rephase(1 if chain is None else chain)
    elif op == 'gain':
        controller.gain(bool(request.get('agc')), _require(request, 'lna', int, True), _require(request, 'lpf', int, True))
    elif op == 'filter':
        controller.filter(_require(request, 'mhz', int))
    elif op == 'filter_follow':
        controller.filter_follow(_require(request, 'on', bool))
    elif op == 'occupancy':
        seconds, per_second = _require(request, 'seconds', (int, float), True), _require(request, 'per_second', int, True)
        threshold = _require(request, 'threshold_db', (int, float), True)
        return {'occupancy': controller.occupancy(occupancy.SECONDS if seconds is None else seconds,
                                                  occupancy.PER_SECOND if per_second is None else per_second,
                                                  occupancy.THRESHOLD_DB if threshold is None else threshold,
                                                  bool(request.get('keep')))}
    else:
        raise ValueError(f'unknown op {op!r}')
    return {}


def serve(controller, stdin=None, stdout=None, poll_seconds=2.0):
    """Newline-delimited JSON requests on stdin, one reply each, events in between (see README)."""
    stdin, stdout = stdin or sys.stdin, stdout or sys.stdout
    out_lock = threading.Lock()

    def send(obj):
        with out_lock:
            stdout.write(json.dumps(obj) + '\n')
            stdout.flush()

    controller.emit = send
    requests = queue.Queue()

    def worker():
        try:
            controller.attach()
        except Exception as exc:
            send({'event': 'log', 'level': 'error', 'text': f'cannot reach the unit: {exc}'})
        while True:
            try:
                item = requests.get(timeout=poll_seconds)
            except queue.Empty:
                try:
                    controller.poll()
                except Exception as exc:
                    send({'event': 'log', 'level': 'warn', 'text': f'stream check failed: {exc}'})
                continue
            if item is None:
                return
            try:
                extra = handle(controller, item)
                send({'id': item['id'], 'ok': True, **extra, 'state': controller.snapshot})
            except Exception as exc:
                send({'id': item['id'], 'ok': False, 'error': str(exc)})

    thread = threading.Thread(target=worker, name='w1700k-controller', daemon=True)
    thread.start()
    for line in stdin:
        if not line.strip():
            continue
        try:
            request = json.loads(line)
            if not isinstance(request, dict) or not isinstance(request.get('id'), int):
                raise ValueError('a request is an object with an integer id')
        except ValueError as exc:
            send({'event': 'log', 'level': 'error', 'text': f'bad request: {exc}'})
            continue
        if request.get('op') == 'status':
            send({'id': request['id'], 'ok': True, 'state': controller.snapshot})
        else:
            requests.put(request)
    requests.put(None)
    thread.join()
    controller.close()
