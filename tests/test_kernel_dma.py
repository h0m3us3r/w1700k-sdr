# SPDX-License-Identifier: MIT
"""Driver DMA: WFDMA control against mt76, the MCU rings, the stream ring, and the export's choice
of path by two ports."""
import unittest

from kernel_build import CProgram, have_compiler


@unittest.skipUnless(have_compiler(), 'needs a C compiler')
class KernelDmaTests(unittest.TestCase):
    def check(self, source):
        program = CProgram(source)
        self.addCleanup(program.close)
        result = program.run()
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)

    def test_wfdma_control_matches_mt76(self):
        self.check('wfdma-test.c')

    def test_rings_descriptors_and_stream_ring(self):
        self.check('dma-ring-test.c')

    def test_stream_pump_always_stops_the_producer(self):
        self.check('pump-test.c')

    def test_the_export_by_two_ports_shares_by_their_links(self):
        self.check('export-paths-test.c')


if __name__ == '__main__':
    unittest.main()
