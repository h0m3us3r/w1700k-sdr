# SPDX-License-Identifier: MIT
"""Comprehensive test suite for the wideband nRF24 / Enhanced ShockBurst / XN297 sniffer (esb/).

Validates every signal-processing, protocol, privacy, HTTP/SSE, PCAP-over-IP, CLI, and unit
coexistence requirement using a pure-Python/NumPy ground-truth oracle with real nRF24L01+
modulation deviations (+-160 kHz for 250k/1M, +-320 kHz for 2M) and real XN297 framing
(0x71 0x0F 0x55 preamble, 35-byte scramble table, payload bit-reversal, standard and enhanced).
"""
import http.client
import json
import os
import re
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
ESB_BIN = ROOT / 'services/esb/build/host/w1700k-esbd'
ESB_SRC = ROOT / 'services/esb/src'
ESB_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-esb'
ELRS_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-elrs'
SNIFFER_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-sniffer'

XN297_SCRAMBLE = bytes([
    0xe3, 0xb1, 0x4b, 0xea, 0x85, 0xbc, 0xe5, 0x66,
    0x0d, 0xae, 0x8c, 0x88, 0x12, 0x69, 0xee, 0x1f,
    0xc7, 0x62, 0x97, 0xd5, 0x0b, 0x79, 0xca, 0xcc,
    0x1b, 0x5d, 0x19, 0x10, 0x24, 0xd3, 0xdc, 0x3f,
    0x8e, 0xc5, 0x2f,
])

# Real nRF24L01+ PS Table 13/14 frequency deviations (Hz).
REAL_DEVIATION_HZ = {
    250_000: 160_000.0,
    1_000_000: 160_000.0,
    2_000_000: 320_000.0,
}


# ---- Pure-Python / NumPy Ground-Truth Oracle -------------------------------------------------

def bytes_to_bits_msb(data):
    out = []
    for b in data:
        for i in range(7, -1, -1):
            out.append((b >> i) & 1)
    return out


def bitrev8(b):
    r = 0
    for i in range(8):
        if b & (1 << i):
            r |= 1 << (7 - i)
    return r


def crc_bits(bits, poly, init, width):
    mask = (1 << width) - 1
    top = 1 << (width - 1)
    r = init & mask
    for b in bits:
        r ^= (b & 1) << (width - 1)
        if r & top:
            r = ((r << 1) ^ poly) & mask
        else:
            r = (r << 1) & mask
    return r


def crc16_esb(bits, init=0xFFFF):
    return crc_bits(bits, 0x1021, init, 16)


def crc8_esb(bits, init=0xFF):
    return crc_bits(bits, 0x07, init, 8)


def esb_frame_bits(addr, payload, pid=0, no_ack=0, crc_len=2, enhanced=True):
    """Build exact nRF24L01+ PS §7.3 on-air bit sequence (preamble + addr + [PCF] + payload + CRC)."""
    preamble = 0xAA if (addr[0] & 0x80) else 0x55
    body = bytes_to_bits_msb(addr)
    if enhanced:
        plen = len(payload)
        for i in range(5, -1, -1):
            body.append((plen >> i) & 1)
        body.append((pid >> 1) & 1)
        body.append(pid & 1)
        body.append(no_ack & 1)
    body += bytes_to_bits_msb(payload)
    if crc_len == 2:
        c = crc16_esb(body)
        crc_b = [(c >> i) & 1 for i in range(15, -1, -1)]
    else:
        c = crc8_esb(body)
        crc_b = [(c >> i) & 1 for i in range(7, -1, -1)]
    return bytes_to_bits_msb(bytes([preamble])) + body + crc_b


def xn297_frame_bits(addr, payload, crc_init=0xB5D2, crc_xorout=0x0000, enhanced=False, pid=0, no_ack=0):
    """Build exact real XN297 hardware wire bit sequence (0x71 0x0F 0x55 preamble, 5B addr).

    Hardware XN297 computes CRC-16/0x1021 over the unscrambled bitstream
    [addr | (9-bit PCF if enhanced) | bitrev(payload)], then XORs the entire bitstream
    (including CRC) with xn297_scramble[]."""
    assert len(addr) == 5
    pre = bytes_to_bits_msb(bytes([0x71, 0x0F, 0x55]))
    plain = bytes_to_bits_msb(addr)
    if enhanced:
        plen = len(payload)
        for i in range(5, -1, -1):
            plain.append((plen >> i) & 1)
        plain.append((pid >> 1) & 1)
        plain.append(pid & 1)
        plain.append(no_ack & 1)
    plain += bytes_to_bits_msb(bytes(bitrev8(b) for b in payload))
    crc = crc16_esb(plain, crc_init) ^ crc_xorout
    plain += [(crc >> i) & 1 for i in range(15, -1, -1)]
    scr_bits = bytes_to_bits_msb(XN297_SCRAMBLE)
    on_air = [plain[i] ^ (scr_bits[i] if i < len(scr_bits) else 0) for i in range(len(plain))]
    return pre + on_air


def gfsk_modulate(bits, fs, rate_bps, dev_hz=None, bt=0.5):
    """Gaussian FSK baseband waveform at `fs` using real nRF24L01+ deviations."""
    if dev_hz is None:
        dev_hz = REAL_DEVIATION_HZ[rate_bps]
    sps = int(round(fs / rate_bps))
    nrz = np.repeat(np.where(np.asarray(bits, dtype=np.float64) > 0, 1.0, -1.0), sps)
    # Pad with 2 zero-frequency symbols at edges for filter tails
    pad = 2 * sps
    padded = np.concatenate([np.zeros(pad), nrz, np.zeros(pad)])
    # Gaussian pulse shaping filter (BT = 0.5)
    t = np.arange(-2 * sps, 2 * sps + 1, dtype=np.float64) / sps
    sigma = np.sqrt(np.log(2.0)) / (2.0 * np.pi * bt)
    g = np.exp(-0.5 * (t / sigma) ** 2)
    g /= g.sum()
    shaped = np.convolve(padded, g, mode='same')
    phase = np.cumsum(2.0 * np.pi * dev_hz / fs * shaped)
    return np.exp(1j * phase).astype(np.complex64)


def mix_into_scene(scene, iq, t_s, fs, ch, lo_hz, amp, cfo_hz=0.0):
    """Upconvert baseband burst onto RF channel `ch` (2400 + ch MHz) and add into `scene`."""
    start = int(round(t_s * fs))
    end = start + len(iq)
    assert 0 <= start and end <= len(scene), f'burst [{start},{end}] out of scene {len(scene)}'
    f_off = (2400e6 + ch * 1e6) - lo_hz + cfo_hz
    idx = np.arange(len(iq), dtype=np.float64) + start
    carrier = np.exp(1j * 2.0 * np.pi * (f_off / fs) * idx).astype(np.complex64)
    scene[start:end] += (amp * iq * carrier).astype(np.complex64)


def pack_raw14(scene):
    """Pack complex float [-1, 1] into MT7996 14-bit raw stream words (I in high 16, Q in low 16)."""
    n_slices = len(scene) // 2048
    s = scene[:n_slices * 2048]
    vi = np.clip(np.rint(s.real * 8191.0), -8192, 8191).astype(np.int32)
    vq = np.clip(np.rint(s.imag * 8191.0), -8192, 8191).astype(np.int32)
    words = ((vi & 0x3FFF).astype(np.uint32) << 16) | (vq & 0x3FFF).astype(np.uint32)
    return words.astype('<u4').tobytes()


def pack_ci16(scene):
    n_slices = len(scene) // 2048
    s = scene[:n_slices * 2048]
    vi = np.clip(np.rint(s.real * 8191.0), -8192, 8191).astype(np.int16)
    vq = np.clip(np.rint(s.imag * 8191.0), -8192, 8191).astype(np.int16)
    out = np.empty(len(s) * 2, dtype='<i2')
    out[0::2] = vi
    out[1::2] = vq
    return out.tobytes()


def pack_cf32(scene):
    n_slices = len(scene) // 2048
    s = scene[:n_slices * 2048].astype('<c8')
    return s.tobytes()


def parse_pcap(data):
    """Parse classic PCAP (DLT_USER0 = 147) with 18-byte ESB pseudo-headers."""
    assert len(data) >= 24, f'short pcap ({len(data)} bytes)'
    magic, vmaj, vmin, _, _, snaplen, network = struct.unpack_from('<IHHiIII', data, 0)
    assert magic == 0xA1B2C3D4, f'bad pcap magic {magic:#x}'
    assert (vmaj, vmin) == (2, 4)
    assert network == 147, f'expected DLT_USER0 (147), got {network}'
    pos = 24
    records = []
    while pos + 16 <= len(data):
        ts_sec, ts_usec, incl_len, orig_len = struct.unpack_from('<IIII', data, pos)
        pos += 16
        assert pos + incl_len <= len(data), 'truncated pcap record'
        body = data[pos:pos + incl_len]
        pos += incl_len
        assert len(body) >= 18
        ver, ch, alen, flags, pid, rssi, noise, rate_code, crc, plen = struct.unpack_from('<BBBBBbbBHH', body, 0)
        addr = body[12:12 + alen]
        payload = body[18:]
        records.append({
            'ts_ns': ts_sec * 1_000_000_000 + ts_usec * 1000,
            'incl_len': incl_len, 'orig_len': orig_len,
            'version': ver, 'channel': ch, 'addr_len': alen, 'flags': flags,
            'crc16': bool(flags & 1), 'enhanced': bool(flags & 2),
            'xn297': bool(flags & 4), 'no_ack': bool(flags & 8),
            'rssi_is_dbm': bool(flags & 16),
            'pid': pid, 'rssi': rssi, 'noise': noise,
            'rate_code': rate_code, 'crc': crc, 'payload_len': plen,
            'addr': addr.hex(), 'payload': payload.hex(),
        })
    assert pos == len(data), 'trailing bytes in pcap'
    return records


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def run_esb(*args, timeout=60):
    return subprocess.run([str(ESB_BIN), *args], capture_output=True, text=True, timeout=timeout)


# ---- 1. C Protocol / Tracker / Capture Unit Tests (with ASan+UBSan) -------------------------

class ProtoUnitTest(unittest.TestCase):
    """Compile a small C test harness directly against esb_proto.c, esb_track.c, esb_capture.c."""

    def test_crc_framing_tracker_and_capture_under_asan(self):
        cc = shutil.which('cc') or shutil.which('gcc') or shutil.which('clang')
        if not cc:
            self.skipTest('no C compiler found')
        harness = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "esb.h"

struct hit_list {
    struct esb_packet pkts[16];
    int n;
};

static void on_hit(void *ctx, const struct esb_packet *p)
{
    struct hit_list *h = ctx;
    if (h->n < 16)
        h->pkts[h->n++] = *p;
}

static int push_byte(uint8_t *bits, int at, uint8_t b)
{
    for (int i = 7; i >= 0; i--)
        bits[at++] = (b >> i) & 1u;
    return at;
}

int main(void)
{
    /* 1. Gold-standard CRC-16/CCITT-FALSE ("123456789" -> 0x29B1), CRC-8/SMBUS (init 0x00 -> 0xF4),
     *    and nRF24 CRC-8 (poly 0x07, init 0xFF -> 0xFB). */
    const char *check = "123456789";
    uint8_t cbits[72];
    int n = 0;
    for (int i = 0; i < 9; i++)
        n = push_byte(cbits, n, (uint8_t)check[i]);
    assert(esb_crc16(cbits, n) == 0x29B1u);
    assert(esb_crc(cbits, n, 0x07u, 0x00u, 8) == 0xF4u);
    assert(esb_crc8(cbits, n) == 0xFBu);

    /* 2. ESB Enhanced 3/4/5-byte addr, 0-byte ACK & 32-byte payload, preamble check. */
    const uint8_t addr5[5] = { 0xE7, 0xD3, 0xF0, 0x35, 0x77 };
    const uint8_t pay4[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
    uint8_t frame[512];
    int k = 0;
    k = push_byte(frame, k, 0xAA); /* preamble matches MSB=1 of 0xE7 */
    int body_start = k;
    for (int i = 0; i < 5; i++) k = push_byte(frame, k, addr5[i]);
    /* 9-bit PCF: len=4, pid=2, no_ack=1 */
    for (int i = 5; i >= 0; i--) frame[k++] = (4 >> i) & 1u;
    frame[k++] = 1; frame[k++] = 0; frame[k++] = 1;
    for (int i = 0; i < 4; i++) k = push_byte(frame, k, pay4[i]);
    uint16_t c16 = esb_crc16(frame + body_start, k - body_start);
    k = push_byte(frame, k, (uint8_t)(c16 >> 8));
    k = push_byte(frame, k, (uint8_t)(c16 & 0xff));

    struct esb_scan_cfg cfg;
    esb_scan_cfg_default(&cfg);
    struct hit_list hl = { 0 };
    assert(esb_scan(frame, k, &cfg, on_hit, &hl) == 1);
    assert(hl.n == 1 && hl.pkts[0].addr_len == 5 && hl.pkts[0].payload_len == 4);
    assert(hl.pkts[0].pid == 2 && hl.pkts[0].no_ack == 1 && hl.pkts[0].crc == c16);
    assert(memcmp(hl.pkts[0].addr, addr5, 5) == 0);
    assert(memcmp(hl.pkts[0].payload, pay4, 4) == 0);

    /* Corrupt preamble: rejected when require_preamble=1, accepted when require_preamble=0. */
    frame[0] ^= 1; frame[1] ^= 1; frame[2] ^= 1;
    memset(&hl, 0, sizeof(hl));
    assert(esb_scan(frame, k, &cfg, on_hit, &hl) == 0);
    cfg.require_preamble = 0;
    assert(esb_scan(frame, k, &cfg, on_hit, &hl) == 1);

    /* 3. Tracker two-hit confirmation & >512 unconfirmed eviction safety. */
    struct esb_track_cfg tcfg;
    esb_track_cfg_default(&tcfg);
    struct esb_tracker *trk = esb_track_new(&tcfg);
    assert(trk != NULL);
    struct esb_rx_meta meta = { .t_ns = 1000000000ull, .channel = 40, .rate_bps = 2000000,
                                .rssi_dbfs = -20.0f, .noise_dbfs = -65.0f,
                                .rssi_dbm = -50.0f, .noise_dbm = -95.0f, .have_dbm = 1 };
    assert(esb_track_add(trk, &hl.pkts[0], &meta) == 0);
    meta.t_ns += 5000000ull; meta.channel = 55;
    assert(esb_track_add(trk, &hl.pkts[0], &meta) == 1); /* confirmed on 2nd hit */

    /* Flood 600 unique unconfirmed devices: confirmed device must survive! */
    for (int i = 0; i < 600; i++) {
        struct esb_packet u = hl.pkts[0];
        u.addr[0] = (uint8_t)(i & 0xff);
        u.addr[1] = (uint8_t)((i >> 8) & 0xff);
        u.addr[2] = 0x11;
        meta.t_ns += 1000ull;
        assert(esb_track_add(trk, &u, &meta) == 0);
    }
    int tot = 0, conf = 0;
    esb_track_counts(trk, &tot, &conf);
    assert(tot == ESB_TRACK_MAX && conf == 1);

    /* Default keep_payload=1: JSON includes payload hex "deadbeef"; disabling strips it. */
    char jbuf[4096];
    esb_track_json(trk, jbuf, sizeof(jbuf), 0);
    assert(strstr(jbuf, "e7d3f03577") != NULL);
    assert(strstr(jbuf, "deadbeef") != NULL);
    esb_track_set_keep_payload(trk, 0);
    esb_track_json(trk, jbuf, sizeof(jbuf), 0);
    assert(strstr(jbuf, "deadbeef") == NULL);

    /* Tight buffer: esb_track_json must never truncate mid-object (always ends cleanly with ']'). */
    char tiny[64];
    int tlen = esb_track_json(trk, tiny, sizeof(tiny), 0);
    assert(tlen == 2 && strcmp(tiny, "[]") == 0);

    /* 4. Capture record: privacy strip preserves orig_len, sets incl_len=18. */
    uint8_t rec[ESB_CAP_RECORD_MAX];
    size_t rlen = esb_cap_record(rec, &hl.pkts[0], &meta, 0);
    assert(rlen == 16 + 18);
    uint32_t incl = (uint32_t)rec[8] | ((uint32_t)rec[9] << 8);
    uint32_t orig = (uint32_t)rec[12] | ((uint32_t)rec[13] << 8);
    assert(incl == 18 && orig == 22);
    assert((rec[16 + 3] & 0x10u) != 0); /* have_dbm flag bit */

    size_t rlen2 = esb_cap_record(rec, &hl.pkts[0], &meta, 1);
    assert(rlen2 == 16 + 22);
    assert(memcmp(rec + 16 + 18, pay4, 4) == 0);

    esb_track_free(trk);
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
                f'-I{ESB_SRC}', f'-I{ROOT / "services/common/src"}',
                str(src), str(ESB_SRC / 'esb_proto.c'), str(ESB_SRC / 'esb_track.c'),
                str(ESB_SRC / 'esb_capture.c'), '-lm', '-pthread', '-o', str(exe),
            ]
            # Try ASan+UBSan first, fallback if sanitizer runtime not installed
            res = subprocess.run([*base_cmd, '-fsanitize=address,undefined', '-fno-sanitize-recover=all'],
                                 capture_output=True, text=True)
            if res.returncode != 0:
                res = subprocess.run(base_cmd, capture_output=True, text=True)
                self.assertEqual(res.returncode, 0, res.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True)
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn('OK', run.stdout)


# ---- 2. Wideband Replay Tests (Real Hardware Modulation & Protocol Validation) --------------

@unittest.skipIf(np is None, 'needs numpy')
@unittest.skipUnless(ESB_BIN.is_file(), f'build {ESB_BIN} first (uv run services/esb/build.py host)')
class WidebandReplayTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-esb-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def make_scene(self, dur_s=0.04, fs=160e6, noise_amp=0.004, seed=42):
        rng = np.random.default_rng(seed)
        n = ((int(round(dur_s * fs)) + 2047) // 2048) * 2048
        noise = (rng.standard_normal(n) + 1j * rng.standard_normal(n)).astype(np.complex64)
        return (noise_amp / np.sqrt(2.0)) * noise

    def test_all_three_rates_real_deviations_and_250k_32byte_max_length(self):
        """All 3 rates with real nRF24L01+ deviations (+-160/160/320 kHz), including a full 32B
        250 kbps packet (1,316 us long, which the original 400 us cap truncated) and ch 115 above ISM."""
        fs, lo = 160e6, 2462.5e6
        scene = self.make_scene(dur_s=0.03, fs=fs)

        cases = [
            (bytes.fromhex('a1b2c3d4e5'), b'2M-fast-pkt!', 2_000_000, [10, 76], [0.002, 0.005]),
            (bytes.fromhex('1122334455'), b'1M-standard',  1_000_000, [40, 115], [0.008, 0.011]),
            (bytes.fromhex('e7d3f03577'), bytes(range(32)),  250_000, [2, 82], [0.014, 0.019]),
        ]
        for addr, pay, rate, chs, times in cases:
            for idx, (ch, t_s) in enumerate(zip(chs, times)):
                bits = esb_frame_bits(addr, pay, pid=idx & 3, no_ack=1, crc_len=2, enhanced=True)
                iq = gfsk_modulate(bits, fs, rate)  # real nRF24L01+ deviation!
                mix_into_scene(scene, iq, t_s, fs, ch, lo, amp=0.18, cfo_hz=15e3)

        iq_path = self.tmp / 'rates.iq'
        pcap_path = self.tmp / 'rates.pcap'
        json_path = self.tmp / 'rates.json'
        iq_path.write_bytes(pack_raw14(scene))

        # Default includes payloads (no --payloads flag needed!)
        res = run_esb('--replay', str(iq_path), '--rate', '160', '--lo', str(int(lo)),
                      '--write', str(pcap_path), '--write-json', str(json_path))
        self.assertEqual(res.returncode, 0, res.stderr)
        summary = json.loads(res.stdout)
        self.assertEqual(summary['devices_confirmed'], 3, summary)
        self.assertEqual(summary['packets'], 6, summary)

        devs = {d['addr']: d for d in json.loads(json_path.read_text())['devices']}
        self.assertEqual(set(devs.keys()), {'a1b2c3d4e5', '1122334455', 'e7d3f03577'})
        self.assertEqual(devs['e7d3f03577']['rate_bps'], 250_000)
        self.assertEqual(devs['e7d3f03577']['last_payload'], bytes(range(32)).hex())
        self.assertEqual(sorted(devs['1122334455']['channels']), [40, 115])

        recs = parse_pcap(pcap_path.read_bytes())
        self.assertEqual(len(recs), 6)
        by_addr = {r['addr']: r for r in recs}
        self.assertEqual(by_addr['e7d3f03577']['payload_len'], 32)
        self.assertEqual(by_addr['e7d3f03577']['payload'], bytes(range(32)).hex())

    def test_unwhitened_all_zero_payload_with_cfo_decodes_cleanly(self):
        """2-means rail-midpoint CFO handles 95%-zero unwhitened payloads (where mean CFO fails)."""
        fs, lo = 160e6, 2462.5e6
        scene = self.make_scene(dur_s=0.02, fs=fs)
        addr = bytes.fromhex('0000120001')
        zero_pay = bytes(32)
        for idx, (rate, ch, t_s) in enumerate([
            (2_000_000, 12, 0.002), (2_000_000, 12, 0.005),
            (1_000_000, 50, 0.009), (1_000_000, 50, 0.013),
        ]):
            bits = esb_frame_bits(addr, zero_pay, pid=idx & 3, no_ack=0, crc_len=2, enhanced=True)
            iq = gfsk_modulate(bits, fs, rate)
            mix_into_scene(scene, iq, t_s, fs, ch, lo, amp=0.18, cfo_hz=60e3)
        iq_path = self.tmp / 'zeros.iq'
        iq_path.write_bytes(pack_raw14(scene))
        res = run_esb('--replay', str(iq_path), '--rate', '160', '--lo', str(int(lo)))
        self.assertEqual(res.returncode, 0, res.stderr)
        s = json.loads(res.stdout)
        self.assertEqual(s['packets'], 4, s)
        self.assertEqual(s['devices_confirmed'], 2, s)

    def test_broadband_wifi_interferer_rejected_without_flooding_bursts(self):
        """A 20 MHz broadband Wi-Fi burst produces 0 fake ESB bursts and does not block real ESB packets."""
        fs, lo = 160e6, 2462.5e6
        base = self.make_scene(dur_s=0.02, fs=fs)
        # Synthesize a 20 MHz broadband burst centered at 2412 MHz (Wi-Fi ch 1: 2402..2422 MHz) for 400 us.
        rng = np.random.default_rng(7)
        wifi_n = int(round(0.0004 * fs))
        spec = np.zeros(wifi_n, dtype=np.complex64)
        freqs = np.fft.fftfreq(wifi_n, d=1.0 / fs)
        band = np.abs(freqs - (2412e6 - lo)) <= 9.5e6
        spec[band] = (rng.standard_normal(np.count_nonzero(band))
                      + 1j * rng.standard_normal(np.count_nonzero(band))).astype(np.complex64)
        wifi_iq = np.fft.ifft(spec).astype(np.complex64)
        wifi_iq *= 0.25 / (np.sqrt(np.mean(np.abs(wifi_iq) ** 2)) + 1e-12)
        start = int(round(0.003 * fs))

        wifi_only = base.copy()
        wifi_only[start:start + wifi_n] += wifi_iq
        wifi_path = self.tmp / 'wifi_only.iq'
        wifi_path.write_bytes(pack_raw14(wifi_only))
        res_w = run_esb('--replay', str(wifi_path), '--rate', '160', '--lo', str(int(lo)))
        self.assertEqual(res_w.returncode, 0, res_w.stderr)
        sw = json.loads(res_w.stdout)
        self.assertEqual(sw['bursts'], 0, sw)

        # Real 2 Mbps ESB device on channel 76 alongside the 20 MHz Wi-Fi burst.
        esb_only = base.copy()
        addr = bytes.fromhex('de12ad34be')
        for idx, t_s in enumerate([0.006, 0.010]):
            bits = esb_frame_bits(addr, b'real-esb!', pid=idx, no_ack=0, crc_len=2, enhanced=True)
            iq = gfsk_modulate(bits, fs, 2_000_000)
            mix_into_scene(esb_only, iq, t_s, fs, 76, lo, amp=0.18)

        esb_path = self.tmp / 'esb_only.iq'
        esb_path.write_bytes(pack_raw14(esb_only))
        se = json.loads(run_esb('--replay', str(esb_path), '--rate', '160', '--lo', str(int(lo))).stdout)

        coex = esb_only.copy()
        coex[start:start + wifi_n] += wifi_iq
        coex_path = self.tmp / 'wifi_coex.iq'
        coex_path.write_bytes(pack_raw14(coex))
        res = run_esb('--replay', str(coex_path), '--rate', '160', '--lo', str(int(lo)))
        self.assertEqual(res.returncode, 0, res.stderr)
        s = json.loads(res.stdout)
        self.assertEqual(s['packets'], 2, s)
        self.assertEqual(s['devices_confirmed'], 1, s)
        self.assertEqual(s['bursts'], se['bursts'], s)

    def test_capture_rates_80_and_40_msps_exact_8msps_ddc(self):
        """Cascaded half-band + 5:4 polyphase DDC produces exact 8.0 Msps at 80 and 40 Msps too."""
        addr = bytes.fromhex('c0ffee1234')
        pay = b'multi-rate'
        for fs_mhz, lo in [(80, 2440.5e6), (40, 2440.5e6)]:
            with self.subTest(fs_mhz=fs_mhz):
                fs = fs_mhz * 1e6
                scene = self.make_scene(dur_s=0.015, fs=fs)
                for idx, ch in enumerate([35, 45]):
                    bits = esb_frame_bits(addr, pay, pid=idx, no_ack=0, crc_len=2, enhanced=True)
                    iq = gfsk_modulate(bits, fs, 1_000_000)
                    mix_into_scene(scene, iq, 0.002 + idx * 0.004, fs, ch, lo, amp=0.18)
                iq_path = self.tmp / f'r{fs_mhz}.iq'
                iq_path.write_bytes(pack_raw14(scene))
                res = run_esb('--replay', str(iq_path), '--rate', str(fs_mhz), '--lo', str(int(lo)))
                self.assertEqual(res.returncode, 0, res.stderr)
                s = json.loads(res.stdout)
                self.assertEqual(s['devices_confirmed'], 1, s)
                self.assertEqual(s['packets'], 2, s)

    def test_hopping_two_hit_confirmation_and_payload_modes(self):
        """Hopping device across 4 channels is confirmed; single-hit device stays unconfirmed;
        payloads are included by default and stripped cleanly with --no-payloads."""
        fs, lo = 160e6, 2462.5e6
        scene = self.make_scene(dur_s=0.025, fs=fs)
        secret = b'TOP-SECRET-12345'
        dev_a = bytes.fromhex('aa11bb22cc')
        dev_b = bytes.fromhex('9988776655')

        for i, ch in enumerate([10, 35, 62, 95]):
            bits = esb_frame_bits(dev_a, secret, pid=i & 3, crc_len=2, enhanced=True)
            mix_into_scene(scene, gfsk_modulate(bits, fs, 2_000_000), 0.002 + i * 0.004, fs, ch, lo, 0.16)
        # Single-hit device B
        bits_b = esb_frame_bits(dev_b, secret, pid=0, crc_len=2, enhanced=True)
        mix_into_scene(scene, gfsk_modulate(bits_b, fs, 2_000_000), 0.020, fs, 50, lo, 0.16)

        iq_path = self.tmp / 'hop.iq'
        pcap_def = self.tmp / 'hop_def.pcap'
        json_def = self.tmp / 'hop_def.json'
        pcap_strip = self.tmp / 'hop_strip.pcap'
        json_strip = self.tmp / 'hop_strip.json'
        iq_path.write_bytes(pack_raw14(scene))

        # 1. Default mode: payloads INCLUDED in PCAP and JSON
        res = run_esb('--replay', str(iq_path), '--write', str(pcap_def), '--write-json', str(json_def))
        self.assertEqual(res.returncode, 0, res.stderr)
        s = json.loads(res.stdout)
        self.assertEqual(s['packets'], 5)
        self.assertEqual(s['devices_total'], 2)
        self.assertEqual(s['devices_confirmed'], 1)

        jdata = json.loads(json_def.read_text())
        self.assertEqual(len(jdata['devices']), 1)
        dev = jdata['devices'][0]
        self.assertEqual(dev['addr'], dev_a.hex())
        self.assertEqual(sorted(dev['channels']), [10, 35, 62, 95])
        self.assertEqual(dev['last_payload'], secret.hex())
        recs_def = parse_pcap(pcap_def.read_bytes())
        self.assertEqual(len(recs_def), 5)
        for r in recs_def:
            self.assertEqual(r['incl_len'], 18 + len(secret))
            self.assertEqual(r['payload'], secret.hex())

        # 2. Explicit --no-payloads: payloads STRIPPED while orig_len preserves over-the-air length
        res2 = run_esb('--replay', str(iq_path), '--no-payloads',
                       '--write', str(pcap_strip), '--write-json', str(json_strip))
        self.assertEqual(res2.returncode, 0, res2.stderr)
        dev2 = json.loads(json_strip.read_text())['devices'][0]
        self.assertNotIn('last_payload', dev2)
        self.assertNotIn(secret.hex(), json_strip.read_text())
        recs_strip = parse_pcap(pcap_strip.read_bytes())
        self.assertEqual(len(recs_strip), 5)
        for r in recs_strip:
            self.assertEqual(r['incl_len'], 18)
            self.assertEqual(r['orig_len'], 18 + len(secret))
            self.assertEqual(r['payload'], '')

    def test_real_xn297_standard_enhanced_legacy_and_crc8(self):
        """Real XN297 (0x71 0x0F 0x55 preamble, standard no-PCF + enhanced 9-bit PCF,
        plus custom crc_init/xorout clone), Legacy ShockBurst, and CRC-8."""
        fs, lo = 160e6, 2462.5e6

        # Part A: Standard XN297 + Enhanced XN297 (default init 0xB5D2) + Legacy + CRC-8
        scene = self.make_scene(dur_s=0.03, fs=fs)
        addr_xn_std = bytes.fromhex('cc8c741234')
        pay_xn_std = bytes.fromhex('0102030405060708')
        addr_xn_enh = bytes.fromhex('d1d2d3d4d5')
        pay_xn_enh = bytes.fromhex('a1a2a3a4a5a6')
        addr_leg = bytes.fromhex('f0e1d2c3b4')
        pay_leg = bytes.fromhex('1020304050607080')
        addr_c8 = bytes.fromhex('3344556677')
        pay_c8 = b'crc8!'

        for i in range(3):
            b1 = xn297_frame_bits(addr_xn_std, pay_xn_std, enhanced=False)
            mix_into_scene(scene, gfsk_modulate(b1, fs, 1_000_000), 0.002 + i * 0.002, fs, 20, lo, 0.16)
            b2 = xn297_frame_bits(addr_xn_enh, pay_xn_enh, enhanced=True, pid=i & 3, no_ack=1)
            mix_into_scene(scene, gfsk_modulate(b2, fs, 1_000_000), 0.010 + i * 0.002, fs, 30, lo, 0.16)
            b3 = esb_frame_bits(addr_leg, pay_leg, crc_len=2, enhanced=False)
            mix_into_scene(scene, gfsk_modulate(b3, fs, 1_000_000), 0.017 + i * 0.002, fs, 40, lo, 0.16)
            b4 = esb_frame_bits(addr_c8, pay_c8, pid=i & 3, crc_len=1, enhanced=True)
            mix_into_scene(scene, gfsk_modulate(b4, fs, 2_000_000), 0.024 + i * 0.0015, fs, 50, lo, 0.16)

        iq_path = self.tmp / 'proto.iq'
        json_path = self.tmp / 'proto.json'
        iq_path.write_bytes(pack_raw14(scene))

        res = run_esb('--replay', str(iq_path), '--xn297', '--legacy', '--crc8',
                      '--payloads', '--write-json', str(json_path))
        self.assertEqual(res.returncode, 0, res.stderr)
        devs = {(d['addr'], d['kind']): d for d in json.loads(json_path.read_text())['devices']}
        self.assertIn((addr_xn_std.hex(), 'xn297'), devs)
        self.assertEqual(devs[(addr_xn_std.hex(), 'xn297')]['last_payload'], pay_xn_std.hex())
        self.assertIn((addr_xn_enh.hex(), 'xn297_esb'), devs)
        self.assertEqual(devs[(addr_xn_enh.hex(), 'xn297_esb')]['last_payload'], pay_xn_enh.hex())
        self.assertIn((addr_leg.hex(), 'legacy'), devs)
        self.assertEqual(devs[(addr_leg.hex(), 'legacy')]['last_payload'], pay_leg.hex())
        self.assertIn((addr_c8.hex(), 'esb'), devs)
        self.assertEqual(devs[(addr_c8.hex(), 'esb')]['crc_len'], 1)
        self.assertEqual(devs[(addr_c8.hex(), 'esb')]['last_payload'], pay_c8.hex())

        # Part B: Vendor clone XN297 with custom crc_init=0x1D0F and xorout=0x5A3C
        scene2 = self.make_scene(dur_s=0.015, fs=fs)
        addr_clone = bytes.fromhex('55aa123456')
        pay_clone = bytes.fromhex('cafebabe11223344')
        for i in range(3):
            bc = xn297_frame_bits(addr_clone, pay_clone, crc_init=0x1D0F, crc_xorout=0x5A3C, enhanced=False)
            mix_into_scene(scene2, gfsk_modulate(bc, fs, 1_000_000), 0.002 + i * 0.003, fs, 25, lo, 0.16)
        iq2 = self.tmp / 'clone.iq'
        j2 = self.tmp / 'clone.json'
        iq2.write_bytes(pack_raw14(scene2))
        res2 = run_esb('--replay', str(iq2), '--xn297-crc-init', '0x1D0F', '--xn297-xorout', '0x5A3C',
                       '--payloads', '--write-json', str(j2))
        self.assertEqual(res2.returncode, 0, res2.stderr)
        devs2 = json.loads(j2.read_text())['devices']
        self.assertEqual(len(devs2), 1)
        self.assertEqual(devs2[0]['addr'], addr_clone.hex())
        self.assertEqual(devs2[0]['last_payload'], pay_clone.hex())

    def test_adjacent_channel_rejection_and_iq_image_suppression(self):
        """Two simultaneous 1 Mbps bursts 2 MHz apart both decode cleanly (selectivity),
        while a -20 dB IQ mirror image is rejected cleanly."""
        fs, lo = 160e6, 2462.5e6
        scene = self.make_scene(dur_s=0.02, fs=fs)
        a1 = bytes.fromhex('1234567890')
        a2 = bytes.fromhex('fedcba9876')
        for i in range(2):
            b1 = esb_frame_bits(a1, b'chan-40!', pid=i)
            b2 = esb_frame_bits(a2, b'chan-42!', pid=i)
            t = 0.003 + i * 0.006
            mix_into_scene(scene, gfsk_modulate(b1, fs, 1_000_000), t, fs, 40, lo, 0.16)
            mix_into_scene(scene, gfsk_modulate(b2, fs, 1_000_000), t, fs, 42, lo, 0.16)

        # Inject a strong burst on ch 20 (LO - 42.5 MHz) with -20 dB conjugate IQ image at LO + 42.5 MHz (ch 105)
        a3 = bytes.fromhex('deadbeef01')
        strong = np.zeros_like(scene)
        for i in range(2):
            b3 = esb_frame_bits(a3, b'strong-sig', pid=i)
            mix_into_scene(strong, gfsk_modulate(b3, fs, 2_000_000), 0.013 + i * 0.0025, fs, 20, lo, 0.35)
        scene += strong + 0.10 * np.conj(strong)  # -20 dB IQ imbalance image on ch 105!

        iq_path = self.tmp / 'adj.iq'
        j_path = self.tmp / 'adj.json'
        iq_path.write_bytes(pack_raw14(scene))
        res = run_esb('--replay', str(iq_path), '--write-json', str(j_path))
        self.assertEqual(res.returncode, 0, res.stderr)
        s = json.loads(res.stdout)
        self.assertGreater(s['images'], 0, 'IQ image suppressor should fire on -20 dB mirror')
        devs = {d['addr']: d for d in json.loads(j_path.read_text())['devices']}
        self.assertEqual(set(devs.keys()), {a1.hex(), a2.hex(), a3.hex()})
        self.assertEqual(devs[a3.hex()]['channels'], [20])

    def test_continuous_legacy_32byte_video_and_zero_byte_acks(self):
        """Back-to-back 32-byte raw ShockBurst (no-PCF, flags=0x11) packets with non-integer
        161.25 us spacing crossing a max_us burst split all decode cleanly without duplicates,
        and 0-byte 5-byte-address ShockBurst ACKs decode as 5B plen=0 (never 4B plen=1)."""
        fs, lo = 160e6, 2462.5e6
        scene = self.make_scene(dur_s=0.014, fs=fs)
        addrs = [bytes.fromhex(h) for h in ('5695a9a9cc', '5695a9a9cd', '5695a9a9ce', '5695a9a9cf')]
        # 12 back-to-back 32B legacy video packets at 163.25 us spacing (exact +0.5 bit fractional
        # inter-packet phase jump, ~1.96 ms continuous stream) crossing a 1000 us max_burst_us split!
        t0 = 0.003
        for i in range(12):
            addr = addrs[i % 4]
            pay = bytes([(0x80 + i) & 0xFF] + [((i * 37 + k * 13) & 0xFF) for k in range(31)])
            bits = esb_frame_bits(addr, pay, crc_len=2, enhanced=False)
            mix_into_scene(scene, gfsk_modulate(bits, fs, 2_000_000), t0 + i * 0.00016325, fs, 54, lo, 0.16)
        # 4 zero-byte 5B-address legacy ShockBurst ACKs
        for i in range(4):
            bits = esb_frame_bits(addrs[i], b'', crc_len=2, enhanced=False)
            mix_into_scene(scene, gfsk_modulate(bits, fs, 2_000_000), 0.008 + i * 0.0008, fs, 54, lo, 0.16)

        iq_path = self.tmp / 'vid.iq'
        pcap_path = self.tmp / 'vid.pcap'
        iq_path.write_bytes(pack_raw14(scene))

        res = run_esb('--replay', str(iq_path), '--legacy', '--max-burst-us', '1000', '--write', str(pcap_path))
        self.assertEqual(res.returncode, 0, res.stderr)
        recs = parse_pcap(pcap_path.read_bytes())
        vid = [r for r in recs if r['flags'] == 0x11 and r['addr_len'] == 5 and r['payload_len'] == 32]
        acks = [r for r in recs if r['flags'] == 0x11 and r['addr_len'] == 5 and r['payload_len'] == 0]
        bogus_4b = [r for r in recs if r['addr_len'] == 4 and r['addr'] == '5695a9a9']
        self.assertEqual(len(vid), 12, f'expected all 12 back-to-back 32B video packets, got {len(vid)}: {vid}')
        self.assertEqual([int(r['payload'][:2], 16) for r in sorted(vid, key=lambda x: x['ts_ns'])],
                         [0x80 + i for i in range(12)])
        self.assertEqual(len(acks), 4, f'expected 4 5B zero-byte legacy ACKs, got {acks}')
        self.assertEqual(len(bogus_4b), 0, f'0-byte ACKs leaked into 4B plen=1: {bogus_4b}')

    def test_extended_9bit_257bit_video_zero_50pct_loss(self):
        """257-bit frames ([5B addr | 1 (1b) | seq8 (8b) | 31B payload | CRC-16(297b)]) must
        decode 100% cleanly as flags=0x33 (esb9) with payload=[seq8, 31B] — eliminating the
        exact 50% CRC-16-CCITT loss when mis-checked as 256-bit Legacy ShockBurst."""
        fs, lo = 160e6, 2462.5e6
        scene = self.make_scene(dur_s=0.014, fs=fs)
        addrs = [bytes.fromhex(h) for h in ('5695a9a9cc', '5695a9a9cd', '5695a9a9ce', '5695a9a9cf')]
        expected = []
        t0 = 0.003
        for i in range(20):
            addr = addrs[i % 4]
            seq8 = (0xA0 + i) & 0xFF
            data31 = bytes([((i * 53 + k * 19 + 7) & 0xFF) for k in range(30)] + [0xFF if (i & 1) else 0x00])
            expected.append((addr.hex(), bytes([seq8]) + data31))
            preamble = 0xAA if (addr[0] & 0x80) else 0x55
            body = bytes_to_bits_msb(addr) + [1] + bytes_to_bits_msb(bytes([seq8]) + data31)
            assert len(body) == 40 + 257
            c = crc16_esb(body)
            bits = bytes_to_bits_msb(bytes([preamble])) + body + [(c >> b) & 1 for b in range(15, -1, -1)]
            mix_into_scene(scene, gfsk_modulate(bits, fs, 2_000_000), t0 + i * 0.000164, fs, 54, lo, 0.16)

        iq_path = self.tmp / 'ext9.iq'
        pcap_path = self.tmp / 'ext9.pcap'
        iq_path.write_bytes(pack_raw14(scene))

        res = run_esb('--replay', str(iq_path), '--legacy', '--workers', '3', '--max-burst-us', '1000',
                      '--write', str(pcap_path))
        self.assertEqual(res.returncode, 0, res.stderr)
        recs = parse_pcap(pcap_path.read_bytes())
        # Verify strict non-decreasing PCAP timestamp order across parallel workers!
        for i in range(1, len(recs)):
            self.assertGreaterEqual(recs[i]['ts_ns'], recs[i - 1]['ts_ns'],
                                    f'out-of-order PCAP timestamps at idx {i}: {recs[i-1]["ts_ns"]} -> {recs[i]["ts_ns"]}')
        ext9 = [r for r in recs if r['flags'] == 0x33]
        leaked_11 = [r for r in recs if r['flags'] == 0x11]
        self.assertEqual(len(ext9), 20, f'expected 20/20 257-bit packets (no 50% loss), got {len(ext9)}')
        self.assertEqual(len(leaked_11), 0, f'257-bit packets leaked to flags=0x11: {leaked_11}')
        for got, (exp_addr, exp_pay) in zip(ext9, expected):
            self.assertEqual(got['addr'], exp_addr)
            self.assertEqual(got['payload_len'], 32)
            self.assertEqual(got['payload'], exp_pay.hex())

    def test_preamble_shift_ghosts_suppressed_from_pcap_and_devices(self):
        """Preamble-shifted ghosts (>>1..7 and <<1, 3B and 5B, exact and 1-bit-flipped) of an
        active confirmed device must be suppressed from both PCAP output and /api/devices,
        while legitimate sibling pipes (same 4B prefix, different LSB) pass untouched."""
        fs, lo = 160e6, 2462.5e6
        scene = self.make_scene(dur_s=0.025, fs=fs)
        real_cc = bytes.fromhex('5695a9a9cc')
        real_cd = bytes.fromhex('5695a9a9cd')
        ghosts = [
            bytes.fromhex('ab4a54d4e6'),  # >>1 + 1-bit flip (0xd4 -> 0x54)
            bytes.fromhex('ab4ad4d4e6'),  # exact >>1 into 0x55 preamble
            bytes.fromhex('55a56a6a73'),  # exact >>2 into 0x55 preamble
            bytes.fromhex('55a56a'),      # 3-byte truncated >>2
            bytes.fromhex('aad2b5'),      # 3-byte truncated >>3
            bytes.fromhex('aab4ad'),      # 3-byte truncated >>5
            bytes.fromhex('ad2b53539d'),  # <<1 shifted past bit 0
        ]
        # 22 real packets on 56:95:a9:a9:cc in a continuous burst (establishes confirmed parent
        # deterministically before later bursts run)
        t = 0.0025
        for i in range(22):
            pay = bytes([0x14, i & 0xFF, 0x22, 0x33, 0x44, 0x55])
            bits = esb_frame_bits(real_cc, pay, pid=i & 3, crc_len=2, enhanced=True)
            mix_into_scene(scene, gfsk_modulate(bits, fs, 2_000_000), t, fs, 45, lo, 0.16)
            t += 0.00012
        # 2 real sibling pipe packets on 56:95:a9:a9:cd (must NOT be suppressed by s==8!)
        t += 0.0010
        for i in range(2):
            pay = bytes([0x14, 0x80 + i, 0x66, 0x77, 0x88, 0x99])
            bits = esb_frame_bits(real_cd, pay, pid=i & 3, crc_len=2, enhanced=True)
            mix_into_scene(scene, gfsk_modulate(bits, fs, 2_000_000), t, fs, 45, lo, 0.16)
            t += 0.0005
        # Synthetic valid-CRC-16 ghost packets matching all 7 preamble-shift shadow forms
        t += 0.0005
        for i, ga in enumerate(ghosts):
            pay = bytes([0xA0 + i, 0x11, 0x22, 0x33, 0x44, 0x55])
            bits = esb_frame_bits(ga, pay, pid=i & 3, crc_len=2, enhanced=True)
            mix_into_scene(scene, gfsk_modulate(bits, fs, 2_000_000), t, fs, 45, lo, 0.16)
            t += 0.0006

        iq_path = self.tmp / 'ghosts.iq'
        pcap_path = self.tmp / 'ghosts.pcap'
        json_path = self.tmp / 'ghosts.json'
        iq_path.write_bytes(pack_raw14(scene))

        res = run_esb('--replay', str(iq_path), '--legacy', '--workers', '1',
                      '--write', str(pcap_path), '--write-json', str(json_path))
        self.assertEqual(res.returncode, 0, res.stderr)
        summary = json.loads(res.stdout)
        recs = parse_pcap(pcap_path.read_bytes())
        devs = json.loads(json_path.read_text())['devices']

        ghost_hex = {g.hex() for g in ghosts}
        leaked_pcap = [r for r in recs if r['addr'] in ghost_hex]
        self.assertEqual(len(leaked_pcap), 0, f'preamble-shift ghosts leaked into PCAP: {leaked_pcap}')
        self.assertEqual(sum(1 for r in recs if r['addr'] == real_cc.hex()), 22)
        self.assertEqual(sum(1 for r in recs if r['addr'] == real_cd.hex()), 2,
                         'sibling pipe 56:95:a9:a9:cd was falsely suppressed!')
        self.assertEqual({d['addr'] for d in devs}, {real_cc.hex(), real_cd.hex()}, devs)
        self.assertEqual(summary['devices_total'], 2, summary)
        self.assertEqual(summary['devices_confirmed'], 2, summary)

    def test_pure_noise_zero_false_positives(self):
        scene = self.make_scene(dur_s=0.05, fs=160e6, noise_amp=0.01, seed=99)
        iq_path = self.tmp / 'noise.iq'
        iq_path.write_bytes(pack_raw14(scene))
        res = run_esb('--replay', str(iq_path), '--xn297', '--legacy', '--crc8')
        self.assertEqual(res.returncode, 0, res.stderr)
        s = json.loads(res.stdout)
        self.assertEqual(s['packets'], 0, s)
        self.assertEqual(s['devices_confirmed'], 0, s)

    def test_ci16_cf32_gps_and_gain_steps(self):
        """Replay works with --ci16 and --cf32 formats, attaches GPS fixes, and applies --gain-steps."""
        fs, lo = 160e6, 2462.5e6
        scene = self.make_scene(dur_s=0.02, fs=fs)
        addr = bytes.fromhex('4455667788')
        for i in range(2):
            bits = esb_frame_bits(addr, b'gps+gain', pid=i)
            mix_into_scene(scene, gfsk_modulate(bits, fs, 2_000_000), 0.003 + i * 0.010, fs, 60, lo, 0.16)

        nmea = self.tmp / 'gps.nmea'
        nmea.write_text(
            '$GPRMC,120000.00,A,3746.5000,N,12225.1000,W,0.0,0.0,261126,,,A*7E\r\n'
            '$GPGGA,120000.00,3746.5000,N,12225.1000,W,1,08,0.9,12.5,M,0.0,M,,*5E\r\n'
        )
        # Recompute exact NMEA checksums so minmea accepts them
        def nmea_line(body):
            ck = 0
            for ch in body:
                ck ^= ord(ch)
            return f'${body}*{ck:02X}\r\n'

        nmea.write_text(
            nmea_line('GPRMC,120000.00,A,3746.5000,N,12225.1000,W,0.0,0.0,261126,,,A') +
            nmea_line('GPGGA,120000.00,3746.5000,N,12225.1000,W,1,08,0.9,12.5,M,0.0,M,,')
        )

        for flag, data in [('--ci16', pack_ci16(scene)), ('--cf32', pack_cf32(scene))]:
            with self.subTest(fmt=flag):
                path = self.tmp / f's{flag[2:]}.iq'
                jpath = self.tmp / f's{flag[2:]}.json'
                path.write_bytes(data)
                res = run_esb('--replay', str(path), flag, '--gps', str(nmea),
                              '--gain-steps', '0:0,0.008:11.4', '--write-json', str(jpath))
                self.assertEqual(res.returncode, 0, res.stderr)
                s = json.loads(res.stdout)
                self.assertEqual(s['packets'], 2, s)
                self.assertEqual(s['located'], 2, s)
                devs = json.loads(jpath.read_text())['devices']
                self.assertEqual(len(devs), 1)
                self.assertIn('rx_gps', devs[0])
                self.assertAlmostEqual(devs[0]['rx_gps']['lat'], 37.775, places=3)
                self.assertIn('rssi_dbm', devs[0])
                # 2nd packet fell after the 0.008s +11.4 dB gain step with constant ADC floor -> ~-83.6 dBm
                self.assertAlmostEqual(devs[0]['noise_dbm'], -83.6, places=0)

        # Front-end attenuation drops ambient noise by 11.4 dB -> noise_dbm stays ~-95 dBm (no false inflation)
        atten = self.make_scene(dur_s=0.028, fs=fs, noise_amp=0.004, seed=43)
        split = int(round(0.006 * fs))
        atten[split:] *= 10.0 ** (-11.4 / 20.0)
        mix_into_scene(atten, gfsk_modulate(esb_frame_bits(addr, b'gps+gain', pid=0), fs, 2_000_000),
                       0.003, fs, 60, lo, 0.16)
        mix_into_scene(atten, gfsk_modulate(esb_frame_bits(addr, b'gps+gain', pid=1), fs, 2_000_000),
                       0.022, fs, 60, lo, 0.16)
        apath = self.tmp / 'atten.iq'
        ajpath = self.tmp / 'atten.json'
        apath.write_bytes(pack_raw14(atten))
        res_a = run_esb('--replay', str(apath), '--gain-steps', '0:0,0.006:11.4', '--write-json', str(ajpath))
        self.assertEqual(res_a.returncode, 0, res_a.stderr)
        da = json.loads(ajpath.read_text())['devices'][0]
        self.assertLess(da['noise_dbm'], -93.0, f'front-end attenuated noise falsely inflated: {da}')


# ---- 3. Live Dual-Endpoint Server Tests (PCAP-over-IP 57014 + HTTP/SSE 57015) ---------------

@unittest.skipIf(np is None, 'needs numpy')
@unittest.skipUnless(ESB_BIN.is_file(), f'build {ESB_BIN} first (uv run services/esb/build.py host)')
class LiveServerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-esb-srv-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def test_dual_pcap_over_ip_and_http_sse_and_control(self):
        fs, lo = 160e6, 2462.5e6
        rng = np.random.default_rng(7)
        n = ((int(round(0.02 * fs)) + 2047) // 2048) * 2048
        scene = (0.004 / np.sqrt(2.0)) * (rng.standard_normal(n) + 1j * rng.standard_normal(n)).astype(np.complex64)
        addr = bytes.fromhex('babe001122')
        for i in range(3):
            bits = esb_frame_bits(addr, b'live-stream', pid=i)
            mix_into_scene(scene, gfsk_modulate(bits, fs, 2_000_000), 0.003 + i * 0.005, fs, 30 + i * 5, lo, 0.16)
        iq_path = self.tmp / 'live.iq'
        iq_path.write_bytes(pack_raw14(scene))

        pcap_port = free_port()
        http_port = free_port()
        pcap_unix = str(self.tmp / 'esb.sock')
        proc = subprocess.Popen(
            [str(ESB_BIN), '--replay', str(iq_path), '--serve-clients', '3',
             '--listen', '127.0.0.1', '--port', str(pcap_port), '--pcap-unix', pcap_unix,
             '--http-port', str(http_port)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            # Wait for HTTP server to come up
            deadline = time.monotonic() + 5.0
            while time.monotonic() < deadline:
                try:
                    c = http.client.HTTPConnection('127.0.0.1', http_port, timeout=1)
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

            self.assertIn(b'w1700k-esbd', html)
            self.assertNotIn(b'Live Packet Stream', html)
            self.assertNotIn(b"EventSource('/events')", html)

            # Test /api/status, /api/devices, /api/control (GET, POST 200, POST 400, POST 413)
            c = http.client.HTTPConnection('127.0.0.1', http_port, timeout=2)
            c.request('GET', '/api/status')
            r = c.getresponse()
            st = json.loads(r.read())
            self.assertEqual(r.status, 200)
            self.assertIn('pcap_listen', st)
            c.close()

            c = http.client.HTTPConnection('127.0.0.1', http_port, timeout=2)
            c.request('GET', '/api/devices')
            r = c.getresponse()
            dv = json.loads(r.read())
            self.assertEqual(r.status, 200)
            self.assertIn('devices', dv)
            c.close()

            c = http.client.HTTPConnection('127.0.0.1', http_port, timeout=2)
            c.request('POST', '/api/control', body='{"xn297":true,"payloads":true}',
                      headers={'Content-Type': 'application/json'})
            r = c.getresponse()
            ctrl = json.loads(r.read())
            self.assertEqual(r.status, 200)
            self.assertTrue(ctrl['xn297'] and ctrl['payloads'])
            c.close()

            c = http.client.HTTPConnection('127.0.0.1', http_port, timeout=2)
            c.request('POST', '/api/control', body='{"gain":"invalid"}',
                      headers={'Content-Type': 'application/json'})
            r = c.getresponse()
            r.read()
            self.assertEqual(r.status, 400)
            c.close()

            c = http.client.HTTPConnection('127.0.0.1', http_port, timeout=2)
            c.request('POST', '/api/control', body='x' * 5000,
                      headers={'Content-Type': 'application/json'})
            r = c.getresponse()
            r.read()
            self.assertEqual(r.status, 413)
            c.close()

            with socket.create_connection(('127.0.0.1', http_port), timeout=2) as s:
                s.sendall(b'POST /api/control HTTP/1.1\r\nHost: localhost\r\nContent-Length: -5\r\n\r\n')
                self.assertIn(b'400 Bad Request', s.recv(512))

            # Now attach TCP PCAP, AF_UNIX PCAP, and SSE clients (satisfying --serve-clients 3)
            pcap_chunks = []
            unix_chunks = []
            sse_chunks = []

            def read_pcap():
                with socket.create_connection(('127.0.0.1', pcap_port), timeout=10) as s:
                    while True:
                        d = s.recv(4096)
                        if not d:
                            break
                        pcap_chunks.append(d)

            def read_unix():
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                    s.settimeout(10)
                    s.connect(pcap_unix)
                    while True:
                        d = s.recv(4096)
                        if not d:
                            break
                        unix_chunks.append(d)

            def read_sse():
                with socket.create_connection(('127.0.0.1', http_port), timeout=10) as s:
                    s.sendall(b'GET /events HTTP/1.1\r\nHost: localhost\r\n\r\n')
                    while True:
                        d = s.recv(4096)
                        if not d:
                            break
                        sse_chunks.append(d)

            t1 = threading.Thread(target=read_pcap)
            t2 = threading.Thread(target=read_unix)
            t3 = threading.Thread(target=read_sse)
            t1.start()
            t2.start()
            t3.start()
            out, err = proc.communicate(timeout=30)
            t1.join(timeout=5)
            t2.join(timeout=5)
            t3.join(timeout=5)
            self.assertEqual(proc.returncode, 0, err)

            pcap_data = b''.join(pcap_chunks)
            recs = parse_pcap(pcap_data)
            self.assertEqual(len(recs), 3)
            # We toggled payloads=true via /api/control before streaming!
            self.assertEqual(recs[0]['payload'], b'live-stream'.hex())
            unix_recs = parse_pcap(b''.join(unix_chunks))
            self.assertEqual(len(unix_recs), 3)
            self.assertEqual(unix_recs[0]['payload'], b'live-stream'.hex())

            sse_text = b''.join(sse_chunks).decode('utf-8', errors='replace')
            events = [json.loads(line[6:]) for line in sse_text.splitlines() if line.startswith('data: ')]
            self.assertEqual(len(events), 3)
            self.assertEqual(events[0]['addr'], addr.hex())
            self.assertEqual(events[0]['payload'], b'live-stream'.hex())
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


# ---- 4. Source Hygiene, CLI Validation & Error Handling -------------------------------------

@unittest.skipUnless(ESB_BIN.is_file(), f'build {ESB_BIN} first (uv run services/esb/build.py host)')
class SourceAndCliTest(unittest.TestCase):
    def test_no_unsafe_snprintf_accumulation_in_esb_sources(self):
        for path in sorted(ESB_SRC.glob('*.c')):
            text = path.read_text()
            self.assertNotRegex(text, r'\+=\s*snprintf\s*\(', f'unsafe += snprintf in {path.name}')

    def test_strict_cli_validation(self):
        bad_invocations = [
            ['--rate', '100'],
            ['--lo', '2462.55e6'],
            ['--channels', '200'],
            ['--channels', '10-5'],
            ['--channels', '10,'],
            ['--rates', '500K'],
            ['--rates', '2M,'],
            ['--port', '57014', '--http-port', '57014'],
            ['--xn297-crc-init', 'zzzz'],
            ['--gain', '5,0'],
            ['--filter', '100'],
            ['--gps-baud', '9600'],
            ['--workers', '0'],
            ['--listen', 'not-an-ip'],
            ['--gain-steps', '0:0'],  # rejected without --replay
        ]
        for args in bad_invocations:
            with self.subTest(args=args):
                res = run_esb(*args)
                self.assertEqual(res.returncode, 2, f'{args}: got rc={res.returncode}, stderr={res.stderr}')

    @unittest.skipUnless(Path('/dev/full').exists(), 'needs /dev/full')
    def test_disk_full_write_error_returns_nonzero(self):
        with tempfile.TemporaryDirectory() as tmp:
            iq = Path(tmp) / 'empty.iq'
            iq.write_bytes(b'\x00' * (2048 * 4 * 4))
            res = run_esb('--replay', str(iq), '--write', '/dev/full')
            self.assertEqual(res.returncode, 1, res.stderr)

    def test_wireshark_lua_dissector_present_and_valid(self):
        lua = ROOT / 'services/esb/tools/esb.lua'
        self.assertTrue(lua.is_file())
        text = lua.read_text()
        self.assertIn('wtap_encap.USER0', text)
        self.assertIn('esb.rssi_is_dbm', text)


# ---- 5. Unit Scripts, Coexistence & Rootfs Integration --------------------------------------

class UnitCoexistenceTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-esb-unit-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def _run_sh(self, script, *args, env_extra=None):
        env = dict(os.environ)
        if env_extra:
            env.update(env_extra)
        return subprocess.run(['sh', str(script), *args], capture_output=True, text=True, env=env)

    def test_esb_args_and_config_flags(self):
        conf = self.tmp / 'esb.conf'
        net = self.tmp / 'network.conf'
        net.write_text('EXPORT_ADDRESS=10.77.0.1/24\n')
        conf.write_text('ESB_PAYLOADS=0\nESB_FILTER=320\nESB_XN297=1\nESB_XN297_CRC_INIT=0xB5D2\nESB_GPS=0\n')
        res = self._run_sh(ESB_SCRIPT, 'args', env_extra={
            'W1700K_ESB_CONF': str(conf),
            'W1700K_NETWORK_CONF': str(net),
        })
        self.assertEqual(res.returncode, 0, res.stderr)
        lines = res.stdout.splitlines()
        self.assertIn('57014', lines)
        self.assertIn('57015', lines)
        self.assertIn('2462.5e6', lines)
        self.assertIn('--filter', lines)
        self.assertIn('320', lines)
        self.assertIn('--no-payloads', lines)
        self.assertIn('--xn297', lines)
        self.assertIn('--xn297-crc-init', lines)

    def test_three_way_mutual_exclusion(self):
        """Starting any of w1700k-esb, w1700k-elrs, or w1700k-sniffer stops the other two."""
        log = self.tmp / 'stops.log'
        stubs = {}
        for name in ('sniffer', 'elrs', 'esb'):
            p = self.tmp / f'stub-{name}'
            p.write_text(f'#!/bin/sh\necho "{name}:$*" >> "{log}"\n')
            p.chmod(0o755)
            stubs[name] = str(p)

        env = {
            'W1700K_SNIFFER': stubs['sniffer'],
            'W1700K_ELRS': stubs['elrs'],
            'W1700K_ESB': stubs['esb'],
            'W1700K_ESB_RUN': str(self.tmp / 'run-esb'),
            'W1700K_ELRS_RUN': str(self.tmp / 'run-elrs'),
            'W1700K_SNIFFER_RUN': str(self.tmp / 'run-sniffer'),
        }

        self.assertEqual(self._run_sh(ESB_SCRIPT, 'start', env_extra=env).returncode, 0)
        self.assertEqual(log.read_text().splitlines(), ['sniffer:stop', 'elrs:stop'])
        log.write_text('')

        if ELRS_SCRIPT.is_file():
            self.assertEqual(self._run_sh(ELRS_SCRIPT, 'start', env_extra=env).returncode, 0)
            self.assertEqual(log.read_text().splitlines(), ['sniffer:stop', 'esb:stop'])
            log.write_text('')

        self.assertEqual(self._run_sh(SNIFFER_SCRIPT, 'start', env_extra=env).returncode, 0)
        self.assertEqual(log.read_text().splitlines(), ['elrs:stop', 'esb:stop'])

    def test_platform_integration_wiring(self):
        inittab = (ROOT / 'platform/rootfs/overlay/etc/inittab').read_text()
        self.assertIn('::respawn:/usr/sbin/w1700k-esb run', inittab)
        radio_py = (ROOT / 'host/w1700k/radio.py').read_text()
        self.assertIn("ESB = '/usr/sbin/w1700k-esb'", radio_py)
        self.assertIn('if [ -x {ESB} ]; then {ESB} stop; fi', radio_py)
        rootfs_py = (ROOT / 'platform/rootfs/build.py').read_text()
        self.assertIn("ESB = ROOT / 'services/esb/build/unit/w1700k-esbd'", rootfs_py)

    def test_static_aarch64_unit_binary_smoke(self):
        cross = shutil.which('aarch64-linux-gnu-gcc')
        qemu = shutil.which('qemu-aarch64')
        if not cross or not qemu:
            self.skipTest('needs aarch64-linux-gnu-gcc and qemu-aarch64 to verify unit binary')
        env = dict(os.environ, CROSS_COMPILE='aarch64-linux-gnu-')
        res = subprocess.run([sys.executable, str(ROOT / 'services/esb/build.py'), 'unit'],
                             capture_output=True, text=True, env=env)
        self.assertEqual(res.returncode, 0, res.stderr)
        unit_bin = ROOT / 'services/esb/build/unit/w1700k-esbd'
        self.assertTrue(unit_bin.is_file())
        run = subprocess.run([qemu, str(unit_bin), '--rate', '999'], capture_output=True, text=True)
        self.assertEqual(run.returncode, 2)


if __name__ == '__main__':
    unittest.main()
