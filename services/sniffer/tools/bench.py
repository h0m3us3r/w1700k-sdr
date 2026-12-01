#!/usr/bin/env -S uv run --script
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = [
#     "numpy>=1.26",
# ]
# ///
"""What the sniffer costs: recordings of a band of known business, replayed.

    uv run sniffer/tools/bench.py                 # make the scenes, replay each here, print a table
    uv run sniffer/tools/bench.py --keep DIR      # ... and keep the recordings in DIR

A row: the scene, how much of the air its frames fill (all channels added up, so three busy
channels are near 300 %), and for each way of running the program the frames it delivered of
those it was asked for, the share of the recording's samples it down-converted, and the
processor time of all its threads per second of air ("cores"): under 1 per core the unit can
spare is what a live band of that business needs. The idle row is the detector alone.

    mgmt      --frames mgmt, the program's default: management frames, the rest passed over
    behind    the same with every burst taken to be behind (--shed-ms): repeats passed over too
    all       --frames all: every frame

The converted share is a count of samples and the same on any processor; the cores are this
machine's. For the unit's, copy a kept recording there and replay it; the program prints the
same figures:

    scp DIR/city.iq root@192.168.1.1:/tmp/
    ssh root@192.168.1.1 'w1700k-sniffd --replay /tmp/city.iq --workers 2 --write /dev/null'

(A recording is 640 MB a second at 160 Msps; the scenes here are a tenth of a second.)
"""
import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tests'))
import wifi_ref as w                           # noqa: E402

SECONDS = 0.1


def fill(scene, channel, make, snr_db, gap_s, rng, start=0.002):
    """Frames one after the other on a channel, `gap_s` apart, to the scene's end: how many, and
    how many of them were management frames."""
    at, count, management, end = start, 0, 0, scene.n / scene.fs
    while True:
        wave, fs_wave, is_management = make(count)
        if at + len(wave) / fs_wave + 0.001 > end:
            return count, management
        scene.add(wave, fs_wave, channel, at, snr_db=snr_db, cfo_hz=float(rng.integers(-40, 41)) * 1e3)
        at += len(wave) / fs_wave + gap_s
        count += 1
        management += is_management


def network(n, channel):
    """Network n's beacon as access points send them: 260 octets, most of it what the survey is
    after (the network's name, its rates, its security, what it can do)."""
    plain = w.beacon(f'network {n:03d}', bssid=f'02:00:00:{channel:02x}:{n >> 8:02x}:{n & 255:02x}', channel=channel)[:-4]
    return w.fcs(plain + bytes([221, 256 - len(plain)]) + bytes(256 - len(plain)))


def scenes(rng):
    payload = bytes(rng.integers(0, 256, 1400, dtype=np.uint8))
    beacon = w.beacon('a network', channel=1)

    def ofdm(rate):
        return lambda n: (w.ofdm_ppdu(w.data_frame(payload, seq=n), rate), 20e6, 0)

    def ht(mcs):
        return lambda n: (w.ht_ppdu(w.data_frame(payload, seq=n), mcs), 20e6, 0)

    def dsss(rate):
        return lambda n: (np.repeat(w.dsss_ppdu(w.data_frame(payload[:300], seq=n), rate), 4), 44e6, 0)

    def beacons(channel, networks, rate):
        """The networks of a channel taking turns, at 1 Mbit/s (DSSS) or 6 (OFDM)."""
        if rate == 1:
            return lambda n: (np.repeat(w.dsss_ppdu(network(n % networks, channel), 1), 4), 44e6, 1)
        return lambda n: (w.ofdm_ppdu(network(n % networks, channel), rate), 20e6, 1)

    def among(every, one, others):
        """`one` every so many frames, `others` in turn between."""
        return lambda n: one(n // every) if n % every == 0 else others[n % len(others)](n)

    yield 'idle', []
    yield 'beacons', [(1, lambda n: (np.repeat(w.dsss_ppdu(beacon, 1), 4), 44e6, 1), 25, 0.02),
                      (6, lambda n: (w.ofdm_ppdu(beacon, 6), 20e6, 1), 25, 0.02),
                      (11, lambda n: (w.ofdm_ppdu(beacon, 6), 20e6, 1), 25, 0.02)]
    # A neighbourhood with nothing going on but its access points: some twenty to a channel at
    # 1 Mbit/s (each ten times a second: two here, a hundred times), and newer ones at 6.
    yield 'survey', [(1, beacons(1, 2, 1), 18, 2.7e-3), (6, beacons(6, 2, 1), 18, 2.7e-3),
                     (11, beacons(11, 2, 6), 22, 1.0e-3)]
    yield 'busy-6', [(6, ofdm(6), 20, 100e-6)]
    yield 'busy-54', [(6, ofdm(54), 30, 100e-6)]
    yield 'busy-mcs7', [(6, ht(7), 32, 100e-6)]
    yield 'busy-dsss11', [(6, dsss(11), 20, 100e-6)]
    yield 'three-busy', [(1, ofdm(24), 25, 100e-6), (6, ht(7), 32, 100e-6), (11, dsss(11), 20, 100e-6)]
    # The same access points with three channels of traffic around their beacons.
    yield 'city', [(1, among(7, beacons(1, 2, 1), [ofdm(54), ofdm(24)]), 25, 100e-6),
                   (6, among(7, beacons(6, 2, 1), [ht(7)]), 30, 100e-6),
                   (11, among(5, beacons(11, 2, 6), [dsss(11), ofdm(54)]), 22, 100e-6)]


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--keep', type=Path, help='keep the recordings in this directory')
    parser.add_argument('--workers', default='2')
    parser.add_argument('--seconds', type=float, default=SECONDS, help='of air per scene (default: %(default)s)')
    parser.add_argument('--only', nargs='*', help='only these scenes')
    parser.add_argument('--program', type=Path, default=ROOT / 'services/sniffer/build/host/w1700k-sniffd')
    args = parser.parse_args(argv)
    if not args.program.is_file():
        sys.exit(f'{args.program} is not built: uv run services/sniffer/build.py host')
    rng = np.random.default_rng(1)
    directory = args.keep or Path(tempfile.mkdtemp(prefix='w1700k-bench-'))
    directory.mkdir(parents=True, exist_ok=True)
    ways = (('mgmt', ['--frames', 'mgmt']), ('behind', ['--frames', 'mgmt', '--shed-ms', '0.001']),
            ('all', ['--frames', 'all']))
    print(f'{"":<12} {"":>8} ' + ' '.join(f'{way:^26}' for way, _ in ways))
    print(f'{"scene":<12} {"airtime":>8} ' + ' '.join(f'{"frames":>11} {"converted":>9} {"cores":>5}' for _ in ways))
    for name, plan in scenes(rng):
        if args.only and name not in args.only:
            continue
        scene = w.Scene(args.seconds, noise_rms=20.0, seed=3)
        counts = [fill(scene, channel, make, snr, gap, rng) for channel, make, snr, gap in plan]
        sent = {'all': sum(c[0] for c in counts), 'mgmt': sum(c[1] for c in counts), 'behind': sum(c[1] for c in counts)}
        busy = sum(p['samples'] for p in scene.placed) / scene.n
        path = directory / f'{name}.iq'
        scene.write(path, dc=20 + 10j)
        row = f'{name:<12} {busy:>8.0%} '
        for way, options in ways:
            out = subprocess.run([str(args.program), '--replay', str(path), '--write', str(directory / 'out.pcapng'),
                                  '--workers', args.workers, *options], capture_output=True, text=True, check=True)
            stats = json.loads(out.stdout.splitlines()[-1])
            row += (f'{stats["frames"]:>5}/{sent[way]:<5} {stats["converted"] / (stats["slices"] * 2048):>9.0%} '
                    f'{stats["cpu_s"] / stats["seconds"]:>5.2f} ')
        print(row, flush=True)
        if not args.keep:
            path.unlink()
    return 0


if __name__ == '__main__':
    sys.exit(main())
