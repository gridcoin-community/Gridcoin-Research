#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""A wallet of mixed keys whose records do not open: children of two seeds and an imported key.

The node runs with -diskwallet. Its wallet holds a child of its first HD
seed, a key imported from another wallet, and, after the encryption has
given it a new seed, a child of that seed. Each of the three is paid, and
each of their encrypted records is given the data of another key.

  - The unlock makes the child of the first seed again from that seed,
    which the wallet still holds, and the child of the new seed from the
    new one. The imported key, which no seed covers, is set aside, and only
    what was paid to it drops out of the balance. The wallet keeps its seed.
  - The next start opens the two records made again, and the imported key
    is still set aside.
"""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal
from test_framework.wallet_records import records_of

PASSPHRASE = "salvage test passphrase"


def serialized_pubkey(node, address):
    """The public key of an address of the node's wallet, as the wallet database serializes it."""
    pubkey = bytes.fromhex(node.validateaddress(address)["pubkey"])
    return bytes([len(pubkey)]) + pubkey


class WalletSalvageHybridTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.chain = "regtest"
        self.setup_clean_chain = True
        # The second node only makes the key that the first imports.
        self.extra_args = [["-diskwallet", "-keypool=5", "-staking=0", "-connect=0", "-listen=0"],
                           ["-staking=0", "-connect=0", "-listen=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def mine(self, node, address):
        """One block, which takes in what the memory pool holds."""
        node.setmocktime(node.mock_now() + 64)
        node.generatetoaddress(1, address)

    def run_test(self):
        node = self.nodes[0]
        funded = node.getnewaddress()
        node.generatetoaddress(12, funded)

        self.log.info("A child of the first seed, an imported key, and after the encryption a child of the new seed")
        old_seed = node.getwalletinfo()["masterkeyid"]
        old_child = node.getnewaddress()
        imported = self.nodes[1].getnewaddress()
        node.importprivkey(self.nodes[1].dumpprivkey(imported), "", False)
        self.stop_node(1)

        node.encryptwallet(PASSPHRASE)
        node.wait_until_stopped()
        self.start_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        new_seed = node.getwalletinfo()["masterkeyid"]
        assert new_seed != old_seed
        new_child = node.getnewaddress()

        paid = 7
        for address in (old_child, imported, new_child):
            node.sendtoaddress(address, paid)
        self.mine(node, funded)
        balance = node.getbalance()

        self.log.info("Each of the three is given the data of another key")
        targets = [b"\x04ckey" + serialized_pubkey(node, address) for address in (old_child, imported, new_child)]
        others = [value for key, value in records_of(node, "ckey") if key not in targets]
        for target, other in zip(targets, others):
            node.walletrecord("put", target.hex(), other.hex())

        self.log.info("The unlock makes the two children again from their seeds and sets the imported key aside")
        with node.assert_debug_log([f"the key of {old_child} is made again from the HD seed {old_seed}",
                                    f"the key of {new_child} is made again from the HD seed {new_seed}"], timeout=60):
            self.restart_node(0)
            node = self.nodes[0]
            node.walletpassphrase(PASSPHRASE, 600)
        info = node.getwalletinfo()
        assert_equal(info["keys_set_aside"], [imported])
        assert_equal(info["masterkeyid"], new_seed)
        assert node.validateaddress(old_child)["ismine"]
        assert node.validateaddress(new_child)["ismine"]
        assert not node.validateaddress(imported)["ismine"]
        assert_equal(node.getbalance(), balance - paid)

        self.log.info("The next start opens the two records, and the imported key is still set aside")
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(node.getwalletinfo()["keys_set_aside"], [imported])
        assert node.validateaddress(old_child)["ismine"]
        assert_equal(node.getbalance(), balance - paid)


if __name__ == "__main__":
    WalletSalvageHybridTest().main()
