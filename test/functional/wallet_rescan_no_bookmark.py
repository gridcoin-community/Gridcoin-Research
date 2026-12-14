#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""A wallet with no record of the best block it has seen scans the chain.

The node runs with -diskwallet. The wallet's transactions and its best block
records are erased from the file, as a salvage leaves them out, and the node
is killed so that no shutdown writes them again. The next start, without
-rescan, finds the coins: a wallet that does not know what it has seen has
seen nothing.
"""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than
from test_framework.wallet_records import record_counts, records


class WalletRescanNoBookmarkTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-diskwallet", "-staking=0", "-connect=0", "-listen=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def crash_node(self, i):
        """Kill node i with SIGKILL: no shutdown code runs."""
        node = self.nodes[i]
        node.process.kill()
        self.wait_for_node_exit(i, timeout=60)
        assert node.process.returncode != 0

        node.running = False
        node.process = None
        node.rpc_connected = False
        node.rpc = None
        node.stdout.close()
        node.stderr.close()

    def run_test(self):
        node = self.nodes[0]

        address = node.getnewaddress()
        node.generatetoaddress(10, address)
        balance = node.getbalance()
        assert_greater_than(balance, 0)

        # By now the node has written the best block records, so there is something to erase.
        self.restart_node(0)
        node = self.nodes[0]
        assert_equal(node.getbalance(), balance)
        counts = record_counts(node)
        assert_greater_than(counts["tx"], 0)
        assert_greater_than(counts["bestblock"] + counts["bestblock_nomerkle"], 0)

        self.log.info("Erase the transactions and the best block records, and kill the node")
        for kind, key, _ in records(node):
            if kind in ("tx", "bestblock", "bestblock_nomerkle"):
                node.walletrecord("erase", key.hex())
        counts = record_counts(node)
        assert_equal(counts["tx"] + counts["bestblock"] + counts["bestblock_nomerkle"], 0)
        self.crash_node(0)

        self.log.info("The next start scans the chain without -rescan and finds the coins")
        self.start_node(0)
        node = self.nodes[0]
        assert_equal(node.getbalance(), balance)
        counts = record_counts(node)
        assert_greater_than(counts["tx"], 0)

        self.log.info("The rescan writes the best block records, so the next start does not scan again")
        assert_greater_than(counts["bestblock"] + counts["bestblock_nomerkle"], 0)


if __name__ == "__main__":
    WalletRescanNoBookmarkTest().main()
