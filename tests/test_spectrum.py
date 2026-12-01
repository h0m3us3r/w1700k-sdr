# SPDX-License-Identifier: MIT
"""Unit tests for the on-unit low-CPU multi-band Spectrum Analyzer (services/spectrum/)."""
import base64
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time
import unittest
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
SPEC_BIN = ROOT / 'services/spectrum/build/host/w1700k-specd'
SPEC_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-spectrum'


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


def http_json(url, method='GET', payload=None):
    data = json.dumps(payload).encode() if payload is not None else None
    headers = {'Content-Type': 'application/json'} if data is not None else {}
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            return r.status, json.loads(r.read().decode())
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read().decode())


class SpectrumDaemonTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not SPEC_BIN.is_file():
            subprocess.check_call(['uv', 'run', str(ROOT / 'services/spectrum/build.py'), 'host'])

    def test_demo_multiband_sse_control_and_idle(self):
        port = free_port()
        with tempfile.TemporaryDirectory() as td:
            status_path = Path(td) / 'status.json'
            proc = subprocess.Popen(
                [str(SPEC_BIN), '--demo', '--listen', '127.0.0.1', '--port', str(port),
                 '--bands', '2g4', '--rate', '10', '--avg', '2', '--status', str(status_path)],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            )
            try:
                base = f'http://127.0.0.1:{port}'
                # Wait for HTTP ready
                st = None
                for _ in range(40):
                    try:
                        code, st = http_json(base + '/api/status')
                        if code == 200:
                            break
                    except Exception:
                        time.sleep(0.05)
                self.assertIsNotNone(st)
                self.assertEqual(st['state'], 'idle')
                self.assertEqual(st['viewers'], 0)
                self.assertTrue(st['demo'])
                self.assertEqual(st['config']['bands_mask'], 1)
                self.assertEqual(len(st['bands']), 3)

                # Verify SPA HTML is served with 1-7 performance slider
                with urllib.request.urlopen(base + '/', timeout=5) as r:
                    html = r.read().decode()
                    self.assertEqual(r.status, 200)
                    self.assertIn('Spectrum Analyzer', html)
                    self.assertIn('/events', html)
                    self.assertIn('rngPerf', html)

                # Reject invalid controls
                code, bad = http_json(base + '/api/control', 'POST', {'bands_mask': 0})
                self.assertEqual(code, 400)
                self.assertFalse(bad['ok'])
                code, bad = http_json(base + '/api/control', 'POST', {'rate_hz': 99})
                self.assertEqual(code, 400)
                code, bad = http_json(base + '/api/control', 'POST', {'perf': 0})
                self.assertEqual(code, 400)
                code, bad = http_json(base + '/api/control', 'POST', {'perf': 8})
                self.assertEqual(code, 400)
                code, bad = http_json(base + '/api/control', 'POST', {'gain': 'bogus'})
                self.assertEqual(code, 400)

                # Enable all 3 bands (2.4 + 5 + 6 GHz) & manual gain
                code, ok = http_json(base + '/api/control', 'POST', {
                    'bands_mask': 7, 'rate_hz': 10, 'avg_blocks': 2, 'gain': '2,9',
                })
                self.assertEqual(code, 200)
                self.assertTrue(ok['ok'])
                self.assertEqual(ok['bands_mask'], 7)

                # Connect SSE viewer -> should wake sweeper and emit frames for bands 0, 1, 2
                seen = {}
                with urllib.request.urlopen(base + '/events', timeout=5) as resp:
                    deadline = time.monotonic() + 5.0
                    while len(seen) < 3 and time.monotonic() < deadline:
                        line = resp.readline().decode(errors='replace').strip()
                        if line.startswith('data: '):
                            frame = json.loads(line[6:])
                            seen[frame['band']] = frame

                self.assertEqual(set(seen.keys()), {0, 1, 2})
                self.assertEqual(seen[0]['bins'], 154)
                self.assertAlmostEqual(seen[0]['start_mhz'], 2400.0)
                self.assertAlmostEqual(seen[0]['stop_mhz'], 2496.0)
                self.assertEqual(seen[1]['bins'], 300)
                self.assertAlmostEqual(seen[1]['start_mhz'], 5150.0)
                self.assertAlmostEqual(seen[1]['stop_mhz'], 5895.0)
                self.assertEqual(seen[2]['bins'], 300)
                self.assertAlmostEqual(seen[2]['start_mhz'], 5925.0)
                self.assertAlmostEqual(seen[2]['stop_mhz'], 7125.0)
                for b, f in seen.items():
                    self.assertEqual(len(f['q']), f['bins'])
                    self.assertGreater(f['peak_db'], f['floor_db'] + 3.0)
                    self.assertGreater(f['occ_pct'], 0.0)

                # Once SSE disconnects, sweeper should return to low-CPU idle
                for _ in range(30):
                    _, st2 = http_json(base + '/api/status')
                    if st2['viewers'] == 0 and st2['state'] == 'idle':
                        break
                    time.sleep(0.1)
                self.assertEqual(st2['viewers'], 0)
                self.assertEqual(st2['state'], 'idle')
                self.assertGreaterEqual(st2['stats']['sweeps_total'], 3)
            finally:
                proc.terminate()
                proc.wait(timeout=5)
                if proc.stdout:
                    proc.stdout.close()
                if proc.stderr:
                    proc.stderr.close()

    def test_perf_profiles_scale_resolution_and_rate(self):
        port = free_port()
        with tempfile.TemporaryDirectory() as td:
            status_path = Path(td) / 'status.json'
            proc = subprocess.Popen(
                [str(SPEC_BIN), '--demo', '--listen', '127.0.0.1', '--port', str(port),
                 '--bands', '2g4', '--perf', '1', '--status', str(status_path)],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            )
            try:
                base = f'http://127.0.0.1:{port}'
                for _ in range(40):
                    try:
                        code, st = http_json(base + '/api/status')
                        if code == 200:
                            break
                    except Exception:
                        time.sleep(0.05)
                self.assertEqual(st['config']['perf'], 1)
                self.assertEqual(st['config']['fft_n'], 256)
                self.assertEqual(st['config']['workers'], 1)

                # Switch through Balanced (3) and Max (7) while SSE viewer is connected
                with urllib.request.urlopen(base + '/events', timeout=5) as resp:
                    for lv, exp_fft, exp_bins, exp_workers, exp_rate in (
                        (3, 512, 308, 2, 12),
                        (7, 2048, 1200, 4, 0),
                    ):
                        code, ok = http_json(base + '/api/control', 'POST', {'perf': lv})
                        self.assertEqual(code, 200)
                        self.assertTrue(ok['ok'])
                        self.assertEqual(ok['perf'], lv)
                        self.assertEqual(ok['fft_n'], exp_fft)
                        self.assertEqual(ok['rate_hz'], exp_rate)
                        _, stp = http_json(base + '/api/status')
                        self.assertEqual(stp['config']['workers'], exp_workers)
                        self.assertEqual(stp['bands'][0]['bins'], exp_bins)

                        got = None
                        deadline = time.monotonic() + 5.0
                        while time.monotonic() < deadline:
                            line = resp.readline().decode(errors='replace').strip()
                            if line.startswith('data: '):
                                fr = json.loads(line[6:])
                                if fr.get('perf') == lv:
                                    got = fr
                                    break
                        self.assertIsNotNone(got, f'no SSE frame received for perf={lv}')
                        self.assertEqual(got['fft_n'], exp_fft)
                        self.assertEqual(got['bins'], exp_bins)
                        self.assertEqual(len(got['q']), exp_bins)
                        self.assertGreater(got['peak_db'], got['floor_db'] + 3.0)

                # Verify compact base64 SSE transport (/events?fmt=b64) across all 3 bands at Max (perf=7)
                code, ok = http_json(base + '/api/control', 'POST', {'bands_mask': 7, 'perf': 7})
                self.assertEqual(code, 200)
                seen_b64 = {}
                with urllib.request.urlopen(base + '/events?fmt=b64', timeout=5) as resp:
                    deadline = time.monotonic() + 5.0
                    while len(seen_b64) < 3 and time.monotonic() < deadline:
                        line = resp.readline().decode(errors='replace').strip()
                        if line.startswith('data: '):
                            fr = json.loads(line[6:])
                            if fr.get('perf') == 7 and 'b64' in fr:
                                seen_b64[fr['band']] = fr
                self.assertEqual(set(seen_b64.keys()), {0, 1, 2})
                for b, fr in seen_b64.items():
                    raw_q = base64.b64decode(fr['b64'])
                    self.assertEqual(len(raw_q), 1200)
                    self.assertEqual(fr['bins'], 1200)
                    self.assertGreater(fr['peak_db'], fr['floor_db'] + 3.0)
            finally:
                proc.terminate()
                proc.wait(timeout=5)
                if proc.stdout:
                    proc.stdout.close()
                if proc.stderr:
                    proc.stderr.close()

    def test_control_script_args(self):
        out = subprocess.check_output(['sh', str(SPEC_SCRIPT), 'args'], text=True).splitlines()
        self.assertIn('--port', out)
        self.assertIn('57022', out)
        self.assertIn('--bands', out)
        self.assertIn('--perf', out)
        self.assertIn('--rate', out)


if __name__ == '__main__':
    unittest.main()
