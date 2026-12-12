#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""A wallet of independent keys with one encrypted key that does not open.

The node runs with -diskwallet. The wallet is encrypted, and then made a
legacy one: its HD chain, its key data and its seeds are erased from the
file, so that no key can be made again from another. One encrypted key is
given the data of its neighbour, which is what a salvage of a damaged file
can leave behind.

  - The node starts, and the wallet unlocks with its passphrase.
  - The key that does not open is set aside: the wallet names its address,
    no longer owns it, and goes on with every other key.
  - The wallet locks and unlocks again, and starts again, in the same state.
"""

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than
from test_framework.wallet_records import records, records_of

PASSPHRASE = "salvage test passphrase"


def compact_size_string(text):
    """A string as the wallet database serializes it at the front of a record key."""
    return bytes([len(text)]) + text.encode("ascii")


def hd_path(keymeta_value):
    """The HD path in a keymeta record value: version (4), creation time (8), then the path."""
    length = keymeta_value[12]
    return keymeta_value[13:13 + length].decode("ascii")


class WalletSalvageLegacyTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-diskwallet", "-keypool=20", "-staking=0", "-connect=0", "-listen=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def ckey_record_key(self, node, address):
        pubkey = bytes.fromhex(node.validateaddress(address)["pubkey"])
        return compact_size_string("ckey") + bytes([len(pubkey)]) + pubkey

    def run_test(self):
        node = self.nodes[0]

        funded = node.getnewaddress()
        node.generatetoaddress(10, funded)
        balance = node.getbalance()
        assert_greater_than(balance, 0)

        self.log.info("Encrypt the wallet")
        node.encryptwallet(PASSPHRASE)
        node.wait_until_stopped()
        self.start_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        good = node.getnewaddress()
        bad = node.getnewaddress()

        self.log.info("Make it a wallet of independent keys: no HD chain, no key data, no seed")
        seeds = [key[len(compact_size_string("keymeta")):] for key, value in records_of(node, "keymeta")
                 if hd_path(value) == "m"]
        assert_greater_than(len(seeds), 0)
        for kind, key, _ in records(node):
            if kind in ("hdchain", "keymeta"):
                node.walletrecord("erase", key.hex())
            elif kind == "ckey" and key[len(compact_size_string("ckey")):] in seeds:
                node.walletrecord("erase", key.hex())

        self.log.info("Give one key the data of its neighbour")
        ckeys = records_of(node, "ckey")
        bad_key = self.ckey_record_key(node, bad)
        position = [key for key, _ in ckeys].index(bad_key)
        neighbour = ckeys[position + 1] if position + 1 < len(ckeys) else ckeys[position - 1]
        assert neighbour[1] != ckeys[position][1]
        node.walletrecord("put", bad_key.hex(), neighbour[1].hex())

        self.log.info("The node starts, and the wallet unlocks with the key set aside")
        self.restart_node(0)
        node = self.nodes[0]
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(bad)["ismine"]
        node.walletpassphrase(PASSPHRASE, 600)
        info = node.getwalletinfo()
        assert_equal(info["keys_set_aside"], [bad])
        assert not node.validateaddress(bad)["ismine"]
        assert node.validateaddress(good)["ismine"]
        assert node.validateaddress(funded)["ismine"]
        assert_equal(node.getbalance(), balance)

        self.log.info("It makes new keys, and signs with the keys it has")
        fresh = node.getnewaddress()
        assert node.validateaddress(fresh)["ismine"]
        signature = node.signmessage(good, "the good key signs")
        assert node.verifymessage(good, signature, "the good key signs")

        self.log.info("It locks and unlocks again in the same state")
        node.walletlock()
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(node.getwalletinfo()["keys_set_aside"], [bad])
        assert not node.validateaddress(bad)["ismine"]

        self.log.info("It starts again, and the next unlock sets the same key aside")
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(node.getwalletinfo()["keys_set_aside"], [bad])
        assert node.validateaddress(fresh)["ismine"]
        assert_equal(node.getbalance(), balance)


if __name__ == "__main__":
    WalletSalvageLegacyTest().main()
