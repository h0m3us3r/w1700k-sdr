# SPDX-License-Identifier: MIT
"""End-to-end tests for w1700k-sigwatchd (tri-band Wi-Fi PCAPng/PPI, passive BGAPI BLE over PTY,
ASTM F3411 Remote ID, Flock/Axon/Meta/AirTag/Skimmer/Flipper/Deauth/BLE-spam detection,
Eye Spy threat score, and Live Scope HTTP/JSON/Rules API)."""
import http.client
import json
import os
from pathlib import Path
import pty
import socket
import struct
import subprocess
import tempfile
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
SIGWATCH_BIN = ROOT / 'services/sigwatch/build/host/w1700k-sigwatchd'


def ppi_header(freq_mhz, rssi_dbm, lat=None, lon=None):
    common = struct.pack('<HHQHHHHBBbB', 2, 20, 0, 1, 12, freq_mhz, 0x00c0, 0, 0, rssi_dbm, 0x80)
    gps = b''
    if lat is not None and lon is not None:
        lat_f = int(round(lat * 1e7)) + 1800000000
        lon_f = int(round(lon * 1e7)) + 1800000000
        gbody = struct.pack('<BBHI III', 2, 0, 20, 0x0007, 0x0002, lat_f, lon_f)
        gps = struct.pack('<HH', 30002, len(gbody)) + gbody
    total = 8 + len(common) + len(gps)
    return struct.pack('<BBHI', 0, 0, total, 105) + common + gps


def pcapng_block(btype, body):
    pad = (-len(body)) & 3
    blen = 12 + len(body) + pad
    return struct.pack('<II', btype, blen) + body + (b'\x00' * pad) + struct.pack('<I', blen)


def pcapng_preamble(linktype=192):
    shb = pcapng_block(0x0a0d0d0a, struct.pack('<IHHq', 0x1a2b3c4d, 1, 0, -1))
    idb = pcapng_block(0x00000001, struct.pack('<HHI', linktype, 0, 262144))
    return shb + idb


def pcapng_epb(pkt_bytes):
    body = struct.pack('<IIIII', 0, 0, 0, len(pkt_bytes), len(pkt_bytes)) + pkt_bytes
    return pcapng_block(0x00000006, body)


def wifi_mgmt(subtype, sa, bssid=None, ssid=None, extra_ies=b'', body_raw=None):
    bssid = bssid or sa
    fc = (subtype << 4)
    hdr = struct.pack('<HH6s6s6sH', fc, 0, b'\xff' * 6, sa, bssid, 0)
    if body_raw is not None:
        return hdr + body_raw + b'\x00\x00\x00\x00'
    fixed = b'\x00' * 12 if subtype in (0x08, 0x05) else b''
    ies = b''
    if ssid is not None:
        sb = ssid.encode('ascii')
        ies += bytes([0, len(sb)]) + sb
    ies += extra_ies
    return hdr + fixed + ies + b'\x00\x00\x00\x00'


def odid_basic_id(uas_id):
    raw = uas_id.encode('ascii')[:20].ljust(20, b'\x00')
    return bytes([0x02, 0x12]) + raw + b'\x00\x00\x00'


def odid_location(lat, lon, alt_m=120.0):
    lat_i = int(round(lat * 1e7))
    lon_i = int(round(lon * 1e7))
    alt_u = int(round((alt_m + 1000.0) * 2.0))
    return struct.pack('<BBBBbiiHHHBBHBB', 0x12, 0x20, 90, 40, 0, lat_i, lon_i, alt_u, alt_u, 0, 0, 0, 0, 0, 0)


def odid_system(plat, plon):
    return struct.pack('<BBii', 0x42, 0x00, int(round(plat * 1e7)), int(round(plon * 1e7))) + b'\x00' * 15


def odid_pack(msgs):
    return bytes([0xf2, 25, len(msgs)]) + b''.join(msgs)


def bgapi_evt_legacy(mac_be, rssi_dbm, ad_bytes, addr_type=0, ch=37):
    mac_le = bytes(reversed(mac_be))
    body = struct.pack('<B6sBBbBB6sB', 0x03, mac_le, addr_type, 0xff, rssi_dbm, ch, 0, b'\x00' * 6, len(ad_bytes)) + ad_bytes
    return bytes([0xa0 | (len(body) >> 8), len(body) & 0xff, 0x05, 0x00]) + body


class FakeBGAPI:
    """Mock EFR32MG21 BGAPI v6.2.0 responder over PTY master fd."""
    def __init__(self, master_fd, events_to_send):
        self.fd = master_fd
        self.events = list(events_to_send)
        self.passive_mode_seen = None
        self.started = False
        self.stop_evt = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def start(self):
        self.thread.start()

    def stop(self):
        self.stop_evt.set()
        self.thread.join(timeout=2)

    def _read_exact(self, n):
        buf = bytearray()
        while len(buf) < n and not self.stop_evt.is_set():
            try:
                chunk = os.read(self.fd, n - len(buf))
                if not chunk:
                    return None
                buf.extend(chunk)
            except OSError:
                time.sleep(0.01)
        return bytes(buf) if len(buf) == n else None

    def _send_resp(self, cls, cmd, payload):
        hdr = bytes([0x20 | (len(payload) >> 8), len(payload) & 0xff, cls, cmd])
        os.write(self.fd, hdr + payload)

    def _run(self):
        while not self.stop_evt.is_set():
            hdr = self._read_exact(4)
            if not hdr:
                break
            plen = ((hdr[0] & 7) << 8) | hdr[1]
            cls, cmd = hdr[2], hdr[3]
            body = self._read_exact(plen) if plen else b''
            if body is None:
                break
            if (cls, cmd) == (0x01, 0x00):  # system_hello
                self._send_resp(cls, cmd, b'\x00\x00')
            elif (cls, cmd) == (0x01, 0x1b):  # system_get_version
                self._send_resp(cls, cmd, struct.pack('<HHHHHII', 0, 6, 2, 0, 212, 0, 0x1234))
            elif (cls, cmd) == (0x05, 0x05):  # scanner_stop
                self._send_resp(cls, cmd, b'\x00\x00')
            elif (cls, cmd) == (0x05, 0x06):  # scanner_set_parameters
                self.passive_mode_seen = body[0] if body else None
                self._send_resp(cls, cmd, b'\x00\x00')
            elif (cls, cmd) == (0x05, 0x03):  # scanner_start
                self._send_resp(cls, cmd, b'\x00\x00')
                self.started = True
                for ev in self.events:
                    os.write(self.fd, ev)
                    time.sleep(0.003)


class SigWatchTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not SIGWATCH_BIN.is_file():
            subprocess.run(['uv', 'run', str(ROOT / 'services/sigwatch/build.py'), 'host'], check=True)

    def _free_port(self):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(('127.0.0.1', 0))
            return s.getsockname()[1]

    def _http(self, port, method, path, body=None):
        c = http.client.HTTPConnection('127.0.0.1', port, timeout=5)
        try:
            hdrs = {'Content-Type': 'application/json'} if body is not None else {}
            c.request(method, path, body=body, headers=hdrs)
            r = c.getresponse()
            return r.status, r.read()
        finally:
            c.close()

    def test_triband_wifi_and_passive_ble_detection_and_rules_api(self):
        wifi_port = self._free_port()
        http_port = self._free_port()
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)
        rules_file = Path(td.name) / 'rules.jsonl'
        status_file = Path(td.name) / 'status.json'

        # Build tri-band PCAPng Wi-Fi stream
        rid_pack = odid_pack([
            odid_basic_id('1581F5BKD2345678'),
            odid_location(37.7749, -122.4194, 85.0),
            odid_system(37.7700, -122.4100),
        ])
        rid_ie = bytes([221, 5 + len(rid_pack), 0xfa, 0x0b, 0xbc, 0x0d, 0x01]) + rid_pack
        nan_sinfo = bytes([0x01]) + odid_basic_id('NAN-DRONE-999')
        nan_attr = bytes([0x88, 0x69, 0x19, 0x9d, 0x92, 0x09, 1, 0, 0x10, len(nan_sinfo)]) + nan_sinfo
        nan_body = bytes([0x04, 0x09, 0x50, 0x6f, 0x9a, 0x13, 0x03]) + struct.pack('<H', len(nan_attr)) + nan_attr

        wifi_pkts = [
            # 2.4 GHz Flock ALPR with GPS tag
            ppi_header(2437, -58, 37.775, -122.418) + wifi_mgmt(0x08, bytes.fromhex('b41e52010203'), ssid='Flock-A1B2C3'),
            # 5 GHz Axon BWC
            ppi_header(5180, -64) + wifi_mgmt(0x08, bytes.fromhex('0025df112233'), ssid='AxonBody3-99'),
            # 6 GHz ambient AP
            ppi_header(6135, -72) + wifi_mgmt(0x08, bytes.fromhex('02aa00000001'), ssid='Home6G'),
            # 2.4 GHz Drone Remote ID Beacon
            ppi_header(2437, -60) + wifi_mgmt(0x08, bytes.fromhex('123456789abc'), ssid='DroneAP', extra_ies=rid_ie),
            # 2.4 GHz Drone Remote ID NAN
            ppi_header(2437, -62) + wifi_mgmt(0x0d, bytes.fromhex('223456789abd'), body_raw=nan_body),
        ]
        # Add 14 deauth frames to trigger deauth flood alert
        for _ in range(14):
            wifi_pkts.append(ppi_header(2412, -55) + wifi_mgmt(0x0c, bytes.fromhex('aa0011223344'), body_raw=b'\x07\x00'))
        # Single-sweep IoT scan (ch 1..7 once) must NOT false-trigger Flock probe cadence
        for ch in range(1, 8):
            wifi_pkts.append(ppi_header(2407 + 5 * ch, -68) + wifi_mgmt(0x04, bytes.fromhex('446132010203'), ssid=''))
        # Repeated 2-cycle ascending wildcard probe sweep (Flock-like cadence) MUST trigger
        for _cycle in range(2):
            for ch in range(1, 8):
                wifi_pkts.append(ppi_header(2407 + 5 * ch, -66) + wifi_mgmt(0x04, bytes.fromhex('02bbccddeeff'), ssid=''))

        wifi_stream = pcapng_preamble(192) + b''.join(pcapng_epb(p) for p in wifi_pkts)

        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(('127.0.0.1', wifi_port))
        srv.listen(2)
        srv.settimeout(5.0)
        self.addCleanup(srv.close)

        def wifi_serve():
            try:
                conn, _ = srv.accept()
                conn.sendall(wifi_stream)
                time.sleep(3.0)
                conn.close()
            except OSError:
                pass

        t_wifi = threading.Thread(target=wifi_serve, daemon=True)
        t_wifi.start()

        # Build passive BGAPI BLE events
        flock_uuid128_le = bytes(reversed(bytes.fromhex('e8ccbb38953246a89fe51814df172e6f')))
        ble_rid_ad = bytes([1 + 2 + 2 + 25, 0x16, 0xfa, 0xff, 0x0d, 0x01]) + odid_basic_id('BLE-UAS-777')
        ble_events = [
            # Ray-Ban Meta Smart Glasses (0xFD5F)
            bgapi_evt_legacy(bytes.fromhex('c1c2c3c4c5c6'), -52, bytes([3, 0x03, 0x5f, 0xfd])),
            # Flock Safety BLE 128-bit UUID
            bgapi_evt_legacy(bytes.fromhex('d1d2d3d4d5d6'), -61, bytes([17, 0x07]) + flock_uuid128_le),
            # Raven 0x3100
            bgapi_evt_legacy(bytes.fromhex('e1e2e3e4e5e6'), -65, bytes([3, 0x03, 0x00, 0x31])),
            # Apple AirTag DULT separated beacon
            bgapi_evt_legacy(bytes.fromhex('f1f2f3f4f5f6'), -59, bytes([29, 0xff, 0x4c, 0x00, 0x12, 0x19]) + b'\x10' + b'\x00' * 23, addr_type=1),
            # BT Card Skimmer HC-05
            bgapi_evt_legacy(bytes.fromhex('112233445566'), -50, bytes([6, 0x09]) + b'HC-05'),
            # Flipper Zero (0x3082)
            bgapi_evt_legacy(bytes.fromhex('778899aabbcc'), -48, bytes([3, 0x03, 0x82, 0x30])),
            # Drone Remote ID over BLE 0xFFFA
            bgapi_evt_legacy(bytes.fromhex('334455667788'), -63, ble_rid_ad),
        ]
        # Add 30 AppleJuice random-MAC BLE spam advs -> must be damped into single RF_ATTACK alert
        for i in range(30):
            mac = bytes([0xee, 0x00, 0x00, 0x00, (i >> 8) & 0xff, i & 0xff])
            ble_events.append(bgapi_evt_legacy(mac, -45, bytes([7, 0xff, 0x4c, 0x00, 0x07, 0x19, 0x01, 0x02]), addr_type=1))

        master_fd, slave_fd = pty.openpty()
        slave_path = os.ttyname(slave_fd)
        self.addCleanup(lambda: os.close(master_fd))
        self.addCleanup(lambda: os.close(slave_fd))
        fake_ble = FakeBGAPI(master_fd, ble_events)
        fake_ble.start()
        self.addCleanup(fake_ble.stop)

        proc = subprocess.Popen(
            [
                str(SIGWATCH_BIN),
                '--listen', '127.0.0.1', '--port', str(http_port),
                '--wifi-host', '127.0.0.1', '--wifi-port', str(wifi_port),
                '--ble-dev', slave_path, '--ble-baud', '115200',
                '--no-dfs',
                '--rules', str(rules_file),
                '--status', str(status_file),
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        def cleanup_proc():
            proc.terminate()
            proc.wait(timeout=3)
            proc.stdout.close()
            proc.stderr.close()

        self.addCleanup(cleanup_proc)

        # Wait until both Wi-Fi and BLE packets are processed
        st = None
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            try:
                code, raw = self._http(http_port, 'GET', '/api/status')
                if code == 200:
                    st = json.loads(raw)
                    if st['wifi_frames'] >= len(wifi_pkts) and st['ble_advs'] >= len(ble_events):
                        break
            except OSError:
                pass
            time.sleep(0.05)

        self.assertIsNotNone(st)
        # Verify strictly passive BLE scan mode (0 = passive, zero SCAN_REQ)
        self.assertEqual(fake_ble.passive_mode_seen, 0, 'BLE scanner MUST configure passive mode=0')
        self.assertTrue(fake_ble.started)
        self.assertTrue(st['ble_connected'])
        self.assertIn('6.2.0', st['ble_version'])

        # Tri-band Wi-Fi counters
        self.assertGreaterEqual(st['wifi_2g'], 1)
        self.assertGreaterEqual(st['wifi_5g'], 1)
        self.assertGreaterEqual(st['wifi_6g'], 1)
        self.assertGreaterEqual(st['rid_decoded'], 3)
        self.assertGreaterEqual(st['deauth_frames'], 14)
        self.assertGreaterEqual(st['spam_suppressed'], 5)
        self.assertEqual(st['threat_level'], 'ALERT')
        self.assertTrue(st['gps']['valid'])
        self.assertAlmostEqual(st['gps']['lat'], 37.775, places=2)

        # Verify sightings & decoded Remote ID fields
        code, sraw = self._http(http_port, 'GET', '/api/sightings?matches=1')
        self.assertEqual(code, 200)
        sightings = {s['mac']: s for s in json.loads(sraw)['sightings']}
        self.assertEqual(sightings['b4:1e:52:01:02:03']['category'], 'ALPR')
        self.assertEqual(sightings['00:25:df:11:22:33']['category'], 'LE_GEAR')
        self.assertEqual(sightings['c1:c2:c3:c4:c5:c6']['category'], 'GLASSES_CAM')
        self.assertEqual(sightings['d1:d2:d3:d4:d5:d6']['category'], 'ALPR')
        self.assertEqual(sightings['e1:e2:e3:e4:e5:e6']['category'], 'ALPR')
        self.assertEqual(sightings['f1:f2:f3:f4:f5:f6']['category'], 'TRACKER')
        self.assertEqual(sightings['11:22:33:44:55:66']['category'], 'SKIMMER')
        self.assertEqual(sightings['77:88:99:aa:bb:cc']['category'], 'RF_ATTACK')
        self.assertEqual(sightings['02:bb:cc:dd:ee:ff']['rule_id'], 'alpr-probe-cadence')
        # Single-sweep IoT client must NOT false-trigger ALPR
        self.assertNotIn('44:61:32:01:02:03', sightings)

        # ASTM F3411 Drone Remote ID across Beacon, NAN, and BLE
        self.assertEqual(sightings['12:34:56:78:9a:bc']['rid']['uas_id'], '1581F5BKD2345678')
        self.assertAlmostEqual(sightings['12:34:56:78:9a:bc']['rid']['pilot_lat'], 37.77, places=2)
        self.assertEqual(sightings['22:34:56:78:9a:bd']['rid']['uas_id'], 'NAN-DRONE-999')
        self.assertEqual(sightings['33:44:55:66:77:88']['rid']['uas_id'], 'BLE-UAS-777')

        # Alerts include deauth flood and BLE spam storm
        code, araw = self._http(http_port, 'GET', '/api/alerts')
        self.assertEqual(code, 200)
        alert_ids = {a['rule_id'] for a in json.loads(araw)['alerts']}
        self.assertIn('rf-deauth-flood', alert_ids)
        self.assertIn('rf-ble-spam', alert_ids)

        # Live Scope HTML served on /
        code, html = self._http(http_port, 'GET', '/')
        self.assertEqual(code, 200)
        self.assertIn(b'w1700k-sigwatchd', html)

        # Runtime custom rule CRUD + persistence + Allowlist suppression
        code, resp = self._http(http_port, 'POST', '/api/rules', json.dumps({
            'action': 'add', 'id': 'usr-test', 'name': 'Test OUI',
            'category': 'WATCHLIST', 'tier': 'HIGH', 'weight': 5,
            'kind': 'oui', 'value': 'de:ad:00',
        }))
        self.assertEqual(code, 200, resp)
        code, resp = self._http(http_port, 'POST', '/api/rules', json.dumps({
            'action': 'add_allow', 'value': 'b4:1e:52:01:02:03', 'note': 'Known test',
        }))
        self.assertEqual(code, 200, resp)
        code, sraw2 = self._http(http_port, 'GET', '/api/sightings?matches=1')
        s2 = {s['mac']: s for s in json.loads(sraw2)['sightings']}
        self.assertTrue(s2['b4:1e:52:01:02:03']['allowlisted'])
        self.assertTrue(rules_file.is_file())

        # Clear resets score & sightings
        code, _ = self._http(http_port, 'POST', '/api/clear', '{}')
        self.assertEqual(code, 200)
        code, st_after = self._http(http_port, 'GET', '/api/status')
        self.assertEqual(json.loads(st_after)['threat_score'], 0)

    def test_ble_normal_apple_devices_do_not_false_trigger_spam(self):
        http_port = self._free_port()
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)

        # 3 normal nearby Apple devices sending 45 Continuity packets total (only 3 distinct MACs!)
        ble_events = []
        for _ in range(15):
            for idx in range(3):
                mac = bytes([0xdd, 0x11, 0x22, 0x33, 0x44, idx])
                ble_events.append(bgapi_evt_legacy(mac, -60, bytes([7, 0xff, 0x4c, 0x00, 0x0f, 0x05, 0x01, 0x02]), addr_type=1))

        master_fd, slave_fd = pty.openpty()
        slave_path = os.ttyname(slave_fd)
        self.addCleanup(lambda: os.close(master_fd))
        self.addCleanup(lambda: os.close(slave_fd))
        fake_ble = FakeBGAPI(master_fd, ble_events)
        fake_ble.start()
        self.addCleanup(fake_ble.stop)

        proc = subprocess.Popen(
            [
                str(SIGWATCH_BIN),
                '--listen', '127.0.0.1', '--port', str(http_port),
                '--no-wifi', '--no-dfs', '--ble-dev', slave_path, '--ble-baud', '115200',
                '--rules', str(Path(td.name) / 'r.jsonl'),
                '--status', str(Path(td.name) / 's.json'),
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )

        def cleanup_proc():
            proc.terminate()
            proc.wait(timeout=3)
            proc.stdout.close()
            proc.stderr.close()

        self.addCleanup(cleanup_proc)

        st = None
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            try:
                code, raw = self._http(http_port, 'GET', '/api/status')
                if code == 200:
                    st = json.loads(raw)
                    if st['ble_advs'] >= len(ble_events):
                        break
            except OSError:
                pass
            time.sleep(0.05)

        self.assertIsNotNone(st)
        self.assertEqual(st['spam_suppressed'], 0, 'Normal nearby Apple devices must not trigger BLE spam')
        self.assertEqual(st['alerts'], 0)
        self.assertEqual(st['threat_level'], 'CLEAR')

    def test_dfs_rdd_pulse_classification_and_api(self):
        http_port = self._free_port()
        td = tempfile.TemporaryDirectory()
        self.addCleanup(td.cleanup)

        # Build hardware-format 16-byte RDD ring records (w0, w1, meta, seq) over a PTY
        def dfs_rec(freq_mhz, rssi_dbm, ts_ticks_2m5, seq, width_raw=0, power_raw=0x78, test=False):
            meta = (freq_mhz & 0xffff) | ((rssi_dbm & 0xff) << 16) | ((1 << 25) if freq_mhz >= 4000 else 0)
            if test:
                w0, w1 = 0xccccdddd, 0xaaaabbbb
                meta |= (1 << 24)
            else:
                w0 = ((power_raw & 0xff) << 24) | 0x00000b98
                w1 = ((ts_ticks_2m5 & 0x03ffffff) << 6) | (width_raw & 0x3f)
            return struct.pack('<IIII', w0, w1, meta, seq)

        master_fd, slave_fd = pty.openpty()
        slave_path = os.ttyname(slave_fd)
        self.addCleanup(lambda: os.close(master_fd))
        self.addCleanup(lambda: os.close(slave_fd))

        proc = subprocess.Popen(
            [
                str(SIGWATCH_BIN),
                '--listen', '127.0.0.1', '--port', str(http_port),
                '--no-wifi', '--no-ble',
                '--dfs-dev', slave_path, '--dfs-freq', '5260', '--dfs-dwell', '500',
                '--rules', str(Path(td.name) / 'r.jsonl'),
                '--status', str(Path(td.name) / 's.json'),
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )

        def cleanup_proc():
            proc.terminate()
            proc.wait(timeout=3)
            proc.stdout.close()
            proc.stderr.close()

        self.addCleanup(cleanup_proc)

        # Wait until HTTP & DFS ingest are live
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline:
            try:
                code, raw = self._http(http_port, 'GET', '/api/status')
                if code == 200 and json.loads(raw).get('dfs_connected'):
                    break
            except OSError:
                pass
            time.sleep(0.05)

        # 1. Irregular ambient pulses must NOT false-trigger radar detection
        t0 = 100000
        ambient = b''.join([
            dfs_rec(5260, -74, t0, 1),
            dfs_rec(5260, -72, t0 + 5250, 2),      # +2100 us
            dfs_rec(5260, -75, t0 + 29500, 3),     # +9700 us
        ])
        os.write(master_fd, ambient)
        deadline = time.monotonic() + 3.0
        st = None
        while time.monotonic() < deadline:
            _, raw = self._http(http_port, 'GET', '/api/status')
            st = json.loads(raw)
            if st['dfs_pulses'] >= 3:
                break
            time.sleep(0.05)
        self.assertEqual(st['dfs_pulses'], 3)
        self.assertEqual(st['dfs_radar_events'], 0, 'Irregular ambient pulses must not trigger radar')
        self.assertEqual(st['alerts'], 0)

        # 2. FCC Type 0 radar train: 6 pulses at 1428 us PRI (3570 ticks @ 2.5 MHz) on 5260 MHz (ch 52)
        t_rad = t0 + 200000
        radar = b''.join(dfs_rec(5260, -64, t_rad + i * 3570, 10 + i) for i in range(6))
        os.write(master_fd, radar)
        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline:
            _, raw = self._http(http_port, 'GET', '/api/status')
            st = json.loads(raw)
            if st['dfs_radar_events'] >= 1:
                break
            time.sleep(0.05)

        self.assertGreaterEqual(st['dfs_pulses'], 9)
        self.assertEqual(st['dfs_radar_events'], 1)
        self.assertGreaterEqual(st['categories']['DFS_RADAR'], 1)
        self.assertGreaterEqual(st['threat_score'], 4)

        code, dfs_raw = self._http(http_port, 'GET', '/api/dfs')
        self.assertEqual(code, 200)
        dfs_doc = json.loads(dfs_raw)
        radar_evs = [ev for ev in dfs_doc['events'] if ev['is_radar']]
        self.assertTrue(radar_evs)
        self.assertIn('FCC Type 0', radar_evs[0]['kind'])
        self.assertAlmostEqual(radar_evs[0]['pri_us'], 1428, delta=15)
        self.assertEqual(radar_evs[0]['channel'], 52)

        # Sighting & alert exist for synthetic DFS channel MAC df:50:14:8c:00:34
        _, sraw = self._http(http_port, 'GET', '/api/sightings?matches=1')
        sights = {s['mac']: s for s in json.loads(sraw)['sightings']}
        self.assertIn('df:50:14:8c:00:34', sights)
        self.assertEqual(sights['df:50:14:8c:00:34']['category'], 'DFS_RADAR')
        self.assertEqual(sights['df:50:14:8c:00:34']['radio'], 'DFS')

        # 3. POST /api/dfs tune + invalid frequency validation + HW self-test pulse
        code, _ = self._http(http_port, 'POST', '/api/dfs', json.dumps({'action': 'tune', 'freq_mhz': 9999}))
        self.assertEqual(code, 400)
        code, resp = self._http(http_port, 'POST', '/api/dfs', json.dumps({'action': 'tune', 'freq_mhz': 5500}))
        self.assertEqual(code, 200, resp)
        score_before_test = st['threat_score']
        code, resp = self._http(http_port, 'POST', '/api/dfs', json.dumps({'action': 'test_pulse'}))
        self.assertEqual(code, 200, resp)

        deadline = time.monotonic() + 3.0
        while time.monotonic() < deadline:
            _, raw = self._http(http_port, 'GET', '/api/status')
            st2 = json.loads(raw)
            if st2['dfs_test_pulses'] >= 1 and st2['dfs_freq_mhz'] == 5500:
                break
            time.sleep(0.05)
        self.assertEqual(st2['dfs_freq_mhz'], 5500)
        self.assertEqual(st2['dfs_target_freq_mhz'], 5500)
        self.assertEqual(st2['dfs_test_pulses'], 1)
        self.assertEqual(st2['threat_score'], score_before_test, 'HW test pulse must not increase threat score')

        _, araw = self._http(http_port, 'GET', '/api/alerts')
        alert_ids = {a['rule_id'] for a in json.loads(araw)['alerts']}
        self.assertIn('dfs-radar-pri', alert_ids)
        self.assertIn('dfs-hw-test', alert_ids)

        # 4. Clear resets DFS counters and ring
        code, _ = self._http(http_port, 'POST', '/api/clear', '{}')
        self.assertEqual(code, 200)
        _, raw_clr = self._http(http_port, 'GET', '/api/dfs')
        clr = json.loads(raw_clr)
        self.assertEqual(clr['pulses'], 0)
        self.assertEqual(clr['radar_events'], 0)
        self.assertEqual(clr['events'], [])


if __name__ == '__main__':
    unittest.main()
