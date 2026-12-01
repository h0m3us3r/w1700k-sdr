# SPDX-License-Identifier: MIT
"""End-to-end tests for the W1700K GNSS / GPS Viewer & RTCM3 control daemon (w1700k-gpsd)
and its lifecycle script (w1700k-gpsview)."""
import http.client
import json
import os
import pty
import select
import shutil
import socket
import subprocess
import tempfile
import termios
import time
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
GPSD_BIN = ROOT / 'services/gps/build/host/w1700k-gpsd'
GPSVIEW_SCRIPT = ROOT / 'platform/rootfs/overlay/usr/sbin/w1700k-gpsview'


def nmea(body):
    cs = 0
    for b in body.encode('ascii'):
        cs ^= b
    return f'${body}*{cs:02X}\r\n'.encode('ascii')


def rtcm3_frame(msg_type, extra_payload=b'\x00\x01\x02\x03'):
    """Build a valid RTCM3 frame with 24-bit CRC-24Q."""
    # First 12 bits of payload are message type
    head = bytes([(msg_type >> 4) & 0xFF, ((msg_type & 0x0F) << 4) | 0x00])
    payload = head + extra_payload
    plen = len(payload)
    hdr = bytes([0xD3, (plen >> 8) & 0x03, plen & 0xFF])
    frame = hdr + payload
    crc = 0
    for b in frame:
        crc ^= b << 16
        for _ in range(8):
            crc <<= 1
            if crc & 0x1000000:
                crc ^= 0x1864CFB
    crc &= 0xFFFFFF
    return frame + bytes([(crc >> 16) & 0xFF, (crc >> 8) & 0xFF, crc & 0xFF])


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(('127.0.0.1', 0))
        return s.getsockname()[1]


@unittest.skipUnless(GPSD_BIN.is_file(), f'build {GPSD_BIN} first (uv run services/gps/build.py host)')
class GpsViewDaemonTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='w1700k-gpsd-test-'))
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.master_fd, self.slave_fd = pty.openpty()
        # Raw mode on PTY so binary RTCM3 bytes (0xD3, 0x0A, etc.) pass unmodified.
        for fd in (self.master_fd, self.slave_fd):
            attrs = termios.tcgetattr(fd)
            attrs[0] = 0
            attrs[1] = 0
            attrs[3] = 0
            termios.tcsetattr(fd, termios.TCSANOW, attrs)
        self.slave_path = os.ttyname(self.slave_fd)
        self.addCleanup(self._close_pty)

        self.port_file = self.tmp / 'port'
        self.status_file = self.tmp / 'status.json'
        self.raw_port = free_port()
        self.nmea_port = free_port()

        self.proc = subprocess.Popen(
            [
                str(GPSD_BIN),
                '--listen', '127.0.0.1',
                '--port', '0',
                '--raw-port', str(self.raw_port),
                '--nmea-port', str(self.nmea_port),
                '--device', self.slave_path,
                '--baud', '921600',
                '--mode', 'waas',
                '--rate-ms', '1000',
                '--status', str(self.status_file),
                '--port-file', str(self.port_file),
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        self.addCleanup(self._stop_proc)

        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            if self.port_file.is_file() and self.port_file.read_text().strip().isdigit():
                self.http_port = int(self.port_file.read_text().strip())
                if self.http_port > 0:
                    break
            time.sleep(0.02)
        else:
            self.fail('w1700k-gpsd did not write bound port file')

    def _close_pty(self):
        for fd in (self.master_fd, self.slave_fd):
            try:
                os.close(fd)
            except OSError:
                pass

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

    def read_pty_and_ack(self, duration=0.6):
        """Read commands written by w1700k-gpsd to PTY and reply with $PAIR001 ACKs."""
        seen = bytearray()
        end = time.monotonic() + duration
        while time.monotonic() < end:
            r, _, _ = select.select([self.master_fd], [], [], 0.05)
            if not r:
                continue
            chunk = os.read(self.master_fd, 4096)
            if not chunk:
                break
            seen.extend(chunk)
            for line in chunk.decode('ascii', errors='ignore').splitlines():
                line = line.strip()
                if line.startswith('$PAIR') and '*' in line:
                    body = line[1:line.index('*')]
                    cmd_str = body[4:].split(',')[0]
                    if cmd_str.isdigit():
                        cmd_id = int(cmd_str)
                        os.write(self.master_fd, nmea(f'PAIR001,{cmd_id},0'))
                        if cmd_id == 21:
                            os.write(self.master_fd, nmea('PAIR021,AG3352Q_V2.6.0.AG3352_20221230,S,N,0,0,0'))
                        elif cmd_id == 411:
                            os.write(self.master_fd, nmea('PAIR411,1'))
                        elif cmd_id == 401:
                            os.write(self.master_fd, nmea('PAIR401,2'))
                        elif cmd_id == 433:
                            os.write(self.master_fd, nmea('PAIR433,-1'))
                        elif cmd_id == 435:
                            os.write(self.master_fd, nmea('PAIR435,0'))
                        elif cmd_id == 437:
                            os.write(self.master_fd, nmea('PAIR437,0'))
                        elif cmd_id == 51:
                            os.write(self.master_fd, nmea('PAIR051,1000'))
                        elif cmd_id == 75:
                            os.write(self.master_fd, nmea('PAIR075,1'))
        return seen.decode('ascii', errors='ignore')

    def http_req(self, method, path, body=None, headers=None):
        c = http.client.HTTPConnection('127.0.0.1', self.http_port, timeout=5)
        try:
            c.request(method, path, body=body, headers=headers or {})
            r = c.getresponse()
            return r.status, r.read()
        finally:
            c.close()

    def test_waas_default_telemetry_rtcm_isolation_and_clean_exit(self):
        # 1. Startup automatically sends WAAS ON + RTCM3 OFF commands
        init_cmds = self.read_pty_and_ack(duration=0.8)
        self.assertIn('$PAIR410,1*22', init_cmds)
        self.assertIn('$PAIR400,2*20', init_cmds)
        self.assertIn('$PAIR432,-1*0F', init_cmds)
        self.assertIn('$PAIR021*39', init_cmds)

        # 2. Connect both TCP consumers: raw (:raw_port) and clean NMEA mirror (:nmea_port)
        raw_sock = socket.create_connection(('127.0.0.1', self.raw_port), timeout=2)
        nmea_sock = socket.create_connection(('127.0.0.1', self.nmea_port), timeout=2)
        self.addCleanup(raw_sock.close)
        self.addCleanup(nmea_sock.close)
        raw_sock.settimeout(1.0)
        nmea_sock.settimeout(1.0)
        time.sleep(0.05)

        # 3. Feed NMEA 4.11 sentences (WAAS fix, GSA, GSV, GST, EPE, RMC) + valid RTCM3 1074 frame
        rtcm_pkt = rtcm3_frame(1074, b'\x11\x22\x33\x44\x55\x66')
        sentences = (
            nmea('GNGGA,123456.000,3746.4940,N,12225.1640,W,2,10,0.85,42.5,M,-29.5,M,,') +
            nmea('GNRMC,123456.000,A,3746.4940,N,12225.1640,W,0.50,180.5,291126,,,D,V') +
            nmea('GNGSA,A,3,03,14,22,,,,,,,,,,1.40,0.85,1.12,1') +
            nmea('GPGSV,1,1,03,03,65,120,44,14,40,210,38,22,25,300,31,1') +
            nmea('GNGST,123456.000,0.90,1.20,0.80,45.0,0.75,0.65,1.35') +
            nmea('GNEPE,0.95,1.45') +
            rtcm_pkt
        )
        os.write(self.master_fd, sentences)
        time.sleep(0.15)

        # 4. Raw TCP stream receives BOTH NMEA and binary RTCM3 0xD3 frame; clean mirror receives ONLY NMEA
        raw_rx = raw_sock.recv(4096)
        nmea_rx = nmea_sock.recv(4096)
        self.assertIn(b'$GNGGA,', raw_rx)
        self.assertIn(rtcm_pkt, raw_rx)
        self.assertIn(b'$GNGGA,', nmea_rx)
        self.assertNotIn(b'\xd3', nmea_rx, 'clean NMEA mirror must never emit binary RTCM3 bytes')

        # 5. HTTP SPA & JSON status reflect full telemetry
        code, html = self.http_req('GET', '/')
        self.assertEqual(code, 200)
        self.assertIn(b'w1700k GNSS Viewer', html)

        code, raw = self.http_req('GET', '/api/status')
        self.assertEqual(code, 200)
        st = json.loads(raw)
        self.assertEqual(st['state'], 'fix')
        self.assertTrue(st['fix']['valid'])
        self.assertEqual(st['fix']['quality'], 2)
        self.assertEqual(st['fix']['quality_label'], 'WAAS / SBAS')
        self.assertTrue(st['fix']['differential'])
        self.assertAlmostEqual(st['fix']['lat'], 37.7749, places=4)
        self.assertAlmostEqual(st['fix']['lon'], -122.4194, places=4)
        self.assertAlmostEqual(st['fix']['alt_msl'], 42.5, places=2)
        self.assertEqual(st['control']['fw_version'], 'AG3352Q_V2.6.0.AG3352_20221230')
        self.assertEqual(st['control']['hw_sbas'], 1)
        self.assertEqual(st['control']['hw_dgps'], 2)
        self.assertEqual(st['control']['hw_rtcm_mode'], -1)
        self.assertEqual(st['sats_summary']['in_view'], 3)
        self.assertEqual(st['sats_summary']['max_snr'], 44)
        self.assertTrue(st['gst']['valid'])
        self.assertTrue(st['epe']['valid'])
        self.assertEqual(st['rtcm']['frames'], 1)
        self.assertEqual(st['rtcm']['bad_crc'], 0)
        self.assertEqual(st['rtcm']['types'][0]['type'], 1074)
        self.assertEqual(st['survey']['count'], 1)
        self.assertEqual(st['port']['raw_clients'], 1)
        self.assertEqual(st['port']['nmea_clients'], 1)

        # 6. Switch live to RTK MSM7 @ 5 Hz via POST /api/control
        code, resp = self.http_req(
            'POST', '/api/control',
            body=json.dumps({'mode': 'rtk_msm7', 'rate_ms': 200}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200, resp)
        self.assertTrue(json.loads(resp)['ok'])
        rtk_cmds = self.read_pty_and_ack(duration=0.6)
        self.assertIn(nmea('PAIR430,1').decode().strip(), rtk_cmds)
        self.assertIn(nmea('PAIR432,1').decode().strip(), rtk_cmds)
        self.assertIn(nmea('PAIR436,1').decode().strip(), rtk_cmds)
        self.assertIn(nmea('PAIR862,0,0,1151').decode().strip(), rtk_cmds)
        self.assertIn(nmea('PAIR050,200').decode().strip(), rtk_cmds)

        # 7. Timed pure-RTCM3 HTTP download (/api/rtcm/download?seconds=1)
        dl_res = {}

        def do_dl():
            c = http.client.HTTPConnection('127.0.0.1', self.http_port, timeout=5)
            try:
                c.request('GET', '/api/rtcm/download?seconds=1')
                r = c.getresponse()
                dl_res['status'] = r.status
                dl_res['disp'] = r.getheader('Content-Disposition', '')
                dl_res['body'] = r.read()
            finally:
                c.close()

        import threading
        t = threading.Thread(target=do_dl)
        t.start()
        time.sleep(0.15)
        rtcm_1077 = rtcm3_frame(1077, b'\xaa\xbb\xcc\xdd')
        os.write(self.master_fd, nmea('GNGGA,123457.000,3746.4940,N,12225.1640,W,2,10,0.85,42.5,M,-29.5,M,,') + rtcm_1077)
        t.join(timeout=4)
        self.assertFalse(t.is_alive(), 'timed RTCM3 download must close automatically')
        self.assertEqual(dl_res['status'], 200)
        self.assertIn('attachment', dl_res['disp'])
        self.assertEqual(dl_res['body'], rtcm_1077, 'RTCM3 download must contain pure validated RTCM3 frames only')

        # 8. Survey reset
        code, resp = self.http_req(
            'POST', '/api/control',
            body=json.dumps({'action': 'reset_survey'}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200)
        _, raw2 = self.http_req('GET', '/api/status')
        self.assertEqual(json.loads(raw2)['survey']['count'], 0)

        # 8. SIGTERM cleanly restores WAAS ON & RTCM3 OFF on the AG3352 before exit
        self.proc.terminate()
        exit_cmds = self.read_pty_and_ack(duration=0.8)
        self.assertEqual(self.proc.wait(timeout=3), 0)
        self.assertIn(nmea('PAIR862,0,0,1135').decode().strip(), exit_cmds)
        self.assertIn(nmea('PAIR430,0').decode().strip(), exit_cmds)
        self.assertIn(nmea('PAIR432,-1').decode().strip(), exit_cmds)
        self.assertIn(nmea('PAIR436,0').decode().strip(), exit_cmds)
        self.assertIn(nmea('PAIR410,1').decode().strip(), exit_cmds)
        self.assertIn(nmea('PAIR400,2').decode().strip(), exit_cmds)
        self.assertIn(nmea('PAIR357,0').decode().strip(), exit_cmds)
        self.assertIn(nmea('PAIR074,1').decode().strip(), exit_cmds)

    def test_rf_agc_aic_and_jamming_spectrum(self):
        init_cmds = self.read_pty_and_ack(duration=0.8)
        self.assertIn(nmea('PAIR075').decode().strip(), init_cmds)
        self.assertIn(nmea('PAIR357,1').decode().strip(), init_cmds)

        # Clean NMEA mirror must filter out $PAIRAGC and $PAIRJAM debug lines
        nmea_sock = socket.create_connection(('127.0.0.1', self.nmea_port), timeout=2)
        self.addCleanup(nmea_sock.close)
        nmea_sock.settimeout(1.0)
        time.sleep(0.05)

        # Feed 1 Hz $PAIRAGC + standard GGA
        os.write(
            self.master_fd,
            nmea('PAIRAGC,1261652,5137,5148,6266,6295,0,4,1') +
            nmea('GNGGA,123456.000,3746.4940,N,12225.1640,W,2,10,0.85,42.5,M,-29.5,M,,'),
        )
        time.sleep(0.15)
        nmea_rx = nmea_sock.recv(4096)
        self.assertIn(b'$GNGGA,', nmea_rx)
        self.assertNotIn(b'$PAIRAGC', nmea_rx)

        code, raw = self.http_req('GET', '/api/status')
        self.assertEqual(code, 200)
        st = json.loads(raw)
        self.assertEqual(st['control']['hw_aic'], 1)
        self.assertEqual(st['rf']['status'], 'clean')
        self.assertTrue(st['rf']['agc']['valid'])
        self.assertEqual(st['rf']['agc']['adc'], [5137, 5148, 6266, 6295])
        self.assertEqual(st['rf']['agc']['lna'], 0)
        self.assertEqual(st['rf']['agc']['pga'], 4)
        self.assertEqual(st['rf']['agc']['lock'], 1)
        self.assertEqual(st['rf']['agc']['hist'], [5711])

        # Toggle AIC OFF via /api/control
        code, resp = self.http_req(
            'POST', '/api/control',
            body=json.dumps({'aic': 0}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200, resp)
        aic_cmds = self.read_pty_and_ack(duration=0.4)
        self.assertIn(nmea('PAIR074,0').decode().strip(), aic_cmds)

        # Trigger L1 jamming scan via /api/control
        code, resp = self.http_req(
            'POST', '/api/control',
            body=json.dumps({'action': 'jam_scan', 'band': 0}),
            headers={'Content-Type': 'application/json'},
        )
        self.assertEqual(code, 200, resp)
        jam_cmds = self.read_pty_and_ack(duration=0.4)
        self.assertIn(nmea('PAIR392,0,1,0,2').decode().strip(), jam_cmds)

        # Feed realistic 10-sweep $PAIRJAM stream (with interleaved binary 0x04$+# + 0xD3 packets!)
        jam_stream = bytearray()
        jam_stream.extend(nmea('PAIRJAM,1,1,1573369900,10,410025,2046000,1'))
        chunk_lens = [49, 49, 49, 48, 36]
        for sw in range(10):
            jam_stream.extend(nmea('PAIRJAM,3,1'))
            for ch, clen in enumerate(chunk_lens):
                if ch == 4:
                    # Interleaved Airoha 0x232b binary packet with 0xD3 byte before chunk 5
                    jam_stream.extend(b'\x04$+#\x90\x01\xb2\xdc\xc7]\x08R\x00\x00\xd3\x00\x20\xff\x01\x02')
                seq = sw * 10 + ch + 1
                bins = [450] * clen
                if sw == 5 and ch == 0:
                    bins[10] = 5000  # ~20.9 dB CW spike near 1575.42 MHz
                jam_stream.extend(nmea(f'PAIRJAM,2,{seq},' + ','.join(str(v) for v in bins)))
        os.write(self.master_fd, bytes(jam_stream))
        # Completing sweep 10 must automatically trigger $PAIR004 hot start to exit $PAIR392
        exit_jam_cmds = self.read_pty_and_ack(duration=0.6)
        self.assertIn(nmea('PAIR004').decode().strip(), exit_jam_cmds)

        code, raw = self.http_req('GET', '/api/status')
        self.assertEqual(code, 200)
        st = json.loads(raw)
        self.assertEqual(st['rf']['status'], 'jamming')
        jam = st['rf']['jam']
        self.assertFalse(jam['scanning'])
        self.assertFalse(jam['err'])
        self.assertEqual(jam['sweeps_done'], 10)
        self.assertEqual(jam['sweeps_total'], 10)
        self.assertEqual(len(jam['bins']), 200)
        self.assertEqual(jam['floor'], 450)
        self.assertEqual(jam['peak'], 5000)
        self.assertGreater(jam['peak_db'], 20.0)
        self.assertGreater(jam['peak_mhz'], 1575.0)
        self.assertLess(jam['peak_mhz'], 1576.0)
        # Ensure $PAIRJAM,2 chunks did not flood raw_tail or leak to :nmea_port
        self.assertFalse(any('$PAIRJAM,2,' in line for line in st['nmea']['tail']))
        self.assertEqual(st['nmea']['bad'], 0)


class GpsViewScriptTest(unittest.TestCase):
    def test_script_syntax_and_args(self):
        res = subprocess.run(['sh', '-n', str(GPSVIEW_SCRIPT)], capture_output=True, text=True)
        self.assertEqual((res.returncode, res.stderr), (0, ''))
        with tempfile.TemporaryDirectory() as td:
            net = Path(td) / 'network.conf'
            net.write_text('EXPORT_ADDRESS=10.77.0.1/24\n')
            conf = Path(td) / 'gpsview.conf'
            conf.write_text('GPSVIEW_PORT=57019\nGPSVIEW_RAW_PORT=57020\nGPSVIEW_MODE=waas\n')
            env = dict(os.environ, W1700K_NETWORK_CONF=str(net), W1700K_GPSVIEW_CONF=str(conf),
                       W1700K_GPSVIEW_RUN=str(Path(td) / 'run'))
            ares = subprocess.run(['sh', str(GPSVIEW_SCRIPT), 'args'], capture_output=True, text=True, env=env)
            self.assertEqual(ares.returncode, 0, ares.stderr)
            args = ares.stdout.splitlines()
            self.assertEqual(args[args.index('--listen') + 1], '10.77.0.1')
            self.assertEqual(args[args.index('--port') + 1], '57019')
            self.assertEqual(args[args.index('--raw-port') + 1], '57020')
            self.assertEqual(args[args.index('--mode') + 1], 'waas')


if __name__ == '__main__':
    unittest.main()
