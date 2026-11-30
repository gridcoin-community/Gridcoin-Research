#!/usr/bin/env python3
# Copyright (c) 2026 The Gridcoin developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or https://opensource.org/licenses/mit-license.php.
"""RPC HTLC (Hash Time-Locked Contract) between two wallets on regtest.

Two connected nodes with block version 15 active from block 1. The sender's
wallet holds the key of the refund branch and the receiver's wallet holds the
key of the claim branch. Each names the other side by a public key in hex.

  - both wallets get the same P2SH address and redeem script from createhtlc
    for the same receiver, sender, hash and timeout;
  - the sender funds the contract, and the receiver reads the funding
    transaction;
  - claimhtlc is refused in the sender's wallet; the receiver's claim reaches
    both memory pools and a block confirms it;
  - from the lock on, refundhtlc is refused in the receiver's wallet; the
    sender's refund reaches both memory pools and a block confirms it;
  - a contract whose receiver's key has 65 bytes is claimed by the wallet
    that holds the key in that form;
  - a contract that names the receiver's key in the form its wallet does not
    hold has another address than the one that wallet makes, and claimhtlc
    is refused there;
  - createhtlc writes a script with two keys of which the wallet holds
    neither;
  - createhtlc refuses hex that is no public key, a 65-byte key that starts
    with 06 or 07, a point that is not on the curve, a script address, and
    an address whose key is in the other wallet;
  - createhtlc refuses to fund a contract whose sender's key the wallet does
    not hold.
"""

import hashlib

from test_framework.test_framework import GridcoinTestFramework
from test_framework.util import assert_equal, assert_raises_rpc_error

# The lock of the refund, in blocks above the height at which its contract is made.
LOCK_BLOCKS = 5

# The order of the field of secp256k1.
FIELD = 2**256 - 2**32 - 977


def point(compressed_hex):
    """The coordinates of a public key given as its 33 bytes in hex."""
    key = bytes.fromhex(compressed_hex)
    assert_equal(len(key), 33)
    x = int.from_bytes(key[1:], "big")
    y = pow((pow(x, 3, FIELD) + 7) % FIELD, (FIELD + 1) // 4, FIELD)
    if y % 2 != key[0] % 2:
        y = FIELD - y
    return x, y


def encode(prefix, x, y):
    return (bytes([prefix]) + x.to_bytes(32, "big") + y.to_bytes(32, "big")).hex()


BASE58 = "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz"


def checksum(payload):
    return hashlib.sha256(hashlib.sha256(payload).digest()).digest()[:4]


def base58check_decode(text):
    number = 0
    for char in text:
        number = number * 58 + BASE58.index(char)
    zeros = len(text) - len(text.lstrip("1"))
    data = bytes(zeros) + number.to_bytes((number.bit_length() + 7) // 8, "big")
    payload = data[:-4]
    assert_equal(data[-4:], checksum(payload))
    return payload


def base58check_encode(payload):
    data = payload + checksum(payload)
    number = int.from_bytes(data, "big")
    text = ""
    while number:
        number, digit = divmod(number, 58)
        text = BASE58[digit] + text
    return "1" * (len(data) - len(data.lstrip(b"\x00"))) + text


def uncompressed_secret(secret):
    """The same private key, encoded as the key of a 65-byte public key."""
    payload = base58check_decode(secret)
    assert_equal(len(payload), 34)
    assert_equal(payload[-1], 1)
    return base58check_encode(payload[:-1])


class RpcHtlcTwoPartyTest(GridcoinTestFramework):
    def set_test_params(self):
        self.num_nodes = 2
        self.chain = "regtest"
        self.setup_clean_chain = True
        self.extra_args = [["-staking=0", "-connect=0", "-listen=1", "-blockv15height=1"]] * 2

    def setup_network(self):
        self.add_nodes(self.num_nodes, self.extra_args)
        self.start_nodes()
        self.connect_nodes(0, 1)

    def mine(self, blocks=1):
        """The sender's node makes the blocks, and both clocks move with each."""
        for _ in range(blocks):
            now = self.sender.mock_now() + 64
            for node in self.nodes:
                node.setmocktime(now)
            self.sender.generatetoaddress(1, self.sink)
        self.sync_blocks()

    def fund(self, receiver, sender, digest, timeout):
        """The sender's wallet funds a contract with 10 GRC. Returns its address, txid and output index."""
        htlc = self.sender.createhtlc(receiver, sender, digest, timeout, 10)
        self.sync_mempools(flush_scheduler=False)

        # The receiver's node reads the funding transaction.
        tx = self.receiver.getrawtransaction(htlc["txid"], 1)
        vout = [o for o in tx["vout"] if htlc["p2sh_address"] in o["scriptPubKey"].get("addresses", [])]
        assert_equal(len(vout), 1)
        assert_equal(vout[0]["value"], 10)

        self.mine()
        assert self.receiver.getrawtransaction(htlc["txid"], 1)["confirmations"] >= 1
        return htlc["p2sh_address"], htlc["txid"], vout[0]["n"]

    def confirm_spend(self, spend, destination):
        """Both memory pools hold the spend, the next block confirms it, and it pays the destination."""
        self.sync_mempools(flush_scheduler=False)
        for node in self.nodes:
            assert spend["txid"] in node.getrawmempool(), spend
        self.mine()
        for node in self.nodes:
            assert_equal(node.getrawmempool(), [])
            tx = node.getrawtransaction(spend["txid"], 1)
            assert tx["confirmations"] >= 1
            assert_equal(len(tx["vout"]), 1)
            assert_equal(tx["vout"][0]["scriptPubKey"]["addresses"], [destination])
            assert tx["vout"][0]["value"] > 9

    def run_test(self):
        self.sender, self.receiver = self.nodes
        sender, receiver = self.nodes

        self.sink = sender.getnewaddress()
        sender.generatetoaddress(12, self.sink)
        self.sync_blocks()

        sender_address = sender.getnewaddress()
        receiver_address = receiver.getnewaddress()
        sender_key = sender.validateaddress(sender_address)["pubkey"]
        receiver_key = receiver.validateaddress(receiver_address)["pubkey"]

        preimage = bytes(range(32))
        digest = hashlib.sha256(preimage).hexdigest()
        timeout = sender.getblockcount() + 100

        # --- both wallets get the same contract ---
        by_sender = sender.createhtlc(receiver_key, sender_address, digest, timeout)
        by_receiver = receiver.createhtlc(receiver_address, sender_key, digest, timeout)
        assert_equal(by_sender, by_receiver)
        assert_equal(by_sender["receiver_pubkey"], receiver_key)
        assert_equal(by_sender["sender_pubkey"], sender_key)
        self.log.info("both wallets made contract %s", by_sender["p2sh_address"])

        # --- claim: the receiver's wallet signs ---
        address, txid, vout = self.fund(receiver_key, sender_address, digest, timeout)
        assert_equal(address, by_receiver["p2sh_address"])

        assert_raises_rpc_error(-4, "Receiver's private key not found in wallet",
                                sender.claimhtlc, txid, vout, preimage.hex(), sender.getnewaddress())
        assert_equal(sender.getrawmempool(), [])

        destination = receiver.getnewaddress()
        self.confirm_spend(receiver.claimhtlc(txid, vout, preimage.hex(), destination), destination)
        self.log.info("the receiver's claim confirmed in a block")

        # --- refund: the sender's wallet signs, and names its own key in hex ---
        lock = sender.getblockcount() + LOCK_BLOCKS
        by_receiver = receiver.createhtlc(receiver_address, sender_key, digest, lock)
        address, txid, vout = self.fund(receiver_key, sender_key, digest, lock)
        assert_equal(address, by_receiver["p2sh_address"])

        self.mine(lock - sender.getblockcount())
        assert_equal(sender.getblockcount(), lock)
        assert_raises_rpc_error(-4, "Sender's private key not found in wallet",
                                receiver.refundhtlc, txid, vout, receiver.getnewaddress())
        assert_equal(receiver.getrawmempool(), [])

        destination = sender.getnewaddress()
        self.confirm_spend(sender.refundhtlc(txid, vout, destination), destination)
        self.log.info("the sender's refund confirmed in a block")

        # --- a 65-byte key that the receiver's wallet holds in that form ---
        x, y = point(receiver_key)
        long_key = encode(4, x, y)
        assert not receiver.validatepubkey(long_key)["ismine"]
        receiver.importprivkey(uncompressed_secret(receiver.dumpprivkey(receiver_address)), "long")
        long_address = receiver.validatepubkey(long_key)["address"]
        assert receiver.validatepubkey(long_key)["ismine"]
        assert_equal(receiver.validateaddress(long_address)["pubkey"], long_key)

        by_receiver = receiver.createhtlc(long_address, sender_key, digest, timeout)
        assert_equal(by_receiver["receiver_pubkey"], long_key)
        address, txid, vout = self.fund(long_key, sender_address, digest, timeout)
        assert_equal(address, by_receiver["p2sh_address"])

        destination = receiver.getnewaddress()
        self.confirm_spend(receiver.claimhtlc(txid, vout, preimage.hex(), destination), destination)
        self.log.info("the receiver's claim with a 65-byte key confirmed in a block")

        # --- the receiver's key in the form its wallet does not hold ---
        other_address = receiver.getnewaddress()
        other_key = receiver.validateaddress(other_address)["pubkey"]
        other_long_key = encode(4, *point(other_key))
        assert not receiver.validatepubkey(other_long_key)["ismine"]

        by_receiver = receiver.createhtlc(other_address, sender_key, digest, timeout)
        address, txid, vout = self.fund(other_long_key, sender_address, digest, timeout)
        assert address != by_receiver["p2sh_address"]

        assert_equal(receiver.createhtlc(other_long_key, sender_key, digest, timeout)["p2sh_address"], address)
        assert_raises_rpc_error(-4, "Receiver's private key not found in wallet",
                                receiver.claimhtlc, txid, vout, preimage.hex(), receiver.getnewaddress())
        assert_equal(receiver.getrawmempool(), [])

        # --- two keys of which the wallet holds neither ---
        htlc = sender.createhtlc(long_key, receiver_key, digest, timeout)
        terms = sender.decodescript(htlc["redeem_script"])["htlc"]
        assert_equal(terms["receiver_pubkey"], long_key)
        assert_equal(terms["sender_pubkey"], receiver_key)

        # --- createhtlc refuses what is not a key the script rules take ---
        for bad_key in ("00" * 33,                       # no public key
                        "02" + "00" * 31,                # too short
                        "02" + "00" * 32,                # 33 bytes, not on the curve
                        encode(6 + y % 2, x, y),         # 65 bytes that start with 06 or 07
                        encode(4, x, (y + 1) % FIELD)):  # 65 bytes, not on the curve
            assert_raises_rpc_error(-5, "Receiver public key is not valid",
                                    sender.createhtlc, bad_key, sender_address, digest, timeout)
            assert_raises_rpc_error(-5, "Sender public key is not valid",
                                    sender.createhtlc, sender_address, bad_key, digest, timeout)

        assert_raises_rpc_error(-5, "Invalid receiver address or public key",
                                sender.createhtlc, "not a key", sender_address, digest, timeout)
        assert_raises_rpc_error(-5, "Invalid sender address or public key",
                                sender.createhtlc, sender_address, "not a key", digest, timeout)

        # --- a script address ---
        assert_raises_rpc_error(-5, "Receiver must be a pubkey hash address",
                                sender.createhtlc, htlc["p2sh_address"], sender_address, digest, timeout)
        assert_raises_rpc_error(-5, "Sender must be a pubkey hash address",
                                sender.createhtlc, sender_address, htlc["p2sh_address"], digest, timeout)

        # --- an address whose key is in the other wallet ---
        assert_raises_rpc_error(-4, "Receiver public key not found in wallet",
                                sender.createhtlc, receiver_address, sender_address, digest, timeout)
        assert_raises_rpc_error(-4, "Sender public key not found in wallet",
                                receiver.createhtlc, receiver_address, sender_address, digest, timeout)

        # --- the wallet that funds a contract holds the sender's key ---
        assert sender.createhtlc(sender_address, receiver_key, digest, timeout).get("p2sh_address")
        assert_raises_rpc_error(-4, "The wallet must hold the sender's key to fund the contract",
                                sender.createhtlc, sender_address, receiver_key, digest, timeout, 10)
        self.log.info("createhtlc refusals checked")


if __name__ == "__main__":
    RpcHtlcTwoPartyTest().main()
