#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""-salvagewallet on an HD wallet, plain and encrypted.

The node runs with -diskwallet, so the regtest wallet is a file in the real
database environment and survives a restart, an encryption and a salvage.

  - A plain HD wallet whose seed is not in the file starts, gets a new seed,
    and keeps the keys it has.
  - A plain HD wallet starts after a salvage with the HD seed it had, finds its
    coins again and still owns its addresses. Its seed phrase, the path and
    seed of every key, its redeem script and its address label come through,
    and the transactions, the key pool and the default key are made again.
    A sound file is read as the database holds it, with no aggressive salvage.
  - An encrypted wallet starts after a salvage, locked, with the HD seed it
    had and its coins. It unlocks with its passphrase, the key pool refills,
    and it starts again afterwards.
"""

import os

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than, chain_subdir
from test_framework.wallet_records import record_counts, records_of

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

        self.log.info("A plain HD wallet whose seed is not in the file gets a new seed and keeps its keys")
        lost_seed = node.getwalletinfo()["masterkeyid"]
        before = node.getnewaddress()
        # Key data: version (4 bytes), creation time (8), then the HD path. The seed's path is "m".
        seeds = [key[len(b"\x07keymeta"):] for key, value in records_of(node, "keymeta")
                 if value[13:13 + value[12]] == b"m"]
        assert_equal(len(seeds), 1)
        node.walletrecord("erase", (b"\x03key" + seeds[0]).hex())
        self.restart_node(0)
        node = self.nodes[0]
        assert node.getwalletinfo()["masterkeyid"] != lost_seed
        assert node.validateaddress(before)["ismine"]
        assert node.validateaddress(node.getnewaddress())["ismine"]

        self.log.info("A plain HD wallet keeps its seed, its coins and its addresses through a salvage")
        phrase = node.makeseedphrase()
        address = node.getnewaddress()
        labelled = node.getnewaddress("salvage label")
        multisig = node.addmultisigaddress(1, [address])
        node.generatetoaddress(10, address)
        balance = node.getbalance()
        assert_greater_than(balance, 0)
        seed = node.getwalletinfo()["masterkeyid"]
        assert_equal(seed, phrase["phrase_master_key_id"])
        coverage = node.getseedphraseinfo()
        assert_greater_than(coverage["keys"]["covered"], 0)
        assert_greater_than(coverage["keys"]["prior_hd"], 0)

        self.salvage()
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(address)["ismine"]

        self.log.info("The seed phrase, the key data, the script and the label come through")
        assert_equal(node.dumpseedphrase()["seedphrase"], phrase["seedphrase"])
        after = node.getseedphraseinfo()
        assert after["has_seed_phrase"] and after["phrase_master_is_active"]
        # The key pool is made again from the same seed, so the covered keys can only grow.
        assert_equal(after["keys"]["prior_hd"], coverage["keys"]["prior_hd"])
        assert_equal(after["keys"]["legacy"], coverage["keys"]["legacy"])
        assert after["keys"]["covered"] >= coverage["keys"]["covered"]
        assert node.validateaddress(multisig)["ismine"]
        assert labelled in node.getaddressesbylabel("salvage label")

        self.log.info("What the node makes again is there again, and no aggressive salvage ran on the sound file")
        counts = record_counts(node)
        assert_equal(counts["seedphrase"], 1)
        assert_equal(counts["cscript"], 1)
        assert_equal(counts["keymeta"], counts["key"])
        assert_equal(counts["defaultkey"], 1)
        assert_greater_than(counts["pool"], 0)
        assert_greater_than(counts["tx"], 0)
        with open(os.path.join(node.datadir, chain_subdir(self.chain), "debug.log"), encoding="utf-8") as log:
            assert "Salvage(aggressive)" not in log.read()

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
        assert node.validateaddress(multisig)["ismine"]
        assert labelled in node.getaddressesbylabel("salvage label")
        after = node.getseedphraseinfo()
        assert after["has_seed_phrase"] and after["blob_encrypted"] and after["phrase_master_is_active"]

        self.log.info("It unlocks with its passphrase and the key pool refills")
        node.walletpassphrase(PASSPHRASE, 600)
        assert_greater_than(node.getwalletinfo()["keypoolsize"], 0)
        assert_equal(node.dumpseedphrase()["seedphrase"], phrase["seedphrase"])
        counts = record_counts(node)
        assert_equal(counts["cseedphrase"], 1)
        assert_equal(counts["mkey"], 1)
        assert_equal(counts["keymeta"], counts["ckey"])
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
