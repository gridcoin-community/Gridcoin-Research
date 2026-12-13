#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""-salvagewallet on an HD wallet, plain and encrypted.

The node runs with -diskwallet, so the regtest wallet is a file in the real
database environment and survives a restart, an encryption and a salvage.

  - A plain HD wallet whose seed is not in the file starts, gets a new seed,
    and keeps the keys it has. A key record it cannot read costs that key:
    the key is set aside and named, and another key becomes the default key.
  - A plain HD wallet starts after a salvage with the HD seed it had, finds its
    coins again and still owns its addresses. Its seed phrase, the path and
    seed of every key, its redeem script and its address label come through.
    So do its transactions, with what the user wrote on them and a send that
    no block holds yet, and a new transaction comes after them. The key pool
    and the default key are made again.
    A sound file is read as the database holds it, with no aggressive salvage.
  - An encrypted wallet starts after a salvage, locked, with the HD seed it
    had and its coins. It unlocks with its passphrase, the key pool refills,
    and it starts again afterwards.
  - An encrypted wallet whose seed record does not open gets a new seed at
    its unlock, says that new addresses are not covered by its seed phrase,
    and makes new keys.
"""

import os

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than, chain_subdir
from test_framework.wallet_records import record_counts, records_of

PASSPHRASE = "salvage test passphrase"


def serialized_pubkey(node, address):
    """The public key of an address of the node's wallet, as the wallet database serializes it."""
    pubkey = bytes.fromhex(node.validateaddress(address)["pubkey"])
    return bytes([len(pubkey)]) + pubkey


def key_record(node, address):
    """The record key of the plain key record of an address."""
    return b"\x03key" + serialized_pubkey(node, address)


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

    def mine(self, node, address):
        """One block, which takes in what the memory pool holds."""
        node.setmocktime(node.mock_now() + 64)
        node.generatetoaddress(1, address)

    def run_test(self):
        node = self.nodes[0]

        self.log.info("A plain HD wallet whose seed is not in the file gets a new seed and keeps its keys")
        lost_seed = node.getwalletinfo()["masterkeyid"]
        before = node.getnewaddress()
        unreadable = node.getnewaddress()
        # Key data: version (4 bytes), creation time (8), then the HD path. The seed's path is "m".
        seeds = [key[len(b"\x07keymeta"):] for key, value in records_of(node, "keymeta")
                 if value[13:13 + value[12]] == b"m"]
        assert_equal(len(seeds), 1)
        node.walletrecord("erase", (b"\x03key" + seeds[0]).hex())

        # A key record with another key's data cannot be read. Its key is a child of the lost
        # seed, so nothing can make it again. It is the default key too.
        plain_keys = dict(records_of(node, "key"))
        unreadable_pubkey = serialized_pubkey(node, unreadable)
        node.walletrecord("put", key_record(node, unreadable).hex(), plain_keys[key_record(node, before)].hex())
        node.walletrecord("put", b"\x0adefaultkey".hex(), unreadable_pubkey.hex())

        self.restart_node(0)
        node = self.nodes[0]
        assert node.getwalletinfo()["masterkeyid"] != lost_seed
        assert node.validateaddress(before)["ismine"]
        assert node.validateaddress(node.getnewaddress())["ismine"]

        self.log.info("The key whose record cannot be read is set aside, and another key is the default key")
        assert_equal(node.getwalletinfo()["keys_set_aside"], [unreadable])
        assert not node.validateaddress(unreadable)["ismine"]
        assert records_of(node, "defaultkey")[0][1] != unreadable_pubkey
        assert "Some wallet key records cannot be read" in node.getinfo()["errors"]
        dump = os.path.join(node.datadir, chain_subdir(self.chain), "salvage_hd.dump")
        node.dumpwallet(dump)
        with open(dump, encoding="utf-8") as f:
            assert f"# * Not in this dump: the key of {unreadable}, whose record cannot be read" in f.read()
        # The record stays in the file and the warning with it. It is taken out here, so that the rest of the test
        # starts from a wallet without it.
        node.walletrecord("erase", (b"\x03key" + unreadable_pubkey).hex())
        # The start says so, on the console as on the screen.
        self.stop_node(0, expected_stderr="Gridcoin: Some key records of wallet.dat cannot be read. Their keys are "
                                          "set aside, and getwalletinfo lists their addresses. The other keys loaded.\n"
                                          f"Gridcoin: The wallet does not hold its HD seed {lost_seed} and has a new "
                                          "one. New addresses come from the new seed.")
        self.start_node(0)
        node = self.nodes[0]

        self.log.info("A plain HD wallet keeps its seed, its coins and its addresses through a salvage")
        phrase = node.makeseedphrase()
        address = node.getnewaddress()
        labelled = node.getnewaddress("salvage label")
        multisig = node.addmultisigaddress(1, [address])
        node.generatetoaddress(10, address)
        # A payment with what the user wrote on it, and a send that no block holds yet. The
        # wallet's records are the only place either is kept.
        commented = node.sendtoaddress(labelled, 3, "salvage comment", "salvage to")
        self.mine(node, address)
        pending = node.sendtoaddress(labelled, 2)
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

        self.log.info("The transactions are kept: what the user wrote, and the send no block holds yet")
        paid = node.gettransaction(commented)
        assert_equal(paid["comment"], "salvage comment")
        assert_equal(paid["to"], "salvage to")
        assert_equal(node.gettransaction(pending)["confirmations"], 0)
        # A new transaction comes after the kept ones in the wallet's order.
        latest = node.sendtoaddress(labelled, 1)
        assert_equal(node.listtransactions()[-1]["txid"], latest)
        balance = node.getbalance()

        self.log.info("What the node makes again is there again, and no aggressive salvage ran on the sound file")
        counts = record_counts(node)
        assert_equal(counts["seedphrase"], 1)
        assert_equal(counts["cscript"], 1)
        # Every key has its key data, and the key data of the seed whose record was erased above
        # stays too: the key data of a key from an HD seed is kept where the key is lost.
        assert b"\x07keymeta" + seeds[0] in dict(records_of(node, "keymeta"))
        assert_equal(counts["keymeta"], counts["key"] + 1)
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
        # And the key data of the seed erased at the start of the test.
        assert b"\x07keymeta" + seeds[0] in dict(records_of(node, "keymeta"))
        assert_equal(counts["keymeta"], counts["ckey"] + 1)
        fresh = node.getnewaddress()
        assert node.validateaddress(fresh)["ismine"]

        self.log.info("It starts again after the salvage, and still holds the new address")
        self.restart_node(0)
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(fresh)["ismine"]

        self.log.info("An encrypted wallet whose seed does not open gets a new seed at its unlock")
        node.walletpassphrase(PASSPHRASE, 600)
        # The seed's key data has the path "m" and names the seed itself, in the byte order of the
        # record (getwalletinfo shows the id reversed).
        seed_pubkey = [key[len(b"\x07keymeta"):] for key, value in records_of(node, "keymeta")
                       if value[13:13 + value[12]] == b"m"
                       and value[13 + value[12]:33 + value[12]][::-1].hex() == seed]
        assert_equal(len(seed_pubkey), 1)
        ckeys = records_of(node, "ckey")
        seed_record = b"\x04ckey" + seed_pubkey[0]
        other = [value for key, value in ckeys if key != seed_record][0]
        node.walletrecord("put", seed_record.hex(), other.hex())
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        info = node.getwalletinfo()
        assert_equal(len(info["keys_set_aside"]), 1)
        assert info["masterkeyid"] != seed
        assert "not covered by your seed phrase" in node.getinfo()["errors"]
        newer = node.getnewaddress()
        assert node.validateaddress(newer)["ismine"]
        assert node.validateaddress(fresh)["ismine"]
        assert_equal(node.getbalance(), balance)

        self.log.info("It starts again with the new seed")
        new_seed = info["masterkeyid"]
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(node.getwalletinfo()["masterkeyid"], new_seed)
        assert node.validateaddress(newer)["ismine"]


if __name__ == "__main__":
    WalletSalvageHdTest().main()
