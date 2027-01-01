#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Functional coverage for the endblock argument of exportstats1.

exportstats1 walks back from the chain tip and skips the blocks above endblock. The skip
did not step to the previous block, so an endblock below the tip kept the call on the tip
for good. It must return, and scan down from endblock itself.
"""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal

BLOCKS = 12
AGGREGATE = 2


class RpcExportStats1Test(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-staking=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def check(self, maxblocks, endblock, heights):
        """Export, and check the scanned blocks against the expected mid heights of the points."""
        args = [str(maxblocks), str(AGGREGATE)]
        if endblock is not None:
            args.append(str(endblock))
        result = self.nodes[0].exportstats1(*args)
        assert_equal(result["smoothing"], AGGREGATE)
        assert_equal(result["points"], len(heights))
        with open(result["file"], encoding="utf8") as report:
            rows = [line.split() for line in report if not line.startswith("#")]
        assert_equal([int(row[0]) for row in rows], heights)
        return result["blockcount"]

    def run_test(self):
        node = self.nodes[0]
        node.generatetoaddress(BLOCKS, node.getnewaddress())
        assert_equal(node.getblockcount(), BLOCKS)

        # A point covers two blocks and is listed at the upper one, so the first point is
        # listed at the block the scan started from. The genesis block is never scanned.
        self.log.info("without endblock the scan starts at the tip")
        assert_equal(self.check(4, None, [12, 10]), 4)

        self.log.info("endblock at or above the tip changes nothing")
        assert_equal(self.check(4, BLOCKS, [12, 10]), 4)
        assert_equal(self.check(4, BLOCKS + 100, [12, 10]), 4)

        self.log.info("endblock below the tip starts the scan there, and skipped blocks do not count")
        assert_equal(self.check(4, BLOCKS - 1, [11, 9]), 4)
        assert_equal(self.check(4, 7, [7, 5]), 4)

        self.log.info("the scan stops at the start of the chain")
        assert_equal(self.check(10, 4, [4, 2]), 4)
        assert_equal(self.check(10, 0, []), 0)

        # The node is still running and answering.
        assert_equal(node.getblockcount(), BLOCKS)


if __name__ == "__main__":
    RpcExportStats1Test().main()
