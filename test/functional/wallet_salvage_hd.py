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
  - A plain HD wallet that lost the record of a child key makes it again from
    its seed at the start, and the start finds what was paid to it.
  - An encrypted wallet starts after a salvage, locked, with the HD seed it
    had and its coins. It unlocks with its passphrase, the key pool refills,
    and it starts again afterwards.
  - An encrypted wallet whose seed record and child key record do not open
    gets both back at its unlock: the seed from the seed phrase record, the
    child from the seed. The records are replaced.
  - A seed whose phrase has a password of its own cannot be made again: the
    wallet gets a new seed at its unlock, says that new addresses are not
    covered by its seed phrase, and makes new keys.
  - A wallet whose HD chain record does not read, or is erased, loads with a
    standing warning that its new keys are random and not made from the seed.
    With the record back, it has its seed again and no warning.
"""

import os
import struct

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_greater_than, assert_raises_rpc_error, chain_subdir
from test_framework.wallet_records import record_counts, records_of

PASSPHRASE = "salvage test passphrase"


def serialized_pubkey(node, address):
    """The public key of an address of the node's wallet, as the wallet database serializes it."""
    pubkey = bytes.fromhex(node.validateaddress(address)["pubkey"])
    return bytes([len(pubkey)]) + pubkey


def key_record(node, address):
    """The record key of the plain key record of an address."""
    return b"\x03key" + serialized_pubkey(node, address)


def wallet_transaction(node, txid):
    """gettransaction for a transaction the wallet holds. For one it does not hold, gettransaction looks in the
    chain instead, and its result has no details."""
    tx = node.gettransaction(txid)
    assert "details" in tx, f"the wallet does not hold {txid}"
    return tx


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

    def restart_after_warnings(self):
        """Restart node 0, whose last start may have written warnings to stderr, and return it."""
        node = self.nodes[0]
        node.stderr.seek(0)
        self.stop_node(0, expected_stderr=node.stderr.read().decode("utf-8").strip())
        self.start_node(0)
        return self.nodes[0]

    def mine(self, node, address):
        """One block, which takes in what the memory pool holds."""
        node.setmocktime(node.mock_now() + 64)
        node.generatetoaddress(1, address)

    def seed_record(self, node, seed_id, kind=b"\x04ckey"):
        """The record key of the key record of an HD seed, encrypted unless \\p kind says otherwise. Its key data
        has the path "m" and names the seed itself, in the byte order of the record (getwalletinfo shows the id
        reversed)."""
        found = [key[len(b"\x07keymeta"):] for key, value in records_of(node, "keymeta")
                 if value[13:13 + value[12]] == b"m" and value[13 + value[12]:33 + value[12]][::-1].hex() == seed_id]
        assert_equal(len(found), 1)
        return kind + found[0]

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
        # An encrypted key record in this unencrypted wallet, for a key it does not have, with data
        # nothing can open. It must not cost the wallet its plain keys.
        foreign_pubkey = bytes.fromhex(node.makekeypair()["PublicKey"])
        foreign_record = b"\x04ckey" + bytes([len(foreign_pubkey)]) + foreign_pubkey
        node.walletrecord("put", foreign_record.hex(), (bytes([48]) + bytes(range(48))).hex())

        self.restart_node(0)
        node = self.nodes[0]
        assert node.getwalletinfo()["masterkeyid"] != lost_seed
        assert node.validateaddress(before)["ismine"]
        assert node.validateaddress(node.getnewaddress())["ismine"]

        self.log.info("The key whose record cannot be read is set aside, and another key is the default key")
        set_aside = node.getwalletinfo()["keys_set_aside"]
        assert_equal(len(set_aside), 2)
        assert unreadable in set_aside
        # A key set aside is not lost, and neither is a seed, whose loss has a warning of its own.
        assert "keys_lost" not in node.getwalletinfo()
        assert not node.validateaddress(unreadable)["ismine"]
        assert records_of(node, "defaultkey")[0][1] != unreadable_pubkey
        assert "Some wallet key records cannot be read" in node.getinfo()["errors"]
        dump = os.path.join(node.datadir, chain_subdir(self.chain), "salvage_hd.dump")
        node.dumpwallet(dump)
        with open(dump, encoding="utf-8") as f:
            assert f"# * Not in this dump: the key of {unreadable}, whose record cannot be read" in f.read()
        self.log.info("The wallet is not encrypted while a key record cannot be read")
        assert_raises_rpc_error(-16, "some key records of the wallet cannot be read", node.encryptwallet, PASSPHRASE)

        # The records stay in the file and the warning with them. They are taken out here, so that the rest of the
        # test starts from a wallet without them.
        node.walletrecord("erase", (b"\x03key" + unreadable_pubkey).hex())
        node.walletrecord("erase", foreign_record.hex())
        # Without its record, the key's key data would name it among the keys the wallet lost.
        node.walletrecord("erase", (b"\x07keymeta" + unreadable_pubkey).hex())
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
        # The order counter the file holds is far beyond the kept transactions' positions; the salvage keeps the
        # larger of the two.
        node.walletrecord("put", b"\x0corderposnext".hex(), struct.pack("<q", 100000).hex())

        self.salvage()
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(address)["ismine"]
        assert struct.unpack("<q", records_of(node, "orderposnext")[0][1])[0] >= 100000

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
        assert_equal(wallet_transaction(node, pending)["confirmations"], 0)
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

        self.log.info("A child the file lost is made again from the seed, and the start finds what was paid to it")
        lost_child = node.getnewaddress()
        paid = node.sendtoaddress(lost_child, 5)
        self.mine(node, address)
        balance = node.getbalance()
        node.walletrecord("erase", key_record(node, lost_child).hex())
        # A transaction record key is the type and the hash, in the byte order of the record.
        for key, _ in records_of(node, "tx"):
            if key[3:][::-1].hex() == paid:
                node.walletrecord("erase", key.hex())
        with node.assert_debug_log([f"the key of {lost_child} is made again from the HD seed",
                                    "where the file had lost it"], timeout=60):
            self.restart_node(0)
        node = self.nodes[0]
        assert node.validateaddress(lost_child)["ismine"]
        assert_greater_than(wallet_transaction(node, paid)["confirmations"], 0)
        assert_equal(node.getbalance(), balance)

        self.log.info("A child whose record cannot be read is made again at the start, which finds what was paid to it")
        damaged_child = node.getnewaddress()
        paid_damaged = node.sendtoaddress(damaged_child, 4)
        self.mine(node, address)
        balance = node.getbalance()
        plain_keys = dict(records_of(node, "key"))
        node.walletrecord("put", key_record(node, damaged_child).hex(), plain_keys[key_record(node, address)].hex())
        for key, _ in records_of(node, "tx"):
            if key[3:][::-1].hex() == paid_damaged:
                node.walletrecord("erase", key.hex())
        # An encrypted record of a key the wallet holds, as an encryption that never finished leaves one. No
        # passphrase opens it here, and the key's own record is sound.
        stray_child = node.getnewaddress()
        stray_record = b"\x04ckey" + serialized_pubkey(node, stray_child)
        node.walletrecord("put", stray_record.hex(), (bytes([48]) + bytes(range(48))).hex())
        # The same for a key that no seed makes, as an imported one, whose record has no key data either. Its
        # private key is 279 bytes, which the record's size prefix gives in three bytes.
        pair = node.makekeypair()
        held_pubkey = bytes.fromhex(pair["PublicKey"])
        held_secret = bytes.fromhex(pair["PrivateKey"])
        assert_equal(len(held_secret), 279)
        held_name = bytes([len(held_pubkey)]) + held_pubkey
        held_value = b"\xfd" + struct.pack("<H", len(held_secret)) + held_secret
        node.walletrecord("put", (b"\x03key" + held_name).hex(), held_value.hex())
        held_stray = b"\x04ckey" + held_name
        node.walletrecord("put", held_stray.hex(), (bytes([48]) + bytes(range(48))).hex())
        # Without -rescan the start scans from where the best block records say; the repair must erase them.
        with node.assert_debug_log([f"the key of {damaged_child} is made again from the HD seed",
                                    "and replaces the record that was set aside"], timeout=60):
            self.restart_node(0, extra_args=self.extra_args[0] + ["-rescan=0"])
        node = self.nodes[0]
        assert node.validateaddress(damaged_child)["ismine"]
        assert_greater_than(wallet_transaction(node, paid_damaged)["confirmations"], 0)
        assert_equal(node.getbalance(), balance)

        self.log.info("The encrypted record of a key the wallet holds is erased, and the key is not set aside")
        assert node.validateaddress(stray_child)["ismine"]
        assert "keys_set_aside" not in node.getwalletinfo()
        assert stray_record not in dict(records_of(node, "ckey"))
        # The key no seed makes keeps its record, and its key data, written with it, dates it to the start of the
        # chain. Key data: version (4 bytes), then the creation time (8).
        assert held_stray not in dict(records_of(node, "ckey"))
        assert_equal(dict(records_of(node, "key"))[b"\x03key" + held_name], held_value)
        assert_equal(dict(records_of(node, "keymeta"))[b"\x07keymeta" + held_name][4:12], struct.pack("<q", 1))

        self.log.info("A salvage that cannot keep the seed says so, and the start makes it again from the phrase")
        seed_key = self.seed_record(node, seed, kind=b"\x03key")
        other = [value for key, value in records_of(node, "key") if key != seed_key][0]
        node.walletrecord("put", seed_key.hex(), other.hex())
        with node.assert_debug_log([f"the HD chain names the seed {seed}, which the salvage could not keep",
                                    "is made again from the seed phrase record"], timeout=60):
            self.salvage()
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(lost_child)["ismine"]

        self.log.info("An HD chain whose counter is damaged is not trusted, and the start makes no keys for it")
        # The HD chain record: version (4 bytes), the counter (4), then the seed's id.
        chain_key, chain_value = records_of(node, "hdchain")[0]
        keys_before = len(records_of(node, "key"))
        node.walletrecord("put", chain_key.hex(),
                          (chain_value[:4] + struct.pack("<I", 1 << 30) + chain_value[8:]).hex())
        with node.assert_debug_log([f"the HD chain's counter {1 << 30} is beyond the last child of its seed",
                                    "and is not trusted"], timeout=60):
            self.restart_node(0)
        node = self.nodes[0]
        # At most a key pool's worth of new keys, as a start can make; not one for every number below the counter.
        assert len(records_of(node, "key")) < keys_before + 200
        # The counter is put back, and the next start reads it.
        node.walletrecord("put", chain_key.hex(), chain_value.hex())
        self.restart_node(0)
        node = self.nodes[0]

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

        self.log.info("An encrypted wallet whose seed and a child do not open gets both back at its unlock")
        node.walletpassphrase(PASSPHRASE, 600)
        seed_record = self.seed_record(node, seed)
        fresh_record = b"\x04ckey" + serialized_pubkey(node, fresh)
        others = [value for key, value in records_of(node, "ckey") if key not in (seed_record, fresh_record)]
        node.walletrecord("put", seed_record.hex(), others[0].hex())
        node.walletrecord("put", fresh_record.hex(), others[1].hex())
        with node.assert_debug_log(["is made again from the seed phrase record",
                                    f"the key of {fresh} is made again from the HD seed"], timeout=60):
            self.restart_node(0)
            node = self.nodes[0]
            node.walletpassphrase(PASSPHRASE, 600)
        info = node.getwalletinfo()
        assert "keys_set_aside" not in info
        assert_equal(info["masterkeyid"], seed)
        assert node.validateaddress(fresh)["ismine"]
        assert_equal(node.getbalance(), balance)
        newer = node.getnewaddress()
        assert node.validateaddress(newer)["ismine"]

        self.log.info("The records are replaced, and the next start opens them")
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert "keys_set_aside" not in node.getwalletinfo()
        assert node.validateaddress(fresh)["ismine"]

        self.log.info("A child an encrypted wallet lost is made again at its unlock, and the wallet asks for a restart")
        unseen_child = node.getnewaddress()
        unseen_paid = node.sendtoaddress(unseen_child, 5)
        self.mine(node, address)
        node.walletrecord("erase", (b"\x04ckey" + serialized_pubkey(node, unseen_child)).hex())
        for key, _ in records_of(node, "tx"):
            if key[3:][::-1].hex() == unseen_paid:
                node.walletrecord("erase", key.hex())
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert node.validateaddress(unseen_child)["ismine"]
        assert "Restart the wallet: the next start scans the chain" in node.getinfo()["errors"]
        # The best block records are erased, and stay so until the restart, also when a block
        # connected since would write them.
        self.mine(node, address)
        assert_equal(len(records_of(node, "bestblock_nomerkle")), 0)

        self.log.info("The next start scans the chain and finds what was paid to it")
        self.restart_node(0)
        node = self.nodes[0]
        assert_greater_than(wallet_transaction(node, unseen_paid)["confirmations"], 0)
        assert_equal(node.getreceivedbyaddress(unseen_child), 5)
        node.walletpassphrase(PASSPHRASE, 600)

        self.log.info("A seed whose phrase has a password of its own is not made again, and the wallet gets a new one")
        # A wallet keeps one seed phrase, so this is a new wallet whose phrase has a password.
        self.stop_node(0)
        os.remove(os.path.join(node.datadir, chain_subdir(self.chain), "wallet.dat"))
        self.start_node(0)
        node = self.nodes[0]
        protected_seed = node.makeseedphrase("phrase password")["phrase_master_key_id"]
        fresh = node.getnewaddress()
        balance = node.getbalance()
        node.encryptwallet(PASSPHRASE)
        node.wait_until_stopped()
        self.start_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(node.getwalletinfo()["masterkeyid"], protected_seed)
        seed_record = self.seed_record(node, protected_seed)
        other = [value for key, value in records_of(node, "ckey") if key != seed_record][0]
        node.walletrecord("put", seed_record.hex(), other.hex())
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        info = node.getwalletinfo()
        assert_equal(len(info["keys_set_aside"]), 1)
        assert info["masterkeyid"] != protected_seed
        assert "not covered by your seed phrase" in node.getinfo()["errors"]
        newest = node.getnewaddress()
        assert node.validateaddress(newest)["ismine"]
        assert node.validateaddress(fresh)["ismine"]
        assert_equal(node.getbalance(), balance)

        self.log.info("It starts again with the new seed")
        new_seed = info["masterkeyid"]
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(node.getwalletinfo()["masterkeyid"], new_seed)
        assert node.validateaddress(newest)["ismine"]

        self.log.info("An HD chain record that does not read leaves the wallet loaded, with a standing warning")
        no_chain = "holds keys made from an HD seed, but its HD chain record is missing or cannot be read"
        assert no_chain not in node.getinfo()["errors"]
        chain_key, chain_value = records_of(node, "hdchain")[0]
        # Half of the record, which does not read.
        node.walletrecord("put", chain_key.hex(), chain_value[:len(chain_value) // 2].hex())
        node = self.restart_after_warnings()
        assert "masterkeyid" not in node.getwalletinfo()
        assert no_chain in node.getinfo()["errors"]
        node.stderr.seek(0)
        assert no_chain in node.stderr.read().decode("utf-8")

        self.log.info("So does one whose HD chain record is erased")
        node.walletpassphrase(PASSPHRASE, 600)
        node.walletrecord("erase", chain_key.hex())
        node = self.restart_after_warnings()
        assert "masterkeyid" not in node.getwalletinfo()
        assert no_chain in node.getinfo()["errors"]

        self.log.info("With the record back, the wallet has its seed again and no warning")
        node.walletpassphrase(PASSPHRASE, 600)
        node.walletrecord("put", chain_key.hex(), chain_value.hex())
        node = self.restart_after_warnings()
        assert_equal(node.getwalletinfo()["masterkeyid"], new_seed)
        assert no_chain not in node.getinfo()["errors"]

        self.log.info("upgradewallet gives a wallet with no HD chain a new seed, and the warning goes at once")
        node.walletpassphrase(PASSPHRASE, 600)
        node.walletrecord("erase", chain_key.hex())
        node = self.restart_after_warnings()
        assert no_chain in node.getinfo()["errors"]
        node.walletpassphrase(PASSPHRASE, 600)
        node.upgradewallet()
        upgraded_seed = node.getwalletinfo()["masterkeyid"]
        assert upgraded_seed != new_seed
        assert no_chain not in node.getinfo()["errors"]
        node = self.restart_after_warnings()
        assert_equal(node.getwalletinfo()["masterkeyid"], upgraded_seed)
        assert no_chain not in node.getinfo()["errors"]


if __name__ == "__main__":
    WalletSalvageHdTest().main()
