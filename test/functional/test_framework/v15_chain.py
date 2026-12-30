#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Mining past the v15 height on regtest, for a test that sets the height itself.

A mandatory release sets six heights together for block version 15 (doc/consensus.md, section 1). A test that crosses
them passes each as a hidden argument, and from there a block's time is bound to its parent's, so node0 moves every
node's clock a fixed lead past its tip before each block it makes.
"""

from .test_framework import STAKE_TIMESTAMP_MASK
from .util import assert_equal

# The six heights of block version 15, as argument names without the dash.
V15_HEIGHT_ARGS = [
    "blockv15height",
    "pollmultiaddressheight",
    "autogreylistdeepcopyheight",
    "autogreylisttotalcreditfixheight",
    "autogreylistredesignheight",
    "messagecontractdisableheight",
]


class V15ChainMixin:
    """For a GridcoinTestFramework test whose node0 mines every block."""

    def advance(self, seconds=128):
        """Move every node's clock to the next stake slot at least `seconds` past node0's tip."""
        tip_time = self.nodes[0].getblock(self.nodes[0].getbestblockhash())["time"]
        slot = (tip_time + seconds) & ~STAKE_TIMESTAMP_MASK
        for node in self.nodes:
            node.setmocktime(slot)

    def mine(self, count=1):
        node0 = self.nodes[0]
        for _ in range(count):
            self.advance()
            node0.generatetoaddress(1, node0.getnewaddress())

    def mine_to(self, height):
        self.mine(height - self.nodes[0].getblockcount())
        assert_equal(self.nodes[0].getblockcount(), height)
