# SPDX-License-Identifier: MIT
"""The unit's network script (platform/rootfs/overlay/usr/sbin/w1700k-network), run as it is
against an `ip` that only writes down what it is asked: which interface is the management
port goes by the board, as the device tree the system was started with names it."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / 'platform')]
import boards  # noqa: E402
import images  # noqa: E402

OVERLAY = ROOT / 'platform/rootfs/overlay'
SCRIPT = OVERLAY / 'usr/sbin/w1700k-network'
SHIPPED = OVERLAY / 'etc/w1700k/network.conf'
DTS = ROOT / 'platform/linux/dts'


class Roles(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        (self.tmp / 'bin').mkdir()
        ip = self.tmp / 'bin/ip'
        ip.write_text(f'#!/bin/sh\necho "$*" >> {self.tmp}/asked\n')
        ip.chmod(0o755)
        (self.tmp / 'tree').mkdir()

    def run_on(self, compatible, conf=None):
        """What the script asked of `ip` on a unit whose tree begins with `compatible`."""
        (self.tmp / 'tree/compatible').write_bytes(
            b''.join(name.encode() + b'\0' for name in (compatible, 'airoha,an7581', 'airoha,en7581')))
        (self.tmp / 'asked').write_text('')
        env = dict(os.environ, PATH=f'{self.tmp}/bin:{os.environ["PATH"]}', W1700K_TREE=str(self.tmp / 'tree'),
                   W1700K_NETWORK_CONF=str(conf or SHIPPED))
        result = subprocess.run(['sh', str(SCRIPT)], env=env, capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr)
        return (self.tmp / 'asked').read_text().splitlines()

    def test_each_board_gets_its_own_management_port(self):
        for board in boards.ALL:
            with self.subTest(board=board.key):
                self.assertEqual(self.run_on(board.tree), [
                    f'link set {board.mgmt_if} up',
                    f'address replace 192.168.1.1/24 dev {board.mgmt_if}',
                    'link set eth1 mtu 9216', 'link set eth1 up', 'address replace 10.77.0.1/24 dev eth1'])
        self.assertEqual({board.key: board.mgmt_if for board in boards.ALL},
                         {'w1700k': 'lan3', 'xr1710g': 'lan3', 'w1701k': 'eth2'})

    def test_a_tree_that_names_no_known_board_is_taken_for_a_w1700k(self):
        self.assertEqual(self.run_on('someone,else')[0], 'link set lan3 up')
        (self.tmp / 'tree/compatible').unlink()
        env = dict(os.environ, PATH=f'{self.tmp}/bin:{os.environ["PATH"]}', W1700K_TREE=str(self.tmp / 'tree'),
                   W1700K_NETWORK_CONF=str(SHIPPED))
        self.assertEqual(subprocess.run(['sh', str(SCRIPT)], env=env, capture_output=True, timeout=10).returncode, 0)
        self.assertEqual((self.tmp / 'asked').read_text().splitlines()[0], 'link set lan3 up')

    def test_a_units_own_settings_may_name_other_interfaces(self):
        """One written before the board chose (a W1700K's, which names lan3 and eth1) still holds;
        and one that names neither leaves both to the board."""
        old = self.tmp / 'old.conf'
        old.write_text('MGMT_IF=lan4\nMGMT_ADDRESS=192.168.41.1/24\nEXPORT_IF=eth2\n'
                       'EXPORT_ADDRESS=10.41.0.1/24\nEXPORT_MTU=9216\n')
        self.assertEqual(self.run_on('gemtek,w1700k-sdr', old), [
            'link set lan4 up', 'address replace 192.168.41.1/24 dev lan4',
            'link set eth2 mtu 9216', 'link set eth2 up', 'address replace 10.41.0.1/24 dev eth2'])
        new = self.tmp / 'new.conf'
        new.write_text('MGMT_ADDRESS=192.168.41.1/24\nEXPORT_ADDRESS=10.41.0.1/24\nEXPORT_MTU=9216\n')
        self.assertEqual(self.run_on('axon,w1701k-sdr', new)[:2],
                         ['link set eth2 up', 'address replace 192.168.41.1/24 dev eth2'])

    def conf(self, text):
        path = self.tmp / 'two.conf'
        path.write_text('MGMT_ADDRESS=192.168.1.1/24\nEXPORT_ADDRESS=10.41.0.1/24\nEXPORT_MTU=9216\n' + text)
        return path

    def test_a_second_export_port(self):
        """EXPORT2_IF: the export's MTU and the link up, after the first export port; an address
        only where EXPORT2_ADDRESS names one."""
        first = ['link set lan3 up', 'address replace 192.168.1.1/24 dev lan3',
                 'link set eth1 mtu 9216', 'link set eth1 up', 'address replace 10.41.0.1/24 dev eth1']
        self.assertEqual(self.run_on('gemtek,w1700k-sdr', self.conf('EXPORT2_IF=eth2\n')),
                         first + ['link set eth2 mtu 9216', 'link set eth2 up'])
        self.assertEqual(self.run_on('gemtek,w1700k-sdr', self.conf('EXPORT2_IF=eth2\nEXPORT2_ADDRESS=10.77.0.1/24\n')),
                         first + ['link set eth2 mtu 9216', 'link set eth2 up', 'address replace 10.77.0.1/24 dev eth2'])
        self.assertEqual(self.run_on('gemtek,w1700k-sdr', self.conf('EXPORT2_ADDRESS=10.77.0.1/24\n')), first,
                         'an address without a port: nothing')

    def test_a_second_export_port_that_is_the_management_port(self):
        """A W1701K's eth2: its MTU before it is up, then both addresses on it."""
        self.assertEqual(self.run_on('axon,w1701k-sdr', self.conf('EXPORT2_IF=eth2\nEXPORT2_ADDRESS=10.77.0.1/24\n')), [
            'link set eth2 mtu 9216', 'link set eth2 up', 'address replace 192.168.1.1/24 dev eth2',
            'link set eth1 mtu 9216', 'link set eth1 up', 'address replace 10.41.0.1/24 dev eth1',
            'address replace 10.77.0.1/24 dev eth2'])
        self.assertEqual(self.run_on('axon,w1701k-sdr', self.conf('EXPORT2_IF=eth2\n'))[:3],
                         ['link set eth2 mtu 9216', 'link set eth2 up', 'address replace 192.168.1.1/24 dev eth2'])

    def test_a_second_export_port_that_is_the_first_is_refused(self):
        (self.tmp / 'tree/compatible').write_bytes(b'gemtek,w1700k-sdr\0')
        (self.tmp / 'asked').write_text('')
        env = dict(os.environ, PATH=f'{self.tmp}/bin:{os.environ["PATH"]}', W1700K_TREE=str(self.tmp / 'tree'),
                   W1700K_NETWORK_CONF=str(self.conf('EXPORT2_IF=eth1\n')))
        result = subprocess.run(['sh', str(SCRIPT)], env=env, capture_output=True, text=True, timeout=10)
        self.assertEqual(result.returncode, 1)
        self.assertIn('EXPORT2_IF is EXPORT_IF (eth1)', result.stderr)
        self.assertEqual((self.tmp / 'asked').read_text().splitlines(), [
            'link set lan3 up', 'address replace 192.168.1.1/24 dev lan3',
            'link set eth1 mtu 9216', 'link set eth1 up', 'address replace 10.41.0.1/24 dev eth1'],
            'the rest is brought up as ever')

    def test_the_shipped_settings_leave_the_interfaces_to_the_board(self):
        text = '\n'.join(line for line in SHIPPED.read_text().splitlines() if not line.startswith('#'))
        self.assertNotIn('_IF=', text)

    def test_the_table_names_each_tree_as_the_tree_names_itself(self):
        for board in boards.ALL:
            with self.subTest(board=board.key):
                source = (DTS / images.TREES[board.fit_config][1].name).with_suffix('.dts').read_text()
                first = re.search(r'^\tcompatible = "([^"]+)"', source, re.M).group(1)
                self.assertEqual(first, board.tree)


if __name__ == '__main__':
    unittest.main()
