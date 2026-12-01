# SPDX-License-Identifier: MIT
"""Unit tests for the full-duplex 3-band TX SDR service (services/tx/)."""
import os
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
TX_DIR = ROOT / 'services/tx'
OVERLAY = ROOT / 'platform/rootfs/overlay'


class TxServiceTests(unittest.TestCase):
    def test_overlay_and_defaults_are_safe(self):
        script = OVERLAY / 'usr/sbin/w1700k-tx'
        conf = OVERLAY / 'etc/w1700k/tx.conf'
        self.assertTrue(script.is_file())
        self.assertTrue(os.access(script, os.X_OK))
        text = conf.read_text()
        self.assertIn('TX_ENABLE=0', text)
        self.assertIn('TX_MODE=loopback', text)

    def test_inittab_wires_tx_run(self):
        inittab = (OVERLAY / 'etc/inittab').read_text()
        self.assertIn('::respawn:/usr/sbin/w1700k-tx run', inittab)

    def test_dsp_and_wm_blobs_fit_in_tcm_and_sram(self):
        dsp_bin = TX_DIR / 'build/gen/dsp_tx.bin'
        wm_bin = TX_DIR / 'build/gen/wm_helper.bin'
        if not dsp_bin.is_file() or not wm_bin.is_file():
            self.skipTest('services/tx blobs not built yet')
        self.assertGreater(dsp_bin.stat().st_size, 1024)
        self.assertLessEqual(dsp_bin.stat().st_size, 65536)
        self.assertGreater(wm_bin.stat().st_size, 64)
        self.assertLessEqual(wm_bin.stat().st_size, 1024)

    def test_host_binary_usage(self):
        binary = TX_DIR / 'build/host/w1700k-txd'
        if not binary.is_file():
            self.skipTest('services/tx host binary not built yet')
        res = subprocess.run([str(binary)], capture_output=True, text=True)
        self.assertEqual(res.returncode, 2)
        self.assertIn('w1700k-txd', res.stderr)
        self.assertIn('autocal', res.stderr)
        self.assertIn('serve', res.stderr)


if __name__ == '__main__':
    unittest.main()
