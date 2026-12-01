# SPDX-License-Identifier: MIT
"""Tests for the single HTTP control hub (w1700k-hubd / w1700k-hub) and
unit-side Wideband SDR launcher (w1700k-sdrd / w1700k-sdr).

Validates:
  1. HTTP SPA serving (`GET /`), `/api/services` and `/api/status` live JSON assembly for all 5
     services (`sniffer`, `elrs`, `esb`, `droneid`, `sdr`).
  2. Launching & stopping each of the 5 services and `all` via `POST /api/action` (fork/execv),
     including validated Wideband SDR launch parameters (`band`, `rate`, `lo_hz`, `packing`, `dst_ip`).
  3. Non-blocking async script execution (GET stays responsive during a slow action, concurrent
     action returns 409 Conflict) and stale state.json crash resilience.
  4. HTTP hardening: invalid service/action (400), oversized body (413), negative/duplicate
     Content-Length (400), Transfer-Encoding: chunked (501), malformed JSON files ignored,
     and source hygiene (no `+= snprintf`, no `system()`/`popen()`).
  5. `w1700k-sdrd --dry-run` packing & argv selection, `w1700k-hub` isolated config extraction,
     `w1700k-sdr` script, BusyBox `sh -n`, and rootfs/inittab/build wiring.
"""
import http.client
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HUB_SRC = ROOT / 'services/hub/src'
HUB_BIN = ROOT / 'services/hub/build/host/w1700k-hubd'
SDRD_BIN = ROOT / 'services/hub/build/host/w1700k-sdrd'
HUB_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-hub'
SDR_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-sdr'
ESB_VIDEO_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-esb-video'


def run_hub_cli(*args, timeout=10):
    return subprocess.run([str(HUB_BIN), *args], capture_output=True, text=True, timeout=timeout)


def run_sdrd_cli(*args, timeout=10):
    return subprocess.run([str(SDRD_BIN), *args], capture_output=True, text=True, timeout=timeout)


@unittest.skipUnless(HUB_BIN.is_file(), f'build {HUB_BIN} first (uv run services/hub/build.py host)')
class HubServerTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-hub-test-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.log = self.tmp / 'actions.log'
        self.log.write_text('')
        self.state_file = self.tmp / 'state.json'
        self.status_file = self.tmp / 'hub-status.json'
        self.port_file = self.tmp / 'port'

        self.run_dirs = {}
        self.scripts = {}
        for name in ('sniffer', 'sigwatch', 'gpsview', 'spectrum', 'elrs', 'esb', 'esb-video', 'droneid', 'sdr'):
            rdir = self.tmp / f'run-{name}'
            rdir.mkdir()
            (rdir / 'hold').write_text('')
            self.run_dirs[name] = rdir

            sc = self.tmp / f'ctl-{name}'
            sc.write_text(
                '#!/bin/sh\n'
                f'echo "{name}:$*" >> "{self.log}"\n'
                'case "$1" in\n'
                f'  start) rm -f "{rdir}/hold"; : > "{rdir}/wanted"; echo "started {name}" ;;\n'
                f'  stop)  rm -f "{rdir}/wanted" "{rdir}/status.json"; : > "{rdir}/hold"; echo "stopped {name}" ;;\n'
                '  *)     echo "bad arg $1" >&2; exit 2 ;;\n'
                'esac\n'
            )
            sc.chmod(0o755)
            self.scripts[name] = sc

        self.gps_state = self.tmp / 'gps-state'
        self.gps_state.write_text('off off off\n')
        self.gps_script = self.tmp / 'ctl-gps'
        self.gps_script.write_text(
            '#!/bin/sh\n'
            f'echo "gps:$*" >> "{self.log}"\n'
            f'read -r g s p < "{self.gps_state}"\n'
            'case "$1" in\n'
            '  status) echo "gps=$g"; echo "start=$s"; echo "port=$p" ;;\n'
            '  on)     g=on; [ "${2:-}" = "--keep" ] && s=on; echo "$g $s $p" > "' + str(self.gps_state) + '"; echo "gps=$g"; echo "start=$s" ;;\n'
            '  off)    g=off; [ "${2:-}" = "--keep" ] && s=off; echo "$g $s $p" > "' + str(self.gps_state) + '"; echo "gps=$g"; echo "start=$s" ;;\n'
            '  *)      exit 2 ;;\n'
            'esac\n'
        )
        self.gps_script.chmod(0o755)

        self.efr32_script = self.tmp / 'w1700k-efr32'
        self.efr32_state = self.tmp / 'efr32.state'
        self.efr32_state.write_text('efr32=off\nstart=off\nport=off\n')
        self.efr32_script.write_text(
            '#!/bin/sh\n'
            f'SF={self.efr32_state}\n'
            'case "$1" in\n'
            '  status) cat "$SF" ;;\n'
            '  on)\n'
            '    cur_start=$(sed -n "s/^start=//p" "$SF")\n'
            '    [ "$2" = "--keep" ] && cur_start=on\n'
            '    printf "efr32=on\\nstart=%s\\nport=off\\n" "$cur_start" > "$SF" ;;\n'
            '  off)\n'
            '    cur_start=$(sed -n "s/^start=//p" "$SF")\n'
            '    [ "$2" = "--keep" ] && cur_start=off\n'
            '    printf "efr32=off\\nstart=%s\\nport=off\\n" "$cur_start" > "$SF" ;;\n'
            '  *) exit 2 ;;\n'
            'esac\n'
        )
        self.efr32_script.chmod(0o755)

        self.proc = subprocess.Popen(
            [
                str(HUB_BIN),
                '--listen', '127.0.0.1', '--port', '0',
                '--state', str(self.state_file),
                '--status', str(self.status_file),
                '--port-file', str(self.port_file),
                '--gps-script', str(self.gps_script),
                '--efr32-script', str(self.efr32_script),
                '--sniffer-script', str(self.scripts['sniffer']),
                '--sniffer-run', str(self.run_dirs['sniffer']),
                '--sniffer-port', '57012',
                '--sigwatch-script', str(self.scripts['sigwatch']),
                '--sigwatch-run', str(self.run_dirs['sigwatch']),
                '--sigwatch-port', '57018',
                '--gpsview-script', str(self.scripts['gpsview']),
                '--gpsview-run', str(self.run_dirs['gpsview']),
                '--gpsview-port', '57019',
                '--gpsview-raw-port', '57020',
                '--spectrum-script', str(self.scripts['spectrum']),
                '--spectrum-run', str(self.run_dirs['spectrum']),
                '--spectrum-port', '57022',
                '--elrs-script', str(self.scripts['elrs']),
                '--elrs-run', str(self.run_dirs['elrs']),
                '--elrs-port', '57013',
                '--esb-script', str(self.scripts['esb']),
                '--esb-run', str(self.run_dirs['esb']),
                '--esb-pcap-port', '57014',
                '--esb-http-port', '57015',
                '--esb-video-script', str(self.scripts['esb-video']),
                '--esb-video-run', str(self.run_dirs['esb-video']),
                '--esb-video-port', '57017',
                '--droneid-script', str(self.scripts['droneid']),
                '--droneid-run', str(self.run_dirs['droneid']),
                '--droneid-port', '57016',
                '--sdr-script', str(self.scripts['sdr']),
                '--sdr-run', str(self.run_dirs['sdr']),
                '--sdr-port', '7700',
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        self.addCleanup(self._stop_proc)

        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            if self.port_file.is_file() and self.port_file.read_text().strip().isdigit():
                self.port = int(self.port_file.read_text().strip())
                if self.port > 0:
                    break
            time.sleep(0.02)
        else:
            self.fail('w1700k-hubd did not write bound port file')

    def _stop_proc(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        if self.proc.stdout:
            self.proc.stdout.close()
        if self.proc.stderr:
            self.proc.stderr.close()

    def request(self, method, path, body=None, headers=None, timeout=5):
        c = http.client.HTTPConnection('127.0.0.1', self.port, timeout=timeout)
        try:
            c.request(method, path, body=body, headers=headers or {})
            r = c.getresponse()
            data = r.read()
            return r.status, data
        finally:
            c.close()

    def test_spa_and_initial_services_listing(self):
        status, html = self.request('GET', '/')
        self.assertEqual(status, 200)
        self.assertIn(b'w1700k SDR Control Hub', html)
        self.assertIn(b'Wideband SDR', html)
        self.assertIn(b'/api/services', html)
        self.assertIn(b'/api/action', html)
        # Status file reports listening with bound ephemeral port
        st_hub = json.loads(self.status_file.read_text())
        self.assertEqual(st_hub['state'], 'listening')
        self.assertEqual(st_hub['listen'], f'127.0.0.1:{self.port}')

        status, raw = self.request('GET', '/api/services')
        self.assertEqual(status, 200)
        data = json.loads(raw)
        self.assertIsNone(data['active'])
        self.assertFalse(data['host_stream'])
        self.assertIsNone(data['radio'])
        svcs = {s['id']: s for s in data['services']}
        self.assertEqual(set(svcs.keys()), {'sniffer', 'sigwatch', 'gpsview', 'spectrum', 'elrs', 'esb', 'esb-video', 'droneid', 'sdr'})
        self.assertEqual(svcs['sniffer']['spa_port'], 0)
        self.assertEqual(svcs['sniffer']['pcap_port'], 57012)
        self.assertEqual(svcs['sigwatch']['spa_port'], 57018)
        self.assertEqual(svcs['sigwatch']['pcap_port'], 0)
        self.assertEqual(svcs['gpsview']['spa_port'], 57019)
        self.assertEqual(svcs['gpsview']['pcap_port'], 57020)
        self.assertEqual(svcs['spectrum']['spa_port'], 57022)
        self.assertEqual(svcs['spectrum']['pcap_port'], 0)
        self.assertEqual(svcs['elrs']['spa_port'], 57013)
        self.assertEqual(svcs['esb']['spa_port'], 57015)
        self.assertEqual(svcs['esb']['pcap_port'], 57014)
        self.assertEqual(svcs['esb-video']['spa_port'], 57017)
        self.assertEqual(svcs['esb-video']['pcap_port'], 0)
        self.assertEqual(svcs['droneid']['spa_port'], 57016)
        self.assertEqual(svcs['sdr']['pcap_port'], 7700)
        for s in svcs.values():
            self.assertEqual(s['state'], 'stopped')
            self.assertTrue(s['held'])

        # /api/status alias matches
        status2, raw2 = self.request('GET', '/api/status')
        self.assertEqual(status2, 200)
        self.assertEqual(len(json.loads(raw2)['services']), 9)
        self.assertEqual(data['gps_hw'], {'available': True, 'gps': 'off', 'start': 'off', 'port': 'off'})

    def test_gps_toggle_and_boot_keep_controls(self):
        # Turn GPS on with boot persistence (--keep)
        code, raw = self.request(
            'POST', '/api/action',
            body=json.dumps({'service': 'gps', 'action': 'on', 'keep': True}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200, raw)
        self.assertTrue(json.loads(raw)['ok'])
        _, sraw = self.request('GET', '/api/services')
        self.assertEqual(json.loads(sraw)['gps_hw'], {'available': True, 'gps': 'on', 'start': 'on', 'port': 'off'})

        # Turn GPS off without clearing boot switch
        code, raw = self.request(
            'POST', '/api/action',
            body=json.dumps({'service': 'gps', 'action': 'off', 'keep': False}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200, raw)
        _, sraw2 = self.request('GET', '/api/services')
        self.assertEqual(json.loads(sraw2)['gps_hw'], {'available': True, 'gps': 'off', 'start': 'on', 'port': 'off'})

        # Turn GPS off AND disable auto-on at boot (--keep)
        code, raw = self.request(
            'POST', '/api/action',
            body=json.dumps({'service': 'gps', 'action': 'off', 'keep': True}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200, raw)
        _, sraw3 = self.request('GET', '/api/services')
        self.assertEqual(json.loads(sraw3)['gps_hw'], {'available': True, 'gps': 'off', 'start': 'off', 'port': 'off'})

    def test_efr32_toggle_and_boot_keep_controls(self):
        code, raw = self.request(
            'POST', '/api/action',
            body=json.dumps({'service': 'efr32', 'action': 'on', 'keep': True}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200, raw)
        self.assertTrue(json.loads(raw)['ok'])
        _, sraw = self.request('GET', '/api/services')
        self.assertEqual(json.loads(sraw)['efr32_hw'], {'available': True, 'efr32': 'on', 'start': 'on', 'port': 'off'})

        code, raw = self.request(
            'POST', '/api/action',
            body=json.dumps({'service': 'efr32', 'action': 'off', 'keep': False}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200, raw)
        _, sraw2 = self.request('GET', '/api/services')
        self.assertEqual(json.loads(sraw2)['efr32_hw'], {'available': True, 'efr32': 'off', 'start': 'on', 'port': 'off'})

        code, raw = self.request(
            'POST', '/api/action',
            body=json.dumps({'service': 'efr32', 'action': 'off', 'keep': True}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200, raw)
        _, sraw3 = self.request('GET', '/api/services')
        self.assertEqual(json.loads(sraw3)['efr32_hw'], {'available': True, 'efr32': 'off', 'start': 'off', 'port': 'off'})

    def test_launch_stop_all_six_services_and_stale_state_resilience(self):
        for svc_id in ('sigwatch', 'gpsview', 'elrs', 'esb', 'esb-video', 'droneid', 'sniffer', 'sdr'):
            with self.subTest(service=svc_id):
                code, raw = self.request(
                    'POST', '/api/action',
                    body=json.dumps({'service': svc_id, 'action': 'start'}),
                    headers={'Content-Type': 'application/json'},
                )
                self.assertEqual(code, 200, raw)
                resp = json.loads(raw)
                self.assertTrue(resp['ok'])
                self.assertEqual(resp['service'], svc_id)
                self.assertEqual(resp['action'], 'start')
                self.assertEqual(resp['exit_code'], 0)
                self.assertIn(f'started {svc_id}', resp['output'])

                # Wanted exists & hold removed -> state becomes "starting"
                _, sraw = self.request('GET', '/api/services')
                svcs = {s['id']: s for s in json.loads(sraw)['services']}
                self.assertEqual(svcs[svc_id]['state'], 'starting')
                self.assertFalse(svcs[svc_id]['held'])

                # Regression: stale state.json + status.json WITHOUT a running daemon process
                # must NOT falsely mark a crashed daemon as running=True.
                self.state_file.write_text(json.dumps({
                    'session': svc_id,
                    'busy': f'stale {svc_id}',
                }))
                (self.run_dirs[svc_id] / 'status.json').write_text(json.dumps({
                    'state': 'sniffing', 'rate_msps': 160, 'lo_hz': 2442000000, 'packets': 42,
                }))
                _, sraw2 = self.request('GET', '/api/services')
                svcs2 = {s['id']: s for s in json.loads(sraw2)['services']}
                self.assertFalse(svcs2[svc_id]['running'], 'crashed daemon must not report running=True')
                self.assertIsNone(svcs2[svc_id]['status'])

                # Stop this daemon
                self.state_file.unlink(missing_ok=True)
                code_s, raw_s = self.request(
                    'POST', '/api/action',
                    body=json.dumps({'service': svc_id, 'action': 'stop'}),
                    headers={'Content-Type': 'application/json'},
                )
                self.assertEqual(code_s, 200, raw_s)
                self.assertTrue(json.loads(raw_s)['ok'])
                _, sraw3 = self.request('GET', '/api/services')
                svcs3 = {s['id']: s for s in json.loads(sraw3)['services']}
                self.assertEqual(svcs3[svc_id]['state'], 'stopped')

        # Stop all invokes all 5 stop scripts (including sdr)
        self.log.write_text('')
        code_a, raw_a = self.request(
            'POST', '/api/action',
            body=json.dumps({'service': 'all', 'action': 'stop'}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code_a, 200, raw_a)
        self.assertEqual(
            self.log.read_text().splitlines(),
            ['sniffer:stop', 'sigwatch:stop', 'gpsview:stop', 'spectrum:stop', 'elrs:stop', 'esb:stop', 'esb-video:stop', 'droneid:stop', 'sdr:stop'],
        )

    def test_sdr_launch_override_options_and_validation(self):
        # Valid SDR launch parameters write override.conf cleanly
        code, raw = self.request(
            'POST', '/api/action',
            body=json.dumps({
                'service': 'sdr', 'action': 'start',
                'band': 2, 'rate': 320, 'lo_hz': 6105000000, 'packing': 'half', 'dst_ip': '10.77.0.20',
            }),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200, raw)
        ov = (self.run_dirs['sdr'] / 'override.conf').read_text()
        for line in ('SDR_BAND=2', 'SDR_RATE=320', 'SDR_LO=6105000000', 'SDR_PACKING=half', 'SDR_DST_IP=10.77.0.20'):
            self.assertIn(line, ov)

        # Invalid SDR options are rejected with 400 before invoking script
        self.log.write_text('')
        for bad in [
            {'service': 'sdr', 'action': 'start', 'band': 5},
            {'service': 'sdr', 'action': 'start', 'rate': 200},
            {'service': 'sdr', 'action': 'start', 'packing': 'bad;rm'},
            {'service': 'sdr', 'action': 'start', 'dst_ip': 'not-an-ip'},
            {'service': 'sdr', 'action': 'start', 'lo_hz': 1000},
            {'service': 'sdr', 'action': 'start', 'band': 0, 'lo_hz': 5250000000},
            {'service': 'sdr', 'action': 'start', 'rate': 320, 'packing': 'full'},
            {'service': 'sdr', 'action': 'start', 'rate': 80, 'packing': 'split'},
        ]:
            with self.subTest(bad=bad):
                code, _ = self.request('POST', '/api/action', body=json.dumps(bad),
                                       headers={'Content-Type': 'application/json'})
                self.assertEqual(code, 400)
        self.assertEqual(self.log.read_text(), '')

        # Starting SDR with no override fields unlinks stale override.conf
        code, _ = self.request('POST', '/api/action',
                               body=json.dumps({'service': 'sdr', 'action': 'start'}),
                               headers={'Content-Type': 'application/json'})
        self.assertEqual(code, 200)
        self.assertFalse((self.run_dirs['sdr'] / 'override.conf').exists())

    def test_async_nonblocking_action_and_conflict_guard(self):
        # Replace elrs stub with a 0.6 s slow script
        self.scripts['elrs'].write_text('#!/bin/sh\nsleep 0.6\necho "slow ok"\n')
        self.scripts['elrs'].chmod(0o755)
        result = {}

        def run_slow():
            result['res'] = self.request(
                'POST', '/api/action',
                body=json.dumps({'service': 'elrs', 'action': 'start'}),
                headers={'Content-Type': 'application/json'},
            )

        t = threading.Thread(target=run_slow)
        t.start()
        time.sleep(0.15)
        # While slow script runs, GET /api/services MUST respond immediately (non-blocking)
        t0 = time.monotonic()
        code_g, raw_g = self.request('GET', '/api/services')
        dt = time.monotonic() - t0
        self.assertEqual(code_g, 200)
        self.assertTrue(json.loads(raw_g)['busy'])
        self.assertLess(dt, 0.35, 'GET /api/services must not block while an action script runs')
        # A second concurrent POST /api/action returns 409 Conflict
        code_c, _ = self.request(
            'POST', '/api/action',
            body=json.dumps({'service': 'esb', 'action': 'stop'}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code_c, 409)
        t.join(timeout=5)
        self.assertEqual(result['res'][0], 200)
        self.assertIn('slow ok', json.loads(result['res'][1])['output'])

    def test_http_hardening_and_malformed_json_resilience(self):
        # Invalid service names (including shell injection attempts) rejected with 400
        for bad_body in [
            '{"service":"sniffer; id","action":"start"}',
            '{"service":"../etc/passwd","action":"start"}',
            '{"service":"all","action":"start"}',
            '{"service":"elrs","action":"restart"}',
            '{"service":"elrs"}',
            '{"note":"\\"service\\":\\"elrs\\",\\"action\\":\\"start\\""}',
        ]:
            with self.subTest(body=bad_body):
                code, _ = self.request('POST', '/api/action', body=bad_body,
                                       headers={'Content-Type': 'application/json'})
                self.assertEqual(code, 400)
        self.assertEqual(self.log.read_text(), '', 'rejected requests must never invoke any script')

        # Malformed/corrupt state.json must NOT break /api/services JSON
        self.state_file.write_text('{corrupt"unbalanced')
        code, raw = self.request('GET', '/api/services')
        self.assertEqual(code, 200)
        self.assertIsNone(json.loads(raw)['radio'])
        self.state_file.unlink()

        # Oversized body -> 413
        code, _ = self.request('POST', '/api/action', body='x' * 5000,
                               headers={'Content-Type': 'application/json'})
        self.assertEqual(code, 413)

        # Negative & duplicate Content-Length -> 400; Transfer-Encoding: chunked -> 501
        with socket.create_connection(('127.0.0.1', self.port), timeout=2) as s:
            s.sendall(b'POST /api/action HTTP/1.1\r\nHost: localhost\r\nContent-Length: -1\r\n\r\n')
            self.assertIn(b'400 Bad Request', s.recv(512))
        with socket.create_connection(('127.0.0.1', self.port), timeout=2) as s:
            s.sendall(b'POST /api/action HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\nContent-Length: 4\r\n\r\n{}')
            self.assertIn(b'400 Bad Request', s.recv(512))
        with socket.create_connection(('127.0.0.1', self.port), timeout=2) as s:
            s.sendall(b'POST /api/action HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n')
            self.assertIn(b'501 Not Implemented', s.recv(512))

        # Unknown route -> 404; CORS preflight -> 204
        code, _ = self.request('GET', '/does-not-exist')
        self.assertEqual(code, 404)
        code, _ = self.request('OPTIONS', '/api/action')
        self.assertEqual(code, 204)

    def test_dynamic_tx_tile_present_only_when_installed(self):
        # Default hub instance has no --tx-script (or non-existent /usr/sbin/w1700k-tx): tx is hidden
        code, body = self.request('GET', '/api/services')
        self.assertEqual(code, 200)
        ids = [s['id'] for s in json.loads(body)['services']]
        self.assertNotIn('tx', ids)
        code, _ = self.request('POST', '/api/action',
                               json.dumps({'service': 'tx', 'action': 'start'}).encode(),
                               {'Content-Type': 'application/json'})
        self.assertEqual(code, 400)

        # Spawn a second hubd instance with an executable --tx-script
        tx_run = self.tmp / 'run-tx'
        tx_run.mkdir()
        (tx_run / 'hold').write_text('')
        tx_sc = self.tmp / 'ctl-tx'
        tx_sc.write_text(
            '#!/bin/sh\n'
            'case "$1" in\n'
            f'  start) rm -f "{tx_run}/hold"; : > "{tx_run}/wanted"; '
            f'printf \'{{"band":0,"freq_mhz":2442,"mode":"loopback","dma_tx":true,"tx_bytes":4096}}\' > "{tx_run}/status.json" ;;\n'
            f'  stop)  rm -f "{tx_run}/wanted" "{tx_run}/status.json"; : > "{tx_run}/hold" ;;\n'
            '  *) exit 2 ;;\n'
            'esac\n'
        )
        tx_sc.chmod(0o755)
        pf = self.tmp / 'tx-hub-port'
        ctl_cmds = []
        ctl_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        ctl_srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        ctl_srv.bind(('127.0.0.1', 0))
        ctl_port = ctl_srv.getsockname()[1]
        ctl_srv.listen(4)
        ctl_srv.settimeout(0.1)
        stop_ctl = threading.Event()

        def serve_ctl():
            while not stop_ctl.is_set():
                try:
                    c, _ = ctl_srv.accept()
                except socket.timeout:
                    continue
                with c:
                    line = c.recv(1024).decode('utf-8', 'replace').strip()
                    if line:
                        ctl_cmds.append(json.loads(line))
                        c.sendall(b'{"ok":true}\n')

        ctl_thread = threading.Thread(target=serve_ctl, daemon=True)
        ctl_thread.start()
        p = subprocess.Popen(
            [
                str(HUB_BIN), '--listen', '127.0.0.1', '--port', '0',
                '--state', str(self.tmp / 'tx-state.json'),
                '--status', str(self.tmp / 'tx-hub-status.json'),
                '--port-file', str(pf),
                '--tx-script', str(tx_sc), '--tx-run', str(tx_run),
                '--tx-iq-port', '7701', '--tx-ctl-port', str(ctl_port),
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            deadline = time.monotonic() + 5.0
            port = 0
            while time.monotonic() < deadline:
                if pf.is_file() and pf.read_text().strip().isdigit():
                    port = int(pf.read_text().strip())
                    if port > 0:
                        break
                time.sleep(0.02)
            self.assertGreater(port, 0)

            def req(method, path, payload=None):
                c = http.client.HTTPConnection('127.0.0.1', port, timeout=5)
                try:
                    hdrs = {'Content-Type': 'application/json'} if payload is not None else {}
                    c.request(method, path, body=payload, headers=hdrs)
                    r = c.getresponse()
                    return r.status, r.read()
                finally:
                    c.close()

            code, body = req('GET', '/api/services')
            self.assertEqual(code, 200)
            svcs = {s['id']: s for s in json.loads(body)['services']}
            self.assertIn('tx', svcs)
            self.assertEqual(svcs['tx']['pcap_port'], 7701)
            self.assertEqual(svcs['tx']['spa_port'], ctl_port)
            self.assertEqual(svcs['tx']['tx_cfg'], {'mode': 'loopback', 'band': 0})

            # Live mode & band change without reboot or restart
            code, raw = req('POST', '/api/action',
                            json.dumps({'service': 'tx', 'action': 'config', 'mode': 'digital', 'band': 2}).encode())
            self.assertEqual(code, 200, raw)
            resp = json.loads(raw)
            self.assertEqual((resp['ok'], resp['live'], resp['mode'], resp['band']), (True, True, 'digital', 2))
            self.assertEqual(ctl_cmds[-1], {'cmd': 'config', 'mode': 'digital', 'band': 2})
            _, body = req('GET', '/api/services')
            tx = {s['id']: s for s in json.loads(body)['services']}['tx']
            self.assertEqual(tx['tx_cfg'], {'mode': 'digital', 'band': 2})

            # Live antenna (full RF) mode switch also accepted cleanly
            code, raw = req('POST', '/api/action',
                            json.dumps({'service': 'tx', 'action': 'config', 'mode': 'antenna', 'band': 1}).encode())
            self.assertEqual(code, 200, raw)
            resp = json.loads(raw)
            self.assertEqual((resp['ok'], resp['live'], resp['mode'], resp['band']), (True, True, 'antenna', 1))

            # Invalid mode or band rejected with 400
            for bad in ({'service': 'tx', 'action': 'config', 'mode': 'invalid'},
                        {'service': 'tx', 'action': 'config', 'band': 3}):
                code, _ = req('POST', '/api/action', json.dumps(bad).encode())
                self.assertEqual(code, 400, bad)

            code, raw = req('POST', '/api/action',
                            json.dumps({'service': 'tx', 'action': 'start', 'mode': 'loopback', 'band': 1}).encode())
            self.assertEqual(code, 200, raw)
            self.assertTrue(json.loads(raw)['ok'])
            _, body = req('GET', '/api/services')
            tx = {s['id']: s for s in json.loads(body)['services']}['tx']
            self.assertTrue(tx['wanted'])
            self.assertFalse(tx['held'])
            self.assertEqual(tx['state'], 'starting')
            self.assertEqual(tx['tx_cfg'], {'mode': 'loopback', 'band': 1})

            code, html = req('GET', '/')
            self.assertEqual(code, 200)
            self.assertIn(b'INTERLOCK:', html)
            self.assertIn(b'data-tx-field="mode"', html)
            self.assertIn(b'driver=w1700k,tx_host=', html)

            code, raw = req('POST', '/api/action', json.dumps({'service': 'tx', 'action': 'stop'}).encode())
            self.assertEqual(code, 200, raw)
            self.assertTrue(json.loads(raw)['ok'])
            _, body = req('GET', '/api/services')
            tx = {s['id']: s for s in json.loads(body)['services']}['tx']
            self.assertFalse(tx['wanted'])
            self.assertTrue(tx['held'])
        finally:
            stop_ctl.set()
            ctl_thread.join(timeout=2)
            ctl_srv.close()
            p.terminate()
            p.wait(timeout=5)
            p.stdout.close()
            p.stderr.close()


class HubUnitAndSourceTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-hub-unit-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)

    def test_source_hygiene_and_cli_validation(self):
        for path in sorted(HUB_SRC.glob('*.c')):
            text = path.read_text()
            self.assertNotRegex(text, r'\+=\s*snprintf\s*\(', path.name)
            self.assertNotRegex(text, r'\bsystem\s*\(', path.name)
            self.assertNotRegex(text, r'\bpopen\s*\(', path.name)

        if HUB_BIN.is_file():
            for bad in [['--listen', 'not-an-ip'], ['--port', '70000'], ['--unknown', '1']]:
                res = run_hub_cli(*bad)
                self.assertEqual(res.returncode, 2, bad)

    @unittest.skipUnless(SDRD_BIN.is_file(), f'build {SDRD_BIN} first (uv run services/hub/build.py host)')
    def test_sdrd_dry_run_packing_and_argv(self):
        # Default 160 Msps on 10G -> raw via zero-copy export
        res = run_sdrd_cli('--iface', 'nonexistent0', '--band', '1', '--rate', '160', '--dry-run')
        self.assertEqual(res.returncode, 0, res.stderr)
        d = json.loads(res.stdout)
        self.assertEqual((d['band'], d['lo_hz'], d['rate_msps'], d['packing'], d['transport']),
                         (1, 5250000000, 160, 'raw', 'export'))
        self.assertIn('--export', d['argv'])

        # 320 Msps on 10G -> half via zero-copy export
        res2 = run_sdrd_cli('--iface', 'nonexistent0', '--band', '2', '--rate', '320', '--dry-run')
        self.assertEqual(res2.returncode, 0, res2.stderr)
        d2 = json.loads(res2.stdout)
        self.assertEqual((d2['band'], d2['lo_hz'], d2['packing']), (2, 6105000000, 'half'))

        # Reduced packing 14 -> kernel UDP --send --format 14
        res3 = run_sdrd_cli('--iface', 'nonexistent0', '--band', '0', '--rate', '160', '--packing', '14', '--dry-run')
        self.assertEqual(res3.returncode, 0, res3.stderr)
        d3 = json.loads(res3.stdout)
        self.assertEqual((d3['band'], d3['lo_hz'], d3['packing'], d3['transport']),
                         (0, 2442000000, '14', 'send'))
        self.assertIn('--send', d3['argv'])
        self.assertIn('--format', d3['argv'])

        # Fragmented --piece 1456 -> --send --piece 1456
        res4 = run_sdrd_cli('--iface', 'nonexistent0', '--band', '0', '--rate', '80', '--piece', '1456', '--dry-run')
        self.assertEqual(res4.returncode, 0, res4.stderr)
        d4 = json.loads(res4.stdout)
        self.assertEqual(d4['transport'], 'send')
        self.assertIn('--piece', d4['argv'])

        # Invalid band / rate / LO / iface -> exit 2
        for bad in [['--band', '3'], ['--rate', '100'], ['--band', '0', '--lo', '5250e6'], ['--iface', 'bad;if']]:
            self.assertEqual(run_sdrd_cli(*bad, '--dry-run').returncode, 2, bad)

    def test_hub_and_sdr_script_args_and_config_isolation(self):
        net = self.tmp / 'network.conf'
        net.write_text('EXPORT_IF=eth1\nEXPORT_ADDRESS=10.77.0.1/24\n')
        hub_conf = self.tmp / 'hub.conf'
        hub_conf.write_text('HUB_PORT=8080\n')
        # Malformed sniffer.conf with unset var and clobbering attempt must NOT break w1700k-hub
        sniffer_conf = self.tmp / 'sniffer.conf'
        sniffer_conf.write_text('RUN=/evil\nSNIFFER_PORT=58012\n')
        elrs_conf = self.tmp / 'elrs.conf'
        elrs_conf.write_text('ELRS_PORT=58013\n')
        esb_conf = self.tmp / 'esb.conf'
        esb_conf.write_text('ESB_PORT=58014\nESB_HTTP_PORT=58015\n')
        esb_video_conf = self.tmp / 'esb-video.conf'
        esb_video_conf.write_text('ESB_VIDEO_PORT=58017\nESB_VIDEO_SOURCE=unix:///tmp/test-esb.sock\n')
        did_conf = self.tmp / 'droneid.conf'
        did_conf.write_text('DRONEID_PORT=58016\n')
        sdr_conf = self.tmp / 'sdr.conf'
        sdr_conf.write_text('SDR_PORT=7705\nSDR_BAND=2\nSDR_RATE=320\nSDR_DST_IP=10.77.0.25\n')

        env = dict(
            os.environ,
            W1700K_NETWORK_CONF=str(net),
            W1700K_HUB_CONF=str(hub_conf),
            W1700K_SNIFFER_CONF=str(sniffer_conf),
            W1700K_ELRS_CONF=str(elrs_conf),
            W1700K_ESB_CONF=str(esb_conf),
            W1700K_ESB_VIDEO_CONF=str(esb_video_conf),
            W1700K_ESB_VIDEO_RUN=str(self.tmp / 'run-esb-video'),
            W1700K_DRONEID_CONF=str(did_conf),
            W1700K_SDR_CONF=str(sdr_conf),
            W1700K_SDR_RUN=str(self.tmp / 'run-sdr'),
        )
        res = subprocess.run(['sh', str(HUB_SCRIPT), 'args'], capture_output=True, text=True, env=env)
        self.assertEqual(res.returncode, 0, res.stderr)
        args = res.stdout.splitlines()
        for flag, expected in (
            ('--listen', '10.77.0.1'),
            ('--port', '8080'),
            ('--sniffer-port', '58012'),
            ('--elrs-port', '58013'),
            ('--esb-pcap-port', '58014'),
            ('--esb-http-port', '58015'),
            ('--esb-video-port', '58017'),
            ('--droneid-port', '58016'),
            ('--sdr-port', '7705'),
        ):
            self.assertEqual(args[args.index(flag) + 1], expected, flag)
        self.assertNotIn('/evil/status.json', args, 'isolated conf_get must prevent namespace clobbering')

        if ESB_VIDEO_SCRIPT.is_file():
            vres = subprocess.run(['sh', str(ESB_VIDEO_SCRIPT), 'args'], capture_output=True, text=True, env=env)
            self.assertEqual(vres.returncode, 0, vres.stderr)
            vargs = vres.stdout.splitlines()
            self.assertEqual(vargs[vargs.index('-listen') + 1], '10.77.0.1:58017')
            self.assertEqual(vargs[vargs.index('-source') + 1], 'unix:///tmp/test-esb.sock')

            # Explicit empty ESB_PCAP_UNIX="" falls back to TCP rather than default /tmp/esb.sock
            esb_conf.write_text('ESB_PORT=58014\nESB_HTTP_PORT=58015\nESB_PCAP_UNIX=\n')
            esb_video_conf.write_text('ESB_VIDEO_PORT=58017\n')
            vres_tcp = subprocess.run(['sh', str(ESB_VIDEO_SCRIPT), 'args'], capture_output=True, text=True, env=env)
            self.assertEqual(vres_tcp.returncode, 0, vres_tcp.stderr)
            vargs_tcp = vres_tcp.stdout.splitlines()
            self.assertEqual(vargs_tcp[vargs_tcp.index('-source') + 1], '10.77.0.1:58014')

        main_src = (HUB_SRC / 'main.c').read_text()
        for w in args:
            if w.startswith('--'):
                self.assertIn(f'"{w}"', main_src, w)

        # w1700k-sdr args propagation & flag validity
        sres = subprocess.run(['sh', str(SDR_SCRIPT), 'args'], capture_output=True, text=True, env=env)
        self.assertEqual(sres.returncode, 0, sres.stderr)
        sargs = sres.stdout.splitlines()
        self.assertEqual(sargs[sargs.index('--band') + 1], '2')
        self.assertEqual(sargs[sargs.index('--rate') + 1], '320')
        self.assertEqual(sargs[sargs.index('--port') + 1], '7705')
        self.assertEqual(sargs[sargs.index('--dst-ip') + 1], '10.77.0.25')
        sdr_src = (HUB_SRC / 'sdr_stream.c').read_text()
        for w in sargs:
            if w.startswith('--'):
                self.assertIn(f'"{w}"', sdr_src, w)

    def test_platform_and_spa_integration(self):
        inittab = (ROOT / 'platform/rootfs/overlay/etc/inittab').read_text()
        self.assertIn('::respawn:/usr/sbin/w1700k-hub run', inittab)
        self.assertIn('::respawn:/usr/sbin/w1700k-sdr run', inittab)
        rootfs_py = (ROOT / 'platform/rootfs/build.py').read_text()
        self.assertIn("HUB = ROOT / 'services/hub/build/unit/w1700k-hubd'", rootfs_py)
        self.assertIn("SDRD = ROOT / 'services/hub/build/unit/w1700k-sdrd'", rootfs_py)
        if ESB_VIDEO_SCRIPT.is_file():
            self.assertIn('::respawn:/usr/sbin/w1700k-esb-video run', inittab)
            self.assertIn("ESB_VIDEO = ROOT / 'services/esb-video/build/unit/w1700k-esb-videod'", rootfs_py)
        self.assertIn("'services/hub/build.py'", (ROOT / 'platform/linux/sdr.py').read_text())
        for spa in ('services/elrs/web/index.html', 'services/esb/web/index.html', 'services/droneid/web/index.html'):
            if (ROOT / spa).is_file():
                self.assertIn('Hub', (ROOT / spa).read_text(), spa)

    @unittest.skipUnless(shutil.which('busybox'), 'needs BusyBox')
    def test_busybox_reads_hub_and_sdr_scripts(self):
        scripts = [HUB_SCRIPT, SDR_SCRIPT]
        if ESB_VIDEO_SCRIPT.is_file():
            scripts.append(ESB_VIDEO_SCRIPT)
        for script in scripts:
            res = subprocess.run(['busybox', 'sh', '-n', str(script)], capture_output=True, text=True)
            self.assertEqual((res.returncode, res.stderr), (0, ''), script.name)

    def test_static_aarch64_unit_binary_smoke(self):
        cross = shutil.which('aarch64-linux-gnu-gcc')
        qemu = shutil.which('qemu-aarch64')
        if not cross or not qemu:
            self.skipTest('needs aarch64-linux-gnu-gcc and qemu-aarch64')
        env = dict(os.environ, CROSS_COMPILE='aarch64-linux-gnu-')
        res = subprocess.run([sys.executable, str(ROOT / 'services/hub/build.py'), 'unit'],
                             capture_output=True, text=True, env=env)
        self.assertEqual(res.returncode, 0, res.stderr)
        for name in ('w1700k-hubd', 'w1700k-sdrd'):
            unit_bin = ROOT / 'services/hub/build/unit' / name
            self.assertTrue(unit_bin.is_file(), name)
            run = subprocess.run([qemu, str(unit_bin), '--port', '99999'], capture_output=True, text=True)
            self.assertEqual(run.returncode, 2, name)


if __name__ == '__main__':
    unittest.main()
