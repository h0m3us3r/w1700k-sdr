# SPDX-License-Identifier: MIT
"""Unit tests for the tri-band hardware MAC monitor ring parser and w1700k-sniffer args."""
import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SNIFFER_SRC = ROOT / 'services' / 'sniffer' / 'src'
COMMON_SRC = ROOT / 'services' / 'common' / 'src'
TESTS_DIR = ROOT / 'services' / 'sniffer' / 'tests'
SCRIPT = ROOT / 'platform' / 'rootfs' / 'overlay' / 'usr' / 'sbin' / 'w1700k-sniffer'


class MacMonTest(unittest.TestCase):
    def test_record_parser_c(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp, 'mac_mon_check')
            cmd = [
                os.environ.get('CC', 'cc'),
                '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-pthread',
                f'-I{SNIFFER_SRC}', f'-I{COMMON_SRC}',
                f'-I{ROOT / "include"}', f'-I{ROOT / "include" / "uapi"}', f'-I{ROOT / "firmware"}',
                str(TESTS_DIR / 'mac_mon_check.c'),
                str(SNIFFER_SRC / 'mac_mon.c'),
                str(SNIFFER_SRC / 'capture.c'),
                str(SNIFFER_SRC / 'crc.c'),
                str(COMMON_SRC / 'radio.c'),
                '-o', str(exe), '-lm',
            ]
            subprocess.run(cmd, check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout
            self.assertIn('mac_mon_check: ok', out)

    def test_sniffer_script_triband_args(self):
        with tempfile.TemporaryDirectory() as tmp:
            conf = Path(tmp, 'sniffer.conf')
            conf.write_text('SNIFFER_TRIBAND=1\nSNIFFER_MAC_DWELL_MS=120\nSNIFFER_GPS=0\n')
            env = dict(os.environ, W1700K_SNIFFER_CONF=str(conf), W1700K_NETWORK_CONF=str(Path(tmp, 'none')))
            out = subprocess.run([str(SCRIPT), 'args'], check=True, capture_output=True, text=True, env=env).stdout
            args = out.splitlines()
            self.assertIn('--triband', args)
            idx = args.index('--mac-dwell-ms')
            self.assertEqual(args[idx + 1], '120')

            conf.write_text('SNIFFER_TRIBAND=0\nSNIFFER_GPS=0\n')
            out = subprocess.run([str(SCRIPT), 'args'], check=True, capture_output=True, text=True, env=env).stdout
            self.assertNotIn('--triband', out.splitlines())


if __name__ == '__main__':
    unittest.main()
