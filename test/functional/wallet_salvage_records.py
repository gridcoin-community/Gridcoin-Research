#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""Whether -salvagewallet takes a wallet for plain or encrypted, and which records it keeps.

The node runs with -diskwallet, so the regtest wallet is a file in the real
database environment and survives a restart, a salvage and an encryption.

  - A plain wallet whose database also holds a master key record that does
    not read, one with a salt of a size no wallet writes, an encrypted record
    of one of its keys and an encrypted seed phrase record stays plain through
    a salvage. Those records are left out, and so is a key record whose record
    key goes on past the public key. The wallet keeps its keys, its coins and
    its seed phrase.
  - A plain wallet stays plain where such records are found only by the
    aggressive salvage of a damaged file, as items the database deleted and
    left on their page, among them a master key record that reads.
  - The key data of a key made from the HD seed stays when the key's own
    record is lost, so that the key can be made again from the seed.
  - In an encrypted wallet, an encrypted key record and a key data record
    under a key's public key and more bytes are left out. The key opens at the
    unlock and keeps its path.
  - A master key record that reads and is not whole is left out, and a whole
    copy of it that only the aggressive salvage finds takes its place: the
    wallet opens with its passphrase.
  - A master key record with a byte after what the wallet reads is kept, and
    the wallet opens with its passphrase.
"""

import os
import struct

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, chain_subdir
from test_framework.wallet_records import record_counts, records_of

PASSPHRASE = "salvage records passphrase"

MASTER_KEY = b"\x04mkey" + struct.pack("<I", 1)
# A master key record as a wallet writes one: the encrypted key, the salt, the method, the
# rounds, and no other parameters.
MASTER_KEY_VALUE = (bytes([48]) + bytes(range(150, 198)) + bytes([8]) + bytes(range(200, 208))
                    + struct.pack("<II", 0, 25000) + bytes([0]))
# One that reads, with a salt of a size no wallet writes.
SHORT_SALT_VALUE = (bytes([48]) + bytes(range(150, 198)) + bytes([7]) + bytes(range(200, 207))
                    + struct.pack("<II", 0, 25000) + bytes([0]))
CRYPTED_SECRET = bytes([48]) + bytes(range(100, 148))


def serialized_pubkey(node, address):
    """The public key of an address as a record key holds it: its length, then the key."""
    pubkey = bytes.fromhex(node.validateaddress(address)["pubkey"])
    return bytes([len(pubkey)]) + pubkey


def hd_path(keymeta_value):
    """The HD path of a key data record: version (4 bytes), creation time (8), then the path."""
    return keymeta_value[13:13 + keymeta_value[12]]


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


def rewrite_deleted(data, item, new_item):
    """Writes new_item, of the same length, over the one copy of item on the pages of the file,
    and flags it as deleted. Returns how many copies there were."""
    assert_equal(len(item), len(new_item))
    whole = struct.pack("<HB", len(item), 1) + item
    found = []
    start = 0
    while (pos := data.find(whole, start)) != -1:
        found.append(pos)
        start = pos + 1
    if len(found) == 1:
        pos = found[0]
        data[pos + 2] |= 0x80
        data[pos + 3:pos + 3 + len(item)] = new_item
    return len(found)


class WalletSalvageRecordsTest(GridcoinTestFramework):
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

    def assert_plain(self, node, address, balance):
        """The wallet is plain, holds its key and its coins, and has no encrypted record."""
        assert "unlocked_until" not in node.getwalletinfo()
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(address)["ismine"]
        counts = record_counts(node)
        assert_equal(counts["mkey"], 0)
        assert_equal(counts["ckey"], 0)

    def run_test(self):
        node = self.nodes[0]
        wallet_file = os.path.join(node.datadir, chain_subdir(self.chain), "wallet.dat")

        phrase = node.makeseedphrase()["seedphrase"]
        address = node.getnewaddress()
        node.generatetoaddress(10, address)
        balance = node.getbalance()
        pubkey = serialized_pubkey(node, address)
        ckey = b"\x04ckey" + pubkey

        self.log.info("A plain wallet with encrypted records in its database stays plain through a salvage")
        node.walletrecord("put", MASTER_KEY.hex(), bytes([48, 1, 2]).hex())
        node.walletrecord("put", (b"\x04mkey" + struct.pack("<I", 2)).hex(), SHORT_SALT_VALUE.hex())
        node.walletrecord("put", ckey.hex(), CRYPTED_SECRET.hex())
        own = dict(records_of(node, "key"))[b"\x03key" + pubkey]
        node.walletrecord("put", (b"\x03key" + pubkey + b"\x00").hex(), own.hex())
        # The seed phrase record's data under the encrypted record's name. The load lets an
        # encrypted seed phrase record win over a plain one.
        [(_, seed_phrase)] = records_of(node, "seedphrase")
        node.walletrecord("put", (bytes([11]) + b"cseedphrase").hex(), seed_phrase.hex())
        with node.assert_debug_log([f"the wallet is not encrypted, and an encrypted key record of {address} is left out",
                                    "the wallet is not encrypted, and a master key record is left out",
                                    "the wallet is not encrypted, and an encrypted seed phrase record is left out",
                                    "leaving out a key record: the record key does not end at the public key"]):
            self.salvage()
        node = self.nodes[0]
        self.assert_plain(node, address, balance)
        keys = dict(records_of(node, "key"))
        assert b"\x03key" + pubkey in keys
        assert b"\x03key" + pubkey + b"\x00" not in keys
        assert_equal(record_counts(node)["cseedphrase"], 0)
        assert not node.getseedphraseinfo()["blob_encrypted"]
        assert_equal(node.dumpseedphrase()["seedphrase"], phrase)

        self.log.info("So does one whose damaged file has such records that only the aggressive salvage finds")
        node.walletrecord("put", MASTER_KEY.hex(), MASTER_KEY_VALUE.hex())
        node.walletrecord("put", ckey.hex(), CRYPTED_SECRET.hex())
        self.stop_node(0)
        with open(wallet_file, "rb") as f:
            data = bytearray(f.read())
        for item in (MASTER_KEY, MASTER_KEY_VALUE, ckey, CRYPTED_SECRET):
            assert mark_deleted(data, item) > 0, item.hex()
        # The plain salvage passes over an item flagged as deleted, and the aggressive one returns
        # it. The master key record is whole: had the plain salvage returned it, the wallet would
        # be taken for encrypted, and the checks below would fail.
        # One page more, of zeros, at the end of the file: it does not verify, and the start
        # salvages it with the aggressive pass behind the plain one. The page size is a field of
        # the file's first page, at byte 20.
        page_size = struct.unpack_from("<I", data, 20)[0]
        data += bytes(page_size)
        with open(wallet_file, "wb") as f:
            f.write(data)
        with node.assert_debug_log(["Salvage(aggressive) found",
                                    f"the wallet is not encrypted, and an encrypted key record of {address} is left out",
                                    "the wallet is not encrypted, and a master key record is left out",
                                    "Salvage recovered"], timeout=60):
            self.start_node(0)
        node = self.nodes[0]
        self.assert_plain(node, address, balance)
        node.stderr.seek(0)
        warnings = node.stderr.read().decode("utf-8").strip()
        assert "wallet.dat corrupt, data salvaged!" in warnings, warnings
        self.stop_node(0, expected_stderr=warnings)
        self.start_node(0)
        node = self.nodes[0]
        self.assert_plain(node, address, balance)

        self.log.info("The key data of a key made from the HD seed stays when the key's own record is lost")
        lost = node.getnewaddress()
        lost_pubkey = serialized_pubkey(node, lost)
        lost_path = node.validateaddress(lost)["hdkeypath"]
        node.walletrecord("erase", (b"\x03key" + lost_pubkey).hex())
        self.salvage()
        node = self.nodes[0]
        metas = dict(records_of(node, "keymeta"))
        assert b"\x07keymeta" + lost_pubkey in metas
        assert_equal(hd_path(metas[b"\x07keymeta" + lost_pubkey]).decode(), lost_path)

        self.log.info("An encrypted wallet leaves out a key's records under its public key and more bytes")
        target = node.getnewaddress()
        target_path = node.validateaddress(target)["hdkeypath"]
        node.encryptwallet(PASSPHRASE)
        node.wait_until_stopped()
        self.start_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        target_pubkey = serialized_pubkey(node, target)
        other_secret = [value for key, value in records_of(node, "ckey") if key != b"\x04ckey" + target_pubkey][0]
        node.walletrecord("put", (b"\x04ckey" + target_pubkey + b"\x00").hex(), other_secret.hex())
        other_meta = [value for key, value in records_of(node, "keymeta")
                      if key != b"\x07keymeta" + target_pubkey and hd_path(value).startswith(b"m/")][0]
        assert hd_path(other_meta).decode() != target_path
        node.walletrecord("put", (b"\x07keymeta" + target_pubkey + b"\x00").hex(), other_meta.hex())
        with node.assert_debug_log(["leaving out a ckey record: the record key does not end at the public key",
                                    "leaving out a keymeta record: the record key does not end at the public key"]):
            self.salvage()
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert "keys_set_aside" not in node.getwalletinfo()
        assert node.validateaddress(target)["ismine"]
        assert_equal(node.validateaddress(target)["hdkeypath"], target_path)

        self.log.info("A master key record that reads and is not whole does not keep out a whole copy of it")
        [(master_key, whole)] = records_of(node, "mkey")
        # The same record with a salt one byte short: it reads, and is not whole. The encrypted
        # master key comes first, then the salt, each after its length in one byte.
        salt_at = 1 + whole[0]
        assert_equal(whole[salt_at], 8)
        not_whole = whole[:salt_at] + bytes([7]) + whole[salt_at + 1:salt_at + 8] + whole[salt_at + 9:]
        # A record of the same sizes under another name. In the file it becomes a whole copy of
        # the master key record, deleted and left on its page, which only the aggressive salvage
        # returns.
        decoy_key = b"\x04mkez" + master_key[len(b"\x04mkey"):]
        decoy_value = bytes((i * 7 + 3) % 251 for i in range(len(whole)))
        node.walletrecord("put", decoy_key.hex(), decoy_value.hex())
        node.walletrecord("put", master_key.hex(), not_whole.hex())
        self.stop_node(0)
        with open(wallet_file, "rb") as f:
            data = bytearray(f.read())
        assert_equal(rewrite_deleted(data, decoy_key, master_key), 1)
        assert_equal(rewrite_deleted(data, decoy_value, whole), 1)
        page_size = struct.unpack_from("<I", data, 20)[0]
        data += bytes(page_size)
        with open(wallet_file, "wb") as f:
            f.write(data)
        with node.assert_debug_log(["Salvage(aggressive) found",
                                    "leaving out a mkey record: the master key record is not whole",
                                    "Salvage recovered"], timeout=60):
            self.start_node(0)
        node = self.nodes[0]
        node.stderr.seek(0)
        warnings = node.stderr.read().decode("utf-8").strip()
        assert "wallet.dat corrupt, data salvaged!" in warnings, warnings
        # Only the whole master key record opens with the passphrase.
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(records_of(node, "mkey"), [(master_key, whole)])
        assert node.validateaddress(target)["ismine"]
        self.stop_node(0, expected_stderr=warnings)
        self.start_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert node.validateaddress(target)["ismine"]

        self.log.info("A master key record with a byte after what the wallet reads is kept, and opens")
        [(master_key, whole)] = records_of(node, "mkey")
        node.walletrecord("put", master_key.hex(), (whole + b"\x00").hex())
        self.salvage()
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert_equal(records_of(node, "mkey"), [(master_key, whole + b"\x00")])
        assert node.validateaddress(target)["ismine"]


if __name__ == "__main__":
    WalletSalvageRecordsTest().main()
