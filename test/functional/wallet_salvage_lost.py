#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""The keys a salvage could not keep, and how the wallet names them.

The node runs with -diskwallet. Its HD seed is lost first, so that nothing
makes the keys below again: what the wallet cannot make again, it names.

  - A salvage names every key it could not keep, by what the records the
    database holds say of it: its own key record, left out because it cannot
    be read; its key data; the default key; and an account. getwalletinfo
    lists them under keys_lost. The start that salvaged says so on the
    console, and the warning stands at the next start, which says nothing on
    the console.
  - Not named: a key that the key pool had not handed out, whose key data
    goes; a key that only an address book entry with the purpose "receive"
    names; and the lost seed, which has a warning of its own.
  - A key imported again leaves the list.
  - A start that finds a default key it does not hold names it before
    another key takes its place.
  - acknowledgelostkeys is refused without the record of a finished scan
    and while the node is not in sync. It acknowledges one key or every
    one; the acknowledged keys move to keys_lost_acknowledged, and the
    warning goes once none is left unacknowledged. The acknowledgements
    survive a salvage, which leaves out one under a longer record key, and
    one goes when its key is imported again.
  - An account record that only the aggressive salvage of a damaged file
    finds names no key.
"""

import os
import struct

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error, chain_subdir
from test_framework.wallet_records import records_of

# The start of the standing warning about lost keys.
LOST = "Some wallet keys are lost: the wallet file holds no record of them that it can use."


def compact_size_string(text):
    """A short string as the wallet database serializes it: its length in one byte, then its bytes."""
    return bytes([len(text)]) + text.encode("ascii")


def mark_deleted(data, item):
    """Flags every copy of a key or data item on the pages of the file as deleted, which is how
    the database leaves an item it has deleted and not yet taken off its page. An item is its
    length (two bytes), its type and its bytes. Returns how many copies it flagged."""
    whole = struct.pack("<HB", len(item), 1) + item
    count = 0
    start = 0
    while (pos := data.find(whole, start)) != -1:
        data[pos + 2] |= 0x80
        count += 1
        start = pos + 1
    return count


def address_of(node, pubkey):
    """The address of a public key, from a script that pays to the key."""
    return node.decodescript((bytes([len(pubkey)]) + pubkey + b"\xac").hex())["addresses"][0]


def serialized_pubkey(node, address):
    """The public key of an address of the node's wallet, as the wallet database serializes it."""
    pubkey = bytes.fromhex(node.validateaddress(address)["pubkey"])
    return bytes([len(pubkey)]) + pubkey


class WalletSalvageLostTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.chain = "regtest"
        self.setup_clean_chain = True
        # The second node only makes the key that the first imports.
        self.extra_args = [["-diskwallet", "-staking=0", "-connect=0", "-listen=0"],
                           ["-staking=0", "-connect=0", "-listen=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def run_test(self):
        node = self.nodes[0]
        funded = node.getnewaddress()
        node.generatetoaddress(10, funded)

        self.log.info("Keys that the records name in different ways")
        # An account record: its name, then a version (4 bytes) and the account's public key. The
        # account RPCs are being retired, so the test writes the record itself.
        account = node.getnewaddress()
        node.walletrecord("put", (compact_size_string("acc") + compact_size_string("lost account")).hex(),
                          (struct.pack("<i", 1) + serialized_pubkey(node, account)).hex())
        # A receiving address in the address book, as an RPC records one for an address the wallet owns.
        labelled = node.getnewaddress()
        node.walletrecord("put", (compact_size_string("purpose") + compact_size_string(labelled)).hex(),
                          compact_size_string("receive").hex())
        imported = self.nodes[1].getnewaddress()
        secret = self.nodes[1].dumpprivkey(imported)
        node.importprivkey(secret, "", False)
        self.stop_node(1)

        # The default key, and a key pool entry: version (4 bytes), time (8), then the public key.
        [(_, default_pubkey)] = records_of(node, "defaultkey")
        default = address_of(node, default_pubkey[1:])
        pool_pubkey = records_of(node, "pool")[0][1][12:]
        pool = address_of(node, pool_pubkey[1:])
        # The seed: its key data has the path "m", after a version (4 bytes) and a creation time (8).
        [seed_pubkey] = [key[len(b"\x07keymeta"):] for key, value in records_of(node, "keymeta")
                         if value[13:13 + value[12]] == b"m"]
        seed = address_of(node, seed_pubkey[1:])
        assert_equal(len({account, labelled, imported, default, pool, seed, funded}), 7)

        self.log.info("The seed's record is lost, and the records of the other keys with their key data")
        node.walletrecord("erase", (b"\x03key" + seed_pubkey).hex())
        for pubkey in (serialized_pubkey(node, account), serialized_pubkey(node, labelled), default_pubkey):
            node.walletrecord("erase", (b"\x03key" + pubkey).hex())
            node.walletrecord("erase", (b"\x07keymeta" + pubkey).hex())
        # The key pool entry's key loses its record and keeps its key data.
        node.walletrecord("erase", (b"\x03key" + pool_pubkey).hex())
        # The imported key's record holds the data of another key, and cannot be read; its key data is lost.
        imported_pubkey = serialized_pubkey(node, imported)
        other = dict(records_of(node, "key"))[b"\x03key" + serialized_pubkey(node, funded)]
        node.walletrecord("put", (b"\x03key" + imported_pubkey).hex(), other.hex())
        node.walletrecord("erase", (b"\x07keymeta" + imported_pubkey).hex())

        self.log.info("The salvage names each, and getwalletinfo lists them")
        lost = sorted([account, imported, default])
        with node.assert_debug_log([f"the salvage could not keep the key of {address}" for address in lost]
                                   + ["leaving out a key record",
                                      "1 keys that the key pool had not handed out could not be kept",
                                      "which the salvage could not keep"]
                                   + [f"the wallet knows of the key of {address} and holds no record of it"
                                      for address in lost]):
            self.restart_node(0, extra_args=self.extra_args[0] + ["-salvagewallet"])
        node = self.nodes[0]
        assert_equal(sorted(node.getwalletinfo()["keys_lost"]), lost)
        assert LOST in node.getinfo()["errors"]
        assert node.validateaddress(funded)["ismine"]
        node.stderr.seek(0)
        warnings = node.stderr.read().decode("utf-8").strip()
        assert LOST in warnings, warnings
        assert "The wallet does not hold its HD seed" in warnings, warnings

        self.log.info("Not named: a key the key pool had not handed out, a receiving label alone, the seed")
        listed = node.getwalletinfo()["keys_lost"]
        for address in (pool, labelled, seed):
            assert address not in listed, address
        # The key data of the key the key pool had not handed out goes with it.
        assert b"\x07keymeta" + pool_pubkey not in dict(records_of(node, "keymeta"))
        # The salvage names the seed only as the seed of the HD chain.
        with open(os.path.join(node.datadir, chain_subdir(self.chain), "debug.log"), encoding="utf-8") as log:
            assert f"the salvage could not keep the key of {seed}" not in log.read()

        self.log.info("The next start lists them and keeps the warning, without saying it on the console")
        self.stop_node(0, expected_stderr=warnings)
        self.start_node(0)
        node = self.nodes[0]
        assert_equal(sorted(node.getwalletinfo()["keys_lost"]), lost)
        assert LOST in node.getinfo()["errors"]

        self.log.info("A key imported again leaves the list")
        node.importprivkey(secret, "", False)
        assert node.validateaddress(imported)["ismine"]
        assert_equal(sorted(node.getwalletinfo()["keys_lost"]), sorted(set(lost) - {imported}))

        self.log.info("A default key whose record is lost outside a salvage is named before it is replaced")
        node.walletrecord("erase", (b"\x03key" + imported_pubkey).hex())
        node.walletrecord("erase", (b"\x07keymeta" + imported_pubkey).hex())
        node.walletrecord("put", compact_size_string("defaultkey").hex(), imported_pubkey.hex())
        self.restart_node(0)
        node = self.nodes[0]
        assert_equal(sorted(node.getwalletinfo()["keys_lost"]), lost)
        assert records_of(node, "defaultkey")[0][1] != imported_pubkey

        self.log.info("Lost keys are acknowledged only once a finished scan has rebuilt the balance")
        # Without the record of a finished scan the balance may not be complete.
        bookmarks = records_of(node, "bestblock") + records_of(node, "bestblock_nomerkle")
        assert bookmarks
        for key, _ in bookmarks:
            node.walletrecord("erase", key.hex())
        assert_raises_rpc_error(-4, "no record of a finished scan", node.acknowledgelostkeys)
        for key, value in bookmarks:
            node.walletrecord("put", key.hex(), value.hex())
        # Nor while the node is not in sync: its last block is three hours old.
        tip_time = node.getblock(node.getbestblockhash())["time"]
        node.setmocktime(tip_time + 3 * 60 * 60)
        assert_raises_rpc_error(-10, "not in sync", node.acknowledgelostkeys)
        node.setmocktime(0)
        # A block of now: the node is in sync however long the test has run, as under Valgrind.
        node.generatetoaddress(1, funded)

        self.log.info("One lost key is acknowledged, then the others, and the warning goes")
        assert_raises_rpc_error(-5, "is not a lost key", node.acknowledgelostkeys, [funded])
        assert_equal(node.acknowledgelostkeys([account]), [account])
        info = node.getwalletinfo()
        assert_equal(info["keys_lost_acknowledged"], [account])
        assert_equal(sorted(info["keys_lost"]), sorted(set(lost) - {account}))
        assert LOST in node.getinfo()["errors"]
        assert_equal(sorted(node.acknowledgelostkeys()), lost)
        info = node.getwalletinfo()
        assert "keys_lost" not in info
        assert_equal(sorted(info["keys_lost_acknowledged"]), lost)
        assert LOST not in node.getinfo()["errors"]

        self.log.info("The acknowledgements stay through a salvage, and the start says nothing of them")
        # And one more record under the id of an acknowledged key and a byte more, which the
        # salvage leaves out.
        ack_key, ack_value = records_of(node, "lostkeyack")[0]
        node.walletrecord("put", (ack_key + b"\x00").hex(), ack_value.hex())
        with node.assert_debug_log(["leaving out a lostkeyack record: the record key goes on after what the wallet reads"]):
            self.restart_node(0, extra_args=self.extra_args[0] + ["-salvagewallet"])
        node = self.nodes[0]
        info = node.getwalletinfo()
        assert "keys_lost" not in info
        assert_equal(sorted(info["keys_lost_acknowledged"]), lost)
        assert LOST not in node.getinfo()["errors"]
        assert_equal(len(records_of(node, "lostkeyack")), len(lost))

        self.log.info("An acknowledged key that comes back leaves the list, and its record goes")
        acknowledgements = dict(records_of(node, "lostkeyack"))
        node.importprivkey(secret, "", False)
        assert_equal(sorted(node.getwalletinfo()["keys_lost_acknowledged"]), sorted(set(lost) - {imported}))
        assert_equal(len(records_of(node, "lostkeyack")), len(lost) - 1)

        self.log.info("An acknowledgement of a key the wallet holds goes at the next load")
        # As one stays when the erase fails as its key comes back.
        [(stale_key, stale_value)] = [(key, value) for key, value in acknowledgements.items()
                                      if key not in dict(records_of(node, "lostkeyack"))]
        node.walletrecord("put", stale_key.hex(), stale_value.hex())
        self.restart_node(0)
        node = self.nodes[0]
        assert stale_key not in dict(records_of(node, "lostkeyack"))
        assert_equal(sorted(node.getwalletinfo()["keys_lost_acknowledged"]), sorted(set(lost) - {imported}))

        self.log.info("An account record that only the aggressive salvage finds names no key")
        foreign_pubkey = bytes.fromhex(node.makekeypair()["PublicKey"])
        foreign = address_of(node, foreign_pubkey)
        account_key = compact_size_string("acc") + compact_size_string("foreign account")
        account_value = struct.pack("<i", 1) + bytes([len(foreign_pubkey)]) + foreign_pubkey
        node.walletrecord("put", account_key.hex(), account_value.hex())
        self.stop_node(0)
        wallet_file = os.path.join(node.datadir, chain_subdir(self.chain), "wallet.dat")
        with open(wallet_file, "rb") as f:
            data = bytearray(f.read())
        for item in (account_key, account_value):
            assert mark_deleted(data, item) > 0, item.hex()
        # One page more, of zeros: the file does not verify, and the start salvages it with the
        # aggressive pass behind the plain one. The page size is a field of the first page, at byte 20.
        data += bytes(struct.unpack_from("<I", data, 20)[0])
        with open(wallet_file, "wb") as f:
            f.write(data)
        with node.assert_debug_log(["Salvage(aggressive) found", "Salvage recovered"], timeout=60):
            self.start_node(0)
        node = self.nodes[0]
        assert foreign not in node.getwalletinfo().get("keys_lost", [])
        node.stderr.seek(0)
        warnings = node.stderr.read().decode("utf-8").strip()
        assert "wallet.dat corrupt, data salvaged!" in warnings, warnings
        self.stop_node(0, expected_stderr=warnings)
        self.start_node(0)

if __name__ == "__main__":
    WalletSalvageLostTest().main()
