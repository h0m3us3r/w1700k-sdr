#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Receiver measurements of the running stream, after the methods of the Libre Space Foundation's
"Evaluation of SDR Boards and Toolchains" (Csete and Christiansen, 2020, section 2.1): noise figure
by the minimum detectable signal and by the Y-factor, blocking dynamic range, and spectral purity.

The report's instrument is a channel of 500 Hz picked out of the stream away from DC, with an RMS
power detector behind it and a spectrum beside it. Here that is one transform a block: a
Blackman-Harris window whose noise bandwidth is the measurement bandwidth, the bin at the channel
the detector, the bins round it the spectrum. The window keeps a signal 20 bins off (5 kHz at
500 Hz) 92 dB down, so a blocker beside the channel does not leak into it.

    rx_eval.py power  [measurement options] [record options]   one measurement, as a JSON line
    rx_eval.py watch  [measurement options] [--every S]        a line a measurement against the first
    rx_eval.py spurs  [--nfft N] [--seconds S] [--threshold DB] [--out FILE]
                                                               the whole band's spectrum: floor and lines
    rx_eval.py nf FILE [--loss DB]                             noise figure from recorded MDS points
    rx_eval.py yfactor FILE --enr DB [--loss DB]               noise figure from a noise source on and off
    rx_eval.py bdr FILE --mds DBM [--loss DB]                  blocking dynamic range from recorded points

Measurement options: --offset HZ (the channel's place from the LO, default 1 MHz: off DC), --bw HZ
(500), --span HZ (the spectrum each side of the channel, 20 kHz), --seconds S (2), --channel 0|1 (of
a two-channel stream), --blocker HZ (an unwanted signal's place from the channel: left out of the
search for lines). Record options: --test NAME, --input-dbm X or --off (the generator's level, or
that it is off), --source on|off (a noise source), --out FILE (append the line).

What to do with them, the report's procedures (nothing here drives a generator: set it by hand and
say what it is set to):

  Noise figure, MDS method. Generator through a DC block and an attenuator into the receiver; AGC
  off (`w1700k gain --lna L --lpf F`). `power --test mds --off --out f.jsonl` with the generator
  off, then `power --test mds --input-dbm X --out f.jsonl` at a few levels from the noise up
  (`watch` shows the rise as the level is turned: the report's point is the level that raises the
  channel 3 dB). `nf f.jsonl --loss DB` (the block's, attenuator's and cable's loss) gives the MDS,
  the input that equals the noise in the bandwidth, and NF = MDS + 174 - 10 log10(bandwidth).
  Y-factor. A calibrated noise source on the input: `power --test y --source off`, `--source on`,
  then `yfactor f.jsonl --enr DB`: NF = ENR - 10 log10(10^(Y/10) - 1).
  Blocking dynamic range. An unwanted tone 5 kHz, 100 kHz and 1 MHz from the channel: `power --test
  bdr --blocker HZ --off`, then `--input-dbm X` rising; `bdr f.jsonl --mds DBM` gives the level at
  which the noise beside the channel has risen 3 dB or a line stands 3 dB over it, less the MDS.
  Spectral purity. A 50-ohm terminator on the input, the highest gain: `spurs`.

Levels are in dBFS: 0 dBFS is a tone of the radio's full scale (8192 counts). A level in dBm needs
a generator: `nf` reports the gain from dBm to dBFS it finds. --seconds is how much signal is
measured, not how long it takes: up to 40 Msps a measurement keeps up with the stream, above that
it takes the newest block each time and passes over what came meanwhile (2 s of a 160 Msps stream:
about 25 s on an 8-core arm64 host). On antennas the readings move with what is on the air (the
noise beside a channel by half a dB to 3 dB from one second to the next on a 5 GHz band): the
report's figures are for a generator or a terminator on the input. The stream's own corrections change
what is measured (the roll-off correction the level away from the LO, the DC and I/Q correction
the image and the LO's line): each record says whether they were on. A stream must be running and
w1700k-stream serving it on this host. Needs numpy.
"""
import argparse
import json
import math
import sys
import time
from pathlib import Path

import numpy as np

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'host'))
sys.path.insert(0, str(HERE.parent / 'tests'))

SLICE = 2048
FULL_SCALE = 8192.0
WINDOW = (0.35875, 0.48829, 0.14128, 0.01168)   # Blackman-Harris, four terms: side lobes 92 dB down
ENBW_BINS = 2.0044                              # its noise bandwidth, bins
MAIN_LOBE = 4                                   # bins each side that a line fills
SHM_NAME = '/w1700k-stream'


def window(n):
    """The Blackman-Harris window over n samples (periodic)."""
    k = 2 * np.pi * np.arange(n) / n
    a = WINDOW
    return (a[0] - a[1] * np.cos(k) + a[2] * np.cos(2 * k) - a[3] * np.cos(3 * k)).astype(np.float32)


def smooth(n):
    """The whole number nearest n (at least 1) with no prime factor over 5: a transform of that many
    slots is fast, where one of 313 (a prime) is not."""
    def ok(m):
        for f in (2, 3, 5):
            while m % f == 0:
                m //= f
        return m == 1
    n = max(1, int(round(n)))
    for d in range(n):
        for m in (n - d, n + d):
            if m >= 1 and ok(m):
                return m
    return n


def block_length(rate, bw, per=SLICE):
    """Samples to a block whose window has a noise bandwidth of about `bw`: a whole number of the
    stream's slots (`per` samples each), of small prime factors; and the bandwidth that length
    really gives."""
    n = smooth(ENBW_BINS * rate / bw / per) * per
    return n, ENBW_BINS * rate / n


def dbfs(power):
    return 10 * math.log10(power / FULL_SCALE ** 2) if power > 0 else -math.inf


class Detector:
    """The channel and the spectrum round it, summed over blocks.

    Each block's transform is scaled so that a bin reads a tone's power where a tone is and the
    noise in the measurement bandwidth where there is none: |X|^2 / (sum of the window)^2."""

    def __init__(self, rate, offset_hz=1e6, bw_hz=500.0, span_hz=20e3, per=SLICE, blocker_hz=None):
        self.rate = rate
        self.length, self.bw = block_length(rate, bw_hz, per)
        self.bin_hz = rate / self.length
        self.k0 = int(round(offset_hz / self.bin_hz))
        self.offset = self.k0 * self.bin_hz
        if abs(self.offset) > rate / 2 - span_hz:
            raise ValueError(f'the channel at {offset_hz:+.0f} Hz and its span do not fit {rate / 1e6:g} Msps')
        self.half = max(8, int(round(span_hz / self.bin_hz)))
        self.w = window(self.length)
        self.scale = 1.0 / float(self.w.sum(dtype=np.float64)) ** 2
        self.sum = np.zeros(2 * self.half + 1)
        self.blocks = 0
        self.blocker = None if blocker_hz is None else int(round(blocker_hz / self.bin_hz))

    def add(self, z):
        """One block of `length` complex samples."""
        if len(z) != self.length:
            raise ValueError('a block of another length')
        spectrum = np.fft.fft(z * self.w)
        at = (self.k0 + np.arange(-self.half, self.half + 1)) % self.length
        self.sum += (spectrum[at].real ** 2 + spectrum[at].imag ** 2) * self.scale
        self.blocks += 1

    def result(self):
        """The channel's power, the noise beside it and the strongest line beside it, in counts^2
        and as offsets from the channel.

        The noise is the median of the bins beside the channel (outside the channel's and the
        blocker's own lobes), put right for the median of a mean of `blocks` exponentials lying a
        little under the mean. A line is the strongest of those bins."""
        if not self.blocks:
            raise ValueError('no block was measured')
        p = self.sum / self.blocks
        rel = np.arange(-self.half, self.half + 1)
        beside = np.abs(rel) > MAIN_LOBE
        if self.blocker is not None:
            beside &= np.abs(rel - self.blocker) > 2 * MAIN_LOBE
        noise = float(np.median(p[beside])) / (1 - 1 / (3.0 * self.blocks)) if self.blocks > 1 else float(np.median(p[beside]))
        peak = int(np.argmax(np.where(beside, p, 0)))
        return {'power': float(p[self.half]), 'noise': noise, 'line': float(p[peak]),
                'line_offset_hz': float(rel[peak] * self.bin_hz), 'blocks': self.blocks,
                'bw_hz': self.bw, 'offset_hz': self.offset}


# ----------------------------------------------------------------------------------------------
# The stream
# ----------------------------------------------------------------------------------------------

def read_slots(shm, first, count, run):
    """`count` consecutive slots from `first` of run `run`, int16 (count, SLICE, 2), or None when
    one of them is not that run's samples (lost, an event, overwritten meanwhile)."""
    import stream_shm
    mask, base = shm.get('ring_slices') - 1, shm.get('samples_offset')
    want = [stream_shm.tag(run, i) for i in range(first, first + count)]

    def tags_ok():
        return all(shm.tag(i) & ~stream_shm.TAG_FLAT == t for i, t in zip(range(first, first + count), want))

    if not tags_ok():
        return None
    start = first & mask
    over = start + count - (mask + 1)
    if over <= 0:
        raw = np.frombuffer(shm.map, dtype='<i2', count=2 * SLICE * count, offset=base + start * 4 * SLICE).copy()
    else:
        raw = np.concatenate([np.frombuffer(shm.map, dtype='<i2', count=2 * SLICE * (count - over), offset=base + start * 4 * SLICE),
                              np.frombuffer(shm.map, dtype='<i2', count=2 * SLICE * over, offset=base)])
    return raw.reshape(count, SLICE, 2) if tags_ok() else None


def blocks(shm, length, channel=0, seconds=2.0, rate=None, wait=10.0, sleep=time.sleep, clock=time.monotonic):
    """Blocks of `length` consecutive complex samples of one channel of the running stream, each
    wholly newer than the last (the newest there is: what lies between two blocks is skipped),
    until they add up to `seconds` of signal or the stream gives none for `wait` seconds. Yields
    complex64 arrays."""
    margin = 8
    want = None if rate is None else max(1, int(math.ceil(seconds * rate / length)))
    got, last_run, next_first, quiet = 0, None, 0, clock()
    while want is None or got < want:
        run, newest, channels = shm.layout()
        per = SLICE // channels
        count = -(-length // per)
        first = newest - margin - count
        if run != last_run:
            last_run, next_first = run, 0
        raw = None
        if run and channel < channels and first >= next_first:
            raw = read_slots(shm, first, count, run)       # None: a loss or an event in it, or overwritten
            next_first = first + count
        if raw is None:
            if clock() - quiet > wait:
                return
            sleep(0.005)
            continue
        raw = raw[:, channel * per:(channel + 1) * per, :].reshape(-1, 2)[:length]
        quiet = clock()
        got += 1
        yield raw[:, 0].astype(np.float32) + 1j * raw[:, 1].astype(np.float32)


def radio_state():
    """What the controller knows of the radio and the stream, or None when it cannot be asked."""
    try:
        from w1700k import config
        from w1700k.controller import Controller
        c = Controller(config.load(None), emit=lambda e: None)
        c.attach()
        s = c.state()
        c.close()
        return s
    except Exception:                                        # no configuration, no unit: the options say the rate
        return None


def measure(shm, rate, args, sleep=time.sleep):
    """One measurement of the running stream as a record."""
    _, _, channels = shm.layout()
    det = Detector(rate, args.offset, args.bw, args.span, SLICE // channels, args.blocker)
    lost = shm.get('lost')
    for z in blocks(shm, det.length, args.channel, args.seconds, rate, sleep=sleep):
        det.add(z)
    if not det.blocks:
        raise SystemExit('rx_eval: the stream gave no samples: is one running, and w1700k-stream serving it?')
    r = det.result()
    return {'power_dbfs': round(dbfs(r['power']), 3), 'noise_dbfs': round(dbfs(r['noise']), 3),
            'line_dbfs': round(dbfs(r['line']), 3), 'line_offset_hz': round(r['line_offset_hz'], 1),
            'blocks': r['blocks'], 'bw_hz': round(r['bw_hz'], 3), 'offset_hz': round(r['offset_hz'], 1),
            'rate': rate, 'channel': args.channel, 'lost_meanwhile': shm.get('lost') - lost,
            'iq_correct': bool(shm.get('iq_active')), 'flatten': bool(shm.get('flatten_active'))}


# ----------------------------------------------------------------------------------------------
# The figures
# ----------------------------------------------------------------------------------------------

def lin(db):
    return 10 ** (db / 10)


def crossing(points, level):
    """The x at which y first reaches `level` along points [(x, y)] sorted by x (a line between
    the two that bracket it), or None."""
    for (x0, y0), (x1, y1) in zip(points, points[1:]):
        if y0 < level <= y1:
            return x0 + (level - y0) * (x1 - x0) / (y1 - y0)
    return points[0][0] if points and points[0][1] >= level else None


def noise_figure_mds(records, loss_db=0.0):
    """Noise figure by the minimum detectable signal from records of one channel: some with the
    generator off (input_dbm None), some with it at a level.

    The noise N is that of the generator-off records (beside the channel, so that many bins
    stand behind it). The gain from dBm to dBFS comes from the points that stand well out of the
    noise, (P - N) / input; the MDS is the input that equals the noise, N / gain, which is the
    input that raises the channel 3 dB. `by_crossing` is the report's own reading: where the
    recorded points pass 3 dB over the noise. The loss before the receiver is taken off both."""
    off = [r for r in records if r.get('input_dbm') is None]
    on = sorted((r for r in records if r.get('input_dbm') is not None), key=lambda r: r['input_dbm'])
    if not off or not on:
        raise ValueError('needs records with the generator off and records with it on')
    bw = on[0]['bw_hz']
    noise = float(np.mean([lin(r['noise_dbfs']) for r in off]))
    gains = [(lin(r['power_dbfs']) - noise) / lin(r['input_dbm'] - loss_db) for r in on if lin(r['power_dbfs']) >= 4 * noise]
    out = {'noise_dbfs': 10 * math.log10(noise), 'bw_hz': bw, 'points': len(on), 'loss_db': loss_db}
    if gains:
        gain = float(np.median(gains))
        out.update(gain_db=10 * math.log10(gain), mds_dbm=10 * math.log10(noise / gain))
        out['nf_db'] = out['mds_dbm'] + 174 - 10 * math.log10(bw)
    cross = crossing([(r['input_dbm'], r['power_dbfs']) for r in on], 10 * math.log10(2 * noise))
    if cross is not None:
        out['by_crossing'] = {'mds_dbm': cross - loss_db, 'nf_db': cross - loss_db + 174 - 10 * math.log10(bw)}
    return out


def noise_figure_y(on_dbfs, off_dbfs, enr_db, loss_db=0.0):
    """Noise figure by the Y-factor: NF = ENR - 10 log10(10^(Y/10) - 1), the ENR less the loss
    between the source and the receiver."""
    y = on_dbfs - off_dbfs
    if y <= 0:
        raise ValueError('the source ON reads no more than OFF')
    return {'y_db': y, 'nf_db': enr_db - loss_db - 10 * math.log10(10 ** (y / 10) - 1)}


def blocking(records, mds_dbm, loss_db=0.0, rise_db=3.0):
    """Blocking dynamic range from records of one blocker offset: the input at which the noise
    beside the channel has risen `rise_db` over the blocker-off records', or a line beside the
    channel stands `rise_db` over that noise, whichever comes first; less the MDS."""
    off = [r for r in records if r.get('input_dbm') is None]
    on = sorted((r for r in records if r.get('input_dbm') is not None), key=lambda r: r['input_dbm'])
    if not off or not on:
        raise ValueError('needs records with the blocker off and records with it on')
    noise = 10 * math.log10(float(np.mean([lin(r['noise_dbfs']) for r in off])))
    by_noise = crossing([(r['input_dbm'], r['noise_dbfs']) for r in on], noise + rise_db)
    by_line = crossing([(r['input_dbm'], r['line_dbfs']) for r in on], noise + rise_db + line_allowance(off))
    reached = [x for x in (by_noise, by_line) if x is not None]
    out = {'noise_dbfs': noise, 'by_noise_dbm': by_noise, 'by_line_dbm': by_line}
    if reached:
        out['pin_dbm'] = min(reached) - loss_db
        out['bdr_db'] = out['pin_dbm'] - mds_dbm
    return out


def line_allowance(off):
    """How far the strongest bin beside the channel stands over the noise with nothing there, dB
    (the largest of a few hundred noisy bins): a line counts from that much further up."""
    return max(0.0, float(np.mean([r['line_dbfs'] - r['noise_dbfs'] for r in off])))


def spectrum(frames, nfft):
    """The mean power spectrum of `frames` (an iterable of nfft complex samples), bins in FFT
    order, scaled like Detector's (a tone reads its power, noise its power in a bin's bandwidth)."""
    w = window(nfft)
    scale = 1.0 / float(w.sum(dtype=np.float64)) ** 2
    total, n = np.zeros(nfft), 0
    for z in frames:
        x = np.fft.fft(z * w)
        total += (x.real ** 2 + x.imag ** 2) * scale
        n += 1
    if not n:
        raise ValueError('no frame')
    return total / n, n


def find_lines(psd, rate, threshold_db=10.0, around=128):
    """The lines of a spectrum (FFT order): bins that stand `threshold_db` over the median of the
    `around` bins each side and are the highest of their own lobe. Returns the floor (the median
    of the whole, dBFS in a bin's noise bandwidth) and [{offset_hz, dbfs, over_db}], strongest
    first; the LO's own line is marked dc."""
    n = len(psd)
    p = np.fft.fftshift(psd)
    pad = np.concatenate([p[-around:], p, p[:around]])
    # the median over a sliding stretch, by a strided view (n x (2 around + 1) floats: nfft to ~2^17)
    view = np.lib.stride_tricks.sliding_window_view(pad, 2 * around + 1)
    local = np.median(view[:, ::4], axis=1)
    over = 10 * np.log10(p / local)
    lines = []
    k = 0
    while k < n:
        if over[k] >= threshold_db:
            end = k
            while end + 1 < n and over[end + 1] >= threshold_db - 6:
                end += 1
            top = k + int(np.argmax(p[k:end + 1]))
            f = (top - n // 2) * rate / n
            lines.append({'offset_hz': round(float(f), 1), 'dbfs': round(dbfs(float(p[top])), 2), 'over_db': round(float(over[top]), 2),
                          'dc': abs(top - n // 2) <= MAIN_LOBE})
            k = end + 1
        else:
            k += 1
    return dbfs(float(np.median(p))), sorted(lines, key=lambda x: -x['dbfs'])


# ----------------------------------------------------------------------------------------------
# The commands
# ----------------------------------------------------------------------------------------------

def load(path):
    return [json.loads(line) for line in Path(path).read_text().splitlines() if line.strip()]


def the_rate(args, state):
    if args.rate:
        return args.rate * 1e6
    if state and state['stream'].get('running'):
        return float(state['stream']['sample_rate'])
    raise SystemExit('rx_eval: no stream is running by the controller\'s account: start one, or say --rate MSPS')


def described(state):
    if not state:
        return {}
    rf = state.get('rf', {})
    return {'band': state['radio'].get('band'), 'lo_hz': rf.get('lo_hz'), 'agc': rf.get('agc'), 'lna': rf.get('lna'),
            'lpf': rf.get('lpf'), 'filter_mhz': rf.get('filter_mhz'), 'packing': state['stream'].get('packing')}


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split('\n\n')[0], formatter_class=argparse.RawDescriptionHelpFormatter,
                                epilog='\n\n'.join(__doc__.split('\n\n')[1:]))
    sub = p.add_subparsers(dest='command', required=True)

    def measurement(s):
        s.add_argument('--offset', type=float, default=1e6)
        s.add_argument('--bw', type=float, default=500.0)
        s.add_argument('--span', type=float, default=20e3)
        s.add_argument('--seconds', type=float, default=2.0)
        s.add_argument('--channel', type=int, default=0)
        s.add_argument('--blocker', type=float)
        s.add_argument('--rate', type=float, help='Msps, where the controller cannot be asked')
        s.add_argument('--name', default=SHM_NAME)

    s = sub.add_parser('power')
    measurement(s)
    s.add_argument('--test')
    level = s.add_mutually_exclusive_group()
    level.add_argument('--input-dbm', type=float)
    level.add_argument('--off', action='store_true')
    s.add_argument('--source', choices=('on', 'off'))
    s.add_argument('--out')
    s = sub.add_parser('watch')
    measurement(s)
    s.add_argument('--every', type=float, default=0.0)
    s.add_argument('--count', type=int)
    s = sub.add_parser('spurs')
    s.add_argument('--nfft', type=int, default=65536)
    s.add_argument('--seconds', type=float, default=2.0)
    s.add_argument('--threshold', type=float, default=10.0)
    s.add_argument('--channel', type=int, default=0)
    s.add_argument('--rate', type=float)
    s.add_argument('--name', default=SHM_NAME)
    s.add_argument('--out')
    s = sub.add_parser('nf')
    s.add_argument('file')
    s.add_argument('--loss', type=float, default=0.0)
    s = sub.add_parser('yfactor')
    s.add_argument('file')
    s.add_argument('--enr', type=float, required=True)
    s.add_argument('--loss', type=float, default=0.0)
    s = sub.add_parser('bdr')
    s.add_argument('file')
    s.add_argument('--mds', type=float, required=True)
    s.add_argument('--loss', type=float, default=0.0)
    args = p.parse_args(argv)

    if args.command == 'nf':
        records = [r for r in load(args.file) if r.get('test') == 'mds']
        print(json.dumps({k: (round(v, 2) if isinstance(v, float) else v) for k, v in noise_figure_mds(records, args.loss).items()}))
        return 0
    if args.command == 'yfactor':
        records = [r for r in load(args.file) if r.get('test') == 'y']
        level = {s: 10 * math.log10(np.mean([lin(r['noise_dbfs']) for r in records if r.get('source') == s] or [np.nan])) for s in ('on', 'off')}
        if any(math.isnan(v) for v in level.values()):
            raise SystemExit('rx_eval: needs records with --test y --source on and --source off')
        print(json.dumps({k: round(v, 2) for k, v in dict(noise_figure_y(level['on'], level['off'], args.enr, args.loss),
                                                           on_dbfs=level['on'], off_dbfs=level['off']).items()}))
        return 0
    if args.command == 'bdr':
        records = [r for r in load(args.file) if r.get('test') == 'bdr']
        for offset in sorted({r.get('blocker_hz') for r in records}, key=lambda x: (x is None, x)):
            part = [r for r in records if r.get('blocker_hz') == offset]
            out = blocking(part, args.mds, args.loss)
            print(json.dumps(dict({'blocker_hz': offset}, **{k: (round(v, 2) if isinstance(v, float) else v) for k, v in out.items()})))
        return 0

    import stream_shm
    shm = stream_shm.Shm(args.name)
    state = None if args.rate else radio_state()
    rate = the_rate(args, state)
    if args.command == 'power':
        r = dict(measure(shm, rate, args), when=time.strftime('%Y-%m-%dT%H:%M:%S%z'), test=args.test,
                 input_dbm=None if args.off or args.input_dbm is None else args.input_dbm, source=args.source,
                 blocker_hz=args.blocker, **described(state))
        line = json.dumps(r)
        print(line)
        if args.out:
            with open(args.out, 'a') as f:
                f.write(line + '\n')
        return 0
    if args.command == 'watch':
        first, n = None, 0
        while args.count is None or n < args.count:
            r = measure(shm, rate, args)
            first = first or r
            print(f'channel {r["power_dbfs"]:8.2f} dBFS ({r["power_dbfs"] - first["power_dbfs"]:+6.2f} dB)   noise beside {r["noise_dbfs"]:8.2f} '
                  f'({r["noise_dbfs"] - first["noise_dbfs"]:+6.2f})   strongest beside {r["line_dbfs"]:8.2f} at {r["line_offset_hz"]:+8.0f} Hz '
                  f'({r["line_dbfs"] - r["noise_dbfs"]:+5.1f} over)   {r["blocks"]} blocks of {r["bw_hz"]:.0f} Hz'
                  + (f', lost {r["lost_meanwhile"]}' if r['lost_meanwhile'] else ''), flush=True)
            n += 1
            if args.every:
                time.sleep(args.every)
        return 0
    # spurs
    _, _, channels = shm.layout()
    per = SLICE // channels
    nfft = max(per, args.nfft // per * per)
    psd, frames = spectrum(blocks(shm, nfft, args.channel, args.seconds, rate), nfft)
    floor, lines = find_lines(psd, rate, args.threshold)
    bin_bw = ENBW_BINS * rate / nfft
    out = dict({'when': time.strftime('%Y-%m-%dT%H:%M:%S%z'), 'rate': rate, 'nfft': nfft, 'frames': frames, 'bin_bw_hz': round(bin_bw, 1),
                'floor_dbfs_per_bin': round(floor, 2), 'floor_dbfs_per_hz': round(floor - 10 * math.log10(bin_bw), 2),
                'threshold_db': args.threshold, 'lines': lines, 'iq_correct': bool(shm.get('iq_active')),
                'flatten': bool(shm.get('flatten_active'))}, **described(state))
    print(f'{frames} frames of {nfft} at {rate / 1e6:g} Msps: floor {out["floor_dbfs_per_hz"]:.1f} dBFS/Hz '
          f'({floor:.1f} dBFS in {bin_bw:.0f} Hz); {len(lines)} line(s) {args.threshold:g} dB or more over it')
    lo = out.get('lo_hz')
    for line in lines[:40]:
        where = f'{(lo + line["offset_hz"]) / 1e6:11.4f} MHz' if lo else ''
        print(f'  {line["offset_hz"] / 1e6:+10.4f} MHz {where}  {line["dbfs"]:7.1f} dBFS  {line["over_db"]:5.1f} dB over' + ('  (the LO)' if line['dc'] else ''))
    if args.out:
        with open(args.out, 'a') as f:
            f.write(json.dumps(out) + '\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
