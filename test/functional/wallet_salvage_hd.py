#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""-salvagewallet on an HD wallet, plain and encrypted.

The node runs with -diskwallet, so the regtest wallet is a file in the real
database environment and survives a restart, an encryption and a salvage.

  - A plain HD wallet starts after a salvage with the HD seed it had, finds its
    coins again and still owns its addresses.
  - An encrypted wallet starts after a salvage, locked, with the HD seed it
    had and its coins. It unlocks with its passphrase, the key pool refills,
    and it starts again afterwards.
"""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than

PASSPHRASE = "salvage test passphrase"


class WalletSalvageHdTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-diskwallet", "-staking=0", "-connect=0", "-listen=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def salvage(self):
        """Restart the node with -salvagewallet. A node that stops here fails the test."""
        self.restart_node(0, extra_args=self.extra_args[0] + ["-salvagewallet"])

    def run_test(self):
        node = self.nodes[0]

        self.log.info("A plain HD wallet keeps its seed, its coins and its addresses through a salvage")
        address = node.getnewaddress()
        node.generatetoaddress(10, address)
        balance = node.getbalance()
        assert_greater_than(balance, 0)
        seed = node.getwalletinfo()["masterkeyid"]

        self.salvage()
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(address)["ismine"]

        self.log.info("It starts again after the salvage")
        self.restart_node(0)
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)

        self.log.info("Encrypting stops the node, and the wallet file keeps the encryption")
        node.encryptwallet(PASSPHRASE)
        node.wait_until_stopped()
        self.start_node(0)
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["unlocked_until"], 0)
        seed = node.getwalletinfo()["masterkeyid"]
        balance = node.getbalance()

        self.log.info("An encrypted wallet starts after a salvage, locked, with its seed and its coins")
        self.salvage()
        node = self.nodes[0]
        info = node.getwalletinfo()
        assert_equal(info["unlocked_until"], 0)
        assert_equal(info["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(address)["ismine"]

        self.log.info("It unlocks with its passphrase and the key pool refills")
        node.walletpassphrase(PASSPHRASE, 600)
        assert_greater_than(node.getwalletinfo()["keypoolsize"], 0)
        fresh = node.getnewaddress()
        assert node.validateaddress(fresh)["ismine"]

        self.log.info("It starts again after the salvage, and still holds the new address")
        self.restart_node(0)
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(fresh)["ismine"]


if __name__ == "__main__":
    WalletSalvageHdTest().main()
