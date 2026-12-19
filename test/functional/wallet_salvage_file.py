#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""A wallet file that the database cannot open as it is.

The node runs with -diskwallet, so the regtest wallet is a file in the real
database environment.

  - A wallet file whose pages carry the log sequence numbers of a database
    environment that is gone (the node was killed, and the log files were not
    moved with the wallet) loads with every record it has, with and without
    -salvagewallet.
  - Where the name under which the file as it was would be kept before the
    reset is taken, by a link too, nothing there is changed and the reset is
    not done. The next start, with the name free, does it.
  - A wallet file with one damaged page is salvaged when the node starts, with
    the aggressive salvage behind the plain one.
  - A wallet file that is not a database stops the start with one message. The
    file is left as it is under its own name, and the next start says the same
    instead of making a new, empty wallet. In a new data directory, where no
    block index has been made yet, the node then exits with status 1, not with
    a crash at shutdown.
  - A wallet file none of whose key records can be read stops the start with
    one message, on that start and the next, instead of being taken for a new
    wallet. A salvage of it says no key could be recovered, and the start
    after it finds the file as it was.
  - So does an encrypted wallet file whose encrypted key records are all
    erased: no passphrase could unlock it, and a key the start made in it
    would be plain, which the next load would pass over.
  - A copy that stopped part way through a page is filled out with zeros to
    a whole page before the reset, and a key record in the part of the page
    that is there is kept.
"""

import os
import shutil
import struct
import time

from test_framework.test_framework import GridcoinTestFramework
from test_framework.test_node import ErrorMatch
from test_framework.util import assert_equal, assert_greater_than, chain_subdir
from test_framework.wallet_records import record_counts, record_type, records_of


# What the node logs when it resets the sequence numbers of a wallet file and the file then verifies.
RESET = "carried the log sequence numbers of another database environment"

# The warning of each start of a wallet that has keys from an HD seed and no HD chain record.
NO_HD_CHAIN = "holds keys made from an HD seed, but its HD chain record is missing or cannot be read"

PASSPHRASE = "salvage test passphrase"


def cut_in_a_page(data):
    """Where to cut a wallet file so that it ends inside a btree leaf page whose part in front of the cut holds a
    whole key record, with more of the page behind the cut, and no other copy of that record anywhere in the file.
    Pages are tried from the end of the file. Returns the byte to cut at, and the record's key and value.

    A page starts with a 26-byte header: the item count at byte 20 and the page type at byte 25 (5 is a btree
    leaf). An array of item offsets follows it, a key and its value at each pair of places. The items themselves
    are packed from the end of the page down. Each holds its length in two bytes and its type in one (1 is data in
    the page, not deleted), then the bytes.
    """
    page_size = struct.unpack_from("<I", data, 20)[0]
    for page in range(len(data) // page_size - 1, 0, -1):
        start = page * page_size
        entries = struct.unpack_from("<H", data, start + 20)[0]
        if data[start + 25] != 5 or entries < 2:
            continue
        items = []
        for i in range(entries):
            offset = struct.unpack_from("<H", data, start + 26 + 2 * i)[0]
            length, kind = struct.unpack_from("<HB", data, start + offset)
            items.append((offset, offset + 3 + length, kind))
        last_start = max(offset for offset, _, _ in items)
        found = None
        for k in range(0, entries - 1, 2):
            (key_at, key_end, key_kind), (value_at, value_end, value_kind) = items[k], items[k + 1]
            if key_kind != 1 or value_kind != 1:
                continue
            key = data[start + key_at + 3:key_end + start]
            end = max(key_end, value_end)
            # The only copy of the record in the file, so that no other page can give it back.
            if (record_type(key) == "key" and end <= last_start and data.count(key) == 1
                    and (found is None or end < found[0])):
                found = (end, key, data[start + value_at + 3:value_end + start])
        if found:
            return start + found[0], found[1], found[2]
    raise AssertionError("no leaf page holds a whole key record in front of other items")


class WalletSalvageFileTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 1
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-diskwallet", "-debug=walletdb", "-staking=0", "-connect=0", "-listen=0"]]

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()

    def crash_node(self, i):
        """Kill node i with SIGKILL: no shutdown code runs, so the wallet file keeps its sequence numbers."""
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

    def start_until_it_stops(self, i, expected_status=None):
        """Start node i and wait for it to stop by itself, and return what it wrote to stderr. A start that fails
        late in init can answer RPC first, so the wait is for the process, not for an RPC connection. With
        expected_status, the exit status must be that one: a crash ends the process with a signal instead."""
        node = self.nodes[i]
        node.start()
        node.process.wait(timeout=self.rpc_timeout)
        assert node.process.returncode != 0, "the node started"
        if expected_status is not None:
            assert_equal(node.process.returncode, expected_status)
        node.stderr.seek(0)
        stderr = node.stderr.read().decode("utf-8").strip()

        node.running = False
        node.process = None
        node.rpc_connected = False
        node.rpc = None
        node.stdout.close()
        node.stderr.close()
        return stderr

    def run_test(self):
        node = self.nodes[0]
        chain_dir = os.path.join(node.datadir, chain_subdir(self.chain))
        wallet_file = os.path.join(chain_dir, "wallet.dat")

        self.log.info("A wallet file with the sequence numbers of a lost environment loads with all it has")
        address = node.getnewaddress()
        # The flush thread writes the file two seconds after the wallet's last change.
        with node.assert_debug_log(["Flushed wallet.dat"], timeout=30):
            node.generatetoaddress(10, address)
        balance = node.getbalance()
        assert_greater_than(balance, 0)
        seed = node.getwalletinfo()["masterkeyid"]

        self.crash_node(0)
        shutil.rmtree(os.path.join(chain_dir, "database"))

        with node.assert_debug_log([RESET], timeout=60):
            self.start_node(0)
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(address)["ismine"]

        self.log.info("So does one that is started with -salvagewallet")
        # Enough new keys that the database takes new pages, which is what puts the sequence
        # numbers of this environment into the file's first page.
        with node.assert_debug_log(["Flushed wallet.dat"], timeout=60):
            node.keypoolrefill(400)
            second = node.getnewaddress()
        self.crash_node(0)
        shutil.rmtree(os.path.join(chain_dir, "database"))

        with node.assert_debug_log([RESET, "Salvage recovered"], timeout=60):
            self.start_node(0, extra_args=self.extra_args[0] + ["-salvagewallet"])
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)
        assert node.validateaddress(address)["ismine"]
        assert node.validateaddress(second)["ismine"]
        self.stop_node(0)

        self.log.info("A wallet file that is not a database stops the start with one message")
        good_wallet = wallet_file + ".good"
        shutil.copyfile(wallet_file, good_wallet)
        garbage = bytes((i * 131 + 7) % 256 for i in range(8192))
        with open(wallet_file, "wb") as f:
            f.write(garbage)

        message = ("Gridcoin: wallet.dat cannot be read, and no key could be recovered from it. It is not removed. "
                   "Restore the wallet from a backup, or move the file away to start with a new wallet.")
        node.assert_start_raises_init_error(expected_msg=message, match=ErrorMatch.FULL_TEXT)
        with open(wallet_file, "rb") as f:
            assert f.read() == garbage, "the wallet file was changed or replaced"

        self.log.info("The next start says the same, and makes no new wallet")
        node.assert_start_raises_init_error(expected_msg=message, match=ErrorMatch.FULL_TEXT)
        with open(wallet_file, "rb") as f:
            assert f.read() == garbage, "the wallet file was changed or replaced"

        self.log.info("So does a start in a new data directory, and the node exits without a crash")
        # The start stops before a block index is made, and the shutdown after it must not open one.
        kept_dir = chain_dir + ".kept"
        os.rename(chain_dir, kept_dir)
        os.mkdir(chain_dir)
        os.chmod(chain_dir, os.stat(kept_dir).st_mode & 0o7777)
        shutil.copy2(os.path.join(kept_dir, "wallet.dat"), wallet_file)
        assert_equal(self.start_until_it_stops(0, expected_status=1), message)
        with open(wallet_file, "rb") as f:
            assert f.read() == garbage, "the wallet file was changed or replaced"
        shutil.rmtree(chain_dir)
        os.rename(kept_dir, chain_dir)

        self.log.info("With the wallet file back, the node starts with its coins")
        shutil.copyfile(good_wallet, wallet_file)
        self.start_node(0)
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)

        self.log.info("A taken name for the file as it was is left alone, and the reset is not done")
        # New pages again, which carry the sequence numbers of this environment.
        with node.assert_debug_log(["Flushed wallet.dat"], timeout=60):
            node.keypoolrefill(800)
        self.crash_node(0)
        shutil.rmtree(os.path.join(chain_dir, "database"))
        with open(wallet_file, "rb") as f:
            crashed = f.read()

        # The file as it was is kept under a name that holds the second of the verify, so a link to
        # another file is put at each second the start can reach.
        canary = os.path.join(self.options.tmpdir, "canary")
        with open(canary, "wb") as f:
            f.write(b"canary")
        now = int(time.time())
        links = [os.path.join(chain_dir, f"wallet.{t}.lsn.bak") for t in range(now, now + 300)]
        for link in links:
            os.symlink(canary, link)

        with node.assert_debug_log(["before a reset of its log sequence numbers"], unexpected_msgs=[RESET],
                                   timeout=60):
            node.assert_start_raises_init_error(expected_msg=message, match=ErrorMatch.FULL_TEXT)
        with open(canary, "rb") as f:
            assert_equal(f.read(), b"canary")
        assert all(os.path.islink(link) for link in links), "a link was replaced"
        with open(wallet_file, "rb") as f:
            assert f.read() == crashed, "the wallet file was changed"

        self.log.info("With the name free, the next start resets the numbers and loads the wallet")
        for link in links:
            os.remove(link)
        with node.assert_debug_log([RESET], timeout=60):
            self.start_node(0)
        node = self.nodes[0]
        assert_equal(node.getwalletinfo()["masterkeyid"], seed)
        assert_equal(node.getbalance(), balance)

        self.log.info("A wallet file with a damaged page is salvaged, the aggressive pass behind the plain one")
        self.stop_node(0)
        with open(wallet_file, "rb") as f:
            data = bytearray(f.read())
        # The page size is a field of the file's first page, at byte 20.
        page_size = struct.unpack_from("<I", data, 20)[0]
        pages = len(data) // page_size
        assert pages >= 4, pages
        damaged = pages // 2
        data[damaged * page_size:(damaged + 1) * page_size] = bytes((i * 37 + 11) % 256 for i in range(page_size))
        with open(wallet_file, "wb") as f:
            f.write(data)

        with node.assert_debug_log(["Salvage(aggressive) found", "Salvage recovered"], timeout=60):
            self.start_node(0)
        node = self.nodes[0]
        assert_greater_than(record_counts(node)["key"], 0)
        # The start warns that the file was salvaged. A seed on the damaged page adds a warning of its own. So does
        # the HD chain record, and that warning stands: each later start of this wallet gives it again.
        node.stderr.seek(0)
        warnings = node.stderr.read().decode("utf-8").strip()
        assert "wallet.dat corrupt, data salvaged!" in warnings, warnings
        standing = "\n".join(line for line in warnings.splitlines() if NO_HD_CHAIN in line)
        self.stop_node(0, expected_stderr=warnings)

        self.log.info("A wallet file none of whose key records can be read stops the start with one message")
        self.start_node(0)
        node = self.nodes[0]
        keys = records_of(node, "key")
        assert_greater_than(len(keys), 1)
        # Each key record gets the data of the next, so that no private key matches its public key.
        for (key, _), (_, value) in zip(keys, keys[1:] + keys[:1]):
            node.walletrecord("put", key.hex(), value.hex())
        self.stop_node(0, expected_stderr=standing)
        damaged = ("Gridcoin: wallet.dat is damaged and cannot be loaded. Start with -salvagewallet to recover what can "
                   "be read from it, or restore the wallet from a backup. The debug log says what could not be read.")
        with node.assert_debug_log([f"the wallet file has {len(keys)} key records and none of them can be read"]):
            node.assert_start_raises_init_error(expected_msg=damaged, match=ErrorMatch.FULL_TEXT)

        self.log.info("The next start says the same, and makes no new wallet")
        node.assert_start_raises_init_error(expected_msg=damaged, match=ErrorMatch.FULL_TEXT)

        self.log.info("A salvage of it finds no key, says so and leaves the file for the next start")
        with open(wallet_file, "rb") as f:
            unreadable_keys = f.read()
        # The salvage reads the file where it is, and renames nothing when it keeps no key.
        with node.assert_debug_log(["Salvage recovered no key from wallet.dat. It keeps its name and is not changed."],
                                   unexpected_msgs=["Renamed", "Failed to rename"], timeout=60):
            node.assert_start_raises_init_error(extra_args=self.extra_args[0] + ["-salvagewallet"],
                                                expected_msg=message, match=ErrorMatch.FULL_TEXT)
        with open(wallet_file, "rb") as f:
            assert f.read() == unreadable_keys, "the salvage changed the wallet file"
        # The next start reads the same file, whose key records it cannot read, and does not take it for a new
        # wallet.
        assert_equal(self.start_until_it_stops(0), damaged)

        self.log.info("A start without -diskwallet keeps the wallet in memory and leaves the file alone")
        with open(wallet_file, "rb") as f:
            on_disk = f.read()
        in_memory = [arg for arg in self.extra_args[0] if arg != "-diskwallet"]
        with node.assert_debug_log(["wallet.dat is not used, because the wallet is in memory"], timeout=30):
            self.start_node(0, extra_args=in_memory)
        self.stop_node(0)
        with open(wallet_file, "rb") as f:
            assert f.read() == on_disk, "the wallet file was changed"

        self.log.info("A wallet file with a master key record and no key that loads stops the start with one message")
        shutil.copyfile(good_wallet, wallet_file)
        self.start_node(0)
        node = self.nodes[0]
        node.encryptwallet(PASSPHRASE)
        node.wait_until_stopped()
        self.start_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        # The key pool is full before the records go, so that a top-up after the unlock writes no key.
        node.keypoolrefill()
        assert_equal(records_of(node, "key"), [])
        crypted = records_of(node, "ckey")
        assert_greater_than(len(crypted), 0)
        for key, _ in crypted:
            node.walletrecord("erase", key.hex())
        assert_equal(records_of(node, "ckey"), [])
        self.stop_node(0)
        with node.assert_debug_log(["the wallet file has a master key record and no key that loads"]):
            node.assert_start_raises_init_error(expected_msg=damaged, match=ErrorMatch.FULL_TEXT)

        self.log.info("The next start says the same")
        node.assert_start_raises_init_error(expected_msg=damaged, match=ErrorMatch.FULL_TEXT)

        self.log.info("A copy that ends inside a page is filled out to a whole page, and keeps the records there")
        shutil.copyfile(good_wallet, wallet_file)
        self.start_node(0)
        node = self.nodes[0]
        with node.assert_debug_log(["Flushed wallet.dat"], timeout=60):
            node.keypoolrefill(1200)
        self.crash_node(0)
        shutil.rmtree(os.path.join(chain_dir, "database"))
        with open(wallet_file, "rb") as f:
            data = f.read()
        cut, key, value = cut_in_a_page(data)
        with open(wallet_file, "r+b") as f:
            f.truncate(cut)

        with node.assert_debug_log(["It is filled out with zeros to a whole page", "Salvage recovered"], timeout=60):
            self.start_node(0)
        node = self.nodes[0]
        assert (key, value) in records_of(node, "key"), "the key record in the part of the page was not kept"
        # The file as it was is kept as it was cut. The zeros went only into the file that was reset.
        kept = []
        for name in os.listdir(chain_dir):
            if name.endswith(".lsn.bak"):
                path = os.path.join(chain_dir, name)
                with open(path, "rb") as f:
                    kept.append(f.read())
        assert data[:cut] in kept, "the file as it was is not kept as it was cut"
        node.stderr.seek(0)
        warnings = node.stderr.read().decode("utf-8").strip()
        assert "wallet.dat corrupt, data salvaged!" in warnings, warnings
        self.stop_node(0, expected_stderr=warnings)


if __name__ == "__main__":
    WalletSalvageFileTest().main()
