# SPDX-License-Identifier: MIT
"""Comprehensive test suite for the DJI OcuSync DroneID wideband passive tracker (droneid/).

Uses an independent pure-Python/NumPy OcuSync DroneID waveform synthesizer implementing:
  - 91-byte DUML FlightRegInfo packing + CRC-16/KERMIT (reflected 0x1021, init 0x3692)
  - 3GPP TS 36.212 LTE Turbo code (K=1408, f1=43, f2=88, 8-state RSC, sub-block interleaver, E=7200)
  - 3GPP TS 36.211 Gold sequence scrambling (c_init = 0x12345678, Nc = 1600)
  - 1024-pt OFDM @ 15.36 Msps, 600 data subcarriers + zeroed DC, ZC roots 600 (sym 4) & 147 (sym 6)
  - Both 9-symbol (9,880 samples, OcuSync 2/3) and 8-symbol (8,776 samples, legacy / Mini 3 Pro) frames
  - Anti-aliased upsampling to 160/80/40/25/15.36 Msps on both 2.4 GHz and 5.8 GHz bands.
"""
from __future__ import annotations

import http.client
import json
import math
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

try:
    import numpy as np
except ImportError:
    np = None

ROOT = Path(__file__).resolve().parents[1]
DID_BIN = ROOT / 'services/droneid/build/host/w1700k-droneidd'
DID_SRC = ROOT / 'services/droneid/src'
DID_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-droneid'
ESB_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-esb'
ELRS_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-elrs'
SNIFFER_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-sniffer'

COORD_SCALE = math.pi / 180.0 * 1e7  # 174532.92519943295
BASEBAND_FS = 15_360_000.0

COL_PERM = [
    0, 16, 8, 24, 4, 20, 12, 28, 2, 18, 10, 26, 6, 22, 14, 30,
    1, 17, 9, 25, 5, 21, 13, 29, 3, 19, 11, 27, 7, 23, 15, 31,
]


# ---- Independent Pure-Python / NumPy DJI OcuSync DroneID Reference Synthesizer ---------------

def crc16_dji(data: bytes) -> int:
    crc = 0x3692
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc >> 1) ^ 0x8408) if (crc & 1) else (crc >> 1)
    return crc & 0xFFFF


def pack_duml_91(
    serial='1581F5FJD2345678',
    lat=37.774929,
    lon=-122.419416,
    alt_m=120,
    height_m=45.5,
    v_north=4.20,
    v_east=-1.50,
    v_up=0.75,
    yaw_deg=135.25,
    gps_time_ms=1764200000000,
    app_lat=37.774100,
    app_lon=-122.418900,
    home_lat=37.774050,
    home_lon=-122.418850,
    product_type=68,
    seq_num=42,
    state_info=0x07FD,
    uuid=b'DJI-TEST-UUID-01',
    version=2,
) -> bytes:
    ser_b = serial.encode('ascii')[:16].ljust(16, b'\x00')
    uuid_b = uuid[:20].ljust(20, b'\x00')
    body = struct.pack(
        '<BBBHH16siihhhhhhQiiiiBB20s',
        91, 0x00, version, seq_num, state_info,
        ser_b,
        int(round(lon * COORD_SCALE)),
        int(round(lat * COORD_SCALE)),
        int(round(alt_m)),
        int(round(height_m * 10.0)),
        int(round(v_north * 100.0)),
        int(round(v_east * 100.0)),
        int(round(v_up * 100.0)),
        int(round(yaw_deg * 100.0)),
        int(gps_time_ms),
        int(round(app_lat * COORD_SCALE)),
        int(round(app_lon * COORD_SCALE)),
        int(round(home_lon * COORD_SCALE)),
        int(round(home_lat * COORD_SCALE)),
        product_type,
        len(uuid[:20]),
        uuid_b,
    )
    assert len(body) == 89
    return body + struct.pack('<H', crc16_dji(body))


def _rsc_step(state, bit):
    s0, s1, s2 = state & 1, (state >> 1) & 1, (state >> 2) & 1
    fb = (bit ^ s1 ^ s2) & 1
    par = (fb ^ s0 ^ s2) & 1
    nxt = ((s1 << 2) | (s0 << 1) | fb) & 7
    return nxt, par


def crc24a_lte(data: bytes) -> int:
    crc = 0
    for b in data:
        crc ^= b << 16
        for _ in range(8):
            crc = ((crc << 1) ^ 0x864CFB) & 0xFFFFFF if (crc & 0x800000) else (crc << 1) & 0xFFFFFF
    return crc


def lte_turbo_encode_ref(payload_91: bytes) -> np.ndarray:
    """3GPP TS 36.212 K=1408 (f1=43, f2=88) Turbo encoder + RV=0 (k0=90) rate matching -> 7200 bits."""
    tb = payload_91.ljust(173, b'\x00')[:173]
    c24 = crc24a_lte(tb)
    info = tb + bytes([(c24 >> 16) & 0xFF, (c24 >> 8) & 0xFF, c24 & 0xFF])
    assert crc24a_lte(info) == 0
    u = [(info[i >> 3] >> (7 - (i & 7))) & 1 for i in range(1408)]
    d0 = [0] * 1412
    d1 = [0] * 1412
    d2 = [0] * 1412
    s1 = s2 = 0
    for i in range(1408):
        d0[i] = u[i]
        s1, d1[i] = _rsc_step(s1, u[i])
        pi = (43 * i + 88 * i * i) % 1408
        s2, d2[i] = _rsc_step(s2, u[pi])
    x1, z1, x2, z2 = [], [], [], []
    for _ in range(3):
        fb1 = ((s1 >> 1) ^ (s1 >> 2)) & 1
        s1, p1 = _rsc_step(s1, fb1)
        x1.append(fb1); z1.append(p1)
        fb2 = ((s2 >> 1) ^ (s2 >> 2)) & 1
        s2, p2 = _rsc_step(s2, fb2)
        x2.append(fb2); z2.append(p2)
    d0[1408:1412] = [x1[0], z1[1], x2[0], z2[1]]
    d1[1408:1412] = [z1[0], x1[2], z2[0], x2[2]]
    d2[1408:1412] = [x1[1], z1[2], x2[1], z2[2]]

    def subblock(d, shift1):
        R, C, ND = 45, 32, 28
        KPI = R * C
        out = []
        for k in range(KPI):
            col, row = divmod(k, R)
            if not shift1:
                idx = row * C + COL_PERM[col]
            else:
                idx = (COL_PERM[col] + C * row + 1) % KPI
            out.append(None if idx < ND else d[idx - ND])
        return out

    v0 = subblock(d0, False)
    v1 = subblock(d1, False)
    v2 = subblock(d2, True)
    circ = list(v0)
    for k in range(len(v1)):
        circ.append(v1[k])
        circ.append(v2[k])
    out = []
    # 3GPP TS 36.212 §5.1.4.1.2 RV=0: k0 = 2 * R_subblock = 90 (places wrapped v0 at offset 4148)
    pos = 2 * 45
    while len(out) < 7200:
        if circ[pos] is not None:
            out.append(circ[pos])
        pos = (pos + 1) % len(circ)
    return np.asarray(out, dtype=np.uint8)


def gold_seq_ref(c_init=0x12345678, length=7200) -> np.ndarray:
    Nc = 1600
    x1 = [0] * (Nc + length + 31)
    x2 = [0] * (Nc + length + 31)
    x1[0] = 1
    for i in range(31):
        x2[i] = (c_init >> i) & 1
    for n in range(Nc + length):
        x1[n + 31] = x1[n + 3] ^ x1[n]
        x2[n + 31] = x2[n + 3] ^ x2[n + 2] ^ x2[n + 1] ^ x2[n]
    return np.asarray([x1[n + Nc] ^ x2[n + Nc] for n in range(length)], dtype=np.uint8)


def zc_seq_ref(root: int) -> np.ndarray:
    n = np.arange(601, dtype=np.float64)
    z = np.exp(-1j * np.pi * root * n * (n + 1.0) / 601.0).astype(np.complex64)
    z[300] = 0.0
    return z


def ofdm_mod_symbol(sc_600: np.ndarray, cp_len: int) -> np.ndarray:
    grid = np.zeros(1024, dtype=np.complex64)
    grid[1024 - 300:] = sc_600[:300]
    grid[1:301] = sc_600[300:]
    t = np.fft.ifft(grid) * (1024.0 / np.sqrt(600.0))
    return np.concatenate([t[-cp_len:], t]).astype(np.complex64)


def synth_droneid_baseband(raw91: bytes, n_symbols=9, phase_deg=0.0, cfo_hz=0.0, seed=1) -> np.ndarray:
    """Synthesize a complete 15.36 Msps DroneID OFDM burst (9,880 or 8,776 samples)."""
    coded = lte_turbo_encode_ref(raw91)
    scr = coded ^ gold_seq_ref(0x12345678, 7200)
    # QPSK Gray mapping: 0 -> +1, 1 -> -1 on I and Q
    b0 = np.where(scr[0::2] == 0, 1.0, -1.0)
    b1 = np.where(scr[1::2] == 0, 1.0, -1.0)
    qpsk = ((b0 + 1j * b1) / np.sqrt(2.0)).astype(np.complex64).reshape(6, 600)

    zc600 = zc_seq_ref(600)
    zc147 = zc_seq_ref(147)
    zc600_600 = np.concatenate([zc600[:300], zc600[301:]])
    zc147_600 = np.concatenate([zc147[:300], zc147[301:]])

    syms = []
    if n_symbols == 9:
        rng = np.random.default_rng(seed)
        s0 = ((rng.choice([-1.0, 1.0], 600) + 1j * rng.choice([-1.0, 1.0], 600)) / np.sqrt(2.0)).astype(np.complex64)
        syms.append(ofdm_mod_symbol(s0, 80))
    syms.append(ofdm_mod_symbol(qpsk[0], 72))
    syms.append(ofdm_mod_symbol(qpsk[1], 72))
    syms.append(ofdm_mod_symbol(zc600_600, 72))
    syms.append(ofdm_mod_symbol(qpsk[2], 72))
    syms.append(ofdm_mod_symbol(zc147_600, 72))
    syms.append(ofdm_mod_symbol(qpsk[3], 72))
    syms.append(ofdm_mod_symbol(qpsk[4], 72))
    syms.append(ofdm_mod_symbol(qpsk[5], 80))
    burst = np.concatenate(syms)
    assert len(burst) == (9880 if n_symbols == 9 else 8776)

    # Apply carrier phase + CFO
    idx = np.arange(len(burst), dtype=np.float64)
    rot = np.exp(1j * (math.radians(phase_deg) + 2.0 * np.pi * cfo_hz / BASEBAND_FS * idx)).astype(np.complex64)
    return (burst * rot).astype(np.complex64)


def upsample_to_fs(iq_1536: np.ndarray, fs: float) -> np.ndarray:
    """Exact spectral zero-padding upsampler from 15.36 Msps -> fs."""
    if abs(fs - BASEBAND_FS) < 1.0:
        return iq_1536.copy()
    n_in = len(iq_1536)
    n_out = int(round(n_in * fs / BASEBAND_FS))
    X = np.fft.fft(iq_1536)
    Y = np.zeros(n_out, dtype=np.complex128)
    half = n_in // 2
    Y[:half] = X[:half]
    Y[n_out - (n_in - half):] = X[half:]
    return (np.fft.ifft(Y) * (n_out / n_in)).astype(np.complex64)


def mix_burst(scene: np.ndarray, burst_fs: np.ndarray, t_s: float, fs: float, freq_hz: float, lo_hz: float, amp: float):
    start = int(round(t_s * fs))
    end = start + len(burst_fs)
    assert 0 <= start and end <= len(scene), f'[{start},{end}] outside {len(scene)}'
    f_off = freq_hz - lo_hz
    idx = np.arange(len(burst_fs), dtype=np.float64) + start
    carr = np.exp(1j * 2.0 * np.pi * (f_off / fs) * idx).astype(np.complex64)
    scene[start:end] += (amp * burst_fs * carr).astype(np.complex64)


def pack_raw14(scene: np.ndarray) -> bytes:
    n_slices = len(scene) // 2048
    s = scene[:n_slices * 2048]
    vi = np.clip(np.rint(s.real * 8191.0), -8192, 8191).astype(np.int32)
    vq = np.clip(np.rint(s.imag * 8191.0), -8192, 8191).astype(np.int32)
    words = ((vi & 0x3FFF).astype(np.uint32) << 16) | (vq & 0x3FFF).astype(np.uint32)
    return words.astype('<u4').tobytes()


def pack_ci16(scene: np.ndarray) -> bytes:
    n_slices = len(scene) // 2048
    s = scene[:n_slices * 2048]
    out = np.empty(len(s) * 2, dtype='<i2')
    out[0::2] = np.clip(np.rint(s.real * 8191.0), -8192, 8191).astype(np.int16)
    out[1::2] = np.clip(np.rint(s.imag * 8191.0), -8192, 8191).astype(np.int16)
    return out.tobytes()


def pack_cf32(scene: np.ndarray) -> bytes:
    n_slices = len(scene) // 2048
    return scene[:n_slices * 2048].astype('<c8').tobytes()


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def run_did(*args, timeout=60):
    return subprocess.run([str(DID_BIN), *args], capture_output=True, text=True, timeout=timeout)


# ---- 1. C Unit Tests (DUML, CRC-16, LTE Turbo Fast + Max-Log-MAP, OFDM) under ASan+UBSan -----

class TurboDumlOfdmUnitTest(unittest.TestCase):
    def test_duml_turbo_and_ofdm_under_asan(self):
        cc = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
        if not cc:
            self.skipTest('no C compiler found')
        harness = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "droneid.h"

int main(void)
{
    /* 1. Build a 91-byte DUML packet and verify CRC-16/KERMIT (init 0x3692) & field parsing. */
    uint8_t raw[DID_PAYLOAD_BYTES];
    memset(raw, 0, sizeof(raw));
    raw[0] = 91; raw[1] = 0; raw[2] = 2;
    raw[3] = 0x2A; raw[4] = 0x00; /* seq = 42 */
    raw[5] = 0xFD; raw[6] = 0x07; /* state_info */
    memcpy(raw + 7, "1581F5FJD1234567", 16);
    int32_t lon = (int32_t)llround(-122.419416 * 174532.92519943295);
    int32_t lat = (int32_t)llround(37.774929 * 174532.92519943295);
    memcpy(raw + 23, &lon, 4);
    memcpy(raw + 27, &lat, 4);
    int16_t alt = 120, hgt = 455;
    memcpy(raw + 31, &alt, 2);
    memcpy(raw + 33, &hgt, 2);
    raw[67] = 68; /* DJI Mavic 3 */
    raw[68] = 4;
    memcpy(raw + 69, "UUID", 4);
    uint16_t crc = did_crc16(raw, 89);
    raw[89] = (uint8_t)(crc & 0xffu);
    raw[90] = (uint8_t)(crc >> 8);

    struct did_packet pkt;
    assert(did_duml_parse(raw, sizeof(raw), &pkt) == 0);
    assert(pkt.seq_num == 42 && pkt.product_type == 68);
    assert(strcmp(pkt.serial, "1581F5FJD1234567") == 0);
    assert(fabs(pkt.lat_deg - 37.774929) < 1e-4);
    assert(fabs(pkt.lon_deg - (-122.419416)) < 1e-4);
    assert(fabs(pkt.height_m - 45.5) < 0.05);

    /* Corrupt 1 bit -> CRC must fail. */
    raw[10] ^= 1;
    assert(did_duml_parse(raw, sizeof(raw), &pkt) != 0);
    raw[10] ^= 1;

    /* 2. LTE Turbo encode -> fast hard-decision decode (used_turbo == 0). */
    uint8_t info[176];
    memset(info, 0, sizeof(info));
    memcpy(info, raw, DID_PAYLOAD_BYTES);
    uint8_t coded[DID_CODED_BITS];
    did_turbo_encode(info, coded);

    float llr[DID_CODED_BITS];
    for (int i = 0; i < DID_CODED_BITS; i++)
        llr[i] = coded[i] ? -4.0f : 4.0f;

    uint8_t dec[DID_PAYLOAD_BYTES];
    int used_turbo = -1, iters = -1;
    assert(did_turbo_decode(llr, 8, dec, &used_turbo, &iters) == 1);
    assert(used_turbo == 0 && iters == 0);
    assert(memcmp(dec, raw, DID_PAYLOAD_BYTES) == 0);

    /* 3. Flip 90 systematic-region LLRs strongly so hard decision FAILS -> Max-Log-MAP Turbo MUST recover! */
    for (int i = 0; i < 90; i++) {
        int idx = i * 13;
        llr[idx] = -llr[idx] * 0.6f; /* inverted systematic LLRs (parity still intact!) */
        /* Also corrupt its second wrapped repetition in the circular buffer (offset ~4236) */
        if (idx + 4236 < DID_CODED_BITS)
            llr[idx + 4236] = -llr[idx + 4236] * 0.6f;
    }
    assert(did_turbo_decode(llr, 0, dec, &used_turbo, &iters) == 0); /* hard-decision alone MUST fail */
    assert(did_turbo_decode(llr, 8, dec, &used_turbo, &iters) == 1); /* Max-Log-MAP Turbo recovers! */
    assert(used_turbo == 1 && iters >= 1 && iters <= 8);
    assert(memcmp(dec, raw, DID_PAYLOAD_BYTES) == 0);

    /* 4. Tracker JSON boundedness, deduplication, and out-of-order monotonic state check. */
    struct did_tracker *trk = did_track_new(60000.0);
    struct did_rx_meta meta = { .t_ns = 2000000000ull, .center_hz = 2442e6, .n_symbols = 9, .used_turbo = 1, .turbo_iters = iters };
    did_track_add(trk, &pkt, &meta);
    struct did_packet older_pkt = pkt;
    older_pkt.seq_num = 1;
    struct did_rx_meta older_meta = meta;
    older_meta.t_ns = 1500000000ull;
    did_track_add(trk, &older_pkt, &older_meta);
    assert(did_track_count(trk) == 1);
    char jbuf[4096];
    did_track_json(trk, jbuf, sizeof(jbuf), 0);
    assert(strstr(jbuf, "1581F5FJD1234567") != NULL);
    assert(strstr(jbuf, "DJI Mavic 3") != NULL);
    assert(strstr(jbuf, "\"hits\":2") != NULL);
    assert(strstr(jbuf, "\"first_ns\":1500000000") != NULL);
    assert(strstr(jbuf, "\"last_ns\":2000000000") != NULL);
    assert(strstr(jbuf, "\"seq\":42") != NULL);
    did_track_free(trk);

    puts("OK");
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'unit.c'
            exe = Path(tmp) / 'unit'
            src.write_text(harness)
            base_cmd = [
                cc, '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                f'-I{DID_SRC}', f'-I{ROOT / "services/common/src"}',
                str(src), str(DID_SRC / 'did_duml.c'), str(DID_SRC / 'did_turbo.c'),
                str(DID_SRC / 'did_ofdm.c'),
                '-lm', '-pthread', '-o', str(exe),
            ]
            res = subprocess.run([*base_cmd, '-fsanitize=address,undefined', '-fno-sanitize-recover=all'],
                                 capture_output=True, text=True)
            if res.returncode != 0:
                res = subprocess.run(base_cmd, capture_output=True, text=True)
                self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn('OK', run.stdout)


# ---- 2. Wideband Replay Tests (2.4 GHz, 5.8 GHz, 8/9-sym, Turbo, C2-Only, Multi-Rate) -------

@unittest.skipIf(np is None, 'needs numpy')
@unittest.skipUnless(DID_BIN.is_file(), f'build {DID_BIN} first (uv run services/droneid/build.py host)')
class WidebandReplayTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-did-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def make_scene(self, dur_s=0.012, fs=160e6, noise_amp=0.005, seed=42):
        rng = np.random.default_rng(seed)
        n = ((int(round(dur_s * fs)) + 2047) // 2048) * 2048
        noise = (rng.standard_normal(n) + 1j * rng.standard_normal(n)).astype(np.complex64)
        return (noise_amp / np.sqrt(2.0)) * noise

    def test_two_drones_9sym_and_8sym_at_160msps_2g4(self):
        """160 Msps 2.4 GHz capture with Mavic 3 (9-sym) at 2417.5 MHz (+42 kHz CFO, 37 deg phase)
        AND Mini 3 Pro (8-sym) at 2468.0 MHz (-68 kHz CFO, 215 deg phase)."""
        fs, lo = 160e6, 2442e6
        scene = self.make_scene(dur_s=0.010, fs=fs, noise_amp=0.004)

        p1 = pack_duml_91(serial='1581F5FJDMAVIC03', lat=37.7749, lon=-122.4194,
                          alt_m=150, height_m=62.5, v_north=5.5, v_east=-2.1, v_up=0.4, yaw_deg=92.5,
                          app_lat=37.7741, app_lon=-122.4189, home_lat=37.7740, home_lon=-122.4188,
                          product_type=68, seq_num=101)
        p2 = pack_duml_91(serial='1581F45QCMINI3PR', lat=37.7812, lon=-122.4055,
                          alt_m=85, height_m=31.0, v_north=-1.2, v_east=3.4, v_up=-0.5, yaw_deg=-45.0,
                          app_lat=37.7805, app_lon=-122.4060, home_lat=37.7804, home_lon=-122.4061,
                          product_type=73, seq_num=202)

        b1 = upsample_to_fs(synth_droneid_baseband(p1, n_symbols=9, phase_deg=37.0, cfo_hz=42_000.0), fs)
        b2 = upsample_to_fs(synth_droneid_baseband(p2, n_symbols=8, phase_deg=215.0, cfo_hz=-68_000.0), fs)

        mix_burst(scene, b1, 0.0020, fs, 2417.5e6, lo, amp=0.14)
        mix_burst(scene, b2, 0.0055, fs, 2468.0e6, lo, amp=0.14)

        iq_path = self.tmp / 'two_drones.iq'
        jsonl_path = self.tmp / 'events.jsonl'
        json_path = self.tmp / 'drones.json'
        iq_path.write_bytes(pack_raw14(scene))

        res = run_did('--replay', str(iq_path), '--rate', '160', '--lo', str(int(lo)),
                      '--write', str(jsonl_path), '--write-json', str(json_path))
        self.assertEqual(res.returncode, 0, res.stderr)
        s = json.loads(res.stdout)
        self.assertEqual(s['packets'], 2, s)
        self.assertEqual(s['drones_active'], 2, s)
        self.assertEqual(s['rf_state'], 'linked', s)

        drones = {d['serial']: d for d in json.loads(json_path.read_text())['drones']}
        self.assertEqual(set(drones.keys()), {'1581F5FJDMAVIC03', '1581F45QCMINI3PR'})
        d1 = drones['1581F5FJDMAVIC03']
        self.assertEqual(d1['product'], 'DJI Mavic 3')
        self.assertEqual(d1['symbols'], 9)
        self.assertAlmostEqual(d1['lat'], 37.7749, places=3)
        self.assertAlmostEqual(d1['lon'], -122.4194, places=3)
        self.assertAlmostEqual(d1['app_lat'], 37.7741, places=3)
        self.assertAlmostEqual(d1['home_lon'], -122.4188, places=3)
        self.assertEqual(d1['raw'], p1.hex())

        d2 = drones['1581F45QCMINI3PR']
        self.assertEqual(d2['product'], 'DJI Mini 3 Pro')
        self.assertEqual(d2['symbols'], 8)
        self.assertAlmostEqual(d2['height_m'], 31.0, places=1)
        self.assertEqual(d2['raw'], p2.hex())

        lines = [json.loads(line) for line in jsonl_path.read_text().splitlines() if line.strip()]
        self.assertEqual(len(lines), 2)

    def test_5g8_band_and_multiple_capture_rates(self):
        """5.8 GHz band capture plus 80, 40, 25, and direct 15.36 Msps Lanczos-3 resampling."""
        p = pack_duml_91(serial='1581F5G8TESTDRON', product_type=66, seq_num=77)
        bb = synth_droneid_baseband(p, n_symbols=9, phase_deg=110.0, cfo_hz=23_500.0)

        for fs_msps, lo, freq in [
            (160.0, 5785e6, 5805.5e6),
            (80.0, 2442e6, 2452.0e6),
            (40.0, 2442e6, 2436.0e6),
            (25.0, 2442e6, 2445.0e6),
            (15.36, 2442e6, 2442.0e6),
        ]:
            with self.subTest(fs_msps=fs_msps, freq_mhz=freq / 1e6):
                fs = fs_msps * 1e6
                scene = self.make_scene(dur_s=0.008, fs=fs, noise_amp=0.004)
                burst = upsample_to_fs(bb, fs)
                mix_burst(scene, burst, 0.0030, fs, freq, lo, amp=0.14)
                iq_path = self.tmp / f'r{int(fs_msps*100)}.iq'
                iq_path.write_bytes(pack_raw14(scene))
                res = run_did('--replay', str(iq_path), '--rate', f'{fs_msps}', '--lo', str(int(lo)))
                self.assertEqual(res.returncode, 0, res.stderr)
                s = json.loads(res.stdout)
                self.assertEqual(s['packets'], 1, s)

    def test_low_snr_turbo_fallback_over_the_air(self):
        """At low SNR (~6.5 dB Es/N0), hard-decision systematic bits fail CRC and the
        Max-Log-MAP LTE Turbo decoder cleanly recovers the exact 91-byte DUML packet."""
        fs, lo = 40e6, 2442e6
        p = pack_duml_91(serial='1581FTURBOLOWSNR', product_type=84, seq_num=99)
        bb = synth_droneid_baseband(p, n_symbols=9, phase_deg=15.0, cfo_hz=11_000.0)
        # In-band (9 MHz / 40 MHz) noise RMS = 0.12 * sqrt(9/40) = 0.057; signal RMS = 0.12 -> +6.5 dB Es/N0
        scene = self.make_scene(dur_s=0.010, fs=fs, noise_amp=0.12, seed=123)
        burst = upsample_to_fs(bb, fs)
        mix_burst(scene, burst, 0.0035, fs, 2444.0e6, lo, amp=0.12)

        iq_path = self.tmp / 'lowsnr.iq'
        jpath = self.tmp / 'lowsnr.json'
        iq_path.write_bytes(pack_raw14(scene))

        # With --turbo-iters 0 (hard decision only): must fail
        res_hard = run_did('--replay', str(iq_path), '--rate', '40', '--lo', str(int(lo)),
                           '--open-db', '3.5', '--turbo-iters', '0')
        self.assertEqual(res_hard.returncode, 0, res_hard.stderr)
        s_hard = json.loads(res_hard.stdout)
        self.assertEqual(s_hard['packets'], 0, f'expected hard-decision to fail at low SNR: {s_hard}')

        # With --turbo-iters 8 (Max-Log-MAP fallback enabled): MUST recover!
        res_turbo = run_did('--replay', str(iq_path), '--rate', '40', '--lo', str(int(lo)),
                            '--open-db', '3.5', '--turbo-iters', '8', '--write-json', str(jpath))
        self.assertEqual(res_turbo.returncode, 0, res_turbo.stderr)
        s_turbo = json.loads(res_turbo.stdout)
        self.assertEqual(s_turbo['packets'], 1, s_turbo)
        self.assertEqual(s_turbo['turbo_decodes'], 1, s_turbo)
        drones = json.loads(jpath.read_text())['drones']
        self.assertEqual(drones[0]['serial'], '1581FTURBOLOWSNR')
        self.assertEqual(drones[0]['fec'], 'turbo')

        # Part 2: Verify direct baseband 15.36 Msps decode at +138 kHz integer CFO & -1 dB Es/N0
        p_cfo = pack_duml_91(serial='1581FICFO138KHZ0', product_type=86, seq_num=55)
        bb_cfo = synth_droneid_baseband(p_cfo, n_symbols=8, phase_deg=173.0, cfo_hz=138_000.0)
        scene_cfo = self.make_scene(dur_s=0.008, fs=BASEBAND_FS, noise_amp=0.01, seed=77)
        mix_burst(scene_cfo, bb_cfo, 0.003, BASEBAND_FS, 2442e6, 2442e6, amp=0.14)
        iq_cfo = self.tmp / 'icfo138.iq'
        iq_cfo.write_bytes(pack_raw14(scene_cfo))
        r_cfo = run_did('--replay', str(iq_cfo), '--rate', '15.36', '--lo', '2442000000')
        self.assertEqual(r_cfo.returncode, 0, r_cfo.stderr)
        self.assertEqual(json.loads(r_cfo.stdout)['packets'], 1, r_cfo.stdout)

    def test_controller_only_vs_ambient_vs_linked_rf_classification(self):
        """Prevents the 50% controller-only false-confirmation pitfall:
        pure noise -> ambient; narrowband 1.8 MHz FHSS bursts -> controller_only (0 packets);
        DroneID burst -> linked."""
        fs, lo = 160e6, 2442e6

        # A: Pure ambient noise
        s_amb = self.make_scene(dur_s=0.008, fs=fs, noise_amp=0.006, seed=11)
        p_amb = self.tmp / 'amb.iq'
        p_amb.write_bytes(pack_raw14(s_amb))
        r_amb = json.loads(run_did('--replay', str(p_amb)).stdout)
        self.assertEqual(r_amb['rf_state'], 'ambient')
        self.assertEqual(r_amb['packets'], 0)

        # B: Controller-only narrowband 1.8 MHz FHSS bursts (no wideband downlink, no DroneID)
        s_rc = self.make_scene(dur_s=0.012, fs=fs, noise_amp=0.004, seed=22)
        rng = np.random.default_rng(22)
        for hop_i, freq in enumerate([2410e6, 2432e6, 2461e6]):
            nb_len = int(round(0.0005 * fs))  # 500 us narrowband FHSS C2 hop
            # Create ~1.8 MHz bandwidth noise-like OFDM/FHSS burst
            N = nb_len
            X = np.zeros(N, dtype=np.complex128)
            bins = int(round(0.9e6 / (fs / N)))
            X[1:bins] = rng.standard_normal(bins - 1) + 1j * rng.standard_normal(bins - 1)
            X[N - bins + 1:] = rng.standard_normal(bins - 1) + 1j * rng.standard_normal(bins - 1)
            burst = np.fft.ifft(X)
            burst = (burst / np.sqrt(np.mean(np.abs(burst) ** 2))).astype(np.complex64)
            mix_burst(s_rc, burst, 0.002 + hop_i * 0.003, fs, freq, lo, amp=0.14)
        p_rc = self.tmp / 'rc_only.iq'
        p_rc.write_bytes(pack_raw14(s_rc))
        r_rc = json.loads(run_did('--replay', str(p_rc)).stdout)
        self.assertEqual(r_rc['rf_state'], 'controller_only', r_rc)
        self.assertGreaterEqual(r_rc['nb_c2_bursts'], 2, r_rc)
        self.assertEqual(r_rc['packets'], 0, r_rc)

    def test_ci16_cf32_gps_gain_steps_and_iq_image_rejection(self):
        """Verifies --ci16, --cf32, --gps, --gain-steps, and -20 dB IQ image suppression."""
        fs, lo = 80e6, 2442e6
        scene = self.make_scene(dur_s=0.008, fs=fs, noise_amp=0.004, seed=55)
        p = pack_duml_91(serial='1581FIMAGEGPS001', product_type=70, seq_num=7)
        bb = upsample_to_fs(synth_droneid_baseband(p, n_symbols=9), fs)
        strong = np.zeros_like(scene)
        mix_burst(strong, bb, 0.0030, fs, 2422.0e6, lo, amp=0.22)
        scene += strong + 0.10 * np.conj(strong)  # -20 dB conjugate image at 2462 MHz

        def nmea_line(body):
            ck = 0
            for ch in body:
                ck ^= ord(ch)
            return f'${body}*{ck:02X}\r\n'

        nmea = self.tmp / 'gps.nmea'
        nmea.write_text(
            nmea_line('GPRMC,120000.00,A,3746.5000,N,12225.1000,W,0.0,0.0,261126,,,A') +
            nmea_line('GPGGA,120000.00,3746.5000,N,12225.1000,W,1,08,0.9,12.5,M,0.0,M,,')
        )

        for flag, data in [('--ci16', pack_ci16(scene)), ('--cf32', pack_cf32(scene))]:
            with self.subTest(fmt=flag):
                path = self.tmp / f't{flag[2:]}.iq'
                jpath = self.tmp / f't{flag[2:]}.json'
                path.write_bytes(data)
                res = run_did('--replay', str(path), flag, '--rate', '80', '--lo', str(int(lo)),
                              '--gps', str(nmea), '--gain-steps', '0:0,0.002:11.4', '--write-json', str(jpath))
                self.assertEqual(res.returncode, 0, res.stderr)
                s = json.loads(res.stdout)
                self.assertEqual(s['packets'], 1, s)
                self.assertEqual(s['located'], 1, s)
                self.assertGreater(s['images'], 0, s)
                d = json.loads(jpath.read_text())['drones'][0]
                self.assertIn('rx_gps', d)
                self.assertAlmostEqual(d['noise_dbm'], -83.6, delta=1.0)

        # Front-end attenuation drops ambient noise floor by 11.4 dB -> noise_dbm stays ~-95 dBm (no false inflation)
        atten = self.make_scene(dur_s=0.024, fs=fs, noise_amp=0.004, seed=56)
        split = int(round(0.004 * fs))
        atten[split:] *= 10.0 ** (-11.4 / 20.0)
        mix_burst(atten, bb, 0.0180, fs, 2422.0e6, lo, amp=0.16)
        apath = self.tmp / 'atten.iq'
        ajpath = self.tmp / 'atten.json'
        apath.write_bytes(pack_raw14(atten))
        res_a = run_did('--replay', str(apath), '--rate', '80', '--lo', str(int(lo)),
                        '--gain-steps', '0:0,0.004:11.4', '--write-json', str(ajpath))
        self.assertEqual(res_a.returncode, 0, res_a.stderr)
        da = json.loads(ajpath.read_text())['drones'][0]
        self.assertLess(da['noise_dbm'], -93.0, f'front-end attenuated noise falsely inflated: {da}')

    def test_real_mini2_and_mavic_air2_vectors_and_tight_tdd_gap(self):
        """Real over-the-air DJI Mini 2 (product=63) and Mavic Air 2 (product=58) DUML vectors
        transmitted back-to-back with a 65 us OcuSync TDD gap: verifies k0=90 (offset 4148),
        CRC-24A, ASCII UUID, accurate model names, and non-merging burst detection."""
        mini2_raw = bytes.fromhex(
            '5810022603131f53797353656357617348657265200000000000000000000000000000000000000000'
            '6c256a77bad57f0100001e038900195a130000000000000000003f0000000000000000000000000000'
            '0000000000000049bb'
        )
        ma2_raw = bytes.fromhex(
            '5810024f02f71f31574e4248333930303230314e310000915a13008b0289008d002a00feff02001a00'
            '11cc129ef84b80010000750289007d5a1300a95a13007e0289003a1331313433363335353332313731'
            '3533343333360048b0'
        )
        self.assertEqual(len(mini2_raw), 91)
        self.assertEqual(len(ma2_raw), 91)

        # Verify 3GPP TS 36.212 RV=0 (k0=90) places wrapped systematic v0 at offset 4148
        coded = lte_turbo_encode_ref(mini2_raw)
        # De-interleave 1412 systematic bits starting at offset 4148 (RUB-SysSec qpsk.py:419)
        sys_bits = coded[4148:4148 + 1412]
        mat = np.zeros((45, 32), dtype=np.int8)
        p = 0
        for col in range(32):
            pc = COL_PERM[col]
            if pc < 28:
                mat[0, pc] = -1
                mat[1:, pc] = sys_bits[p:p + 44]
                p += 44
            else:
                mat[:, pc] = sys_bits[p:p + 45]
                p += 45
        self.assertEqual(p, 1412)
        recovered = np.packbits(mat.flatten()[28:28 + 1408].astype(np.uint8)).tobytes()
        self.assertEqual(recovered[:91], mini2_raw)
        self.assertEqual(crc24a_lte(recovered), 0)

        # Mix two 643 us bursts on the same channel separated by 65 us (OcuSync TDD gap)
        fs, lo = 50e6, 2442e6
        scene = self.make_scene(dur_s=0.010, fs=fs, noise_amp=0.004, seed=99)
        b1 = upsample_to_fs(synth_droneid_baseband(mini2_raw, n_symbols=9, cfo_hz=-5500.0), fs)
        b2 = upsample_to_fs(synth_droneid_baseband(ma2_raw, n_symbols=9, cfo_hz=3200.0), fs)
        mix_burst(scene, b1, 0.0025, fs, 2451.6e6, lo, amp=0.14)
        mix_burst(scene, b2, 0.0025 + 0.000643 + 0.000065, fs, 2451.6e6, lo, amp=0.14)

        iq_path = self.tmp / 'mini2_ma2_tdd.iq'
        jpath = self.tmp / 'mini2_ma2_tdd.json'
        iq_path.write_bytes(pack_raw14(scene))
        res = run_did('--replay', str(iq_path), '--rate', '50', '--lo', str(int(lo)), '--write-json', str(jpath))
        self.assertEqual(res.returncode, 0, res.stderr)
        s = json.loads(res.stdout)
        self.assertEqual(s['packets'], 2, s)
        self.assertEqual(s['crc_failed'], 0, s)
        drones = {d['serial']: d for d in json.loads(jpath.read_text())['drones']}
        self.assertEqual(drones['SysSecWasHere ']['product'], 'DJI Mini 2')
        self.assertTrue(drones['SysSecWasHere ']['crc24a_ok'])
        self.assertEqual(drones['1WNBH3900201N1']['product'], 'DJI Mavic Air 2')
        self.assertEqual(drones['1WNBH3900201N1']['uuid'], '1143635532171534336')
        self.assertTrue(drones['1WNBH3900201N1']['crc24a_ok'])


# ---- 3. Live HTTP/1.1 + SSE Server Test ------------------------------------------------------

@unittest.skipIf(np is None, 'needs numpy')
@unittest.skipUnless(DID_BIN.is_file(), f'build {DID_BIN} first (uv run services/droneid/build.py host)')
class LiveHttpServerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-did-srv-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def test_http_spa_status_drones_control_and_sse_stream(self):
        fs, lo = 40e6, 2442e6
        rng = np.random.default_rng(3)
        n = ((int(round(0.008 * fs)) + 2047) // 2048) * 2048
        scene = (0.004 / np.sqrt(2.0)) * (rng.standard_normal(n) + 1j * rng.standard_normal(n)).astype(np.complex64)
        p = pack_duml_91(serial='1581FSSELIVE0001', product_type=63, seq_num=12)
        mix_burst(scene, upsample_to_fs(synth_droneid_baseband(p, n_symbols=9), fs), 0.003, fs, 2445e6, lo, 0.16)
        iq_path = self.tmp / 'live.iq'
        iq_path.write_bytes(pack_raw14(scene))

        port = free_port()
        proc = subprocess.Popen(
            [str(DID_BIN), '--replay', str(iq_path), '--rate', '40', '--lo', str(int(lo)),
             '--serve-clients', '1', '--listen', '127.0.0.1', '--port', str(port)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            deadline = time.monotonic() + 5.0
            while time.monotonic() < deadline:
                try:
                    c = http.client.HTTPConnection('127.0.0.1', port, timeout=1)
                    c.request('GET', '/')
                    r = c.getresponse()
                    html = r.read()
                    c.close()
                    if r.status == 200:
                        break
                except OSError:
                    time.sleep(0.05)
            else:
                self.fail('HTTP server did not start')

            self.assertIn(b'w1700k-droneidd', html)

            for path, key in [('/api/status', 'rf_state'), ('/api/drones', 'drones')]:
                c = http.client.HTTPConnection('127.0.0.1', port, timeout=2)
                c.request('GET', path)
                r = c.getresponse()
                body = json.loads(r.read())
                self.assertEqual(r.status, 200)
                self.assertIn(key, body)
                c.close()

            # Control 200, 400, 413, plus band control, negative Content-Length -> 400, and value-substring spoof ignored
            for body_s, expect in [
                ('{"turbo_iters":6}', 200),
                ('{"band":"auto"}', 200),
                ('{"band":1}', 200),
                ('{"band":2}', 400),
                ('{"gain":"bad"}', 400),
                ('x' * 5000, 413),
            ]:
                c = http.client.HTTPConnection('127.0.0.1', port, timeout=2)
                c.request('POST', '/api/control', body=body_s, headers={'Content-Type': 'application/json'})
                r = c.getresponse()
                r.read()
                self.assertEqual(r.status, expect)
                c.close()

            with socket.create_connection(('127.0.0.1', port), timeout=2) as s:
                s.sendall(b'POST /api/control HTTP/1.1\r\nHost: localhost\r\nContent-Length: -1\r\n\r\n')
                resp_raw = s.recv(512)
                self.assertIn(b'400 Bad Request', resp_raw)

            c = http.client.HTTPConnection('127.0.0.1', port, timeout=2)
            c.request('POST', '/api/control', body='{"note":"\\"gain\\":\\"bad\\""}',
                      headers={'Content-Type': 'application/json'})
            r = c.getresponse()
            r.read()
            self.assertEqual(r.status, 200, 'quoted value substring must not trigger gain parser')
            c.close()

            sse_chunks = []

            def read_sse():
                with socket.create_connection(('127.0.0.1', port), timeout=10) as s:
                    s.sendall(b'GET /events HTTP/1.1\r\nHost: localhost\r\n\r\n')
                    while True:
                        d = s.recv(4096)
                        if not d:
                            break
                        sse_chunks.append(d)

            t = threading.Thread(target=read_sse)
            t.start()
            out, err = proc.communicate(timeout=30)
            t.join(timeout=5)
            self.assertEqual(proc.returncode, 0, err)

            sse_text = b''.join(sse_chunks).decode('utf-8', errors='replace')
            events = [json.loads(line[6:]) for line in sse_text.splitlines() if line.startswith('data: ')]
            self.assertEqual(len(events), 1)
            self.assertEqual(events[0]['serial'], '1581FSSELIVE0001')
            self.assertEqual(events[0]['product'], 'DJI Mini 2')
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


# ---- 4. Source Hygiene, CLI Validation & Disk-Full Error Handling ----------------------------

@unittest.skipUnless(DID_BIN.is_file(), f'build {DID_BIN} first (uv run services/droneid/build.py host)')
class SourceAndCliTest(unittest.TestCase):
    def test_no_unsafe_snprintf_accumulation_in_droneid_sources(self):
        for path in sorted(DID_SRC.glob('*.c')):
            self.assertNotRegex(path.read_text(), r'\+=\s*snprintf\s*\(', path.name)

    def test_duml_structural_validation_and_tight_json_buffer(self):
        """Rejects structurally invalid DUML (uuid_len > 20, |lat| > 90, |lon| > 180) and never truncates JSON mid-object."""
        cc = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
        if not cc:
            self.skipTest('no C compiler')
        harness = r'''
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "droneid.h"
static void set_crc(uint8_t raw[91]) {
    uint16_t c = did_crc16(raw, 89);
    raw[89] = (uint8_t)(c & 0xff);
    raw[90] = (uint8_t)(c >> 8);
}
static void put_i32(uint8_t *p, int32_t v) {
    p[0] = (uint8_t)(v & 0xff); p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff); p[3] = (uint8_t)((v >> 24) & 0xff);
}
int main(void) {
    uint8_t raw[91] = { 0 };
    raw[0] = 91; raw[2] = 2; raw[68] = 16;
    memcpy(raw + 7, "1581FVALID000001", 16);
    raw[5] = (1u << 6) | (1u << 3);  /* gps_valid | uuid_valid */
    put_i32(raw + 27, (int32_t)llround(37.775 * 174533.0));
    put_i32(raw + 23, (int32_t)llround(-122.418 * 174533.0));
    set_crc(raw);
    struct did_packet pkt;
    assert(did_duml_parse(raw, 91, &pkt) == 0);

    /* Corrupt uuid_len > 20 when uuid_valid=1 -> must reject */
    raw[68] = 25; set_crc(raw);
    assert(did_duml_parse(raw, 91, &pkt) == -1);
    raw[68] = 16;

    /* Out-of-range latitude > 90 deg when gps_valid=1 -> must reject */
    put_i32(raw + 27, (int32_t)llround(120.0 * 174533.0)); set_crc(raw);
    assert(did_duml_parse(raw, 91, &pkt) == -1);
    put_i32(raw + 27, (int32_t)llround(37.775 * 174533.0)); set_crc(raw);
    assert(did_duml_parse(raw, 91, &pkt) == 0);

    /* Pre-GPS-lock / unset app_lat sentinel when validity bits are 0 -> must accept & sanitize */
    raw[5] = 0;
    put_i32(raw + 27, 0x7fffffff);
    put_i32(raw + 51, 0x7fffffff);
    raw[68] = 0xff;
    set_crc(raw);
    assert(did_duml_parse(raw, 91, &pkt) == 0);
    assert(pkt.lat_deg == 0.0 && pkt.app_lat_deg == 0.0 && pkt.uuid_len == 0);
    raw[5] = (1u << 6) | (1u << 3);
    put_i32(raw + 27, (int32_t)llround(37.775 * 174533.0));
    put_i32(raw + 51, 0);
    raw[68] = 16;
    set_crc(raw);
    assert(did_duml_parse(raw, 91, &pkt) == 0);

    /* Tight buffer JSON must never truncate mid-object */
    struct did_tracker *trk = did_track_new(60000.0);
    struct did_rx_meta meta = { .t_ns = 1000000000ull, .center_hz = 2442e6, .rssi_dbfs = -20.0f };
    did_track_add(trk, &pkt, &meta);
    char tiny[64];
    int n = did_track_json(trk, tiny, sizeof(tiny), 0);
    assert(n == 2 && strcmp(tiny, "[]") == 0);
    did_track_free(trk);
    puts("OK");
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / 'u.c'
            exe = Path(tmp) / 'u'
            src.write_text(harness)
            res = subprocess.run(
                [cc, '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                 f'-I{DID_SRC}', f'-I{ROOT / "services/common/src"}',
                 str(src), str(DID_SRC / 'did_duml.c'), '-lm', '-pthread', '-o', str(exe)],
                capture_output=True, text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn('OK', run.stdout)

    def test_strict_cli_validation(self):
        bad = [
            ['--rate', '100'],           # live mode requires 40/80/160
            ['--band', '2'],
            ['--lo', '1.0e9'],
            ['--gain', '5,0'],
            ['--filter', '100'],
            ['--icfo-bins', '99'],
            ['--turbo-iters', '50'],
            ['--workers', '0'],
            ['--gps-baud', '9600'],
            ['--listen', 'bad-ip'],
            ['--gain-steps', '0:0'],     # requires --replay
        ]
        for args in bad:
            with self.subTest(args=args):
                res = run_did(*args)
                self.assertEqual(res.returncode, 2, f'{args}: rc={res.returncode}, err={res.stderr}')

    @unittest.skipUnless(Path('/dev/full').exists(), 'needs /dev/full')
    def test_disk_full_write_error_returns_nonzero(self):
        if np is None:
            self.skipTest('needs numpy')
        fs, lo = 40e6, 2442e6
        rng = np.random.default_rng(1)
        n = ((int(round(0.008 * fs)) + 2047) // 2048) * 2048
        scene = (0.004 / np.sqrt(2.0)) * (rng.standard_normal(n) + 1j * rng.standard_normal(n)).astype(np.complex64)
        p = pack_duml_91(serial='1581FDISKFULL001')
        mix_burst(scene, upsample_to_fs(synth_droneid_baseband(p, n_symbols=9), fs), 0.003, fs, 2442e6, lo, 0.16)
        with tempfile.TemporaryDirectory() as tmp:
            iq = Path(tmp) / 'df.iq'
            iq.write_bytes(pack_raw14(scene))
            res = run_did('--replay', str(iq), '--rate', '40', '--lo', str(int(lo)), '--write', '/dev/full')
            self.assertEqual(res.returncode, 1, res.stderr)


# ---- 5. Unit Scripts, 4-Way Mutual Exclusion & Platform Integration --------------------------

class UnitCoexistenceTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-did-unit-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def _run_sh(self, script, *args, env_extra=None):
        env = dict(os.environ)
        if env_extra:
            env.update(env_extra)
        return subprocess.run(['sh', str(script), *args], capture_output=True, text=True, env=env)

    def test_droneid_args_and_5g8_config(self):
        conf = self.tmp / 'droneid.conf'
        net = self.tmp / 'network.conf'
        net.write_text('EXPORT_ADDRESS=10.77.0.1/24\n')
        conf.write_text('DRONEID_BAND=1\nDRONEID_LO=5785e6\nDRONEID_FILTER=320\nDRONEID_GPS=0\n')
        res = self._run_sh(DID_SCRIPT, 'args', env_extra={
            'W1700K_DRONEID_CONF': str(conf),
            'W1700K_NETWORK_CONF': str(net),
        })
        self.assertEqual(res.returncode, 0, res.stderr)
        lines = res.stdout.splitlines()
        self.assertIn('57016', lines)
        self.assertIn('5785e6', lines)
        self.assertIn('320', lines)

        # DRONEID_BAND=1 with unset DRONEID_LO must omit --lo so binary uses its 5.8 GHz default
        conf.write_text('DRONEID_BAND=1\nDRONEID_GPS=0\n')
        res2 = self._run_sh(DID_SCRIPT, 'args', env_extra={
            'W1700K_DRONEID_CONF': str(conf),
            'W1700K_NETWORK_CONF': str(net),
        })
        self.assertEqual(res2.returncode, 0, res2.stderr)
        lines2 = res2.stdout.splitlines()
        self.assertNotIn('--lo', lines2)
        for flag, val in (('--filter', '320'), ('--icfo-bins', '10'), ('--workers', '3')):
            self.assertEqual(lines2[lines2.index(flag) + 1], val, flag)

    def test_four_way_mutual_exclusion(self):
        """Starting any of the 4 sniffers (sniffer, elrs, esb, droneid) stops the other three."""
        log = self.tmp / 'stops.log'
        stubs = {}
        for name in ('sniffer', 'elrs', 'esb', 'droneid'):
            p = self.tmp / f'stub-{name}'
            p.write_text(f'#!/bin/sh\necho "{name}:$*" >> "{log}"\n')
            p.chmod(0o755)
            stubs[name] = str(p)

        env = {
            'W1700K_SNIFFER': stubs['sniffer'],
            'W1700K_ELRS': stubs['elrs'],
            'W1700K_ESB': stubs['esb'],
            'W1700K_DRONEID': stubs['droneid'],
            'W1700K_DRONEID_RUN': str(self.tmp / 'run-did'),
            'W1700K_ESB_RUN': str(self.tmp / 'run-esb'),
            'W1700K_ELRS_RUN': str(self.tmp / 'run-elrs'),
            'W1700K_SNIFFER_RUN': str(self.tmp / 'run-sniffer'),
        }

        cases = [
            (DID_SCRIPT, ['sniffer:stop', 'elrs:stop', 'esb:stop']),
            (ESB_SCRIPT, ['sniffer:stop', 'elrs:stop', 'droneid:stop']),
            (ELRS_SCRIPT, ['sniffer:stop', 'esb:stop', 'droneid:stop']),
            (SNIFFER_SCRIPT, ['elrs:stop', 'esb:stop', 'droneid:stop']),
        ]
        for script, expected in cases:
            if not script.is_file():
                continue
            log.write_text('')
            self.assertEqual(self._run_sh(script, 'start', env_extra=env).returncode, 0)
            self.assertEqual(log.read_text().splitlines(), expected, script.name)

    def test_platform_integration_wiring(self):
        self.assertIn('::respawn:/usr/sbin/w1700k-droneid run',
                      (ROOT / 'platform/rootfs/overlay/etc/inittab').read_text())
        radio_py = (ROOT / 'host/w1700k/radio.py').read_text()
        self.assertIn("DRONEID = '/usr/sbin/w1700k-droneid'", radio_py)
        self.assertIn('if [ -x {DRONEID} ]; then {DRONEID} stop; fi', radio_py)
        self.assertIn("DRONEID = ROOT / 'services/droneid/build/unit/w1700k-droneidd'",
                      (ROOT / 'platform/rootfs/build.py').read_text())

    def test_static_aarch64_unit_binary_smoke(self):
        cross = shutil.which('aarch64-linux-gnu-gcc')
        qemu = shutil.which('qemu-aarch64')
        if not cross or not qemu:
            self.skipTest('needs aarch64-linux-gnu-gcc and qemu-aarch64 to verify unit binary')
        env = dict(os.environ, CROSS_COMPILE='aarch64-linux-gnu-')
        res = subprocess.run([sys.executable, str(ROOT / 'services/droneid/build.py'), 'unit'],
                             capture_output=True, text=True, env=env)
        self.assertEqual(res.returncode, 0, res.stderr)
        unit_bin = ROOT / 'services/droneid/build/unit/w1700k-droneidd'
        self.assertTrue(unit_bin.is_file())
        run = subprocess.run([qemu, str(unit_bin), '--rate', '999'], capture_output=True, text=True)
        self.assertEqual(run.returncode, 2)


if __name__ == '__main__':
    unittest.main()
