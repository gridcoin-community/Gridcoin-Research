#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""A wallet of independent keys with one encrypted key that does not open.

The node runs with -diskwallet. The wallet is encrypted, and then made a
legacy one: its HD chain, its key data and its seeds are erased from the
file, so that no key can be made again from another. One encrypted key is
given the data of its neighbour, which is what a salvage of a damaged file
can leave behind. That key holds coins, is the default key, and has an entry
in the key pool. A second key, which nothing pays, is given the data of
another key too and is the key of an account.

  - The node starts, and the wallet unlocks with its passphrase.
  - The key that does not open is set aside: the wallet names its address,
    no longer owns it, does not count its coins, replaces it as the default
    key, removes its pool entry (so that a locked wallet at the next start
    does not give it out), leaves it out of a dump with a note, and does not
    give out the account address that names the second one. A dump passes
    over a pool entry for a key the wallet does not have.
  - The wallet locks and unlocks again, and starts again, in the same state.
  - A salvage of the file logs the two keys that hold the same data, and
    keeps the account and a move between accounts.
  - A plain key record put into the encrypted wallet is not loaded at the
    start, and a salvage leaves it out of the file. The wallet loads both
    times.
  - Importing the key's true secret replaces its record, and the key is back.
  - Without its master key record the wallet loads, and an unlock or a
    passphrase change says that no passphrase can open it.
"""

import os
import struct

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than, assert_raises_rpc_error, chain_subdir
from test_framework.wallet_records import records, records_of

PASSPHRASE = "salvage test passphrase"


def compact_size_string(text):
    """A string as the wallet database serializes it at the front of a record key."""
    return bytes([len(text)]) + text.encode("ascii")


def serialized_pubkey(pubkey_hex):
    """A public key as the wallet database serializes it."""
    pubkey = bytes.fromhex(pubkey_hex)
    return bytes([len(pubkey)]) + pubkey


def hd_path(keymeta_value):
    """The HD path in a keymeta record value: version (4), creation time (8), then the path."""
    length = keymeta_value[12]
    return keymeta_value[13:13 + length].decode("ascii")


class WalletSalvageLegacyTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        # -enableaccounts for getaccountaddress, which must not give out a key that is set aside.
        self.extra_args = [["-diskwallet", "-keypool=20", "-enableaccounts", "-staking=0", "-connect=0", "-listen=0"]]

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
        assert_greater_than(node.getbalance(), 0)

        # The plain key record of a key that is not a seed, to put back after the encryption.
        funded_pubkey = serialized_pubkey(node.validateaddress(funded)["pubkey"])
        plain_record = [(key, value) for key, value in records_of(node, "key")
                        if key == compact_size_string("key") + funded_pubkey]
        assert_equal(len(plain_record), 1)

        self.log.info("Encrypt the wallet")
        node.encryptwallet(PASSPHRASE)
        node.wait_until_stopped()
        self.start_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        good = node.getnewaddress()
        bad = node.getnewaddress()
        bad_pubkey = serialized_pubkey(node.validateaddress(bad)["pubkey"])
        bad_secret = node.dumpprivkey(bad)
        # A second key to set aside, which nothing pays, as the key of an account.
        unpaid = node.getnewaddress()
        unpaid_pubkey = serialized_pubkey(node.validateaddress(unpaid)["pubkey"])
        node.getaccountaddress("salvage account")
        set_aside = sorted([bad, unpaid])
        bad_coins = 10
        txid = node.sendtoaddress(bad, bad_coins)
        self.mine(node, funded)
        assert node.getrawtransaction(txid, 1)["confirmations"] >= 1
        balance = node.getbalance()

        self.log.info("Make it a wallet of independent keys: no HD chain, no key data, no seed")
        seeds = [key[len(compact_size_string("keymeta")):] for key, value in records_of(node, "keymeta")
                 if hd_path(value) == "m"]
        assert_greater_than(len(seeds), 0)
        for kind, key, _ in records(node):
            if kind in ("hdchain", "keymeta"):
                node.walletrecord("erase", key.hex())
            elif kind == "ckey" and key[len(compact_size_string("ckey")):] in seeds:
                node.walletrecord("erase", key.hex())

        self.log.info("Give one key the data of its neighbour, and make it the default key and a pool entry")
        ckeys = records_of(node, "ckey")
        bad_key = compact_size_string("ckey") + bad_pubkey
        # Not the key of the account below, whose record gets the data of another key as well: then
        # no record would hold the data this key gets but its own.
        neighbours = [(key, value) for key, value in ckeys if key != compact_size_string("ckey") + unpaid_pubkey]
        position = [key for key, _ in neighbours].index(bad_key)
        neighbour = neighbours[position + 1] if position + 1 < len(neighbours) else neighbours[position - 1]
        assert neighbour[1] != neighbours[position][1]
        node.walletrecord("put", bad_key.hex(), neighbour[1].hex())
        good_value = [value for key, value in ckeys
                      if key == compact_size_string("ckey") + serialized_pubkey(node.validateaddress(good)["pubkey"])][0]
        node.walletrecord("put", (compact_size_string("ckey") + unpaid_pubkey).hex(), good_value.hex())
        node.walletrecord("put", compact_size_string("defaultkey").hex(), bad_pubkey.hex())
        # A pool entry: version (4 bytes) and time (8) as an entry the pool has, then the key.
        pool_value = records_of(node, "pool")[0][1][:12] + bad_pubkey
        pool_key = compact_size_string("pool") + struct.pack("<q", 0)
        node.walletrecord("put", pool_key.hex(), pool_value.hex())
        # And a pool entry, behind all others, for a key that is not in the wallet at all.
        foreign = bytes.fromhex(node.makekeypair()["PublicKey"])
        foreign_pool_key = compact_size_string("pool") + struct.pack("<q", 100000)
        node.walletrecord("put", foreign_pool_key.hex(),
                          (pool_value[:12] + bytes([len(foreign)]) + foreign).hex())
        # An account record: version (4 bytes), then the key.
        account_key, account_value = [(key, value) for key, value in records_of(node, "acc")
                                      if key == compact_size_string("acc") + compact_size_string("salvage account")][0]
        node.walletrecord("put", account_key.hex(), (account_value[:4] + unpaid_pubkey).hex())

        self.log.info("The node starts, and the wallet unlocks with the key set aside")
        self.restart_node(0)
        node = self.nodes[0]
        assert_equal(node.getbalance(), balance)
        # No key data names a seed, so the wallet that has no HD chain gives no warning for it.
        assert "HD chain record is missing" not in node.getinfo()["errors"]
        assert node.validateaddress(bad)["ismine"]
        # The pool entry for a key that is not in the wallet names no lost key: no key data does.
        assert "keys_lost" not in node.getwalletinfo()
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(sorted(node.getwalletinfo()["keys_set_aside"]), set_aside)
        assert not node.validateaddress(bad)["ismine"]
        assert node.validateaddress(good)["ismine"]
        assert node.validateaddress(funded)["ismine"]

        self.log.info("Its coins are not counted, and another key is the default key")
        assert_equal(node.getbalance(), balance - bad_coins)
        default_key = records_of(node, "defaultkey")
        assert_equal(len(default_key), 1)
        assert default_key[0][1] != bad_pubkey

        self.log.info("The unlock removes its pool entry, and new keys come from the others")
        pool_keys = [key for key, _ in records_of(node, "pool")]
        assert pool_key not in pool_keys
        assert foreign_pool_key in pool_keys
        fresh = node.getnewaddress()
        assert fresh != bad
        assert node.validateaddress(fresh)["ismine"]
        account = node.getaccountaddress("salvage account")
        assert account != unpaid
        assert node.validateaddress(account)["ismine"]

        self.log.info("It signs with the keys it has")
        signature = node.signmessage(good, "the good key signs")
        assert node.verifymessage(good, signature, "the good key signs")

        self.log.info("It locks and unlocks again in the same state")
        node.walletlock()
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(sorted(node.getwalletinfo()["keys_set_aside"]), set_aside)
        assert not node.validateaddress(bad)["ismine"]

        self.log.info("It starts again, and the locked wallet does not give out the key set aside")
        self.restart_node(0)
        node = self.nodes[0]
        assert node.getnewaddress() not in set_aside

        self.log.info("A dump passes over a pool entry for a key it does not have, and names the keys it leaves out")
        node.walletpassphrase(PASSPHRASE, 600)
        dump = os.path.join(node.datadir, chain_subdir(self.chain), "salvage_legacy.dump")
        node.dumpwallet(dump)
        with open(dump, encoding="utf-8") as f:
            text = f.read()
        for address in set_aside:
            assert f"# * Not in this dump: the key of {address}," in text
        assert good in text
        assert_equal(sorted(node.getwalletinfo()["keys_set_aside"]), set_aside)
        assert node.validateaddress(fresh)["ismine"]
        assert_equal(node.getbalance(), balance - bad_coins)
        # A move between accounts is in the wallet's records and in no transaction.
        node.move("", "salvage account", 1)
        account_balance = node.getbalance("salvage account")
        assert_equal(account_balance, 1)

        self.log.info("A salvage logs the two keys that hold the same data")
        with node.assert_debug_log(["hold the same data", "Salvage recovered"], timeout=60):
            self.restart_node(0, extra_args=self.extra_args[0] + ["-salvagewallet"])
        node = self.nodes[0]
        with open(os.path.join(node.datadir, chain_subdir(self.chain), "debug.log"), encoding="utf-8") as log:
            same_data = [line for line in log if "hold the same data" in line]
        assert any(bad in line for line in same_data), same_data
        assert any(unpaid in line for line in same_data), same_data
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(sorted(node.getwalletinfo()["keys_set_aside"]), set_aside)

        self.log.info("The salvage keeps the account and the move between accounts")
        assert_equal(node.getaccountaddress("salvage account"), account)
        assert_equal(node.getbalance("salvage account"), account_balance)

        self.log.info("A plain key record in the encrypted wallet is not loaded, and the wallet loads")
        node.walletrecord("put", plain_record[0][0].hex(), plain_record[0][1].hex())
        with node.assert_debug_log([f"a plain key record of {funded} is from before the encryption"], timeout=60):
            self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert node.validateaddress(funded)["ismine"]
        assert_equal(len(records_of(node, "key")), 1)
        assert_equal(sorted(node.getwalletinfo()["keys_set_aside"]), set_aside)

        self.log.info("A salvage leaves it out of the file")
        with node.assert_debug_log([f"a plain key record of {funded} is left out", "Salvage recovered"], timeout=60):
            self.restart_node(0, extra_args=self.extra_args[0] + ["-salvagewallet"])
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(len(records_of(node, "key")), 0)
        assert node.validateaddress(funded)["ismine"]

        self.log.info("Importing the key's true secret replaces its record, and the key is back")
        node.importprivkey(bad_secret, "", False)
        assert_equal(node.getwalletinfo()["keys_set_aside"], [unpaid])
        assert node.validateaddress(bad)["ismine"]
        assert_equal(node.getbalance(), balance)
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(node.getwalletinfo()["keys_set_aside"], [unpaid])
        assert node.validateaddress(bad)["ismine"]
        assert_equal(node.getbalance(), balance)

        self.log.info("A wallet without its master key record loads, and says no passphrase can open it")
        for key, _ in records_of(node, "mkey"):
            node.walletrecord("erase", key.hex())
        self.restart_node(0)
        node = self.nodes[0]
        assert node.validateaddress(good)["ismine"]

        self.log.info("An unlock and a passphrase change say so, instead of calling the passphrase wrong")
        no_master_key = "The wallet holds encrypted keys and no master key record, so no passphrase can open them."
        assert_raises_rpc_error(-4, no_master_key, node.walletpassphrase, PASSPHRASE, 600)
        assert_raises_rpc_error(-4, no_master_key, node.walletpassphrasechange, PASSPHRASE, "another passphrase")
        assert "holds encrypted keys and no master key record" in node.getinfo()["errors"]
        self.stop_node(0, expected_stderr="Gridcoin: wallet.dat holds encrypted keys and no master key record, so no "
                                          "passphrase can open them. Restore the wallet from a backup.")


if __name__ == "__main__":
    WalletSalvageLegacyTest().main()
