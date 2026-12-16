#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""An invalid peer timeout stops startup instead of running with zero."""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.test_node import ErrorMatch


class PeerTimeoutTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-noncruncher=1", "-connect=0", "-listen=0"]]

    def setup_network(self):
        # This test only checks startup; it does not need a wallet or blocks.
        self.add_nodes(self.num_nodes, self.extra_args)

    def run_test(self):
        self.nodes[0].assert_start_raises_init_error(
            extra_args=self.extra_args[0] + ["-peertimeout=0"],
            expected_msg="Invalid amount for -peertimeout=<amount>: '0'",
            match=ErrorMatch.PARTIAL_REGEX,
        )

        # A valid timeout still allows the same node to start.
        self.start_node(0, extra_args=self.extra_args[0] + ["-peertimeout=1"])


if __name__ == "__main__":
    PeerTimeoutTest().main()
