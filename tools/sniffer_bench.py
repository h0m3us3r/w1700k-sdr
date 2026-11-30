#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = ["numpy"]
# ///
"""Reproducible wardriving throughput benchmark for w1700k-sniffd.

Synthesizes a dense 160 Msps all-channel 2.4 GHz scene (beacons, probe requests/responses,
heavy 54 Mbps OFDM + HT A-MPDU data traffic, ACKs/CTS/RTS, and narrowband interference across
channels 1..13) and measures w1700k-sniffd wall time, real-time multiplier, frames decoded,
and samples converted in both `--frames mgmt` (wardriving) and `--frames all` modes.

    uv run --with numpy tools/sniffer_bench.py [--seconds 0.20] [--workers 2] [--bin PATH]
"""
import argparse
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tests'))
import wifi_ref as w  # noqa: E402

LO = 2442e6


def make_probe_req(ssid, src='02:11:22:33:44:55', seq=0):
    body = bytes([0, len(ssid)]) + ssid.encode() + bytes([1, 4, 0x82, 0x84, 0x8b, 0x96])
    hdr = bytes([0x40, 0x00, 0x00, 0x00]) + b'\xff' * 6 + w.mac(src) + b'\xff' * 6 + bytes([(seq & 0xf) << 4, (seq >> 4) & 0xff])
    return w.fcs(hdr + body)


def make_cts(dst='02:00:00:00:00:01'):
    return w.fcs(bytes([0xc4, 0x00, 0x34, 0x01]) + w.mac(dst))


def build_wardrive_scene(seconds, seed=42):
    """Dense multi-channel 2.4 GHz urban wardriving workload at 160 Msps."""
    rng = np.random.default_rng(seed)
    scene = w.Scene(seconds, fs=160e6, lo_hz=LO, noise_rms=20.0, seed=seed)
    expected_mgmt = 0
    expected_all = 0
    payload_big = bytes(rng.integers(0, 256, 1200, dtype=np.uint8))
    payload_med = bytes(rng.integers(0, 256, 300, dtype=np.uint8))

    # Populate realistic mix across ch 1, 3, 6, 9, 11, 13 simultaneously:
    # - 1 Mbps DSSS beacons (the dominant 2.4 GHz wardriving frame)
    # - 6/12/24 Mbps OFDM beacons & probe requests
    # - Heavy 54 Mbps OFDM data + 14-byte ACKs + 14-byte CTS
    # - HT MCS 4/7 A-MPDU bursts (high-traffic background that mgmt mode must skip fast)
    t = 0.0020
    seq = 0
    while t < seconds - 0.0040:
        slot = seq % 8
        if slot == 0:
            ch = (1, 6, 11)[(seq // 8) % 3]
            b = w.beacon(f'AP_DSSS_{ch}_{seq}', bssid=f'02:aa:bb:cc:{ch:02x}:{seq & 0xff:02x}', channel=ch, seq=seq)
            scene.add(np.repeat(w.dsss_ppdu(b, 1), 4), 44e6, ch, t, snr_db=22, cfo_hz=15e3)
            expected_mgmt += 1
            expected_all += 1
        elif slot == 1:
            ch = (1, 6, 11, 13)[seq % 4]
            pr = make_probe_req(f'ClientNet_{seq % 5}', src=f'02:de:ad:be:ef:{seq & 0xff:02x}', seq=seq)
            scene.add(w.ofdm_ppdu(pr, 6), 20e6, ch, t, snr_db=24, cfo_hz=-20e3)
            expected_mgmt += 1
            expected_all += 1
        elif slot in (2, 4, 6):
            ch = (1, 6, 11)[slot // 2 % 3]
            d = w.data_frame(payload_big, seq=seq)
            wave = w.ofdm_ppdu(d, 54)
            scene.add(wave, 20e6, ch, t, snr_db=28, cfo_hz=12e3)
            ack = w.ack()
            scene.add(w.ofdm_ppdu(ack, 24), 20e6, ch, t + len(wave) / 20e6 + 10e-6, snr_db=26, cfo_hz=-8e3)
            expected_all += 2
        elif slot == 3:
            ch = (3, 9)[(seq // 8) % 2]
            mpdus = [w.qos_data_frame(payload_med, seq=seq + i) for i in range(4)]
            wave = w.ht_ppdu(w.ampdu(mpdus), 4, aggregation=True)
            scene.add(wave, 20e6, ch, t, snr_db=28, cfo_hz=5e3)
            expected_all += 4
        elif slot == 5:
            ch = (1, 6, 11)[(seq // 8) % 3]
            cts = make_cts()
            scene.add(w.ofdm_ppdu(cts, 12), 20e6, ch, t, snr_db=25, cfo_hz=3e3)
            b = w.beacon(f'AP_OFDM_{ch}_{seq}', bssid=f'02:11:22:33:{ch:02x}:{seq & 0xff:02x}', channel=ch, seq=seq)
            scene.add(w.ofdm_ppdu(b, 6), 20e6, (11 if ch == 1 else 1), t + 40e-6, snr_db=23, cfo_hz=-15e3)
            expected_mgmt += 1
            expected_all += 2
        else:
            ch = (6, 11)[(seq // 8) % 2]
            b = w.beacon(f'AP_CCK_{ch}_{seq}', bssid=f'02:44:55:66:{ch:02x}:{seq & 0xff:02x}', channel=ch, seq=seq)
            scene.add(np.repeat(w.dsss_ppdu(b, 11, short=True), 4), 44e6, ch, t, snr_db=22, cfo_hz=-25e3)
            expected_mgmt += 1
            expected_all += 1
        t += 0.0011
        seq += 1

    # Add narrowband Bluetooth-like hops that must be rejected cleanly by detect.c
    n, fs = scene.n, scene.fs
    level = 20.0 * np.sqrt(20e6 / fs) * 10 ** (22 / 20)
    for hop in range(int(seconds * 500)):
        first = int((0.0012 + hop * 0.0019) * fs)
        m = int(0.0003 * fs)
        if first + m >= n:
            break
        f = (2403e6 + int(rng.integers(0, 76)) * 1e6) - LO
        scene.x[first:first + m] += level * np.exp(2j * np.pi * f * np.arange(m) / fs)

    return scene, expected_mgmt, expected_all


def run_once(binary, iq_path, mode, workers, repeats):
    times = []
    stats = None
    with tempfile.TemporaryDirectory() as tmp:
        out_cap = Path(tmp) / 'out.cap'
        cmd = [str(binary), '--replay', str(iq_path), '--write', str(out_cap),
               '--frames', mode, '--header', 'ppi', '--workers', str(workers)]
        for _ in range(repeats):
            t0 = time.perf_counter()
            res = subprocess.run(cmd, capture_output=True, text=True, check=True)
            dt = time.perf_counter() - t0
            times.append(dt)
            stats = json.loads(res.stdout.splitlines()[-1])
    return min(times), sum(times) / len(times), stats


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--seconds', type=float, default=0.12, help='scene duration in seconds (default 0.12)')
    ap.add_argument('--workers', type=int, default=2, help='worker threads (default 2)')
    ap.add_argument('--repeats', type=int, default=3, help='timed runs per mode (default 3)')
    ap.add_argument('--bin', type=Path, default=ROOT / 'services/sniffer/build/host/w1700k-sniffd')
    args = ap.parse_args()

    if not args.bin.exists():
        raise SystemExit(f'{args.bin} not found; build with: uv run services/sniffer/build.py host')

    with tempfile.TemporaryDirectory() as tmp:
        iq_path = Path(tmp) / 'wardrive.iq'
        scene, exp_mgmt, exp_all = build_wardrive_scene(args.seconds)
        scene.write(iq_path, dc=30 - 12j)
        mb = iq_path.stat().st_size / (1024 * 1024)
        print(f'Scene: {args.seconds:.3f} s @ 160 Msps ({mb:.1f} MiB), expected mgmt={exp_mgmt}, all={exp_all}')
        for mode, exp in (('mgmt', exp_mgmt), ('all', exp_all)):
            best, avg, st = run_once(args.bin, iq_path, mode, args.workers, args.repeats)
            rt_x = args.seconds / best
            print(f'  mode={mode:<4}  best={best*1000:6.1f} ms  avg={avg*1000:6.1f} ms  '
                  f'speed={rt_x:5.2f}x RT  frames={st["frames"]}/{exp}  '
                  f'unwanted={st["unwanted"]}  converted={st["converted"]/1e6:5.2f}M  bad_fcs={st["bad_fcs"]}')


if __name__ == '__main__':
    main()
