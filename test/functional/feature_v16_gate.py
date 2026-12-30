#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""The v16 gate: a block's version below it and from it, and a node whose gate is not set.

No network has a height for block version 16. This test crosses the gate on regtest with the hidden -blockv16height
argument, after crossing v15 as mainnet will: with its six heights at one block.

node0 mines every block. node1 has the same heights and follows across both gates. node2 has the v15 heights and no
v16 height, as a node of the release before has: it follows to the last block below the v16 gate, refuses the first
block at it, and stays where it was. The version 15 block it then makes at the gate's height is refused by node0.

A node whose v16 height is below its v15 height does not start.
"""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.test_node import ErrorMatch
from test_framework.util import assert_equal
from test_framework.v15_chain import V15_HEIGHT_ARGS, V15ChainMixin

V15_HEIGHT = 10
V16_HEIGHT = 20
# The height of a gate no chain parameter and no argument sets.
NOT_SET = 2147483647


class V16GateTest(V15ChainMixin, GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 3
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.v15_args = ["-staking=0"] + [f"-{arg}={V15_HEIGHT}" for arg in V15_HEIGHT_ARGS]
        self.extra_args = [
            self.v15_args + [f"-blockv16height={V16_HEIGHT}"],
            self.v15_args + [f"-blockv16height={V16_HEIGHT}"],
            self.v15_args,
        ]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()
        # node0 connects out to each, as the other three-node tests do: a node
        # drops a second inbound connection from the same IP within 5 s.
        self.connect_nodes(0, 1)
        self.connect_nodes(0, 2)

    def tip_version(self, node):
        return node.getblock(node.getbestblockhash())["version"]

    def run_test(self):
        node0, node1, node2 = self.nodes

        self.log.info("Each node names its v16 height at startup")
        for node, height in ((node0, V16_HEIGHT), (node1, V16_HEIGHT), (node2, NOT_SET)):
            with open(node.debug_log_path, encoding="utf-8") as log:
                assert f"Block version 16 hard fork configured for block {height}" in log.read(), node.index

        self.log.info("Below the v15 gate a block is version 14, and from it version 15")
        self.mine_to(V15_HEIGHT - 1)
        assert_equal(self.tip_version(node0), 14)
        self.mine()
        assert_equal(self.tip_version(node0), 15)

        self.log.info("The last block below the v16 gate is version 15, and all three nodes have it")
        self.mine_to(V16_HEIGHT - 1)
        assert_equal(self.tip_version(node0), 15)
        self.sync_blocks()
        last_below = node0.getbestblockhash()
        assert_equal(node2.getbestblockhash(), last_below)

        self.log.info("The first block at the gate is version 16; the node without the gate refuses it")
        with node2.assert_debug_log(expected_msgs=["reject too new nVersion = 16"], timeout=30):
            self.mine()
            self.sync_blocks([node0, node1])
        assert_equal(node0.getblockcount(), V16_HEIGHT)
        assert_equal(self.tip_version(node0), 16)
        assert_equal(self.tip_version(node1), 16)
        assert_equal(node2.getbestblockhash(), last_below)

        self.log.info("The chain goes on in version 16")
        self.mine(3)
        self.sync_blocks([node0, node1])
        assert_equal(self.tip_version(node1), 16)

        self.log.info("The node without the gate is where it was, and a version 15 block it makes at the gate's "
                      "height is refused by a node past the gate")
        assert_equal(node2.getbestblockhash(), last_below)
        tip = node0.getbestblockhash()
        with node0.assert_debug_log(expected_msgs=["reject too old nVersion = 15"], timeout=30):
            self.advance()
            node2.generatetoaddress(1, node2.getnewaddress())
        assert_equal(node2.getblockcount(), V16_HEIGHT)
        assert_equal(self.tip_version(node2), 15)
        assert_equal(node0.getbestblockhash(), tip)

        self.log.info("A node past the gate reads its blocks again after a restart")
        self.restart_node(1, self.extra_args[1])
        assert_equal(node1.getbestblockhash(), tip)
        assert_equal(self.tip_version(node1), 16)

        self.log.info("A v16 height below the v15 height is refused at startup")
        self.stop_node(2)
        node2.assert_start_raises_init_error(
            self.v15_args + [f"-blockv16height={V15_HEIGHT - 1}"],
            f"-blockv16height \\({V15_HEIGHT - 1}\\) must not be below -blockv15height \\({V15_HEIGHT}\\)\\.",
            match=ErrorMatch.PARTIAL_REGEX,
        )


if __name__ == "__main__":
    V16GateTest().main()
