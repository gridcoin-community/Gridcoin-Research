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
  - A salvage of a file that has lost the records of another paid child of
    each seed, and of another imported key, keeps their key data. Before the
    unlock getwalletinfo lists all three as lost; the unlock makes both
    children again, and the imported key stays lost, with a standing
    warning. acknowledgelostkeys is refused with only the passphrase sent with
    the request, before the full unlock that makes keys again, and until the
    next start has scanned the chain for the children made again; then it
    acknowledges the imported key, and the warning goes. Imported again, the
    key leaves the list and its acknowledgement goes.
  - A staking-only unlock sets aside a child whose record holds another
    key's data, and makes no key again. The first key made with the
    passphrase sent with the request makes the child again, and asks for a
    restart.
"""

import base64
import http.client
import json
import urllib.parse

from test_framework.authproxy import JSONRPCException
from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error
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

    def call_elevated(self, node, method, params=None):
        """One RPC call that carries the passphrase in the X-Gridcoin-Elevate header, as a
        client does for a single command, without an unlock. Returns the JSON reply."""
        url = urllib.parse.urlparse(node.url)
        auth = base64.b64encode(f"{url.username}:{url.password}".encode()).decode()
        connection = http.client.HTTPConnection(url.hostname, url.port, timeout=60)
        try:
            connection.request("POST", "/", json.dumps({"method": method, "params": params or [], "id": 1}),
                               {"Authorization": "Basic " + auth, "Content-Type": "application/json",
                                "X-Gridcoin-Elevate": base64.b64encode(PASSPHRASE.encode()).decode()})
            return json.loads(connection.getresponse().read())
        finally:
            connection.close()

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
        old_lost = node.getnewaddress()
        imported = self.nodes[1].getnewaddress()
        node.importprivkey(self.nodes[1].dumpprivkey(imported), "", False)
        imported_lost = self.nodes[1].getnewaddress()
        lost_secret = self.nodes[1].dumpprivkey(imported_lost)
        node.importprivkey(lost_secret, "", False)
        self.stop_node(1)

        node.encryptwallet(PASSPHRASE)
        node.wait_until_stopped()
        self.start_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        new_seed = node.getwalletinfo()["masterkeyid"]
        assert new_seed != old_seed
        new_child = node.getnewaddress()
        new_lost = node.getnewaddress()

        paid = 7
        for address in (old_child, imported, new_child, old_lost, new_lost, imported_lost):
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
        assert "keys_lost" not in info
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

        self.log.info("A salvage loses the records of a paid child of each seed, and the unlock makes both again")
        for address in (old_lost, new_lost, imported_lost):
            node.walletrecord("erase", (b"\x04ckey" + serialized_pubkey(node, address)).hex())
        self.restart_node(0, extra_args=self.extra_args[0] + ["-salvagewallet"])
        node = self.nodes[0]
        for address in (old_lost, new_lost, imported_lost):
            assert not node.validateaddress(address)["ismine"]
        # Before the unlock the wallet holds none of the three, and names each by its key data.
        assert_equal(sorted(node.getwalletinfo()["keys_lost"]), sorted([old_lost, new_lost, imported_lost]))
        # The passphrase sent with a request opens the keys for that call alone, and makes no key
        # again: the acknowledgement waits for a full unlock.
        error = self.call_elevated(node, "acknowledgelostkeys")["error"]
        assert_equal(error["code"], -13)
        assert "Unlock the wallet fully first" in error["message"], error
        # The child of the first seed is known only by its key data, which the salvage keeps: no
        # counter covers a seed that is no longer the active one.
        with node.assert_debug_log([f"the key of {old_lost} is made again from the HD seed {old_seed}",
                                    f"the key of {new_lost} is made again from the HD seed {new_seed}"], timeout=60):
            node.walletpassphrase(PASSPHRASE, 600)
        for address in (old_lost, new_lost):
            assert node.validateaddress(address)["ismine"]
        info = node.getwalletinfo()
        assert_equal(info["keys_set_aside"], [imported])

        self.log.info("The imported key that no seed covers stays lost")
        assert_equal(info["keys_lost"], [imported_lost])
        assert "Some wallet keys are lost" in node.getinfo()["errors"]
        assert_equal(node.getbalance(), balance - 2 * paid)

        self.log.info("It is acknowledged only after the start that scans for the keys made again")
        assert_raises_rpc_error(-4, "the next start scans the chain", node.acknowledgelostkeys)
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600)
        assert "Some wallet keys are lost" in node.getinfo()["errors"]
        # A block of now: the node is in sync however long the test has run, as under Valgrind.
        self.mine(node, funded)
        assert_equal(node.acknowledgelostkeys(), [imported_lost])
        info = node.getwalletinfo()
        assert "keys_lost" not in info
        assert_equal(info["keys_lost_acknowledged"], [imported_lost])
        assert "Some wallet keys are lost" not in node.getinfo()["errors"]

        self.log.info("Imported again, it leaves the list, and its acknowledgement goes")
        before = node.getbalance()
        node.importprivkey(lost_secret, "", False)
        assert "keys_lost_acknowledged" not in node.getwalletinfo()
        assert_equal(records_of(node, "lostkeyack"), [])
        assert_equal(node.getbalance(), before + paid)

        self.log.info("Under a staking-only unlock, a key made with the passphrase sent with the request makes keys again")
        target = b"\x04ckey" + serialized_pubkey(node, new_child)
        other = next(value for key, value in records_of(node, "ckey") if key != target)
        node.walletrecord("put", target.hex(), other.hex())
        self.restart_node(0)
        node = self.nodes[0]
        node.walletpassphrase(PASSPHRASE, 600, True)
        # The staking-only unlock sets the child aside, and makes no key again.
        assert_equal(sorted(node.getwalletinfo()["keys_set_aside"]), sorted([imported, new_child]))
        before = node.getbalance()
        # The key pool gives out the keys it holds without a key being made, until it is empty.
        for _ in range(20):
            try:
                node.getnewaddress()
            except JSONRPCException as e:
                assert_equal(e.error["code"], -12)
                break
        else:
            raise AssertionError("the key pool did not run out")
        with node.assert_debug_log([f"the key of {new_child} is made again from the HD seed {new_seed}"], timeout=60):
            reply = self.call_elevated(node, "getnewaddress")
        assert reply["error"] is None, reply
        assert_equal(node.getwalletinfo()["keys_set_aside"], [imported])
        assert node.validateaddress(new_child)["ismine"]
        assert_equal(node.getbalance(), before + paid)
        assert "Restart the wallet: the next start scans the chain" in node.getinfo()["errors"]


if __name__ == "__main__":
    WalletSalvageHybridTest().main()
